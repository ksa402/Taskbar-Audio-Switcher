#pragma once
#include <windows.h>
#include "audio.h"

namespace picker_ui {

void Show(HINSTANCE inst, HWND parentNotify, RECT anchorRect, bool lightApps, AppLang lang);
void Close();
bool IsOpen();
void RefreshIfOpen(bool lightApps, AppLang lang);

}  // namespace picker_ui
