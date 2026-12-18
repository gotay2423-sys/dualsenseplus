# DualSensePlus+

A single C payload for **PS5** (verified on firmware **13.60**) and native **Windows PC** companion, built with
[ps5-payload-dev/sdk](https://github.com/ps5-payload-dev/sdk), that owns up to
**two USB DualSense / DualSense Edge controllers at the same time**, retunes
them in userspace, and plays them back through two persistent `/dev/hid`
virtual pads (or ViGEm/Workbench on Windows) with no game involvement.

## How to Use

### 1. Getting Started (PS5 & Windows)
- **PS5:** Connect a DualSense or DualSense Edge controller over USB. Send `dualsenseplus.elf` via your payload loader or add it directly in nexHEN on the console, then open `http://127.0.0.1:8899` (on the console) or `http://<PS5_IP>:8899` (from a phone or PC on the same network).
- **Windows PC:** Plug in your controller over USB and run `DualSensePlus.exe` (your default browser opens automatically). Pass `--lan` (`DualSensePlus.exe --lan`) to tune from an iPhone via Safari → **Add to Home Screen** for standalone PWA mode.
  - *Windows SmartScreen:* Unsigned `.exe` builds may trigger a SmartScreen warning; click **More info → Run anyway** if you built or downloaded the official release.
  - *Output Mode:* If `ViGEmClient.dll` is present, Windows runs in **ViGEm X360** virtual-pad mode; otherwise it runs in **Workbench** mode (full live telemetry, tuning, and testing without a virtual driver).

### 2. Navigating the Web UI & Test Lock
- On PS5, **TV Mode** enables clean cursor editing without double-firing inputs against console menus.
- Hold **`CREATE + OPTIONS`** for **800 ms** (or toggle **Test Lock** in the Web UI) to mute virtual pad output while keeping live telemetry and tuning active. Test Lock automatically unlocks after **15 s** of controller inactivity and activates automatically during PS5 circularity sweeps.
- Hold **`L3 + R3`** for **1 s** (or use **Fn + face button** on DualSense Edge) to switch profile slots directly from the controller.

### 3. Live Telemetry & Circularity Testing
- Watch real-time left/right stick coordinates, raw vs. transformed vectors, L2/R2 trigger gauges, touchpad contacts, IMU gyro/accel, button states, and live USB polling rate (`Hz`) in the **Live Monitor**.
- Click **Test Circularity**, then rotate both sticks slowly around the outer rim to populate all 72 sectors. Toggle **Raw** (hardware) vs. **Output** (after tuning) and read the **Avg Error** percentage directly under each stick.

### 4. Tuning & Profiles (Slots 1–4 + JSON Export/Import)
- Switch between the **4 persistent profile slots** at the top of the page. Tune stick deadzones, outer clamp, anti-deadzone floor, center trim, Y invert, and response curves; configure trigger deadzones, hair-triggers, and hardware adaptive effects; set lightbar colors; and map buttons, chords, turbo, or hold-toggles. Click **Apply & Save** to persist changes.
- Use **Export JSON** next to the slot tabs to download the active slot (e.g., `dualsenseplus-slot1.json`) and **Import JSON** to load a shared preset into the active slot. Every imported field is strictly validated and range-checked on the server before saving.

### 5. Hardware Stick Calibration (`0x82` — Advanced)
- Open the **Calibration** tab to run a guided hardware center or range calibration on a standard **DualSense (`054C:0CE6`)** when a stick has physical drift or off-center rest.
- Start with **Temporary RAM test** (safe—reverts on unplug). **Permanent NVS flash write** is strictly gated behind an explicit UI checkbox and confirmation prompt and automatically re-locks NVS on finish, so nothing flashes accidentally.

### 6. Diagnostics & Compatibility Reporting
- Click **Copy Diagnostics** in the Web UI footer to copy a clean Markdown summary (version, platform, vpad mode, detected controllers, polling rate, Test Lock state, and recent log lines) with an automatic selectable text fallback if the PS5 browser blocks clipboard access.
- Paste that block directly into the GitHub **Firmware & Compatibility Report** issue form to report results or bugs.

## Firmware Compatibility

| PS5 Firmware | DualSense (`0CE6`) | DualSense Edge (`0DF2`) | Status |
| --- | --- | --- | --- |
| **13.60** | Verified | Verified | Verified |
| Other firmwares | Untested | Untested | Untested — open an issue to report |

## Overview

What it does, in one payload:

1. takes a USB controller away from the PS5's own `uhid` driver through the
   FreeBSD `ugen` nodes on `/dev/usb`, and **verifies** the detach rather than
   assuming it;
2. reads identity, firmware, and read-only NVS lock state once per connect;
3. owns **two** controllers at once, re-scans for a missing one without
   disturbing the other, and never confuses the two nodes;
4. transforms live input — per-stick deadzone / outer clamp / anti-deadzone
   floor / center offset / Y invert / six response curves, per-trigger deadzone
   and hair trigger, an 18-source button remap, hardware adaptive triggers,
   lightbar, and player LEDs;
5. hands the result back through its own persistent virtual pad, so the home
   screen and games see a normal DualSense — including across cable pulls;
6. serves a self-contained mobile web UI on port **8899** with live telemetry,
   every tuning value, profile export/import, the gated calibration wizard,
   rumble test pulses and a RAM-only effect preview, and a clean remote stop;
7. reports what happened on the TV itself — ready, connected, profile changed,
   calibration result, stopped — through non-blocking on-screen toasts that
   never touch the input loop.

**Deliberately absent:** any game hook, any `libScePad` patching, any automatic
NVS or calibration write.

## Guardrails

Everything is userspace until you explicitly ask for a calibration write. The
only controller-mutating code is the Phase 3B wizard in `src/ds5_hid.c`,
compiled behind `DSPLUS_ENABLE_NVS_CAL`, refused for anything that is not
`054C:0CE6` (standard DualSense), and reachable only from
`POST /api/calibrate`. A permanent run needs both the UI acknowledgement and
`confirm=YES` on the wire, and always re-locks NVS afterwards. Every `0x82` /
unlock transmit lives inside that one gated block; re-check after a build with:

```powershell
Select-String -Path .\src\*.c,.\include\*.h -Pattern '0x82'
```

The read-only NVS status query (`0x80 {03 03}` then `0x81`) sits behind
`DSPLUS_ENABLE_NVS_STATUS` and only reads.

## Two players

| | Player 1 (pad 0) | Player 2 (pad 1) |
| --- | --- | --- |
| Virtual pad | registered at start-up, before any controller exists | registered the first time a second controller is seen |
| Lifetime | whole process | stays registered after the first connect, reports neutral while away |
| Slot file | remembers and persists `active_profile` | starts on slot 0, never writes `active_profile` |
| USB node | first scan match | scan match that is not player 1's node |
| Bound user | foreground user, then initial user, then `1` | first logged-in user other than player 1, then `2` |

Both pads keep reporting neutral frames every 50 ms while their controller is
away, so neither slot ever goes silent and the system never re-opens the
"who's using this controller" picker. A player that disappears is rescanned
every 100 ms with the other player's ugen node explicitly skipped (never
rejected), so the two never fight over one node.

Each pad reads its own `poll()` entry, and the loop drains every ready pad
before ever blocking, so one player's burst cannot delay the other's frame.
`/dev/hid` is opened once per pad: two descriptors, two kernel handles, two
`0xA0` report buffers, one shared layout.

### User binding (v1.1c)

The owning user id is no longer a constant. `src/vpad.c` links against
`-lSceUserService` and resolves it through the Sony stub at registration time:

| Order | Call | `source` |
| --- | --- | --- |
| 0 (P1 only) | `/data/dualsenseplus/bind_user`, hex `0x...` or decimal | `override` |
| 1 (P1) | `sceUserServiceGetForegroundUser()` | `foreground` |
| 2 (P1) | `sceUserServiceGetInitialUser()` | `initial` |
| 1 (P2) | `sceUserServiceGetLoginUserIdList()`, first id != P1's | `login_list` |
| last | `DSPLUS_VPAD_USER_P1` (1) / `DSPLUS_VPAD_USER_P2` (2) | `fallback` |

`sceUserServiceInitialize(NULL)` is called once, lazily, and
`0x80960003` (already initialized) counts as success. `-1` / `0xFFFFFFFF` and
`0` are treated as "no user". The resolved id is stored on the pad instance and
logged in hex and decimal on `HID_ADD_DEVICE`, plus one
`p1 resolved user_id=0x10000000 (268435456) source=foreground` line.

P1 resolves at start-up, before any controller is attached; P2 on its first
connect. P2 asks for a *different* user than P1, so two virtual pads never
collapse into one. Rebind a running pad
from the web UI (**Profile & System -> Rebind Pad**) or with
`POST /api/rebind`: the input loop destroys the pad, resolves again and
re-registers it, then shows a `DualSensePlus+ [P1] Rebound (0x10000000)` toast.

## Build

Requires the SDK at a path without backslashes:

```sh
make PS5_PAYLOAD_SDK=C:/Users/you/ps5-payload-sdk
```

`Makefile` calls `$(PS5_PAYLOAD_SDK)/win/bin/clang.exe` directly. Do not swap
in `prospero-clang.cmd`: that wrapper resolves `clang` from `PATH`, picks up
LLVM's own clang and injects a `--sysroot` built from
`C:\Program Files\LLVM\bin/../../`. The embedded space splits the argument and
the link dies with `cannot open Files\LLVM\bin/../../`.

```sh
make            # -> out/dualsenseplus.elf
make strip      # -> out/dualsenseplus.stripped.elf
make win        # -> out/DualSensePlus.exe (Windows PC Edition)
make clean
```

Current sizes: **548,080 B** unstripped PS5 ELF, **329,040 B** stripped PS5 ELF, **435,712 B** Windows EXE.

## Send, and hot redeploy

The payload listener on TCP 9021 reads the raw ELF until the peer closes, so
there is no length prefix and no handshake:

```sh
python3 send_payload.py out/dualsenseplus.elf
python3 send_payload.py out/dualsenseplus.elf --follow
python3 send_payload.py out/dualsenseplus.elf --no-stop
```

Defaults to `$PS5_HOST`, then `ps5`. Override with `--host 192.168.1.50`.

Before uploading, the sender probes port 8899 and, if something answers, POSTs
`/api/shutdown`. That is what makes redeploy safe: the old payload runs its
normal exit path (release USB, release both `/dev/hid` handles, delete the pid
file) **before** the new copy is written, so the replacement never starts
blind behind a stale owner. `--no-stop` skips that probe.

`--follow` keeps the socket open after the upload and prints the payload's own
`[DualSensePlus+]` output live until Ctrl+C.

## Logging

Every line is written to three places at once:

| Destination | How to read it |
| --- | --- |
| kernel log (`klog_puts`) | `nc <ps5> 3232`, or the exploit host's log viewer |
| stdout | `send_payload.py --follow` |
| `/data/dualsenseplus/dsplus.log` | FTP on port **2121**, or any file browser |

Each line is prefixed with the player it belongs to: `p1 ...` or `p2 ...`, then
the `[DualSensePlus+]` prefix added by the logger. The file is truncated at
every launch and flushed per line, so it always describes the running instance.

`/data/dualsenseplus/dsplus.pid` holds the running pid; `SIGTERM` / `SIGINT`
delete both virtual pads, close every ugen descriptor and remove the pid file.
`/data/dualsenseplus/settings.cfg` holds global UI preferences (`toasts_enabled=0|1`
and `slot_haptic=0|1`; see [TV toasts](#tv-toasts-v11a)).
`/data/dualsenseplus/bind_user` is the optional player 1 user-id override (see
[User binding](#user-binding-v11c)).

The log file is capped at **2 MB per launch**. When the next line would cross
that, one final warning goes into the file -
`[DualSensePlus+] log file cap (2 MB) reached; continuing on klog/stdout only` -
the descriptor is closed, and the rest of the session logs to klog and stdout
alone. The file is also re-opened empty on the next launch, so the cap is what
keeps a long-running payload from filling `/data`.

## Expected startup log

```
[DualSensePlus+] === DualSensePlus+ ===
[DualSensePlus+] phase 1a: profiles + per-stick/trigger tuning + vpad bridge
[DualSensePlus+] data dir /data/dualsenseplus/ (log /data/dualsenseplus/dsplus.log)
[DualSensePlus+] instance pid 104 recorded in /data/dualsenseplus/dsplus.pid
[DualSensePlus+] profiles: created /data/dualsenseplus/profiles/profile_0.cfg (Default)
[DualSensePlus+] notify: TV toasts enabled, worker thread up
[DualSensePlus+] p1 profile=0 (Default)
[DualSensePlus+]   LS dz 5% outer 0% LINEAR trim 0 rest fixed, RS dz 5% outer 0% LINEAR trim 0 rest fixed
[DualSensePlus+]   L2 dz 0% hair 100% trig OFF(2,8), R2 dz 0% hair 100% trig OFF(2,8)
[DualSensePlus+] p2 profile=0 (Default)
[DualSensePlus+]   LS dz 5% outer 0% LINEAR trim 0 rest fixed, RS dz 5% outer 0% LINEAR trim 0 rest fixed
[DualSensePlus+]   L2 dz 0% hair 100% trig OFF(2,8), R2 dz 0% hair 100% trig OFF(2,8)
[DualSensePlus+] webui listening on http://0.0.0.0:8899
[DualSensePlus+] drift sample 500 ms, idle frames every 50 ms
[DualSensePlus+] profile cycle combo: hold L3 + R3 for 1000 ms (masked from pad output)
[DualSensePlus+] edge shortcut: Fn + Triangle/Circle/Cross/Square jumps to slot 1/2/3/4 (face press masked from pad output)
[DualSensePlus+] SceUserService ready (init 0x00000000)
[DualSensePlus+] p1 resolved user_id=0x10000000 (268435456) source=foreground
[DualSensePlus+] HID_ADD_DEVICE ok: add #1 handle=0 user_id=0x10000000 (268435456) proto=3 class=1 desc=168 bytes
[DualSensePlus+] p1 virtual pad registered (user_id=0x10000000 (268435456), handle 0), persistent across unplug
[DualSensePlus+] waiting for a USB DualSense (VID 054C), up to two players...
[DualSensePlus+] usb 1.3: config 1 descriptor 184 bytes, 4 interfaces
[DualSensePlus+] usb 1.3: HID interface 3, Interrupt IN 0x84 (ep4), Interrupt OUT 0x03 (ep3)
[DualSensePlus+] usb 1.3: driver before detach iface 3 = "uhid"
[DualSensePlus+] usb 1.3: IFACE_DRIVER_DETACH iface 3 ok
[DualSensePlus+] p1 -----------------------------------------------
[DualSensePlus+] p1 DualSensePlus+ phase 1a online
[DualSensePlus+] p1 ugen     /dev/usb/1.3.0 (HID iface 3, IN ep4, OUT ep3)
[DualSensePlus+] p1 VID:PID  054C:0CE6
[DualSensePlus+] p1 model    DualSense
[DualSensePlus+] p1 firmware 03.04.0000 build May 12 2022 11:30 hw 0x00030100 update 0x0102
[DualSensePlus+] p1 NVS      LOCKED (0x03030201)
[DualSensePlus+] p1 guardrail NVS writes disabled, no unlock code present
[DualSensePlus+] p1 -----------------------------------------------
[DualSensePlus+] p1 sampling resting drift for 500 ms
[DualSensePlus+] p1 virtual pad reused, no new slot registered
[DualSensePlus+] p1 drift baseline LS=(128,129) from 118 samples, RS=(128,128) from 118
[DualSensePlus+] p1 piping input through the virtual pad
[DualSensePlus+] p1 measured input rate: 1000 Hz (2000 frames in 2000 ms)
```

Field values differ per unit; the shape is what matters. A second controller
adds the same block again with a `p2` prefix and its own `usb B.A` node. The
rate line is measured, not assumed.

## Behavior

| Situation | What happens |
| --- | --- |
| One controller connected | HID interface located in the config descriptor, Sony's driver detached and verified gone, interface claimed, banner logged, 500 ms drift sampled |
| Second controller connected | player 2's virtual pad is registered once, its banner logged, its own drift sampled; player 1 is untouched |
| Stick inside its profile deadzone | reported dead center, rescaled to full travel beyond it |
| Circularity test on (v1.3) | the console stores each 5 degree sector's furthest radius on every parsed USB frame, so a fast pass cannot be missed between polls; the page only mirrors the 72 bins |
| `POST /api/rumble` (v1.4) | one 48-byte report 0x02 with the requested motor levels; the input loop writes it and stops the motors itself at the deadline, on disconnect, or on shutdown |
| `POST /api/preview` (v1.4) | lightbar and trigger blocks of a report 0x02 built from the form, applied in RAM; the slot file and the running profile are untouched |
| Live UI telemetry & presets (v1.5) | two-tone PS5 DualSense SVG with live RGB lightbar & player LEDs, clickable Button Inspector (jumps straight to Buttons remap row), 6-chip Live Input Tape, real per-pad USB polling rate (`"hz"` in `/api/live` & `/api/state`) + client UI latency pill, 4 unsaved Quick Presets (`Stock`, `FPS Crisp`, `Anti-Drift`, `Hair-Trigger`), and mobile `Both \| Sticks \| Pad` switcher |
| TV Mode, PWA, Bundle & Haptics (v1.6) | PS5 TV Controller Navigation Mode (auto-enabled on `PlayStation 5` UA + manual toggle, Keyboard + HTML5 Gamepad API, focus ring, bottom legend bar), iPhone standalone PWA (`/manifest.json`, embedded 180x180 PNG at `/apple-touch-icon.png`), all-4-slots bundle backup/restore (`GET/POST /api/bundle`), and 90 ms slot-switch haptic pulse (`POST /api/haptic`, persisted as `slot_haptic` in `settings.cfg`) |
| Test Lock & Windows PC Edition (v1.7) | per-pad hardware Test Lock (`CREATE+OPTIONS` 800 ms raw hold or `POST /api/testlock`, submits neutral frames while streaming live telemetry, 15 s idle auto-unlock, auto-locks during PS5 Circularity, keeps PS5 browser Gamepad Nav OFF by default so native cursor editing never double-fires); native Windows PC build (`make win` -> `out/DualSensePlus.exe`) sharing 100% of `ds5_hid.c`/`transform.c`/`profile.c`/`webui.c`/`webui_html.h`, with native Win32 HID (`src/usb_winhid.c`) and runtime `ViGEmClient.dll` X360 output / Workbench fallback (`src/vpad_win.c`) |
| Diagnostics, Profile JSON & CI (v1.8) | one-click `GET /api/diagnostics` + footer **Copy Diagnostics** button (Markdown report + clipboard fallback for PS5 browser), shareable `.json` profile export/import (`GET /api/profile/export`, strictly validated `POST /api/profile/import`), and automated GitHub Actions Windows build + headless smoke test + guardrail CI |
| L3 + R3 held 1 s | that pad advances to the next profile slot and persists it (player 1 only writes `active_profile`); both clicks masked while held |
| Edge Fn + a face button | jumps straight to slots 1-4; the face press is masked from the pad output |
| Cable pulled | that pad stays registered and reports neutral frames every 50 ms; the other player keeps running |
| Fingers on the touchpad (v1.2) | both contacts ride through to the virtual pad in the verified `0x1C..0x2F` block, packed so one finger is always slot 0 |
| Profile has `touch_passthrough=0` | that slot reports no contact at all; the rest of the frame is unchanged |
| Profile has `imu_passthrough=0` | gyro/accel floats are zero and the orientation stays the identity `(0,0,0,1)` |
| Controller replugged | input resumes on the existing pad; the log records that no slot was added |
| Both controllers pulled | both pads idle-submit neutrally and both are rescanned every 100 ms |
| Payload sent twice | the sender asks the old instance to stop first, then uploads |
| `POST /api/shutdown` | server answers, sets the exit flag, the input loop releases everything |
| Feature transfer hangs | 1000 ms budget, that handle poisoned until the next reconnect |
| SIGTERM / SIGINT | both pads deleted, all ugen descriptors closed, pid file removed |

L3 + R3 also opens `DebugMenu : CEX` when nxHENPS5 is loaded, so the clicks are
masked from every emitted frame for the whole hold. The same mask applies when a
profile remaps another button onto L3 or R3.

## Profiles

Four slots live in `/data/dualsenseplus/profiles/profile_0.cfg` ..
`profile_3.cfg`; `/data/dualsenseplus/active_profile` holds the last active
slot. Missing files are created with defaults on boot. Both players share the
four slots; each player has its own active slot at runtime.

| Slot | Name | Tuning |
| --- | --- | --- |
| 0 | Default | 5% inner deadzone both sticks, LINEAR, blue lightbar |
| 1 | FPS Crisp | LS 6% / RS 5% inner, QUICK on RS, L2 HAIR_WALL and R2 CLICK_STOP at strength 8 |
| 2 | Anti-Drift | 14% inner both sticks, PRECISE, captured resting drift as center |
| 3 | Remap Test | Cross/Circle swapped, otherwise slot 0 |

Every file is `key=value`, one per line; `#` starts a comment and unknown keys
are ignored:

| Key | Range |
| --- | --- |
| `name` | free text, 31 characters |
| `ls_deadzone`, `rs_deadzone` | 0..40 percent of full scale |
| `ls_outer`, `rs_outer` | 0..20 percent |
| `ls_center_x`, `ls_center_y`, `rs_center_x`, `rs_center_y` | -20..+20 raw units |
| `ls_auto_drift`, `rs_auto_drift` | 0/1, use the 500 ms resting baseline |
| `ls_curve`, `rs_curve` | `LINEAR`, `QUICK`, `PRECISE`, `STEADY`, `DYNAMIC`, `DIGITAL` |
| `ls_curve_adj`, `rs_curve_adj` | -5..+5, negative smooths, positive sharpens |
| `ls_anti_dz`, `rs_anti_dz` | 0..30 percent, output floor added after the curve (v1.4) |
| `ls_invert_y`, `rs_invert_y` | 0/1, flip the vertical axis (v1.4) |
| `l2_deadzone`, `r2_deadzone` | 0..50 percent |
| `l2_hair`, `r2_hair` | 5..100 percent, snaps the analog value to 255 |
| `l2_trig_mode`, `r2_trig_mode` | `OFF`, `HAIR_WALL`, `CLICK_STOP`, `RIGID` |
| `l2_trig_start`, `r2_trig_start` | 0..9, where the hardware effect starts |
| `l2_trig_strength`, `r2_trig_strength` | 1..8, effect force |
| `led_r`, `led_g`, `led_b` | 0..255, lightbar color for the slot |
| `remap_<source>` | a standard button name, or `none` |
| `remap2_<source>` | a second button for a chord, or `none` |
| `turbo_mask`, `toggle_mask` | comma list of standard buttons |
| `turbo_hz` | 2..25, rapid-fire rate |
| `touch_passthrough`, `imu_passthrough` | 0/1, default 1 (v1.2) |

Remap sources are `cross circle square triangle l1 r1 l2 r2 l3 r3 create
options ps touch edge_lb edge_rb edge_fn_l edge_fn_r`; destinations are the
fourteen standard buttons. Values outside a range are clamped, so a bad hand
edit cannot wedge the engine.

## Adaptive triggers

Per profile, `l2_trig_mode` / `r2_trig_mode` select a controller-side effect:
`HAIR_WALL` (short take-up wall), `CLICK_STOP` (single crisp stop), `RIGID`
(full-force resistance), or `OFF`. `_trig_start` (0..9) is where the effect
begins and `_trig_strength` (1..8) is the force. The effect travels in the same
Output report `0x02` as the lightbar and player LEDs, so a slot change updates
lights and both trigger blocks in one interrupt transfer. `OFF` writes the
"no effect" block, which deliberately clears whatever a game left behind.

## Power-user engine

All three apply to the button **after** remapping, so they follow the
destination the player actually presses:

- **Chords** - `remap2_<source>` gives one source a second destination, for a
  paddle or button that holds two buttons at once.
- **Turbo** - `turbo_mask` lists buttons that rapid-fire at `turbo_hz`
  (2..25 Hz).
- **Hold toggle** - `toggle_mask` lists buttons that latch on a press and
  release on the next, so a hold can be a tap.

The latch and the previous mapped-button word are reset on load, on a profile
switch and on a reconnect, so a slot change can never leave a button stuck
down.

**Export / import** - `GET /api/export?slot=N` returns exactly the bytes the
`.cfg` file holds (the same formatter writes both), and the UI can download
either that slot or the runnable one. Import reads a file locally, drops any
`slot=` line, and posts it through the normal save path, so a cfg from another
console loads in one tap.

## Local web UI

The payload serves its own page on **http://<ps5-ip>:8899** - no web root, no
external asset, no CDN: the whole dark, mobile-first UI is compiled into the
ELF. Open it from a phone on the same network.

| Endpoint | Body | What it does |
| --- | --- | --- |
| `GET /` | - | the UI itself |
| `GET /api/state` | - | telemetry for the viewed pad + all four slots as one JSON document |
| `GET /api/live` | - | compact fast document (~800 B, ~1.4 KB with a full sweep): `rev`, `pad`, `connected`, `frames`, `active`, `mute`, `battery`, `raw`, `out`, `btns`, `drift`, `edge`, `touch`, `imu`, `circ` |
| `GET /api/export` | `?slot=0..3` optional | that slot as `.cfg` text (default: the viewed pad's slot) |
| `POST /api/circ` | `op=start\|stop\|clear\|source` (+ `src=raw\|out`) | start/stop/clear the hardware-rate circularity sweep, or switch it between raw and transformed input (v1.3) |
| `POST /api/rumble` | `left=0..255`, `right=0..255`, `ms=100..1500`, `pad=0\|1` optional | run one rumble pulse on the viewed pad; it stops by itself (v1.4) |
| `POST /api/preview` | `r`/`g`/`b` and `l2_*`/`r2_*` (`mode`, `start`, `strength`), `pad` optional | push a lightbar color and both trigger effects to the pad in RAM; nothing is saved (v1.4) |
| `POST /api/pad` | `pad=0\|1` | switch which player the page views |
| `POST /api/rebind` | `pad=0\|1` optional | re-attach that pad (default: the viewed one) to the current SceUserService user |
| `POST /api/select` | `slot=0..3` | switch the viewed pad's slot (player 1 also persists it) |
| `POST /api/save` | `slot=` plus `key=value` lines | apply and write that slot's `.cfg` |
| `POST /api/reset` | `slot=0..3` | rewrite that slot with its built-in defaults |
| `POST /api/calibrate` | `op=...` (+ `permanent=1&confirm=YES`) | queue one Phase 3B calibration step |
| `POST /api/toasts` | `enabled=0\|1` and/or `test=1` | TV toast switch (persisted), or fire one test toast |
| `POST /api/shutdown` | - | clean stop: releases USB and `/dev/hid`, removes the pid file |

`GET /api/state` keeps every top-level key it always had, now describing the
pad the page is viewing, and adds `"pad"`, `"vpad_user"` / `"vpad_handle"` for
that pad, plus a compact `"pads"` array (one entry per player: `pad`,
`connected`, `model`, `firmware`, `active`, `frames`, `vpad_user`,
`vpad_handle`) and `"toasts_enabled"`. v1.2 adds `"touch"`
(`count`, `x0`/`y0`, `x1`/`y1`) and `"imu"` (`gx`/`gy`/`gz` in rad/s,
`ax`/`ay`/`az` in g) for the viewed pad, plus `"pass"` per profile slot.
v1.3 adds `"rev"`, a monotonic counter that moves whenever anything the fast
document does not carry changes (viewed pad, slot, profile save/reset, connect or
disconnect, NVS/calibration, toasts, rebind), and `"circ"` - the 72-sector sweep.
`GET /api/live` carries the same telemetry without the profiles array, so the
page can poll it at USB rate; an untouched sweep is sent as `"ls":[],"rs":[]`.
Both documents also carry `"btns":{"raw":<u32>,"out":<u32>}` (v1.4): the
controller's own button word and the word the virtual pad received, so the page
can show exactly which presses the active profile masked. Each stick object
carries `"adz"` (anti-deadzone floor, 0..30 %) and `"inv"` (Y invert) alongside
the older keys.

The page fetches `GET /api/state` once on boot, then polls `GET /api/live` every
30 ms - one request in flight at a time, the next scheduled only from the reply,
because the single-threaded server closes each connection. When `rev` moves (or
right after a POST) it pulls `/api/state` again for profiles, tabs, calibration,
NVS and the binding.

Above the stick canvases sits the **P1 / P2 switcher** - a dot plus model and
slot per player, `Disconnected` when that player has no controller. Each stick is
drawn as an instrument (v1.3): faint dashed square limit and halfway ring, a
crisp unit circle with a center crosshair, the 72-sector circularity sweep as
translucent cyan wedges with magenta overshoot past the rim and a 1.5 px polyline
joining the visited sector peaks, plus live deadzone and outer-clamp rings that
follow the unsaved sliders. The raw point is a hollow 4 px ring, the transformed
point a 3 px solid dot joined to center by a 1 px vector, the drift baseline a
tiny amber crosshair, and the whole sweep is sampled on the console on every
parsed USB frame - not in the browser. **4x Zoom** scales the points four times
around center, clips them to the circle, draws 5/10/15/20% rings and hides the
wedge fill. Below that: a **mini 1920x1080 touchpad** with a live dot per
contact and a one-line **gyro / accel** readout (v1.2), L2/R2 bars, Edge
LB/RB/FnL/FnR state, battery percentage/state, mute, the lightbar color, a live
response-curve graph per stick that follows the unsaved sliders, the full tuning
form per slot with Apply & Save / Reset Slot, chord / turbo / toggle controls,
the two passthrough checkboxes, Export and Import, the calibration wizard, a
**TV Toasts: ON/OFF** switch with **Test Toast**, a **Rebind Pad** card that
shows `Bound User: 0x...` / `handle N` for the viewed player, and a Stop button.

v1.4 adds four things to that page. A **live controller diagram** below the
circularity bar draws the whole DualSense - D-Pad, face buttons, L1/R1, the
L2/R2 analog gauges, the touchpad with both fingers, PS/Mute, the stick wells
and the Edge paddles. Each shape has one state: mint when the virtual pad
received the press, amber dashed when the controller is pressed but the profile
masked it, so a remap or turbo rule is visible as it happens. The Calibration tab gains a **Center & jitter** readout -
resting offset from `0.0000` and peak-to-peak wobble over a one-second window
that ignores anything past 25% deflection - a **Save Baseline** card that freezes
the resting center and the last circularity error for a before/after table, and a
**Rumble test** card with Test Left / Test Right / Both. Each stick group gains
an **anti-deadzone floor** slider (0..30 %, mirrored in the curve graph) and an
**invert Y** checkbox; the Triggers and Profile tabs each get **Preview on
Controller**, which sends the lightbar color and both trigger effects the form
is showing without writing the slot.

The server is a single thread with 2 s socket timeouts and a short mutex around
a small snapshot, so no browser can slow the USB read -> transform -> `/dev/hid`
loop. If port 8899 cannot be bound the failure is logged once and the payload
keeps running with file-only tuning.

## TV toasts (v1.1a)

On-screen notifications, sent through `sceKernelSendNotificationRequest()`:
the payload is running, a controller connected or dropped, a profile changed,
a calibration finished, the payload stopped.

| When | Toast |
| --- | --- |
| start-up, once the web UI is up | `DualSensePlus+ 1.8.0 Ready` / `Web UI: port 8899` |
| L3+R3, Edge Fn+face, `POST /api/select` | `DualSensePlus+ [P1]: Slot 1 - FPS Crisp` |
| controller attached / cable out | `DualSensePlus+ [P1]: DualSense Edge connected` / `... disconnected` |
| Phase 3B store, lock, or any failure | `DualSensePlus+ [P1]: cal ok - centre stored, NVS LOCKED` |
| shutdown | `DualSensePlus+ Stopped` |

The notification call blocks, so it never runs on the input loop: a dedicated
worker thread owns every call, and the loop only formats and enqueues into a
bounded queue (8 x 160 chars), dropping the oldest entry when it is full. Rapid
slot changes on one player coalesce into one toast carrying the newest name
(250 ms window, per player). Shutdown flushes for at most 150 ms and then joins,
so exit never waits on the shell UI.

The switch is global and persisted as `toasts_enabled=0|1` in
`/data/dualsenseplus/settings.cfg` (default `1`; a missing or unreadable file
means enabled). It is exposed as `"toasts_enabled"` in `GET /api/state` and set
with `POST /api/toasts` (`enabled=0|1`). `test=1` fires
`DualSensePlus+ Test Toast` immediately and ignores the switch, because a
silently dropped test would prove nothing.

## Touchpad and motion passthrough (v1.2)

The virtual pad's `0xA0` report now carries the two touch contacts and both
motion vectors, at the offsets verified by disassembling `libScePad.sprx`
(`re/vpad_offsets_report.md`, kept in the repo as the source of truth):

| Block | Offsets | Contents |
| --- | --- | --- |
| touch | `0x1C`, `0x20`/`0x24`/`0x26`, `0x28`/`0x2C`/`0x2E` | count, then two contacts: id and X/Y as u16 pairs |
| orientation | `0x78`..`0x87` | quaternion, always the identity `(0,0,0,1)` |
| gyro | `0x88`..`0x93` | vector B, angular velocity in rad/s |
| accel | `0x94`..`0x9F` | vector A, acceleration in g |

The USB report's signed 16-bit gyro counts are scaled by
`2000 * pi/180 / 32768` (the DS5's +/-2000 deg/s range) and accel counts by
`1/8192` (its +/-8 g range); libScePad forwards the floats untouched, so this is
the only place the conversion can happen. Touch contacts are packed into report
slot 0 then slot 1 with no gaps, and an inactive contact leaves its slot zeroed.
Bytes the report marks unverified are never written: they stay zero from the
create path. `touch_passthrough=0` or `imu_passthrough=0` in a slot sends exactly
the neutral state instead (no contact, zero motion, identity orientation).

## Calibration (Phase 3B, gated)

The wizard drives a guided center and range pass over report `0x82` / `0x83`.
`POST /api/calibrate` validates `op`, refuses a disconnected controller or any
PID other than `054C:0CE6` with 400, answers 409 while a step is in flight, and
rejects `permanent=1` without `confirm=YES`. The HTTP thread never touches the
controller: it queues one op for one pad, and the input loop runs it on that
pad, unlocks NVS only for a permanent Begin, and always re-locks after a Finish
even when the store failed. Temporary mode writes RAM only, so it reverts on
unplug. A successful store restarts that pad's software drift baseline so the
live canvases match the new center.

## Layout

```
Makefile
include/dsplus_config.h   identity, timings, DSPLUS_MAX_PADS, paths, log macro
include/dsplus_notify.h   bounded TV toast queue, worker thread, persisted switch
include/usb_ugen.h        ugen scan / claim / control transfers, open_excluding
include/ds5_hid.h         report parsing, read-only feature reports, output 0x02, gated cal
include/profile.h         profile slots, defaults, key=value storage
include/transform.h       drift baseline, tuning, remap/chords/turbo/toggle, cycle
include/webui.h           per-pad telemetry snapshot, publish/sync/take_cal API
include/webui_html.h      the embedded page, one compiled-in string
include/vpad.h            per-instance /dev/hid virtual pad
src/main.c                two-pad runtime: scan, both pollfds, idle frames, calibration
src/usb_ugen.c            ugen implementation
src/ds5_hid.c             DualSense reports and output
src/profile.c             slot files, defaults, clamping parser, formatter
src/transform.c           the tuning engine
src/vpad.c                /dev/hid add/insert/del, one instance per player
src/webui.c               one-thread HTTP/1.1 server on port 8899
src/dsplus_log.c          klog + stdout + /data log fan-out
src/dsplus_notify.c       TV toasts: worker thread, bounded queue, settings.cfg
send_payload.py           TCP sender, hot-redeploy via /api/shutdown, --follow
```

## Verification status

**Confirmed on hardware (PS5 13.60, phase 0 build)**

- USB DualSense taken off the system driver through ugen, interrupt endpoint
  opened and a `/dev/hid` virtual pad registered by the payload.
- No panic, no watchdog reset, stable for the length of the session.

**Verified against sources before writing a line of C**

- `/dev/hid` ioctl numbers, the 168-byte descriptor offsets, the `0xA0` report
  layout and the request structs: identical in `BallerIsLeet/AnyController` and
  `FGG-XSense`.
- ugen scan/detach/claim/endpoint-probe order: `AnyController/src/transport/usb.c`.
- `USB_GET_IFACE_DRIVER`, `USB_IFACE_DRIVER_DETACH`, `USB_CLAIM_INTERFACE` and
  `struct usb_gen_descriptor`: SDK `target/include/dev/usb/usb_ioctl.h`.
- Input report `0x01` layout, button bits (including mic mute at `buttons[2] &
  0x04`), battery byte 53, feature `0x20` offsets: Linux `hid-playstation.c` and
  `dualsensectl`.
- Output report `0x02` valid flags, lightbar/player offsets and the adaptive
  trigger blocks: community-verified shapes, logged verbatim on every push.
- NVS lock word `0x03030201` / `0x03030200`.
- SceUserService (v1.1c): `libSceUserService.so` is in `target/lib` with no
  header in `target/include`, so the five prototypes are local to `src/vpad.c`;
  `-lSceUserService` is taken from `samples/browser/Makefile`, and
  `Initialize`, `GetForegroundUser`, `GetInitialUser` and
  `GetLoginUserIdList` were all confirmed exported with `llvm-nm --dynamic`.
- v1.2 touch / IMU offsets (`0x1C..0x2F`, `0x78..0x9F`): read out of the
  decrypted `libScePad.sprx` disassembly and written up in
  `re/vpad_offsets_report.md`; every one of them is a `_Static_assert` in
  `include/vpad.h`, so a layout change breaks the build. The USB report `0x01`
  input offsets (gyro 16..21, accel 22..27, touch 33..40) match
  `hid-playstation.c`.
- v1.3: the circularity sweep is cumulative maximum radius per 5 degree sector,
  sampled on every parsed USB frame inside the same mutex that copies the frame,
  so no browser poll rate can miss a fast pass. `GET /api/live` measures about
  1.4 KB with both arrays full, well under the 10 KB JSON scratch and the 12 KB
  request buffer; `TCP_NODELAY` is set on every accepted socket so the 30 ms loop
  is not held back by Nagle. The embedded page script (50.0 KB) passes
  `node --check` after C-unescaping the string literal.
- v1.4: rumble and preview never write to `/dev/hid` from the web thread. Each
  handler fills a per-pad queue slot under the state mutex and the input loop
  drains it between two frames, so a request can never interleave with a USB
  report; `rumble_until_ms` is owned by that loop, which is what makes a pulse
  stop even when the browser that asked for it is gone. The rumble report is the
  same 48-byte Output Report 0x02 the profile path uses, with only `valid0`
  bits `0x01|0x02` and `buf[3]`/`buf[4]` added, and the player-LED bit left
  clear so a test pulse cannot blank the ring. Anti-deadzone is a floor remap
  applied after the deadzone and the curve, `out = floor + out * (1 - floor)`,
  with `floor` capped at 30% of half travel; the page's curve graph mirrors the
  same formula. The embedded page script is now 60.7 KB and still passes
  `node --check`.

**Needs a live PS5 to confirm**

- That two controllers behind two virtual pads are assigned as players 1 and 2
  by the system, and that player 2's slot survives the first unplug.
- That keeping each pad registered and idle-submitting really stops the
  "who's using this controller?" picker from returning.
- That L3 + R3 reaches the payload but not `DebugMenu : CEX`.
- The six curves: integer approximations of the Edge's response shapes, not
  dumped firmware tables.
- Feature reports over USB without the Bluetooth `0x53` CRC trailer.
- The `0x82` / `0x83` calibration payload and its `rsp[3]` state byte, and the
  `{80 03 02 65 32 40 0C}` unlock being accepted on 13.60.
- The `0x21` / `0x25` adaptive trigger blocks feeling distinct on hardware and
  `OFF` really releasing a game's effect.
- Stick Y direction passing straight through (Sony's 0 = up, 255 = down).
- That a toast renders over a running game, and that the notification call is
  slow enough to be worth the worker thread (it is kept off the input loop
  either way).
- That `sceUserServiceGetForegroundUser()` / `GetInitialUser()` return the ids
  the console really assigns controllers to on 13.60 (expected `0x10000000 +
  slot`) and that a P2 pad on the second logged-in user is accepted next to P1.
  If not, `/data/dualsenseplus/bind_user` pins P1 without a rebuild.

**Toolchain notes**

- `llvm-readobj` warns `invalid PT_DYNAMIC size` on this ELF; a minimal payload
  built with the same flags warns identically, so it is the link layout.
- `sceKernelDebugOutText` exists in `libkernel*.so` but in no SDK header, so it
  is deliberately not called; klog plus the log file cover the same ground.
- Payloads share one pid inside the payload host, so the pid guard reports when
  it cannot distinguish two instances instead of guessing.

---

**License:** Copyright (C) 2026 gotay2423-sys — Licensed under the GNU General Public License v3.0 (GPL-3.0). See [LICENSE](LICENSE) for details.

**Disclaimer:** PlayStation, PS5, DualSense, and DualSense Edge are trademarks of Sony Interactive Entertainment Inc. DualSensePlus+ is an independent open-source project and is not affiliated with or endorsed by Sony.
