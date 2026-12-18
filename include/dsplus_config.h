/*
 * DualSensePlus+ - shared configuration and identity.
 *
 * Phase 1A: profiles, per-stick/trigger tuning and button remap. The one
 * exception to the read-only rule is Phase 3B's guided stick calibration,
 * compiled behind DSPLUS_ENABLE_NVS_CAL: report 0x82/0x83 and the 0x80
 * unlock/lock pair exist only there, are gated per request, and need an
 * explicit acknowledgement before anything permanently touches NVS.
 */

#ifndef DSPLUS_CONFIG_H
#define DSPLUS_CONFIG_H

#ifndef _WIN32
#include <ps5/klog.h>
#else
#define klog_puts(s) ((void)(s))
#endif

#include "dsplus_platform.h"

/* ---- Identity (do not vary: the log prefix is how the PS5 side is grepped) */

#define DSPLUS_NAME         "DualSensePlus+"
#define DSPLUS_VERSION      "1.8.0"
#define DSPLUS_LOG_PREFIX   "[DualSensePlus+]"
#define DSPLUS_SLUG         "dualsenseplus"
#define DSPLUS_BINARY       "out/dualsenseplus.elf"
#define DSPLUS_DATA_DIR     "/data/dualsenseplus"
#define DSPLUS_LOG_PATH     DSPLUS_DATA_DIR "/dsplus.log"
#define DSPLUS_PID_PATH     DSPLUS_DATA_DIR "/dsplus.pid"

/* Global UI preferences (today only "toasts_enabled"), kept apart from the
 * per-slot profile files so a profile export never carries them. */
#define DSPLUS_SETTINGS_PATH DSPLUS_DATA_DIR "/settings.cfg"

/* Optional P1 user-binding override: one user id, hex (0x...) or decimal.
 * Written by hand over FTP when SceUserService cannot name the right account
 * (for example on a console where nobody is logged in yet). */
#define DSPLUS_BIND_PATH     DSPLUS_DATA_DIR "/bind_user"

/* ---- Controller identity */

#define DSPLUS_VID                  0x054C
#define DSPLUS_PID_DUALSENSE        0x0CE6
#define DSPLUS_PID_DUALSENSE_EDGE   0x0DF2

/* Two USB controllers at once: pad 0 is player 1 (the persistent pad), pad 1
 * is player 2 and only exists while a second controller is attached. */
#define DSPLUS_MAX_PADS             2

/* USB DualSense input report 0x01 is 64 bytes including the report ID.
 * The kernel HID descriptor declares exactly this length, so every buffer
 * that crosses the boundary is this size and zero padded. */
#define DSPLUS_DS5_REPORT_LEN       64
#define DSPLUS_DS5_REPORT_ID_INPUT  0x01

/* ---- Timing */

#define DSPLUS_FRAME_MS             4     /* yield after a short/invalid report */
#define DSPLUS_INPUT_POLL_MS        10    /* poll() timeout on the IN endpoint  */
#define DSPLUS_SCAN_INTERVAL_MS     100   /* USB rescan while a pad is unplugged */

/* While no controller is attached the virtual pad keeps reporting neutral
 * frames at this cadence, so the slot never goes silent and the system never
 * decides the pad vanished. */
#define DSPLUS_IDLE_SUBMIT_MS       50

/* Resting drift baseline is sampled this long after connect. */
#define DSPLUS_DRIFT_SAMPLE_MS      500

/* Profile cycle combo: hold both thumbstick clicks for
 * DSPLUS_PROFILE_HOLD_MS to advance to the next profile slot. Both clicks are
 * masked out of the emitted pad frame while held, so the gesture never
 * reaches ShellUI or nxHENPS5's DebugMenu : CEX shortcut. */
#define DSPLUS_PROFILE_COMBO_NAME   "L3 + R3"
#define DSPLUS_PROFILE_HOLD_MS      1000

/* v1.7 Hardware Test Lock: hold CREATE + OPTIONS for 800 ms to mute virtual
 * pad output while keeping live telemetry/circularity active; auto-unlocks
 * after 15 s of controller inactivity. */
#define DSPLUS_TEST_LOCK_HOLD_MS    800
#define DSPLUS_TEST_LOCK_IDLE_MS    15000

/* Feature report transactions are abandoned after this long; the device
 * handle is then poisoned until the next reconnect. */
#define DSPLUS_FEATURE_TIMEOUT_MS   1000

/* NVS lock-status query (HID SET_REPORT 0x80 {03 03}, then GET_REPORT 0x81).
 *
 * 1 issues the read-only lock-state query once per connect, which is what
 * feeds the nvs block of /api/state; 0 keeps every SET_REPORT out of the
 * build, leaving only the read-only GET_REPORT 0x20 identity read. */
#define DSPLUS_ENABLE_NVS_STATUS    1

/* Phase 3B hardware stick calibration (report 0x82 / 0x83, and the 0x80
 * unlock/lock pair) behind the /api/calibrate endpoint.
 *
 * 1 compiles the guided calibration path: it is reachable only from the web
 * UI, only for a standard DualSense (054C:0CE6), and every permanent write
 * needs both an explicit UI acknowledgement and confirm=YES on the wire.
 * 0 compiles the whole path out again: the helpers return -1 with an
 * explanation and no 0x82 or unlock SET_REPORT exists in the image. */
#define DSPLUS_ENABLE_NVS_CAL       1

/* Consecutive failed virtual pad submits before the pad is torn down and
 * registered again. One-off failures are ignored so a live pad is never
 * replaced needlessly. */
#define DSPLUS_VPAD_MAX_FAILURES    25

/* ---- Logging
 *
 * Every line goes to three places at once: the PS5 kernel log (klog), stdout
 * (line buffered, so a payload listener that keeps reading the socket streams
 * it live), and /data/dualsenseplus/dsplus.log for retrieval over FTP.
 */
#define DSPLUS_LOG_TAIL_MAX_LINES 20
#define DSPLUS_LOG_TAIL_LINE_CAP  220

void dsplus_log_open(void);
void dsplus_log_close(void);
void dsplus_log_emit(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
size_t dsplus_log_tail(char out[][DSPLUS_LOG_TAIL_LINE_CAP], size_t max_lines);

#define DSPLUS_LOG(fmt, ...) dsplus_log_emit(fmt, ##__VA_ARGS__)

#endif /* DSPLUS_CONFIG_H */
