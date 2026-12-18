/*
 * DualSensePlus+ - Phase 1A live input transform.
 *
 * Everything here runs in userspace on the report the USB layer already
 * parsed. Raw stick values are Sony's 0..255 staging with 128 centre and Y
 * increasing downwards, which is exactly what the virtual pad expects, so the
 * pipeline only ever changes magnitude and the button word.
 */

#include "transform.h"

#include <string.h>

/* Full-scale travel from centre, in raw units. */
#define DSPLUS_STICK_HALF      127
#define DSPLUS_STICK_CENTRE    128

/* A sample only counts towards a stick's resting baseline while that stick is
 * this close to centre, so pressing it during the 500 ms window cannot poison
 * the baseline. */
#define DSPLUS_REST_TOLERANCE  8

/* Below this many usable samples a stick falls back to dead centre. */
#define DSPLUS_MIN_SAMPLES     8

/* ---- v1.2 motion scaling ------------------------------------------------
 *
 * The DS5 USB report carries signed 16-bit counts, and libScePad forwards the
 * floats to the kernel without touching them, so the conversion to real units
 * has to happen here. A DS5 gyro is configured for +/-2000 deg/s and an accel
 * for +/-8 g, so one count is 2000/32768 deg/s (in radians) or 1/8192 g.
 */
#define DSPLUS_GYRO_DEG_PER_COUNT  2000.0f
#define DSPLUS_DEG_TO_RAD          0.017453292519943295f   /* pi / 180 */
#define DSPLUS_GYRO_SCALE          (DSPLUS_GYRO_DEG_PER_COUNT * DSPLUS_DEG_TO_RAD / 32768.0f)
#define DSPLUS_ACCEL_SCALE         (1.0f / 8192.0f)

static uint32_t isqrt32(uint32_t v)
{
    if (v == 0)
        return 0;

    uint32_t x = v;
    uint32_t y = (x + 1) / 2;
    while (y < x) {
        x = y;
        y = (x + v / x) / 2;
    }
    return x;
}

static uint8_t clamp_u8(int v)
{
    if (v < 0)
        return 0;
    if (v > 255)
        return 255;
    return (uint8_t)v;
}

static int clamp_int(int v, int lo, int hi)
{
    if (v < lo)
        return lo;
    if (v > hi)
        return hi;
    return v;
}

/* ---- Response curves ----------------------------------------------------
 *
 * Every curve maps a normalised radial deflection n in 0..127 onto 0..127, so
 * a stick pushed to the rim still reports full deflection whatever the curve.
 * All of them are integer-only: no libm, no floating point in the input path.
 */

static int quick_curve(int n)
{
    /* 1 - (1 - t)^2: fast initial response. */
    return DSPLUS_STICK_HALF - ((DSPLUS_STICK_HALF - n) *
                                (DSPLUS_STICK_HALF - n)) / DSPLUS_STICK_HALF;
}

static int precise_curve(int n)
{
    /* t^2: fine control near centre, more travel for small presses. */
    return n * n / DSPLUS_STICK_HALF;
}

static int dynamic_curve(int n)
{
    /* Smoothstep t^2(3 - 2t): precise near centre, quick at the rim. */
    long long num = (long long)n * n *
                    (3 * DSPLUS_STICK_HALF - 2 * n);
    return (int)(num / ((long long)DSPLUS_STICK_HALF * DSPLUS_STICK_HALF));
}

static int apply_curve(dsplus_curve_t curve, int n, int adj)
{
    if (n <= 0)
        return 0;
    if (n >= DSPLUS_STICK_HALF)
        return DSPLUS_STICK_HALF;

    int base;

    switch (curve) {
    case DSPLUS_CURVE_QUICK:
        base = quick_curve(n);
        break;
    case DSPLUS_CURVE_PRECISE:
        base = precise_curve(n);
        break;
    case DSPLUS_CURVE_STEADY:
        base = (n + precise_curve(n)) / 2;
        break;
    case DSPLUS_CURVE_DYNAMIC:
        base = dynamic_curve(n);
        break;
    case DSPLUS_CURVE_DIGITAL:
        base = (n * 2 >= DSPLUS_STICK_HALF) ? DSPLUS_STICK_HALF : 0;
        break;
    case DSPLUS_CURVE_LINEAR:
    default:
        base = n;
        break;
    }

    /* -5..+5 blends the chosen curve towards PRECISE (negative) or QUICK
     * (positive), which is the same trim the Edge applies on-console. */
    if (adj > 5)
        adj = 5;
    if (adj < -5)
        adj = -5;

    if (adj > 0)
        base = (base * (5 - adj) + quick_curve(n) * adj) / 5;
    else if (adj < 0)
        base = (base * (5 + adj) + precise_curve(n) * (-adj)) / 5;

    return clamp_int(base, 0, DSPLUS_STICK_HALF);
}

/* ---- Resting baseline --------------------------------------------------- */

void dsplus_transform_init(dsplus_transform_t *t)
{
    memset(t, 0, sizeof(*t));

    dsplus_profile_defaults(0, &t->profile);
    t->slot = 0;
    t->tag = "p?";

    /* Player 1 by default; main() clears it on the second pad. */
    t->persist_active = true;

    t->rest_lx = t->rest_ly = DSPLUS_STICK_CENTRE;
    t->rest_rx = t->rest_ry = DSPLUS_STICK_CENTRE;

    t->toggle_latched = 0;
    t->prev_mapped_buttons = 0;
}

void dsplus_transform_load_profile(dsplus_transform_t *t, int slot)
{
    if (slot < 0 || slot >= DSPLUS_PROFILE_SLOTS)
        slot = 0;

    /* Load always fills every field: defaults first, then the file. */
    dsplus_profile_load(slot, &t->profile);
    t->slot = slot;

    /* A new slot has its own toggle and turbo tables, so a latch from the old
     * one must not carry over and keep a button held down. */
    t->toggle_latched = 0;
    t->prev_mapped_buttons = 0;
}

void dsplus_transform_restart_baseline(dsplus_transform_t *t, uint64_t now_ms)
{
    t->baseline_ready = false;
    t->sampling = true;
    t->sample_start_ms = now_ms;
    t->sample_count_ls = 0;
    t->sample_count_rs = 0;
    t->sum_lx = t->sum_ly = 0;
    t->sum_rx = t->sum_ry = 0;
    t->rest_lx = t->rest_ly = DSPLUS_STICK_CENTRE;
    t->rest_rx = t->rest_ry = DSPLUS_STICK_CENTRE;

    /* The hold timer is per-session; a fresh controller starts unheld. */
    t->hold_active = false;
    t->hold_consumed = false;
    t->combo_held = false;

    t->fn_consumed = false;
    t->fn_mask = 0;

    /* Toggles are per-session like the hold timer: a reconnect starts with
     * nothing latched and no stale edge history. */
    t->toggle_latched = 0;
    t->prev_mapped_buttons = 0;
}

static int average_or_centre(uint32_t sum, uint32_t count)
{
    if (count < DSPLUS_MIN_SAMPLES)
        return DSPLUS_STICK_CENTRE;
    return (int)((sum + count / 2) / count);
}

static void sample_baseline(dsplus_transform_t *t, const dsplus_input_t *in,
                            uint64_t now_ms)
{
    if (!t->sampling)
        return;

    int ldx = (int)in->lx - DSPLUS_STICK_CENTRE;
    int ldy = (int)in->ly - DSPLUS_STICK_CENTRE;
    int rdx = (int)in->rx - DSPLUS_STICK_CENTRE;
    int rdy = (int)in->ry - DSPLUS_STICK_CENTRE;

    if (ldx >= -DSPLUS_REST_TOLERANCE && ldx <= DSPLUS_REST_TOLERANCE &&
        ldy >= -DSPLUS_REST_TOLERANCE && ldy <= DSPLUS_REST_TOLERANCE) {
        t->sum_lx += in->lx;
        t->sum_ly += in->ly;
        t->sample_count_ls++;
    }

    if (rdx >= -DSPLUS_REST_TOLERANCE && rdx <= DSPLUS_REST_TOLERANCE &&
        rdy >= -DSPLUS_REST_TOLERANCE && rdy <= DSPLUS_REST_TOLERANCE) {
        t->sum_rx += in->rx;
        t->sum_ry += in->ry;
        t->sample_count_rs++;
    }

    if (now_ms - t->sample_start_ms < (uint64_t)DSPLUS_DRIFT_SAMPLE_MS)
        return;

    t->sampling = false;
    t->baseline_ready = true;

    t->rest_lx = average_or_centre(t->sum_lx, t->sample_count_ls);
    t->rest_ly = average_or_centre(t->sum_ly, t->sample_count_ls);
    t->rest_rx = average_or_centre(t->sum_rx, t->sample_count_rs);
    t->rest_ry = average_or_centre(t->sum_ry, t->sample_count_rs);

    DSPLUS_LOG("%s drift baseline LS=(%d,%d) from %u samples, RS=(%d,%d) from %u",
               t->tag ? t->tag : "?",
               t->rest_lx, t->rest_ly, (unsigned)t->sample_count_ls,
               t->rest_rx, t->rest_ry, (unsigned)t->sample_count_rs);
}

/* ---- Stick and trigger tuning ------------------------------------------ */

static void tune_stick(const dsplus_stick_cfg_t *cfg, int centre_x,
                       int centre_y, uint8_t raw_x, uint8_t raw_y,
                       uint8_t *out_x, uint8_t *out_y)
{
    int dz = DSPLUS_STICK_HALF * cfg->deadzone_pct / 100;
    int outer = DSPLUS_STICK_HALF * cfg->outer_pct / 100;
    int usable = DSPLUS_STICK_HALF - outer;

    if (usable <= dz + 1)
        usable = dz + 2;
    if (usable > DSPLUS_STICK_HALF)
        usable = DSPLUS_STICK_HALF;

    int dx = (int)raw_x - centre_x;
    int dy = (int)raw_y - centre_y;

    uint32_t mag = isqrt32((uint32_t)(dx * dx + dy * dy));

    if (mag <= (uint32_t)dz) {
        *out_x = DSPLUS_STICK_CENTRE;
        *out_y = DSPLUS_STICK_CENTRE;
        return;
    }

    uint32_t capped = mag;
    if (capped > (uint32_t)usable)
        capped = (uint32_t)usable;

    /* Map [dz, usable] onto [0, 127] so the rim still reaches full travel. */
    int norm = (int)((capped - (uint32_t)dz) * DSPLUS_STICK_HALF /
                     (uint32_t)(usable - dz));
    int curved = apply_curve(cfg->curve, norm, cfg->curve_adj);

    /* v1.4 anti-deadzone: remap the output magnitude into [floor, 127] so the
     * small deflections just outside the deadzone still produce a usable
     * signal. The direction is untouched, so neutral stays on the axis. */
    {
        int floor_n = DSPLUS_STICK_HALF * clamp_int(cfg->anti_dz, 0, 30) / 100;

        if (floor_n > 0 && floor_n < DSPLUS_STICK_HALF)
            curved = floor_n +
                     (curved * (DSPLUS_STICK_HALF - floor_n)) / DSPLUS_STICK_HALF;
    }

    /* Always centred on the neutral axis: the profile's centre offset shifts
     * the deadzone origin above, it must not shift where neutral lands. */
    int out_xv = DSPLUS_STICK_CENTRE + (dx * curved) / (int)mag;
    int out_yv = DSPLUS_STICK_CENTRE + (dy * curved) / (int)mag;

    /* v1.4 invert Y: Sony ships Y increasing downwards, so a player who thinks
     * in screen axes asks for 256 - y. Clamped, because 0 and 255 are valid. */
    if (cfg->invert_y)
        out_yv = 256 - out_yv;

    *out_x = clamp_u8(out_xv);
    *out_y = clamp_u8(out_yv);
}

static uint8_t tune_trigger(const dsplus_trigger_cfg_t *cfg, uint8_t raw)
{
    int dz = 255 * cfg->deadzone_pct / 100;
    int hair = 255 * clamp_int(cfg->hair_pct, 5, 100) / 100;

    if ((int)raw >= hair)
        return 255;
    if ((int)raw <= dz)
        return 0;

    return clamp_u8(((int)raw - dz) * 255 / (255 - dz));
}

/* ---- Button remap ------------------------------------------------------ */

static uint32_t pad_bit_for(int button)
{
    switch (button) {
    case DSPLUS_BTN_CROSS:    return DSPLUS_PAD_CROSS;
    case DSPLUS_BTN_CIRCLE:   return DSPLUS_PAD_CIRCLE;
    case DSPLUS_BTN_SQUARE:   return DSPLUS_PAD_SQUARE;
    case DSPLUS_BTN_TRIANGLE: return DSPLUS_PAD_TRIANGLE;
    case DSPLUS_BTN_L1:       return DSPLUS_PAD_L1;
    case DSPLUS_BTN_R1:       return DSPLUS_PAD_R1;
    case DSPLUS_BTN_L2:       return DSPLUS_PAD_L2;
    case DSPLUS_BTN_R2:       return DSPLUS_PAD_R2;
    case DSPLUS_BTN_L3:       return DSPLUS_PAD_L3;
    case DSPLUS_BTN_R3:       return DSPLUS_PAD_R3;
    case DSPLUS_BTN_CREATE:   return DSPLUS_PAD_CREATE;
    case DSPLUS_BTN_OPTIONS:  return DSPLUS_PAD_OPTIONS;
    case DSPLUS_BTN_PS:       return DSPLUS_PAD_PS;
    case DSPLUS_BTN_TOUCH:    return DSPLUS_PAD_TOUCH;
    default:                  break;
    }
    return 0;
}

static bool source_pressed(const dsplus_input_t *in, int source)
{
    switch (source) {
    case DSPLUS_BTN_CROSS:     return in->cross;
    case DSPLUS_BTN_CIRCLE:    return in->circle;
    case DSPLUS_BTN_SQUARE:    return in->square;
    case DSPLUS_BTN_TRIANGLE:  return in->triangle;
    case DSPLUS_BTN_L1:        return in->l1;
    case DSPLUS_BTN_R1:        return in->r1;
    case DSPLUS_BTN_L2:        return in->l2_down;
    case DSPLUS_BTN_R2:        return in->r2_down;
    case DSPLUS_BTN_L3:        return in->l3;
    case DSPLUS_BTN_R3:        return in->r3;
    case DSPLUS_BTN_CREATE:    return in->create;
    case DSPLUS_BTN_OPTIONS:   return in->options;
    case DSPLUS_BTN_PS:        return in->ps;
    case DSPLUS_BTN_TOUCH:     return in->touchpad;
    case DSPLUS_BTN_EDGE_LB:   return in->left_paddle;
    case DSPLUS_BTN_EDGE_RB:   return in->right_paddle;
    case DSPLUS_BTN_EDGE_FN_L: return in->fn1;
    case DSPLUS_BTN_EDGE_FN_R: return in->fn2;
    default:                   break;
    }
    return false;
}

static uint32_t map_dpad(uint8_t hat)
{
    switch (hat) {
    case 0: return DSPLUS_PAD_UP;
    case 1: return DSPLUS_PAD_UP | DSPLUS_PAD_RIGHT;
    case 2: return DSPLUS_PAD_RIGHT;
    case 3: return DSPLUS_PAD_DOWN | DSPLUS_PAD_RIGHT;
    case 4: return DSPLUS_PAD_DOWN;
    case 5: return DSPLUS_PAD_DOWN | DSPLUS_PAD_LEFT;
    case 6: return DSPLUS_PAD_LEFT;
    case 7: return DSPLUS_PAD_UP | DSPLUS_PAD_LEFT;
    default: return 0;
    }
}

/* One pass over the profile's remap table: a source button contributes the
 * primary destination's bit plus, when set, the chord destination's bit.
 * Sources mapped to none contribute nothing. */
static uint32_t build_buttons(const dsplus_profile_t *p,
                              const dsplus_input_t *in)
{
    uint32_t buttons = 0;

    for (int source = 0; source < DSPLUS_BTN_COUNT; source++) {
        int dest = p->remap[source];
        int dest2 = p->remap2[source];

        bool has_dest = (dest >= 0 && dest < DSPLUS_BTN_STANDARD_COUNT);
        bool has_dest2 = (dest2 >= 0 && dest2 < DSPLUS_BTN_STANDARD_COUNT);

        if (!has_dest && !has_dest2)
            continue;
        if (!source_pressed(in, source))
            continue;

        if (has_dest)
            buttons |= pad_bit_for(dest);

        /* Optional chord: one paddle or one button presses two pad buttons,
         * e.g. EDGE_RB -> CIRCLE + R2. */
        if (has_dest2)
            buttons |= pad_bit_for(dest2);
    }

    return buttons | map_dpad(in->hat);
}

/* ---- Trigger analog reconciliation --------------------------------------
 *
 * A frame carries each trigger twice: a bit in the button word and the 0..255
 * analog byte the game reads as the pull itself. Turbo works on the bit, so an
 * OFF half-cycle would otherwise still hand the game a live analog value and
 * the press would never read as released. Hold-toggle and chords can hold the
 * bit with no trigger pull behind it, and a profile can move the physical
 * trigger onto another button. One rule therefore derives the analog byte from
 * the final button word:
 *
 *   bit clear                  -> 0    (turbo OFF half-cycle, remapped away)
 *   bit held by turbo          -> 255  (every pulse is a full pull)
 *   bit held, trigger pulled,
 *   and the profile keeps the
 *   trigger on its own pad bit -> the tuned pull, travel stays smooth
 *   anything else (toggle
 *   latch, chord, another
 *   button remapped onto it)   -> 255, a digital press
 */
static bool trigger_maps_to_self(const dsplus_profile_t *p, int source)
{
    return p->remap[source] == source || p->remap2[source] == source;
}

static uint8_t trigger_analog(const dsplus_profile_t *p, int source,
                              uint32_t pad_bit, uint32_t buttons, uint8_t phys)
{
    if ((buttons & pad_bit) == 0)
        return 0;

    if (p->turbo_mask & (uint16_t)(1u << source))
        return 255;

    if (phys > 0 && trigger_maps_to_self(p, source))
        return phys;

    return 255;
}

/* ---- Profile cycling --------------------------------------------------- */

uint32_t dsplus_transform_raw_buttons(const dsplus_input_t *in)
{
    uint32_t buttons = 0;

    if (!in)
        return 0;

    for (int source = 0; source < DSPLUS_BTN_COUNT; source++) {
        if (!source_pressed(in, source))
            continue;
        buttons |= pad_bit_for(source);
    }

    return buttons | map_dpad(in->hat);
}

static bool update_profile_cycle(dsplus_transform_t *t,
                                 const dsplus_input_t *in, uint64_t now_ms)
{
    bool holding = in->l3 && in->r3;

    t->combo_held = holding;

    if (!holding) {
        t->hold_active = false;
        t->hold_consumed = false;
        return false;
    }

    if (!t->hold_active) {
        t->hold_active = true;
        t->hold_start_ms = now_ms;
        return false;
    }

    if (t->hold_consumed)
        return false;

    if (now_ms - t->hold_start_ms < (uint64_t)DSPLUS_PROFILE_HOLD_MS)
        return false;

    int next = (t->slot + 1) % DSPLUS_PROFILE_SLOTS;

    dsplus_transform_load_profile(t, next);
    if (t->persist_active)
        dsplus_profile_active_save(next);

    t->hold_consumed = true;
    return true;
}

/* DualSense Edge instant slot: Fn + Triangle/Circle/Cross/Square maps to
 * slot 1/2/3/4, the same order the L3 + R3 cycle walks. Only an Fn button the
 * profile leaves unmapped may act as the modifier, so a remapped Fn still
 * belongs to the game. The face bit is recorded in fn_mask and stripped from
 * the frame by the caller, which is what keeps the shortcut invisible. */
static bool update_edge_fn_shortcut(dsplus_transform_t *t,
                                   const dsplus_input_t *in)
{
    bool fn_held = (in->fn1 && t->profile.remap[DSPLUS_BTN_EDGE_FN_L] < 0) ||
                   (in->fn2 && t->profile.remap[DSPLUS_BTN_EDGE_FN_R] < 0);
    int target_slot = -1;
    uint32_t mask = 0;

    if (in->triangle) {
        target_slot = 0;
        mask = DSPLUS_PAD_TRIANGLE;
    } else if (in->circle) {
        target_slot = 1;
        mask = DSPLUS_PAD_CIRCLE;
    } else if (in->cross) {
        target_slot = 2;
        mask = DSPLUS_PAD_CROSS;
    } else if (in->square) {
        target_slot = 3;
        mask = DSPLUS_PAD_SQUARE;
    }

    if (!fn_held || target_slot < 0) {
        t->fn_consumed = false;
        t->fn_mask = 0;
        return false;
    }

    t->fn_mask = mask;

    /* One switch per press: the face button has to be released before the
     * next shortcut is accepted, exactly like the L3 + R3 cycle. */
    if (t->fn_consumed)
        return false;

    t->fn_consumed = true;

    if (target_slot == t->slot)
        return false;

    dsplus_transform_load_profile(t, target_slot);
    if (t->persist_active)
        dsplus_profile_active_save(target_slot);
    return true;
}

bool dsplus_transform_apply(dsplus_transform_t *t, const dsplus_input_t *in,
                            uint64_t now_ms, dsplus_pad_frame_t *out)
{
    dsplus_input_t effective;
    dsplus_pad_frame_t frame;
    int centre_x, centre_y;
    bool profile_changed;
    uint8_t phys_l2, phys_r2;

    memset(&frame, 0, sizeof(frame));

    sample_baseline(t, in, now_ms);

    /* A completed hold swaps the profile before this frame is built, so the
     * new tuning is visible immediately rather than one report later. */
    profile_changed = update_profile_cycle(t, in, now_ms);

    /* Edge Fn + face is the direct-jump equivalent; it only runs when the
     * hold combo did not already switch this frame. */
    if (!profile_changed)
        profile_changed = update_edge_fn_shortcut(t, in);

    /* Tuned travel first: the L2/R2 source bits come from the same envelope,
     * so the profile's deadzone and hair trigger decide when a trigger counts
     * as pressed for remap, chords, turbo and toggle - not the firmware's own
     * digital switch, which closes before the tuned value leaves zero. */
    phys_l2 = tune_trigger(&t->profile.l2, in->l2);
    phys_r2 = tune_trigger(&t->profile.r2, in->r2);

    effective = *in;
    effective.l2_down = phys_l2 > 0;
    effective.r2_down = phys_r2 > 0;

    frame.buttons = build_buttons(&t->profile, &effective);

    /* Never hand the cycling gesture to ShellUI or DebugMenu : CEX. */
    if (t->combo_held)
        frame.buttons &= ~(DSPLUS_PAD_L3 | DSPLUS_PAD_R3);

    /* Same rule for the Edge shortcut's face button. */
    if (t->fn_mask)
        frame.buttons &= ~t->fn_mask;

    /* ---- Hold-toggle and turbo, on the post-remap word -------------------
     *
     * Both features watch what the player actually presses, so a toggle on
     * CROSS follows CROSS even when the profile moved CROSS somewhere else.
     * `mapped` is the frame before either feature touches it, which is what
     * the next frame's rising-edge test compares against. */
    {
        uint32_t mapped = frame.buttons;

        for (int i = 0; i < DSPLUS_BTN_STANDARD_COUNT; i++) {
            uint32_t bit = pad_bit_for(i);

            if (t->profile.toggle_mask & (uint16_t)(1u << i)) {
                /* Rising edge flips the latch; holding the button does not
                 * keep flipping it. */
                if ((mapped & bit) && !(t->prev_mapped_buttons & bit))
                    t->toggle_latched ^= bit;

                if (t->toggle_latched & bit)
                    frame.buttons |= bit;
                else
                    frame.buttons &= ~bit;
            } else {
                t->toggle_latched &= ~bit;
            }
        }

        t->prev_mapped_buttons = mapped;

        if (t->profile.turbo_mask != 0) {
            int hz = clamp_int(t->profile.turbo_hz, 2, 25);
            uint64_t half_ms = 500u / (uint64_t)hz;

            if (half_ms == 0)
                half_ms = 1;

            /* On/off in equal halves of one period, derived from the clock so
             * the rate does not depend on the report interval. */
            bool high = ((now_ms / half_ms) % 2u) == 0;

            if (!high) {
                for (int i = 0; i < DSPLUS_BTN_STANDARD_COUNT; i++) {
                    if (t->profile.turbo_mask & (uint16_t)(1u << i))
                        frame.buttons &= ~pad_bit_for(i);
                }
            }
        }
    }

    /* Neither feature may leak a suppressed shortcut, so the masks are
     * re-applied last. */
    if (t->combo_held)
        frame.buttons &= ~(DSPLUS_PAD_L3 | DSPLUS_PAD_R3);
    if (t->fn_mask)
        frame.buttons &= ~t->fn_mask;

    /* The analog bytes must agree with the word the game actually receives,
     * so they are reconciled last, after turbo, the latches and the shortcut
     * masks have all had their say. */
    frame.l2_analog = trigger_analog(&t->profile, DSPLUS_BTN_L2, DSPLUS_PAD_L2,
                                     frame.buttons, phys_l2);
    frame.r2_analog = trigger_analog(&t->profile, DSPLUS_BTN_R2, DSPLUS_PAD_R2,
                                     frame.buttons, phys_r2);

    centre_x = (t->profile.ls.auto_drift ? t->rest_lx : DSPLUS_STICK_CENTRE) +
               t->profile.ls.center_x;
    centre_y = (t->profile.ls.auto_drift ? t->rest_ly : DSPLUS_STICK_CENTRE) +
               t->profile.ls.center_y;
    tune_stick(&t->profile.ls, clamp_int(centre_x, 0, 255),
               clamp_int(centre_y, 0, 255), in->lx, in->ly,
               &frame.left_stick_x, &frame.left_stick_y);

    centre_x = (t->profile.rs.auto_drift ? t->rest_rx : DSPLUS_STICK_CENTRE) +
               t->profile.rs.center_x;
    centre_y = (t->profile.rs.auto_drift ? t->rest_ry : DSPLUS_STICK_CENTRE) +
               t->profile.rs.center_y;
    tune_stick(&t->profile.rs, clamp_int(centre_x, 0, 255),
               clamp_int(centre_y, 0, 255), in->rx, in->ry,
               &frame.right_stick_x, &frame.right_stick_y);

    /* ---- v1.2 touchpad and IMU passthrough ------------------------------
     *
     * Contacts are packed into the report's two slots in order, so a single
     * finger always lands in slot 0 whichever physical slot the firmware read
     * it from. Inactive contacts leave their slot zeroed. A disabled switch
     * produces exactly the neutral state: no contact, no rotation.
     */
    if (t->profile.touch_passthrough) {
        for (int i = 0; i < 2; i++) {
            if (!in->touch_active[i])
                continue;

            int slot = frame.touch_count;

            if (slot >= 2)
                break;

            frame.touch_id[slot] = in->touch_id[i];
            frame.touch_x[slot] = in->touch_x[i];
            frame.touch_y[slot] = in->touch_y[i];
            frame.touch_count++;
        }
    }

    if (t->profile.imu_passthrough) {
        frame.gyro[0] = (float)in->gyro_x * DSPLUS_GYRO_SCALE;
        frame.gyro[1] = (float)in->gyro_y * DSPLUS_GYRO_SCALE;
        frame.gyro[2] = (float)in->gyro_z * DSPLUS_GYRO_SCALE;
        frame.accel[0] = (float)in->accel_x * DSPLUS_ACCEL_SCALE;
        frame.accel[1] = (float)in->accel_y * DSPLUS_ACCEL_SCALE;
        frame.accel[2] = (float)in->accel_z * DSPLUS_ACCEL_SCALE;
    }

    *out = frame;
    return profile_changed;
}
