#include "picker_ui.h"
#include "widget.h"

#include <commctrl.h>
#include <dwmapi.h>
#include <uxtheme.h>
#include <algorithm>
#include <string>
#include <vector>

namespace {

constexpr const wchar_t* kPickerClass = L"AudioSwitcherPickerFlyout";
constexpr int ID_BTN_CLOSE = 1001;
constexpr int ID_BTN_REFRESH = 1002;
constexpr int ID_BASE_CHECK = 2000;
constexpr int ID_BASE_ACTIVATE = 3000;
constexpr int ID_BASE_EDIT = 4000;

struct RowCtrl {
    std::wstring deviceId;
    HWND chk = nullptr;
    HWND btnName = nullptr;
    HWND edtLabel = nullptr;
    bool isDefault = false;
};

HINSTANCE g_inst = nullptr;
HWND g_notify = nullptr;
HWND g_hwnd = nullptr;
bool g_light = false;
AppLang g_lang = AppLang::English;
HFONT g_font = nullptr;
HFONT g_fontBold = nullptr;
HBRUSH g_bgBrush = nullptr;
HBRUSH g_editBrush = nullptr;
std::vector<RowCtrl> g_rows;
bool g_suppressEdit = false;

int DpiOf(HWND w) {
    UINT d = w ? GetDpiForWindow(w) : 96;
    return d ? static_cast<int>(d) : 96;
}
int Px(HWND w, int v) { return MulDiv(v, DpiOf(w), 96); }

void ApplyControlTheme(HWND h, bool light) {
    using SetWindowThemeFn = HRESULT(WINAPI*)(HWND, LPCWSTR, LPCWSTR);
    static HMODULE ux = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    static auto setTheme = ux ? (SetWindowThemeFn)GetProcAddress(ux, "SetWindowTheme") : nullptr;
    if (setTheme) {
        setTheme(h, light ? L"Explorer" : L"DarkMode_Explorer", nullptr);
    }
}

void CleanupBrushesAndFonts() {
    if (g_bgBrush) { DeleteObject(g_bgBrush); g_bgBrush = nullptr; }
    if (g_editBrush) { DeleteObject(g_editBrush); g_editBrush = nullptr; }
    if (g_font) { DeleteObject(g_font); g_font = nullptr; }
    if (g_fontBold) { DeleteObject(g_fontBold); g_fontBold = nullptr; }
}

void RebuildControls() {
    if (!g_hwnd || !IsWindow(g_hwnd)) return;
    for (HWND child = GetWindow(g_hwnd, GW_CHILD); child; ) {
        HWND next = GetWindow(child, GW_HWNDNEXT);
        DestroyWindow(child);
        child = next;
    }
    g_rows.clear();
    CleanupBrushesAndFonts();

    g_bgBrush = CreateSolidBrush(g_light ? RGB(246, 246, 248) : RGB(32, 32, 36));
    g_editBrush = CreateSolidBrush(g_light ? RGB(255, 255, 255) : RGB(45, 45, 50));

    auto px = [&](int v) { return Px(g_hwnd, v); };
    g_font = CreateFontW(-px(13), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                         OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    g_fontBold = CreateFontW(-px(13), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET,
                             OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");

    bool ar = (g_lang == AppLang::Arabic);
    int W = px(420);
    int pad = px(14);
    int y = pad;

    // Header title
    HWND hdr = CreateWindowExW(0, L"STATIC",
                               ar ? L"🎧 🎤  السماعات والمايكات" : L"🎧 🎤  Speakers & Microphones",
                               WS_CHILD | WS_VISIBLE | SS_LEFT,
                               pad, y + px(2), W - pad * 2 - px(108), px(24),
                               g_hwnd, nullptr, g_inst, nullptr);
    SendMessageW(hdr, WM_SETFONT, reinterpret_cast<WPARAM>(g_fontBold), TRUE);

    HWND btnRef = CreateWindowExW(0, L"BUTTON", ar ? L"تحديث" : L"Refresh",
                                  WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                  W - pad - px(102), y, px(66), px(26),
                                  g_hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_BTN_REFRESH)), g_inst, nullptr);
    SendMessageW(btnRef, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);
    ApplyControlTheme(btnRef, g_light);

    HWND btnCls = CreateWindowExW(0, L"BUTTON", L"✕",
                                  WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                  W - pad - px(30), y, px(30), px(26),
                                  g_hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_BTN_CLOSE)), g_inst, nullptr);
    SendMessageW(btnCls, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);
    ApplyControlTheme(btnCls, g_light);

    y += px(34);

    // Column hint
    HWND hint = CreateWindowExW(0, L"STATIC",
                                ar ? L"حدّد للتثبيت على الشريط • اضغط الاسم للتفعيل • اكتب اختصاراً أو إيموجي"
                                   : L"Check to pin on taskbar • Click name to set default • Edit short label/emoji",
                                WS_CHILD | WS_VISIBLE | SS_LEFT,
                                pad, y, W - pad * 2, px(18),
                                g_hwnd, nullptr, g_inst, nullptr);
    SendMessageW(hint, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);
    y += px(24);

    auto addSection = [&](const wchar_t* title, const std::vector<AudioDevice>& list) {
        HWND sec = CreateWindowExW(0, L"STATIC", title, WS_CHILD | WS_VISIBLE | SS_LEFT,
                                   pad, y, W - pad * 2, px(20), g_hwnd, nullptr, g_inst, nullptr);
        SendMessageW(sec, WM_SETFONT, reinterpret_cast<WPARAM>(g_fontBold), TRUE);
        y += px(24);

        if (list.empty()) {
            HWND emp = CreateWindowExW(0, L"STATIC", ar ? L"لا توجد أجهزة متصلة" : L"No active devices found",
                                       WS_CHILD | WS_VISIBLE | SS_LEFT,
                                       pad + px(8), y, W - pad * 2, px(20), g_hwnd, nullptr, g_inst, nullptr);
            SendMessageW(emp, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);
            y += px(26);
            return;
        }

        for (const auto& d : list) {
            int idx = static_cast<int>(g_rows.size());
            RowCtrl rc;
            rc.deviceId = d.id;
            rc.isDefault = d.isDefault;

            rc.chk = CreateWindowExW(0, L"BUTTON", L"",
                                     WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                     pad, y + px(4), px(20), px(20),
                                     g_hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_BASE_CHECK + idx)),
                                     g_inst, nullptr);
            SendMessageW(rc.chk, BM_SETCHECK, d.isPinned ? BST_CHECKED : BST_UNCHECKED, 0);
            ApplyControlTheme(rc.chk, g_light);

            std::wstring btnTxt = (d.isDefault ? L"● " : L"○ ") + d.name;
            if (d.isHidden) btnTxt += ar ? L"  (مخفي عن البرامج)" : L"  (hidden from apps)";
            int editW = px(68);
            int nameW = W - pad * 2 - px(26) - editW - px(8);
            rc.btnName = CreateWindowExW(0, L"BUTTON", btnTxt.c_str(),
                                         WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON | BS_LEFT,
                                         pad + px(24), y, nameW, px(26),
                                         g_hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_BASE_ACTIVATE + idx)),
                                         g_inst, nullptr);
            SendMessageW(rc.btnName, WM_SETFONT, reinterpret_cast<WPARAM>(d.isDefault ? g_fontBold : g_font), TRUE);
            ApplyControlTheme(rc.btnName, g_light);

            g_suppressEdit = true;
            rc.edtLabel = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", d.customLabel.c_str(),
                                          WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | ES_CENTER,
                                          W - pad - editW, y + px(1), editW, px(24),
                                          g_hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_BASE_EDIT + idx)),
                                          g_inst, nullptr);
            SendMessageW(rc.edtLabel, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);
            SendMessageW(rc.edtLabel, EM_SETLIMITTEXT, 8, 0);
            std::wstring cue = audio::DefaultShortLabel(d.name);
            SendMessageW(rc.edtLabel, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(cue.c_str()));
            ApplyControlTheme(rc.edtLabel, g_light);
            g_suppressEdit = false;

            g_rows.push_back(std::move(rc));
            y += px(30);
        }
        y += px(8);
    };

    addSection(ar ? L"🎧 السماعات (الإخراج)" : L"🎧 Speakers (Output)", audio::GetAllDevices(DeviceKind::Speaker));
    addSection(ar ? L"🎤 المايكات (الإدخال)" : L"🎤 Microphones (Input)", audio::GetAllDevices(DeviceKind::Mic));

    int H = y + pad / 2;
    RECT anchor = widget::AnchorScreenRect();
    HMONITOR mon = MonitorFromRect(&anchor, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    GetMonitorInfoW(mon, &mi);
    int x = anchor.right - W;
    if (x < mi.rcWork.left + px(8)) x = mi.rcWork.left + px(8);
    if (x + W > mi.rcWork.right - px(8)) x = mi.rcWork.right - W - px(8);
    int wy = anchor.top - H - px(8);
    if (wy < mi.rcWork.top + px(8)) wy = mi.rcWork.top + px(8);
    if (wy + H > mi.rcWork.bottom - px(8)) wy = mi.rcWork.bottom - H - px(8);

    SetWindowPos(g_hwnd, HWND_TOPMOST, x, wy, W, H, SWP_NOACTIVATE);
    InvalidateRect(g_hwnd, nullptr, TRUE);
}

LRESULT CALLBACK PickerProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN: {
            HDC dc = reinterpret_cast<HDC>(wp);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, g_light ? RGB(24, 24, 28) : RGB(242, 242, 246));
            return reinterpret_cast<LRESULT>(g_bgBrush);
        }
        case WM_CTLCOLOREDIT: {
            HDC dc = reinterpret_cast<HDC>(wp);
            SetBkColor(dc, g_light ? RGB(255, 255, 255) : RGB(45, 45, 50));
            SetTextColor(dc, g_light ? RGB(20, 20, 24) : RGB(245, 245, 248));
            return reinterpret_cast<LRESULT>(g_editBrush);
        }
        case WM_ERASEBKGND: {
            RECT rc{};
            GetClientRect(h, &rc);
            FillRect(reinterpret_cast<HDC>(wp), &rc, g_bgBrush);
            return 1;
        }
        case WM_COMMAND: {
            int id = LOWORD(wp);
            int code = HIWORD(wp);
            if (id == ID_BTN_CLOSE) {
                picker_ui::Close();
                return 0;
            }
            if (id == ID_BTN_REFRESH) {
                audio::RefreshDevices();
                RebuildControls();
                widget::Refresh();
                widget::Reposition();
                return 0;
            }
            if (id >= ID_BASE_CHECK && id < ID_BASE_CHECK + static_cast<int>(g_rows.size())) {
                int idx = id - ID_BASE_CHECK;
                bool checked = (SendMessageW(g_rows[idx].chk, BM_GETCHECK, 0, 0) == BST_CHECKED);
                audio::SetPinned(g_rows[idx].deviceId, checked);
                widget::Refresh();
                widget::Reposition();
                return 0;
            }
            if (id >= ID_BASE_ACTIVATE && id < ID_BASE_ACTIVATE + static_cast<int>(g_rows.size())) {
                int idx = id - ID_BASE_ACTIVATE;
                audio::SetDefaultDevice(g_rows[idx].deviceId);
                RebuildControls();
                widget::Refresh();
                widget::Reposition();
                return 0;
            }
            if (id >= ID_BASE_EDIT && id < ID_BASE_EDIT + static_cast<int>(g_rows.size()) && code == EN_CHANGE) {
                if (!g_suppressEdit) {
                    int idx = id - ID_BASE_EDIT;
                    wchar_t buf[32]{};
                    GetWindowTextW(g_rows[idx].edtLabel, buf, 32);
                    audio::SetCustomLabel(g_rows[idx].deviceId, buf);
                    widget::Refresh();
                    widget::Reposition();
                }
                return 0;
            }
            break;
        }
        case WM_KEYDOWN:
            if (wp == VK_ESCAPE) {
                picker_ui::Close();
                return 0;
            }
            break;
        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE) {
                picker_ui::Close();
                return 0;
            }
            break;
        case WM_DESTROY:
            g_rows.clear();
            CleanupBrushesAndFonts();
            g_hwnd = nullptr;
            return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

}  // namespace

namespace picker_ui {

void Show(HINSTANCE inst, HWND parentNotify, RECT, bool lightApps, AppLang lang) {
    if (g_hwnd && IsWindow(g_hwnd)) {
        Close();
        return;
    }
    g_inst = inst;
    g_notify = parentNotify;
    g_light = lightApps;
    g_lang = lang;

    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{ sizeof(wc) };
        wc.lpfnWndProc = PickerProc;
        wc.hInstance = inst;
        wc.lpszClassName = kPickerClass;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        reg = RegisterClassExW(&wc) != 0;
        if (!reg) return;
    }

    audio::RefreshDevices();
    g_hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, kPickerClass, L"",
                             WS_POPUP | WS_BORDER,
                             0, 0, 420, 300, parentNotify, nullptr, inst, nullptr);
    if (!g_hwnd) return;

    BOOL darkMode = g_light ? FALSE : TRUE;
    DwmSetWindowAttribute(g_hwnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &darkMode, sizeof(darkMode));
    DWORD corner = 2; // DWMWCP_ROUND
    DwmSetWindowAttribute(g_hwnd, 33 /*DWMWA_WINDOW_CORNER_PREFERENCE*/, &corner, sizeof(corner));

    RebuildControls();
    ShowWindow(g_hwnd, SW_SHOW);
    SetForegroundWindow(g_hwnd);
}

void Close() {
    if (g_hwnd && IsWindow(g_hwnd)) {
        DestroyWindow(g_hwnd);
    }
    g_hwnd = nullptr;
}

bool IsOpen() {
    return g_hwnd && IsWindow(g_hwnd) && IsWindowVisible(g_hwnd);
}

void RefreshIfOpen(bool lightApps, AppLang lang) {
    if (!IsOpen()) return;
    g_light = lightApps;
    g_lang = lang;
    BOOL darkMode = g_light ? FALSE : TRUE;
    DwmSetWindowAttribute(g_hwnd, 20, &darkMode, sizeof(darkMode));
    RebuildControls();
}

}  // namespace picker_ui
