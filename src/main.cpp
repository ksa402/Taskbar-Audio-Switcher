#include <windows.h>
#include <commctrl.h>
#include <objbase.h>
#include <shellapi.h>
#include <uxtheme.h>
#include <string>

#include "audio.h"
#include "picker_ui.h"
#include "updater.h"
#include "addon.h"
#include "widget.h"
#include "monitors.h"

namespace {

constexpr UINT WM_WIDGET_CLICK = WM_APP + 10;
constexpr UINT WM_AUDIO_CHANGED = WM_APP + 11;
constexpr UINT WM_UPDATE_RESULT = WM_APP + 12;
constexpr UINT_PTR TIMER_REPOSITION = 1;
constexpr UINT_PTR TIMER_UPDATE_CHECK = 2;
constexpr UINT_PTR TIMER_MIC_METER = 3;
constexpr UINT_PTR TIMER_ENFORCE_SINGLE = 4;

enum MenuId : UINT {
    ID_UPDATE_NOW = 90,
    ID_MANAGE_DEVICES = 100,
    ID_REORDER_MODE,
    ID_MOVE_MODE,
    ID_SINGLE_MIC,
    ID_SINGLE_SPEAKER,
    ID_SHOW_LABELS,
    ID_SHOW_MIC_METER,
    ID_WIDGET_BACKGROUND,
    ID_LANG_EN,
    ID_LANG_AR,
    ID_AUTOSTART,
    ID_CHECK_UPDATES,
    ID_EXIT,
    ID_MONITOR_BASE = 200  // 200 = all screens, 201.. = each screen
};

const wchar_t* kAppName = L"Taskbar Audio Switcher";
const wchar_t* kWndClass = L"AudioSwitcherHostWnd";
const wchar_t* kRunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
const wchar_t* kRunValue = L"TaskbarAudioSwitcher";
const wchar_t* kSettingsKey = L"Software\\TaskbarAudioSwitcher";

HINSTANCE g_inst = nullptr;
HWND g_hwnd = nullptr;
UINT g_taskbarCreatedMsg = 0;
bool g_lightTaskbar = false;
bool g_lightApps = false;
bool g_widgetBackground = false;
bool g_showLabels = true;
bool g_showMicMeter = false;
float g_smoothMicLevel = 0.0f;
float g_lastPaintedLevel = -1.0f;
AppLang g_lang = AppLang::English;
updater::UpdateInfo g_updateInfo;

bool ReadPersonalizeBool(const wchar_t* valueName, bool defaultVal) {
    DWORD v = defaultVal ? 1 : 0, sz = sizeof(v);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     valueName, RRF_RT_REG_DWORD, nullptr, &v, &sz) == ERROR_SUCCESS) {
        return v != 0;
    }
    return defaultVal;
}

void ApplyMenuTheme(bool light) {
    using SetPreferredAppModeFn = int(WINAPI*)(int);
    using FlushMenuThemesFn = void(WINAPI*)();
    static HMODULE ux = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    static auto setMode = ux ? (SetPreferredAppModeFn)GetProcAddress(ux, MAKEINTRESOURCEA(135)) : nullptr;
    static auto flush = ux ? (FlushMenuThemesFn)GetProcAddress(ux, MAKEINTRESOURCEA(136)) : nullptr;
    if (setMode) setMode(light ? 3 : 2);
    if (flush) flush();
}

std::wstring ExePath() {
    wchar_t p[MAX_PATH]{};
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    return p;
}

bool LoadBoolSetting(const wchar_t* name, bool defaultVal) {
    DWORD v = defaultVal ? 1 : 0, sz = sizeof(v);
    RegGetValueW(HKEY_CURRENT_USER, kSettingsKey, name, RRF_RT_REG_DWORD, nullptr, &v, &sz);
    return v != 0;
}

void SaveBoolSetting(const wchar_t* name, bool on) {
    DWORD v = on ? 1 : 0;
    RegSetKeyValueW(HKEY_CURRENT_USER, kSettingsKey, name, REG_DWORD, &v, sizeof(v));
}

AppLang LoadLanguageSetting() {
    DWORD v = 0, sz = sizeof(v);
    if (RegGetValueW(HKEY_CURRENT_USER, kSettingsKey, L"Language", RRF_RT_REG_DWORD, nullptr, &v, &sz) == ERROR_SUCCESS) {
        return (v == 1) ? AppLang::Arabic : AppLang::English;
    }
    return (PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_ARABIC) ? AppLang::Arabic : AppLang::English;
}

void SaveLanguageSetting(AppLang lang) {
    DWORD v = (lang == AppLang::Arabic) ? 1 : 0;
    RegSetKeyValueW(HKEY_CURRENT_USER, kSettingsKey, L"Language", REG_DWORD, &v, sizeof(v));
}

bool StartupApprovedDisabled() {
    BYTE buf[16]{};
    DWORD sz = sizeof(buf);
    if (RegGetValueW(HKEY_CURRENT_USER,
                     L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run",
                     kRunValue, RRF_RT_REG_BINARY, nullptr, buf, &sz) == ERROR_SUCCESS && sz >= 1) {
        return (buf[0] == 0x03);
    }
    return false;
}

void ClearStartupApproved() {
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run",
                      0, KEY_SET_VALUE, &k) == ERROR_SUCCESS) {
        RegDeleteValueW(k, kRunValue);
        RegCloseKey(k);
    }
}

bool AutostartEnabled() {
    if (StartupApprovedDisabled()) return false;
    wchar_t buf[MAX_PATH * 2]{};
    DWORD sz = sizeof(buf);
    if (RegGetValueW(HKEY_CURRENT_USER, kRunKey, kRunValue, RRF_RT_REG_SZ, nullptr, buf, &sz) != ERROR_SUCCESS)
        return false;
    std::wstring val(buf);
    if (val.size() >= 2 && val.front() == L'"' && val.back() == L'"') val = val.substr(1, val.size() - 2);
    return _wcsicmp(val.c_str(), ExePath().c_str()) == 0;
}

void SetAutostart(bool on) {
    SaveBoolSetting(addon::AutostartValue(ExePath()), on);
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS) return;
    if (on) {
        std::wstring v = L"\"" + ExePath() + L"\"";
        DWORD bytes = static_cast<DWORD>((v.size() + 1) * sizeof(wchar_t));
        RegSetValueExW(k, kRunValue, 0, REG_SZ, reinterpret_cast<const BYTE*>(v.c_str()), bytes);
        ClearStartupApproved();
    } else {
        RegDeleteValueW(k, kRunValue);
    }
    RegCloseKey(k);
}

// Something else can delete our Run entry while the app is running: an installer that recreates the whole
// Run key, or a cleanup tool. Put it back, so the app still starts with Windows next time. Only the user's
// own choice in our menu (AutostartWanted) turns it off; a block set in Task Manager is left alone.
void KeepAutostartEntry() {
    static ULONGLONG last = 0;
    ULONGLONG now = GetTickCount64();
    if (last && now - last < 60000) return;
    last = now;
    if (!LoadBoolSetting(addon::AutostartValue(ExePath()), !addon::Installed(ExePath()))) return;
    wchar_t buf[MAX_PATH * 2]{};
    DWORD sz = sizeof(buf);
    if (RegGetValueW(HKEY_CURRENT_USER, kRunKey, kRunValue, RRF_RT_REG_SZ, nullptr, buf, &sz) == ERROR_SUCCESS) {
        std::wstring val(buf);
        if (val.size() >= 2 && val.front() == L'"' && val.back() == L'"') val = val.substr(1, val.size() - 2);
        if (_wcsicmp(val.c_str(), ExePath().c_str()) == 0) return;
    }
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS) return;
    std::wstring v = L"\"" + ExePath() + L"\"";
    RegSetValueExW(k, kRunValue, 0, REG_SZ, reinterpret_cast<const BYTE*>(v.c_str()), static_cast<DWORD>((v.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(k);
}

void UpdateTheme() {
    g_lightTaskbar = ReadPersonalizeBool(L"SystemUsesLightTheme", false);
    g_lightApps = ReadPersonalizeBool(L"AppsUseLightTheme", false);
    ApplyMenuTheme(g_lightApps);
    widget::SetLightTheme(g_lightTaskbar);
    picker_ui::RefreshIfOpen(g_lightApps, g_lang);
}

void ShowContextMenu(POINT pt) {
    bool ar = (g_lang == AppLang::Arabic);
    HMENU m = CreatePopupMenu();
    if (g_updateInfo.available) {
        std::wstring upd = ar ? (L"تحديث متوفر: " + g_updateInfo.version + L" (اضغط للتنزيل)")
                              : (L"Update Available: " + g_updateInfo.version + L" (Click to download)");
        AppendMenuW(m, MF_STRING, ID_UPDATE_NOW, upd.c_str());
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    }
    AppendMenuW(m, MF_STRING, ID_MANAGE_DEVICES,
                ar ? L"إدارة السماعات والمايكات والاختصارات..." : L"Manage Speakers, Microphones && Labels...");
    AppendMenuW(m, MF_STRING | (audio::IsReorderMode() ? MF_CHECKED : 0), ID_REORDER_MODE,
                ar ? L"وضع التحرير (سحب لترتيب الأيقونات)" : L"Edit mode (Drag to reorder)");
    AppendMenuW(m, MF_STRING | (widget::IsMoveMode() ? MF_CHECKED : 0), ID_MOVE_MODE,
                ar ? L"تحريك الأداة على شريط المهام (سحب)" : L"Edit mode (Drag to move widget)");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (audio::IsSingleDeviceMode(DeviceKind::Mic) ? MF_CHECKED : 0), ID_SINGLE_MIC,
                ar ? L"مايك واحد فقط لكل البرامج (إخفاء الباقي)" : L"Only one microphone for all apps (hide the rest)");
    AppendMenuW(m, MF_STRING | (audio::IsSingleDeviceMode(DeviceKind::Speaker) ? MF_CHECKED : 0), ID_SINGLE_SPEAKER,
                ar ? L"سماعة واحدة فقط لكل البرامج (إخفاء الباقي)" : L"Only one speaker for all apps (hide the rest)");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (g_showLabels ? MF_CHECKED : 0), ID_SHOW_LABELS,
                ar ? L"إظهار الاختصار بجانب الأيقونة" : L"Show labels next to icons");
    AppendMenuW(m, MF_STRING | (g_showMicMeter ? MF_CHECKED : 0), ID_SHOW_MIC_METER,
                ar ? L"إظهار مستوى صوت المايك" : L"Show mic level meter");
    AppendMenuW(m, MF_STRING | (g_widgetBackground ? MF_CHECKED : 0), ID_WIDGET_BACKGROUND,
                ar ? L"إظهار خلفية الشريط" : L"Show background");
    std::vector<monitors::Entry> screens = monitors::AddMenu(m, ID_MONITOR_BASE, ar);
    AppendMenuW(m, MF_STRING | (AutostartEnabled() ? MF_CHECKED : 0), ID_AUTOSTART,
                ar ? L"التشغيل مع ويندوز" : L"Start with Windows");

    HMENU langMenu = CreatePopupMenu();
    AppendMenuW(langMenu, MF_STRING | (!ar ? MF_CHECKED : 0), ID_LANG_EN, L"English");
    AppendMenuW(langMenu, MF_STRING | (ar ? MF_CHECKED : 0), ID_LANG_AR, L"العربية");
    AppendMenuW(m, MF_POPUP, reinterpret_cast<UINT_PTR>(langMenu), ar ? L"اللغة / Language" : L"Language");

    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, ID_CHECK_UPDATES, ar ? L"التحقق من التحديثات..." : L"Check for Updates...");
    AppendMenuW(m, MF_STRING, ID_EXIT, ar ? L"خروج" : L"Exit");

    SetForegroundWindow(g_hwnd);
    UINT cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, pt.x, pt.y, 0, g_hwnd, nullptr);
    DestroyMenu(m);

    if (monitors::HandleMenu(cmd, ID_MONITOR_BASE, screens, kSettingsKey)) {
        picker_ui::Close();
        widget::Reposition();
        return;
    }

    switch (cmd) {
        case ID_UPDATE_NOW:
            if (!g_updateInfo.url.empty()) {
                ShellExecuteW(nullptr, L"open", g_updateInfo.url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
            break;
        case ID_MANAGE_DEVICES:
            picker_ui::Show(g_inst, g_hwnd, widget::AnchorScreenRect(), g_lightApps, g_lang);
            break;
        case ID_REORDER_MODE:
            if (!audio::IsReorderMode()) widget::SetMoveMode(false);
            audio::SetReorderMode(!audio::IsReorderMode());
            widget::Refresh();
            break;
        case ID_MOVE_MODE:
            if (!widget::IsMoveMode()) audio::SetReorderMode(false);
            widget::SetMoveMode(!widget::IsMoveMode());
            break;
        case ID_SINGLE_MIC:
        case ID_SINGLE_SPEAKER: {
            DeviceKind kind = (cmd == ID_SINGLE_MIC) ? DeviceKind::Mic : DeviceKind::Speaker;
            bool on = !audio::IsSingleDeviceMode(kind);
            if (!audio::SetSingleDeviceMode(kind, on)) {
                MessageBoxW(nullptr,
                            ar ? L"رفض ويندوز إخفاء الأجهزة الأخرى، فلم يُفعَّل الخيار."
                               : L"Windows refused to hide the other devices, so the option was not turned on.",
                            kAppName, MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
            }
            widget::Refresh();
            widget::Reposition();
            picker_ui::RefreshIfOpen(g_lightApps, g_lang);
            break;
        }
        case ID_SHOW_LABELS:
            g_showLabels = !g_showLabels;
            SaveBoolSetting(L"ShowLabels", g_showLabels);
            widget::SetShowLabels(g_showLabels);
            widget::Reposition();
            break;
        case ID_SHOW_MIC_METER:
            g_showMicMeter = !g_showMicMeter;
            SaveBoolSetting(L"ShowMicMeter", g_showMicMeter);
            g_smoothMicLevel = 0.0f;
            g_lastPaintedLevel = -1.0f;
            if (g_showMicMeter) {
                SetTimer(g_hwnd, TIMER_MIC_METER, 75, nullptr);
            } else {
                KillTimer(g_hwnd, TIMER_MIC_METER);
                audio::ReleaseMicMeter();
            }
            widget::SetShowMicMeter(g_showMicMeter);
            widget::Reposition();
            break;
        case ID_WIDGET_BACKGROUND:
            g_widgetBackground = !g_widgetBackground;
            SaveBoolSetting(L"WidgetBackground", g_widgetBackground);
            widget::SetBackground(g_widgetBackground);
            break;
        case ID_AUTOSTART:
            SetAutostart(!AutostartEnabled());
            break;
        case ID_CHECK_UPDATES:
            updater::CheckAsync(g_hwnd, WM_UPDATE_RESULT, L"ksa402/Taskbar-Audio-Switcher",
                                kSettingsKey, 1, 0, 15, 3, true);
            break;
        case ID_LANG_EN:
            g_lang = AppLang::English;
            SaveLanguageSetting(g_lang);
            widget::SetLanguage(g_lang);
            picker_ui::RefreshIfOpen(g_lightApps, g_lang);
            break;
        case ID_LANG_AR:
            g_lang = AppLang::Arabic;
            SaveLanguageSetting(g_lang);
            widget::SetLanguage(g_lang);
            picker_ui::RefreshIfOpen(g_lightApps, g_lang);
            break;
        case ID_EXIT:
            PostQuitMessage(0);
            break;
    }
}

LRESULT CALLBACK HostProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (g_taskbarCreatedMsg && msg == g_taskbarCreatedMsg) {
        widget::Create(g_inst, h, WM_WIDGET_CLICK, g_lightTaskbar);
        widget::SetLanguage(g_lang);
        widget::SetBackground(g_widgetBackground);
        widget::SetShowLabels(g_showLabels);
        return 0;
    }

    switch (msg) {
        case WM_WIDGET_CLICK:
            if (wp == 0) {
                picker_ui::Show(g_inst, h, widget::AnchorScreenRect(), g_lightApps, g_lang);
            } else if (wp == 1) {
                POINT pt{ static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp)) };
                ShowContextMenu(pt);
            }
            return 0;
        case WM_AUDIO_CHANGED:
            // A device was plugged in, removed or made default elsewhere: re-apply single-device
            // mode shortly, once the burst of change notifications has settled.
            if (audio::IsSingleDeviceMode(DeviceKind::Mic) || audio::IsSingleDeviceMode(DeviceKind::Speaker)) {
                SetTimer(h, TIMER_ENFORCE_SINGLE, 400, nullptr);
            }
            audio::RefreshDevices();
            widget::Refresh();
            widget::Reposition();
            picker_ui::RefreshIfOpen(g_lightApps, g_lang);
            return 0;
        case WM_UPDATE_RESULT:
            g_updateInfo = updater::LatestResult();
            if (g_updateInfo.available) {
                widget::SetUpdateAvailable(g_updateInfo.version);
                // Checked from the menu: say so, like the other taskbar apps do.
                if (lp == 1 && !g_updateInfo.url.empty()) {
                    bool ar = (g_lang == AppLang::Arabic);
                    std::wstring msgText = ar
                        ? (L"يتوفر إصدار جديد (" + g_updateInfo.version + L") على GitHub.\nهل تريد فتح صفحة التحميل؟")
                        : (L"A new version (" + g_updateInfo.version + L") is available on GitHub.\nOpen download page?");
                    if (MessageBoxW(nullptr, msgText.c_str(), kAppName,
                                    MB_YESNO | MB_ICONINFORMATION | MB_SETFOREGROUND |
                                        (ar ? (MB_RTLREADING | MB_RIGHT) : 0)) == IDYES) {
                        ShellExecuteW(nullptr, L"open", g_updateInfo.url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                    }
                }
            } else if (lp == 1) {
                bool ar = (g_lang == AppLang::Arabic);
                MessageBoxW(nullptr,
                            ar ? L"أنت تستخدم أحدث إصدار بالفعل." : L"You are already using the latest version.",
                            kAppName, MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
            }
            return 0;
        case WM_SETTINGCHANGE:
            UpdateTheme();
            return 0;
        case WM_TIMER:
            if (wp == TIMER_REPOSITION) {
                KeepAutostartEntry();
                if (!widget::Alive()) {
                    widget::Create(g_inst, h, WM_WIDGET_CLICK, g_lightTaskbar);
                    widget::SetLanguage(g_lang);
                    widget::SetBackground(g_widgetBackground);
                    widget::SetShowLabels(g_showLabels);
                    widget::SetShowMicMeter(g_showMicMeter);
                    if (g_updateInfo.available) widget::SetUpdateAvailable(g_updateInfo.version);
                } else {
                    widget::Reposition();
                }
            } else if (wp == TIMER_ENFORCE_SINGLE) {
                KillTimer(h, TIMER_ENFORCE_SINGLE);
                audio::EnforceSingleDeviceMode();
                audio::RefreshDevices();
                widget::Refresh();
                widget::Reposition();
                picker_ui::RefreshIfOpen(g_lightApps, g_lang);
            } else if (wp == TIMER_UPDATE_CHECK) {
                updater::CheckAsync(h, WM_UPDATE_RESULT, L"ksa402/Taskbar-Audio-Switcher",
                                    kSettingsKey, 1, 0, 15, 3, false);
            } else if (wp == TIMER_MIC_METER && g_showMicMeter) {
                float peak = audio::GetDefaultMicPeak();
                if (peak > g_smoothMicLevel) {
                    g_smoothMicLevel = peak;
                } else {
                    g_smoothMicLevel = g_smoothMicLevel * 0.72f + peak * 0.28f;
                }
                if (g_smoothMicLevel < 0.01f) g_smoothMicLevel = 0.0f;
                if (g_lastPaintedLevel < 0.0f ||
                    (g_smoothMicLevel > g_lastPaintedLevel + 0.015f) ||
                    (g_lastPaintedLevel > g_smoothMicLevel + 0.015f) ||
                    (g_smoothMicLevel == 0.0f && g_lastPaintedLevel > 0.0f)) {
                    g_lastPaintedLevel = g_smoothMicLevel;
                    widget::SetMicLevel(g_smoothMicLevel);
                }
            }
            return 0;
        case WM_DESTROY:
            picker_ui::Close();
            widget::Destroy();
            audio::ReleaseSingleDeviceMode();
            audio::Shutdown();
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(h, msg, wp, lp);
    }
}

// Message-only windows get no WM_ENDSESSION, so a hidden top-level window listens for Windows
// signing out or shutting down and shows every hidden device again before the app is ended.
LRESULT CALLBACK SessionProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_QUERYENDSESSION) return TRUE;
    if (msg == WM_ENDSESSION) {
        if (wp) audio::ReleaseSingleDeviceMode();
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

void CreateSessionWindow(HINSTANCE inst) {
    WNDCLASSEXW wc{ sizeof(wc) };
    wc.lpfnWndProc = SessionProc;
    wc.hInstance = inst;
    wc.lpszClassName = L"AudioSwitcherSessionWnd";
    RegisterClassExW(&wc);
    CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, inst, nullptr);
}

// Second copy of the exe that waits for the app to end in any way (crash, End task in Task
// Manager) and then shows every device the single-device mode hid, so none stays hidden.
void StartWatchdog() {
    std::wstring cmd = L"\"" + ExePath() + L"\" --watchdog " + std::to_wstring(GetCurrentProcessId());
    STARTUPINFOW si{ sizeof(si) };
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

int RunWatchdog(const wchar_t* pidText) {
    DWORD pid = static_cast<DWORD>(wcstoul(pidText, nullptr, 10));
    HANDLE parent = pid ? OpenProcess(SYNCHRONIZE, FALSE, pid) : nullptr;
    if (!parent) return 0;
    WaitForSingleObject(parent, INFINITE);
    CloseHandle(parent);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    audio::ReleaseSingleDeviceMode();
    CoUninitialize();
    return 0;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR cmdLine, int) {
    // RustyFiles runs this before it removes the add-on: end the app and take back the start with Windows.
    if (cmdLine && wcsstr(cmdLine, L"--uninstall")) {
        addon::QuitRunning(FindWindowExW(HWND_MESSAGE, nullptr, kWndClass, nullptr), ExePath());
        if (AutostartEnabled()) SetAutostart(false);
        return 0;
    }
    // Used by the uninstaller: switch every device single-device mode hid back on, then exit.
    if (cmdLine && wcsstr(cmdLine, L"--restore-devices")) {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        audio::Init(nullptr, 0);
        audio::RestoreAllHiddenDevices();
        audio::Shutdown();
        CoUninitialize();
        return 0;
    }
    if (cmdLine) {
        if (const wchar_t* w = wcsstr(cmdLine, L"--watchdog ")) return RunWatchdog(w + 11);
    }

    HANDLE mutex = CreateMutexW(nullptr, TRUE, L"Local\\TaskbarAudioSwitcherSingleton");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (mutex) CloseHandle(mutex);
        return 0;
    }

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES };
    InitCommonControlsEx(&icc);

    g_inst = inst;
    g_taskbarCreatedMsg = RegisterWindowMessageW(L"TaskbarCreated");
    g_lang = LoadLanguageSetting();
    monitors::Chosen() = monitors::LoadChoice(kSettingsKey);
    g_widgetBackground = LoadBoolSetting(L"WidgetBackground", false);
    g_showLabels = LoadBoolSetting(L"ShowLabels", true);
    g_showMicMeter = LoadBoolSetting(L"ShowMicMeter", false);
    if (LoadBoolSetting(addon::AutostartValue(ExePath()), !addon::Installed(ExePath())) && !AutostartEnabled()) {
        SetAutostart(true);
    }
    g_lightTaskbar = ReadPersonalizeBool(L"SystemUsesLightTheme", false);
    g_lightApps = ReadPersonalizeBool(L"AppsUseLightTheme", false);
    ApplyMenuTheme(g_lightApps);

    WNDCLASSEXW wc{ sizeof(wc) };
    wc.lpfnWndProc = HostProc;
    wc.hInstance = inst;
    wc.lpszClassName = kWndClass;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    if (!RegisterClassExW(&wc)) {
        if (mutex) CloseHandle(mutex);
        CoUninitialize();
        return 1;
    }

    g_hwnd = CreateWindowExW(0, kWndClass, kAppName, 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, inst, nullptr);
    if (!g_hwnd) {
        if (mutex) CloseHandle(mutex);
        CoUninitialize();
        return 1;
    }

    StartWatchdog();
    CreateSessionWindow(inst);
    audio::Init(g_hwnd, WM_AUDIO_CHANGED);
    audio::EnforceSingleDeviceMode();
    audio::RefreshDevices();
    widget::Create(inst, g_hwnd, WM_WIDGET_CLICK, g_lightTaskbar);
    widget::SetLanguage(g_lang);
    widget::SetBackground(g_widgetBackground);
    widget::SetShowLabels(g_showLabels);
    widget::SetShowMicMeter(g_showMicMeter);

    SetTimer(g_hwnd, TIMER_REPOSITION, 2000, nullptr);
    SetTimer(g_hwnd, TIMER_UPDATE_CHECK, 24 * 60 * 60 * 1000, nullptr);
    if (g_showMicMeter) SetTimer(g_hwnd, TIMER_MIC_METER, 75, nullptr);
    updater::CheckAsync(g_hwnd, WM_UPDATE_RESULT, L"ksa402/Taskbar-Audio-Switcher",
                        kSettingsKey, 1, 0, 15, 3, false);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        if (picker_ui::IsOpen() && IsDialogMessageW(GetActiveWindow(), &msg)) {
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    // "Exit" in the menu ends the loop without destroying the window: show the hidden devices here too.
    audio::ReleaseSingleDeviceMode();
    if (mutex) CloseHandle(mutex);
    CoUninitialize();
    return static_cast<int>(msg.wParam);
}
