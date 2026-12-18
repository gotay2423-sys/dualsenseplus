/*
 * DualSensePlus+ - DualSense USB report parsing and read-only feature reports.
 *
 * Report layouts are from the Linux hid-playstation driver and dualsensectl;
 * the NVS lock-status query is the read-only status read used by the
 * DualSense diagnostic tools, and is the ONLY thing in this project that
 * transmits to the controller.
 *
 * GUARDRAIL: outside the Phase 3B calibration block at the end of this file
 * (compiled only when DSPLUS_ENABLE_NVS_CAL is 1) nothing here transmits an
 * unlock opcode or a calibration write. That block is the single exception,
 * refuses any controller that is not a standard DualSense, and is reachable
 * only through the guarded /api/calibrate endpoint.
 */

#include "ds5_hid.h"

#include <errno.h>
#ifndef _WIN32
#include <pthread.h>
#include <time.h>
#endif
#include <stdio.h>
#include <string.h>

/* Report 0x20 is 64 bytes on USB. */
#define DSPLUS_FW_INFO_REPORT_ID  0x20
#define DSPLUS_FW_INFO_REPORT_LEN 64

/* Report 0x81 carries the NVS status word; 0x80 selects which status is
 * returned. Payload {0x03, 0x03} means "report lock state", nothing more. */
#define DSPLUS_NVS_REPORT_ID        0x80
#define DSPLUS_NVS_STATUS_REPORT_ID 0x81
#define DSPLUS_NVS_QUERY_LEN        64
#define DSPLUS_NVS_STATUS_OFFSET    1
#define DSPLUS_NVS_LOCKED_WORD      0x03030201u
#define DSPLUS_NVS_UNLOCKED_WORD    0x03030200u
#define DSPLUS_NVS_SETTLE_MS        40

/* USB Output Report 0x02 (lightbar + player LEDs) is 48 bytes including the
 * report id. Offsets below follow the hid-playstation output layout. */
#define DSPLUS_OUT_REPORT_ID        0x02
#define DSPLUS_OUT_REPORT_LEN       48
#define DSPLUS_OUT_VALID0           1
#define DSPLUS_OUT_VALID1           2
#define DSPLUS_OUT_VALID2           39
#define DSPLUS_OUT_LIGHTBAR_SETUP   42
#define DSPLUS_OUT_PLAYER_LEDS      44
#define DSPLUS_OUT_LIGHTBAR_RED     45
#define DSPLUS_OUT_LIGHTBAR_GREEN   46
#define DSPLUS_OUT_LIGHTBAR_BLUE    47

/* v1.4 rumble: bytes 3 (right, weak) and 4 (left, strong) with their own
 * valid0 enable bits, exactly like the DS5 reference layout. */
#define DSPLUS_OUT_RUMBLE_R_ENABLE  0x01
#define DSPLUS_OUT_RUMBLE_L_ENABLE  0x02
#define DSPLUS_OUT_RUMBLE_R         3
#define DSPLUS_OUT_RUMBLE_L         4

/* Adaptive trigger blocks inside the same report: 11 bytes each, right trigger
 * first. The valid0 bits in byte 1 tell the firmware to apply them. */
#define DSPLUS_OUT_R_TRIG_ENABLE    0x04
#define DSPLUS_OUT_L_TRIG_ENABLE    0x08
#define DSPLUS_OUT_R_TRIG_OFF       11
#define DSPLUS_OUT_L_TRIG_OFF       22
#define DSPLUS_OUT_TRIG_BLOCK_LEN   11

/* Trigger effect modes, as the controller's own effect encoder expects them. */
#define DSPLUS_OUT_TRIG_OFF_MODE    0x05
#define DSPLUS_OUT_TRIG_FEEDBACK    0x21
#define DSPLUS_OUT_TRIG_WEAPON      0x25

/* valid_flag1 bits: enable the lightbar and the player indicator only, so
 * rumble and the adaptive triggers stay exactly as the game left them. */
#define DSPLUS_OUT_LIGHTBAR_ENABLE  0x04
#define DSPLUS_OUT_PLAYER_ENABLE    0x10

/* valid_flag2 bit: enable the lightbar setup field. */
#define DSPLUS_OUT_LIGHTBAR_SETUP_ENABLE 0x02

/* lightbar_setup: light on, which also cancels the power-on fade. */
#define DSPLUS_OUT_LIGHTBAR_ON      0x02

#ifdef _WIN32
static volatile LONG g_feature_lock_val;
static int feat_mutex_trylock(void)
{
    return InterlockedCompareExchange(&g_feature_lock_val, 1, 0) == 0 ? 0 : -1;
}
static void feat_mutex_unlock(void)
{
    InterlockedExchange(&g_feature_lock_val, 0);
}
#else
static pthread_mutex_t g_feature_lock = PTHREAD_MUTEX_INITIALIZER;
static int feat_mutex_trylock(void)
{
    return pthread_mutex_trylock(&g_feature_lock) == 0 ? 0 : -1;
}
static void feat_mutex_unlock(void)
{
    pthread_mutex_unlock(&g_feature_lock);
}
#endif
static bool g_poisoned;

static uint64_t mono_ms(void)
{
    return dsplus_mono_ms();
}

static void sleep_ms(int ms)
{
    dsplus_sleep_ms(ms);
}

void dsplus_hid_mark_poisoned(void)
{
    g_poisoned = true;
}

bool dsplus_hid_is_poisoned(void)
{
    return g_poisoned;
}

void dsplus_hid_reset(void)
{
    g_poisoned = false;
}

const char *dsplus_model_name(dsplus_model_t model)
{
    switch (model) {
    case DSPLUS_MODEL_DUALSENSE:      return "DualSense";
    case DSPLUS_MODEL_DUALSENSE_EDGE: return "DualSense Edge";
    default:                          return "unknown";
    }
}

static dsplus_model_t model_from_pid(uint16_t pid)
{
    if (pid == DSPLUS_PID_DUALSENSE_EDGE)
        return DSPLUS_MODEL_DUALSENSE_EDGE;
    if (pid == DSPLUS_PID_DUALSENSE)
        return DSPLUS_MODEL_DUALSENSE;
    return DSPLUS_MODEL_UNKNOWN;
}

dsplus_model_t dsplus_hid_model_for(uint16_t pid)
{
    return model_from_pid(pid);
}

/* Serialise feature traffic, but never block the input path for longer than
 * the budget. A controller that will not answer is marked poisoned so the
 * rest of the session stops touching control transfers. */
static bool feature_lock(void)
{
    uint64_t start = mono_ms();

    for (;;) {
        if (feat_mutex_trylock() == 0)
            return true;

        if (mono_ms() - start >= (uint64_t)DSPLUS_FEATURE_TIMEOUT_MS) {
            dsplus_hid_mark_poisoned();
            DSPLUS_LOG("feature channel timeout after %d ms, handle poisoned",
                       DSPLUS_FEATURE_TIMEOUT_MS);
            return false;
        }
        sleep_ms(1);
    }
}

static void feature_unlock(void)
{
    feat_mutex_unlock();
}

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

/* The motion samples are signed; the cast is what makes 0xFFFF read -1. */
static int16_t le16s(const uint8_t *p)
{
    return (int16_t)le16(p);
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int dsplus_hid_parse(const uint8_t *buf, int len, dsplus_input_t *out)
{
    if (!buf || !out || len < DSPLUS_DS5_REPORT_LEN)
        return -1;
    if (buf[0] != DSPLUS_DS5_REPORT_ID_INPUT)
        return -1;

    memset(out, 0, sizeof(*out));

    /* Report ID occupies byte 0; the 63-byte common report starts at 1. */
    out->lx  = buf[1];
    out->ly  = buf[2];
    out->rx  = buf[3];
    out->ry  = buf[4];
    out->l2  = buf[5];
    out->r2  = buf[6];
    out->seq = buf[7];

    out->buttons[0] = buf[8];
    out->buttons[1] = buf[9];
    out->buttons[2] = buf[10];
    out->buttons[3] = buf[11];

    out->hat = (uint8_t)(out->buttons[0] & 0x0F);

    out->square   = (out->buttons[0] & 0x10) != 0;
    out->cross    = (out->buttons[0] & 0x20) != 0;
    out->circle   = (out->buttons[0] & 0x40) != 0;
    out->triangle = (out->buttons[0] & 0x80) != 0;

    out->l1       = (out->buttons[1] & 0x01) != 0;
    out->r1       = (out->buttons[1] & 0x02) != 0;
    out->l2_down  = (out->buttons[1] & 0x04) != 0;
    out->r2_down  = (out->buttons[1] & 0x08) != 0;
    out->create   = (out->buttons[1] & 0x10) != 0;
    out->options  = (out->buttons[1] & 0x20) != 0;
    out->l3       = (out->buttons[1] & 0x40) != 0;
    out->r3       = (out->buttons[1] & 0x80) != 0;

    out->ps       = (out->buttons[2] & 0x01) != 0;
    out->touchpad = (out->buttons[2] & 0x02) != 0;
    out->mute     = (out->buttons[2] & 0x04) != 0;

    /* Edge-only paddles and function buttons share the upper nibble. A
     * standard DualSense never sets them. */
    out->fn1          = (out->buttons[2] & 0x10) != 0;
    out->fn2          = (out->buttons[2] & 0x20) != 0;
    out->left_paddle  = (out->buttons[2] & 0x40) != 0;
    out->right_paddle = (out->buttons[2] & 0x80) != 0;

    /* Motion: gyro at 16..21, accel at 22..27, both int16 LE. hid-playstation
     * reads the same six words; nothing is rescaled here. */
    out->gyro_x  = le16s(&buf[16]);
    out->gyro_y  = le16s(&buf[18]);
    out->gyro_z  = le16s(&buf[20]);
    out->accel_x = le16s(&buf[22]);
    out->accel_y = le16s(&buf[24]);
    out->accel_z = le16s(&buf[26]);

    /* Touchpad: two 4-byte contacts at 33 and 37. A contact is present while
     * bit 7 of its first byte is clear, which is how the firmware marks a
     * lifted finger. X and Y are 12-bit; they are clamped to the pad instead
     * of trusted, so a noisy report cannot place a dot outside 1920x1080. */
    for (int i = 0; i < 2; i++) {
        const uint8_t *tp = &buf[33 + i * 4];
        int x = (int)(tp[1] | ((tp[2] & 0x0F) << 8));
        int y = (int)((tp[2] >> 4) | (tp[3] << 4));

        out->touch_active[i] = (tp[0] & 0x80) == 0;
        out->touch_id[i] = (uint8_t)(tp[0] & 0x7F);

        if (x > 1919)
            x = 1919;
        if (y > 1079)
            y = 1079;

        out->touch_x[i] = (uint16_t)x;
        out->touch_y[i] = (uint16_t)y;
    }

    /* Battery: byte 53 packs a 4-bit charge state over a 4-bit fuel level.
     * Level 10 is kept as 100% rather than 105, and an unrecognised state is
     * surfaced as "unknown" instead of a number that looks real. */
    {
        uint8_t st = buf[53];
        uint8_t level = (uint8_t)(st & 0x0F);
        uint8_t chg = (uint8_t)((st >> 4) & 0x0F);

        if (chg == 0x02) {
            out->battery_state = 2;
            out->battery_pct = 100;
        } else if (chg == 0x00 || chg == 0x01) {
            int pct = (int)level * 10 + 5;

            if (pct > 100)
                pct = 100;
            out->battery_state = chg;
            out->battery_pct = (uint8_t)pct;
        } else {
            out->battery_state = 3;
            out->battery_pct = 0;
        }
    }

    return 0;
}

int dsplus_hid_read_fw_info(dsplus_ugen_t *dev, dsplus_fw_info_t *out)
{
    uint8_t buf[DSPLUS_FW_INFO_REPORT_LEN];

    if (!dev || !out)
        return -1;
    memset(out, 0, sizeof(*out));

    if (g_poisoned)
        return -1;

    if (!feature_lock())
        return -1;

    errno = 0;
    int n = dsplus_ugen_get_feature(dev, DSPLUS_FW_INFO_REPORT_ID, buf, sizeof(buf));
    int xerr = errno;
    feature_unlock();

    /* Exact control-transfer outcome, so a failing unit can be diagnosed from
     * the log alone instead of by re-flashing a build with more prints. */
    DSPLUS_LOG("feature 0x%02X GET_REPORT: rc=%d errno=%d id=0x%02X",
               DSPLUS_FW_INFO_REPORT_ID, n, xerr, buf[0]);

    if (n < 0 || buf[0] != DSPLUS_FW_INFO_REPORT_ID) {
        DSPLUS_LOG("firmware info read failed (n=%d, id=0x%02X)", n, buf[0]);
        return -1;
    }

    memcpy(out->build_date, &buf[1], 11);
    out->build_date[11] = '\0';
    memcpy(out->build_time, &buf[12], 8);
    out->build_time[8] = '\0';

    out->fw_type        = le16(&buf[20]);
    out->sw_series      = le16(&buf[22]);
    out->hw_version     = le32(&buf[24]);
    out->fw_version     = le32(&buf[28]);
    out->update_version = le16(&buf[44]);
    out->valid = true;
    return 0;
}

int dsplus_hid_read_nvs_status(dsplus_ugen_t *dev, dsplus_nvs_status_t *out)
{
#if !DSPLUS_ENABLE_NVS_STATUS
    /* Compiled out with the guardrail switch, so no SET_REPORT exists in this
     * build at all. */
    (void)dev;
    (void)out;
    return -1;
#else
    uint8_t query[DSPLUS_NVS_QUERY_LEN];
    uint8_t status[DSPLUS_NVS_QUERY_LEN];

    if (!dev || !out)
        return -1;
    memset(out, 0, sizeof(*out));

    if (g_poisoned)
        return -1;

    /* Read-only status query: report 0x80, sub-command 3,3 = "lock state".
     * This is not the unlock sequence and does not touch calibration data. */
    memset(query, 0, sizeof(query));
    query[0] = DSPLUS_NVS_REPORT_ID;
    query[1] = 0x03;
    query[2] = 0x03;

    if (!feature_lock())
        return -1;

    errno = 0;
    int set_rc = dsplus_ugen_set_feature(dev, DSPLUS_NVS_REPORT_ID, query, sizeof(query));
    int set_err = errno;
    DSPLUS_LOG("feature 0x%02X SET_REPORT (lock status query): rc=%d errno=%d",
               DSPLUS_NVS_REPORT_ID, set_rc, set_err);

    if (set_rc >= 0)
        sleep_ms(DSPLUS_NVS_SETTLE_MS);

    memset(status, 0, sizeof(status));
    int n = -1;
    int get_err = 0;
    if (set_rc >= 0) {
        errno = 0;
        n = dsplus_ugen_get_feature(dev, DSPLUS_NVS_STATUS_REPORT_ID, status, sizeof(status));
        get_err = errno;
        DSPLUS_LOG("feature 0x%02X GET_REPORT: rc=%d errno=%d id=0x%02X",
                   DSPLUS_NVS_STATUS_REPORT_ID, n, get_err, status[0]);
    }

    feature_unlock();

    if (n < 0 || status[0] != DSPLUS_NVS_STATUS_REPORT_ID) {
        DSPLUS_LOG("NVS status read failed (set=%d, get=%d, id=0x%02X)",
                   set_rc, n, status[0]);
        return -1;
    }

    /* The status word is big-endian at offset 1. */
    out->raw = ((uint32_t)status[DSPLUS_NVS_STATUS_OFFSET] << 24) |
               ((uint32_t)status[DSPLUS_NVS_STATUS_OFFSET + 1] << 16) |
               ((uint32_t)status[DSPLUS_NVS_STATUS_OFFSET + 2] << 8) |
               ((uint32_t)status[DSPLUS_NVS_STATUS_OFFSET + 3]);
    out->when_ms = mono_ms();

    if (out->raw == DSPLUS_NVS_LOCKED_WORD) {
        out->locked = true;
        out->valid = true;
        return 0;
    }
    if (out->raw == DSPLUS_NVS_UNLOCKED_WORD) {
        out->locked = false;
        out->valid = true;
        return 0;
    }

    DSPLUS_LOG("NVS status word unrecognised: 0x%08X", out->raw);
    return -1;
#endif
}

/* ---- Output report 0x02: lightbar, player LEDs, adaptive triggers --------
 *
 * The PlayStation button LED ring belongs to the firmware, which drives it
 * from the player assignment; this report sets the lightbar colour, the five
 * player LEDs and, when a profile asks for it, the L2/R2 adaptive trigger
 * effect. Rumble and audio bytes stay zero with their valid bits clear, and a
 * trigger whose pointer is NULL keeps its valid bit clear too, so a game's own
 * effect is not overwritten by a lights-only update.
 */
/* Encode one 11-byte adaptive trigger block.
 *
 * OFF is not "all zeroes": the firmware reads a 0x05 mode byte as "no effect",
 * which is what clears an effect a game left behind. HAIR_WALL and RIGID both
 * use the 10-zone Feedback effect (0x21): a 16-bit active-zone mask plus ten
 * 3-bit force factors packed into 30 of the 32 force bits. CLICK_STOP uses
 * Weapon (0x25): two active zone bits and one force byte.
 *
 * start_zone/strength are clamped here rather than trusted, because the values
 * arrive from a hand-editable config file and from the web form. */
static void encode_trigger_block(uint8_t blk[DSPLUS_OUT_TRIG_BLOCK_LEN],
                                 dsplus_trig_mode_t mode,
                                 int start_zone, int strength)
{
    uint8_t fv;

    memset(blk, 0, DSPLUS_OUT_TRIG_BLOCK_LEN);

    if (strength < 1)
        strength = 1;
    if (strength > 8)
        strength = 8;
    fv = (uint8_t)((strength - 1) & 0x07);

    switch (mode) {
    case DSPLUS_TRIG_HAIR_WALL:
    case DSPLUS_TRIG_RIGID: {
        int pos = (mode == DSPLUS_TRIG_RIGID) ? 0 : start_zone;
        uint16_t active = 0;
        uint32_t forces = 0;

        if (pos < 0)
            pos = 0;
        if (pos > 9)
            pos = 9;

        for (int i = pos; i < 10; i++) {
            active |= (uint16_t)(1u << i);
            forces |= ((uint32_t)fv << (3 * i));
        }

        blk[0] = DSPLUS_OUT_TRIG_FEEDBACK;
        blk[1] = (uint8_t)(active & 0xFF);
        blk[2] = (uint8_t)((active >> 8) & 0xFF);
        blk[3] = (uint8_t)(forces & 0xFF);
        blk[4] = (uint8_t)((forces >> 8) & 0xFF);
        blk[5] = (uint8_t)((forces >> 16) & 0xFF);
        blk[6] = (uint8_t)((forces >> 24) & 0xFF);
        break;
    }

    case DSPLUS_TRIG_CLICK_STOP: {
        int start = start_zone;
        int end;
        uint16_t zones;

        if (start < 2)
            start = 2;
        if (start > 7)
            start = 7;
        end = start + 1;
        if (end < 3)
            end = 3;
        if (end > 8)
            end = 8;

        zones = (uint16_t)((1u << start) | (1u << end));

        blk[0] = DSPLUS_OUT_TRIG_WEAPON;
        blk[1] = (uint8_t)(zones & 0xFF);
        blk[2] = (uint8_t)((zones >> 8) & 0xFF);
        blk[3] = fv;
        break;
    }

    case DSPLUS_TRIG_OFF:
    default:
        blk[0] = DSPLUS_OUT_TRIG_OFF_MODE;
        break;
    }
}

int dsplus_hid_set_output(dsplus_ugen_t *dev, uint8_t r, uint8_t g, uint8_t b,
                          uint8_t player_mask,
                          const dsplus_trigger_cfg_t *l2,
                          const dsplus_trigger_cfg_t *r2)
{
    uint8_t rpt[DSPLUS_OUT_REPORT_LEN];
    int rc;
    int xerr;

    if (!dev)
        return -1;

    memset(rpt, 0, sizeof(rpt));

    rpt[0]                       = DSPLUS_OUT_REPORT_ID;
    rpt[DSPLUS_OUT_VALID0]       = 0x00;
    rpt[DSPLUS_OUT_VALID1]       = DSPLUS_OUT_LIGHTBAR_ENABLE |
                                   DSPLUS_OUT_PLAYER_ENABLE;
    rpt[DSPLUS_OUT_VALID2]       = DSPLUS_OUT_LIGHTBAR_SETUP_ENABLE;
    rpt[DSPLUS_OUT_LIGHTBAR_SETUP] = DSPLUS_OUT_LIGHTBAR_ON;
    rpt[DSPLUS_OUT_PLAYER_LEDS]  = (uint8_t)(player_mask & 0x1F);
    rpt[DSPLUS_OUT_LIGHTBAR_RED]   = r;
    rpt[DSPLUS_OUT_LIGHTBAR_GREEN] = g;
    rpt[DSPLUS_OUT_LIGHTBAR_BLUE]  = b;

    /* Trigger blocks ride in the same report, each with its own valid bit, so
     * a profile change and its trigger effects land in one transfer. */
    if (r2) {
        rpt[DSPLUS_OUT_VALID0] |= DSPLUS_OUT_R_TRIG_ENABLE;
        encode_trigger_block(&rpt[DSPLUS_OUT_R_TRIG_OFF], r2->mode,
                             r2->start_zone, r2->strength);
    }

    if (l2) {
        rpt[DSPLUS_OUT_VALID0] |= DSPLUS_OUT_L_TRIG_ENABLE;
        encode_trigger_block(&rpt[DSPLUS_OUT_L_TRIG_OFF], l2->mode,
                             l2->start_zone, l2->strength);
    }

    /* Exact endpoint outcome in the log: the only way to tell a working ep3
     * write from a silent one on a unit that shows no light change. */
    errno = 0;
    rc = dsplus_ugen_write(dev, rpt, sizeof(rpt));
    xerr = errno;

    DSPLUS_LOG("output 0x02: rc=%d errno=%d rgb=(%u,%u,%u) player=0x%02X "
               "L2=%s(%d,%d) R2=%s(%d,%d)",
               rc, xerr, (unsigned)r, (unsigned)g, (unsigned)b,
               (unsigned)(player_mask & 0x1F),
               l2 ? dsplus_trig_mode_name(l2->mode) : "unset",
               l2 ? l2->start_zone : 0, l2 ? l2->strength : 0,
               r2 ? dsplus_trig_mode_name(r2->mode) : "unset",
               r2 ? r2->start_zone : 0, r2 ? r2->strength : 0);

    return rc < 0 ? -1 : 0;
}

int dsplus_hid_set_leds(dsplus_ugen_t *dev, uint8_t r, uint8_t g, uint8_t b,
                        uint8_t player_mask)
{
    return dsplus_hid_set_output(dev, r, g, b, player_mask, NULL, NULL);
}

/* ---- v1.4 rumble ---------------------------------------------------------
 *
 * Same report, same endpoint: the lightbar colour and the adaptive trigger
 * effects ride along so a pulse can never blank the slot's look. Bytes 3 and 4
 * are the right and left motors; valid0 bits 0x01/0x02 ask the firmware to
 * apply them. The player-LED valid bit stays clear on purpose: the ring belongs
 * to the slot, not to this pulse, so the controller keeps showing it.
 */
int dsplus_hid_send_rumble(dsplus_ugen_t *dev, const dsplus_profile_t *prof,
                           uint8_t left_motor, uint8_t right_motor)
{
    uint8_t rpt[DSPLUS_OUT_REPORT_LEN];
    int rc;
    int xerr;

    if (!dev)
        return -1;

    memset(rpt, 0, sizeof(rpt));

    rpt[0]                       = DSPLUS_OUT_REPORT_ID;
    rpt[DSPLUS_OUT_VALID0]       = DSPLUS_OUT_RUMBLE_R_ENABLE |
                                   DSPLUS_OUT_RUMBLE_L_ENABLE;
    rpt[DSPLUS_OUT_VALID1]       = DSPLUS_OUT_LIGHTBAR_ENABLE;
    rpt[DSPLUS_OUT_VALID2]       = DSPLUS_OUT_LIGHTBAR_SETUP_ENABLE;
    rpt[DSPLUS_OUT_LIGHTBAR_SETUP] = DSPLUS_OUT_LIGHTBAR_ON;
    rpt[DSPLUS_OUT_RUMBLE_R]     = right_motor;
    rpt[DSPLUS_OUT_RUMBLE_L]     = left_motor;

    if (prof) {
        rpt[DSPLUS_OUT_LIGHTBAR_RED]   = prof->led_r;
        rpt[DSPLUS_OUT_LIGHTBAR_GREEN] = prof->led_g;
        rpt[DSPLUS_OUT_LIGHTBAR_BLUE]  = prof->led_b;
    }

    if (prof) {
        rpt[DSPLUS_OUT_VALID0] |= DSPLUS_OUT_R_TRIG_ENABLE;
        encode_trigger_block(&rpt[DSPLUS_OUT_R_TRIG_OFF], prof->r2.mode,
                             prof->r2.start_zone, prof->r2.strength);
        rpt[DSPLUS_OUT_VALID0] |= DSPLUS_OUT_L_TRIG_ENABLE;
        encode_trigger_block(&rpt[DSPLUS_OUT_L_TRIG_OFF], prof->l2.mode,
                             prof->l2.start_zone, prof->l2.strength);
    }

    errno = 0;
    rc = dsplus_ugen_write(dev, rpt, sizeof(rpt));
    xerr = errno;

    DSPLUS_LOG("output 0x02 rumble: rc=%d errno=%d L=%u R=%u",
               rc, xerr, (unsigned)left_motor, (unsigned)right_motor);

    return rc < 0 ? -1 : 0;
}

/* ---- Phase 3B: hardware stick calibration -------------------------------
 *
 * Everything below is the only code path in DualSensePlus+ that can change the
 * controller's stored calibration. It is compiled in only when
 * DSPLUS_ENABLE_NVS_CAL is 1, refuses any device that is not a standard
 * DualSense (054C:0CE6), respects the poisoned handle and takes the same
 * feature_lock()/feature_unlock() mutex as the read-only queries above, so the
 * input loop can never collide with a calibration transaction.
 *
 * Reports:
 *   0x80 SET_REPORT  unlock {80 03 02 65 32 40 0C} / lock {80 03 01}
 *   0x82 SET_REPORT  calibration command, 64 bytes zero padded
 *   0x83 GET_REPORT  calibration response, 64 bytes
 */

#if DSPLUS_ENABLE_NVS_CAL

#define DSPLUS_CAL_MODEL_MSG "Standard DualSense (054C:0CE6) only"

/* The controller class is fixed for this phase: no Edge, no third-party pad,
 * no unknown PID ever sees a calibration or unlock report. */
static bool cal_device_ok(const dsplus_ugen_t *dev, const char *what,
                          dsplus_cal_result_t *res)
{
    if (dev->pid == DSPLUS_PID_DUALSENSE)
        return true;

    DSPLUS_LOG("%s refused: %s (PID %04X)", what, DSPLUS_CAL_MODEL_MSG,
               (unsigned)dev->pid);

    if (res)
        snprintf(res->msg, sizeof(res->msg), "%s", DSPLUS_CAL_MODEL_MSG);

    return false;
}

static bool cal_ready(const dsplus_ugen_t *dev, const char *what,
                      dsplus_cal_result_t *res)
{
    if (!dev || !dev->open)
        return false;

    if (g_poisoned) {
        DSPLUS_LOG("%s refused: feature channel poisoned", what);
        if (res)
            snprintf(res->msg, sizeof(res->msg), "%s",
                     "feature channel poisoned, reconnect the controller");
        return false;
    }

    return true;
}

/* Shared body of the 0x80 unlock and lock reports: one SET_REPORT, the 40 ms
 * settle the firmware needs, then the read-only 0x81 status query that says
 * whether the state actually changed. */
static int nvs_state_set(dsplus_ugen_t *dev, const uint8_t *payload, int plen,
                         bool want_locked, const char *what,
                         dsplus_nvs_status_t *out)
{
    uint8_t buf[DSPLUS_NVS_QUERY_LEN];
    int set_rc;
    int set_err;

    if (!dev || !out)
        return -1;

    memset(out, 0, sizeof(*out));

    if (!cal_ready(dev, what, NULL) || !cal_device_ok(dev, what, NULL))
        return -1;

    memset(buf, 0, sizeof(buf));
    memcpy(buf, payload, (size_t)plen);

    if (!feature_lock())
        return -1;

    errno = 0;
    set_rc = dsplus_ugen_set_feature(dev, DSPLUS_NVS_REPORT_ID, buf, sizeof(buf));
    set_err = errno;

    if (set_rc >= 0)
        sleep_ms(DSPLUS_NVS_SETTLE_MS);

    feature_unlock();

    DSPLUS_LOG("%s: SET_REPORT 0x%02X rc=%d errno=%d", what,
               DSPLUS_NVS_REPORT_ID, set_rc, set_err);

    if (set_rc < 0) {
        DSPLUS_LOG("%s: failed before the status query (rc=%d errno=%d)",
                   what, set_rc, set_err);
        return -1;
    }

    if (dsplus_hid_read_nvs_status(dev, out) != 0) {
        DSPLUS_LOG("%s: status query after the write failed", what);
        return -1;
    }

    DSPLUS_LOG("%s: NVS now %s (0x%08X)", what,
               out->locked ? "LOCKED" : "UNLOCKED", (unsigned)out->raw);

    if (out->locked != want_locked) {
        DSPLUS_LOG("%s: wanted %s, controller reports %s", what,
                   want_locked ? "LOCKED" : "UNLOCKED",
                   out->locked ? "LOCKED" : "UNLOCKED");
        return -1;
    }

    return 0;
}

#endif /* DSPLUS_ENABLE_NVS_CAL */

int dsplus_hid_nvs_unlock(dsplus_ugen_t *dev, dsplus_nvs_status_t *out)
{
#if !DSPLUS_ENABLE_NVS_CAL
    (void)dev;
    (void)out;
    DSPLUS_LOG("NVS unlock: compiled out (DSPLUS_ENABLE_NVS_CAL 0)");
    return -1;
#else
    /* {80 03 02 65 32 40 0C}: the diagnostic unlock sequence. */
    static const uint8_t k_unlock[] = {
        DSPLUS_NVS_REPORT_ID, 0x03, 0x02, 101, 50, 64, 12
    };

    return nvs_state_set(dev, k_unlock, (int)sizeof(k_unlock), false,
                         "NVS unlock", out);
#endif
}

int dsplus_hid_nvs_lock(dsplus_ugen_t *dev, dsplus_nvs_status_t *out)
{
#if !DSPLUS_ENABLE_NVS_CAL
    (void)dev;
    (void)out;
    DSPLUS_LOG("NVS lock: compiled out (DSPLUS_ENABLE_NVS_CAL 0)");
    return -1;
#else
    /* {80 03 01}: the diagnostic lock sequence. */
    static const uint8_t k_lock[] = { DSPLUS_NVS_REPORT_ID, 0x03, 0x01 };

    return nvs_state_set(dev, k_lock, (int)sizeof(k_lock), true,
                         "NVS lock", out);
#endif
}

int dsplus_hid_cal_step(dsplus_ugen_t *dev, uint8_t cmd, uint8_t target,
                        dsplus_cal_result_t *res)
{
#if !DSPLUS_ENABLE_NVS_CAL
    (void)dev;
    (void)cmd;
    (void)target;
    if (res) {
        memset(res, 0, sizeof(*res));
        snprintf(res->msg, sizeof(res->msg), "%s",
                 "hardware calibration compiled out of this build");
    }
    DSPLUS_LOG("cal 0x%02X: compiled out (DSPLUS_ENABLE_NVS_CAL 0)",
               (unsigned)DSPLUS_CAL_REPORT_SET);
    return -1;
#else
    uint8_t buf[DSPLUS_CAL_REPORT_LEN];
    uint8_t rsp[DSPLUS_CAL_REPORT_LEN];
    uint8_t expect;
    int set_rc = -1;
    int set_err = 0;
    int get_rc = -1;
    int get_err = 0;

    if (!res)
        return -1;

    memset(res, 0, sizeof(*res));
    snprintf(res->msg, sizeof(res->msg), "%s", "calibration not started");
    res->set_rc = -1;
    res->get_rc = -1;

    if (!cal_ready(dev, "cal", res))
        return -1;
    if (!cal_device_ok(dev, "cal", res))
        return -1;

    memset(buf, 0, sizeof(buf));
    buf[0] = DSPLUS_CAL_REPORT_SET;
    buf[1] = cmd;
    buf[2] = DSPLUS_CAL_DEV_STICKS;
    buf[3] = target;

    memset(rsp, 0, sizeof(rsp));

    if (!feature_lock()) {
        snprintf(res->msg, sizeof(res->msg), "%s",
                 "feature channel busy, try again");
        return -1;
    }

    errno = 0;
    set_rc = dsplus_ugen_set_feature(dev, DSPLUS_CAL_REPORT_SET, buf,
                                     sizeof(buf));
    set_err = errno;

    if (set_rc >= 0)
        sleep_ms(DSPLUS_CAL_SETTLE_MS);

    if (set_rc >= 0) {
        errno = 0;
        get_rc = dsplus_ugen_get_feature(dev, DSPLUS_CAL_REPORT_GET, rsp,
                                         sizeof(rsp));
        get_err = errno;
    }

    feature_unlock();

    memcpy(res->raw, rsp, sizeof(res->raw));
    res->set_rc = set_rc;
    res->get_rc = get_rc;

    DSPLUS_LOG("cal 0x82 cmd=%u target=%u set=%d get=%d rsp=%02X %02X %02X %02X %02X",
               (unsigned)cmd, (unsigned)target, set_rc, get_rc,
               rsp[0], rsp[1], rsp[2], rsp[3], rsp[4]);

    if (set_rc < 0) {
        snprintf(res->msg, sizeof(res->msg),
                 "SET_REPORT 0x%02X failed (rc=%d errno=%d)",
                 (unsigned)DSPLUS_CAL_REPORT_SET, set_rc, set_err);
        return -1;
    }

    if (get_rc < 4) {
        snprintf(res->msg, sizeof(res->msg),
                 "GET_REPORT 0x%02X short (rc=%d errno=%d rsp=%02X %02X %02X %02X)",
                 (unsigned)DSPLUS_CAL_REPORT_GET, get_rc, get_err,
                 rsp[0], rsp[1], rsp[2], rsp[3]);
        return -1;
    }

    if (rsp[0] != DSPLUS_CAL_REPORT_GET ||
        rsp[1] != DSPLUS_CAL_DEV_STICKS || rsp[2] != target) {
        snprintf(res->msg, sizeof(res->msg),
                 "response mismatch: rsp=%02X %02X %02X %02X, wanted %02X %02X %02X xx",
                 rsp[0], rsp[1], rsp[2], rsp[3],
                 (unsigned)DSPLUS_CAL_REPORT_GET,
                 (unsigned)DSPLUS_CAL_DEV_STICKS, (unsigned)target);
        return -1;
    }

    /* STORE answers with 0x02 (stored), BEGIN and SAMPLE with 0x01 (taken). */
    expect = (cmd == DSPLUS_CAL_CMD_STORE) ? 0x02 : 0x01;

    if (rsp[3] != expect) {
        snprintf(res->msg, sizeof(res->msg),
                 "unexpected state rsp=%02X %02X %02X %02X, wanted state %02X",
                 rsp[0], rsp[1], rsp[2], rsp[3], (unsigned)expect);
        return -1;
    }

    res->ok = true;

    if (cmd == DSPLUS_CAL_CMD_BEGIN)
        snprintf(res->msg, sizeof(res->msg),
                 "begin ok (target %u, rsp %02X %02X %02X %02X)",
                 (unsigned)target, rsp[0], rsp[1], rsp[2], rsp[3]);
    else if (cmd == DSPLUS_CAL_CMD_SAMPLE)
        snprintf(res->msg, sizeof(res->msg),
                 "sample ok (target %u, rsp %02X %02X %02X %02X)",
                 (unsigned)target, rsp[0], rsp[1], rsp[2], rsp[3]);
    else if (cmd == DSPLUS_CAL_CMD_STORE)
        snprintf(res->msg, sizeof(res->msg),
                 "stored ok (target %u, rsp %02X %02X %02X %02X)",
                 (unsigned)target, rsp[0], rsp[1], rsp[2], rsp[3]);
    else
        snprintf(res->msg, sizeof(res->msg),
                 "ok (cmd %u, target %u, rsp %02X %02X %02X %02X)",
                 (unsigned)cmd, (unsigned)target,
                 rsp[0], rsp[1], rsp[2], rsp[3]);

    return 0;
#endif
}
