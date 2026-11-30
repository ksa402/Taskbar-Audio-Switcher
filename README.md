# Taskbar Audio Switcher

A lightweight, native Win32 C++ taskbar widget for Windows 10 & Windows 11 that lets you pin your favorite **Speakers (Output)** and **Microphones (Input)** directly onto the taskbar and switch the Windows default device with **a single click**.

## Screenshots

| Taskbar Widget | Device Picker & Custom Labels |
| :---: | :---: |
| ![Taskbar Widget](docs/taskbar.png) | ![Device Picker](docs/picker.png) |

## Idea & Features

- **One-Click Default Switching**:
  - Pin as many speakers (`🎧`) and microphones (`🎤`) as you want directly onto the taskbar.
  - Click any pinned speaker or microphone to immediately make it the Windows default device (for Console, Multimedia, and Communications).
  - The currently active default speaker and microphone are subtly highlighted so you always know which devices are active.
- **Smart Abbreviations & Custom Emoji/Text Labels**:
  - Automatically generates a clean 2-letter abbreviation from the real device name (ignoring generic prefixes like `Headphones (` or `Microphone (`).
  - You can also type **any custom short label or color emoji** (e.g., `🎮`, `💼`, `HX`, `AP`, or Arabic text) next to each device, rendered crisply via Direct2D/DirectWrite (`ENABLE_COLOR_FONT`).
- **Live Device Picker Flyout**:
  - Click `+` (or right-click → **Manage Speakers, Microphones & Labels...**) to check/uncheck devices, activate any device, or edit custom labels live.
  - Automatically updates when devices are plugged in, unplugged, or changed in Windows Settings (`IMMNotificationClient`).
- **Multi-Monitor & Zero Overlap**:
  - Appears on all connected monitor taskbars (`Shell_TrayWnd` and `Shell_SecondaryTrayWnd`) and automatically positions itself without overlapping Windows tray icons or sibling taskbar widgets.
- **Auto-Update Check**:
  - Periodically checks GitHub Releases every 3 days (and on demand from the right-click menu) and displays a subtle update indicator dot when a new release is available.
- **Bilingual & Theme-Aware**:
  - Supports **English** and **العربية**, and adapts automatically to Windows Light/Dark taskbar themes.
- **Zero Dependencies**: Single standalone static `.exe` with no .NET or external runtime required.

## Usage

1. Download **`AudioSwitcher-Setup-<version>.exe`** (recommended installer — adds Start Menu shortcut, optional autostart & uninstaller) or `AudioSwitcher-Portable-Not-Recommended.exe` from the [latest release](../../releases/latest) and run it.

> [!NOTE]
> **Windows SmartScreen Notice:** Because this is a free open-source app without a paid Code Signing certificate, Windows may show *"Windows protected your PC"* on first run. Click **More info** → **Run anyway** to proceed. You can also inspect and build the full source code yourself using `build.bat`.

2. Click **`🎧🎤 +`** on the taskbar to open the device list, check the speakers and microphones you want pinned, and optionally set custom short labels or emojis.
3. Click any pinned icon on the taskbar to switch the system default speaker or microphone immediately.
4. **Right-click** for options:
   - Manage Speakers, Microphones & Labels...
   - Show labels next to icons
   - Show background
   - Start with Windows
   - Language (`English` / `العربية`)
   - Check for Updates...
   - Exit

## Building from Source

Requires MSVC Build Tools (`cl.exe` and `rc.exe` / Windows 10+ SDK).

```bat
build.bat
```

This produces a standalone `AudioSwitcher.exe`.

## Support

If you find this project useful, you can support its development:

[![Buy Me A Coffee](https://img.shields.io/badge/Buy%20Me%20A%20Coffee-ksa402-FFDD00?style=flat&logo=buy-me-a-coffee&logoColor=black)](https://buymeacoffee.com/ksa402)

## Acknowledgments

The taskbar widget concept, layered rendering approach, and clean native Win32 architecture were inspired by [Wireless-Device-Battery-Monitor](https://github.com/krisgfx9/Wireless-Device-Battery-Monitor) by [krisgfx9](https://github.com/krisgfx9). All credit for the original taskbar integration pattern belongs to its author.

## License

[MIT](LICENSE)
