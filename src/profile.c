/*
 * DualSensePlus+ - Phase 1A profile storage.
 *
 * Four plain key=value files under /data/dualsenseplus/profiles/, one per
 * slot, plus active_profile holding the last active slot index. The format is
 * line oriented so the files can be edited over FTP and re-read on the next
 * connect; anything unparseable falls back to that slot's built-in defaults,
 * so a bad edit can never leave the engine in an undefined state.
 *
 * Plain POSIX I/O is used throughout (no stdio streams): the data partition
 * is small and this keeps the payload's libc surface to what the rest of the
 * tree already uses.
 *
 * GUARDRAIL: these files are user data on the console's data partition. There
 * is no controller NVS traffic here: no unlock opcode, no calibration write.
 */

#include "profile.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#ifndef _WIN32
#include <unistd.h>
#endif

#define DSPLUS_PROFILE_PATH_MAX 320
#define DSPLUS_PROFILE_FILE_MAX 4096

/* Largest request body the web UI hands to the key=value parser. Matches the
 * HTTP side's body buffer so a full form is never truncated. */
#define DSPLUS_PROFILE_BODY_MAX 8192

static const char *const k_curve_names[DSPLUS_CURVE_COUNT] = {
    "LINEAR", "QUICK", "PRECISE", "STEADY", "DYNAMIC", "DIGITAL"
};

static const char *const k_button_names[DSPLUS_BTN_COUNT] = {
    "CROSS", "CIRCLE", "SQUARE", "TRIANGLE",
    "L1", "R1", "L2", "R2",
    "L3", "R3", "CREATE", "OPTIONS",
    "PS", "TOUCH",
    "EDGE_LB", "EDGE_RB", "EDGE_FN_L", "EDGE_FN_R"
};

static const char *const k_trig_mode_names[DSPLUS_TRIG_MODE_COUNT] = {
    "OFF", "HAIR_WALL", "CLICK_STOP", "RIGID"
};

const char *dsplus_curve_name(dsplus_curve_t curve)
{
    if ((int)curve < 0 || (int)curve >= DSPLUS_CURVE_COUNT)
        return k_curve_names[DSPLUS_CURVE_LINEAR];
    return k_curve_names[curve];
}

const char *dsplus_button_name(dsplus_button_t button)
{
    if ((int)button < 0 || (int)button >= DSPLUS_BTN_COUNT)
        return k_button_names[DSPLUS_BTN_CROSS];
    return k_button_names[button];
}

const char *dsplus_trig_mode_name(dsplus_trig_mode_t mode)
{
    if ((int)mode < 0 || (int)mode >= DSPLUS_TRIG_MODE_COUNT)
        return k_trig_mode_names[DSPLUS_TRIG_OFF];
    return k_trig_mode_names[mode];
}

/* ---- Small text helpers ------------------------------------------------- */

static char *trim(char *s)
{
    while (*s == ' ' || *s == '\t' || *s == '\r')
        s++;

    size_t n = strlen(s);
    while (n > 0) {
        char c = s[n - 1];
        if (c != ' ' && c != '\t' && c != '\r')
            break;
        s[--n] = '\0';
    }
    return s;
}

static int ieq(const char *a, const char *b)
{
    while (*a && *b) {
        char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a - 'A' + 'a') : *a;
        char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b - 'A' + 'a') : *b;
        if (ca != cb)
            return 0;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static int starts_with_ci(const char *s, const char *prefix)
{
    while (*prefix) {
        char cs = (*s >= 'A' && *s <= 'Z') ? (char)(*s - 'A' + 'a') : *s;
        char cp = (*prefix >= 'A' && *prefix <= 'Z') ? (char)(*prefix - 'A' + 'a')
                                                      : *prefix;
        if (cs != cp)
            return 0;
        s++;
        prefix++;
    }
    return 1;
}

static void lower_copy(char *dst, size_t cap, const char *src)
{
    size_t i = 0;
    for (; src[i] && i + 1 < cap; i++) {
        char c = src[i];
        dst[i] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
    }
    dst[i] = '\0';
}

static int clamp_int(int v, int lo, int hi)
{
    if (v < lo)
        return lo;
    if (v > hi)
        return hi;
    return v;
}

static int parse_int(const char *val, int fallback)
{
    char *end = NULL;
    long v = strtol(val, &end, 10);
    if (end == val)
        return fallback;
    return (int)v;
}

static bool parse_bool(const char *val, bool fallback)
{
    if (ieq(val, "1") || ieq(val, "true") || ieq(val, "yes") || ieq(val, "on"))
        return true;
    if (ieq(val, "0") || ieq(val, "false") || ieq(val, "no") || ieq(val, "off"))
        return false;
    return fallback;
}

static int curve_from_name(const char *val, dsplus_curve_t *out)
{
    for (int i = 0; i < DSPLUS_CURVE_COUNT; i++) {
        if (ieq(val, k_curve_names[i])) {
            *out = (dsplus_curve_t)i;
            return 0;
        }
    }
    return -1;
}

/* Returns the button index, or -1 when the name is unknown. */
static int button_from_name(const char *val)
{
    for (int i = 0; i < DSPLUS_BTN_COUNT; i++) {
        if (ieq(val, k_button_names[i]))
            return i;
    }
    return -1;
}

/* Returns the trigger mode, or -1 when the name is unknown. */
static int trig_mode_from_name(const char *val)
{
    for (int i = 0; i < DSPLUS_TRIG_MODE_COUNT; i++) {
        if (ieq(val, k_trig_mode_names[i]))
            return i;
    }
    return -1;
}

/* "CROSS,R2" for a standard-button bitmask, "none" when it is empty. The
 * result is what both the .cfg files and the web UI show. */
static void format_mask(char *out, size_t cap, uint16_t mask)
{
    size_t len = 0;

    if (!out || cap == 0)
        return;

    out[0] = '\0';

    for (int i = 0; i < DSPLUS_BTN_STANDARD_COUNT; i++) {
        if (!(mask & (uint16_t)(1u << i)))
            continue;

        int n = snprintf(out + len, cap - len, "%s%s", len ? "," : "",
                         k_button_names[i]);
        if (n <= 0 || (size_t)n >= cap - len)
            break;
        len += (size_t)n;
    }

    if (len == 0)
        snprintf(out, cap, "none");
}

/* Comma (or space) separated button names to a standard-button bitmask.
 * Anything unknown, "none", or an Edge-only name contributes nothing, so a
 * hand-edited line can never set a bit the pad word does not have. */
static uint16_t parse_mask(const char *val)
{
    uint16_t mask = 0;
    const char *p = val;

    while (p && *p) {
        while (*p == ' ' || *p == '\t' || *p == ',')
            p++;
        if (!*p)
            break;

        const char *start = p;
        while (*p && *p != ',' && *p != ' ' && *p != '\t')
            p++;

        size_t n = (size_t)(p - start);
        char name[DSPLUS_PROFILE_NAME_MAX];

        if (n >= sizeof(name))
            n = sizeof(name) - 1;
        memcpy(name, start, n);
        name[n] = '\0';

        int idx = button_from_name(name);
        if (idx >= 0 && idx < DSPLUS_BTN_STANDARD_COUNT)
            mask |= (uint16_t)(1u << idx);
    }

    return mask;
}

static void buf_add(char *buf, size_t cap, size_t *len, const char *fmt, ...)
{
    if (*len >= cap - 1)
        return;

    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *len, cap - *len, fmt, ap);
    va_end(ap);

    if (n <= 0)
        return;

    *len += (size_t)n;
    if (*len >= cap)
        *len = cap - 1;
}

static void profile_dir_path(char *out, size_t cap)
{
#ifdef _WIN32
    dsplus_data_path(out, cap, "profiles");
#else
    snprintf(out, cap, "%s", DSPLUS_PROFILE_DIR);
#endif
}

static void active_file_path(char *out, size_t cap)
{
#ifdef _WIN32
    dsplus_data_path(out, cap, "active_profile");
#else
    snprintf(out, cap, "%s", DSPLUS_ACTIVE_PATH);
#endif
}

static void slot_path(int slot, char *out, size_t cap)
{
    char dir[280];
    profile_dir_path(dir, sizeof(dir));
    snprintf(out, cap, "%s/profile_%d.cfg", dir, slot);
}

/* ---- Defaults ----------------------------------------------------------- */

static void stick_defaults(dsplus_stick_cfg_t *s, int deadzone,
                           dsplus_curve_t curve, bool auto_drift)
{
    memset(s, 0, sizeof(*s));
    s->deadzone_pct = deadzone;
    s->outer_pct = 0;
    s->center_x = 0;
    s->center_y = 0;
    s->auto_drift = auto_drift;
    s->curve = curve;
    s->curve_adj = 0;
    s->anti_dz = 0;
    s->invert_y = false;
}

static void trigger_defaults(dsplus_trigger_cfg_t *t, int deadzone, int hair)
{
    t->deadzone_pct = deadzone;
    t->hair_pct = hair;
    t->mode = DSPLUS_TRIG_OFF;
    t->start_zone = 2;
    t->strength = 8;
}

static void remap_identity(int8_t *remap)
{
    for (int i = 0; i < DSPLUS_BTN_COUNT; i++)
        remap[i] = (i < DSPLUS_BTN_STANDARD_COUNT) ? (int8_t)i : -1;
}

/* No second destination anywhere: every source contributes exactly its
 * primary mapping until a profile asks for a chord. */
static void remap2_none(int8_t *remap2)
{
    for (int i = 0; i < DSPLUS_BTN_COUNT; i++)
        remap2[i] = -1;
}

void dsplus_profile_defaults(int slot, dsplus_profile_t *out)
{
    if (!out)
        return;

    memset(out, 0, sizeof(*out));
    remap_identity(out->remap);
    remap2_none(out->remap2);

    /* Rapid-fire and hold-toggle are off until a profile turns them on; the
     * rate keeps a valid value so the UI slider always has something to show. */
    out->turbo_mask = 0;
    out->turbo_hz = 10;
    out->toggle_mask = 0;

    /* v1.2: touchpad and IMU passthrough are on for every built-in slot. */
    out->touch_passthrough = true;
    out->imu_passthrough = true;

    switch (slot) {
    case 1:
        snprintf(out->name, sizeof(out->name), "FPS Crisp");
        out->led_r = 0;
        out->led_g = 220;
        out->led_b = 255;
        stick_defaults(&out->ls, 6, DSPLUS_CURVE_LINEAR, false);
        stick_defaults(&out->rs, 5, DSPLUS_CURVE_QUICK, false);
        trigger_defaults(&out->l2, 0, 20);
        trigger_defaults(&out->r2, 0, 20);

        /* The one hardware-trigger profile: a short take-up wall on L2 and a
         * single click stop on R2, both at full strength. */
        out->l2.mode = DSPLUS_TRIG_HAIR_WALL;
        out->l2.start_zone = 2;
        out->l2.strength = 8;
        out->r2.mode = DSPLUS_TRIG_CLICK_STOP;
        out->r2.start_zone = 2;
        out->r2.strength = 8;
        break;

    case 2:
        snprintf(out->name, sizeof(out->name), "Anti-Drift");
        out->led_r = 255;
        out->led_g = 160;
        out->led_b = 0;
        stick_defaults(&out->ls, 14, DSPLUS_CURVE_PRECISE, true);
        stick_defaults(&out->rs, 14, DSPLUS_CURVE_PRECISE, true);
        trigger_defaults(&out->l2, 0, 100);
        trigger_defaults(&out->r2, 0, 100);
        break;

    case 3:
        snprintf(out->name, sizeof(out->name), "Remap Test");
        out->led_r = 200;
        out->led_g = 40;
        out->led_b = 255;
        stick_defaults(&out->ls, 5, DSPLUS_CURVE_LINEAR, false);
        stick_defaults(&out->rs, 5, DSPLUS_CURVE_LINEAR, false);
        trigger_defaults(&out->l2, 0, 100);
        trigger_defaults(&out->r2, 0, 100);
        out->remap[DSPLUS_BTN_CROSS] = (int8_t)DSPLUS_BTN_CIRCLE;
        out->remap[DSPLUS_BTN_CIRCLE] = (int8_t)DSPLUS_BTN_CROSS;
        break;

    case 0:
    default:
        snprintf(out->name, sizeof(out->name), "Default");
        out->led_r = 0;
        out->led_g = 64;
        out->led_b = 255;
        stick_defaults(&out->ls, 5, DSPLUS_CURVE_LINEAR, false);
        stick_defaults(&out->rs, 5, DSPLUS_CURVE_LINEAR, false);
        trigger_defaults(&out->l2, 0, 100);
        trigger_defaults(&out->r2, 0, 100);
        break;
    }
}

/* ---- Serialisation ------------------------------------------------------ */

static int write_all(int fd, const char *buf, size_t len)
{
    size_t off = 0;

    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            return -1;
        off += (size_t)n;
    }
    return 0;
}

static void save_stick(char *buf, size_t cap, size_t *len, const char *prefix,
                       const dsplus_stick_cfg_t *s)
{
    buf_add(buf, cap, len, "%s_deadzone=%d\n", prefix, s->deadzone_pct);
    buf_add(buf, cap, len, "%s_outer=%d\n", prefix, s->outer_pct);
    buf_add(buf, cap, len, "%s_center_x=%d\n", prefix, s->center_x);
    buf_add(buf, cap, len, "%s_center_y=%d\n", prefix, s->center_y);
    buf_add(buf, cap, len, "%s_auto_drift=%d\n", prefix, s->auto_drift ? 1 : 0);
    buf_add(buf, cap, len, "%s_curve=%s\n", prefix,
            dsplus_curve_name(s->curve));
    buf_add(buf, cap, len, "%s_curve_adj=%d\n", prefix, s->curve_adj);
    buf_add(buf, cap, len, "%s_anti_dz=%d\n", prefix, s->anti_dz);
    buf_add(buf, cap, len, "%s_invert_y=%d\n", prefix, s->invert_y ? 1 : 0);
}

size_t dsplus_profile_format(int slot, const dsplus_profile_t *p, char *buf,
                             size_t cap)
{
    size_t len = 0;

    if (!buf || cap == 0)
        return 0;

    buf[0] = '\0';
    if (!p)
        return 0;

    buf_add(buf, cap, &len, "# DualSensePlus+ profile %d\n", slot);
    buf_add(buf, cap, &len, "# key=value; edits are re-read on connect\n");
    buf_add(buf, cap, &len, "name=%s\n\n", p->name);

    save_stick(buf, cap, &len, "ls", &p->ls);
    save_stick(buf, cap, &len, "rs", &p->rs);

    buf_add(buf, cap, &len, "l2_deadzone=%d\n", p->l2.deadzone_pct);
    buf_add(buf, cap, &len, "l2_hair=%d\n", p->l2.hair_pct);
    buf_add(buf, cap, &len, "l2_trig_mode=%s\n",
            dsplus_trig_mode_name(p->l2.mode));
    buf_add(buf, cap, &len, "l2_trig_start=%d\n", p->l2.start_zone);
    buf_add(buf, cap, &len, "l2_trig_strength=%d\n", p->l2.strength);
    buf_add(buf, cap, &len, "r2_deadzone=%d\n", p->r2.deadzone_pct);
    buf_add(buf, cap, &len, "r2_hair=%d\n", p->r2.hair_pct);
    buf_add(buf, cap, &len, "r2_trig_mode=%s\n",
            dsplus_trig_mode_name(p->r2.mode));
    buf_add(buf, cap, &len, "r2_trig_start=%d\n", p->r2.start_zone);
    buf_add(buf, cap, &len, "r2_trig_strength=%d\n", p->r2.strength);

    buf_add(buf, cap, &len, "led_r=%d\n", p->led_r);
    buf_add(buf, cap, &len, "led_g=%d\n", p->led_g);
    buf_add(buf, cap, &len, "led_b=%d\n\n", p->led_b);

    for (int i = 0; i < DSPLUS_BTN_COUNT; i++) {
        char key[DSPLUS_PROFILE_NAME_MAX];
        int dst = p->remap[i];

        lower_copy(key, sizeof(key), k_button_names[i]);
        buf_add(buf, cap, &len, "remap_%s=%s\n", key,
                (dst >= 0 && dst < DSPLUS_BTN_STANDARD_COUNT)
                    ? k_button_names[dst]
                    : "none");
    }

    /* The chord table repeats the same source names, one line per source. */
    for (int i = 0; i < DSPLUS_BTN_COUNT; i++) {
        char key[DSPLUS_PROFILE_NAME_MAX];
        int dst = p->remap2[i];

        lower_copy(key, sizeof(key), k_button_names[i]);
        buf_add(buf, cap, &len, "remap2_%s=%s\n", key,
                (dst >= 0 && dst < DSPLUS_BTN_STANDARD_COUNT)
                    ? k_button_names[dst]
                    : "none");
    }

    {
        char mask[128];

        buf_add(buf, cap, &len, "turbo_hz=%d\n", p->turbo_hz);

        format_mask(mask, sizeof(mask), p->turbo_mask);
        buf_add(buf, cap, &len, "turbo_mask=%s\n", mask);

        format_mask(mask, sizeof(mask), p->toggle_mask);
        buf_add(buf, cap, &len, "toggle_mask=%s\n", mask);
    }

    buf_add(buf, cap, &len, "touch_passthrough=%d\n",
            p->touch_passthrough ? 1 : 0);
    buf_add(buf, cap, &len, "imu_passthrough=%d\n", p->imu_passthrough ? 1 : 0);

    return len;
}

int dsplus_profile_save(int slot, const dsplus_profile_t *p)
{
    if (!p || slot < 0 || slot >= DSPLUS_PROFILE_SLOTS)
        return -1;

    char path[DSPLUS_PROFILE_PATH_MAX];
    char buf[DSPLUS_PROFILE_FILE_MAX];

    slot_path(slot, path, sizeof(path));

    size_t len = dsplus_profile_format(slot, p, buf, sizeof(buf));

    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) {
        DSPLUS_LOG("profiles: cannot write %s errno=%d", path, errno);
        return -1;
    }

    int rc = write_all(fd, buf, len);
    close(fd);

    if (rc != 0)
        DSPLUS_LOG("profiles: write %s failed errno=%d", path, errno);

    return rc;
}

/* ---- Parsing ------------------------------------------------------------ */

static void apply_stick(dsplus_stick_cfg_t *s, const char *key,
                        const char *val)
{
    if (ieq(key, "deadzone"))
        s->deadzone_pct = clamp_int(parse_int(val, s->deadzone_pct), 0, 40);
    else if (ieq(key, "outer"))
        s->outer_pct = clamp_int(parse_int(val, s->outer_pct), 0, 20);
    else if (ieq(key, "center_x"))
        s->center_x = clamp_int(parse_int(val, s->center_x), -20, 20);
    else if (ieq(key, "center_y"))
        s->center_y = clamp_int(parse_int(val, s->center_y), -20, 20);
    else if (ieq(key, "auto_drift"))
        s->auto_drift = parse_bool(val, s->auto_drift);
    else if (ieq(key, "curve")) {
        dsplus_curve_t c;
        if (curve_from_name(val, &c) == 0)
            s->curve = c;
    } else if (ieq(key, "curve_adj"))
        s->curve_adj = clamp_int(parse_int(val, s->curve_adj), -5, 5);
    else if (ieq(key, "anti_dz"))
        s->anti_dz = clamp_int(parse_int(val, s->anti_dz), 0, 30);
    else if (ieq(key, "invert_y"))
        s->invert_y = parse_bool(val, s->invert_y);
}

/* Applies one remap line to the primary or the chord table. Both use the same
 * source and destination names; only the array differs. */
static void apply_remap(int8_t *table, const char *key, const char *val)
{
    for (int i = 0; i < DSPLUS_BTN_COUNT; i++) {
        if (!ieq(key, k_button_names[i]))
            continue;

        if (ieq(val, "none") || ieq(val, "")) {
            table[i] = -1;
            return;
        }

        int dst = button_from_name(val);
        if (dst >= 0 && dst < DSPLUS_BTN_STANDARD_COUNT)
            table[i] = (int8_t)dst;
        return;
    }
}

static void apply_kv(dsplus_profile_t *p, const char *key, const char *val)
{
    if (ieq(key, "name")) {
        if (*val)
            snprintf(p->name, sizeof(p->name), "%s", val);
        return;
    }

    if (starts_with_ci(key, "ls_")) {
        apply_stick(&p->ls, key + 3, val);
        return;
    }
    if (starts_with_ci(key, "rs_")) {
        apply_stick(&p->rs, key + 3, val);
        return;
    }

    if (ieq(key, "l2_deadzone")) {
        p->l2.deadzone_pct = clamp_int(parse_int(val, p->l2.deadzone_pct), 0, 50);
        return;
    }
    if (ieq(key, "l2_hair")) {
        p->l2.hair_pct = clamp_int(parse_int(val, p->l2.hair_pct), 5, 100);
        return;
    }
    if (ieq(key, "l2_trig_mode")) {
        int m = trig_mode_from_name(val);
        if (m >= 0)
            p->l2.mode = (dsplus_trig_mode_t)m;
        return;
    }
    if (ieq(key, "l2_trig_start")) {
        p->l2.start_zone = clamp_int(parse_int(val, p->l2.start_zone), 0, 9);
        return;
    }
    if (ieq(key, "l2_trig_strength")) {
        p->l2.strength = clamp_int(parse_int(val, p->l2.strength), 1, 8);
        return;
    }
    if (ieq(key, "r2_deadzone")) {
        p->r2.deadzone_pct = clamp_int(parse_int(val, p->r2.deadzone_pct), 0, 50);
        return;
    }
    if (ieq(key, "r2_hair")) {
        p->r2.hair_pct = clamp_int(parse_int(val, p->r2.hair_pct), 5, 100);
        return;
    }
    if (ieq(key, "r2_trig_mode")) {
        int m = trig_mode_from_name(val);
        if (m >= 0)
            p->r2.mode = (dsplus_trig_mode_t)m;
        return;
    }
    if (ieq(key, "r2_trig_start")) {
        p->r2.start_zone = clamp_int(parse_int(val, p->r2.start_zone), 0, 9);
        return;
    }
    if (ieq(key, "r2_trig_strength")) {
        p->r2.strength = clamp_int(parse_int(val, p->r2.strength), 1, 8);
        return;
    }

    if (ieq(key, "led_r")) {
        p->led_r = (uint8_t)clamp_int(parse_int(val, p->led_r), 0, 255);
        return;
    }
    if (ieq(key, "led_g")) {
        p->led_g = (uint8_t)clamp_int(parse_int(val, p->led_g), 0, 255);
        return;
    }
    if (ieq(key, "led_b")) {
        p->led_b = (uint8_t)clamp_int(parse_int(val, p->led_b), 0, 255);
        return;
    }

    if (ieq(key, "turbo_hz")) {
        p->turbo_hz = clamp_int(parse_int(val, p->turbo_hz), 2, 25);
        return;
    }
    if (ieq(key, "turbo_mask")) {
        p->turbo_mask = parse_mask(val);
        return;
    }
    if (ieq(key, "toggle_mask")) {
        p->toggle_mask = parse_mask(val);
        return;
    }

    /* v1.2 passthrough switches, written by the web UI as 1/0. */
    if (ieq(key, "touch_passthrough")) {
        p->touch_passthrough = parse_bool(val, p->touch_passthrough);
        return;
    }
    if (ieq(key, "imu_passthrough")) {
        p->imu_passthrough = parse_bool(val, p->imu_passthrough);
        return;
    }

    /* Chord lines are checked first: "remap2_x" would never match "remap_",
     * but keeping the more specific prefix ahead makes that explicit. */
    if (starts_with_ci(key, "remap2_")) {
        apply_remap(p->remap2, key + 7, val);
        return;
    }
    if (starts_with_ci(key, "remap_"))
        apply_remap(p->remap, key + 6, val);
}

static void apply_line(dsplus_profile_t *p, char *line)
{
    char *s = trim(line);
    if (*s == '\0' || *s == '#')
        return;

    char *eq = strchr(s, '=');
    if (!eq)
        return;

    *eq = '\0';
    apply_kv(p, trim(s), trim(eq + 1));
}

int dsplus_profile_load(int slot, dsplus_profile_t *out)
{
    if (!out)
        return -1;

    /* Defaults first: every field keeps a valid value even if the file is
     * missing, short, or full of unknown keys. */
    dsplus_profile_defaults(slot, out);
    if (slot < 0 || slot >= DSPLUS_PROFILE_SLOTS)
        return -1;

    char path[DSPLUS_PROFILE_PATH_MAX];
    slot_path(slot, path, sizeof(path));

    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        DSPLUS_LOG("profiles: %s missing, using slot defaults", path);
        return -1;
    }

    static char buf[DSPLUS_PROFILE_FILE_MAX];
    ssize_t got = read(fd, buf, sizeof(buf) - 1);
    close(fd);

    if (got <= 0) {
        DSPLUS_LOG("profiles: %s empty or unreadable errno=%d", path, errno);
        return -1;
    }

    buf[got] = '\0';

    char *line = buf;
    while (*line) {
        char *eol = strchr(line, '\n');
        if (eol)
            *eol = '\0';

        apply_line(out, line);

        if (!eol)
            break;
        line = eol + 1;
    }

    return 0;
}

/* Applies request text on top of an existing profile. The text is copied into
 * a scratch buffer first because apply_line() trims in place. A body larger
 * than the scratch buffer is truncated, never trusted further. */
int dsplus_profile_apply_text(dsplus_profile_t *p, const char *text, size_t len)
{
    if (!p || !text || len == 0)
        return -1;

    char scratch[DSPLUS_PROFILE_BODY_MAX];
    size_t cap = sizeof(scratch) - 1;

    if (len > cap)
        len = cap;

    memcpy(scratch, text, len);
    scratch[len] = '\0';

    int applied = 0;
    char *line = scratch;

    while (*line) {
        char *eol = strchr(line, '\n');
        if (eol)
            *eol = '\0';

        char *s = trim(line);
        if (*s != '\0' && *s != '#')
            applied++;

        apply_line(p, line);

        if (!eol)
            break;
        line = eol + 1;
    }

    return applied > 0 ? 0 : -1;
}

int dsplus_profile_active_load(void)
{
    char buf[32];
    char path[DSPLUS_PROFILE_PATH_MAX];

    active_file_path(path, sizeof(path));

    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return 0;

    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);

    if (n <= 0)
        return 0;

    buf[n] = '\0';

    long v = strtol(buf, NULL, 10);
    if (v < 0 || v >= DSPLUS_PROFILE_SLOTS)
        return 0;

    return (int)v;
}

int dsplus_profile_active_save(int slot)
{
    if (slot < 0 || slot >= DSPLUS_PROFILE_SLOTS)
        return -1;

    char buf[32];
    char path[DSPLUS_PROFILE_PATH_MAX];
    int len = snprintf(buf, sizeof(buf), "%d\n", slot);
    if (len <= 0)
        return -1;

    active_file_path(path, sizeof(path));

    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) {
        DSPLUS_LOG("profiles: cannot write %s errno=%d", path, errno);
        return -1;
    }

    int rc = write_all(fd, buf, (size_t)len);
    close(fd);
    return rc;
}

int dsplus_profile_ensure(void)
{
    char dir[DSPLUS_PROFILE_PATH_MAX];
    char active_p[DSPLUS_PROFILE_PATH_MAX];

    profile_dir_path(dir, sizeof(dir));
    active_file_path(active_p, sizeof(active_p));

    if (dsplus_mkdir(dir) != 0 && errno != EEXIST) {
        DSPLUS_LOG("profiles: mkdir %s failed errno=%d", dir, errno);
        return -1;
    }

    for (int slot = 0; slot < DSPLUS_PROFILE_SLOTS; slot++) {
        char path[DSPLUS_PROFILE_PATH_MAX];
        slot_path(slot, path, sizeof(path));

        if (access(path, F_OK) == 0)
            continue;

        dsplus_profile_t p;
        dsplus_profile_defaults(slot, &p);

        if (dsplus_profile_save(slot, &p) != 0)
            return -1;

        DSPLUS_LOG("profiles: created %s (%s)", path, p.name);
    }

    if (access(active_p, F_OK) != 0) {
        dsplus_profile_active_save(0);
        DSPLUS_LOG("profiles: %s initialised to slot 0", active_p);
    }

    return 0;
}
