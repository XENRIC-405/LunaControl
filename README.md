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

## What's new in v2.6.8

- Windows version in the log at startup. Logs
  sent by other users did not show which
  Windows they run (stock or a custom build
  like Spectre). Right after the start line
  the log now writes `windows:` version,
  build with update number, architecture,
  product name, DisplayVersion and edition.
  Numbers come from RtlGetVersion (not shimmed
  by compatibility manifests), strings from
  the registry CurrentVersion key. No personal
  data: no user name, no computer name, no
  product ID. Anything unreadable is logged
  honestly as a dash with the error code,
  never guessed.

## What's new in v2.6.7

- Honest gyro-mouse source status. A user log
  showed the system WinRT sensor unavailable
  while the program silently fell back to the
  controllers' HID bytes — hence cursor pauses
  on slow tilts, with nothing visible in the
  UI. The gyro-mouse block now has a live
  source line: "system sensor working
  (WinRT)", "system sensor unavailable —
  fallback HID in use, slow tilts may pause",
  "checking…", or "controller HID" for the
  other sources (RU/EN).
- System sensor initialization now retries
  every 10 seconds instead of only at startup:
  if the sensor driver or service appears
  later, it is picked up automatically. A
  sensor that exists but delivers no fresh
  readings for over 5 seconds is honestly
  treated as unavailable and re-initialized.
  Every attempt is logged with its stage and
  error code (combase / RoInitialize /
  activation factory / GetDefault / stale
  readings).

## What's new in v2.6.6

- Overlay layout buttons (Top / Left / Hide) now
  always show the real on-screen state in either
  style. Before, with the classic layout set to
  Left and the Steam Deck style on, the bar
  rendered on top while the Left button stayed
  blue. Now the Deck style lights Top (the bar),
  Hide hides, and Left switches to the classic
  column; the classic style keeps all three
  buttons and Ctrl+Alt+O cycling
  top -> left -> hide, while the Deck style
  cycles top <-> hide and the section hint says
  so honestly. Switching styles back and forth
  loses nothing: the classic top/left choice is
  kept separately (`lunacontrol.ini` `[overlay]
  classic_layout`, derived from `layout` in an
  old ini without the key) and returns with the
  classic style, after Hide, and on re-enable.
  The log's overlay config/apply/dock lines now
  carry `effLayout` (the real on-screen layout)
  next to the stored `layout` and
  `classicLayout`.

## What's new in v2.6.5

- Steam Deck style overlay (user request). New Style
  choice in the Overlay section: Classic (the
  default, also for an existing ini without the
  key) / Steam Deck. The Steam Deck style is a
  compact dark translucent bar across the top of
  the screen, like the Deck Performance Overlay:
  FPS large, frame time, CPU and GPU load and
  temperature, RAM, battery with time estimate,
  power; the remaining blocks (VRAM/LIM/FAN/VR/
  PING) follow when their checkboxes are on. White
  text, colored accents, alert highlighting
  recolors the accent, the frame-time graph is a
  thin line in a strip under the row. Same built-in
  sensors and frame capture (or RTSS if selected),
  honest sensor/frame warnings included. If every
  enabled block does not fit the screen width, the
  bar font shrinks by itself; nothing runs off the
  edge. The Deck style is a top bar (Ctrl+Alt+O:
  top <-> hidden) and the stored classic layout is
  preserved: the Left button brings back the
  classic column. Re-docking on resolution/scale
  change works as in v2.6.0. The setting lives in
  `lunacontrol.ini` `[overlay] style`, is part of
  profiles, saved settings and export/import;
  auto-setup restores the classic style. The log
  shows `overlay style` and `style=` in the overlay
  config/apply/dock lines.

## What's new in v2.6.4

- Stick cursor LT/RT clicks. While the stick cursor
  is enabled and active, LT presses the left mouse
  button and RT the right one: press, hold to drag,
  release with the trigger (press threshold 64/255,
  release 32/255, no chatter). New "LT/RT clicks"
  selector in the Stick cursor block: Off / LT left,
  RT right (the default, also for an existing ini
  without the key) / swapped. A held mouse button is
  always released when the stick cursor is disabled,
  the panel opens, activation is lost, the gamepad
  disconnects, the clicks setting changes or the
  program exits - no stuck buttons. A trigger already
  held when the cursor activates clicks only after a
  re-press. Honest conflict: if LT or RT is the
  activation button, that trigger's click is off
  (activation wins) and the other trigger clicks as
  usual; a warning line under the selector, the
  status line and the log say so. The setting lives
  in `lunacontrol.ini` `[stickcursor] clicks`, is
  part of profiles, saved settings and export/import;
  auto-setup restores LT left, RT right. The log
  shows `stick cursor click left/right down/up` with
  the reason and the raw trigger value. The gyro
  mouse is untouched: clicks belong to the stick
  cursor only.

## What's new in v2.6.3

- Stick cursor: a new block in the Gamepad section next
  to the gyro mouse. One stick (left or right, right by
  default) drives the cursor: movement only, no clicks —
  assign a click to a button, like the gyro mouse.
  Sensitivity X/Y 0-300 (100 = 1200 px/s at full tilt,
  default 70/70), stick dead zone 0-50% (default 12%),
  radial with rescale and a curve for fine control near
  the centre. Activation button None/Y1/Y2/Y3/M2/M3/
  LT/RT, Hold/Toggle mode and activation delay — the
  same model as the gyro mouse. Movement pauses while
  the panel is open (the stick navigates there).
  Honestly: in a game the stick keeps controlling the
  game too, so an activation button helps there.
  Settings live in `lunacontrol.ini` `[stickcursor]`,
  are part of profiles, saved settings and
  export/import; auto-setup turns the stick cursor off
  and restores the defaults. New "Stick cursor" on/off
  tile in the tile editor (31 -> 32 functions). The log
  shows `stick cursor active/inactive`, toggle and
  per-second movement sums with raw stick values.

## What's new in v2.6.2

- Fixed the Warm tile: at the 100% step the driver
  rejected the gamma ramp (blue channel x0.45), the
  tile showed "off" while the screen stayed warm at
  80%. The blue floor is now 50%, a rejected ramp
  retries progressively weaker until the driver
  accepts, and a total failure restores the original
  color. Switching off always writes the original
  ramp back, so "off" on the tile means normal color
  on screen. The cycle is unchanged: Off -> 10 -> 20
  -> 40 -> 60 -> 80 -> 100% -> Off; the Display
  section checkbox and slider stay in sync, and the
  log shows `tile warm` with the effective intensity.
- The Next window / Prev window tiles are removed
  from the tile editor (33 functions down to 31):
  opening the panel just to switch windows makes
  little sense. Window cycling itself stays in
  macros, quick actions and button assignments. Old
  `winnext`/`winprev` tiles in `lunacontrol.ini` are
  removed at startup and logged (`tiles migration`),
  keeping the order of the other tiles.

## What's new in v2.6.1

- Tiles without duplicates (47 functions down to 33).
  The separate Quiet / Balanced / Performance /
  Custom mode tiles, FPS limit Off / 30 / 40 / 50 /
  60 / 90 / 120 / 144 tiles and EPP preset tiles
  are removed; they did the same as the cycling
  tiles.
- TDP tile cycles Quiet -> Balanced -> Performance
  -> Custom, current mode on the second line.
- One FPS tile cycles Off -> 30 -> 40 -> 50 -> 60
  -> 90 -> 120 -> 144. When RTSS is not installed
  it honestly shows "no RTSS", when installed but
  not running "RTSS off", and it never turns blue
  then: a limit value from the RTSS profile means
  nothing while RTSS is not running. Pressing it
  in that state does not cycle blindly; the status
  line says RTSS can be installed or started in
  the FPS limit section. Blue only when RTSS is
  running and the limit is on.
- The Warm tile now cycles Off -> 10 -> 20 -> 40
  -> 60 -> 80 -> 100% -> Off instead of a plain
  50% toggle; the Display section slider stays in
  sync.
- One EPP tile cycles 0 -> 25 -> 50 -> 75 -> 100
  -> 0, applied immediately, value on the second
  line.
- Old tiles in `lunacontrol.ini` migrate by
  themselves: `mode_*` keys become the TDP tile,
  `fps_*` the FPS tile, `epp_*` the EPP tile.
  Every mapping is logged (`tiles migration`), a
  duplicate created by the merge is removed and
  logged, and the order of the other tiles is
  kept. Replace only the exe when updating; an
  existing `lunacontrol.ini` is never overwritten.

## What's new in v2.6.0

- Fixed the panel sliding half off-screen after a
  resolution change from a tile or the Display
  section. The debounced display-change handler
  skipped its re-dock because the new mode was
  already stored by the tile/section handler, and
  the layout check only verified window width,
  never position.
- The panel now always docks fully visible at the
  right edge of the monitor work area, at any
  resolution and any Windows scale (100%, 125%,
  150% and others): position is recomputed from
  the monitor in physical pixels on resolution and
  refresh changes (tile, section, profile), on
  Windows scale changes, on panel open, and once
  more 1.5 s after a display change when the work
  area settles. Readback-verified.
- The overlay re-docks from the monitor the same
  way and self-heals its geometry every tick, so
  it never slides off-screen either.
- Log lines: `dock panel` with work area, panel
  rect, DPI and Windows scale, and `overlay dock`.
  Replace only the exe when updating; an existing
  `lunacontrol.ini` is never overwritten.

## What's new in v2.5.9

- Tile functions expanded from 22 to 47. New
  tiles: TDP modes as separate Quiet / Balanced /
  Performance / Custom tiles; FPS limit as
  separate Off / 30 / 40 / 50 / 60 / 90 / 120 /
  144 tiles; EPP presets CPU priority (0) /
  Balance (50) / GPU priority (100); brightness
  cycle 0/25/50/75/100%; refresh rate 60/144;
  volume cycle 0/25/50/75/100%; resolution
  cycle; vibration cycle Off/Weak/Medium/Strong;
  stick lighting on/off; auto profile on/off;
  quick actions Explorer, Task Manager and End
  task (second tap confirms, as in Quick
  actions).
- Each tile shows its state on the second line;
  blue means on or the active value. Tile actions
  are logged by function name. Existing tiles and
  `lunacontrol.ini` stay compatible: old function
  keys are unchanged, new ones are appended.
  Replace only the exe when updating.

## What's new in v2.5.8

- The "Sensor source" block (Built-in / HWiNFO / Auto)
  is removed from the Overlay section. Overlay and
  session sensors are now built-in only: AMD ADLX +
  Windows + Lenovo firmware. The HWiNFO reading code
  is deleted entirely; HWiNFO is no longer needed or
  used. The frame source choice (Built-in / RTSS /
  Auto) is unchanged.
- Dependencies: RTSS is optional, only for the FPS
  limiter and as a selectable fallback frame source.
  No other external program is required. An existing
  `lunacontrol.ini` is never overwritten: replace
  only the exe; an old `sensor_source` key in
  `[overlay]` is simply ignored.

## What's new in v2.5.7

- The Tools section is removed entirely. Sensors and
  frames are built-in, so the one-click downloads and
  installs of HWiNFO, LibreHardwareMonitor, PresentMon,
  CapFrameX and CrystalDiskInfo are gone. The Overlay
  source choices stay: HWiNFO for sensors and RTSS for
  frames, built-in by default in both cases.
- RTSS is now a recommendation, not a requirement: it is
  only needed for a smooth arbitrary FPS limit, and
  games usually have their own limiter. The FPS limit
  section shows an RTSS status line (installed and
  running / installed, not running / not installed) and
  an "Install RTSS" or "Start RTSS" button. Installing
  works as before: the official guru3d page opens, the
  program waits up to 10 minutes for the installation to
  appear, then launches RTSS and verifies its shared
  memory. The limiter itself is unchanged.
- Auto-setup no longer checks or installs RTSS or
  HWiNFO, and a missing RTSS is not a failed step.
- Dependencies: RTSS is optional, only for the FPS
  limiter and as a selectable fallback frame source.
  HWiNFO is optional, only as a selectable sensor
  source. An existing `lunacontrol.ini` is never
  overwritten: replace only the exe; an old `tools` key
  in `[sections]` is simply ignored.

## What's new in v2.5.6

- The overlay frame-time graph history no longer
  resets when the active window switches (snipping
  tool, Alt-Tab). Previously ~2 s without frames
  wiped the history and the graph restarted on
  return to the game. The history now survives up
  to 30 s without frames: on return the line
  continues from the old history, the absence gap
  drawing as one straight segment. It is cleared
  only on a game change or after 30 s without
  frames. On the desktop the graph still hides
  after ~2 s, but is not wiped. Applies to both
  frame sources, built-in ETW and RTSS. Nothing
  else changed.

## What's new in v2.5.5

- The overlay frame-time graph now always fills the
  full graph width: oldest sample at the left edge,
  newest at the right edge, history scrolling left,
  RTSS-style. Previously the sample spacing was scaled
  by the full 160-sample capacity, so a young history
  drew as a short stub. Nothing else changed.

## What's new in v2.5.4

- Removed the faint grey guide line (16.7 ms) under
  the overlay frame-time graph. Nothing else changed.

## What's new in v2.5.3

- The overlay frame-time graph is now a continuous
  ring, RTSS-style: the line scrolls left, newest
  sample always at the right edge, with no breaks and
  no restart from the beginning when the graph reached
  the end. Cause: a single tick with no frame time (an
  ETW batch gap or an RTSS window rollover) wiped the
  whole graph history. A transient loss of frames no
  longer touches the history; the graph disappears only
  after ~2 s without frames, i.e. out of game, as in
  v2.5.2. Applies to both frame sources, built-in ETW
  and RTSS. Nothing else changed.

## What's new in v2.5.2

- Overlay FPS / frame time no longer show on the desktop.
  The freshest frame process there is a service window
  (WebView, browser, Explorer), which showed FPS 2 /
  FT 410 ms outside a game. Frames now come only from the
  foreground game; browsers, messengers, WebView, Explorer
  and system windows are filtered by the same privacy
  filter as sessions, user exclusions included. Outside a
  game the overlay honestly shows "FPS --" / "FT --".
  In game, with the panel open and on Alt-Tab away from
  the game, behaviour is unchanged while the game keeps
  presenting. Applies to both frame sources, built-in ETW
  and RTSS. Sessions unchanged.

## What's new in v2.5.1

- Built-in FPS / frame time capture instead of RTSS:
  frame source choice in the Overlay section —
  Built-in (default), RTSS or Auto. Built-in reads
  game frame events directly via Windows ETW
  (PresentMon mechanism, DXGI/D3D9 Present providers
  only, minimal load); FPS and frame time are computed
  from event timestamps over a sliding window,
  RTSS-style, with no spikes from ETW batching. The
  frame time graph works as before. Auto uses the
  built-in capture and falls back to RTSS (with a log
  line) if ETW is unavailable. RTSS stays available
  as a choice.
- Game sessions start and record on the built-in
  capture with the Built-in/Auto frame source, same
  fresh-frames rule as before; recording still starts
  exactly on FPS frames.
- The FPS limiter still uses RTSS for now, labelled
  as such; the Tools section stays until a built-in
  limiter lands.

## What's new in v2.5.0

- Built-in overlay/session sensors instead of HWiNFO:
  sensor source choice in the Overlay section —
  Built-in (default), HWiNFO or Auto. Built-in reads
  GPU load/clock/temperature/power/VRAM directly via
  AMD ADLX, CPU and RAM via Windows, and temperatures,
  fan and limits from Lenovo firmware as before.
  HWiNFO is no longer required for the overlay or
  sessions, but stays available as a choice and in the
  Tools section. Auto uses the built-in source and
  falls back to HWiNFO (with a log line) if ADLX is
  unavailable. Unavailable values honestly show "--",
  never fake zeros; RAM clock is not read by the
  built-in source and shows "--".
- Auto-setup no longer installs HWiNFO with the
  built-in sensor source; RTSS is still checked
  (required for FPS and the FPS limiter). With HWiNFO
  chosen as the source, auto-setup checks it as before.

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
- Optional FPS limiter via RTSS (status line and Install/Start RTSS
  button in its section), display resolution/refresh/brightness, volume,
  microphone mute, warm evening screen filter
- Built-in overlay: FPS/frame time graph, power, limits, CPU/GPU/RAM/VRAM,
  temperatures, fan, battery with time estimate, ping; palettes, alert
  highlighting, Classic or Steam Deck style top bar
- Gamepad: vibration, stick lighting, touchpad, button remapping, macros
  (record keyboard/mouse combos, triggered directly from Y1/Y2/Y3/M2/M3
  HID button bits), firmware gyro plus own precise gyro mouse (raw HID
  axes, movement only, no clicks, activation button hold/toggle),
  stick cursor (one stick drives the cursor, LT/RT mouse clicks),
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
  **optional**. Sensors and FPS / frame time are built-in by default
  (AMD ADLX + Windows + Lenovo firmware, Windows ETW capture), and
  games usually have their own limiter. RTSS is only needed for a
  smooth arbitrary FPS limit, and remains a selectable fallback frame
  source in the Overlay section. The FPS limit section shows whether
  RTSS is installed/running and has an "Install RTSS" / "Start RTSS"
  button (official guru3d page, waits for the install, launches RTSS
  and verifies shared memory).

## Build

Single C++17 Win32 source, no dependencies beyond Windows SDK libraries.
With [Zig](https://ziglang.org/) as the cross compiler:

```
zig c++ -target x86_64-windows-gnu -O2 -std=c++17 -Wl,--subsystem,windows ^
  -o LunaControl.exe src/main.cpp src/lunacontrol.rc -lcomctl32 -lole32 ^
  -loleaut32 -lpowrprof -lsetupapi -lcfgmgr32 -lwlanapi -liphlpapi ^
  -lws2_32 -lwininet -ldwmapi -lshell32 -luser32 -lgdi32 -ladvapi32 ^
  -lwinmm -lcomdlg32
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
