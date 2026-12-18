/*
 * DualSensePlus+ - Phase 1B local web UI.
 *
 * One dedicated thread serves a small HTTP/1.1 API on 0.0.0.0:8899 so a phone
 * or laptop on the same network can watch live telemetry and retune the four
 * profile slots without touching FTP. Everything is plain POSIX sockets and
 * pthreads from libkernel_web: no third-party server, no CDN, no external
 * asset of any kind (the whole UI is a single embedded HTML document).
 *
 * Threading model, which is the whole point of this module:
 *
 *   input loop (two pads: USB -> transform -> /dev/hid)
 *        |  dsplus_webui_publish_pad()  copy a small snapshot in, microseconds
 *        |  dsplus_webui_sync_pad()     apply a queued slot/profile change
 *        v
 *   shared state, one pthread_mutex_t
 *        ^
 *        |  dsplus_webui_* handlers  copy out, then answer on the socket
 *   server thread (blocking recv/send, 2 s socket timeouts)
 *
 * The input loop never performs network I/O and never waits for a browser: a
 * stalled client only ever blocks the server thread, which gives up after the
 * socket timeout and drops the connection.
 *
 * GUARDRAIL: this module reads and writes /data/dualsenseplus user data plus
 * the in-memory profile. The only controller traffic it can cause is Phase 3B
 * hardware calibration: a request is validated here, queued, and executed by
 * the input loop through the gated helpers in ds5_hid.c. Nothing is sent to
 * the controller from this thread, and no calibration request exists unless
 * DSPLUS_ENABLE_NVS_CAL is 1.
 */

#ifndef DSPLUS_WEBUI_H
#define DSPLUS_WEBUI_H

#include <stdbool.h>
#include <stdint.h>

#include "dsplus_config.h"
#include "ds5_hid.h"
#include "profile.h"
#include "transform.h"

#define DSPLUS_WEBUI_PORT        8899
#define DSPLUS_WEBUI_TIMEOUT_SEC 2

/* v1.3 instrument-grade circularity: 72 sectors of 5 degrees, sampled by the
 * input loop on every parsed frame so the sweep sees the real hardware rate
 * instead of whatever the browser managed to poll. Each bin holds the furthest
 * radius that sector has seen, in thousandths of the unit radius, capped at
 * DSPLUS_CIRC_MAX_R (1420 = 1.42 radius, the overshoot ring). */
#define DSPLUS_CIRC_SECTORS 72
#define DSPLUS_CIRC_MAX_R   1420

/* Phase 3B: one guided hardware calibration request, queued by the HTTP side
 * and executed by the input loop. The order matters: the UI drives the wizard
 * as a sequence of these, never as one blocking call. */
typedef enum {
    DSPLUS_CAL_OP_NONE = 0,
    DSPLUS_CAL_OP_CENTER_BEGIN,
    DSPLUS_CAL_OP_CENTER_SAMPLE,
    DSPLUS_CAL_OP_CENTER_FINISH,
    DSPLUS_CAL_OP_RANGE_BEGIN,
    DSPLUS_CAL_OP_RANGE_FINISH,
    DSPLUS_CAL_OP_NVS_LOCK,
    DSPLUS_CAL_OP_NVS_REFRESH
} dsplus_cal_op_t;

/* One snapshot of one pad, filled by the input loop on every parsed HID packet
 * and copied whole under the shared lock. */
typedef struct {
    bool     connected;
    uint16_t vid;
    uint16_t pid;
    char     model[24];
    char     firmware[24];

    bool     drift_ready;
    int      drift_lx, drift_ly, drift_rx, drift_ry;

    uint8_t  raw_lx, raw_ly, raw_rx, raw_ry;
    uint8_t  out_lx, out_ly, out_rx, out_ry;

    uint8_t  raw_l2, raw_r2;
    uint8_t  out_l2, out_r2;

    uint32_t raw_buttons;
    uint32_t out_buttons;

    bool     edge_lb, edge_rb, edge_fn_l, edge_fn_r;

    /* Battery and mute come straight from the input report; they are only
     * meaningful while connected. state 3 / pct 0 means "no reading". */
    uint8_t  battery_pct;
    uint8_t  battery_state;
    bool     mute;

    /* Read-only NVS lock state, filled once per connect from feature
     * 0x80/0x81. valid=false means the query was disabled or failed. */
    bool     nvs_valid;
    bool     nvs_locked;
    uint32_t nvs_raw;

    /* Which PS5 user this pad's /dev/hid device is registered under, and the
     * kernel handle it got back. handle is -1 while the pad is not registered,
     * so the UI can tell "bound but gone" from "bound and live". */
    uint32_t vpad_user;
    int32_t  vpad_handle;

    /* v1.2 passthrough as the browser shows it. The touch block is compact:
     * count plus the two packed contacts, so the mini pad can draw a dot for
     * each finger without shipping the whole report. Motion is already in
     * rad/s and g, the same numbers the virtual pad receives. */
    uint8_t  touch_count;
    uint16_t touch_x[2];
    uint16_t touch_y[2];
    float    gyro[3];
    float    accel[3];

    /* Phase 3B hardware calibration status. cal_busy is true from the moment
     * the input loop picks a request up until dsplus_webui_cal_done(). */
    bool     cal_busy;
    bool     cal_ok;
    char     cal_stage[24];     /* "idle", "center", "range", "nvs"          */
    char     cal_msg[96];

    uint64_t frames;
    uint16_t poll_hz;

    /* v1.7 per-pad hardware Test Lock: when true, the virtual pad receives
     * neutral frames while full live telemetry keeps streaming to the UI. */
    bool     test_lock;
    uint32_t test_lock_rem_ms;
} dsplus_telemetry_t;

/* Optional pre-start config (port and bind address). Defaults: 8899, LAN on
 * PS5, localhost on Windows unless --lan is passed. */
void dsplus_webui_configure(uint16_t port, bool bind_lan);

/* Set the active virtual-pad mode label ("ps5_hid", "vigem_x360", "workbench")
 * exposed in /api/state and /api/live. */
void dsplus_webui_set_vpad_mode(const char *mode);

/* Create the shared state, load all four slots and start the server thread.
 * Returns 0 when the thread was created; a bind failure is reported from the
 * thread and only disables the UI, it never stops the input loop. */
int  dsplus_webui_start(void);

/* Signal the thread, close the listening socket and join. Safe to call when
 * the UI never started. */
void dsplus_webui_stop(void);

/* True once POST /api/shutdown has been answered. The input loop watches this
 * so a redeploy can stop the running payload from a browser or from the
 * uploader itself, through the same clean exit path as SIGTERM. */
bool dsplus_webui_shutdown_requested(void);

/* True while the listening socket is bound. A second copy asks the instance
 * holding port 8899 to exit before it claims USB or /dev/hid; a failed bind
 * (EADDRINUSE on another copy, or a port clash) is visible here. */
bool dsplus_webui_is_listening(void);

/* Copy one pad's telemetry snapshot in and mirror its transform's live profile
 * for its slot. Called from the input loop; holds the lock for a few
 * microseconds and never blocks on I/O. pad is 0..DSPLUS_MAX_PADS-1. */
void dsplus_webui_publish_pad(int pad, const dsplus_transform_t *t,
                              const dsplus_telemetry_t *tel);

/* Bump the monotonic state revision. The input loop calls it when a controller
 * connects, disconnects or changes a state field that GET /api/live does not
 * carry (model, firmware, NVS status); everything the HTTP side mutates bumps
 * it internally. /api/live clients re-read /api/state when rev moves. */
void dsplus_webui_bump_rev(void);

/* Apply anything the HTTP side queued for one pad: a slot switch or an edited
 * profile. Called from the input loop before the next transform pass. */
void dsplus_webui_sync_pad(int pad, dsplus_transform_t *t);

/* Atomically pop one queued calibration request for the input loop. Returns
 * the pad (0..DSPLUS_MAX_PADS-1) it was queued for, or -1 when nothing is
 * pending; on success cal_busy is already set for that pad, so a second POST
 * gets 409 instead of racing the first one. */
int dsplus_webui_take_cal(dsplus_cal_op_t *op_out, bool *permanent_out);

/* Publish the outcome of the request taken above on `pad`: clears its
 * cal_busy, stores the stage and message, and refreshes its NVS block when a
 * status read happened. Called from the input loop only. */
void dsplus_webui_cal_done(int pad, bool ok, const char *stage, const char *msg,
                           const dsplus_nvs_status_t *nvs_opt);

/* Atomically pop the pads queued by POST /api/rebind and return them as a bit
 * mask (bit 0 = P1, bit 1 = P2); 0 when nothing is pending. The input loop
 * owns the /dev/hid devices, so the HTTP thread only ever sets the bits and
 * this call is the hand-off. */
uint32_t dsplus_webui_take_rebind_mask(void);

/* ---- v1.4 live output queue ---------------------------------------------
 *
 * POST /api/rumble and POST /api/preview only ever fill these in; the input
 * loop pops them between two transform passes and does the USB write, exactly
 * like the calibration hand-off. Neither endpoint touches a profile file: a
 * preview is a look on the controller, not a save.
 */

/* One in-RAM preview of the lightbar and both adaptive triggers. Filled by
 * POST /api/preview from the values the page is showing right now. */
typedef struct {
    uint8_t              r, g, b;
    dsplus_trigger_cfg_t l2;
    dsplus_trigger_cfg_t r2;
} dsplus_preview_t;

/* Pop a queued rumble pulse for `pad` (0..DSPLUS_MAX_PADS-1): motor levels and
 * the pulse length the input loop must stop it after. Returns true when one was
 * pending; the pulse is cleared by this call. */
bool dsplus_webui_take_rumble(int pad, uint8_t *left, uint8_t *right,
                              uint16_t *ms);

/* Pop a queued output preview for `pad`. Returns true when one was pending. */
bool dsplus_webui_take_preview(int pad, dsplus_preview_t *out);

/* v1.6 global slot-switch haptic pulse preference (default true), persisted in
 * /data/dualsenseplus/settings.cfg alongside toasts_enabled. */
bool dsplus_webui_slot_haptic_enabled(void);

/* v1.7 pop a queued POST /api/testlock request for `pad`. Returns true when
 * one was pending and writes the desired state to *on_out. */
bool dsplus_webui_take_testlock(int pad, bool *on_out);

#endif /* DSPLUS_WEBUI_H */
