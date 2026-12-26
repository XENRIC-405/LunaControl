# LunaControl

<p align="center"><img src="icon.png" width="160" alt="LunaControl icon"></p>

A lightweight native Windows control panel for the **Lenovo Legion Go (first
generation)** — a single-exe alternative to Legion Space and GoTweaks.
English UI by default, Russian switchable in Appearance.

## Screenshots

<table>
  <tr>
    <td align="center"><img src="docs/screenshots/panel.png" width="260" alt="Panel sections"><br>Panel sections</td>
    <td align="center"><img src="docs/screenshots/tdp.png" width="260" alt="Modes (TDP) and EPP"><br>Modes (TDP) and EPP</td>
    <td align="center"><img src="docs/screenshots/fan-fps.png" width="260" alt="FPS limit and fan curve"><br>FPS limit and fan curve</td>
  </tr>
  <tr>
    <td align="center"><img src="docs/screenshots/overlay-settings.png" width="260" alt="Overlay settings"><br>Overlay settings</td>
    <td align="center"><img src="docs/screenshots/overlay-ingame.png" width="260" alt="Overlay in game"><br>Overlay in game</td>
    <td align="center"><img src="docs/screenshots/gamepad.png" width="260" alt="Gamepad settings"><br>Gamepad: vibration, lighting, remap</td>
  </tr>
</table>

## Features

- Performance modes (Quiet / Balanced / Performance / Custom) with real
  SPL/SPPT/FPPT limits read from firmware, CPU/GPU priority (EPP), CPU
  thread limit / core parking, CPU Boost
- Fan curve editor (10 points), full-speed fan, per-mode limits
- FPS limiter via RTSS, display resolution/refresh/brightness, volume,
  microphone mute, warm evening screen filter
- Built-in overlay: FPS/frame time graph, power, limits, CPU/GPU/RAM/VRAM,
  temperatures, fan, battery with time estimate, ping; palettes, alert
  highlighting
- Gamepad: vibration, stick lighting, touchpad, button remapping, macros
  (record keyboard/mouse combos), gyro, dead zones, calibration
  (sticks/triggers/gyro), button/stick test, Legion L/R short + long press
- Profiles with names, auto-profile per game, save/restore all settings,
  export/import settings as one file
- Collapsible section panel (accordion), gamepad stick navigation
  (A select, B back, LB/RB sections), 10 themes, tray icon
- Wi-Fi/Bluetooth toggles with Bluetooth recovery on startup,
  80% charge limit, battery health/cycles and time estimate
- Tools section: one-click downloads of open monitoring tools
- Update check via GitHub Releases (defaults to `XENRIC-405/LunaControl`,
  override with `[update] repo=owner/name`
  in `lunacontrol.ini`)

Hotkeys: `Ctrl+Alt+C` panel, `Ctrl+Alt+O` overlay layout, `Ctrl+Alt+Q` quit,
`Esc` hide. Overlay needs borderless mode in games.

## Requirements

- Windows 11 on a **Lenovo Legion Go (first generation)**. Admin rights
  are needed for firmware writes — LunaControl self-elevates on start.
- **[RTSS](https://www.guru3d.com/download/rtss-rivatuner-statistics-server-download/)**
  (RivaTuner Statistics Server, also bundled with MSI Afterburner) —
  required for the FPS limiter and for FPS / frame time in the overlay.
  Without RTSS running those values stay empty; everything else works.
  The Tools section in LunaControl has a Page button that opens the
  download page.
- **[HWiNFO](https://www.hwinfo.com/download/)** — required for the
  detailed overlay sensor values (CPU/GPU load and clocks, RAM/VRAM
  usage). Set HWiNFO's language to **English** and enable
  **Shared Memory Support** in its settings, then keep it running in the
  background. Without HWiNFO the overlay still shows firmware values
  (temperatures, fan, power, limits, battery). The Tools section can
  download the portable version in one click.
- Optional: LibreHardwareMonitor, PresentMon and CapFrameX for extra
  monitoring — downloadable from the Tools section.

## Build

Single C++17 Win32 source, no dependencies beyond Windows SDK libraries.
With [Zig](https://ziglang.org/) as the cross compiler:

```
zig c++ -target x86_64-windows-gnu -O2 -std=c++17 -Wl,--subsystem,windows ^
  -o LunaControl.exe src/main.cpp -lcomctl32 -lole32 -loleaut32 -lpowrprof ^
  -lsetupapi -lcfgmgr32 -lwlanapi -liphlpapi -lws2_32 -lwininet -lbcrypt ^
  -ldwmapi -lshell32 -luser32 -lgdi32 -ladvapi32 -lwinmm -lcomdlg32
```

Settings live in `lunacontrol.ini` beside the exe (sample included);
profiles in `lunacontrol-profiles.ini`. The program self-elevates
(firmware WMI writes need admin) and writes `lunacontrol.log` beside the exe.

## Credits

- [GoTweaks](https://github.com/) (MIT) — fan curve format, gamepad
  protocol, charge limit, core parking approach
- hid-lenovo-go Linux kernel driver — controller calibration protocol
- Nefarius.Utilities.Bluetooth / HandheldCompanion — Bluetooth radio toggle
- LLG community scripts — firmware feature codes

## Disclaimer

Unofficial community tool, not affiliated with Lenovo. It writes firmware
power/fan settings; use at your own risk. Keep the Lenovo installer handy
if you remove Legion Space. Controller firmware updates are not supported.
