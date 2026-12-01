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
    IMMDeviceCollection* col = nullptr;
    if (FAILED(g_enum->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &col)) || !col) return;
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

    if (ok) RefreshDevices();
    return ok;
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
