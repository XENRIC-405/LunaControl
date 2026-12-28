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

## What's new in v2.4.11

- Developer feedback: a block at the bottom of Advanced
  with Telegram and GitHub buttons, for users who found
  the program elsewhere — questions, bugs and ideas go
  straight to the developer.

## What's new in v2.4.10

- Fixed scrolling back to the top. With a section expanded,
  wheel-up and swipe-down could not return the panel to
  position 0 and the first section header stayed clipped:
  the target position went negative near the top and that
  scroll request was silently dropped. The target is now
  clamped to the valid range up front, so top and bottom
  are exact.

## What's new in v2.4.9

- The mouse wheel scrolls the panel from anywhere over it,
  even when focus moved to the game or another window after
  a tile action (snip, keyboard). Windows delivers the
  wheel to the focus window, so the topmost panel used to
  miss it and only touch swipe scrolled. Over sliders the
  wheel still adjusts the value.

## What's new in v2.4.8

- Tiles: a new first panel section. Frequent functions as
  tiles, 3 per row, name + state, blue tile = function on.
  The count is configurable ("+ Add", max 12); in Edit mode
  tap a tile to select it, arrows change its function,
  Remove deletes it. Gamepad: A runs the tile, stick
  left/right on a tile in edit mode changes its function.
- Tile functions: TDP mode cycle, FPS limit cycle, overlay
  on/off, keyboard, screenshot, snip, hibernate, warm
  filter, Bluetooth, Wi-Fi, mute, mic mute, profiles 1-4,
  next/previous window, gyro mouse, session recording,
  80% charge limit, CPU Boost. Actions reuse the same
  handlers as their sections; state refreshes immediately
  and when the panel opens.
- Defaults: TDP, Overlay, FPS, Keyboard, Warm, Bluetooth.
  Stored in `lunacontrol.ini` `[tiles]`, included in
  settings export/import, restored by auto-setup. An
  existing ini is never overwritten: on first run the
  `[tiles]` section is merged in with the defaults.

## What's new in v2.4.7

- Auto-setup now sets the main functions exactly to the
  defaults: FPS limit off; overlay off (alerts and battery
  time on, top layout, font 16); vibration weak, FPS mode,
  stick light off (brightness 100%, white, static), touchpad
  on, touchpad vibration weak; Y1/Y2/Y3/M2/M3 default;
  Legion L panel, R keyboard, L long overlay, R long
  nothing; macros empty; firmware gyro off; gyro mouse off
  (sensitivity 70/70, deadzone 3, system source, no
  activation button, hold, delay 0.3 s, no inversion);
  stick deadzones 4%/4%; auto profile off with no bindings;
  sessions off; 80% charge limit on; CPU Boost off;
  autostart on; update check on startup off. Bluetooth and
  Wi-Fi are not touched. A timestamped ini backup folder is
  made first, every step logs, and the final status names
  how many steps failed.
- The same values are the fresh-install defaults (weak
  vibration, weak touchpad vibration, overlay font 16,
  sessions off). An existing lunacontrol.ini is never
  overwritten: replace only the exe.

## What's new in v2.4.6

- Advanced: "Auto-configure LunaControl" button. One press
  enables the basics and verifies each step: autostart with
  Windows, overlay with basic blocks (if it was off), session
  recording, a settings snapshot; RTSS and HWiNFO are checked
  and, if no data is flowing, the same install-and-configure
  cycle as the Tools buttons starts. Safe to press again,
  existing choices are kept, every step logs, a failed step
  stops the cycle honestly.
- Autostart: on launch the entry is reconciled with reality.
  A stale exe path (program moved) is rewritten; an entry
  disabled in Windows Task Manager (checkbox on, but nothing
  starts after reboot) is re-enabled. The checkbox always
  shows the actual entry.
- Vibration: level/mode/touchpad writes get a confirming
  second write, and saved values are re-written when
  controllers reconnect — firmware can drop them across
  sleep/detach and has no readback.
- Controller listener: read errors back off 1/2/5/10 s
  between reopens instead of hammering every second; first
  failure and a summary are logged, backoff resets on the
  first good read.
- Bluetooth: after startup recovery the radio is re-searched
  for up to 5 s so the toggle shows the truth; err 259 log
  spam removed.
- SetMute S_FALSE (already in the desired state) is no
  longer logged as an error.

## What's new in v2.4.5

- Sessions: fixed the section layout overlap. The session
  selector did not shift when the list shrank while the
  summary title did. All elements now shift strictly one
  after another, and text height is measured from actual
  wrapping at the current panel width.

## What's new in v2.4.4

- Sessions: the section height fits its content — no empty
  reserved fields, short with no sessions.
- A session starts exactly on the FPS counter: only when RTSS
  reports frames for that process, and ends when frames stop or
  the process exits. Profile binding and manual marking never
  start a session by themselves.
- Manual lists in Sessions: mark the current program as a game
  or exclude it, with per-item removal, stored in the ini.
  Exclusion beats marking and frames.

## What's new in v2.4.3

- Sessions privacy: a session is recorded only for a confirmed
  game — RTSS frames for the process or an auto-profile binding.
  Full screen alone does not count as a game. Browsers,
  messengers, Muse, Explorer and system windows are excluded
  even with RTSS frames. Session data stays locally in the
  Sessions folder and is never sent anywhere. A "Delete all
  sessions" button with confirmation was added.

## What's new in v2.4.2

- Tools: RTSS gets an "Install and configure" button. If RTSS is
  installed and running, the status says it already works, verified
  via shared memory; if installed but not running, LunaControl
  launches it and verifies shared memory. If not installed: guru3d
  offers no stable direct installer file URL, only the download
  page, so the button opens the official guru3d page, the status
  honestly asks to download the installer and run the setup wizard,
  and the program waits up to 10 minutes for the installation to
  appear, then launches RTSS and verifies shared memory. The RTSS
  profile is not edited by file: the FPS limit already goes through
  the official RTSSHooks API.

## What's new in v2.4.1

- Tools: HWiNFO requires administrator rights and the plain
  launch in the install cycle failed with error 740. On that
  error the launch now retries through the administrator
  prompt (UAC), still minimized. Cancelling the prompt is
  reported honestly in the status, and the launch error code
  is shown in the status and the log.

## What's new in v2.4.0

- Tools: HWiNFO and LibreHardwareMonitor install with one
  "Install and configure" button: download from the official
  address (SHA-256 in the log), extraction into
  Tools\HWiNFO or Tools\LibreHardwareMonitor via the system
  tar.exe with archive path checks, config-file setup as
  before (backup, safe to press again), minimized launch and
  verification that data flows (HWiNFO Shared Memory readable,
  LibreHardwareMonitor web server on 127.0.0.1:8085). Status
  shows every step; failures are reported in status and log.
  An already running program is not disturbed. RTSS is
  untouched at this stage, status only as before

## What's new in v2.3.9

- HWiNFO sensors (overlay and sessions) are matched by stable
  sensorID + readingID + type instead of names: the HWiNFO UI
  language no longer matters, Russian works the same as English.
  The English original label remains as a fallback for other
  hardware. The first HWiNFO read logs how many sensors matched
  by ID vs by name

## What's new in v2.3.8

- Gyro mouse: fresh-install defaults per the user's screenshot:
  sensitivity 70/70, dead zone 3, System source, activation
  button "None (always)", hold mode, activation delay 0.3 s,
  inversions off, gyro mouse itself off (checkbox unchecked).
  An existing ini is unchanged

## What's new in v2.3.7

- Gyro mouse: the source choice is back (Right / Left / Average
  of both / System (WinRT) arrows); system is the default, best
  in on-device tests. Saved source values in ini and profiles
  are respected again
- Fresh-install defaults: sensitivity 30/30, dead zone 3,
  activation button unassigned (user picks), hold mode, activation delay 0.0 s,
  inversions off. An existing ini is unchanged

## What's new in v2.3.6

- Gyro mouse: system WinRT sensor only, the source choice is
  removed from the UI (proven on device: incomparable with HID).
  Recommended settings are now the fresh-install defaults:
  sensitivity 160/160, dead zone 3, activation button Y2, hold
  mode, activation delay 0.4 s. Old source values in ini and
  profiles are ignored, other settings unchanged. If the system
  sensor is unavailable, the program says so in status and log
  and quietly uses the controllers

## What's new in v2.3.5

- Gyro mouse: new "System (WinRT)" source — the Windows system
  sensor (ACPI AMDI0080, proven by diagnostic on device): floating
  deg/s values, ~25 readings/s, continuous signal at slow tilt,
  without the 8-bit HID controller stream quantization and its
  pauses. Source arrows: Right / Left / Average of both / System
  (WinRT); fresh installs default to system, a saved ini/profile
  choice is unchanged. If the system sensor is unavailable, the
  program says so in status and log and uses average of both.
  Same 0-300 sensitivity scale: at 160 an ordinary tilt matches
  HID speed; dead zone keeps its meaning (deg/s threshold)

## What's new in v2.3.4

- Gyro mouse: removed the v2.3.3 velocity decay between impulses —
  tested on device, it made fine movement less smooth and added
  inertia. Smoothing is back to v2.3.2 (soft deadzone kept); the
  "Average of both" weighting toward the precise left controller
  stays and is now the default for fresh installs; a saved ini
  choice is unchanged

## What's new in v2.3.3

- Gyro mouse pause smoothing at slow tilt: diagnostics showed no
  finer gyro data in the HID stream and a coarse right controller
  (minimum deviation 13 vs 1 on the left), so cursor velocity now
  decays smoothly between signal impulses and "Average of both"
  weights the precise left controller; rest stays still, releasing
  the activation button stops instantly

## What's new in v2.3.2

- Gyro mouse soft deadzone: a slow fine turn no longer pauses at
  high sensitivity (above 100); a small sustained tilt moves the
  cursor slowly instead of being dropped, rest stays still, fast
  turns unchanged. Deadzone setting keeps its meaning

## What's new in v2.3.1

- Gyro mouse sensitivity X/Y range raised to 0-300 (was 0-100);
  saved values and profiles unchanged
- "Next window" / "Previous window" actions cycle focus through
  all visible windows instead of bouncing between two apps like
  Alt+Tab; available as macro presets, in Quick actions, and in
  extra-button / Legion L/R assignments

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
  (record keyboard/mouse combos, triggered directly from Y1/Y2/Y3/M2/M3
  HID button bits), firmware gyro plus own precise gyro mouse (raw HID
  axes, movement only, no clicks, activation button hold/toggle),
  dead zones, calibration (sticks/triggers/gyro), button/stick test,
  Legion L/R short + long press. Note: on the tested device the firmware
  ignores extra-button remapping to plain gamepad/key/mouse actions;
  macros work via direct button reading while LunaControl runs
- Game session recorder (Sessions section): per-second samples while the
  game is foreground, per-session summaries in `Sessions\` (text + CSV,
  last 50), and rule-based recommendations over several sessions of one
  game, each citing its numbers; advice only, settings never change
  by themselves
- Profiles with names, auto-profile per game, save/restore all settings,
  export/import settings as one file
- Collapsible section panel (accordion), gamepad stick navigation
  (A select, B back, LB/RB sections), 10 themes, tray icon
- Wi-Fi/Bluetooth toggles with Bluetooth recovery on startup,
  80% charge limit, battery health/cycles and time estimate
- Tools section: one-click downloads of open monitoring tools, a status
  line per program, and one-button auto-configuration of HWiNFO and
  LibreHardwareMonitor through their settings files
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
  usage). Enable **Shared Memory Support** (any HWiNFO UI
  language works — sensors are matched by stable IDs) in its settings, then keep it running in the
  background. Without HWiNFO the overlay still shows firmware values
  (temperatures, fan, power, limits, battery). The Tools section can
  download the portable version in one click; after extracting it into
  the Tools folder, the Auto-configure button enables Shared Memory
  Support, sensors-only mode and minimize-to-tray in HWiNFO64.INI
  (other settings preserved, one-time .bak-lunacontrol backup). Note:
  the free HWiNFO turns Shared Memory off after 12 hours of runtime —
  restart HWiNFO or re-enable it; LunaControl's status line says so.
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

## Feedback

Found LunaControl somewhere other than GitHub? Questions, bugs and
ideas are welcome:

- Telegram: https://t.me/simple_passerby
- GitHub: https://github.com/XENRIC-405/LunaControl

## Credits

- [GoTweaks](https://github.com/) (MIT) — fan curve format, gamepad
  protocol, charge limit, core parking approach
- [GoTweaks Lite](https://github.com/Rayekkk/GoTweaks-Lite) (MIT) —
  "Gaming" fan curve preset values (its Performance preset)
- hid-lenovo-go Linux kernel driver — controller calibration protocol
- Nefarius.Utilities.Bluetooth / HandheldCompanion — Bluetooth radio toggle
- LLG community scripts — firmware feature codes

## Disclaimer

Unofficial community tool, not affiliated with Lenovo. It writes firmware
power/fan settings; use at your own risk. Keep the Lenovo installer handy
if you remove Legion Space. Controller firmware updates are not supported.
