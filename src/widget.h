#pragma once
#include <windows.h>
#include <string>
#include "audio.h"

namespace widget {

// clickMsg wParam:
//   0 = open picker (wParam=0, lParam=0)
//   1 = context menu (lParam = packed screen POINT)
bool Create(HINSTANCE inst, HWND notifyWnd, UINT clickMsg, bool lightTheme);
void Destroy();
bool Alive();
void Refresh();
void SetLanguage(AppLang lang);
void SetLightTheme(bool light);
void SetUpdateAvailable(const std::wstring& version);
void SetBackground(bool on);
void SetShowLabels(bool on);
void SetShowMicMeter(bool on);
void SetMicLevel(float level);
void SetMoveMode(bool on);
bool IsMoveMode();
bool Reposition();
HWND LastClickedWnd();
RECT AnchorScreenRect();

}  // namespace widget
