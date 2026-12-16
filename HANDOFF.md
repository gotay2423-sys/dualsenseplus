# DualSensePlus+ — handoff

Paste this file (or `HANDOFF.md` in the repo) into the next chat. It is written to be the only context needed.

## Objective

C ELF payload for **PS5 firmware 13.60** that (a) takes a USB DualSense away from Sony's
driver through FreeBSD `ugen`, (b) reads identity/firmware/read-only NVS lock state, and
(c) forwards live, transformed input through a single persistent `/dev/hid` virtual pad.
Phase 0 is hardware-confirmed. Phase 0.5 (four fixes) is code-complete and builds clean
but has **not** run on hardware yet.

## Hard rules (do not vary)

- Display/log name `DualSensePlus+`, log prefix `[DualSensePlus+]`, repo slug `dualsenseplus`,
  binary `out/dualsenseplus.elf`, data dir `/data/dualsenseplus/`, C prefix `DSPLUS_`.
- **Guardrails:** zero NVS unlock code, zero `0x82` calibration write, zero game hooks, zero
  `libScePad` patching. `0x82` appears only in one comment. Re-confirm after every build.
- **Never guess** ioctl numbers, struct layouts, or SDK symbol signatures. Verify in
  `C:\Users\gotay\ps5-payload-sdk\target\include` or a reference repo first; flag unverified fields.

## Paths

- Project: `C:\Users\gotay\Projects\DualSensePlus+` (not a git repo)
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

Current sizes: **255,648** (unstripped) / **148,816** (stripped). Shape: `SharedObject (0x3)`,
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
| `src/ds5_hid.c` | report 0x01 parse, feature 0x20 GET (0x80/0x81 query compiled out by `DSPLUS_ENABLE_NVS_STATUS 0`), feature trylock + handle poisoning |
| `src/profile.c` | four profile slots under `/data/dualsenseplus/profiles/`, defaults, clamped key=value load/save, active slug |
| `src/transform.c` | both-stick drift baseline, per-stick deadzone/outer/centre + six curves, per-trigger deadzone and hair snap, 18-source remap table, L3+R3 profile cycle and masking |
| `src/vpad.c` | `/dev/hid` add/insert/del, single-registration guard |
| `src/webui.c` | one pthread HTTP/1.1 server on `0.0.0.0:8899`, snapshot mutex, `/api/state`, `/api/select`, `/api/save`, `/api/reset` |
| `include/webui.h` | telemetry struct, start/stop/publish/sync API |
| `include/webui_html.h` | the whole UI (HTML/CSS/JS, 20.5 KB) compiled in as one string |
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
   L2/R2 bars, Edge LB/RB/FnL/FnR state; full tuning form per slot plus Apply & Save and
   Reset Slot with an inline toast.
5. **Threading rules** — `dsplus_profile_load()` has a `static` scratch buffer, so only
   the input thread ever calls it; the web thread loads all four slots once *before* it
   starts, and save/reset work on stack copies. `dsplus_webui_publish()` refuses to
   mirror the transform's profile or slot while a web-side change is still queued, so a
   save cannot be clobbered by the next frame.

`0x82`, NVS writes and calibration writes remain absent: the HTTP surface can only
read and write `/data/dualsenseplus` plus the in-memory profile.

## Verified constants (hard-won — do not re-derive)

- `/dev/hid`: `HID_ADD_DEVICE 0xC018482A`, `HID_INSERT_DATA 0x8018482C`,
  `HID_DEL_DEVICE 0x80104850`; cmds `ADD 3`, `DEL 5`.
- vdev descriptor 168 B: proto off `0x00` = 3, user off `0x1C`, class off `0x20` = 1; user `1`.
- vpad report `0xA0` packed: buttons `0x0C`, sticks `0x10`–`0x13`, l2 `0x14`, r2 `0x15`,
  active `0x17`, floats `0x78`.
- DS5 input report `0x01` = 64 B: lx1 ly2 rx3 ry4 l2 5 r2 6 seq 7 buttons[0..3] 8..11, hat low
  nibble, square b4/cross b5/circle b6/triangle b7, PS b0/touchpad b1/**mute b2**, Edge FN b4/b5.
- Feature `0x20` (64 B): build_date @1 (11), build_time @12 (8), fw_type LE16 @20, sw_series
  LE16 @22, hw_version LE32 @24, fw_version LE32 @28, update_version LE16 @44.
- NVS: SET `0x80` with `{0x80,0x03,0x03}`, 40 ms settle, GET `0x81`; status word BE at offset 1;
  `0x03030201` locked / `0x03030200` unlocked.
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
2. Pull `/data/dualsenseplus/dsplus.log` over FTP to confirm the mirror works.
3. Unplug/replug and watch for "no new slot registered" and the picker staying away.
4. Hold L3 + R3 for 1 s: confirm `profile=1 (FPS Crisp)` and that Cross/Circle stay untouched
   until slot 3, which swaps them; verify the clicks never reach ShellUI or `DebugMenu : CEX`.
5. Edit `profile_1.cfg` (e.g. `rs_curve=STEADY`), replug, confirm the log shows the new value.
5. Send the ELF twice and confirm the pid guard takes over instead of creating a second pad.
