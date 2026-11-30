#pragma once
#include <windows.h>
#include <string>

namespace updater {

struct UpdateInfo {
    bool available = false;
    std::wstring version;
    std::wstring url;
};

void CheckAsync(HWND notifyWnd, UINT notifyMsg, const wchar_t* repoSlug,
                const wchar_t* regKey, int curMajor, int curMinor, int curPatch,
                int intervalDays = 3, bool force = false);

UpdateInfo LatestResult();

}  // namespace updater
