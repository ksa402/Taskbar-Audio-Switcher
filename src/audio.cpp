#include "audio.h"

#include <initguid.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <endpointvolume.h>
#include <functiondiscoverykeys_devpkey.h>
#include <algorithm>
#include <cwctype>
#include <mutex>

namespace {

constexpr const wchar_t* kDevicesRegKey = L"Software\\TaskbarAudioSwitcher\\Devices";
constexpr const wchar_t* kRootRegKey = L"Software\\TaskbarAudioSwitcher";

// Undocumented Windows PolicyConfig interfaces for switching default audio endpoints.
struct __declspec(uuid("f8679f50-850a-41cf-9c72-430f290290c8")) IPolicyConfig : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, void*, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, PINT64, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR wszDeviceId, ERole eRole) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, INT) = 0;
};

struct __declspec(uuid("568b9108-44bf-40b4-9006-86afe5b5a620")) IPolicyConfigVista : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, void*, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, PINT64, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR wszDeviceId, ERole eRole) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, INT) = 0;
};

const CLSID CLSID_PolicyConfigClient = {
    0x870af99c, 0x171d, 0x4f9e, { 0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9 }
};

std::mutex g_mu;
std::vector<AudioDevice> g_devices;
std::vector<std::wstring> g_pinnedOrder;
bool g_reorderMode = false;
IMMDeviceEnumerator* g_enum = nullptr;
IAudioMeterInformation* g_micMeter = nullptr;
IAudioClient* g_micClient = nullptr;
IAudioCaptureClient* g_micCapture = nullptr;
std::wstring g_micMeterId;
HWND g_notifyWnd = nullptr;
UINT g_changeMsg = 0;

class NotificationClient final : public IMMNotificationClient {
public:
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = InterlockedDecrement(&ref_);
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) {
            *ppv = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { Notify(); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { Notify(); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { Notify(); return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow, ERole role, LPCWSTR) override {
        if (role == eConsole || role == eCommunications) Notify();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

private:
    LONG ref_ = 1;
    void Notify() {
        if (g_notifyWnd && IsWindow(g_notifyWnd)) {
            PostMessageW(g_notifyWnd, g_changeMsg, 0, 0);
        }
    }
};

NotificationClient* g_client = nullptr;

std::wstring SanitizeSubkey(const std::wstring& id) {
    std::wstring out = id;
    for (wchar_t& c : out) {
        if (c == L'\\' || c == L'/') c = L'_';
    }
    return out;
}

void LoadDevicePrefs(const std::wstring& id, bool& outPinned, std::wstring& outLabel) {
    outPinned = false;
    outLabel.clear();
    std::wstring sub = std::wstring(kDevicesRegKey) + L"\\" + SanitizeSubkey(id);
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, sub.c_str(), 0, KEY_READ, &k) != ERROR_SUCCESS) return;
    DWORD pin = 0, sz = sizeof(pin);
    if (RegQueryValueExW(k, L"Pinned", nullptr, nullptr, reinterpret_cast<BYTE*>(&pin), &sz) == ERROR_SUCCESS) {
        outPinned = (pin != 0);
    }
    wchar_t buf[64]{};
    DWORD bsz = sizeof(buf);
    DWORD type = 0;
    if (RegQueryValueExW(k, L"Label", nullptr, &type, reinterpret_cast<BYTE*>(buf), &bsz) == ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ)) {
        outLabel = buf;
    }
    RegCloseKey(k);
}

void SaveDevicePinned(const std::wstring& id, bool pinned) {
    std::wstring sub = std::wstring(kDevicesRegKey) + L"\\" + SanitizeSubkey(id);
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, sub.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS)
        return;
    DWORD v = pinned ? 1 : 0;
    RegSetValueExW(k, L"Pinned", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&v), sizeof(v));
    RegCloseKey(k);
}

void SaveDeviceLabel(const std::wstring& id, const std::wstring& label) {
    std::wstring sub = std::wstring(kDevicesRegKey) + L"\\" + SanitizeSubkey(id);
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, sub.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS)
        return;
    if (label.empty()) {
        RegDeleteValueW(k, L"Label");
    } else {
        DWORD bytes = static_cast<DWORD>((label.size() + 1) * sizeof(wchar_t));
        RegSetValueExW(k, L"Label", 0, REG_SZ, reinterpret_cast<const BYTE*>(label.c_str()), bytes);
    }
    RegCloseKey(k);
}

void LoadPinnedOrderUnlocked() {
    g_pinnedOrder.clear();
    wchar_t buf[4096]{};
    DWORD sz = sizeof(buf);
    if (RegGetValueW(HKEY_CURRENT_USER, kRootRegKey, L"PinnedOrder", RRF_RT_REG_SZ, nullptr, buf, &sz) != ERROR_SUCCESS)
        return;
    std::wstring s(buf);
    size_t start = 0;
    while (start < s.size()) {
        size_t pos = s.find(L'|', start);
        if (pos == std::wstring::npos) pos = s.size();
        std::wstring item = s.substr(start, pos - start);
        if (!item.empty()) g_pinnedOrder.push_back(std::move(item));
        start = pos + 1;
    }
}

void SavePinnedOrderUnlocked() {
    std::wstring joined;
    for (size_t i = 0; i < g_pinnedOrder.size(); i++) {
        if (i > 0) joined += L'|';
        joined += g_pinnedOrder[i];
    }
    DWORD bytes = static_cast<DWORD>((joined.size() + 1) * sizeof(wchar_t));
    RegSetKeyValueW(HKEY_CURRENT_USER, kRootRegKey, L"PinnedOrder", REG_SZ, joined.c_str(), bytes);
}


// ---- Single-device mode -------------------------------------------------------------------------
// When on for a direction, every endpoint but the chosen one is disabled in Windows, so Discord,
// browsers and every other app (and Windows itself) only ever see one microphone / one speaker.
// The ids we disable are remembered so that only those are shown in our UI and restored later.

const wchar_t* LockValue(EDataFlow flow) { return flow == eCapture ? L"SingleMic" : L"SingleSpeaker"; }
const wchar_t* ChosenValue(EDataFlow flow) { return flow == eCapture ? L"SingleMicId" : L"SingleSpeakerId"; }
const wchar_t* HiddenListValue(EDataFlow flow) { return flow == eCapture ? L"HiddenMics" : L"HiddenSpeakers"; }

bool ContainsId(const std::vector<std::wstring>& list, const std::wstring& id) {
    for (const auto& x : list) {
        if (_wcsicmp(x.c_str(), id.c_str()) == 0) return true;
    }
    return false;
}

std::wstring LoadRegString(const wchar_t* name) {
    DWORD sz = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, kRootRegKey, name, RRF_RT_REG_SZ, nullptr, nullptr, &sz) != ERROR_SUCCESS || sz == 0)
        return L"";
    std::wstring buf(sz / sizeof(wchar_t) + 1, L'\0');
    sz = static_cast<DWORD>(buf.size() * sizeof(wchar_t));
    if (RegGetValueW(HKEY_CURRENT_USER, kRootRegKey, name, RRF_RT_REG_SZ, nullptr, &buf[0], &sz) != ERROR_SUCCESS)
        return L"";
    buf.resize(wcslen(buf.c_str()));
    return buf;
}

void SaveRegString(const wchar_t* name, const std::wstring& v) {
    DWORD bytes = static_cast<DWORD>((v.size() + 1) * sizeof(wchar_t));
    RegSetKeyValueW(HKEY_CURRENT_USER, kRootRegKey, name, REG_SZ, v.c_str(), bytes);
}

std::vector<std::wstring> LoadIdList(const wchar_t* name) {
    std::vector<std::wstring> out;
    std::wstring s = LoadRegString(name);
    size_t start = 0;
    while (start < s.size()) {
        size_t pos = s.find(L'|', start);
        if (pos == std::wstring::npos) pos = s.size();
        if (pos > start) out.push_back(s.substr(start, pos - start));
        start = pos + 1;
    }
    return out;
}

void SaveIdList(const wchar_t* name, const std::vector<std::wstring>& list) {
    std::wstring joined;
    for (size_t i = 0; i < list.size(); i++) {
        if (i) joined += L'|';
        joined += list[i];
    }
    SaveRegString(name, joined);
}

bool LockOn(EDataFlow flow) {
    DWORD v = 0, sz = sizeof(v);
    RegGetValueW(HKEY_CURRENT_USER, kRootRegKey, LockValue(flow), RRF_RT_REG_DWORD, nullptr, &v, &sz);
    return v != 0;
}

void SaveLockOn(EDataFlow flow, bool on) {
    DWORD v = on ? 1 : 0;
    RegSetKeyValueW(HKEY_CURRENT_USER, kRootRegKey, LockValue(flow), REG_DWORD, &v, sizeof(v));
}

HRESULT SetVisible(const std::wstring& id, bool visible) {
    HRESULT hr = E_FAIL;
    IPolicyConfig* pc = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_PolicyConfigClient, nullptr, CLSCTX_ALL,
                                   __uuidof(IPolicyConfig), reinterpret_cast<void**>(&pc))) && pc) {
        hr = pc->SetEndpointVisibility(id.c_str(), visible ? 1 : 0);
        pc->Release();
    } else {
        IPolicyConfigVista* pcv = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_PolicyConfigClient, nullptr, CLSCTX_ALL,
                                       __uuidof(IPolicyConfigVista), reinterpret_cast<void**>(&pcv))) && pcv) {
            hr = pcv->SetEndpointVisibility(id.c_str(), visible ? 1 : 0);
            pcv->Release();
        }
    }
    return hr;
}

bool SetDefaultAllRoles(const std::wstring& deviceId) {
    bool ok = false;
    IPolicyConfig* pc = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_PolicyConfigClient, nullptr, CLSCTX_ALL,
                                   __uuidof(IPolicyConfig), reinterpret_cast<void**>(&pc))) && pc) {
        HRESULT h1 = pc->SetDefaultEndpoint(deviceId.c_str(), eConsole);
        pc->SetDefaultEndpoint(deviceId.c_str(), eMultimedia);
        pc->SetDefaultEndpoint(deviceId.c_str(), eCommunications);
        ok = SUCCEEDED(h1);
        pc->Release();
    } else {
        IPolicyConfigVista* pcv = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_PolicyConfigClient, nullptr, CLSCTX_ALL,
                                       __uuidof(IPolicyConfigVista), reinterpret_cast<void**>(&pcv))) && pcv) {
            HRESULT h1 = pcv->SetDefaultEndpoint(deviceId.c_str(), eConsole);
            pcv->SetDefaultEndpoint(deviceId.c_str(), eMultimedia);
            pcv->SetDefaultEndpoint(deviceId.c_str(), eCommunications);
            ok = SUCCEEDED(h1);
            pcv->Release();
        }
    }
    return ok;
}

DWORD DeviceState(const std::wstring& id) {
    if (!g_enum || id.empty()) return 0;
    IMMDevice* dev = nullptr;
    DWORD st = 0;
    if (SUCCEEDED(g_enum->GetDevice(id.c_str(), &dev)) && dev) {
        dev->GetState(&st);
        dev->Release();
    }
    return st;
}

bool FlowOf(const std::wstring& id, EDataFlow& flow) {
    if (!g_enum) return false;
    IMMDevice* dev = nullptr;
    if (FAILED(g_enum->GetDevice(id.c_str(), &dev)) || !dev) return false;
    bool ok = false;
    IMMEndpoint* ep = nullptr;
    if (SUCCEEDED(dev->QueryInterface(__uuidof(IMMEndpoint), reinterpret_cast<void**>(&ep))) && ep) {
        ok = SUCCEEDED(ep->GetDataFlow(&flow));
        ep->Release();
    }
    dev->Release();
    return ok;
}

std::vector<std::wstring> IdsInState(EDataFlow flow, DWORD mask) {
    std::vector<std::wstring> out;
    if (!g_enum) return out;
    IMMDeviceCollection* col = nullptr;
    if (FAILED(g_enum->EnumAudioEndpoints(flow, mask, &col)) || !col) return out;
    UINT count = 0;
    col->GetCount(&count);
    for (UINT i = 0; i < count; i++) {
        IMMDevice* dev = nullptr;
        if (FAILED(col->Item(i, &dev)) || !dev) continue;
        LPWSTR rawId = nullptr;
        if (SUCCEEDED(dev->GetId(&rawId)) && rawId) {
            out.push_back(rawId);
            CoTaskMemFree(rawId);
        }
        dev->Release();
    }
    col->Release();
    return out;
}

std::wstring DefaultIdForRole(EDataFlow flow, ERole role) {
    if (!g_enum) return L"";
    IMMDevice* dev = nullptr;
    if (FAILED(g_enum->GetDefaultAudioEndpoint(flow, role, &dev)) || !dev) return L"";
    LPWSTR rawId = nullptr;
    std::wstring res;
    if (SUCCEEDED(dev->GetId(&rawId)) && rawId) {
        res = rawId;
        CoTaskMemFree(rawId);
    }
    dev->Release();
    return res;
}

// Makes Windows show exactly one endpoint for this direction. Returns false if Windows refused.
bool EnforceFlow(EDataFlow flow) {
    if (!LockOn(flow)) return true;
    bool ok = true;
    std::vector<std::wstring> hidden = LoadIdList(HiddenListValue(flow));
    std::wstring chosen = LoadRegString(ChosenValue(flow));

    // The device to keep: the one the user chose, if it is plugged in (bring it back if we hid it).
    std::wstring target;
    if (!chosen.empty()) {
        DWORD st = DeviceState(chosen);
        if (st == DEVICE_STATE_DISABLED && ContainsId(hidden, chosen)) {
            SetVisible(chosen, true);
            st = DeviceState(chosen);
        }
        if (st == DEVICE_STATE_ACTIVE) target = chosen;
    }
    // Chosen device unplugged: keep whatever is default now, else bring back one we hid,
    // so the PC is never left with no microphone/speaker. The choice itself is kept, so the
    // chosen device takes over again as soon as it is plugged back in.
    if (target.empty()) {
        std::wstring cur = DefaultIdForRole(flow, eConsole);
        if (!cur.empty() && DeviceState(cur) == DEVICE_STATE_ACTIVE) target = cur;
    }
    if (target.empty()) {
        std::vector<std::wstring> active = IdsInState(flow, DEVICE_STATE_ACTIVE);
        if (!active.empty()) target = active.front();
    }
    if (target.empty()) {
        for (const auto& id : hidden) {
            if (DeviceState(id) != DEVICE_STATE_DISABLED) continue;
            SetVisible(id, true);
            if (DeviceState(id) == DEVICE_STATE_ACTIVE) { target = id; break; }
            SetVisible(id, false);
        }
    }
    if (target.empty()) return true;  // nothing connected at all
    if (chosen.empty()) SaveRegString(ChosenValue(flow), target);

    if (_wcsicmp(DefaultIdForRole(flow, eConsole).c_str(), target.c_str()) != 0 ||
        _wcsicmp(DefaultIdForRole(flow, eCommunications).c_str(), target.c_str()) != 0 ||
        _wcsicmp(DefaultIdForRole(flow, eMultimedia).c_str(), target.c_str()) != 0) {
        if (!SetDefaultAllRoles(target)) ok = false;
    }

    bool listChanged = false;
    for (const auto& id : IdsInState(flow, DEVICE_STATE_ACTIVE)) {
        if (_wcsicmp(id.c_str(), target.c_str()) == 0) continue;
        if (FAILED(SetVisible(id, false))) { ok = false; continue; }
        if (!ContainsId(hidden, id)) { hidden.push_back(id); listChanged = true; }
    }
    // The kept device is no longer "hidden by us".
    auto it = std::remove_if(hidden.begin(), hidden.end(),
                             [&](const std::wstring& x) { return _wcsicmp(x.c_str(), target.c_str()) == 0; });
    if (it != hidden.end()) { hidden.erase(it, hidden.end()); listChanged = true; }
    if (listChanged) SaveIdList(HiddenListValue(flow), hidden);
    return ok;
}

void RestoreFlow(EDataFlow flow) {
    std::vector<std::wstring> hidden = LoadIdList(HiddenListValue(flow));
    // No state check here: this also runs from the watchdog and at Windows shutdown, where the
    // device enumerator may not exist. Enabling an endpoint that is already enabled is harmless.
    for (const auto& id : hidden) SetVisible(id, true);
    if (!hidden.empty()) SaveIdList(HiddenListValue(flow), {});
}

std::wstring GetDefaultId(EDataFlow flow) {
    if (!g_enum) return L"";
    IMMDevice* dev = nullptr;
    if (FAILED(g_enum->GetDefaultAudioEndpoint(flow, eConsole, &dev)) || !dev) return L"";
    LPWSTR rawId = nullptr;
    std::wstring res;
    if (SUCCEEDED(dev->GetId(&rawId)) && rawId) {
        res = rawId;
        CoTaskMemFree(rawId);
    }
    dev->Release();
    return res;
}

void EnumFlow(EDataFlow flow, DeviceKind kind, const std::wstring& defaultId, std::vector<AudioDevice>& out) {
    if (!g_enum) return;
    std::vector<std::wstring> hidden = LoadIdList(HiddenListValue(flow));
    IMMDeviceCollection* col = nullptr;
    if (FAILED(g_enum->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE | DEVICE_STATE_DISABLED, &col)) || !col) return;
    UINT count = 0;
    col->GetCount(&count);
    for (UINT i = 0; i < count; i++) {
        IMMDevice* dev = nullptr;
        if (FAILED(col->Item(i, &dev)) || !dev) continue;
        LPWSTR rawId = nullptr;
        std::wstring id;
        if (SUCCEEDED(dev->GetId(&rawId)) && rawId) {
            id = rawId;
            CoTaskMemFree(rawId);
        }
        DWORD state = 0;
        dev->GetState(&state);
        bool hiddenByUs = false;
        if (state == DEVICE_STATE_DISABLED) {
            // Only list devices that single-device mode hid; ones the user disabled stay out.
            if (!ContainsId(hidden, id)) {
                dev->Release();
                continue;
            }
            hiddenByUs = true;
        }
        std::wstring name;
        IPropertyStore* props = nullptr;
        if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props)) && props) {
            PROPVARIANT pv;
            PropVariantInit(&pv);
            if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
                name = pv.pwszVal;
            }
            PropVariantClear(&pv);
            props->Release();
        }
        dev->Release();
        if (id.empty()) continue;
        if (name.empty()) name = (kind == DeviceKind::Speaker) ? L"Audio Output" : L"Microphone";

        AudioDevice item;
        item.id = id;
        item.name = name;
        item.kind = kind;
        item.isDefault = (!defaultId.empty() && _wcsicmp(id.c_str(), defaultId.c_str()) == 0);
        item.isHidden = hiddenByUs;
        LoadDevicePrefs(id, item.isPinned, item.customLabel);
        out.push_back(std::move(item));
    }
    col->Release();
}

}  // namespace

namespace audio {

bool Init(HWND notifyWnd, UINT changeMsg) {
    g_notifyWnd = notifyWnd;
    g_changeMsg = changeMsg;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        LoadPinnedOrderUnlocked();
    }
    if (!g_enum) {
        HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                      __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&g_enum));
        if (FAILED(hr) || !g_enum) return false;
        g_client = new NotificationClient();
        g_enum->RegisterEndpointNotificationCallback(g_client);
    }
    RefreshDevices();
    return true;
}

void Shutdown() {
    ReleaseMicMeter();
    if (g_enum) {
        if (g_client) {
            g_enum->UnregisterEndpointNotificationCallback(g_client);
            g_client->Release();
            g_client = nullptr;
        }
        g_enum->Release();
        g_enum = nullptr;
    }
    std::lock_guard<std::mutex> lk(g_mu);
    g_devices.clear();
}

void RefreshDevices() {
    std::vector<AudioDevice> next;
    std::wstring defOut = GetDefaultId(eRender);
    std::wstring defIn = GetDefaultId(eCapture);
    EnumFlow(eRender, DeviceKind::Speaker, defOut, next);
    EnumFlow(eCapture, DeviceKind::Mic, defIn, next);

    std::lock_guard<std::mutex> lk(g_mu);
    g_devices = std::move(next);
}

std::vector<AudioDevice> GetAllDevices(DeviceKind kind) {
    std::lock_guard<std::mutex> lk(g_mu);
    std::vector<AudioDevice> res;
    for (const auto& d : g_devices) {
        if (d.kind == kind) res.push_back(d);
    }
    return res;
}

std::vector<AudioDevice> GetPinnedDevices() {
    std::lock_guard<std::mutex> lk(g_mu);
    std::vector<AudioDevice> pinned;
    for (const auto& d : g_devices) {
        if (d.isPinned && d.kind == DeviceKind::Speaker) pinned.push_back(d);
    }
    for (const auto& d : g_devices) {
        if (d.isPinned && d.kind == DeviceKind::Mic) pinned.push_back(d);
    }

    std::vector<AudioDevice> res;
    res.reserve(pinned.size());
    std::vector<bool> used(pinned.size(), false);
    for (const auto& id : g_pinnedOrder) {
        for (size_t i = 0; i < pinned.size(); i++) {
            if (!used[i] && _wcsicmp(pinned[i].id.c_str(), id.c_str()) == 0) {
                res.push_back(pinned[i]);
                used[i] = true;
                break;
            }
        }
    }
    bool added = false;
    for (size_t i = 0; i < pinned.size(); i++) {
        if (!used[i]) {
            res.push_back(pinned[i]);
            g_pinnedOrder.push_back(pinned[i].id);
            added = true;
        }
    }
    if (added) SavePinnedOrderUnlocked();
    return res;
}

bool SetDefaultDevice(const std::wstring& deviceId) {
    if (deviceId.empty()) return false;
    bool ok = false;

    EDataFlow flow = eRender;
    if (FlowOf(deviceId, flow) && LockOn(flow)) {
        // Single-device mode: remember the choice, then show this one and hide the rest.
        SaveRegString(ChosenValue(flow), deviceId);
        EnforceFlow(flow);
        ok = (_wcsicmp(DefaultIdForRole(flow, eConsole).c_str(), deviceId.c_str()) == 0);
    } else {
        ok = SetDefaultAllRoles(deviceId);
    }

    RefreshDevices();
    return ok;
}

bool IsSingleDeviceMode(DeviceKind kind) {
    return LockOn(kind == DeviceKind::Mic ? eCapture : eRender);
}

bool SetSingleDeviceMode(DeviceKind kind, bool on) {
    EDataFlow flow = (kind == DeviceKind::Mic) ? eCapture : eRender;
    bool ok = true;
    if (on) {
        SaveRegString(ChosenValue(flow), GetDefaultId(flow));
        SaveLockOn(flow, true);
        ok = EnforceFlow(flow);
        if (!ok) {
            // Windows refused to hide devices: undo, so nothing is left half-done.
            SaveLockOn(flow, false);
            RestoreFlow(flow);
        }
    } else {
        SaveLockOn(flow, false);
        RestoreFlow(flow);
        std::wstring chosen = LoadRegString(ChosenValue(flow));
        if (!chosen.empty() && DeviceState(chosen) == DEVICE_STATE_ACTIVE) SetDefaultAllRoles(chosen);
    }
    RefreshDevices();
    return ok;
}

void EnforceSingleDeviceMode() {
    EnforceFlow(eRender);
    EnforceFlow(eCapture);
}

void ReleaseSingleDeviceMode() {
    RestoreFlow(eRender);
    RestoreFlow(eCapture);
}

void RestoreAllHiddenDevices() {
    SaveLockOn(eRender, false);
    SaveLockOn(eCapture, false);
    RestoreFlow(eRender);
    RestoreFlow(eCapture);
}

void SetPinned(const std::wstring& deviceId, bool pinned) {
    SaveDevicePinned(deviceId, pinned);
    std::lock_guard<std::mutex> lk(g_mu);
    for (auto& d : g_devices) {
        if (d.id == deviceId) d.isPinned = pinned;
    }
    if (pinned) {
        bool exists = false;
        for (const auto& id : g_pinnedOrder) {
            if (_wcsicmp(id.c_str(), deviceId.c_str()) == 0) { exists = true; break; }
        }
        if (!exists) {
            g_pinnedOrder.push_back(deviceId);
            SavePinnedOrderUnlocked();
        }
    } else {
        auto it = std::remove_if(g_pinnedOrder.begin(), g_pinnedOrder.end(),
                                 [&](const std::wstring& id) { return _wcsicmp(id.c_str(), deviceId.c_str()) == 0; });
        if (it != g_pinnedOrder.end()) {
            g_pinnedOrder.erase(it, g_pinnedOrder.end());
            SavePinnedOrderUnlocked();
        }
    }
}

void SetCustomLabel(const std::wstring& deviceId, const std::wstring& label) {
    SaveDeviceLabel(deviceId, label);
    std::lock_guard<std::mutex> lk(g_mu);
    for (auto& d : g_devices) {
        if (d.id == deviceId) d.customLabel = label;
    }
}

bool IsReorderMode() {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_reorderMode;
}

void SetReorderMode(bool on) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_reorderMode = on;
}

void MovePinnedSlot(int fromIdx, int toIdx) {
    std::lock_guard<std::mutex> lk(g_mu);
    // Build current visible pinned order first
    std::vector<std::wstring> visible;
    std::vector<std::wstring> allPinned;
    for (const auto& d : g_devices) {
        if (d.isPinned) allPinned.push_back(d.id);
    }
    std::vector<bool> used(allPinned.size(), false);
    for (const auto& id : g_pinnedOrder) {
        for (size_t i = 0; i < allPinned.size(); i++) {
            if (!used[i] && _wcsicmp(allPinned[i].c_str(), id.c_str()) == 0) {
                visible.push_back(allPinned[i]);
                used[i] = true;
                break;
            }
        }
    }
    for (size_t i = 0; i < allPinned.size(); i++) {
        if (!used[i]) visible.push_back(allPinned[i]);
    }

    int n = static_cast<int>(visible.size());
    if (fromIdx < 0 || fromIdx >= n || toIdx < 0 || toIdx >= n || fromIdx == toIdx) return;

    std::wstring moved = std::move(visible[fromIdx]);
    visible.erase(visible.begin() + fromIdx);
    visible.insert(visible.begin() + toIdx, std::move(moved));

    // Preserve any disconnected pinned IDs at the end
    for (const auto& id : g_pinnedOrder) {
        bool inVisible = false;
        for (const auto& v : visible) {
            if (_wcsicmp(v.c_str(), id.c_str()) == 0) { inVisible = true; break; }
        }
        if (!inVisible) visible.push_back(id);
    }
    g_pinnedOrder = std::move(visible);
    SavePinnedOrderUnlocked();
}

std::wstring DefaultShortLabel(const std::wstring& deviceName) {
    // Prefer the descriptive name inside parentheses if the prefix is generic
    // e.g. "Headphones (AirPods Pro)" -> "AirPods Pro" -> "Ai"
    //      "Microphone (HyperX QuadCast)" -> "HyperX QuadCast" -> "Hy"
    std::wstring src = deviceName;
    size_t openP = src.find(L'(');
    size_t closeP = src.rfind(L')');
    if (openP != std::wstring::npos && closeP != std::wstring::npos && closeP > openP + 1) {
        std::wstring prefix = src.substr(0, openP);
        for (wchar_t& c : prefix) c = static_cast<wchar_t>(std::towlower(c));
        if (prefix.find(L"headphone") != std::wstring::npos ||
            prefix.find(L"headset") != std::wstring::npos ||
            prefix.find(L"speaker") != std::wstring::npos ||
            prefix.find(L"microphone") != std::wstring::npos ||
            prefix.find(L"mic") != std::wstring::npos ||
            prefix.find(L"earphone") != std::wstring::npos ||
            prefix.find(L"line") != std::wstring::npos ||
            prefix.find(L"digital") != std::wstring::npos ||
            prefix.find(L"audio") != std::wstring::npos ||
            prefix.find(L"سماع") != std::wstring::npos ||
            prefix.find(L"ميكروفون") != std::wstring::npos) {
            src = src.substr(openP + 1, closeP - openP - 1);
        }
    }

    // Take up to 2 leading alphanumeric characters (UTF-16 safe for BMP; handles surrogates as 1 unit)
    std::wstring res;
    int count = 0;
    for (size_t i = 0; i < src.size() && count < 2; i++) {
        wchar_t ch = src[i];
        if (ch >= 0xD800 && ch <= 0xDBFF && i + 1 < src.size()) {
            res.push_back(ch);
            res.push_back(src[i + 1]);
            i++;
            count++;
            continue;
        }
        if (std::iswalnum(ch)) {
            res.push_back(ch);
            count++;
        }
    }
    if (res.empty() && !src.empty()) {
        res = src.substr(0, std::min<size_t>(2, src.size()));
    }
    return res;
}

std::wstring DisplayLabel(const AudioDevice& dev) {
    if (!dev.customLabel.empty()) return dev.customLabel;
    return DefaultShortLabel(dev.name);
}

void ReleaseMicMeterUnlocked() {
    if (g_micClient) {
        g_micClient->Stop();
    }
    if (g_micCapture) {
        g_micCapture->Release();
        g_micCapture = nullptr;
    }
    if (g_micClient) {
        g_micClient->Release();
        g_micClient = nullptr;
    }
    if (g_micMeter) {
        g_micMeter->Release();
        g_micMeter = nullptr;
    }
    g_micMeterId.clear();
}

void ReleaseMicMeter() {
    std::lock_guard<std::mutex> lk(g_mu);
    ReleaseMicMeterUnlocked();
}

float GetDefaultMicPeak() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_enum) return 0.0f;

    std::wstring defId;
    for (const auto& d : g_devices) {
        if (d.kind == DeviceKind::Mic && d.isDefault) {
            defId = d.id;
            break;
        }
    }
    if (defId.empty()) {
        ReleaseMicMeterUnlocked();
        return 0.0f;
    }

    if (!g_micMeter || _wcsicmp(g_micMeterId.c_str(), defId.c_str()) != 0) {
        ReleaseMicMeterUnlocked();
        IMMDevice* dev = nullptr;
        if (SUCCEEDED(g_enum->GetDefaultAudioEndpoint(eCapture, eConsole, &dev)) && dev) {
            if (SUCCEEDED(dev->Activate(__uuidof(IAudioMeterInformation), CLSCTX_ALL, nullptr,
                                        reinterpret_cast<void**>(&g_micMeter))) && g_micMeter) {
                g_micMeterId = defId;
            }
            // Start a lightweight shared-mode capture stream so Windows updates the endpoint
            // peak meter even when no other application is recording.
            if (SUCCEEDED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                        reinterpret_cast<void**>(&g_micClient))) && g_micClient) {
                WAVEFORMATEX* wf = nullptr;
                if (SUCCEEDED(g_micClient->GetMixFormat(&wf)) && wf) {
                    if (SUCCEEDED(g_micClient->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, 1000000, 0, wf, nullptr))) {
                        g_micClient->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void**>(&g_micCapture));
                        g_micClient->Start();
                    }
                    CoTaskMemFree(wf);
                }
            }
            dev->Release();
        }
    }

    if (g_micCapture) {
        UINT32 packetLen = 0;
        while (SUCCEEDED(g_micCapture->GetNextPacketSize(&packetLen)) && packetLen > 0) {
            BYTE* data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            if (FAILED(g_micCapture->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) break;
            g_micCapture->ReleaseBuffer(frames);
        }
    }

    if (!g_micMeter) return 0.0f;
    float peak = 0.0f;
    if (FAILED(g_micMeter->GetPeakValue(&peak))) {
        ReleaseMicMeterUnlocked();
        return 0.0f;
    }
    if (peak < 0.0f) peak = 0.0f;
    if (peak > 1.0f) peak = 1.0f;
    return peak;
}

}  // namespace audio
