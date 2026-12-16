# DualSensePlus+

Phase 1A: profile and tuning engine for PS5 firmware 13.60, built with
[ps5-payload-dev/sdk](https://github.com/ps5-payload-dev/sdk).

What it proves, in one payload, with no game involvement:

1. a USB DualSense can be taken away from the PS5's own driver through the
   FreeBSD `ugen` nodes on `/dev/usb`, and the withdrawal is verified rather
   than assumed;
2. the controller's identity, firmware and **read-only** NVS lock state can be
   read and logged;
3. live input can be transformed in userspace and handed back to the system
   through a single, persistent `/dev/hid` virtual pad that games and the home
   screen see as a normal DualSense, including across cable pulls.

**Not in Phase 1A:** web UI, overlay, NVS writes, game hooks, `libScePad`
patching.

## Guardrails

There is no NVS unlock opcode and no calibration write anywhere in this tree.
The only lock-state traffic it knows is a read-only *query* — feature report
`0x80` with sub-command `3,3`, answered by feature report `0x81` — and that
query is compiled out of this build (`DSPLUS_ENABLE_NVS_STATUS 0`), so the
controller only receives GET_REPORT `0x20` for identity. `grep -r 0x82`
returns nothing, which is intentional.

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

Output: `out/dualsenseplus.elf`.

Optional smaller copy for sending:

```sh
make strip   # writes out/dualsenseplus.stripped.elf
```

## Send

The payload listener on TCP 9021 reads the raw ELF until the peer closes, so
there is no length prefix and no handshake:

```sh
python3 send_payload.py out/dualsenseplus.elf
python3 send_payload.py out/dualsenseplus.elf --follow
```

Defaults to `$PS5_HOST`, then `ps5`. Override with
`--host 192.168.1.50 --port 9021`.

`--follow` keeps the socket open after the upload and prints the payload's
own `[DualSensePlus+]` output live until Ctrl+C, which is the fastest way to
see a startup problem. Without it the socket is closed straight after the send
and you read the log another way.

## Logging

Every line is written to three places at once:

| Destination | How to read it |
| --- | --- |
| kernel log (`klog_puts`) | `nc <ps5> 3232`, or the exploit host's log viewer |
| stdout | `send_payload.py --follow` |
| `/data/dualsenseplus/dsplus.log` | FTP on port **2121**, or any file browser |

`setvbuf(stdout, NULL, _IOLBF, 0)` keeps stdout line buffered, so a listener
that watches the socket sees each line as it happens. The file is truncated at
every launch and flushed per line, so it always describes the currently running
instance and can be pulled while the payload is still up. If `/data` cannot be
written the payload keeps running on klog and stdout alone.

`/data/dualsenseplus/dsplus.pid` holds the running pid. Sending the ELF a
second time makes the new copy ask the old one to stop (SIGTERM, 2 s wait)
before it claims anything; if the old copy will not stop, the new one exits
instead of competing for the controller.

`sceKernelDebugOutText` is exported by `libkernel*.so` but declared in no SDK
header, so it is deliberately **not** used: adding it would mean inventing a
prototype. klog plus the log file cover the same ground.

Then watch the kernel log for the banner (e.g. `nc <ps5> 3232`, or the log
viewer in your exploit host).

## Expected startup log

```
[DualSensePlus+] === DualSensePlus+ ===
[DualSensePlus+] phase 1a: profiles + per-stick/trigger tuning + vpad bridge
[DualSensePlus+] data dir /data/dualsenseplus/ (log /data/dualsenseplus/dsplus.log)
[DualSensePlus+] instance pid 104 recorded in /data/dualsenseplus/dsplus.pid
[DualSensePlus+] profiles: created /data/dualsenseplus/profiles/profile_0.cfg (Default)
[DualSensePlus+] profile=0 (Default)
[DualSensePlus+]   LS dz 5% outer 0% LINEAR trim 0 rest fixed, RS dz 5% outer 0% LINEAR trim 0 rest fixed
[DualSensePlus+]   L2 dz 0% hair 100%, R2 dz 0% hair 100%
[DualSensePlus+] webui listening on http://0.0.0.0:8899
[DualSensePlus+] drift sample 500 ms, idle frames every 50 ms
[DualSensePlus+] profile cycle combo: hold L3 + R3 for 1000 ms (masked from pad output)
[DualSensePlus+] HID_ADD_DEVICE ok: add #1 handle=0 user=1 proto=3 class=1 desc=168 bytes
[DualSensePlus+] virtual pad is persistent: it survives USB unplug and reconnect
[DualSensePlus+] waiting for a USB DualSense (VID 054C)...
[DualSensePlus+] usb 1.3: config 1 descriptor 184 bytes, 4 interfaces
[DualSensePlus+] usb 1.3: HID interface 3, Interrupt IN 0x84 (ep4), Interrupt OUT 0x03 (ep3)
[DualSensePlus+] usb 1.3: driver before detach iface 3 = "uhid"
[DualSensePlus+] usb 1.3: IFACE_DRIVER_DETACH iface 3 ok
[DualSensePlus+] usb 1.3: driver after detach iface 3 = (none)
[DualSensePlus+] usb 1.3: claimed HID interface 3, IN ep4, OUT ep3
[DualSensePlus+] -----------------------------------------------
[DualSensePlus+] DualSensePlus+ phase 1a online
[DualSensePlus+] ugen     /dev/usb/1.3.0 (HID iface 3, IN ep4, OUT ep3)
[DualSensePlus+] VID:PID  054C:0CE6
[DualSensePlus+] model    DualSense
[DualSensePlus+] feature 0x20 GET_REPORT: rc=64 errno=0 id=0x20
[DualSensePlus+] firmware 03.04.0000 build May 12 2022 11:30 hw 0x00030100 update 0x0102
[DualSensePlus+] NVS      status query disabled in this build (no SET_REPORT)
[DualSensePlus+] guardrail NVS writes disabled, no unlock code present
[DualSensePlus+] -----------------------------------------------
[DualSensePlus+] sampling resting drift for 500 ms
[DualSensePlus+] virtual pad reused, no new slot registered
[DualSensePlus+] drift baseline LS=(128,129) from 118 samples, RS=(128,128) from 118
[DualSensePlus+] piping input through the virtual pad
```

Field values will differ per unit; the shape is what matters. The descriptor
lines record the matched HID interface and its interrupt endpoints, and the
detach lines quote the driver that was bound before and after. The control
transfer line carries the exact `USB_DO_REQUEST` return value and `errno` for
report `0x20`, so a unit that misbehaves can be diagnosed from the log alone.
Set `DSPLUS_ENABLE_NVS_STATUS` back to 1 to add the `0x80`/`0x81` lock-status
lines.

## Behaviour

| Situation | What happens |
| --- | --- |
| Controller connected | HID interface 3 located in the config descriptor, Sony's HID driver detached and verified gone, that interface claimed, banner logged, 500 ms drift sampled on both sticks |
| Stick inside its profile deadzone | reported dead centre, rescaled to full travel beyond it |
| L3 + R3 held 1 s | advances to the next profile slot, persists it, logs `profile=<slot> (<name>)`; both clicks masked while held |
| Cable pulled | pad stays registered and reports neutral frames every 50 ms; no new slot, no controller picker |
| Controller replugged | input resumes on the existing pad; the log records that no slot was added |
| Payload sent twice | the older instance is asked to stop first, then the new one takes over |
| Browser opens port 8899 | embedded page served; live telemetry every 120 ms, any slot retuned and saved from the phone |
| Browser stalls mid-request | that one connection is dropped after the 2 s socket timeout; the input loop never waits on the network |
| Port 8899 already bound | the failure is logged once and the payload keeps running with file-only tuning |
| SIGTERM / SIGINT | pad deleted, ugen descriptors closed, pid file removed |
| Feature transfer hangs | 1000 ms budget, handle poisoned until the next reconnect |

L3 + R3 also opens `DebugMenu : CEX` when nxHENPS5 is loaded, so both clicks
are masked out of every frame for the whole hold: the gesture never leaves the
payload. The same mask applies if a profile remaps another button onto L3 or
R3 while the combo is down.

## Profiles

Four slots live in `/data/dualsenseplus/profiles/profile_0.cfg` ..
`profile_3.cfg`; `active_profile` holds the last active slot. Missing files are
created with defaults on boot:

| Slot | Name | Tuning |
| --- | --- | --- |
| 0 | Default | 5% inner deadzone both sticks, LINEAR, no trigger snap |
| 1 | FPS Crisp | LS 6% / RS 5% inner, QUICK curve on RS, L2/R2 snap at 20% |
| 2 | Anti-Drift | 14% inner both sticks, PRECISE curve, captured resting drift as centre |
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
| `l2_deadzone`, `r2_deadzone` | 0..50 percent |
| `l2_hair`, `r2_hair` | 5..100 percent, snaps the analog value to 255 |
| `remap_<source>` | a standard button name, or `none` |

Remap sources are `cross circle square triangle l1 r1 l2 r2 l3 r3 create
options ps touch edge_lb edge_rb edge_fn_l edge_fn_r`; destinations are the
fourteen standard buttons. Values outside a range are clamped, so a bad hand
edit cannot wedge the engine.

## Local web UI

The payload serves its own page on **http://<ps5-ip>:8899** - no web root, no
external asset, no CDN: the whole dark, mobile-first UI is compiled into the ELF.
Open it from a phone on the same network while the payload runs.

| Endpoint | Body | What it does |
| --- | --- | --- |
| `GET /` | - | the UI itself |
| `GET /api/state` | - | live telemetry + all four slots as one JSON document |
| `POST /api/select` | `slot=0..3` | switch the active slot, persist `active_profile` |
| `POST /api/save` | `slot=` plus `key=value` lines | apply and write that slot's `.cfg` |
| `POST /api/reset` | `slot=0..3` | rewrite that slot with its built-in defaults |

The page polls `/api/state` every 120 ms and shows both sticks on canvases
(inner/outer deadzone rings, dim raw dot, bright transformed dot, drift
coordinates), L2/R2 bars, Edge LB/RB/FnL/FnR state, and the four slots as tabs that
follow hardware L3 + R3 switches. Every tuning key from the table above is editable
there, with **Apply & Save** and **Reset Slot**.

The server is a single thread with 2 s socket timeouts and a short mutex around a
small snapshot, so no browser can slow the USB read -> transform -> `/dev/hid` loop.
It is best-effort: if the port cannot be bound the payload logs it and keeps running
with file-only tuning.

## Layout

```
Makefile
include/dsplus_config.h   identity, timings, log macro
include/usb_ugen.h        ugen scan / claim / control transfers
include/ds5_hid.h         DualSense report parsing, read-only feature reports
include/profile.h         profile slots, defaults, key=value storage
include/transform.h       drift baseline, per-stick/trigger tuning, remap, cycle
include/webui.h           local web UI: telemetry snapshot, start/stop/sync
include/webui_html.h      the embedded page, one compiled-in string
include/vpad.h            /dev/hid virtual pad
src/*.c                   implementations
src/dsplus_log.c          klog + stdout + /data log fan-out
src/webui.c               one-thread HTTP/1.1 server on port 8899
send_payload.py           TCP sender for port 9021, with --follow
```

## Verification status

**Confirmed on hardware (PS5 13.60, phase 0 build)**

- USB DualSense taken off the system driver through ugen, with the interrupt
  endpoint opened and a `/dev/hid` virtual pad registered by the payload.
- No panic, no watchdog reset, stable for the length of the test session.

**Verified against sources before writing a line of C**

- `/dev/hid` ioctl numbers, the 168-byte device descriptor offsets, the
  0xA0-byte report layout and the request structs: identical in
  `BallerIsLeet/AnyController` and `FGG-XSense`.
- ugen scan/detach/claim/endpoint-probe order: `AnyController/src/transport/usb.c`.
- `USB_GET_IFACE_DRIVER`, `USB_IFACE_DRIVER_DETACH` and `USB_CLAIM_INTERFACE`
  ioctl numbers and `struct usb_gen_descriptor` layout: SDK
  `target/include/dev/usb/usb_ioctl.h`.
- DualSense USB input report 0x01 (64 bytes), the button bits (including mic
  mute at `buttons[2] & 0x04`) and feature report 0x20 offsets: Linux
  `hid-playstation.c` and `dualsensectl`.
- NVS lock word `0x03030201` / `0x03030200`: diagnostic tooling that was
  exercised against hardware.

**Needs a live PS5 to confirm (phase 1a)**

- That keeping the pad registered and submitting neutral frames during a cable
  pull really stops the "who's using this controller?" picker from returning.
- That L3 + R3 reaches the payload but not `DebugMenu : CEX`: the mask covers
  the virtual pad path only, so a system hook that reads the physical pad
  directly would still see the press.
- The curve set on real hardware: the six curves are integer approximations of
  the Edge's response shapes, not dumped firmware tables.
- The pid guard: payloads on 13.60 may all report the same pid, in which case
  the pid file cannot tell two copies apart and the log says so explicitly.
- Feature reports over USB without the Bluetooth `0x53` CRC trailer. The CRC is
  a Bluetooth-only requirement, and USB tooling omits it.
- Whether the SET_REPORT data stage should still carry the report id byte.
  This payload sends `80 03 03` with report id `0x80` in `wValue`, matching what
  Linux's `usbhid` puts on the wire for a `HIDIOCSFEATURE` buffer whose first
  byte is the id, and what the hardware-tested browser tooling sends. If the
  controller rejects it, drop the leading `0x80` and send `03 03` with a
  two-byte length; nothing else changes.
- Whether the DualSense answers report `0x81` immediately after `0x80`, or
  needs a longer settle than 40 ms.
- Pad report `active` byte and `orient_w` values being accepted by the
  firmware's virtual pad path at 13.60.
- Stick Y direction passing straight through: Sony's own reports use 0 = up,
  255 = down, which is what the virtual pad expects, so no inversion is
  applied. If up and down come out swapped in a game, this is the one line to
  change.

**Toolchain notes**

- `llvm-readobj` warns `invalid PT_DYNAMIC size` on this ELF. A twenty-line
  payload that only calls `printf` and `mkdir`, built with the same SDK flags,
  warns identically, so it comes from the Prospero link layout, not from this
  code. The loader uses the `DT_*` entries and `SHT_DYNAMIC`.
- `sceKernelDebugOutText` exists in `libkernel.so`, `libkernel_web.so` and
  `libkernel_sys.so` but in no SDK header, so it is not called.
- These payloads share one pid inside the payload host, which is why the pid
  guard reports when it cannot distinguish instances instead of guessing.
