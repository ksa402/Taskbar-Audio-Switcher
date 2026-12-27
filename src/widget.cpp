#include "widget.h"
#include "monitors.h"
#include "taskbar_order.h"

#include <commctrl.h>
#include <d2d1.h>
#include <dwrite.h>
#include <uiautomation.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <memory>
#include <string>
#include <vector>

namespace {

struct SlotItem {
    bool isPickerBtn = false;
    std::wstring deviceId;
    std::wstring deviceName;
    std::wstring label;
    DeviceKind kind = DeviceKind::Speaker;
    bool isDefault = false;
    RECT rect{};
    float iconW = 0.0f;
    float labelW = 0.0f;
};

struct BarInstance {
    HWND taskbar = nullptr;
    HWND wnd = nullptr;
    HWND tip = nullptr;
    HWND rebar = nullptr;
    bool isPrimary = false;
    int hoverIdx = -1;
    int dragIdx = -1;
    bool movingWidget = false;
    std::vector<SlotItem> slots;
    std::wstring tipText;
    int lastW = -1;
    int lastDpi = 0;
    int lastLeft = -1;
    SIZE size{};
    RECT lastTray{};
    RECT lastBar{};
    RECT lastWidgets{};
    RECT lastBattery{};
    RECT lastAdhan{};
    RECT lastQuick{};
};

HINSTANCE g_inst = nullptr;
HWND g_notify = nullptr;
UINT g_clickMsg = 0;
HWND g_lastClickedWnd = nullptr;
bool g_light = false;       // what the widget is drawn for
bool g_systemLight = false; // the Windows taskbar's theme
unsigned g_lookRevision = 0;
bool g_background = false;
bool g_showLabels = true;
bool g_showMicMeter = false;
bool g_moveMode = false;
float g_micLevel = 0.0f;
bool g_updateDot = false;
std::wstring g_updateVer;
AppLang g_lang = AppLang::English;
std::vector<std::unique_ptr<BarInstance>> g_bars;

ID2D1Factory* g_d2dFactory = nullptr;
IDWriteFactory* g_dwFactory = nullptr;

const wchar_t* kClass = L"AudioSwitcherTaskbarWidget";

int DpiFor(HWND taskbar) {
    UINT d = taskbar ? GetDpiForWindow(taskbar) : 0;
    return d ? static_cast<int>(d) : 96;
}
int Px(HWND taskbar, int v) { return MulDiv(v, DpiFor(taskbar), 96); }

// Background UI Automation lookup for Windows 11 Widgets button and XAML system tray icons.
SRWLOCK g_wbLock = SRWLOCK_INIT;
RECT g_wbRect{};
RECT g_xamlTrayRect{};
HWND g_wbRectBar = nullptr;
HWND g_wbTaskbar = nullptr;
HANDLE g_wbWake = nullptr;

bool IsWindows11() {
    static const bool is11 = [] {
        using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
        HMODULE nt = GetModuleHandleW(L"ntdll.dll");
        auto fn = nt ? reinterpret_cast<RtlGetVersionFn>(GetProcAddress(nt, "RtlGetVersion")) : nullptr;
        OSVERSIONINFOW v{ sizeof(v) };
        return !fn || fn(&v) != 0 || v.dwBuildNumber >= 22000;
    }();
    return is11;
}

// Finds the Widgets button and the bounds of the tray icons (Update icon, Chevron ^, Clock, Quick Settings, etc.).
// Walking the taskbar's elements is expensive, both here and in Explorer, so everything is found in one walk.
void ScanXamlTaskbar(IUIAutomation* uia, HWND bar, RECT& button, RECT& tray) {
    struct Target { PROPERTYID prop; const wchar_t* value; };
    static const Target kTargets[] = {
        { UIA_AutomationIdPropertyId, L"WidgetsButton" },
        { UIA_AutomationIdPropertyId, L"SystemTrayIcon" },
        { UIA_ClassNamePropertyId, L"SystemTray.NotifyIconView" },
        { UIA_ClassNamePropertyId, L"SystemTray.ChevronIconView" },
    };
    RECT br{};
    if (!GetWindowRect(bar, &br) || br.right <= br.left) return;

    IUIAutomationCondition* any = nullptr;
    for (const Target& t : kTargets) {
        VARIANT v;
        VariantInit(&v);
        v.vt = VT_BSTR;
        v.bstrVal = SysAllocString(t.value);
        IUIAutomationCondition* one = nullptr;
        uia->CreatePropertyCondition(t.prop, v, &one);
        VariantClear(&v);
        if (!one) continue;
        if (!any) { any = one; continue; }
        IUIAutomationCondition* both = nullptr;
        uia->CreateOrCondition(any, one, &both);
        one->Release();
        if (both) { any->Release(); any = both; }
    }

    IUIAutomationElement* root = nullptr;
    IUIAutomationCacheRequest* req = nullptr;
    IUIAutomationElementArray* all = nullptr;
    int n = 0;
    if (any && SUCCEEDED(uia->ElementFromHandle(bar, &root)) && root &&
        SUCCEEDED(uia->CreateCacheRequest(&req)) && req &&
        SUCCEEDED(req->AddProperty(UIA_BoundingRectanglePropertyId)) &&
        SUCCEEDED(req->AddProperty(UIA_AutomationIdPropertyId)) &&
        SUCCEEDED(root->FindAllBuildCache(TreeScope_Descendants, any, req, &all)) && all &&
        SUCCEEDED(all->get_Length(&n))) {
        bool haveButton = false;
        for (int i = 0; i < n; i++) {
            IUIAutomationElement* el = nullptr;
            if (FAILED(all->GetElement(i, &el)) || !el) continue;
            RECT er{};
            BSTR id = nullptr;
            const bool hasRect = SUCCEEDED(el->get_CachedBoundingRectangle(&er));
            el->get_CachedAutomationId(&id);
            const bool isButton = id && wcscmp(id, L"WidgetsButton") == 0;
            SysFreeString(id);
            el->Release();
            if (!hasRect) continue;
            if (isButton) {
                if (!haveButton) button = er;
                haveButton = true;
            } else if (er.right > er.left && er.bottom > er.top && er.left >= br.left && er.right <= br.right &&
                       er.top >= br.top - 4 && er.bottom <= br.bottom + 4) {
                if (tray.right <= tray.left) {
                    tray = er;
                } else {
                    tray.left = std::min(tray.left, er.left);
                    tray.top = std::min(tray.top, er.top);
                    tray.right = std::max(tray.right, er.right);
                    tray.bottom = std::max(tray.bottom, er.bottom);
                }
            }
        }
    }
    if (all) all->Release();
    if (req) req->Release();
    if (root) root->Release();
    if (any) any->Release();
}

DWORD WINAPI WidgetsButtonThread(LPVOID) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IUIAutomation* uia = nullptr;
    HWND bar = nullptr;
    for (;;) {
        WaitForSingleObject(g_wbWake, bar ? 3000 : INFINITE);
        AcquireSRWLockShared(&g_wbLock);
        bar = g_wbTaskbar;
        ReleaseSRWLockShared(&g_wbLock);
        RECT r{};
        RECT xtr{};
        if (bar && IsWindow(bar)) {
            if (!uia)
                CoCreateInstance(__uuidof(CUIAutomation), nullptr, CLSCTX_INPROC_SERVER, __uuidof(IUIAutomation), (void**)&uia);
            if (uia) ScanXamlTaskbar(uia, bar, r, xtr);
        }
        AcquireSRWLockExclusive(&g_wbLock);
        if (bar && g_wbTaskbar == bar) {
            g_wbRect = r;
            g_xamlTrayRect = xtr;
            g_wbRectBar = bar;
        }
        ReleaseSRWLockExclusive(&g_wbLock);
    }
}

void WatchWidgetsButton(HWND taskbar) {
    if (!IsWindows11()) return;  // the Windows 10 taskbar has none of these elements
    AcquireSRWLockExclusive(&g_wbLock);
    g_wbTaskbar = taskbar;
    ReleaseSRWLockExclusive(&g_wbLock);
    if (!g_wbWake) {
        g_wbWake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        HANDLE t = g_wbWake ? CreateThread(nullptr, 0, WidgetsButtonThread, nullptr, 0, nullptr) : nullptr;
        if (t) CloseHandle(t);
    }
    if (g_wbWake) SetEvent(g_wbWake);
}

RECT WidgetsButtonRect(HWND taskbar) {
    AcquireSRWLockShared(&g_wbLock);
    RECT r = (g_wbRectBar && g_wbRectBar == taskbar) ? g_wbRect : RECT{};
    ReleaseSRWLockShared(&g_wbLock);
    return r;
}

RECT XamlTrayRect(HWND taskbar) {
    AcquireSRWLockShared(&g_wbLock);
    RECT r = (g_wbRectBar && g_wbRectBar == taskbar) ? g_xamlTrayRect : RECT{};
    ReleaseSRWLockShared(&g_wbLock);
    return r;
}

void EnsureD2D() {
    if (!g_d2dFactory) {
        D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &g_d2dFactory);
    }
    if (!g_dwFactory) {
        DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                            reinterpret_cast<IUnknown**>(&g_dwFactory));
    }
}

void ApplyTipTheme(HWND tip) {
    if (!tip) return;
    using SetWindowThemeFn = HRESULT(WINAPI*)(HWND, LPCWSTR, LPCWSTR);
    static HMODULE ux = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    static auto setTheme = ux ? (SetWindowThemeFn)GetProcAddress(ux, "SetWindowTheme") : nullptr;
    if (setTheme) {
        setTheme(tip, g_light ? L"Explorer" : L"DarkMode_Explorer", nullptr);
        SendMessageW(tip, WM_THEMECHANGED, 0, 0);
    }
}

float MeasureTextWidth(IDWriteTextFormat* fmt, const std::wstring& s) {
    if (!g_dwFactory || !fmt || s.empty()) return 0.0f;
    IDWriteTextLayout* layout = nullptr;
    if (FAILED(g_dwFactory->CreateTextLayout(s.c_str(), static_cast<UINT32>(s.size()), fmt,
                                             1000.0f, 100.0f, &layout)) || !layout)
        return 0.0f;
    DWRITE_TEXT_METRICS m{};
    layout->GetMetrics(&m);
    layout->Release();
    return m.widthIncludingTrailingWhitespace;
}

std::wstring BuildTooltipForSlot(const BarInstance& b, int idx) {
    bool ar = (g_lang == AppLang::Arabic);
    if (idx < 0 || idx >= static_cast<int>(b.slots.size())) {
        return ar ? L"مبدّل الصوت والمايك" : L"Taskbar Audio Switcher";
    }
    const auto& sl = b.slots[idx];
    if (sl.isPickerBtn) {
        std::wstring s = ar ? L"اختيار السماعات والمايكات والاختصارات" : L"Manage Speakers, Microphones & Labels";
        if (g_updateDot && !g_updateVer.empty()) {
            s += ar ? (L"\nيتوفر تحديث: " + g_updateVer) : (L"\nUpdate available: " + g_updateVer);
        }
        return s;
    }
    std::wstring prefix = (sl.kind == DeviceKind::Speaker) ? (ar ? L"🔊 " : L"🔊 ") : (ar ? L"🎤 " : L"🎤 ");
    std::wstring suffix = sl.isDefault ? (ar ? L" (الافتراضي)" : L" (Default)") : (ar ? L" (اضغط للتفعيل)" : L" (Click to activate)");
    return prefix + sl.deviceName + suffix;
}

void UpdateTooltip(BarInstance& b, int idx) {
    if (!b.tip) return;
    std::wstring text = BuildTooltipForSlot(b, idx);
    if (text == b.tipText) return;
    b.tipText = text;
    TOOLINFOW ti{ sizeof(ti), TTF_SUBCLASS | TTF_IDISHWND, b.wnd, reinterpret_cast<UINT_PTR>(b.wnd) };
    ti.lpszText = const_cast<wchar_t*>(b.tipText.c_str());
    SendMessageW(b.tip, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&ti));
}

int HitTest(const BarInstance& b, POINT clientPt) {
    for (int i = 0; i < static_cast<int>(b.slots.size()); i++) {
        if (PtInRect(&b.slots[i].rect, clientPt)) return i;
    }
    return -1;
}

int HitTestScreen(const BarInstance& b) {
    POINT pt{};
    GetCursorPos(&pt);
    ScreenToClient(b.wnd, &pt);
    return HitTest(b, pt);
}

void PaintBar(BarInstance& b) {
    if (!b.wnd || !IsWindow(b.wnd)) return;
    EnsureD2D();
    if (!g_d2dFactory || !g_dwFactory) return;

    RECT tb{};
    dock_host::BarRect(b.taskbar, &tb);
    int barH = tb.bottom - tb.top;
    if (barH <= 0) return;

    auto px = [&](int v) { return Px(b.taskbar, v); };
    int padX = px(dock_host::IsDock(b.taskbar) ? 8 : 4);
    int padY = px(4);
    int pillPadX = px(6);
    int gap = px(3);
    int iconLabelGap = px(3);
    int pillH = std::max(px(22), barH - padY * 2);

    IDWriteTextFormat* emojiFmt = nullptr;
    IDWriteTextFormat* labelFmt = nullptr;
    g_dwFactory->CreateTextFormat(L"Segoe UI Emoji", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                  DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                  static_cast<float>(px(13)), L"", &emojiFmt);
    g_dwFactory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                  DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                  static_cast<float>(px(11)), L"", &labelFmt);
    if (emojiFmt) {
        emojiFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        emojiFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        emojiFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }
    if (labelFmt) {
        labelFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        labelFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        labelFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }

    std::vector<AudioDevice> pinned = audio::GetPinnedDevices();
    b.slots.clear();
    for (const auto& d : pinned) {
        SlotItem sl;
        sl.isPickerBtn = false;
        sl.deviceId = d.id;
        sl.deviceName = d.name;
        sl.kind = d.kind;
        sl.isDefault = d.isDefault;
        sl.label = g_showLabels ? audio::DisplayLabel(d) : L"";
        std::wstring iconStr = (d.kind == DeviceKind::Speaker) ? L"🎧" : L"🎤";
        sl.iconW = std::max(static_cast<float>(px(16)), MeasureTextWidth(emojiFmt, iconStr));
        sl.labelW = sl.label.empty() ? 0.0f : MeasureTextWidth(labelFmt, sl.label);
        b.slots.push_back(std::move(sl));
    }

    // Always include a compact manage/add button at the end (or prominent button when 0 pinned)
    {
        SlotItem addBtn;
        addBtn.isPickerBtn = true;
        addBtn.label = pinned.empty() ? L"🎧🎤 +" : L"+";
        addBtn.iconW = 0.0f;
        addBtn.labelW = MeasureTextWidth(pinned.empty() ? emojiFmt : labelFmt, addBtn.label);
        b.slots.push_back(std::move(addBtn));
    }

    int curX = padX;
    int meterW = px(4);
    int meterGap = px(5);
    for (size_t i = 0; i < b.slots.size(); i++) {
        auto& sl = b.slots[i];
        int contentW = 0;
        if (sl.isPickerBtn) {
            contentW = static_cast<int>(sl.labelW + 0.5f);
            if (pinned.empty()) contentW = std::max(contentW, px(36));
            else contentW = std::max(contentW, px(12));
        } else {
            bool hasMeter = (g_showMicMeter && sl.kind == DeviceKind::Mic && sl.isDefault);
            contentW = static_cast<int>(sl.iconW + (sl.labelW > 0.0f ? iconLabelGap + sl.labelW : 0.0f) + 0.5f)
                     + (hasMeter ? (meterGap + meterW) : 0);
        }
        int pillW = contentW + pillPadX * 2;
        sl.rect = { curX, padY, curX + pillW, padY + pillH };
        curX += pillW + gap;
    }
    int totalW = curX - gap + padX;
    b.size = { std::max(totalW, px(28)), barH };

    HDC screenDc = GetDC(nullptr);
    HDC memDc = CreateCompatibleDC(screenDc);
    BITMAPINFO bi{};
    bi.bmiHeader = { sizeof(BITMAPINFOHEADER), b.size.cx, -b.size.cy, 1, 32, BI_RGB };
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(memDc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ oldBmp = SelectObject(memDc, bmp);
    memset(bits, 0, static_cast<size_t>(b.size.cx) * b.size.cy * 4);

    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    ID2D1DCRenderTarget* rt = nullptr;
    if (SUCCEEDED(g_d2dFactory->CreateDCRenderTarget(&props, &rt)) && rt) {
        RECT bindRc{ 0, 0, b.size.cx, b.size.cy };
        if (SUCCEEDED(rt->BindDC(memDc, &bindRc))) {
            rt->BeginDraw();
            rt->Clear(D2D1::ColorF(0, 0, 0, 0));

            ID2D1SolidColorBrush* brush = nullptr;
            rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &brush);
            if (brush) {
                if (dock_host::IsDock(b.taskbar)) {
                    // over the desktop picture: a card of its own, like the dock's islands
                    const dock_host::Look look = dock_host::CardLook(g_systemLight);
                    const float r = static_cast<float>(std::min(px(look.radius), barH / 2));
                    auto color = [](COLORREF c, int a) {
                        return D2D1::ColorF(GetRValue(c) / 255.0f, GetGValue(c) / 255.0f, GetBValue(c) / 255.0f, a / 255.0f);
                    };
                    D2D1_ROUNDED_RECT card{ D2D1::RectF(0.0f, 0.0f, static_cast<float>(b.size.cx), static_cast<float>(barH)), r, r };
                    brush->SetColor(color(look.card, look.cardAlpha));
                    ID2D1BitmapBrush* glass = nullptr;
                    if (const dock_glass::Picture* behind = dock_glass::Get(b.wnd)) {
                        const UINT gw = static_cast<UINT>(b.size.cx), gh = static_cast<UINT>(barH);
                        std::vector<DWORD> mixed(static_cast<size_t>(gw) * gh);
                        for (UINT y = 0; y < gh; y++)
                            for (UINT x = 0; x < gw; x++) {
                                const COLORREF c = dock_host::Through(*behind, static_cast<int>(x), static_cast<int>(y), look);
                                mixed[static_cast<size_t>(y) * gw + x] = 0xFF000000u | static_cast<DWORD>(GetRValue(c)) << 16 |
                                                                         static_cast<DWORD>(GetGValue(c)) << 8 | GetBValue(c);
                            }
                        ID2D1Bitmap* picture = nullptr;
                        if (SUCCEEDED(rt->CreateBitmap(D2D1::SizeU(gw, gh), mixed.data(), gw * 4,
                                D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f),
                                &picture)) && picture) {
                            rt->CreateBitmapBrush(picture, &glass);
                            picture->Release();
                        }
                    }
                    rt->FillRoundedRectangle(card, glass ? static_cast<ID2D1Brush*>(glass) : brush);
                    if (glass) glass->Release();
                    D2D1_ROUNDED_RECT edge{ D2D1::RectF(0.5f, 0.5f, b.size.cx - 0.5f, barH - 0.5f), r - 0.5f, r - 0.5f };
                    brush->SetColor(color(look.border, look.borderAlpha));
                    rt->DrawRoundedRectangle(edge, brush, 1.0f);
                } else if (g_background) {
                    D2D1_ROUNDED_RECT bgRr{
                        D2D1::RectF(1.0f, static_cast<float>(padY - px(1)),
                                    static_cast<float>(b.size.cx - 1), static_cast<float>(barH - padY + px(1))),
                        static_cast<float>(px(6)), static_cast<float>(px(6))
                    };
                    brush->SetColor(g_light ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.08f)
                                            : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.08f));
                    rt->FillRoundedRectangle(bgRr, brush);
                }
                if (g_moveMode) {
                    D2D1_ROUNDED_RECT mvRr{
                        D2D1::RectF(1.0f, static_cast<float>(padY - px(1)),
                                    static_cast<float>(b.size.cx - 1), static_cast<float>(barH - padY + px(1))),
                        static_cast<float>(px(6)), static_cast<float>(px(6))
                    };
                    brush->SetColor(D2D1::ColorF(0.96f, 0.75f, 0.14f, b.movingWidget ? 0.90f : 0.55f));
                    rt->DrawRoundedRectangle(mvRr, brush, b.movingWidget ? 1.5f : 1.0f);
                }

                for (int i = 0; i < static_cast<int>(b.slots.size()); i++) {
                    const auto& sl = b.slots[i];
                    bool hovered = (b.hoverIdx == i);
                    // round like the card on the dock, square like the buttons beside it on the taskbar
                    float rad = static_cast<float>(px(5));
                    if (dock_host::IsDock(b.taskbar))
                        rad = static_cast<float>(dock_host::ItemRadius(px(dock_host::CardLook(g_systemLight).radius), barH, sl.rect.top,
                                                                       sl.rect.right - sl.rect.left, sl.rect.bottom - sl.rect.top));
                    D2D1_ROUNDED_RECT rr{
                        D2D1::RectF(static_cast<float>(sl.rect.left), static_cast<float>(sl.rect.top),
                                    static_cast<float>(sl.rect.right), static_cast<float>(sl.rect.bottom)),
                        rad, rad
                    };

                    if (!sl.isPickerBtn && sl.isDefault) {
                        brush->SetColor(g_light ? D2D1::ColorF(0.06f, 0.62f, 0.42f, 0.09f)
                                                : D2D1::ColorF(0.06f, 0.72f, 0.50f, 0.11f));
                        rt->FillRoundedRectangle(rr, brush);
                        brush->SetColor(g_light ? D2D1::ColorF(0.04f, 0.52f, 0.35f, 0.26f)
                                                : D2D1::ColorF(0.20f, 0.83f, 0.60f, 0.30f));
                        rt->DrawRoundedRectangle(rr, brush, 1.0f);
                    } else if (hovered) {
                        brush->SetColor(g_light ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.12f)
                                                : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f));
                        rt->FillRoundedRectangle(rr, brush);
                    } else if (!sl.isPickerBtn) {
                        brush->SetColor(g_light ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.04f)
                                                : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.05f));
                        rt->FillRoundedRectangle(rr, brush);
                    } else {
                        brush->SetColor(g_light ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.06f)
                                                : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.07f));
                        rt->FillRoundedRectangle(rr, brush);
                    }

                    if (!sl.isPickerBtn && audio::IsReorderMode()) {
                        float a = (b.dragIdx == i || hovered) ? 0.85f : 0.42f;
                        brush->SetColor(D2D1::ColorF(0.96f, 0.75f, 0.14f, a));
                        rt->DrawRoundedRectangle(rr, brush, (b.dragIdx == i) ? 1.5f : 1.0f);
                    }

                    float textAlpha = (sl.isDefault || hovered || sl.isPickerBtn) ? 1.0f : 0.68f;
                    D2D1_COLOR_F txtCol = g_light ? D2D1::ColorF(0.08f, 0.08f, 0.08f, textAlpha)
                                                  : D2D1::ColorF(0.96f, 0.96f, 0.96f, textAlpha);
                    brush->SetColor(txtCol);

                    if (sl.isPickerBtn) {
                        D2D1_RECT_F tr = D2D1::RectF(
                            static_cast<float>(sl.rect.left), static_cast<float>(sl.rect.top),
                            static_cast<float>(sl.rect.right), static_cast<float>(sl.rect.bottom));
                        IDWriteTextFormat* f = pinned.empty() ? emojiFmt : labelFmt;
                        if (f) {
                            f->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                            rt->DrawText(sl.label.c_str(), static_cast<UINT32>(sl.label.size()),
                                         f, tr, brush, D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
                            if (f == labelFmt) f->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                        }
                        if (g_updateDot) {
                            float dotR = static_cast<float>(std::max(2, px(2)));
                            D2D1_ELLIPSE dot{ D2D1::Point2F(static_cast<float>(sl.rect.right) - dotR - 2.0f,
                                                            static_cast<float>(sl.rect.top) + dotR + 2.0f),
                                              dotR, dotR };
                            brush->SetColor(D2D1::ColorF(0.22f, 0.74f, 0.97f, 1.0f));
                            rt->FillEllipse(dot, brush);
                        }
                    } else {
                        std::wstring iconStr = (sl.kind == DeviceKind::Speaker) ? L"🎧" : L"🎤";
                        float x = static_cast<float>(sl.rect.left + pillPadX);
                        if (emojiFmt) {
                            D2D1_RECT_F ir = D2D1::RectF(
                                x, static_cast<float>(sl.rect.top),
                                x + sl.iconW, static_cast<float>(sl.rect.bottom));
                            rt->DrawText(iconStr.c_str(), static_cast<UINT32>(iconStr.size()),
                                         emojiFmt, ir, brush, D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
                        }
                        if (!sl.label.empty() && labelFmt) {
                            float lx = x + sl.iconW + static_cast<float>(iconLabelGap);
                            float rightLimit = static_cast<float>(sl.rect.right - pillPadX + 2);
                            if (g_showMicMeter && sl.kind == DeviceKind::Mic && sl.isDefault) {
                                rightLimit -= static_cast<float>(meterGap + meterW);
                            }
                            D2D1_RECT_F lr = D2D1::RectF(
                                lx, static_cast<float>(sl.rect.top),
                                rightLimit, static_cast<float>(sl.rect.bottom));
                            rt->DrawText(sl.label.c_str(), static_cast<UINT32>(sl.label.size()),
                                         labelFmt, lr, brush, D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
                        }
                        if (g_showMicMeter && sl.kind == DeviceKind::Mic && sl.isDefault) {
                            float mx0 = static_cast<float>(sl.rect.right - pillPadX - meterW);
                            float mx1 = mx0 + static_cast<float>(meterW);
                            float my0 = static_cast<float>(sl.rect.top + px(5));
                            float my1 = static_cast<float>(sl.rect.bottom - px(5));
                            float mr = static_cast<float>(meterW) * 0.5f;
                            D2D1_ROUNDED_RECT trackRr{ D2D1::RectF(mx0, my0, mx1, my1), mr, mr };
                            brush->SetColor(g_light ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.16f)
                                                    : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.16f));
                            rt->FillRoundedRectangle(trackRr, brush);

                            float lvl = std::clamp(g_micLevel, 0.0f, 1.0f);
                            if (lvl > 0.02f) {
                                float fillH = std::max(static_cast<float>(meterW), (my1 - my0) * lvl);
                                D2D1_ROUNDED_RECT fillRr{ D2D1::RectF(mx0, my1 - fillH, mx1, my1), mr, mr };
                                if (lvl > 0.90f) {
                                    brush->SetColor(D2D1::ColorF(0.94f, 0.27f, 0.27f, 0.95f));
                                } else if (lvl > 0.72f) {
                                    brush->SetColor(D2D1::ColorF(0.96f, 0.75f, 0.14f, 0.95f));
                                } else {
                                    brush->SetColor(D2D1::ColorF(0.20f, 0.85f, 0.55f, 0.95f));
                                }
                                rt->FillRoundedRectangle(fillRr, brush);
                            }
                        }
                    }
                }
                brush->Release();
            }
            rt->EndDraw();
        }
        rt->Release();
    }

    if (emojiFmt) emojiFmt->Release();
    if (labelFmt) labelFmt->Release();

    POINT pt{};
    if (b.lastLeft >= 0) pt = { b.lastLeft, 0 };
    POINT src{};
    BLENDFUNCTION bf{ AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
    UpdateLayeredWindow(b.wnd, screenDc, nullptr, &b.size, memDc, &src, 0, &bf, ULW_ALPHA);

    SelectObject(memDc, oldBmp);
    DeleteObject(bmp);
    DeleteDC(memDc);
    ReleaseDC(nullptr, screenDc);
}

bool RepositionBar(BarInstance& b) {
    if (!b.wnd || !IsWindow(b.wnd) || !b.taskbar || !IsWindow(b.taskbar)) return false;
    if (dock_host::IsDock(b.taskbar)) {
        RECT strip{};
        if (!dock_host::BarRect(b.taskbar, &strip)) {  // the islands are hidden: so is the widget, until they are back
            if (IsWindowVisible(b.wnd)) ShowWindow(b.wnd, SW_HIDE);
            return true;
        }
        const int dockDpi = DpiFor(b.taskbar);
        if (dockDpi != b.lastDpi || b.size.cy != strip.bottom - strip.top) {
            b.lastDpi = dockDpi;
            PaintBar(b);
        }
        const dock_host::Look look = dock_host::CardLook(g_systemLight);
        taskbar_order::PlaceOnDock(b.taskbar, b.wnd, kClass, b.size);
        if (dock_glass::Refresh(b.wnd, look.glass, MulDiv(8, dockDpi, 96))) PaintBar(b);
        return true;
    }

    RECT bar{};
    GetWindowRect(b.taskbar, &bar);
    int dpi = DpiFor(b.taskbar);
    if (dpi != b.lastDpi) {
        b.lastDpi = dpi;
        PaintBar(b);
    }

    auto px = [&](int v) { return Px(b.taskbar, v); };
    bool rtl = (GetWindowLongW(b.taskbar, GWL_EXSTYLE) & WS_EX_LAYOUTRTL) != 0;

    RECT tr{};
    int edge = rtl ? bar.left : bar.right;

    if (b.isPrimary) {
        HWND tray = FindWindowExW(b.taskbar, nullptr, L"TrayNotifyWnd", nullptr);
        if (!tray) return true;
        GetWindowRect(tray, &tr);
        edge = rtl ? tr.right : tr.left;
        RECT xtr = XamlTrayRect(b.taskbar);
        if (xtr.right > xtr.left && xtr.top < bar.bottom && xtr.bottom > bar.top) {
            int barMid = (bar.left + bar.right) / 2;
            if (rtl) { if (xtr.right > edge && xtr.right < barMid) edge = xtr.right; }
            else     { if (xtr.left < edge && xtr.left > barMid) edge = xtr.left; }
        }
    } else {
        bool foundClock = false;
        for (const wchar_t* cls : { L"TrayNotifyWnd", L"ClockButton", L"TrayClockWClass" }) {
            HWND clk = FindWindowExW(b.taskbar, nullptr, cls, nullptr);
            if (clk && IsWindowVisible(clk)) {
                GetWindowRect(clk, &tr);
                if (tr.right > tr.left) {
                    edge = rtl ? tr.right : tr.left;
                    foundClock = true;
                    break;
                }
            }
        }
        if (!foundClock) {
            bool isWin11 = FindWindowExW(b.taskbar, nullptr, L"Windows.UI.Composition.DesktopWindowContentBridge", nullptr) != nullptr;
            int reserve = isWin11 ? px(80) : px(8);
            edge = rtl ? (bar.left + reserve) : (bar.right - reserve);
        }
    }

    if (b.isPrimary && !rtl) {
        for (const wchar_t* cls : { L"ShellFeedsTaskbarViewWindow", L"DynamicContent2" }) {
            HWND feeds = FindWindowExW(b.taskbar, nullptr, cls, nullptr);
            if (!feeds || !IsWindowVisible(feeds)) continue;
            RECT fr{};
            GetWindowRect(feeds, &fr);
            if (fr.left < edge && fr.right > fr.left) edge = fr.left;
        }
    }

    RECT wb = b.isPrimary ? WidgetsButtonRect(b.taskbar) : RECT{};
    RECT br{}, ar{}, qr{};
    // Sit right after the widget before this one in the shared order (or by the tray when it is the first).
    int dockEdge = taskbar_order::EdgeAfterPredecessors(b.taskbar, b.wnd, kClass, edge, bar, rtl);
    if (wb.right > wb.left && wb.top < bar.bottom && wb.bottom > bar.top &&
        (rtl ? (wb.left < dockEdge + b.size.cx + px(4) && wb.right > dockEdge)
             : (wb.right > dockEdge - b.size.cx - px(4) && wb.left < dockEdge)))
        dockEdge = rtl ? wb.right : wb.left;
    // On a right-to-left taskbar the client x of a window is its screen right edge, so this works for both.
    POINT dp{ dockEdge, bar.top };
    ScreenToClient(b.taskbar, &dp);
    int left = dp.x - b.size.cx - px(4);

    if (b.rebar && IsWindow(b.rebar)) {
        RECT rr{};
        GetWindowRect(b.rebar, &rr);
        POINT tl{ rtl ? rr.right : rr.left, rr.top };
        ScreenToClient(b.taskbar, &tl);
        if (tl.x + (rr.right - rr.left) > left && left > tl.x)
            MoveWindow(b.rebar, tl.x, tl.y, left - tl.x, rr.bottom - rr.top, TRUE);
    }

    bool covered = GetWindow(b.wnd, GW_HWNDPREV) != nullptr;
    if (!covered && EqualRect(&tr, &b.lastTray) && EqualRect(&bar, &b.lastBar) && EqualRect(&wb, &b.lastWidgets) &&
        EqualRect(&br, &b.lastBattery) && EqualRect(&ar, &b.lastAdhan) && EqualRect(&qr, &b.lastQuick) &&
        b.lastW == b.size.cx && b.lastLeft == left)
        return true;

    b.lastTray = tr;
    b.lastWidgets = wb;
    b.lastBattery = br;
    b.lastAdhan = ar;
    b.lastQuick = qr;
    b.lastBar = bar;
    b.lastW = b.size.cx;
    b.lastLeft = left;
    RECT before{}, after{};
    GetWindowRect(b.wnd, &before);
    SetWindowPos(b.wnd, HWND_TOP, left, 0, b.size.cx, b.size.cy, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    GetWindowRect(b.wnd, &after);
    if (!EqualRect(&before, &after)) taskbar_order::BroadcastReflow();  // the widgets after this one follow at once
    return true;
}

// On the dock the widget follows RustyFiles' theme and colours, on a taskbar the Windows theme.
void FollowLook(bool repaint) {
    bool onDock = false;
    for (auto& bar : g_bars) onDock = onDock || dock_host::IsDock(bar->taskbar);
    bool light = g_systemLight;
    if (onDock) {
        const dock_host::Look look = dock_host::CardLook(g_systemLight);
        light = look.light;
        if (look.revision != g_lookRevision) repaint = true;
        g_lookRevision = look.revision;
    }
    if (light == g_light && !repaint) return;
    g_light = light;
    for (auto& bar : g_bars) {
        ApplyTipTheme(bar->tip);
        PaintBar(*bar);
        RepositionBar(*bar);
    }
}

UINT_PTR g_moveIdleTimer = 0;

void CALLBACK MoveIdleTimerProc(HWND, UINT, UINT_PTR, DWORD);

// Edit mode locks itself after a minute without moving the widget.
void TouchMoveMode() {
    if (g_moveIdleTimer) { KillTimer(nullptr, g_moveIdleTimer); g_moveIdleTimer = 0; }
    if (g_moveMode) g_moveIdleTimer = SetTimer(nullptr, 0, taskbar_order::kEditIdleMs, MoveIdleTimerProc);
}

void CALLBACK MoveIdleTimerProc(HWND, UINT, UINT_PTR, DWORD) {
    for (auto& bar : g_bars) {
        if (bar->movingWidget) { TouchMoveMode(); return; }  // still dragging
    }
    widget::SetMoveMode(false);
}

void RepositionAll() {
    for (auto& bar : g_bars) {
        bar->lastLeft = -1;
        RepositionBar(*bar);
    }
}

LRESULT CALLBACK WidgetProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    auto* b = reinterpret_cast<BarInstance*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (msg == taskbar_order::ReflowMsg()) {
        RepositionAll();
        return 0;
    }
    switch (msg) {
        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT) {
                SetCursor(LoadCursorW(nullptr, (g_moveMode || audio::IsReorderMode()) ? IDC_SIZEALL : IDC_HAND));
                return TRUE;
            }
            return DefWindowProcW(h, msg, wp, lp);
        case WM_MOUSEMOVE:
            if (b) {
                if (b->movingWidget && g_moveMode) {
                    POINT pt{};
                    GetCursorPos(&pt);
                    TouchMoveMode();
                    if (taskbar_order::ReorderAt(b->taskbar, b->wnd, kClass, pt)) {
                        RepositionAll();
                    }
                    return 0;
                }
                int idx = HitTestScreen(*b);
                if (b->dragIdx >= 0 && audio::IsReorderMode()) {
                    if (idx >= 0 && idx < static_cast<int>(b->slots.size()) &&
                        !b->slots[idx].isPickerBtn && idx != b->dragIdx) {
                        audio::MovePinnedSlot(b->dragIdx, idx);
                        b->dragIdx = idx;
                        b->hoverIdx = idx;
                        UpdateTooltip(*b, idx);
                        for (auto& bar : g_bars) {
                            PaintBar(*bar);
                            RepositionBar(*bar);
                        }
                    }
                    return 0;
                }
                if (b->hoverIdx != idx) {
                    b->hoverIdx = idx;
                    TRACKMOUSEEVENT t{ sizeof(t), TME_LEAVE, h, 0 };
                    TrackMouseEvent(&t);
                    UpdateTooltip(*b, idx);
                    PaintBar(*b);
                    RepositionBar(*b);
                }
            }
            return 0;
        case WM_MOUSELEAVE:
            if (b) {
                b->hoverIdx = -1;
                UpdateTooltip(*b, -1);
                PaintBar(*b);
                RepositionBar(*b);
            }
            return 0;
        case WM_LBUTTONDOWN:
            if (b && g_moveMode) {
                b->movingWidget = true;
                SetCapture(h);
                TouchMoveMode();
                PaintBar(*b);
                return 0;
            }
            if (b && audio::IsReorderMode()) {
                int idx = HitTestScreen(*b);
                if (idx >= 0 && idx < static_cast<int>(b->slots.size()) && !b->slots[idx].isPickerBtn) {
                    b->dragIdx = idx;
                    SetCapture(h);
                    PaintBar(*b);
                    return 0;
                }
            }
            return 0;
        case WM_LBUTTONUP:
            if (b) {
                g_lastClickedWnd = h;
                if (b->movingWidget) {
                    b->movingWidget = false;
                    ReleaseCapture();
                    PaintBar(*b);
                    return 0;
                }
                if (b->dragIdx >= 0) {
                    b->dragIdx = -1;
                    ReleaseCapture();
                    PaintBar(*b);
                    return 0;
                }
                int idx = HitTestScreen(*b);
                if (!g_moveMode && idx >= 0 && idx < static_cast<int>(b->slots.size())) {
                    const auto& sl = b->slots[idx];
                    if (sl.isPickerBtn) {
                        PostMessageW(g_notify, g_clickMsg, 0, 0);
                    } else if (!audio::IsReorderMode()) {
                        audio::SetDefaultDevice(sl.deviceId);
                        for (auto& bar : g_bars) {
                            PaintBar(*bar);
                            RepositionBar(*bar);
                        }
                    }
                }
            }
            return 0;
        case WM_CAPTURECHANGED:
            if (b && (b->dragIdx >= 0 || b->movingWidget)) {
                b->dragIdx = -1;
                b->movingWidget = false;
                PaintBar(*b);
            }
            return 0;
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_RBUTTONUP:
            if (b) {
                g_lastClickedWnd = h;
                POINT pt{};
                GetCursorPos(&pt);
                PostMessageW(g_notify, g_clickMsg, 1, MAKELPARAM(pt.x, pt.y));
            }
            return 0;
        case WM_DESTROY:
            if (b && b->tip) {
                DestroyWindow(b->tip);
                b->tip = nullptr;
            }
            return 0;
        default:
            return DefWindowProcW(h, msg, wp, lp);
    }
}

void AttachToTaskbar(HWND taskbar, bool isPrimary) {
    for (const auto& existing : g_bars) {
        if (existing->taskbar == taskbar) return;
    }
    if (!IsWindowVisible(taskbar)) return;

    auto b = std::make_unique<BarInstance>();
    b->taskbar = taskbar;
    b->isPrimary = isPrimary;
    b->rebar = (isPrimary && !dock_host::IsDock(taskbar)) ? FindWindowExW(taskbar, nullptr, L"ReBarWindow32", nullptr) : nullptr;
    b->lastDpi = DpiFor(taskbar);

    const bool dock = dock_host::IsDock(taskbar);
    b->wnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | (dock ? WS_EX_NOACTIVATE : 0), kClass, L"", WS_POPUP,
                             0, 0, 64, 40, nullptr, nullptr, g_inst, nullptr);
    if (!b->wnd) return;

    SetWindowLongPtrW(b->wnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(b.get()));
    if (!dock) {
        SetParent(b->wnd, taskbar);
        SetWindowLongPtrW(b->wnd, GWL_STYLE, (GetWindowLongPtrW(b->wnd, GWL_STYLE) & ~WS_POPUP) | WS_CHILD | WS_VISIBLE);
    }

    b->tip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr,
                             WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
                             0, 0, 0, 0, b->wnd, nullptr, g_inst, nullptr);
    if (b->tip) {
        SendMessageW(b->tip, TTM_SETMAXTIPWIDTH, 0, 320);
        ApplyTipTheme(b->tip);
        TOOLINFOW ti{ sizeof(ti), TTF_SUBCLASS | TTF_IDISHWND, b->wnd, reinterpret_cast<UINT_PTR>(b->wnd) };
        ti.lpszText = const_cast<wchar_t*>(L"Taskbar Audio Switcher");
        SendMessageW(b->tip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&ti));
    }

    if (isPrimary && !dock) WatchWidgetsButton(taskbar);
    PaintBar(*b);
    RepositionBar(*b);
    g_bars.push_back(std::move(b));
}

BOOL CALLBACK EnumSecondaryProc(HWND hwnd, LPARAM lp) {
    wchar_t cls[64]{};
    if (GetClassNameW(hwnd, cls, 64) && wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 && IsWindowVisible(hwnd)) {
        reinterpret_cast<std::vector<std::pair<HWND, bool>>*>(lp)->push_back({ hwnd, false });
    }
    return TRUE;
}

// Taskbars the widget should be on: all of them, or only the one on the screen the user picked.
std::vector<std::pair<HWND, bool>> WantedTaskbars() {
    std::vector<std::pair<HWND, bool>> list;
    HWND primary = dock_host::PrimaryTaskbar();
    if (primary) list.push_back({ primary, true });
    EnumWindows(EnumSecondaryProc, reinterpret_cast<LPARAM>(&list));
    dock_host::AddDocks(list);
    monitors::Filter(list);
    return list;
}

}  // namespace

namespace widget {

bool Create(HINSTANCE inst, HWND notifyWnd, UINT clickMsg, bool lightTheme) {
    Destroy();
    g_inst = inst;
    g_notify = notifyWnd;
    g_clickMsg = clickMsg;
    g_systemLight = g_light = lightTheme;

    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{ sizeof(wc) };
        wc.lpfnWndProc = WidgetProc;
        wc.hInstance = inst;
        wc.lpszClassName = kClass;
        wc.hCursor = LoadCursorW(nullptr, IDC_HAND);
        reg = RegisterClassExW(&wc) != 0;
        if (!reg) return false;
    }

    dock_host::Watch([] { Reposition(); });
    for (const auto& t : WantedTaskbars()) AttachToTaskbar(t.first, t.second);
    return !g_bars.empty();
}

void Destroy() {
    for (auto& b : g_bars) {
        if (b->wnd && IsWindow(b->wnd)) DestroyWindow(b->wnd);
    }
    g_bars.clear();
    g_lastClickedWnd = nullptr;
}

bool Alive() {
    if (g_bars.empty()) return false;
    for (const auto& b : g_bars) {
        if (!b->wnd || !IsWindow(b->wnd) || !b->taskbar || !IsWindow(b->taskbar)) return false;
    }
    return true;
}

void Refresh() {
    for (auto& b : g_bars) {
        PaintBar(*b);
        RepositionBar(*b);
    }
}

void SetLanguage(AppLang lang) {
    g_lang = lang;
    Refresh();
}

void SetLightTheme(bool light) {
    g_systemLight = light;
    FollowLook(true);
}

void SetUpdateAvailable(const std::wstring& version) {
    g_updateDot = !version.empty();
    g_updateVer = version;
    Refresh();
}

void SetBackground(bool on) {
    g_background = on;
    Refresh();
}

void SetShowLabels(bool on) {
    g_showLabels = on;
    Refresh();
}

void SetMoveMode(bool on) {
    g_moveMode = on;
    for (auto& b : g_bars) {
        if (b->movingWidget && GetCapture() == b->wnd) ReleaseCapture();
        b->movingWidget = false;
        PaintBar(*b);
    }
    TouchMoveMode();
}

bool IsMoveMode() { return g_moveMode; }

void SetShowMicMeter(bool on) {
    g_showMicMeter = on;
    if (!on) g_micLevel = 0.0f;
    Refresh();
}

void SetMicLevel(float level) {
    // The meter is some 30 pixels high: a change it cannot show is not worth drawing the whole widget again.
    level = std::round(std::clamp(level, 0.0f, 1.0f) * 16.0f) / 16.0f;
    if (level == g_micLevel) return;
    g_micLevel = level;
    for (auto& b : g_bars) {
        if (!dock_host::IsDock(b->taskbar) || IsWindowVisible(b->wnd)) PaintBar(*b);
    }
}

bool Reposition() {
    dock_host::Watch([] { Reposition(); });
    auto wanted = WantedTaskbars();
    auto isWanted = [&](HWND tb) {
        for (const auto& t : wanted) {
            if (t.first == tb) return true;
        }
        return false;
    };
    for (const auto& t : wanted) AttachToTaskbar(t.first, t.second);
    for (size_t i = g_bars.size(); i > 0; i--) {
        if (!g_bars[i - 1]->taskbar || !IsWindow(g_bars[i - 1]->taskbar) ||
            !g_bars[i - 1]->wnd || !IsWindow(g_bars[i - 1]->wnd) || !isWanted(g_bars[i - 1]->taskbar)) {
            if (g_lastClickedWnd == g_bars[i - 1]->wnd) g_lastClickedWnd = nullptr;
            if (g_bars[i - 1]->wnd && IsWindow(g_bars[i - 1]->wnd)) DestroyWindow(g_bars[i - 1]->wnd);
            g_bars.erase(g_bars.begin() + (i - 1));
        }
    }
    for (auto& b : g_bars) {
        RepositionBar(*b);
    }
    FollowLook(false);
    return Alive();
}

HWND LastClickedWnd() { return g_lastClickedWnd; }

RECT AnchorScreenRect() {
    HWND target = (g_lastClickedWnd && IsWindow(g_lastClickedWnd))
                      ? g_lastClickedWnd
                      : (!g_bars.empty() ? g_bars[0]->wnd : nullptr);
    RECT r{};
    if (target) GetWindowRect(target, &r);
    return r;
}

}  // namespace widget
