#include <atlbase.h>
#include <dwmapi.h>
#pragma comment(lib, "Dwmapi.lib")  // link DWM
#include "ZoomService.h"
#include "SettingsService.h"
#include "MonitorService.h"
#include "AutomationConditionWrapper.h"
#include "VariantWrapper.h"
#include "Logger.h"
#include <TlHelp32.h>
#include <vector>
#include <algorithm>

namespace
{
	// ReSharper disable once CppVariableCanBeMadeConstexpr
	const std::wstring ZoomProcessName = L"Zoom.exe";  // NOLINT(bugprone-throwing-static-initialization)

	constexpr const wchar_t* ExpectedMediaWindowName = L"Zoom Meeting";
	constexpr const wchar_t* ExpectedMediaWindowClass = L"ConfMultiTabContentWndClass";

	/// Zoom's meeting window title starts with "Zoom Meeting" but may carry a suffix
	/// in some states (e.g. "Zoom Meeting Info" after "Leave computer audio").
	bool IsMediaWindowTitle(const wchar_t* title)
	{
		return title != nullptr && wcsncmp(title, ExpectedMediaWindowName, wcslen(ExpectedMediaWindowName)) == 0;
	}

	/// Returns L"yes", L"no", or L"unknown (error N)" describing whether the process is elevated.
	std::wstring DescribeElevation(const HANDLE process)
	{
		HANDLE token = nullptr;
		if (!OpenProcessToken(process, TOKEN_QUERY, &token))
		{
			return L"unknown (error " + std::to_wstring(GetLastError()) + L")";
		}

		const CHandle tokenHandle(token);
		TOKEN_ELEVATION elevation{};
		DWORD size = 0;
		if (!GetTokenInformation(tokenHandle, TokenElevation, &elevation, sizeof(elevation), &size))
		{
			return L"unknown (error " + std::to_wstring(GetLastError()) + L")";
		}

		return elevation.TokenIsElevated ? L"yes" : L"no";
	}

	std::vector<DWORD> GetProcessIdsByName(const std::wstring& name)
	{
		std::vector<DWORD> result;

		const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
		if (snapshot == INVALID_HANDLE_VALUE)
		{
			return result;
		}

		const CHandle snapshotHandle(snapshot);
		PROCESSENTRY32 process{};
		process.dwSize = sizeof(process);

		if (Process32First(snapshotHandle, &process))
		{
			do
			{
				if (_wcsicmp(process.szExeFile, name.c_str()) == 0)
				{
					result.push_back(process.th32ProcessID);
				}
			} while (Process32Next(snapshotHandle, &process));
		}

		return result;
	}

	struct EnumZoomWindowsContext
	{
		const std::vector<DWORD>* ZoomPids;
		int WindowCount;
		int MatchCount;
		int HiddenSkipped;
	};

	BOOL CALLBACK EnumZoomWindowsProc(const HWND hwnd, const LPARAM lParam)
	{
		auto* ctx = reinterpret_cast<EnumZoomWindowsContext*>(lParam);  // NOLINT(performance-no-int-to-ptr)

		DWORD pid = 0;
		GetWindowThreadProcessId(hwnd, &pid);
		if (std::find(ctx->ZoomPids->begin(), ctx->ZoomPids->end(), pid) == ctx->ZoomPids->end())
		{
			return TRUE;
		}

		wchar_t className[256]{};
		GetClassNameW(hwnd, className, static_cast<int>(std::size(className)));

		wchar_t title[512]{};
		GetWindowTextW(hwnd, title, static_cast<int>(std::size(title)));

		const bool visible = IsWindowVisible(hwnd) != FALSE;

		// Zoom creates dozens of hidden helper windows (IME, GDI+, message-only etc.). Keep the log
		// readable by listing only visible windows, plus any "Conf*" class (Zoom's meeting windows)
		// even when hidden.
		if (!visible && wcsstr(className, L"Conf") == nullptr)
		{
			++ctx->HiddenSkipped;
			return TRUE;
		}

		DWORD cloaked = 0;
		DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));

		RECT rect{};
		GetWindowRect(hwnd, &rect);

		const bool classMatch = wcscmp(className, ExpectedMediaWindowClass) == 0;
		const bool nameMatch = IsMediaWindowTitle(title);
		if (classMatch && nameMatch)
		{
			++ctx->MatchCount;
		}

		++ctx->WindowCount;

		LOG_INFO(L"  Zoom window hwnd=0x%p pid=%lu visible=%d cloaked=%lu iconic=%d rect=[%ld,%ld,%ld,%ld] class='%ls' title='%ls'%ls",
			hwnd, pid, visible ? 1 : 0, cloaked, IsIconic(hwnd) ? 1 : 0,
			rect.left, rect.top, rect.right, rect.bottom,
			className, title,
			classMatch && nameMatch ? L" <-- MATCH" : (classMatch ? L" <-- class matches, title differs" : L""));

		return TRUE;
	}
}

/// <summary>
/// Logs every top-level window owned by a Zoom process, together with elevation details
/// for this process and each Zoom process. Used to diagnose "No Zoom meeting in progress"
/// on systems where the window name/class differ (e.g. localised Zoom UI or a new Zoom build).
/// </summary>
/// <param name="reason">Short description of why the diagnostic is being logged.</param>
void ZoomService::LogZoomTopLevelWindows(const wchar_t* reason)
{
	LOG_INFO(L"Zoom window diagnostics (%ls). Looking for class='%ls' title starting '%ls'. UI language=0x%04X",
		reason, ExpectedMediaWindowClass, ExpectedMediaWindowName, GetUserDefaultUILanguage());

	LOG_INFO(L"  ProjectorSwitch elevated: %ls", DescribeElevation(GetCurrentProcess()).c_str());

	const std::vector<DWORD> zoomPids = GetProcessIdsByName(ZoomProcessName);
	if (zoomPids.empty())
	{
		LOG_INFO(L"  No %ls processes found", ZoomProcessName.c_str());
		return;
	}

	for (const DWORD pid : zoomPids)
	{
		const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
		if (process == nullptr)
		{
			LOG_INFO(L"  Zoom pid=%lu: OpenProcess failed (error %lu)", pid, GetLastError());
			continue;
		}

		const CHandle processHandle(process);

		wchar_t path[MAX_PATH]{};
		DWORD pathLen = static_cast<DWORD>(std::size(path));
		if (!QueryFullProcessImageNameW(processHandle, 0, path, &pathLen))
		{
			path[0] = L'\0';
		}

		LOG_INFO(L"  Zoom pid=%lu elevated=%ls path='%ls'", pid, DescribeElevation(processHandle).c_str(), path);
	}

	EnumZoomWindowsContext ctx{ &zoomPids, 0, 0, 0 };
	EnumWindows(EnumZoomWindowsProc, reinterpret_cast<LPARAM>(&ctx));

	LOG_INFO(L"  %d Zoom top-level window(s) listed (%d hidden helper windows skipped), %d matching expected class and title",
		ctx.WindowCount, ctx.HiddenSkipped, ctx.MatchCount);
}

/// <summary>
/// Constructs a ZoomService object and initializes its member variables.
/// </summary>
/// <param name="automationService">Pointer to an AutomationService instance used by the ZoomService.</param>
/// <param name="processesService">Pointer to a ProcessesService instance used by the ZoomService.</param>
ZoomService::ZoomService(AutomationService* automationService, ProcessesService *processesService)
	: mediaWindowOriginalPosition_({ 0,0,0,0 })
	, mediaWindowWasMinimized_(false)
	, cachedDesktopWindow_(nullptr)
	, automationService_(automationService)
	, processesService_(processesService)	
{	
}

/// <summary>
/// Destroys the ZoomService object and releases associated resources.
/// </summary>
ZoomService::~ZoomService()
{
	if (cachedDesktopWindow_ != nullptr)
	{
		cachedDesktopWindow_->Release();
		cachedDesktopWindow_ = nullptr;
	}

	if (automationService_ != nullptr)
	{
		delete automationService_;
		automationService_ = nullptr;
	}

	if (processesService_ != nullptr)
	{
		delete processesService_;
		processesService_ = nullptr;
	}
}

/// <summary>
/// Toggles the display state of the Zoom media window, optionally using a fade effect.
/// Handles error conditions such as Zoom not running or the media window not being found.
/// </summary>
/// <returns>
/// A DisplayWindowResult object indicating whether the operation was successful
/// and containing an error message if it failed.
/// </returns>
DisplayWindowResult ZoomService::Toggle()
{
	DisplayWindowResult result;

	const FindWindowsResult findWindowsResult = FindMediaWindow();

	if (!findWindowsResult.BespokeErrorMsg.empty())
	{
		result.AllOk = false;
		result.ErrorMessage = findWindowsResult.BespokeErrorMsg;
		return result;
	}

	if (!findWindowsResult.IsRunning)
	{
		result.AllOk = false;
		result.ErrorMessage = L"Zoom is not running!";
		return result;
	}

	if (findWindowsResult.Element == nullptr || !findWindowsResult.FoundMediaWindow)
	{
		result.AllOk = false;
		result.ErrorMessage = L"Could not find Zoom media window!";
		return result;
	}

	const auto mediaMonitorRect = GetTargetMonitorRect();
	if (IsRectEmpty(&mediaMonitorRect))
	{
		result.AllOk = false;
		result.ErrorMessage = L"Could not find target monitor!";
		return result;
	}

	UIA_HWND uiaHwnd{};
	const HRESULT hrNativeHwnd = findWindowsResult.Element->get_CurrentNativeWindowHandle(&uiaHwnd);
	if (FAILED(hrNativeHwnd) || uiaHwnd == nullptr)
	{
		result.AllOk = false;
		result.ErrorMessage = L"Could not get native window handle for Zoom media window.";
		return result;
	}
	const HWND hwnd = static_cast<HWND>(uiaHwnd);
	if (!IsWindow(hwnd))
	{
		result.AllOk = false;
		result.ErrorMessage = L"Native window handle is not a valid window.";
		return result;
	}

	RECT mediaWindowPos;
	const HRESULT hrRect = findWindowsResult.Element->get_CurrentBoundingRectangle(&mediaWindowPos);
	if (FAILED(hrRect))
	{
		result.AllOk = false;
		result.ErrorMessage = L"Could not get position of Zoom media window.";
		return result;
	}

	const RECT targetRect = CalculateTargetRect(mediaMonitorRect, hwnd);

	if (EqualRect(&targetRect, &mediaWindowPos))
	{
		// already displayed
		InternalHide(hwnd);
	}
	else
	{
		mediaWindowWasMinimized_ = IsIconic(hwnd) != FALSE;
		mediaWindowOriginalPosition_ = mediaWindowPos;
		InternalDisplay(hwnd, targetRect);
	}

	return result;
}

/// <summary>
/// Retrieves the rectangle of the primary monitor, preferring the work area if available.
/// </summary>
/// <returns>
/// A RECT structure representing the work area of the primary monitor if it is not empty;
/// otherwise, the full monitor rectangle. Returns an empty RECT if no primary monitor
/// is found.
/// </returns>
RECT ZoomService::GetPrimaryMonitorRect()
{
	const MonitorService monitorService;

	const std::vector<MonitorData> monitorData = monitorService.GetMonitorsData();
	for (auto& i : monitorData)
	{
		if (i.IsPrimary)
		{
			if (IsRectEmpty(&i.WorkRect))
			{
				return i.MonitorRect;
			}

			return i.WorkRect;
		}
	}

	return RECT{};
}

/// <summary>
/// Calculates the target rectangle for a media window by adjusting the given monitor rectangle
/// to account for the window's non-client borders.
/// </summary>
/// <param name="mediaMonitorRect">The rectangle representing the area of the monitor where
/// the media window is displayed.</param>
/// <param name="mediaWindowHandle">The handle to the media window whose borders are to
/// be considered.</param>
/// <returns>
/// A RECT structure representing the adjusted rectangle that includes the window's borders.
/// </returns>
RECT ZoomService::CalculateTargetRect(const RECT mediaMonitorRect, const HWND mediaWindowHandle)
{
	RECT mediaWindowClientRect;
	GetClientRect(mediaWindowHandle, &mediaWindowClientRect);

	RECT mediaWindowRect;
	GetWindowRect(mediaWindowHandle, &mediaWindowRect);

	const auto clientWidth = mediaWindowClientRect.right - mediaWindowClientRect.left;
	const auto clientHeight = mediaWindowClientRect.bottom - mediaWindowClientRect.top;

	const auto windowWidth = mediaWindowRect.right - mediaWindowRect.left;
	const auto windowHeight = mediaWindowRect.bottom - mediaWindowRect.top;

	const auto xBorder = (windowWidth - clientWidth) / 2;
	const auto yBorder = (windowHeight - clientHeight) / 2;

	const RECT result
	{
		mediaMonitorRect.left - xBorder,
		mediaMonitorRect.top - yBorder,
		mediaMonitorRect.right + (xBorder * 2),
		mediaMonitorRect.bottom + (yBorder * 2)
	};

	return result;
}

/// <summary>
/// Hides or repositions the specified window, ensuring it is placed at a suitable location
/// if its original position is not set.
/// </summary>
/// <param name="windowHandle">Handle to the window to be hidden or repositioned.</param>
void ZoomService::InternalHide(const HWND windowHandle)
{
	// If it was originally minimized, minimize again, but make sure its normal position is on the primary monitor.
	if (mediaWindowWasMinimized_)
	{
		// Place the window's normal (restore) position on the primary monitor so future restores happen there.
		const RECT primaryMonitorRect = GetPrimaryMonitorRect();

		// ReSharper disable once CppInitializedValueIsAlwaysRewritten
		RECT restoreRect{};
		restoreRect.left = primaryMonitorRect.left + 10;
		restoreRect.top = primaryMonitorRect.top + 10;
		restoreRect.right = restoreRect.left + 450;
		restoreRect.bottom = restoreRect.top + 300;

		WINDOWPLACEMENT wp{};
		wp.length = sizeof(wp);
		if (GetWindowPlacement(windowHandle, &wp))
		{
			wp.showCmd = SW_SHOWNORMAL;               // define where it should restore to
			wp.rcNormalPosition = restoreRect;             // set restore rect on primary
			SetWindowPlacement(windowHandle, &wp);
		}

		// Drop out of topmost band before minimizing.
		SetWindowPos(
			windowHandle,
			HWND_NOTOPMOST,
			0, 0, 0, 0,
			SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING);

		ShowWindowAsync(windowHandle, SW_MINIMIZE);
		mediaWindowWasMinimized_ = false;
		return;
	}

	SetForegroundWindow(windowHandle);

	if (IsRectEmpty(&mediaWindowOriginalPosition_))
	{
		// fabricate a suitable location on the primary monitor
		const RECT primaryMonitorRect = GetPrimaryMonitorRect();

		mediaWindowOriginalPosition_.left = primaryMonitorRect.left + 10;
		mediaWindowOriginalPosition_.top = primaryMonitorRect.top + 10;
		mediaWindowOriginalPosition_.right = mediaWindowOriginalPosition_.left + 450;
		mediaWindowOriginalPosition_.bottom = mediaWindowOriginalPosition_.top + 300;
	}

	SetWindowPos(
		windowHandle,
		HWND_NOTOPMOST,
		mediaWindowOriginalPosition_.left,
		mediaWindowOriginalPosition_.top,
		mediaWindowOriginalPosition_.right - mediaWindowOriginalPosition_.left,
		mediaWindowOriginalPosition_.bottom - mediaWindowOriginalPosition_.top,
		SWP_NOCOPYBITS | SWP_NOSENDCHANGING | SWP_SHOWWINDOW);
}

/// <summary>
/// Force the specified window to the foreground, even if our process is not foreground. This
/// helps to ensure the Zoom window is on top of all other windows, even if another
/// topmost window has focus.
/// </summary>
/// <param name="windowHandle"></param>
void ZoomService::ForceZoomWindowForeground(const HWND windowHandle)
{
	const HWND fg = GetForegroundWindow();
	const DWORD thisThread = GetCurrentThreadId();
	const DWORD fgThread = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
	const DWORD targetThread = GetWindowThreadProcessId(windowHandle, nullptr);

	struct AttachGuard  // NOLINT(cppcoreguidelines-special-member-functions, clang-diagnostic-padded)
	{
		DWORD Current{};
		DWORD ForegroundThread{};
		DWORD TargetThread{};
		bool AttachedForeground{ false };
		bool AttachedTarget{ false };

		~AttachGuard()
		{
			if (AttachedTarget)
			{
				AttachThreadInput(Current, TargetThread, FALSE);
			}

			if (AttachedForeground)
			{
				AttachThreadInput(Current, ForegroundThread, FALSE);
			}
		}
	} guard{ thisThread, fgThread, targetThread };

	if (fgThread && (fgThread != thisThread))
	{
		guard.AttachedForeground = AttachThreadInput(thisThread, fgThread, TRUE) != FALSE;
	}

	if (targetThread && (targetThread != thisThread))
	{
		guard.AttachedTarget = AttachThreadInput(thisThread, targetThread, TRUE) != FALSE;
	}

	BringWindowToTop(windowHandle);
	SetForegroundWindow(windowHandle);

	// Assert z-order again without moving/sizing.
	SetWindowPos(
		windowHandle,
		HWND_TOPMOST,
		0, 0, 0, 0,
		SWP_NOMOVE | SWP_NOSIZE | SWP_NOOWNERZORDER | SWP_NOSENDCHANGING);
}

/// <summary>
/// Displays a window at a specified position and size with a smooth fade-in animation, handling DWM
/// transitions and window cloaking for a seamless visual effect.
/// </summary>
/// <param name="windowHandle">Handle to the window to be displayed and animated.</param>
/// <param name="targetRect">The target rectangle specifying the desired position and size
/// of the window, in screen coordinates.</param>
void ZoomService::InternalDisplay(const HWND windowHandle, const RECT targetRect)
{
	if (!IsWindow(windowHandle))
	{
		return;
	}

	const int width = targetRect.right - targetRect.left;
	const int height = targetRect.bottom - targetRect.top;

	// Disable DWM transitions (min/restore/max animations) during our manual animation.
	BOOL disableTransitions = TRUE;
	DwmSetWindowAttribute(windowHandle, DWMWA_TRANSITIONS_FORCEDISABLED, &disableTransitions, sizeof(disableTransitions));

	// If minimized, restore first so SetWindowPos will take effect correctly.
	if (IsIconic(windowHandle))
	{
		ShowWindowAsync(windowHandle, SW_RESTORE);

		// Wait briefly for the window to leave the iconic state.
		DWORD waited = 0;
		constexpr DWORD maxWaitMs = 500;
		while (IsIconic(windowHandle) && waited < maxWaitMs)
		{
			Sleep(10);
			waited += 10;
		}
	}

	// Cloak to avoid intermediate frames while moving/sizing (Win8+). Fallback to hide.
	const bool canCloak = SUCCEEDED(DwmSetWindowAttribute(windowHandle, DWMWA_CLOAK, &disableTransitions, sizeof(disableTransitions)));
	if (!canCloak)
	{
		ShowWindow(windowHandle, SW_HIDE);
	}

	// Reposition/resize while hidden/cloaked.
	SetWindowPos(
		windowHandle,
		HWND_TOPMOST,
		targetRect.left,
		targetRect.top,
		width,
		height,
		SWP_NOCOPYBITS | SWP_NOSENDCHANGING | SWP_NOACTIVATE);

	// Prepare fade-in: temporarily apply layered style and set alpha to 0.
	const LONG_PTR exStyle = GetWindowLongPtr(windowHandle, GWL_EXSTYLE);
	const bool hadLayered = (exStyle & WS_EX_LAYERED) != 0;
	if (!hadLayered)
	{
		SetWindowLongPtr(windowHandle, GWL_EXSTYLE, exStyle | WS_EX_LAYERED);
	}

	// If SetLayeredWindowAttributes fails, we'll still show without fade.
	const BOOL setAlpha0Ok = SetLayeredWindowAttributes(windowHandle, 0, 0 /* alpha */, LWA_ALPHA);

	// Uncloak or show and allow activation (no NOACTIVATE) so we can become topmost of the topmost band.
	if (canCloak)
	{
		constexpr BOOL uncloak = FALSE;
		DwmSetWindowAttribute(windowHandle, DWMWA_CLOAK, &uncloak, sizeof(uncloak));
		ShowWindow(windowHandle, SW_SHOW);
	}
	else
	{
		ShowWindow(windowHandle, SW_SHOW);
	}

	ForceZoomWindowForeground(windowHandle);

	// If alpha was set successfully, animate to full opacity.
	if (setAlpha0Ok)
	{
		const ULONGLONG start = GetTickCount64();
		BYTE alpha;

		do
		{
			constexpr DWORD durationMs = 300;
			const ULONGLONG elapsed = GetTickCount64() - start;
			const ULONGLONG scaled = (elapsed >= durationMs) ? 255 : (elapsed * 255u) / durationMs;
			alpha = static_cast<BYTE>(scaled);
			SetLayeredWindowAttributes(windowHandle, 0, alpha, LWA_ALPHA);
			if (alpha < 255)
			{
				Sleep(10); // yield a bit for smoothness
			}
		} while (alpha < 255);

		// Return window to its original style if we added WS_EX_LAYERED.
		if (!hadLayered)
		{
			// Ensure fully opaque before removing the layered style.
			SetLayeredWindowAttributes(windowHandle, 0, 255, LWA_ALPHA);
			SetWindowLongPtr(windowHandle, GWL_EXSTYLE, exStyle);
		}
	}

	// Ensure a clean repaint after showing.
	RedrawWindow(windowHandle, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);

	// Re-enable DWM transitions.
	disableTransitions = FALSE;
	DwmSetWindowAttribute(windowHandle, DWMWA_TRANSITIONS_FORCEDISABLED, &disableTransitions, sizeof(disableTransitions));
}

/// <summary>
/// Retrieves the rectangle of the target monitor as specified in the settings.
/// </summary>
/// <returns>
/// A RECT structure representing the area of the selected monitor.
/// </returns>
RECT ZoomService::GetTargetMonitorRect()
{
	const SettingsService settingsService;
	return settingsService.LoadSelectedMonitorRect();
}

/// <summary>
/// Attempts to locate the Zoom media window and returns the result, including status and
/// any found elements.
/// </summary>
/// <returns>
/// A FindWindowsResult structure containing information about whether the desktop and Zoom
/// media window were found, if Zoom is running, and any error messages.
/// </returns>
FindWindowsResult ZoomService::FindMediaWindow()
{
	FindWindowsResult result;

	if (automationService_ == nullptr)
	{
		result.BespokeErrorMsg = L"AutomationService is not initialized.";
		return result;
	}

	if (cachedDesktopWindow_ == nullptr)
	{
		IUIAutomationElement* desktop = automationService_->DesktopElement();
		if (desktop == nullptr)
		{
			result.BespokeErrorMsg = L"Failed to get Desktop Element.";
			return result;
		}	

		cachedDesktopWindow_ = desktop;
	}

	result.FoundDesktop = true;

	const std::vector<std::unique_ptr<void, HandleDeleter>> zoomProcesses = 
		processesService_->GetProcessesByName(ZoomProcessName);

	if (zoomProcesses.empty())
	{
		result.BespokeErrorMsg = L"Zoom process not found.";
		return result;
	}

	result.IsRunning = true;

	std::wstring locateError;
	IUIAutomationElement* mediaWindow = LocateZoomMediaWindow(locateError);
	if (mediaWindow != nullptr)
	{
		result.Element = mediaWindow;
		result.FoundMediaWindow = true;
	}
	else
	{
		// Zoom processes are running but no media window was found.
		// An empty locateError means no matching windows existed (no active meeting).
		// A non-empty locateError carries a more specific reason (e.g. version mismatch,
		// ambiguous candidates).
		result.BespokeErrorMsg = locateError.empty() ? L"No Zoom meeting in progress." : locateError;
		OutputDebugString(L"Could not get Zoom window!\n");
		LOG_WARN(L"Could not locate Zoom media window: %ls", result.BespokeErrorMsg.c_str());
		LogZoomTopLevelWindows(L"media window not found");
	}

	return result;
}

/// <summary>
/// Attempts to locate the Zoom media window by finding all top-level windows with the expected
/// class whose title starts with "Zoom Meeting", then identifying the media window among them.
/// </summary>
/// <param name="errorMsg">Receives a description of why the window could not be found, if applicable.</param>
/// <returns>An IUIAutomationElement representing the Zoom media window, or nullptr if not found.</returns>
IUIAutomationElement* ZoomService::LocateZoomMediaWindow(std::wstring& errorMsg) const
{
	if (cachedDesktopWindow_ == nullptr)
	{
		return nullptr;
	}

	// Find the Zoom media window by searching for the specific class name, then filtering by title.
	// The class name and title may vary based on the Zoom version and configuration!

	IUIAutomation* pAutomation = automationService_->GetAutomationInterface();

	VariantWrapper varClassName;
	varClassName.SetString(ExpectedMediaWindowClass);

	IUIAutomationCondition* classNameCondition;
	pAutomation->CreatePropertyCondition(UIA_ClassNamePropertyId, *varClassName, &classNameCondition);
	AutomationConditionWrapper classNameConditionWrapper(classNameCondition);

	// get all desktop child windows matching the class condition - there may be several
	// (including hidden "Zoom Workplace" windows when no meeting is running)
	IUIAutomationElementArray* foundElements = nullptr;
	const HRESULT hrFindAll = cachedDesktopWindow_->FindAll(TreeScope_Children, classNameConditionWrapper.GetCondition(), &foundElements);

	if (FAILED(hrFindAll) || foundElements == nullptr)
	{
		// FindAll failure suggests an incompatible Zoom version changed the window class/name.
		errorMsg = L"Zoom version not supported.";
		return nullptr;
	}

	int elementCount = 0;
	foundElements->get_Length(&elementCount);

	// Keep only windows whose title starts with "Zoom Meeting". Zoom changes the title in some
	// states, e.g. to "Zoom Meeting Info" after "Leave computer audio", so an exact match fails.
	std::vector<IUIAutomationElement*> candidates;
	for (int i = 0; i < elementCount; ++i)
	{
		IUIAutomationElement* element = nullptr;
		if (FAILED(foundElements->GetElement(i, &element)) || element == nullptr)
		{
			continue;
		}

		BSTR name = nullptr;
		const bool titleMatches = SUCCEEDED(element->get_CurrentName(&name)) && IsMediaWindowTitle(name);
		SysFreeString(name);

		if (titleMatches)
		{
			candidates.push_back(element);
		}
		else
		{
			element->Release();
		}
	}

	foundElements->Release();

	IUIAutomationElement* result = nullptr;

	if (candidates.empty())
	{
		// No matching windows — leave errorMsg empty so the caller can set the right message
		// based on whether Zoom processes were found (no meeting) or not (not running).
	}
	else if (candidates.size() == 1)
	{
		// If only one window found, assume it's the media window
		result = candidates[0];
		result->AddRef();
	}
	else
	{
		// Multiple windows found - need to identify which is the main window
		result = IdentifyFromMultipleCandidates(candidates, pAutomation, errorMsg);
	}

	for (IUIAutomationElement* candidate : candidates)
	{
		candidate->Release();
	}

	return result;
}

// we have found multiple windows matching the name/class, so we need to identify which one is the media window.
// We choose the window which has a single "Zoom Video Container" descendant, as the main window has a "Gallery Video" pane
// instead of a "Zoom Video Container" descendant when the meeting is in gallery view and there is more than 1 participant.
// The candidates remain owned by the caller; the returned element (if any) carries its own reference.
IUIAutomationElement* ZoomService::IdentifyFromMultipleCandidates(
	const std::vector<IUIAutomationElement*>& candidates, IUIAutomation* pAutomation,
	std::wstring& errorMsg)
{
	VariantWrapper varVideoContainerClass;
	varVideoContainerClass.SetString(L"VideoContainerWndClass");

	IUIAutomationCondition* videoContainerCondition = nullptr;
	pAutomation->CreatePropertyCondition(UIA_ClassNamePropertyId, *varVideoContainerClass, &videoContainerCondition);
	AutomationConditionWrapper videoContainerConditionWrapper(videoContainerCondition);

	IUIAutomationElement* mediaWindow = nullptr;

	for (IUIAutomationElement* currentElement : candidates)
	{
		IUIAutomationElementArray* containers = nullptr;
		int containerCount = 0;
		const HRESULT hr = currentElement->FindAll(
			TreeScope_Descendants, videoContainerConditionWrapper.GetCondition(), &containers);

		if (SUCCEEDED(hr) && containers != nullptr)
		{
			containers->get_Length(&containerCount);
			containers->Release();
		}

		if (containerCount == 1)
		{
			if (mediaWindow != nullptr)
			{
				// More than one candidate has exactly one video container. This is likely because there is only 1 person on the conference.
				// In this case, the main window and the settings window are indistinguishable by our criteria, so we cannot reliably identify
				// the media window.
				errorMsg = L"Only one person on conference.";
				return nullptr;
			}
			mediaWindow = currentElement;
		}
	}

	if (mediaWindow == nullptr)
	{
		errorMsg = L"Could not identify Zoom media window.";
		return nullptr;
	}

	mediaWindow->AddRef();
	return mediaWindow;
}
