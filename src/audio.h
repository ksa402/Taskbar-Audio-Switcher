#pragma once
#include <windows.h>
#include <string>
#include <vector>

enum class AppLang {
    English = 0,
    Arabic = 1
};

enum class DeviceKind {
    Speaker = 0,
    Mic = 1
};

struct AudioDevice {
    std::wstring id;
    std::wstring name;
    DeviceKind kind = DeviceKind::Speaker;
    bool isDefault = false;
    bool isPinned = false;
    std::wstring customLabel;
};

namespace audio {

bool Init(HWND notifyWnd, UINT changeMsg);
void Shutdown();
void RefreshDevices();

std::vector<AudioDevice> GetAllDevices(DeviceKind kind);
std::vector<AudioDevice> GetPinnedDevices();

bool SetDefaultDevice(const std::wstring& deviceId);
void SetPinned(const std::wstring& deviceId, bool pinned);
void SetCustomLabel(const std::wstring& deviceId, const std::wstring& label);

bool IsReorderMode();
void SetReorderMode(bool on);
void MovePinnedSlot(int fromIdx, int toIdx);

std::wstring DefaultShortLabel(const std::wstring& deviceName);
std::wstring DisplayLabel(const AudioDevice& dev);

float GetDefaultMicPeak();
void ReleaseMicMeter();

}  // namespace audio
