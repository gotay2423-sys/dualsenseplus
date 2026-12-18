/*
 * DualSensePlus+ - Sony DualSense (USB) report parsing and read-only feature
 * reports.
 *
 * Input report 0x01 (64 bytes on USB) and feature report 0x20 layouts are
 * taken from the Linux hid-playstation driver and dualsensectl; the NVS
 * lock-status query comes from reverse-engineered tooling that was verified
 * against hardware. Offsets are documented inline so any live mismatch is
 * obvious rather than guessed at.
 *
 * GUARDRAIL: outside the Phase 3B calibration block (compiled only when
 * DSPLUS_ENABLE_NVS_CAL is 1) this file contains exactly one NVS-related
 * transmit: the read-only lock-status query (feature 0x80 sub-command 3,3
 * followed by feature 0x81). The calibration block adds report 0x82/0x83 and
 * the 0x80 unlock/lock pair, which is the only path in the project that can
 * change the controller's stored stick calibration. It refuses anything that
 * is not a standard DualSense (054C:0CE6) and is reachable only from the
 * guarded /api/calibrate endpoint.
 */

#ifndef DSPLUS_DS5_HID_H
#define DSPLUS_DS5_HID_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#include "dsplus_config.h"
#include "profile.h"
#include "usb_ugen.h"

typedef enum {
    DSPLUS_MODEL_UNKNOWN = 0,
    DSPLUS_MODEL_DUALSENSE,
    DSPLUS_MODEL_DUALSENSE_EDGE
} dsplus_model_t;

/* Decoded USB input report 0x01. */
typedef struct {
    uint8_t lx, ly;      /* left stick, 0..255, centre 128, Y down   */
    uint8_t rx, ry;      /* right stick                              */
    uint8_t l2, r2;      /* analog triggers, 0..255                  */
    uint8_t seq;
    uint8_t buttons[4];
    uint8_t hat;         /* 0..7 = up..left-up, 8 = released         */

    bool cross, circle, square, triangle;
    bool l1, r1, l2_down, r2_down;
    bool create, options, l3, r3;
    bool ps, touchpad, mute;

    /* DualSense Edge only; always false on a standard DualSense. */
    bool fn1, fn2, left_paddle, right_paddle;

    /* Battery status byte 53: low nibble is a 0..10 level, high nibble the
     * charge state (0 = discharging, 1 = charging, 2 = full). Anything else is
     * reported as state 3 (unknown/fault) with 0%. */
    uint8_t battery_pct;      /* 0..100                                    */
    uint8_t battery_state;    /* 0 dischg, 1 charging, 2 full, 3 unknown    */

    /* Motion sensor, bytes 16..21 (gyro XYZ) and 22..27 (accel XYZ), each a
     * little-endian int16. Raw counts only: the scale to rad/s and g lives in
     * transform.c, because libScePad copies the report floats through with no
     * conversion of its own. */
    int16_t gyro_x, gyro_y, gyro_z;
    int16_t accel_x, accel_y, accel_z;

    /* Touchpad contacts, bytes 33..36 (slot 0) and 37..40 (slot 1). active is
     * the inverted high bit of the first byte; X/Y are 12-bit fields already
     * clamped to the 1920x1080 pad. The physical slot index is kept so the
     * transform can drop inactive contacts and pack the rest. */
    bool     touch_active[2];
    uint8_t  touch_id[2];
    uint16_t touch_x[2];      /* 0..1919                                    */
    uint16_t touch_y[2];      /* 0..1079                                    */
} dsplus_input_t;

/* Feature report 0x20, "firmware info", 64 bytes. */
typedef struct {
    bool     valid;
    char     build_date[12];   /* offset  1, 11 chars, not NUL terminated */
    char     build_time[9];    /* offset 12,  8 chars                     */
    uint16_t fw_type;          /* offset 20, LE                          */
    uint16_t sw_series;        /* offset 22, LE                          */
    uint32_t hw_version;       /* offset 24, LE: 0x00FF0000 variation,
                                  0x0000FF00 generation, 0x3F trial      */
    uint32_t fw_version;       /* offset 28, LE: 0xAABBCCCC -> AA.BB.CCCC */
    uint16_t update_version;   /* offset 44, LE, differs on Edge         */
} dsplus_fw_info_t;

/* NVS lock state, read only. Querying it does not change the controller's
 * flash contents: it is the same status read the diagnostic tools perform. */
typedef struct {
    bool     valid;     /* the controller answered                  */
    bool     locked;    /* true = LOCKED, false = UNLOCKED          */
    uint32_t raw;       /* 0x03030201 locked, 0x03030200 unlocked    */
    uint64_t when_ms;
} dsplus_nvs_status_t;

/* Clear the poisoned flag and any cached state. Call on every (re)connect. */
void dsplus_hid_reset(void);

/* Parse one input report. Returns 0 on a usable report, -1 if the report ID
 * or length is not the USB 0x01 report. */
int dsplus_hid_parse(const uint8_t *buf, int len, dsplus_input_t *out);

/* Feature report 0x20. Mutex protected, 1000 ms budget. */
int dsplus_hid_read_fw_info(dsplus_ugen_t *dev, dsplus_fw_info_t *out);

/* Read-only NVS lock status. Mutex protected, 1000 ms budget. */
int dsplus_hid_read_nvs_status(dsplus_ugen_t *dev, dsplus_nvs_status_t *out);

/* One Output Report 0x02 on the Interrupt OUT endpoint, combining the lightbar
 * colour, the player LEDs and (optionally) the L2/R2 adaptive trigger effect.
 * Passing NULL for a trigger leaves that trigger's block untouched and its
 * valid bit clear, so a game's own effect keeps running; passing a config with
 * mode DSPLUS_TRIG_OFF explicitly turns the effect off ("0x05" block).
 * player_mask is the 5-LED bitmask (0x04 = LED 1 ... 0x1B = all four).
 * Returns 0 when the report was handed to the endpoint, -1 otherwise. */
int dsplus_hid_set_output(dsplus_ugen_t *dev, uint8_t r, uint8_t g, uint8_t b,
                          uint8_t player_mask,
                          const dsplus_trigger_cfg_t *l2,
                          const dsplus_trigger_cfg_t *r2);

/* Lightbar/player-only convenience wrapper: same report, no trigger blocks. */
int dsplus_hid_set_leds(dsplus_ugen_t *dev, uint8_t r, uint8_t g, uint8_t b,
                        uint8_t player_mask);

/* v1.4 rumble pulse through the same 48-byte Output Report 0x02. The lightbar
 * colour and the adaptive trigger blocks keep coming from the profile; the
 * player indicator valid bit is deliberately left clear so the firmware keeps
 * the ring the last full output selected. Motors are the DS5 layout: byte 3 is
 * the right (weak) motor, byte 4 the left (strong) one. Passing 0/0 stops the
 * motors without disturbing anything else. */
int dsplus_hid_send_rumble(dsplus_ugen_t *dev, const dsplus_profile_t *prof,
                           uint8_t left_motor, uint8_t right_motor);

/* ---- Phase 3B: hardware stick calibration (report 0x82 / 0x83) -----------
 *
 * Same transaction shape the DualSense diagnostic tooling uses: one 64-byte
 * SET_REPORT 0x82 carrying a command, device class and target, then a 64-byte
 * GET_REPORT 0x83 whose first bytes echo what was asked and whose byte 3 is
 * the state the controller reached. Nothing here is guessed: every value is
 * logged, so a live mismatch is visible in dsplus.log.
 */

#define DSPLUS_CAL_REPORT_SET      0x82
#define DSPLUS_CAL_REPORT_GET      0x83
#define DSPLUS_CAL_REPORT_LEN      64
#define DSPLUS_CAL_SETTLE_MS       40

#define DSPLUS_CAL_DEV_STICKS      0x01
#define DSPLUS_CAL_TARGET_CENTER   0x01
#define DSPLUS_CAL_TARGET_RANGE    0x02

#define DSPLUS_CAL_CMD_BEGIN       0x01
#define DSPLUS_CAL_CMD_STORE       0x02
#define DSPLUS_CAL_CMD_SAMPLE      0x03

/* What the controller answered. raw[] is the first eight response bytes, so
 * a failed step can be reported byte for byte instead of as a bare -1. */
typedef struct {
    bool    ok;         /* the response matched cmd, device and target     */
    uint8_t raw[8];
    int     set_rc;
    int     get_rc;
    char    msg[96];    /* one human-readable line for the UI and the log  */
} dsplus_cal_result_t;

/* Both of these are refused unless dev->pid is a standard DualSense. */
int dsplus_hid_nvs_unlock(dsplus_ugen_t *dev, dsplus_nvs_status_t *out);
int dsplus_hid_nvs_lock(dsplus_ugen_t *dev, dsplus_nvs_status_t *out);

/* One 0x82/0x83 calibration step. Returns 0 when res->ok is true. */
int dsplus_hid_cal_step(dsplus_ugen_t *dev, uint8_t cmd, uint8_t target,
                        dsplus_cal_result_t *res);

/* Once a feature transaction times out the handle is poisoned: no further
 * feature traffic is attempted until the device is reopened, so a wedged
 * controller cannot stall the input path. */
void dsplus_hid_mark_poisoned(void);
bool dsplus_hid_is_poisoned(void);

const char *dsplus_model_name(dsplus_model_t model);

/* Map a USB product id to its model. */
dsplus_model_t dsplus_hid_model_for(uint16_t pid);

#endif /* DSPLUS_DS5_HID_H */
