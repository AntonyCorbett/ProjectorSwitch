// ProjectorSwitch.cpp : Defines the entry point for the application.

#include "framework.h"
#include <commctrl.h> // Include the header for common controls
#include <atlbase.h>
#include <string>
#include <memory>
#include <vector>
#include "ProjectorSwitch.h"

#include <filesystem>
#include <shellapi.h> // CommandLineToArgvW

#include "MonitorService.h"
#include "SettingsService.h"
#include "ZoomService.h"
#include "WindowPlacementService.h"
#include "Logger.h"

constexpr int MaxLoadStringLength = 100;
constexpr int BaseDpi = 96;
constexpr int ButtonWidth = 200;
constexpr int ButtonHeight = 60;
constexpr int ComboBoxWidth = 200;
constexpr int ComboBoxHeight = 20;
constexpr int ButtonId = 10001;
constexpr int ComboBoxId = 10002;

#pragma comment(linker,"\"/manifestdependency:type='win32' \
name='Microsoft.Windows.Common-Controls' version='6.0.0.0' \
processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

#pragma comment(lib, "ComCtl32.lib") // Link the ComCtl32 library

namespace
{
	// Global Variables (internal linkage):
	HINSTANCE CurrentInstance;
	WCHAR TitleBarCaption[MaxLoadStringLength];
	WCHAR MainWindowClass[MaxLoadStringLength];
	HWND BtnHandle;
	HWND ComboBoxHandle;
	HFONT ModernFont;
	HWND MainWindowHandle;
	std::vector<MonitorData> TheMonitorData;
	std::unique_ptr<ZoomService> TheZoomService;
	static constexpr auto AppName = L"ApcProjSw";
	UINT CurrentDpi = BaseDpi;

	struct CommandLineOptions
	{
		bool ShowHelp = false;
		bool NoGui = false;
		bool Toggle = false;
		std::wstring MonitorArg; // Key or 1-based index as string
		std::vector<std::wstring> Unknown;
	};

	CommandLineOptions CmdOptions; // parsed options for this process

	/// <summary>
	/// Scales an integer value based on the current DPI.
	/// </summary>
	/// <param name="value">The value to scale.</param>
	/// <returns>The scaled value.</returns>
	int Scale(const int value)
	{
		return MulDiv(value, static_cast<int>(CurrentDpi), BaseDpi);
	}

	/// <summary>
	/// Returns the folder containing ProjectorSwitch.exe (independent of the working directory,
	/// which varies with how the app is launched, e.g. from Visual Studio or a shortcut).
	/// Falls back to the current directory if the module path cannot be retrieved.
	/// </summary>
	std::filesystem::path GetExeFolder()
	{
		std::wstring buffer(MAX_PATH, L'\0');
		for (;;)
		{
			const DWORD len = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
			if (len == 0)
			{
				return std::filesystem::current_path();
			}

			if (len < buffer.size())
			{
				buffer.resize(len);
				return std::filesystem::path(buffer).parent_path();
			}

			// Path was truncated; grow the buffer and retry.
			buffer.resize(buffer.size() * 2);
		}
	}

	std::vector<std::wstring> GetArgs()
	{
		int argc = 0;
		LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
		std::vector<std::wstring> args;
		if (argv)
		{
			args.reserve(static_cast<size_t>(argc));
			for (int i = 0; i < argc; ++i)
			{
				args.emplace_back(argv[i]);
			}
			LocalFree(reinterpret_cast<HLOCAL>(argv));
		}
		return args;
	}

	bool IsNumber(const std::wstring& s)
	{
		if (s.empty())
		{
			return false;
		}

		for (const wchar_t ch : s)
		{
			if (ch < L'0' || ch > L'9')
			{
				return false;
			}
		}
		return true;
	}

	void ShowHelp()
	{
		const wchar_t* help =
			L"ProjectorSwitch - command-line options\n\n"
			L"Usage:\n"
			L"  ProjectorSwitch.exe [options]\n\n"
			L"Options:\n"
			L"  --help | -h | /?         Show this help and exit.\n"
			L"  --toggle                 Toggle the Zoom window once.\n"
			L"  --no-gui                 Run headless (no window).\n"
			L"  --monitor <key|index>    Preselect monitor (Key or 1-based index).\n"
			L"\n"
			L"Examples:\n"
			L"  ProjectorSwitch.exe --toggle --no-gui\n"
			L"  ProjectorSwitch.exe --monitor 2\n"
			L"  ProjectorSwitch.exe --monitor \"MONITOR_KEY_STRING\"\n";

		MessageBoxW(nullptr, help, L"ProjectorSwitch Help", MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND | MB_TOPMOST);
	}

	void ParseCommandLine(const std::vector<std::wstring>& args, CommandLineOptions& out)
	{
		// start at 1 to skip argv[0] (exe path)
		for (size_t i = 1; i < args.size(); ++i)
		{
			const std::wstring& a = args[i];
			if (a == L"--help" || a == L"-h" || a == L"/?")
			{
				out.ShowHelp = true;
			}
			else if (a == L"--no-gui")
			{
				out.NoGui = true;
			}
			else if (a == L"--toggle")
			{
				out.Toggle = true;
			}
			else if (a == L"--monitor")
			{
				if (i + 1 < args.size())
				{
					out.MonitorArg = args[++i];
				}
				else
				{
					out.Unknown.push_back(a); // missing value; track as unknown for now
				}
			}
			else
			{
				out.Unknown.push_back(a);
			}
		}
	}

	/// <summary>
	/// Attempts to apply a monitor selection argument.
	/// If numeric, treats as 1-based index into current monitors.
	/// If string, matches against MonitorData.Key or FriendlyName or DeviceName (exact match).
	/// Persists selection via SettingsService so UI/startup honors it.
	/// </summary>
	bool ApplyMonitorSelection(const std::wstring& arg)
	{
		if (arg.empty()) return false;

		const MonitorService ms;
		const auto monitors = ms.GetMonitorsData();
		if (monitors.empty())
		{
			LOG_WARN(L"No monitors enumerated when applying --monitor");
			return false;
		}

		int index = -1;

		if (IsNumber(arg))
		{
			// 1-based index for CLI friendliness
			const unsigned long oneBased = std::wcstoul(arg.c_str(), nullptr, 10);
			if (oneBased >= 1 && oneBased <= monitors.size())
			{
				index = static_cast<int>(oneBased - 1);
			}
			else
			{
				LOG_WARN(L"--monitor index %lu out of range (1..%zu)", oneBased, monitors.size());
				return false;
			}
		}
		else
		{
			for (size_t i = 0; i < monitors.size(); ++i)
			{
				const auto& m = monitors[i];
				if (_wcsicmp(m.Key.c_str(), arg.c_str()) == 0 ||
					_wcsicmp(m.FriendlyName.c_str(), arg.c_str()) == 0 ||
					_wcsicmp(m.DeviceName.c_str(), arg.c_str()) == 0)
				{
					index = static_cast<int>(i);
					break;
				}
			}
			if (index < 0)
			{
				LOG_WARN(L"--monitor value '%ls' did not match any Key/FriendlyName/DeviceName", arg.c_str());
				return false;
			}
		}

		const MonitorData& md = monitors[static_cast<size_t>(index)];
		const SettingsService ss;
		ss.SaveSelectedMonitorKey(md.Key);
		ss.SaveSelectedMonitorRect(md.MonitorRect);
		LOG_INFO(L"Applied monitor selection via CLI: index=%d key=%ls rect=[%ld,%ld,%ld,%ld]",
			index + 1, md.Key.c_str(), md.MonitorRect.left, md.MonitorRect.top, md.MonitorRect.right, md.MonitorRect.bottom);
		return true;
	}

	/// <summary>
	/// Saves main window position to settings
	/// </summary>
	/// <param name="hWnd">Main window handle</param>
	void SaveWindowPosition(const HWND hWnd)
	{
		SettingsService ss;
		const WindowPlacementService wps(&ss);
		wps.SaveWindowPlace(hWnd);
		LOG_DEBUG(L"Saved window position");
	}

	/// <summary>
	/// Restores main window position from settings
	/// </summary>
	/// <param name="hwnd">Main window handle</param>
	void RestoreWindowPosition(const HWND hwnd)
	{
		SettingsService ss;
		const WindowPlacementService wps(&ss);
		wps.RestoreWindowPlace(hwnd);
		LOG_DEBUG(L"Restored window position");
	}

	/// <summary>
	/// Handles resizing of the main window, rearranging controls as needed
	/// </summary>
	/// <param name="hwnd">Main window handle (unused)</param>
	/// <param name="lParam">lParam value (new width and height)</param>
	/// <summary>
	/// Handles resizing of the main window, rearranging controls as needed
	/// </summary>
	/// <param name="hwnd">Main window handle (unused)</param>
	/// <param name="lParam">lParam value (new width and height)</param>
	void HandleResize(HWND hwnd, const LPARAM lParam)
	{
		if (!BtnHandle || !ComboBoxHandle) return;

		const UINT width = LOWORD(lParam);
		const UINT height = HIWORD(lParam);
		UNREFERENCED_PARAMETER(height);

		// Always compute sizes from logical DIPs so they rescale with DPI
		const int btnW = Scale(ButtonWidth);
		const int btnH = Scale(ButtonHeight);
		const int comboW = Scale(ComboBoxWidth);
		const int comboH = Scale(ComboBoxHeight);

		// Center and position with scaled margins
		int x = static_cast<int>(width - btnW) / 2;
		int y = Scale(10);
		MoveWindow(BtnHandle, x, y, btnW, btnH, TRUE);

		x = static_cast<int>(width - comboW) / 2;
		y = y + btnH + Scale(20);
		MoveWindow(ComboBoxHandle, x, y, comboW, comboH, TRUE);
	}

	/// <summary>
	/// Adds monitor entries to the combo box
	/// </summary>
	/// <param name="comboHandle">ComboBox handle</param>
	void AddMonitorsToCombo(const HWND comboHandle)
	{
		const MonitorService ms;
		TheMonitorData = ms.GetMonitorsData();

		for (const auto& i : TheMonitorData)
		{
			const std::wstring displayText = i.GetDisplayName();
			SendMessage(comboHandle, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(displayText.c_str()));
		}

		// Show ~8 items when dropped (no need to inflate the control's selection height)
		SendMessage(comboHandle, CB_SETMINVISIBLE, 8, 0);
		LOG_INFO(L"Enumerated %zu monitor(s) into combo box", TheMonitorData.size());
	}

	/// <summary>
	/// Creates the toggle button
	/// </summary>
	/// <param name="parent">Parent handle</param>
	/// <returns>Button handle</returns>
	HWND CreateButton(const HWND parent)
	{
		return CreateWindowW(
			L"BUTTON",
			L"Toggle Zoom Window",
			WS_TABSTOP | WS_VISIBLE | WS_CHILD | WS_DISABLED,
			Scale(10), // x position 
			Scale(10), // y position 
			Scale(ButtonWidth),
			Scale(ButtonHeight),
			parent,
			reinterpret_cast<HMENU>(static_cast<UINT_PTR>(ButtonId)), // NOLINT(performance-no-int-to-ptr)
			reinterpret_cast<HINSTANCE>(GetWindowLongPtr(parent, GWLP_HINSTANCE)), // NOLINT(performance-no-int-to-ptr)
			nullptr); // Pointer not needed.
	}

	/// <summary>
	/// Responds to selection of a monitor in the combo box
	/// </summary>
	/// <param name="comboHandle">ComboBox handle</param>
	void SelectMonitor(const HWND comboHandle)
	{
		const SettingsService ss;
		const std::wstring savedKey = ss.LoadSelectedMonitorKey();
		const RECT savedRect = ss.LoadSelectedMonitorRect();

		const int index = MonitorService::FindMonitorIndex(TheMonitorData, savedKey, savedRect);

		if (index >= 0)
		{
			SendMessage(comboHandle, CB_SETCURSEL, index, 0);
			EnableWindow(BtnHandle, TRUE);
			LOG_INFO(L"Preselected monitor index %d", index);
		}
		else
		{
			// clear
			SendMessage(comboHandle, CB_SETCURSEL, static_cast<WPARAM>(-1), 0);
			LOG_WARN(L"No persisted monitor selection matched");
		}
	}

	/// <summary>
	/// Creates a screen font similar to modern Windows UI
	/// </summary>
	/// <returns>Font handle</returns>
	HFONT CreateModernFont()
	{
		// ~10pt Segoe UI; negative => character height
		constexpr int pointSize = 10;
		const int lfHeight = -MulDiv(pointSize, static_cast<int>(CurrentDpi), 72);
		return CreateFont(
			lfHeight, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
			DEFAULT_CHARSET, OUT_OUTLINE_PRECIS,
			CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY, DEFAULT_PITCH,
			L"Segoe UI");
	}

	/// <summary>
	/// Sets a modern font for the controls
	/// </summary>	
	void SetModernFont()
	{
		if (ModernFont)
		{
			DeleteObject(ModernFont);
		}
		ModernFont = CreateModernFont();

		if (ModernFont)
		{
			// WM_SETFONT is meaningful for child controls
			if (BtnHandle) SendMessage(BtnHandle, WM_SETFONT, reinterpret_cast<WPARAM>(ModernFont), TRUE);
			if (ComboBoxHandle) SendMessage(ComboBoxHandle, WM_SETFONT, reinterpret_cast<WPARAM>(ModernFont), TRUE);
		}
		LOG_DEBUG(L"Applied modern font (DPI=%u)", CurrentDpi);
	}

	/// <summary>
	/// Creates the combo box for monitor selection
	/// </summary>
	/// <param name="parent">Parent handle</param>
	/// <returns>ComboBox handle</returns>
	HWND CreateComboBox(const HWND parent)
	{
		const auto result = CreateWindowW(
			L"COMBOBOX",
			nullptr,
			WS_TABSTOP | WS_VISIBLE | WS_CHILD | CBS_DROPDOWNLIST | WS_VSCROLL,
			Scale(10),   // x
			Scale(100),  // y
			Scale(ComboBoxWidth),
			Scale(ComboBoxHeight), // single-line selection; dropdown height handled by CB_SETMINVISIBLE
			parent,
			reinterpret_cast<HMENU>(static_cast<UINT_PTR>(ComboBoxId)),  // NOLINT(performance-no-int-to-ptr)
			reinterpret_cast<HINSTANCE>(GetWindowLongPtr(parent, GWLP_HINSTANCE)), // NOLINT(performance-no-int-to-ptr)
			nullptr);

		AddMonitorsToCombo(result);
		SelectMonitor(result);
		return result;
	}

	/// <summary>
	/// Toggle location of Zoom secondary window
	/// </summary>
	void ToggleZoomWindow()
	{
		if (TheZoomService)
		{
			LOG_INFO(L"Toggling Zoom window");
			const DisplayWindowResult result = TheZoomService->Toggle();

			if (!result.ErrorMessage.empty())
			{
				LOG_WARN(L"Toggle failed: %ls", result.ErrorMessage.c_str());
				MessageBoxW(
					MainWindowHandle,
					result.ErrorMessage.c_str(),
					L"ProjectorSwitch",
					MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
			}

			// Keep window topmost after toggling
			SetWindowPos(MainWindowHandle, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
		}
		else
		{
			LOG_WARN(L"ZoomService not initialized");
		}
	}

	/// <summary>
	/// Saves the selected monitor ID to settings
	/// </summary>
	/// <param name="selectedIndex">Index in ComboBox</param>
	void SaveSelectedMonitorId(const int selectedIndex)
	{
		if (selectedIndex < 0 || static_cast<size_t>(selectedIndex) >= TheMonitorData.size())
		{
			LOG_WARN(L"Selected monitor index %d out of range", selectedIndex);
			return;
		}

		const MonitorData& md = TheMonitorData[static_cast<size_t>(selectedIndex)];

		// Save both the robust key and the RECT for legacy behavior
		const SettingsService ss;
		ss.SaveSelectedMonitorKey(md.Key);
		ss.SaveSelectedMonitorRect(md.MonitorRect);
		LOG_INFO(L"Saved monitor selection: index=%d key=%ls rect=[%ld,%ld,%ld,%ld]",
			selectedIndex, md.Key.c_str(), md.MonitorRect.left, md.MonitorRect.top, md.MonitorRect.right, md.MonitorRect.bottom);
	}

	/// <summary>
	/// Window procedure for the main window
	/// </summary>
	/// <param name="hWnd">Main window handle</param>
	/// <param name="message">Message</param>
	/// <param name="wParam">wParam</param>
	/// <param name="lParam">lParam</param>
	/// <returns>Result</returns>
	LRESULT CALLBACK WndProc(const HWND hWnd, const UINT message, const WPARAM wParam, const LPARAM lParam)
	{
		switch (message)
		{
		case WM_DPICHANGED:
		{
			CurrentDpi = HIWORD(wParam);
			LOG_INFO(L"WM_DPICHANGED -> DPI=%u", CurrentDpi);
			SetModernFont();

			const auto* const prcNewWindow = reinterpret_cast<RECT*>(lParam);  // NOLINT(performance-no-int-to-ptr)
			SetWindowPos(hWnd,
				nullptr,
				prcNewWindow->left,
				prcNewWindow->top,
				prcNewWindow->right - prcNewWindow->left,
				prcNewWindow->bottom - prcNewWindow->top,
				SWP_NOZORDER | SWP_NOACTIVATE);

			// Recompute layout at the new DPI using current client size
			RECT rcClient{};
			if (GetClientRect(hWnd, &rcClient))
			{
				const LPARAM sizeParam = MAKELPARAM(rcClient.right - rcClient.left, rcClient.bottom - rcClient.top);
				HandleResize(hWnd, sizeParam);
			}
			break;
		}
		case WM_SIZE:
		{
			HandleResize(hWnd, lParam);
			break;
		}

		case WM_GETMINMAXINFO:
		{
			const auto lpMmi = reinterpret_cast<LPMINMAXINFO>(lParam);  // NOLINT(performance-no-int-to-ptr)
			lpMmi->ptMinTrackSize.x = Scale(100);
			lpMmi->ptMinTrackSize.y = Scale(100);
			break;
		}

		case WM_CREATE:
			CurrentDpi = GetDpiForWindow(hWnd);
			LOG_INFO(L"WM_CREATE -> initial DPI=%u", CurrentDpi);
			BtnHandle = CreateButton(hWnd);
			ComboBoxHandle = CreateComboBox(hWnd);
			SetModernFont();
			TheZoomService = std::unique_ptr<ZoomService>(new ZoomService(new AutomationService(), new ProcessesService()));
			if (!BtnHandle || !ComboBoxHandle)
			{
				LOG_ERROR(L"Failed to create child controls");
			}
			break;

		case WM_COMMAND:
		{
			switch (HIWORD(wParam))
			{
			case BN_CLICKED:
				if (LOWORD(wParam) == ButtonId)
				{
					ToggleZoomWindow();
				}
				break;

			case CBN_SELCHANGE:
			{
				if (LOWORD(wParam) == ComboBoxId)
				{
					const int selectedIndex = static_cast<int>(SendMessage(ComboBoxHandle, CB_GETCURSEL, 0, 0));
					if (selectedIndex != CB_ERR)
					{
						SaveSelectedMonitorId(selectedIndex);
						EnableWindow(BtnHandle, TRUE);
					}
					else
					{
						LOG_WARN(L"CB_GETCURSEL returned CB_ERR");
					}
				}
				break;
			}

			default:
				break;
			}
		}
		break;

		case WM_PAINT:
		{
			PAINTSTRUCT ps;
			const HDC hdc = BeginPaint(hWnd, &ps);
			UNREFERENCED_PARAMETER(hdc);
			EndPaint(hWnd, &ps);
		}
		break;

		case WM_DESTROY:
			LOG_INFO(L"WM_DESTROY");
			SaveWindowPosition(hWnd);
			if (ModernFont)
			{
				DeleteObject(ModernFont);
				ModernFont = nullptr;
			}
			PostQuitMessage(0);
			break;

		default:
			return DefWindowProc(hWnd, message, wParam, lParam);
		}

		return 0;
	}

	ATOM ProjectSwitchRegisterClass(const HINSTANCE hInstance)
	{
		// ReSharper disable once CppInitializedValueIsAlwaysRewritten
		WNDCLASSEXW windowsClassEx{};

		windowsClassEx.cbSize = sizeof(WNDCLASSEX);

		windowsClassEx.style = CS_HREDRAW | CS_VREDRAW;
		windowsClassEx.lpfnWndProc = WndProc;
		windowsClassEx.cbClsExtra = 0;
		windowsClassEx.cbWndExtra = 0;
		windowsClassEx.hInstance = hInstance;
		windowsClassEx.hIcon = LoadIcon(hInstance, MAKEINTRESOURCE(IDI_PROJECTOR_SWITCH));
		windowsClassEx.hCursor = LoadCursor(nullptr, IDC_ARROW);
		windowsClassEx.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);  // NOLINT(performance-no-int-to-ptr)
		windowsClassEx.lpszMenuName = nullptr;
		windowsClassEx.lpszClassName = MainWindowClass;
		windowsClassEx.hIconSm = nullptr;

		return RegisterClassExW(&windowsClassEx);
	}

	BOOL InitInstance(const HINSTANCE hInstance, const int nCmdShow)
	{
		CurrentInstance = hInstance;

		// Use system DPI to compute a reasonable initial size; WM_CREATE updates CurrentDpi to window DPI.
		CurrentDpi = GetDpiForSystem();

		// Desired client size in DIPs based on content layout
		constexpr int topMarginDip = 10;
		constexpr int spacingDip = 20;
		constexpr int bottomDip = 20;
		constexpr int clientDipW = 240;
		constexpr int clientDipH = topMarginDip + ButtonHeight + spacingDip + ComboBoxHeight + bottomDip; // 10 + 60 + 20 + 20 + 10 = 120

		// Convert to pixels at the current DPI
		const int clientPxW = MulDiv(clientDipW, static_cast<int>(CurrentDpi), BaseDpi);
		const int clientPxH = MulDiv(clientDipH, static_cast<int>(CurrentDpi), BaseDpi);

		constexpr DWORD exStyle = WS_EX_TOPMOST;
		constexpr DWORD style = ((WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN) & ~(WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_THICKFRAME));

		RECT rc = { 0, 0, clientPxW, clientPxH };

		// Account for non-client (caption/borders) at this DPI
		using PFN_AdjustWindowRectExForDpi = BOOL(WINAPI*)(LPRECT, DWORD, BOOL, DWORD, UINT);
		if (auto user32 = GetModuleHandleW(L"user32.dll"))
		{
			const auto pAdjust = reinterpret_cast<PFN_AdjustWindowRectExForDpi>(  // NOLINT(clang-diagnostic-cast-function-type-strict)
				GetProcAddress(user32, "AdjustWindowRectExForDpi"));

			if (pAdjust) pAdjust(&rc, style, FALSE, exStyle, CurrentDpi);
			else AdjustWindowRectEx(&rc, style, FALSE, exStyle);
		}
		else
		{
			AdjustWindowRectEx(&rc, style, FALSE, exStyle);
		}

		const int winW = rc.right - rc.left;
		const int winH = rc.bottom - rc.top;

		MainWindowHandle = CreateWindowExW(
			exStyle,
			MainWindowClass,
			TitleBarCaption,
			style,
			CW_USEDEFAULT,
			CW_USEDEFAULT,
			winW,
			winH,
			nullptr,
			nullptr,
			hInstance,
			nullptr);

		if (!MainWindowHandle)
		{
			Logger::LogLastError(Logger::Level::Error, L"CreateWindowExW");
			return FALSE;
		}

		RestoreWindowPosition(MainWindowHandle);

		ShowWindow(MainWindowHandle, nCmdShow);
		UpdateWindow(MainWindowHandle);

		return TRUE;
	}
} // end anonymous namespace

// Main entry point for application
int APIENTRY wWinMain(
	_In_ HINSTANCE hInstance,
	_In_opt_ HINSTANCE hPrevInstance,
	_In_ LPWSTR lpCmdLine,
	_In_ int nCmdShow)
{
	UNREFERENCED_PARAMETER(hPrevInstance);
	UNREFERENCED_PARAMETER(lpCmdLine);

	// Parse command-line early (before logger/UI)
	const auto args = GetArgs();
	ParseCommandLine(args, CmdOptions);

	// If help requested, show it and exit early (no logger needed)
	if (CmdOptions.ShowHelp)
	{
		ShowHelp();
		return 0;
	}

	// Set DPI awareness to per-monitor v2
	SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

	// options to disable DPI awareness if desired (as an alternative to PMV2 above):
	// Option 1: completely DPI-unaware (bitmap-scaled, blur on >100%)
	// SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_UNAWARE);
	// Option 2: DPI-unaware (GDI-scaled) on Win10+ for slightly better scaling when moving across monitors
	// SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_UNAWARE_GDISCALED);

	// Initialize logger as early as possible
	Logger::Init(L"ProjectorSwitch", GetExeFolder() / L"Logs");
	LOG_INFO(L"Starting ProjectorSwitch");
	ZoomService::LogZoomTopLevelWindows(L"startup");

	if (!CmdOptions.Unknown.empty())
	{
		std::wstring unk;
		for (size_t i = 0; i < CmdOptions.Unknown.size(); ++i)
		{
			if (i) unk += L", ";
			unk += CmdOptions.Unknown[i];
		}
		LOG_WARN(L"Unknown command-line argument(s): %ls", unk.c_str());
	}

	// Single-instance guard
	CHandle appMutex(CreateMutex(nullptr, TRUE, AppName));
	if (GetLastError() == ERROR_ALREADY_EXISTS)
	{
		LOG_WARN(L"Another instance is already running");
		Logger::Shutdown();
		return FALSE;
	}

	// Headless mode: do not create UI
	if (CmdOptions.NoGui)
	{
		LOG_INFO(L"Running in headless mode (--no-gui)");
		if (!CmdOptions.MonitorArg.empty())
		{
			ApplyMonitorSelection(CmdOptions.MonitorArg);
		}

		if (CmdOptions.Toggle)
		{
			LOG_INFO(L"Headless --toggle requested");
			const std::unique_ptr<ZoomService> zs(new ZoomService(new AutomationService(), new ProcessesService()));
			const DisplayWindowResult result = zs->Toggle();
			if (!result.ErrorMessage.empty())
			{
				LOG_WARN(L"Toggle failed: %ls", result.ErrorMessage.c_str());
			}
		}

		LOG_INFO(L"Headless run complete");
		Logger::Shutdown();
		return 0;
	}

	// Initialize common controls
	// ReSharper disable once CppInitializedValueIsAlwaysRewritten
	INITCOMMONCONTROLSEX commonCtrlsEx{};
	commonCtrlsEx.dwSize = sizeof(INITCOMMONCONTROLSEX);
	commonCtrlsEx.dwICC = ICC_WIN95_CLASSES;
	if (!InitCommonControlsEx(&commonCtrlsEx))
	{
		LOG_ERROR(L"InitCommonControlsEx failed");
	}

	// Initialize global strings
	LoadStringW(hInstance, IDS_APP_TITLE, TitleBarCaption, MaxLoadStringLength);
	LoadStringW(hInstance, IDC_PROJECTOR_SWITCH, MainWindowClass, MaxLoadStringLength);
	ProjectSwitchRegisterClass(hInstance);

	// If --monitor is provided, persist selection before window creation so UI can preselect it
	if (!CmdOptions.MonitorArg.empty())
	{
		ApplyMonitorSelection(CmdOptions.MonitorArg);
	}

	// Perform application initialization:
	if (!InitInstance(hInstance, nCmdShow))
	{
		LOG_ERROR(L"InitInstance failed");
		Logger::Shutdown();
		return FALSE;
	}

	// If --toggle provided with UI, trigger one-shot toggle after window init
	if (CmdOptions.Toggle && MainWindowHandle)
	{
		LOG_INFO(L"Queuing one-shot toggle (--toggle) after UI initialization");
		PostMessage(MainWindowHandle, WM_COMMAND, MAKEWPARAM(ButtonId, BN_CLICKED), 0);
	}

	const HACCEL hAccelTable = LoadAccelerators(hInstance, MAKEINTRESOURCE(IDC_PROJECTOR_SWITCH));

	MSG msg;

	// Main message loop:
	while (GetMessage(&msg, nullptr, 0, 0))
	{
		// Use the main window handle for accelerator translation
		if (MainWindowHandle && hAccelTable && !TranslateAccelerator(MainWindowHandle, hAccelTable, &msg))		
		{
			TranslateMessage(&msg);
			DispatchMessage(&msg);
		}
	}

	const int exitCode = static_cast<int>(msg.wParam);
	LOG_INFO(L"Exiting with code %d", exitCode);
	Logger::Shutdown();
	return exitCode;
}