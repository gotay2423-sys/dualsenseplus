/*
 * DualSensePlus+ - DualSense USB report parsing and read-only feature reports.
 *
 * Report layouts are from the Linux hid-playstation driver and dualsensectl;
 * the NVS lock-status query is the read-only status read used by the
 * DualSense diagnostic tools, and is the ONLY thing in this project that
 * transmits to the controller.
 *
 * GUARDRAIL: no unlock opcode, no calibration write, no NVS programming.
 * Nothing here can alter the controller's stored calibration.
 */

#include "ds5_hid.h"

#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <time.h>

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

static pthread_mutex_t g_feature_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_poisoned;

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);
}

static void sleep_ms(int ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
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
        if (pthread_mutex_trylock(&g_feature_lock) == 0)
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
    pthread_mutex_unlock(&g_feature_lock);
}

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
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
