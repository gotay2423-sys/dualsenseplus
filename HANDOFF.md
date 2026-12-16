# DualSensePlus+ — handoff

Paste this file (or `HANDOFF.md` in the repo) into the next chat. It is written to be the only context needed.

## Objective

C ELF payload for **PS5 firmware 13.60** that (a) takes a USB DualSense away from Sony's
driver through FreeBSD `ugen`, (b) reads identity/firmware/NVS lock state and, only through the
gated Phase 3B wizard, writes the controller's stick calibration, and (c) forwards live,
transformed input through a single persistent `/dev/hid` virtual pad.
Phase 0 is hardware-confirmed. Phases 1-3 (1000 Hz poll, LEDs, NVS status, adaptive triggers,
battery/mute, curve preview) are code-complete and build clean but have **not** run on
hardware yet.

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

## Paths

- Project: `C:\Users\gotay\Projects\DualSensePlus+` (git repo; Step 2 landed as `51e82d1`)
- SDK: `C:\Users\gotay\ps5-payload-sdk` (Windows-native port; `clang version 23.1.7`, target
  `x86_64-sie-ps5`; **no version metadata**, so any release-number claim is unverified)
- LLVM tools: `C:\ps5llvm\bin` (`llvm-readobj`, `llvm-nm`, `llvm-strip`, `llvm-strings`)
- make: `C:\Program Files (x86)\GnuWin32\bin\make.exe` (make 3.81, picks `sh.exe` as SHELL)
- Python 3.13.14; PS5 payload listener on TCP 9021; FTP on 2121; klog on 3232

## Build — the three traps

1. Call `$(SDK)/win/bin/clang.exe` **directly**. `prospero-clang.cmd` injects
   `--sysroot=C:\Program Files\LLVM\bin/../../`, the space splits it and the link dies with
   `cannot open Files\LLVM\bin/../../`.
2. Do **not** `include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk` (its `CC` is that wrapper).
   `Makefile` is standalone: `PS5_PAYLOAD_SDK ?= C:/Users/gotay/ps5-payload-sdk` with forward
   slashes, and `export PATH := $(PS5_PAYLOAD_SDK)/win;$(PATH)` so clang finds `prospero-lld`.
3. Never pass `crt1.o` (→ `duplicate symbol: __crt_syscall`).

```
make            # -> out/dualsenseplus.elf
make strip      # -> out/dualsenseplus.stripped.elf
make clean
python3 send_payload.py out/dualsenseplus.elf --follow
```

Current sizes: **340,472** (unstripped) / **197,968** (stripped). Shape: `SharedObject (0x3)`,
`EM_X86_64`, `Entry 0x0`, empty `.init_array` — matches a reference build of `samples/hello_world`.

Link line, for reference:
`-target x86_64-sie-ps5 -isysroot $S -isystem $S/target/include -L $S/target/lib
-fno-stack-protector -fno-plt -femulated-tls -lc -lkernel_web ... -O2 -g -Wall -Wextra
-Wno-unused-parameter -lSceLibcInternal -lSceNet`

## Files

| Path | Role |
| --- | --- |
| `src/main.c` | banner, single-instance guard, connect/disconnect state machine, neutral idle frames |
| `src/dsplus_log.c` | klog + stdout + `/data` log fan-out, per-line flush |
| `src/usb_ugen.c` | ugen scan, config-descriptor walk to the HID interface (class 0x03), driver query/detach/claim on that interface, interrupt endpoint open, `USB_DO_REQUEST` wrappers with `wIndex` = HID interface |
| `src/ds5_hid.c` | report 0x01 parse (sticks, buttons, battery), feature 0x20 GET, read-only NVS status query (`0x80`/`0x81`, `DSPLUS_ENABLE_NVS_STATUS`), feature trylock + handle poisoning, Output report `0x02` (lightbar, player LEDs, L2/R2 adaptive triggers); Phase 3B calibration block (`0x82`/`0x83` + the `0x80` unlock/lock pair, `DSPLUS_ENABLE_NVS_CAL`) |
| `src/profile.c` | four profile slots under `/data/dualsenseplus/profiles/`, defaults, clamped key=value load/save, active slug, per-trigger hardware mode (`l2/r2_trig_mode`, `_trig_start`, `_trig_strength`) |
| `src/transform.c` | both-stick drift baseline, per-stick deadzone/outer/centre + six curves, per-trigger deadzone and hair snap, 18-source remap table, L3+R3 profile cycle and masking |
| `src/vpad.c` | `/dev/hid` add/insert/del, single-registration guard |
| `src/webui.c` | one pthread HTTP/1.1 server on `0.0.0.0:8899`, snapshot mutex, `/api/state`, `/api/select`, `/api/save`, `/api/reset`, `/api/calibrate` |
| `include/webui.h` | telemetry struct, start/stop/publish/sync API, calibration op enum + take_cal/cal_done |
| `include/webui_html.h` | the whole UI (HTML/CSS/JS, 40.7 KB) compiled in as one string |
| `include/dsplus_config.h` | identity, paths, timings, `DSPLUS_LOG` macro |
| `send_payload.py` | TCP sender, `--follow` streams payload stdout until Ctrl+C |
| `README.md` | build/send/log docs, behaviour table, verification status |

## Phase 1A behaviour implemented

1. **Logging** — every `[DualSensePlus+]` line → klog, stdout (`setvbuf _IOLBF`),
   `/data/dualsenseplus/dsplus.log` (mkdir 0777, truncate per launch, flush per line).
2. **Profiles** — four `key=value` slots created on boot, `active_profile` remembers the
   last one; load clamps every value so a hand edit cannot wedge the engine.
3. **Cycle** — hold **L3 + R3 for 1 s** to advance the slot, persist it and log
   `profile=<slot> (<name>)`. Both clicks are masked from every frame during the hold so
   the gesture never reaches ShellUI or `DebugMenu : CEX`.
3. **Persistent vpad** — registered once before any controller exists, never destroyed on
   unplug; neutral centred frames every 50 ms while disconnected so the system never shows a
   second slot or re-asks "Who's using this controller?". Re-register only after 25
   consecutive failed inserts. Detach is *verified* via `USB_GET_IFACE_DRIVER` before/after,
   with a warning if a driver is still bound.
4. **Single instance** — pid in `/data/dualsenseplus/dsplus.pid`; a second copy SIGTERMs the
   old one, waits 2 s, then takes over or exits. Removed on clean shutdown.

## Phase 1B behaviour implemented (local web UI)

1. **Server** — `src/webui.c` creates one `pthread` running a hand-written HTTP/1.1
   server on `0.0.0.0:8899` (`SO_REUSEADDR`, 2 s `SO_RCVTIMEO`/`SO_SNDTIMEO`,
   `poll()` for 200 ms so a stop request is seen promptly, `Connection: close` per
   request, one connection at a time). A bind failure only logs and disables the UI.
2. **Isolation** — the USB -> transform -> `/dev/hid` loop never touches a socket.
   It calls `dsplus_webui_sync()` at the top of each pass and `dsplus_webui_publish()`
   after each frame; both take the shared `pthread_mutex_t`, copy a small struct and
   release it, so the input loop can wait at most microseconds. A stalled phone only
   blocks the server thread, and only for the 2 s socket timeout.
3. **Endpoints** — `GET /` (embedded page), `GET /api/state` (telemetry + all four
   profiles as one JSON document), `POST /api/select` (`slot=`), `POST /api/save`
   (`slot=` plus the exact `key=value` lines the `.cfg` files use), `POST /api/reset`
   (`slot=`). Save and reset reuse `profile.c`'s parser through
   `dsplus_profile_apply_text()`; there is no second config format and no JSON parser.
4. **UI** — one compiled-in document (`include/webui_html.h`), dark, mobile-first,
   sticky header with a Connected/Disconnected pill (model, firmware, VID:PID) and four
   tabs that follow hardware L3+R3 switches; two canvases polled every 120 ms with
   inner/outer deadzone rings, dim raw dot, bright transformed dot, drift coordinates,
   L2/R2 bars, Edge LB/RB/FnL/FnR state, battery percentage/state and a MUTE flag; a live
   response-curve graph per stick that follows the unsaved sliders; full tuning form per slot
   plus Apply & Save and Reset Slot with an inline toast.
5. **Threading rules** — `dsplus_profile_load()` has a `static` scratch buffer, so only
   the input thread ever calls it; the web thread loads all four slots once *before* it
   starts, and save/reset work on stack copies. `dsplus_webui_publish()` refuses to
   mirror the transform's profile or slot while a web-side change is still queued, so a
   save cannot be clobbered by the next frame.

`0x82`, NVS unlock and calibration writes exist only in the Phase 3B block: `POST
/api/calibrate` validates `op`, refuses a disconnected controller or any PID other than
`054C:0CE6` with 400, answers 409 while a step is in flight, and rejects `permanent=1`
without `confirm=YES`. The HTTP thread never touches the controller — it queues one op and
the input loop runs it, unlocks NVS only for a permanent Begin, and always re-locks after a
Finish even when the store failed. Otherwise the HTTP surface can only read and write
`/data/dualsenseplus` plus the in-memory profile.

## Phase 2 / 3A / 3B (code-complete, build clean)

1. **Phase 2 LEDs** — `ep3` Output report `0x02` on the same interrupt endpoint: lightbar RGB
   plus the player-LED mask, pushed once per slot/profile change and on connect (`poll()` at
   1000 Hz untouched).
2. **Phase 3A NVS status** — read-only `0x80`/`0x81` lock query once per connect, surfaced as
   `nvs:{valid,locked,raw}` in `/api/state` and as a badge in the UI. No write.
3. **Phase 3B calibration** — guided centre/range wizard in the UI driving `0x82`/`0x83`.
   Temporary mode writes RAM only (reverts on unplug); permanent mode unlocks NVS for the
   Begin/Finish step, stores, and always re-locks. Requires the UI acknowledgement *and*
   `confirm=YES`. Standard DualSense only (`054C:0CE6`); the Edge is refused. A successful
   store restarts the software drift baseline so the live canvases match the new centre.
   See "Still needs a live PS5" for what is not yet confirmed.
4. **Adaptive triggers (Step 2)** — per-profile L2/R2 hardware modes `OFF`, `HAIR_WALL`,
   `CLICK_STOP`, `RIGID` (`dsplus_trig_mode_t`), each with a stop zone `0..9` and force `1..8`.
   The effect travels in the *same* Output report `0x02` as the lightbar, so a slot change
   updates lights and both trigger blocks in one interrupt transfer. `OFF` writes the `0x05`
   "no effect" block, which deliberately clears whatever a game left behind.
5. **Battery and mute (Step 3)** — input report byte 53: low nibble = fuel level, high nibble
   = charge state (`0` discharging, `1` charging, `2` full, anything else "unknown"). Surfaced
   as `battery:{pct,state}` plus `mute` in `/api/state` and in the UI header line
   (`Batt 82%`, `Batt 82% (Chg)`, `Batt 100% (Full)`, `Batt ?`, plus ` / MUTE`).
6. **Curve preview (Step 3)** — a canvas under each stick's curve controls redraws instantly
   from the *unsaved form values*: deadzone band, outer-clamp band, dashed linear reference,
   the composite transfer curve, and a live dot showing where the thumb currently sits on it.
   The JS evaluator mirrors `apply_curve()` in `src/transform.c` (same six shapes, same +/-5
   QUICK/PRECISE blend), so what the graph shows is what the engine will output.

## Verified constants (hard-won — do not re-derive)

- `/dev/hid`: `HID_ADD_DEVICE 0xC018482A`, `HID_INSERT_DATA 0x8018482C`,
  `HID_DEL_DEVICE 0x80104850`; cmds `ADD 3`, `DEL 5`.
- vdev descriptor 168 B: proto off `0x00` = 3, user off `0x1C`, class off `0x20` = 1; user `1`.
- vpad report `0xA0` packed: buttons `0x0C`, sticks `0x10`–`0x13`, l2 `0x14`, r2 `0x15`,
  active `0x17`, floats `0x78`.
- DS5 input report `0x01` = 64 B: lx1 ly2 rx3 ry4 l2 5 r2 6 seq 7 buttons[0..3] 8..11, hat low
  nibble, square b4/cross b5/circle b6/triangle b7, PS b0/touchpad b1/**mute b2**, Edge FN b4/b5.
  **Byte 53 = battery:** low nibble 0..10 fuel level, high nibble 0 discharging / 1 charging /
  2 full (anything else = unknown). Percentage is `level*10+5`, capped at 100.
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

- Does keeping the pad registered + neutral frames really stop the controller picker returning?
- The six curves are integer approximations of the Edge's response shapes, not firmware tables:
  confirm each reads sensibly on hardware before trusting `curve_adj` trims.
- Payloads may all share one pid inside the payload host → pid guard reports that it cannot
  distinguish instances instead of guessing.
- `USB_DO_REQUEST` on a claimed HID interface; SET_REPORT carrying the report-id byte
  (`80 03 03` with id in `wValue` — if rejected, send `03 03`, 2-byte length); no BT `0x53` CRC
  over USB; `0x81` latency vs the 40 ms settle; vpad `active`/`orient_w` acceptance; stick Y
  direction (`src/transform.c`, tune_stick) if inverted; Edge paddles/FN remap sources stay
  at `none` until a report is confirmed to carry them.
- Web UI: confirm `socket`/`bind`/`accept`/`poll`/`pthread_create` really are serviced by
  `libkernel_web.so` on 13.60 (they are `U` in the ELF and came only from that stub), that the
  payload host's network namespace is reachable on 8899 from a phone, and that a browser
  disconnect never disturbs the input loop.
- Calibration (Phase 3B): the `0x82`/`0x83` payload layout and the `rsp[3]` state byte are the
  diagnostic shape, not a Sony-documented one — read the `cal 0x82 cmd=.. rsp=..` log line for
  every step. Confirm the `{80 03 02 65 32 40 0C}` unlock is accepted on 13.60, that a
  temporary centre-only run visibly moves the resting dot afterwards, and that Finish always
  leaves the badge at LOCKED.
- Adaptive triggers: the `0x21`/`0x25` block layouts are the community-verified shape, not
  Sony-documented. The `output 0x02: ... L2=MODE(start,strength) R2=...` log line prints what
  was sent; confirm on hardware that `HAIR_WALL`/`CLICK_STOP`/`RIGID` feel distinct, that
  `OFF` really releases a game's effect, and that a slot switch does not need a re-plug.
- Battery: byte 53 as specified gives a plausible percentage on a charged and a low pack;
  if it reads a constant `Batt ?`, this offset is the first thing to re-check. Mute is read
  from button byte 2 bit 2 and should follow the physical mute button.

## Known quirks (benign, investigated)

- `llvm-readobj` warns `invalid PT_DYNAMIC size`. A 20-line `printf`+`mkdir` payload built with
  the same flags warns identically → Prospero link layout, not this code.
- `sceKernelDebugOutText` is exported by `libkernel*.so` but declared in **no** header; not used
  (would require inventing a prototype). klog + log file cover it.
- Em dashes were normalized to ASCII in `.c`/`.h` to keep sources pure ASCII.
- `target/lib/*.so` are NID alias stubs (all symbols at one address) — good for existence checks
  via `llvm-nm --defined-only`, useless for addresses.

## Where to start next

1. Flash `out/dualsenseplus.elf` with `send_payload.py --follow`, confirm the new banner and the
   `feature 0x20/0x80/0x81` return codes.
2. Open `http://<payload-host>:8899/`, run a **temporary** centre calibration first (Start
   Center, Sample Center with hands off, Finish Center) and read the `cal 0x82 ...` log lines;
   only then try a permanent run, and confirm the badge returns to NVS LOCKED.
2. Pull `/data/dualsenseplus/dsplus.log` over FTP to confirm the mirror works.
3. Unplug/replug and watch for "no new slot registered" and the picker staying away.
4. Hold L3 + R3 for 1 s: confirm `profile=1 (FPS Crisp)` and that Cross/Circle stay untouched
   until slot 3, which swaps them; verify the clicks never reach ShellUI or `DebugMenu : CEX`.
5. Edit `profile_1.cfg` (e.g. `rs_curve=STEADY`), replug, confirm the log shows the new value.
6. Send the ELF twice and confirm the pid guard takes over instead of creating a second pad.
7. Step 2 check: switch to slot 1 (`FPS Crisp`, L2 `HAIR_WALL` / R2 `CLICK_STOP`), feel both
   triggers, then set a trigger to `OFF` in the UI and confirm the game's own effect returns.
   Every push logs `output 0x02: rc=0 ... L2=... R2=...`.
8. Step 3 check: watch the header show `Batt <n>%` (and `(Chg)` with the cable in), press mute
   and see ` / MUTE` appear; drag deadzone/curve sliders and confirm the graph under the stick
   redraws before saving.
