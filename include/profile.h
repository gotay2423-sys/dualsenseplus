/*
 * DualSensePlus+ - Phase 1A profile storage.
 *
 * Four profiles live as plain key=value text files under
 * /data/dualsenseplus/profiles/, one per slot, plus a single active_profile
 * file holding the last active slot. Anything the engine cannot parse falls
 * back to that slot's default, so a hand-edited file can never leave the
 * transform in an undefined state.
 *
 * These are user data files on the console's data partition. Nothing in this
 * file touches controller NVS: the only calibration/unlock code in the project
 * is the gated Phase 3B path in src/ds5_hid.c, reachable solely from
 * POST /api/calibrate with a permanent-write confirmation.
 */

#ifndef DSPLUS_PROFILE_H
#define DSPLUS_PROFILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "dsplus_config.h"

#define DSPLUS_PROFILE_SLOTS      4
#define DSPLUS_PROFILE_DIR        DSPLUS_DATA_DIR "/profiles"
#define DSPLUS_ACTIVE_PATH        DSPLUS_DATA_DIR "/active_profile"
#define DSPLUS_PROFILE_NAME_MAX   32

/* Response curves, matching the Edge-style names used in the config files. */
typedef enum {
    DSPLUS_CURVE_LINEAR = 0,
    DSPLUS_CURVE_QUICK,
    DSPLUS_CURVE_PRECISE,
    DSPLUS_CURVE_STEADY,
    DSPLUS_CURVE_DYNAMIC,
    DSPLUS_CURVE_DIGITAL,
    DSPLUS_CURVE_COUNT
} dsplus_curve_t;

/* Adaptive trigger hardware modes, matching the names the config files and the
 * web UI use. These are the modes the controller plays by itself, so they are
 * independent of the software deadzone/hair-trigger tuning above. */
typedef enum {
    DSPLUS_TRIG_OFF = 0,
    DSPLUS_TRIG_HAIR_WALL,
    DSPLUS_TRIG_CLICK_STOP,
    DSPLUS_TRIG_RIGID,
    DSPLUS_TRIG_MODE_COUNT
} dsplus_trig_mode_t;

/* Remappable sources. The first fourteen exist in the pad button word; the
 * four Edge inputs have no bit of their own and default to NONE, but can be
 * mapped onto any standard button once parsed from a report. */
typedef enum {
    DSPLUS_BTN_CROSS = 0,
    DSPLUS_BTN_CIRCLE,
    DSPLUS_BTN_SQUARE,
    DSPLUS_BTN_TRIANGLE,
    DSPLUS_BTN_L1,
    DSPLUS_BTN_R1,
    DSPLUS_BTN_L2,
    DSPLUS_BTN_R2,
    DSPLUS_BTN_L3,
    DSPLUS_BTN_R3,
    DSPLUS_BTN_CREATE,
    DSPLUS_BTN_OPTIONS,
    DSPLUS_BTN_PS,
    DSPLUS_BTN_TOUCH,
    DSPLUS_BTN_EDGE_LB,
    DSPLUS_BTN_EDGE_RB,
    DSPLUS_BTN_EDGE_FN_L,
    DSPLUS_BTN_EDGE_FN_R,
    DSPLUS_BTN_COUNT
} dsplus_button_t;

#define DSPLUS_BTN_STANDARD_COUNT 14

/* Per-stick tuning. Percentages are of full travel from centre. */
typedef struct {
    int            deadzone_pct;   /* inner radial, 0..40                 */
    int            outer_pct;      /* outer, 0..20                        */
    int            center_x;       /* software offset, -20..+20 raw units */
    int            center_y;
    bool           auto_drift;     /* use the captured resting baseline   */
    dsplus_curve_t curve;
    int            curve_adj;      /* -5..+5, + snappier, - smoother      */

    /* v1.4 feel controls: anti-deadzone keeps a floor under the output
     * magnitude so a light touch still registers, and invert_y flips the
     * vertical axis for players used to an inverted stick. Both are pure
     * software and revert with the slot. */
    int            anti_dz;        /* 0..30 % of full travel              */
    bool           invert_y;       /* 0 = Sony default, 1 = flipped       */
} dsplus_stick_cfg_t;

/* Per-trigger tuning: the software envelope (deadzone + hair trigger) and the
 * controller-side adaptive trigger mode sent in output report 0x02. */
typedef struct {
    int deadzone_pct;              /* 0..50                               */
    int hair_pct;                  /* 5..100, snap to 255 once reached    */
    dsplus_trig_mode_t mode;       /* hardware effect, OFF = leave alone  */
    int start_zone;                /* 0..9: where the effect starts       */
    int strength;                  /* 1..8: effect force factor           */
} dsplus_trigger_cfg_t;

typedef struct {
    char                  name[DSPLUS_PROFILE_NAME_MAX];
    dsplus_stick_cfg_t    ls;
    dsplus_stick_cfg_t    rs;
    dsplus_trigger_cfg_t  l2;
    dsplus_trigger_cfg_t  r2;
    uint8_t               led_r;   /* lightbar colour for this profile 0..255 */
    uint8_t               led_g;
    uint8_t               led_b;
    int8_t                remap[DSPLUS_BTN_COUNT]; /* source -> destination,
                                                    * -1 = not emitted      */

    /* Optional second destination per source, so one paddle or one button can
     * hold a two-button chord. -1 = none, otherwise 0..13 like remap. */
    int8_t                remap2[DSPLUS_BTN_COUNT];

    /* Rapid-fire (turbo) and hold-toggle masks over the 14 standard buttons,
     * bit i = standard button i. Both are applied after remapping, so they
     * follow the destination the player actually presses. */
    uint16_t              turbo_mask;
    int                   turbo_hz;      /* 2..25, default 10                */
    uint16_t              toggle_mask;

    /* v1.2 passthrough, both on by default. Off means the virtual pad keeps
     * reporting no touch contact / a still sensor for this slot, which is what
     * a game that misreads the injected data wants. */
    bool                  touch_passthrough;
    bool                  imu_passthrough;
} dsplus_profile_t;

/* Built-in profile for a slot: 0 Default, 1 FPS Crisp, 2 Anti-Drift,
 * 3 Remap Test. Always fills every field. */
void dsplus_profile_defaults(int slot, dsplus_profile_t *out);

/* Create /data/dualsenseplus/profiles/ and any missing slot file with its
 * default contents, and the active_profile file if it is missing. Returns 0
 * when the directory is usable, -1 when it is not. */
int dsplus_profile_ensure(void);

/* Read one slot. A missing or unreadable file yields that slot's defaults.
 * Values outside their documented range are clamped, never trusted. */
int dsplus_profile_load(int slot, dsplus_profile_t *out);

/* Write one slot as key=value text. Returns 0 on success. */
int dsplus_profile_save(int slot, const dsplus_profile_t *p);

/* Render a slot as the same key=value text the files hold, into buf. Always
 * NUL terminates and never writes past cap; returns the number of bytes
 * written (excluding the terminator). Used by the file saver and by
 * GET /api/export so both can never disagree about the format. */
size_t dsplus_profile_format(int slot, const dsplus_profile_t *p,
                             char *buf, size_t cap);

/* Apply key=value text (the same format the .cfg files use) on top of an
 * already populated profile. Used by the local web UI so the HTTP layer never
 * needs its own parser: unknown keys are ignored and every value is clamped
 * exactly as the file loader clamps it. `text` is not modified. Returns 0
 * when at least one line was applied, -1 when there was nothing to apply. */
int dsplus_profile_apply_text(dsplus_profile_t *p, const char *text, size_t len);

/* Last active slot, 0..3; out-of-range or missing file yields 0. */
int dsplus_profile_active_load(void);

/* Persist the active slot. Returns 0 on success. */
int dsplus_profile_active_save(int slot);

/* Canonical key names, used by the config files and by the loader. */
const char *dsplus_curve_name(dsplus_curve_t curve);
const char *dsplus_button_name(dsplus_button_t button);
const char *dsplus_trig_mode_name(dsplus_trig_mode_t mode);

#endif /* DSPLUS_PROFILE_H */
