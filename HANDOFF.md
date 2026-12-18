# DualSensePlus+ — handoff

Paste this file (or `HANDOFF.md` in the repo) into the next chat. It is written to be the only context needed.

## Objective

C ELF payload for **PS5 firmware 13.60** that (a) owns **up to two USB DualSense /
DualSense Edge controllers at once**, taking each away from Sony's driver through FreeBSD
`ugen`, (b) reads identity/firmware/NVS lock state and, only through the gated Phase 3B
wizard, writes the controller's stick calibration, and (c) forwards live, transformed input
through **two persistent `/dev/hid` virtual pads**.

Phase 0 is hardware-confirmed. Everything after it (1000 Hz poll, LEDs, NVS status, adaptive
triggers, battery/mute, curve preview, chords/turbo/toggle, export/import, two players, v1.1a
TV toasts, v1.2 touchpad + IMU passthrough, v1.3 hardware-rate circularity + `/api/live`,
v1.4 button matrix + rumble/preview/anti-deadzone/invert-Y + calibration baseline,
v1.5 authentic two-tone PS5 DualSense SVG + clickable button inspector + live USB Hz/latency pill + live input tape + one-click starter presets + mobile view switcher,
v1.6 PS5 TV Controller Navigation Mode + iPhone standalone PWA with embedded 180x180 PNG icon + all-4-slots bundle export/import + 90 ms slot-switch haptic pulse,
v1.7 per-pad Hardware Test Lock (`CREATE+OPTIONS` 800 ms, 15 s idle failsafe, PS5 circularity auto-lock, clean PS5 cursor editing) + Native Windows PC Edition `out/DualSensePlus.exe` with Win32 HID and runtime ViGEm/Workbench backend) is
code-complete and builds clean (Windows PC edition live-tested on localhost; PS5 ELF pending hardware run).

## Hard rules (do not vary)

- Display/log name `DualSensePlus+`, log prefix `[DualSensePlus+]`, repo slug `dualsenseplus`,
  binary `out/dualsenseplus.elf`, data dir `/data/dualsenseplus/`, C prefix `DSPLUS_`.
- **Guardrails:** zero game hooks, zero `libScePad` patching. The only controller-mutating code
  is Phase 3B calibration, compiled behind `DSPLUS_ENABLE_NVS_CAL`, refused for anything that is
  not `054C:0CE6`, and reachable only from `/api/calibrate`. Every `0x82`/unlock transmit lives
  inside that one block (`src/ds5_hid.c`); re-confirm with
  `Select-String -Path .\src\*.c,.\include\*.h -Pattern '0x82'` after every build.
- **Never guess** ioctl numbers, struct layouts, or SDK symbol signatures. Verify in
  `C:\Users\gotay\ps5-payload-sdk\target\include` or a reference repo first; flag unverified fields.
- The virtual-pad descriptor (168 B), the ioctl numbers and the `0xA0` report layout are shared
  by both players and must stay byte-for-byte identical. Only the per-instance state is new.

## Paths

- Project: `C:\Users\gotay\Projects\DualSensePlus+` (git repo; power-user engine landed as
  `23d0214`; the two-player pass and v1.1a toasts are the working tree on top of it)
- SDK: `C:\Users\gotay\ps5-payload-sdk` (Windows-native port; `clang version 23.1.7`, target
  `x86_64-sie-ps5`; **no version metadata**, so any release-number claim is unverified)
- LLVM tools: `C:\ps5llvm\bin` (`llvm-readobj`, `llvm-nm`, `llvm-strip`, `llvm-strings`)
- make: `C:\Program Files (x86)\GnuWin32\bin\make.exe` (make 3.81, picks `sh.exe` as SHELL)
- Python 3.13.14; PS5 payload listener on TCP 9021; FTP on 2121; klog on 3232; web UI on 8899

## Build — the three traps

1. Call `$(SDK)/win/bin/clang.exe` **directly**. `prospero-clang.cmd` injects
   `--sysroot=C:\Program Files\LLVM\bin/../../`, the space splits it and the link dies with
   `cannot open Files\LLVM\bin/../../`.
2. Do **not** `include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk` (its `CC` is that wrapper).
   `Makefile` is standalone: `PS5_PAYLOAD_SDK ?= C:/Users/gotay/ps5-payload-sdk` with forward
   slashes, and `export PATH := $(PS5_PAYLOAD_SDK)/win;$(PATH)` so clang finds `prospero-lld`.
3. Never pass `crt1.o` (→ `duplicate symbol: __crt_syscall`).

```
make            # -> out/dualsenseplus.elf            (548,080 B, zero warnings)
make strip      # -> out/dualsenseplus.stripped.elf   (329,040 B)
make win        # -> out/DualSensePlus.exe            (435,712 B, zero warnings)
make clean
python3 send_payload.py out/dualsenseplus.elf --follow
```

Shape: `SharedObject (0x3)`, `EM_X86_64`, `Entry 0x0`, empty `.init_array` — matches a
reference build of `samples/hello_world`.

Link line, for reference:
`-target x86_64-sie-ps5 -isysroot $S -isystem $S/target/include -L $S/target/lib
-fno-stack-protector -fno-plt -femulated-tls -lc -lkernel_web ... -O2 -g -Wall -Wextra
-Wno-unused-parameter -lSceLibcInternal -lSceNet -lSceUserService`

## Files

| Path | Role |
| --- | --- |
| `src/main.c` | two-pad runtime: per-pad context, scan/claim, both `pollfd`s, idle frames, calibration dispatch, single-instance guard, clean shutdown |
| `src/dsplus_log.c` | klog + stdout + `/data` log fan-out, per-line flush, hard **2 MB** file cap per launch (then klog/stdout only) |
| `src/dsplus_notify.c` | TV toasts: `sceKernelSendNotificationRequest()` on one worker thread, bounded 8 x 160 queue, per-pad 250 ms coalescing, `toasts_enabled` in `settings.cfg` |
| `src/usb_ugen.c` | ugen scan, config-descriptor walk to the HID interface (class 0x03), driver query/detach/claim, interrupt endpoint open, `USB_DO_REQUEST` wrappers; `dsplus_ugen_open_excluding()` skips a node the other player owns |
| `src/ds5_hid.c` | report 0x01 parse (sticks, buttons, battery, v1.2 gyro/accel `16..27` and touch `33..40`), feature 0x20 GET, read-only NVS status query (`0x80`/`0x81`), feature trylock + handle poisoning, Output report `0x02` (lightbar, player LEDs, L2/R2 adaptive triggers); Phase 3B calibration block (`0x82`/`0x83` + the `0x80` unlock/lock pair) |
| `src/profile.c` | four profile slots under `/data/dualsenseplus/profiles/`, defaults, clamped key=value load/save, `dsplus_profile_format()` (one formatter for files and `GET /api/export`), chords (`remap2_*`), `turbo_*`, `toggle_mask`, v1.2 `touch_passthrough`/`imu_passthrough` |
| `src/transform.c` | per-pad drift baseline, deadzone/outer/centre + six curves, trigger envelope, 18-source remap + chords, turbo, hold-toggle, L3+R3 cycle, Edge Fn+face shortcut, v1.2 touch packing + gyro/accel scaling; `persist_active` decides who may rewrite `active_profile` |
| `src/vpad.c` | per-instance `/dev/hid` add/insert/del: every field lives in the caller's `dsplus_vpad_t`, so two pads never share a handle; `dsplus_vpad_resolve_user()` binds each pad through SceUserService (v1.1c) |
| `src/webui.c` | one pthread HTTP/1.1 server on `0.0.0.0:8899` (v1.3 sets `TCP_NODELAY` per socket), per-pad telemetry snapshot, `/api/state`, `/api/live`, `/api/pad`, `/api/rebind`, `/api/select`, `/api/save`, `/api/reset`, `/api/export`, `/api/calibrate`, `/api/circ`, `/api/toasts`, `/api/shutdown` |
| `include/webui.h` | telemetry struct, `publish_pad`/`sync_pad`/`take_cal`/`cal_done`/`take_rebind_mask` API, calibration op enum |
| `include/dsplus_platform.h` | cross-platform shims (`#ifdef _WIN32` vs PS5 POSIX: sockets, mutexes, threads, monotonic ms, portable data dir) |
| `src/usb_winhid.c` | Windows native HID backend implementing `usb_ugen.h` (overlapped 500/1000 Hz IN reads, Report `0x02` OUT, Feature GET/SET, 2-player USB) |
| `src/vpad_win.c` | Windows virtual pad backend implementing `vpad.h` (runtime `LoadLibraryA("ViGEmClient.dll")` X360 output with clean Workbench fallback) |
| `include/webui_html.h` | the whole UI (HTML/CSS/JS, 150.5 KB) compiled in as one string: v1.0–v1.7 features including PS5 TV styling, Test Lock banner/auto-lock, optional Gamepad Nav toggle, and PC platform/vpad mode badge |
| `include/webui_icon.h` | embedded 180x180 PNG icon (11,129 B raw PNG) served at `GET /apple-touch-icon.png` for iPhone Home Screen PWA |
| `include/vpad.h` | `dsplus_vpad_t` (fd, handle, active, add_calls, bound_user, report), the `0xA0` report struct with an `offsetof` assert per verified field, `dsplus_login_user_list_t`, `DSPLUS_VPAD_USER_P1/_P2`, `dsplus_vpad_resolve_user()` |
| `include/dsplus_config.h` | identity, paths, timings, `DSPLUS_MAX_PADS 2`, `DSPLUS_SETTINGS_PATH`, `DSPLUS_LOG` macro |
| `include/dsplus_notify.h` | toast queue/worker API, `DSPLUS_NOTIFY_KEY_NONE`, queue and timing constants |
| `send_payload.py` | TCP sender; probes 8899 and POSTs `/api/shutdown` before uploading (`--no-stop` skips it), `--follow` streams payload stdout |
| `README.md` | feature, build/send/log docs, behaviour table, verification status |

## Two-player design (the current pass)

1. **Per-pad context.** `main.c` keeps `dsplus_pad_ctx_t pads[DSPLUS_MAX_PADS]`, one per player:
   `usb`, `transform`, `tel`, `vpad`, `connected`, `piped`, `vpad_tried`, `vpad_user`,
   `frames`, `last_idle_ms`, `rate_start_ms`, `rate_start_frames`, `rate_logged`,
   `eagain_streak`, `fw_text`, `tag` (`"p1"`/`"p2"`). Every former file-scope variable is one
   of these now; nothing about pad 1 can touch pad 0.
2. **Virtual pads.** Player 1 calls `dsplus_vpad_open()` at start-up and `vpad_provision()`
   registers it immediately. Player 2's `vpad_provision()` runs on its first connect: open
   `/dev/hid`, `HID_ADD_DEVICE` under a user id from `dsplus_vpad_resolve_user()` (v1.1c, not a
   constant), and from then on the slot persists across unplugs. `submit_frame()` is per pad and
   only re-registers that pad after `DSPLUS_VPAD_MAX_FAILURES` consecutive failures.
3. **Scan.** `try_connect_pad(pads, i)` calls `dsplus_ugen_open_excluding(&p->usb,
   <other connected pad's usb.name>)`. The excluded node is `continue`d **before** the
   prev-reject check, so it is never marked rejected and stays a candidate for its owner.
4. **Loop.** Sync both pads from the web side, service one queued calibration op, idle-submit
   neutral frames per disconnected pad, rescan every 100 ms, build `pfds[]` from connected
   pads, drain **every** pad with `pad_read_once()` before blocking, then `poll()` only when
   nothing yielded. `nfds == 0` → `sleep_ms(10)`. `eagain_streak` is per pad.
5. **Active slot.** Only player 1 persists `active_profile` (`t->persist_active`), and
   `POST /api/select` only calls `dsplus_profile_active_save()` when `view_pad == 0`. Player 2
   starts on slot 0 and cycles freely.
6. **Web side.** Both pads share `profiles[4]`; each has `pad_slots[pad]`, `pending_select[pad]`
   and its own calibration queue. `build_state_json()` describes `view_pad` in every top-level
   key it always had and appends `"pad"` + `"pads":[...]`. `POST /api/pad` only moves the view.
   Save/reset set `pending_apply_mask` bits for every pad currently running that slot.

## TV toasts (v1.1a)

The PS5 system notification in the top-right corner. `sceKernelSendNotificationRequest()` is a
blocking call into the shell UI, so it is **never** made from the input loop:

1. **One worker thread** (`src/dsplus_notify.c`, started right after `dsplus_profile_ensure()`
   and before the web UI) owns every call. Callers only format into a stack buffer, take the
   mutex, enqueue, signal and unlock.
2. **Bounded queue** - 8 entries x 160 chars. Full queue drops the *oldest* entry (the newest
   toast describes what the player just did). Nothing allocates on the input path.
3. **Coalescing** - a caller passes a key (the pad index); a pending entry for that key younger
   than 250 ms is rewritten in place instead of queueing a stale slot name behind it. That is
   what turns L3+R3 held, an Edge Fn+face jump, or a burst of `/api/select` into one toast.
4. **ABI** - `{ char useless1[45]; char message[3075]; }`, `memset` first, always passed as
   `(0, &req, sizeof(req), 0)`. Verified against `samples/hello_world/main.c`. (The
   `samples/notify` JSON API is *not* used.)
5. **Hooks** - startup (`DualSensePlus+ v1.2 Ready` / `Web UI: port 8899`, only after
   `dsplus_webui_start()` returned 0), controller connect/disconnect on a real state change
   only, slot change from `dsplus_transform_apply()`, the loop's web-driven slot branch and
   `/api/select`, and Phase 3B calibration only for a store, a lock change or a failure.
6. **Shutdown** - `DualSensePlus+ Stopped` is queued before `dsplus_webui_stop()`;
   `dsplus_notify_shutdown()` allows a 150 ms flush, then joins. Exit never waits on the shell.
7. **Switch** - global, persisted as `toasts_enabled=0|1` in `/data/dualsenseplus/settings.cfg`
   (default 1, missing/unreadable means on; a rewrite preserves any other lines). Exposed as
   `"toasts_enabled"` in `/api/state`, set by `POST /api/toasts`. Turning it off also empties
   the queue so no queued toast appears afterwards; `test=1` ignores the switch on purpose.

## Touchpad + IMU passthrough (v1.2)

The virtual pad report now carries the two touch contacts and both motion vectors, at the
offsets read out of the decrypted `libScePad.sprx` (`re/vpad_offsets_report.md` is the source of
truth; it stays in the repo). libScePad copies these floats into `ScePadData` **without scaling**,
so every conversion lives in this project:

1. **Parse** (`src/ds5_hid.c`) - gyro int16 LE at `16..21`, accel at `22..27`, two 4-byte touch
   contacts at `33..36` / `37..40`. Contact present = `(b[0] & 0x80) == 0`; `id = b[0] & 0x7F`;
   `x = b[1] | ((b[2] & 0x0F) << 8)` clamped 0..1919 and `y = (b[2] >> 4) | (b[3] << 4)` clamped
   0..1079. The 64-byte length and report-id `0x01` checks are untouched.
2. **Scale + pack** (`src/transform.c`) - gyro `raw * (2000 * pi/180 / 32768)` rad/s, accel
   `raw / 8192` g. Active contacts are packed into frame slot 0 then slot 1 with no gaps; unused
   slots stay zero. When `touch_passthrough=0` / `imu_passthrough=0` the frame keeps the neutral
   state (count 0, zero motion).
3. **Submit** (`src/vpad.c`) - touches only the verified fields: count `0x1C`, contacts at
   `0x20/0x24/0x26` and `0x28/0x2C/0x2E`, orientation `0x78..0x87` and gyro/accel `0x88..0x9F`.
   Accel `0x98/0x9C` are written explicitly: the old submit path wrote only eight floats and
   would have left A.y/A.z stale. Orientation is always the identity `(0,0,0,1)` because the DS5
   report has no quaternion, and every byte the layout marks unverified stays zero from
   `dsplus_vpad_create()`.
4. **Guards** (`include/vpad.h`) - `_Static_assert(sizeof == 0xA0)` plus one `offsetof` assert
   per verified field, so a layout drift breaks the build instead of shifting the kernel's data.
5. **UI** - the Live Monitor gained a mini 1920x1080 touchpad with a dot per contact and a
   one-line gyro/accel readout; Profile & System gained the two checkboxes. `GET /api/state` adds
   `"touch"` and `"imu"` for the viewed pad and `"pass"` per slot; both keys ride the normal
   `key=value` save path (`touch_passthrough`, `imu_passthrough`).

## User binding (v1.1c)

The owning user id is resolved at registration time through SceUserService instead of being a
constant. `libSceUserService.so` ships in `target/lib` but has **no header** in
`target/include`, so `src/vpad.c` declares the five prototypes locally - the same approach
`samples/browser/main.c` uses for `sceUserServiceInitialize(void*)`:

```c
extern int sceUserServiceInitialize(void *param);
extern int sceUserServiceGetForegroundUser(int32_t *userId);
extern int sceUserServiceGetInitialUser(int32_t *userId);
extern int sceUserServiceGetLoginUserIdList(dsplus_login_user_list_t *list);
```

`dsplus_login_user_list_t` is `{ int32_t userId[4]; }`. Link flag `-lSceUserService`, taken
from `samples/browser/Makefile`. All five symbols were confirmed exported with
`llvm-nm --dynamic`.

| Order | Probe | `source` |
| --- | --- | --- |
| 0 (P1 only) | `/data/dualsenseplus/bind_user`, hex `0x...` or decimal, trailing newline ok | `override` |
| 1 (P1) | `sceUserServiceGetForegroundUser()` | `foreground` |
| 2 (P1) | `sceUserServiceGetInitialUser()` | `initial` |
| 1 (P2) | `sceUserServiceGetLoginUserIdList()`, first valid id != P1's | `login_list` |
| last | `DSPLUS_VPAD_USER_P1` (1) / `DSPLUS_VPAD_USER_P2` (2) | `fallback` |

1. **Init once, lazily.** `sceUserServiceInitialize(NULL)` runs on the first resolve; return
   `0` or `0x80960003` (already initialized) means usable. A failure logs once and every later
   resolve goes straight to the fallback ids.
2. **Validity.** `<= 0` / `-1` / `0xFFFFFFFF` are "no user" and never bind; the override file
   is ignored entirely when it holds anything but one number plus whitespace.
3. **Two pads, two users.** P2 excludes P1's id so the two virtual pads never collapse into one
   account. `bound_user` is stored on `dsplus_vpad_t`, and `HID_ADD_DEVICE` logs it in hex and
   decimal.
4. **Rebind.** `POST /api/rebind` (optional `pad=0|1`, default the viewed pad) only sets a bit;
   `dsplus_webui_take_rebind_mask()` is drained by the **input loop**, which does
   destroy -> resolve -> create -> neutral frame -> publish telemetry -> toast
   (`DualSensePlus+ [P1] Rebound (0x10000000)`). The HTTP thread never touches `/dev/hid`.
   A second click while a bit is still pending is coalesced, not queued twice.
5. **`/api/state`** carries `vpad_user` and `vpad_handle` both top-level (viewed pad) and in
   every `pads[]` entry. The page renders them in **Profile & System -> Pad binding** as
   `Bound User: 0x10000000` / `handle 0`; `handle -1` reads "not registered".

## Behaviour implemented

1. **Logging** — every `[DualSensePlus+]` line → klog, stdout (`setvbuf _IOLBF`),
   `/data/dualsenseplus/dsplus.log` (mkdir 0777, truncate per launch, flush per line, hard 2 MB
   cap per launch: one final `log file cap (2 MB) reached` line, close, then klog/stdout only).
   Lines that belong to a controller carry a `p1 `/`p2 ` prefix, including the drift-baseline
   line.
2. **Profiles** — four `key=value` slots created on boot, `active_profile` remembers player 1's
   last slot; load clamps every value so a hand edit cannot wedge the engine.
3. **Cycle** — hold **L3 + R3 for 1 s** on a pad to advance that pad's slot and log
   `p1 profile=<slot> (<name>)`. Both clicks are masked from every frame during the hold so
   the gesture never reaches ShellUI or `DebugMenu : CEX`. Edge **Fn + Triangle/Circle/Cross/
   Square** jumps straight to slot 1/2/3/4 and masks the face press.
4. **Persistent vpads** — player 1 before any controller exists, player 2 on first connect;
   neither is destroyed on unplug. Neutral centred frames every 50 ms while a pad is away.
   Detach is *verified* via `USB_GET_IFACE_DRIVER` before/after, with a warning if a driver is
   still bound.
5. **Single instance** — pid in `/data/dualsenseplus/dsplus.pid`; a second copy SIGTERMs the
   old one, waits 2 s, then takes over or exits. Removed on clean shutdown.

## Local web UI

1. **Server** — one `pthread` running a hand-written HTTP/1.1 server on `0.0.0.0:8899`
   (`SO_REUSEADDR`, 2 s `SO_RCVTIMEO`/`SO_SNDTIMEO`, `poll()` for 200 ms so a stop request is
   seen promptly, `Connection: close` per request, one connection at a time). A bind failure
   only logs and disables the UI.
2. **Isolation** — the USB → transform → `/dev/hid` loop never touches a socket. It calls
   `dsplus_webui_sync_pad()` at the top of each pass and `dsplus_webui_publish_pad()` after
   each frame; both copy a small struct under the mutex.
3. **Endpoints** - `GET /` (embedded page), `GET /api/state`, `GET /api/live` (v1.3),
   `GET /api/export?slot=`, `POST /api/pad` (`pad=0|1`), `POST /api/rebind` (`pad=0|1`
   optional), `POST /api/select` (`slot=`), `POST /api/save` (`slot=` plus the exact
   `key=value` lines), `POST /api/reset` (`slot=`), `POST /api/calibrate`, `POST /api/circ`
   (`op=start|stop|clear|source`, plus `src=raw|out`), `POST /api/rumble` (`left`, `right`
   0..255, `ms` 100..1500, optional `pad`), `POST /api/preview` (`r`/`g`/`b` plus `l2_*`/`r2_*`),
   `POST /api/toasts` (`enabled=0|1`, `test=1`) and `POST /api/shutdown`. Save/reset reuse
   `profile.c`'s parser through `dsplus_profile_apply_text()`; there is no second config
   format and no JSON parser.
4. **UI** — one compiled-in document, dark, mobile-first. A **P1/P2 switcher** above the
   profile tabs shows a dot plus model and slot per player (`Disconnected` when its slot has no
   controller); clicking it posts `/api/pad`, drops the unsaved form copy, bumps `pollGen` and
   force-polls so the page rebuilds from the other player's state. Then both stick canvases,
   L2/R2 bars, Edge LB/RB/FnL/FnR, battery, mute, lightbar colour, a live response-curve graph
   per stick, the full tuning form per slot, chord/turbo/toggle controls, Export/Import, the
   calibration wizard, a **TV Toasts: ON/OFF** switch with **Test Toast**, a **Rebind Pad** card
   with a live `Bound User: 0x...` / `handle N` readout, a Stop button, and (v1.2) a mini
   1920x1080 touchpad with a live dot per contact, a one-line gyro/accel readout, and the two
   passthrough checkboxes under Profile & System.
5. **v1.3 transport and canvases** — one `GET /api/state` on boot, then `GET /api/live` every
   30 ms, next request scheduled only from the previous reply (single-connection server), with
   `TCP_NODELAY` set on every accepted socket. `live.rev` moving (or any POST) pulls
   `/api/state` once for profiles, tabs, calibration, NVS and the binding. Body: every byte in
   the UI maps through `max(-1, min(1, (v-128)/127))`, the same mapping the C sampler uses.
   `drawStick()` is instrument grade: `R = 0.34*min(w,h)`, dashed square limit and 50% ring,
   crisp unit circle, 72-sector sweep from C (cyan wedges to 1.0, magenta overshoot to 1.42,
   1.5 px polyline rim), deadzone/clamp rings tracking the unsaved sliders, raw point a hollow
   4 px ring, output a 3 px solid `#7be0c0` dot joined to centre by a 1 px vector, drift a ±3 px
   amber crosshair, no `shadowBlur`. **4x Zoom** rescales points ×4 around centre, clips to the
   circle, draws 5/10/15/20% rings, hides wedge fill and shows a "4x" badge.
6. **Threading rules** — `dsplus_profile_load()` has a `static` scratch buffer, so only the
   input thread ever calls it; the web thread loads all four slots once *before* it starts, and
   save/reset work on stack copies. `publish_pad()` refuses to mirror a pad's profile or slot
   while that pad has a web-side change queued. v1.3 samples the sweep inside
   `publish_pad()`, under the same mutex that copies the frame.

## v1.4 - diagnostics, rumble and preview

1. **Live controller** — `/api/live` and `/api/state` carry `"btns":{"raw":<u32>,"out":<u32>}`
   (`dsplus_telemetry_t.raw_buttons` / `out_buttons`, already filled by `telemetry_frame` and
   `telemetry_idle`). The Left Live Monitor draws one inline SVG DualSense under the circularity
   bar: D-Pad, face, L1/R1, L2/R2 gauges, touchpad + fingers, PS/Mute, stick wells, Edge paddles.
   `.on` (mint) when the virtual pad received it, `.raw` (amber dashed) when the controller is
   pressed but the profile masked it, so turbo/toggle/remap is visible live. Bits are the
   virtual pad's own (`include/vpad.h`) — do not re-derive them. `applyLive()` must copy `btns`
   into the cached state or the drawing freezes on the boot snapshot (that was the v1.4 bug).
2. **Rumble** — `dsplus_hid_send_rumble(usb, profile, left, right)` in `src/ds5_hid.c` builds the
   same 48-byte Output Report `0x02` as `dsplus_hid_set_output`, preserving lightbar RGB and both
   trigger blocks, adding only `valid0 |= 0x01 | 0x02` and `buf[3]=right` / `buf[4]=left`; the
   player-LED bit is deliberately left clear so a pulse cannot blank the ring. `POST /api/rumble`
   only fills `pending_rumble[]` / `rumble_left[]` / `rumble_right[]` / `rumble_ms[]`;
   `service_live_output()` in `src/main.c` runs once per main-loop pass, writes the report, sets
   `p->rumble_until_ms`, and sends a zero-motor report at the deadline, on disconnect and on
   shutdown. Never write `/dev/hid` from the web thread.
3. **Preview** — `POST /api/preview` starts from the pad's running profile (`pad_slots[pad]`)
   so omitted keys mean "unchanged", accepts trigger mode names or `0..3`, and queues
   `dsplus_preview_t {r,g,b,l2,r2}`. The loop applies it through `dsplus_hid_set_output()` with
   the profile's player mask. No `.cfg` write, no profile mutation.
4. **Stick tuning** — `dsplus_stick_cfg_t` gained `anti_dz` (0..30 %) and `invert_y` (0/1),
   persisted as `ls_anti_dz` / `ls_invert_y` (same for `rs_`) and clamped in `apply_stick()`.
   `tune_stick()` applies the floor after deadzone+curve, `out = floor + out*(1-floor)` where
   `floor = anti_dz% * DSPLUS_STICK_HALF / 100`, then `out_yv = 256 - out_yv` for invert, before
   the final clamp. `drawCurve()` in the page mirrors both so the graph never lies.
5. **Calibration-only JS** — Center & jitter keeps a one-second window per stick of samples with
   `r < 0.25`, showing resting offset from `0.0000` and peak-to-peak drift (a held stick pauses
   sampling). Save Baseline freezes the resting centre and the last circularity error into a
   Before/Now table above the wizard. Both live only in the page; nothing new is stored in C.
6. **Build** — `include/webui_html.h` is 109,501 B; the extracted script is 62,154 B and passes
   `node --check`. Unstripped ELF 475,952 B, stripped 279,888 B.

`0x82`, NVS unlock and calibration writes exist only in the Phase 3B block: `POST
/api/calibrate` validates `op`, refuses a disconnected controller or any PID other than
`054C:0CE6` with 400, answers 409 while a step is in flight, and rejects `permanent=1`
without `confirm=YES`. The HTTP thread never touches the controller — it queues one op for one
pad and the input loop runs it, unlocks NVS only for a permanent Begin, and always re-locks
after a Finish even when the store failed.

## Phase 2 / 3A / 3B

1. **Phase 2 LEDs** — `ep3` Output report `0x02` on the same interrupt endpoint: lightbar RGB
   plus the player-LED mask, pushed once per slot/profile change and on connect.
2. **Phase 3A NVS status** — read-only `0x80`/`0x81` lock query once per connect, surfaced as
   `nvs:{valid,locked,raw}` in `/api/state` and as a badge in the UI. No write.
3. **Phase 3B calibration** — guided centre/range wizard driving `0x82`/`0x83`. Temporary mode
   writes RAM only (reverts on unplug); permanent mode unlocks NVS for the Begin/Finish step,
   stores, and always re-locks. Standard DualSense only. A successful store restarts that
   pad's software drift baseline.
4. **Adaptive triggers** — per-profile L2/R2 hardware modes `OFF`, `HAIR_WALL`, `CLICK_STOP`,
   `RIGID`, each with a stop zone `0..9` and force `1..8`, sent in the *same* Output report
   `0x02` as the lightbar. `OFF` writes the `0x05` "no effect" block.
5. **Battery and mute** — input report byte 53: low nibble = fuel level, high nibble = charge
   state (`0` discharging, `1` charging, `2` full). `battery:{pct,state}` plus `mute`.
6. **Curve preview** — a canvas under each stick's curve controls redraws from the *unsaved*
   form values, mirroring `apply_curve()` in `src/transform.c`.
7. **Power-user engine** — chords (`remap2_*`, a second destination per source), turbo
   (`turbo_mask`, `turbo_hz`), hold-toggle (`toggle_mask`), all applied after remapping.
   Latch and previous-button word are reset on init, on profile load and on baseline restart.
   The L2/R2 source bits come from the *tuned* trigger value (`phys_l2/phys_r2 > 0`), so a
   profile's deadzone/hair sets when remap, turbo and toggle engage; `frame.l2_analog` /
   `frame.r2_analog` are reconciled last, from the final button word: bit clear → 0, turbo bit →
   255, physical pull still mapped to its own pad bit → smooth tuned travel, anything else
   (latch, chord, another button remapped onto the trigger) → 255.
8. **Export / import** — `GET /api/export` renders a slot through `dsplus_profile_format()`
   (the same function the file saver uses); the UI downloads it, and Import strips any `slot=`
   line and posts the file through `/api/save`.

## Verified constants (hard-won — do not re-derive)

- `/dev/hid`: `HID_ADD_DEVICE 0xC018482A`, `HID_INSERT_DATA 0x8018482C`,
  `HID_DEL_DEVICE 0x80104850`; cmds `ADD 3`, `DEL 5`.
- vdev descriptor 168 B: proto off `0x00` = 3, user off `0x1C`, class off `0x20` = 1; user
  `1` for player 1, `2` for player 2.
- vpad report `0xA0` packed: buttons `0x0C`, sticks `0x10`–`0x13`, l2 `0x14`, r2 `0x15`,
  active `0x17`, touch count `0x1C`, contacts `0x20`/`0x24`/`0x26` + `0x28`/`0x2C`/`0x2E`,
  orientation `0x78`–`0x87`, gyro (vector B) `0x88`–`0x93`, accel (vector A) `0x94`–`0x9F`.
  Each offset is an `offsetof` assert in `include/vpad.h`.
- DS5 input report `0x01` motion/touch: gyro int16 LE `16..21`, accel `22..27`, touch contacts
  `33..36` / `37..40` (active = `b[0] & 0x80` clear), same as `hid-playstation.c`.
- DS5 input report `0x01` = 64 B: lx1 ly2 rx3 ry4 l2 5 r2 6 seq 7 buttons[0..3] 8..11, hat low
  nibble, square b4/cross b5/circle b6/triangle b7, PS b0/touchpad b1/**mute b2**, Edge FN b4/b5.
  **Byte 53 = battery:** low nibble 0..10 fuel level, high nibble 0 discharging / 1 charging /
  2 full. Percentage is `level*10+5`, capped at 100.
- Output report `0x02` (Interrupt OUT, 48 B): id 0, valid0 1, valid1 2, valid2 39, lightbar setup
  42, player LEDs 44, RGB 45/46/47. Valid1 bits: lightbar `0x04`, player `0x10`; valid2 setup
  `0x01`. Adaptive triggers: valid0 right `0x04` / left `0x08`; 11-byte blocks at **R=11, L=22**.
  Block byte 0 mode: `0x05` off, `0x21` Feedback (u16 zone mask + ten 3-bit forces),
  `0x25` Weapon (u16 zone mask + one force byte).
- Feature `0x20` (64 B): build_date @1 (11), build_time @12 (8), fw_type LE16 @20, sw_series
  LE16 @22, hw_version LE32 @24, fw_version LE32 @28, update_version LE16 @44.
- NVS: SET `0x80` with `{0x80,0x03,0x03}`, 40 ms settle, GET `0x81`; status word BE at offset 1;
  `0x03030201` locked / `0x03030200` unlocked. Unlock: `0x80` `{80 03 02 65 32 40 0C}`.
  Lock: `0x80` `{80 03 01}`. Both need the same 40 ms settle + `0x81` re-read.
- Calibration (Phase 3B): SET `0x82` 64 B `{82,cmd,01,target}` (`cmd` 01 begin / 02 store /
  03 sample, `target` 01 centre / 02 range), 40 ms settle, GET `0x83` 64 B; response
  `[0]=83 [1]=01 [2]=target [3]=01` for begin/sample and `03=02` for store.
- Sony VID `0x054C`, PIDs `0x0CE6` / `0x0DF2`; no `/dev/uhid`; scan `/dev` for `ugen*`, open
  `/dev/usb/<B.A>.<ep>`.
- `USB_GET_IFACE_DRIVER` `_IOWR('U',121)` takes `struct usb_gen_descriptor`
  (`ugd_data`, `ugd_maxlen`, `ugd_iface_index`); `USB_IFACE_DRIVER_DETACH` / `USB_CLAIM_INTERFACE`
  take `int*` iface index.

## Still needs a live PS5 (13.60)

- **Two players:** that two controllers behind two virtual pads are assigned as players 1 and 2,
  that they are independent (one unplug does not disturb the other), and that player 2's slot
  survives its first unplug.
- Does keeping each pad registered + neutral frames really stop the controller picker returning?
- The six curves are integer approximations of the Edge's response shapes, not firmware tables.
- Payloads may all share one pid inside the payload host → pid guard reports that it cannot
  distinguish instances instead of guessing.
- `USB_DO_REQUEST` on a claimed HID interface; SET_REPORT carrying the report-id byte
  (`80 03 03` with id in `wValue` — if rejected, send `03 03`, 2-byte length); no BT `0x53` CRC
  over USB; `0x81` latency vs the 40 ms settle; vpad `active`/`orient_w` acceptance; stick Y
  direction (`src/transform.c`, tune_stick) if inverted.
- v1.2: that games see the injected touch contacts at `0x20`/`0x28` and read the two motion
  vectors with the expected sign and magnitude (a still pad face up should be about `1 g` on
  accel Z and near `0 rad/s` on the gyro).
- v1.3: that the 30 ms `/api/live` loop really settles at USB rate against the single-threaded
  server on a phone, that the sweep draws a closed ring after one slow full circle (magenta only
  at the corners), and that 4x Zoom stays smooth while dragging the stick.
- Web UI: confirm `socket`/`bind`/`accept`/`poll`/`pthread_create` really are serviced by
  `libkernel_web.so` on 13.60, that the payload host is reachable on 8899 from a phone, and that
  a browser disconnect never disturbs the input loop.
- Calibration (Phase 3B): the `0x82`/`0x83` payload layout and the `rsp[3]` state byte are the
  diagnostic shape, not Sony-documented. Read the `p1 cal 0x82 cmd=.. rsp=..` line for every
  step. Confirm the unlock is accepted on 13.60 and that Finish always leaves NVS LOCKED.
- Adaptive triggers: the `0x21`/`0x25` block layouts are community-verified, not Sony-documented.
  Confirm the three modes feel distinct and `OFF` releases a game's effect.
- Battery byte 53 and mute bit 2: confirm a plausible percentage and that mute follows the
  physical button.
- Turbo/chord/toggle: confirm on hardware that `turbo_hz` reads as a real rapid fire and that a
  latch never sticks after a slot switch.
- TV toasts: that a toast composed with the 45-byte `useless1` struct actually renders on 13.60
  (the layout comes from `samples/hello_world`, not a header), that it draws above a running
  game, and how long the call really blocks. The worker thread keeps that latency off the input
  loop either way.
- SceUserService (v1.1c): that `sceUserServiceGetForegroundUser()` / `GetInitialUser()` return the
  id the console actually assigns controllers to on 13.60 (expected shape `0x10000000 + slot`),
  that a P2 pad bound to the second logged-in user is accepted next to P1, and that the local
  prototypes match the ABI - no SceUserService header ships with the SDK. If the ids come back
  wrong, `/data/dualsenseplus/bind_user` pins P1 without a rebuild.

## Known quirks (benign, investigated)

- `llvm-readobj` warns `invalid PT_DYNAMIC size`. A 20-line `printf`+`mkdir` payload built with
  the same flags warns identically → Prospero link layout, not this code.
- `sceKernelDebugOutText` is exported by `libkernel*.so` but declared in **no** header; not used.
- Em dashes were normalized to ASCII in `.c`/`.h` to keep sources pure ASCII.
- `target/lib/*.so` are NID alias stubs (all symbols at one address) — good for existence checks
  via `llvm-nm --defined-only`, useless for addresses.
- `dsplus_webui_is_listening()` is kept but unused; hot-redeploy takeover is driven by
  `send_payload.py`'s loopback probe of port 8899, not by that helper.

## Where to start next

1. Flash `out/dualsenseplus.elf` with `send_payload.py --follow`, confirm the two `p1`/`p2`
   profile lines, the `p1 resolved user_id=0x... (N) source=...` line and the
   `p1 virtual pad registered (user_id=0x... (N), handle 0)` line.
2. Plug one controller: confirm the `p1` banner, `feature 0x20`, and `p1 measured input rate`.
   Plug a second: confirm `p2 resolved user_id=0x... source=login_list` (a different id than P1)
   and `p2 virtual pad registered`, and that `p1` keeps running.
3. Open `http://<payload-host>:8899/`, switch to **P2** in the pad bar, and confirm the page
   shows that controller's telemetry and slot while P1 keeps playing.
4. Pull P2's cable: confirm P2 goes `Disconnected` in the UI, its pad stays registered and
   neutral, and P1 is unaffected. Re-plug and confirm no second slot is added.
5. Run a **temporary** centre calibration on P1 first (Start Center, Sample Center hands off,
   Finish Center) and read the `p1 cal 0x82 ...` lines; only then a permanent run, confirming
   the badge returns to NVS LOCKED.
6. Hold L3 + R3 for 1 s on P2: confirm `p2 profile=1 (FPS Crisp)` and that `active_profile`
   still holds P1's slot after a restart.
7. Export slot 1 from the UI, edit `rs_curve=STEADY`, import it back, and confirm the log shows
   the new value after the next apply.
8. Stop from the UI Stop button, then send the ELF again and confirm the new copy takes over
   with no "another instance owns the controller" exit.
9. TV toasts: confirm the ready toast at launch, one toast per real slot change (no burst while
   L3+R3 is held), turn the switch off and confirm silence, then **Test Toast** and confirm the
   message appears, and a final `DualSensePlus+ Stopped` on the UI Stop button. `settings.cfg`
   should read `toasts_enabled=0` after the switch is turned off, and survive a relaunch.
10. User binding: switch accounts on the console, then press **Rebind Pad** on the affected
    player. Confirm the log shows `p1 rebound: handle=N (was M) user_id=0x... source=foreground`,
    the UI readout changes to the new hex id and handle, the toast
    `DualSensePlus+ [P1] Rebound (0x...)` appears, and the pad now belongs to the new user.
    Then write `0x10000000` into `/data/dualsenseplus/bind_user` and rebind again: the log must
    say `source=override`.
11. v1.3 telemetry: with the page open, confirm the stick dots move at hardware rate (no
    visible 120 ms stepping), press **Test Circularity**, sweep each stick slowly twice around
    the rim and confirm the ring closes with `LS`/`RS` errors near 0%, then press **Clear** and
    watch it empty. Switch **Raw / Output** and confirm the sweep resets both sticks. Toggle
    **4x Zoom** and confirm only the points scale, the badge shows, and nothing paints outside
    the circle. Switching P1/P2 must keep each pad's own sweep.
12. v1.4 live output: press **Test Left** / **Test Right** / **Both** in Calibration and confirm
    the correct motor buzzes for about half a second, then silence, with the lightbar and trigger
    effects unchanged. Pull the cable mid-pulse and confirm the motors stop. Press **Preview on
    Controller** on the Triggers tab and confirm the lightbar colour and both effects change
    without a save (the slot file must be unchanged).
13. v1.4 diagnostics: hold a button the active profile masks (a turbo/toggle/chord source) and
    confirm its shape on the controller diagram shows the amber dashed "raw" outline rather than
    the mint "out" fill. Hands
    off the sticks: **Center & jitter** should settle to a small offset and a p-p of a few counts.
    Press **Save Baseline**, then sweep the rim with **Test Circularity** and confirm the Before
    / Now table shows a better Now error.
14. v1.4 stick tuning: set **Anti-deadzone floor** to 10% and confirm the curve graph lifts off
    zero and the stick reports ~12 counts at rest; enable **Invert Y** and confirm up/back swaps,
    then save, reload the page and confirm both values come back.