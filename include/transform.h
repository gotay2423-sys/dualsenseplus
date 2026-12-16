/*
 * DualSensePlus+ - Phase 1A live input transform.
 *
 * The transform is a pure userspace pipeline between the parsed USB report and
 * the virtual pad frame. It does three jobs, in this order:
 *
 *   1. resting drift baseline on both sticks, sampled for 500 ms after
 *      connect while that stick is untouched;
 *   2. per-stick tuning from the active profile: inner radial deadzone, outer
 *      deadzone, optional centre offset (fixed or the captured rest), and an
 *      Edge-style response curve with an integer trim;
 *   3. per-trigger deadzone and hair-trigger snap, then the profile's button
 *      remap table.
 *
 * Holding L3 + R3 for one second advances to the next profile, persists the
 * slot and logs it. Both clicks are masked out of the emitted frame for the
 * whole hold, so the gesture never reaches ShellUI or DebugMenu : CEX. On a
 * DualSense Edge an unmapped Fn button plus Triangle/Circle/Cross/Square jumps
 * straight to slot 1/2/3/4, and that face press is masked the same way.
 *
 * No game code is touched, no libScePad entry point is patched.
 */

#ifndef DSPLUS_TRANSFORM_H
#define DSPLUS_TRANSFORM_H

#include <stdbool.h>
#include <stdint.h>

#include "ds5_hid.h"
#include "profile.h"
#include "vpad.h"

typedef struct {
    dsplus_profile_t profile;   /* active tuning, loaded from its slot      */
    int      slot;              /* 0..3                                     */

    /* Log tag ("p1" / "p2"), set by main(), so the lines this engine prints
     * on its own are attributable to one player. */
    const char *tag;

    /* Only player 1 owns the persisted startup slot. A shortcut pressed on
     * player 2 cycles that pad's profile without rewriting active_profile,
     * so the next launch still comes up as player 1's slot. */
    bool     persist_active;

    bool     baseline_ready;
    bool     sampling;          /* still collecting resting samples         */
    uint64_t sample_start_ms;
    uint32_t sample_count_ls;
    uint32_t sample_count_rs;
    uint32_t sum_lx, sum_ly;
    uint32_t sum_rx, sum_ry;

    int      rest_lx;           /* resting centres, raw 0..255              */
    int      rest_ly;
    int      rest_rx;
    int      rest_ry;

    bool     hold_active;       /* combo held, timer running                */
    uint64_t hold_start_ms;
    bool     hold_consumed;     /* cycled once; wait for release            */
    bool     combo_held;        /* combo down on the frame being built      */

    /* DualSense Edge only: Fn + face button jumps straight to a slot. The
     * mask is the face bit to hide from this frame, so the shortcut never
     * leaks a press to the game or to ShellUI. */
    bool     fn_consumed;       /* switched once; wait for release          */
    uint32_t fn_mask;           /* DSPLUS_PAD_* bits to strip from the frame */

    /* Power-user engine: hold-toggle latches and turbo need the previous
     * post-remap button word to find rising edges and stay in phase. */
    uint32_t toggle_latched;    /* pad bits currently held on by a toggle    */
    uint32_t prev_mapped_buttons; /* last frame's remapped word              */
} dsplus_transform_t;

/* Zero the state and load slot 0's built-in defaults. The caller then loads
 * the persisted slot with dsplus_transform_load_profile(). */
void dsplus_transform_init(dsplus_transform_t *t);

/* Load a profile slot from /data into the transform. An unreadable file
 * yields that slot's defaults, so this never fails. */
void dsplus_transform_load_profile(dsplus_transform_t *t, int slot);

/* Start a fresh 500 ms baseline sample: called on every connect, since drift
 * is a property of the physical unit and not of the session. */
void dsplus_transform_restart_baseline(dsplus_transform_t *t, uint64_t now_ms);

/* Feed one parsed report and produce the frame to hand the virtual pad.
 * now_ms is a monotonic millisecond clock. Returns true when the L3 + R3 hold
 * advanced the profile during this frame; the profile is already loaded and
 * persisted, so the caller only has to log it. */
bool dsplus_transform_apply(dsplus_transform_t *t, const dsplus_input_t *in,
                            uint64_t now_ms, dsplus_pad_frame_t *out);

/* The same button word the remap table would produce with an identity table,
 * i.e. the controller's own buttons before tuning. Read-only, used by the web
 * UI to show raw and transformed state side by side. */
uint32_t dsplus_transform_raw_buttons(const dsplus_input_t *in);

#endif /* DSPLUS_TRANSFORM_H */
