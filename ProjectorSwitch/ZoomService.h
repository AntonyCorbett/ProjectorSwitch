#pragma once
#include "AutomationService.h"
#include "FindWindowsResult.h"
#include "ProcessesService.h"
#include "DisplayWindowResult.h"
#include <vector>

class ZoomService  // NOLINT(cppcoreguidelines-special-member-functions)
{
public:
	ZoomService(AutomationService *automationService, ProcessesService *processesService);
	~ZoomService();

	DisplayWindowResult Toggle();

	// Logs every top-level window owned by a Zoom process (class, title, visibility),
	// plus elevation info, to help diagnose why the media window cannot be found.
	static void LogZoomTopLevelWindows(const wchar_t* reason);

private:
	RECT mediaWindowOriginalPosition_;
	bool mediaWindowWasMinimized_;
	IUIAutomationElement* cachedDesktopWindow_;	
	AutomationService* automationService_;
	ProcessesService* processesService_;		
		
	FindWindowsResult FindMediaWindow();
	IUIAutomationElement* LocateZoomMediaWindow(std::wstring& errorMsg) const;
	void InternalHide(HWND windowHandle);

	static RECT GetTargetMonitorRect();
	static RECT GetPrimaryMonitorRect();
	static RECT CalculateTargetRect(RECT mediaMonitorRect, HWND mediaWindowHandle);
	static void InternalDisplay(HWND windowHandle, RECT targetRect);
	static void ForceZoomWindowForeground(const HWND windowHandle);
	static IUIAutomationElement* IdentifyFromMultipleCandidates(
		const std::vector<IUIAutomationElement*>& candidates, IUIAutomation* pAutomation,
		std::wstring& errorMsg);
};

