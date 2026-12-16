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
 * GUARDRAIL: this file contains exactly one NVS-related transmit: the
 * read-only lock-status query (feature 0x80 sub-command 3,3 followed by
 * feature 0x81). There is no unlock sequence, no 0x82 calibration write, and
 * no NVS programming path anywhere in DualSensePlus+.
 */

#ifndef DSPLUS_DS5_HID_H
#define DSPLUS_DS5_HID_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#include "dsplus_config.h"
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

/* Once a feature transaction times out the handle is poisoned: no further
 * feature traffic is attempted until the device is reopened, so a wedged
 * controller cannot stall the input path. */
void dsplus_hid_mark_poisoned(void);
bool dsplus_hid_is_poisoned(void);

const char *dsplus_model_name(dsplus_model_t model);

/* Map a USB product id to its model. */
dsplus_model_t dsplus_hid_model_for(uint16_t pid);

#endif /* DSPLUS_DS5_HID_H */
