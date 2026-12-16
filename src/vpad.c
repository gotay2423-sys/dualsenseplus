/*
 * DualSensePlus+ - /dev/hid virtual pad registration.
 *
 * Magic numbers and layouts verified against AnyController (src/vpad.c) and
 * FGG-XSense, which agree byte for byte.
 */

#include "vpad.h"
#include "dsplus_config.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static int     g_hid_fd = -1;
static int32_t g_handle = -1;
static bool    g_active;
static int     g_add_calls;
static dsplus_vpad_report_t g_report;

int dsplus_vpad_open(void)
{
    if (g_hid_fd >= 0)
        return 0;

    g_hid_fd = open("/dev/hid", O_RDWR);
    if (g_hid_fd < 0) {
        DSPLUS_LOG("cannot open /dev/hid: errno=%d", errno);
        return -1;
    }
    return 0;
}

bool dsplus_vpad_is_active(void)
{
    return g_active;
}

int dsplus_vpad_create(uint32_t user_id)
{
    if (g_hid_fd < 0)
        return -1;

    /* Exactly one registration per process. Registering again would create a
     * second controller slot, which is how a stale instance ends up fighting
     * the live one for player 1. */
    if (g_active) {
        DSPLUS_LOG("virtual pad already registered (handle=%d), not adding a second",
                   (int)g_handle);
        return 0;
    }

    /* 168-byte device descriptor: protocol 3 (DualSense), owning user id and
     * device class 1 (pad). Everything else stays zero. */
    uint8_t desc[DSPLUS_VDEV_DESC_SIZE];
    memset(desc, 0, sizeof(desc));
    desc[DSPLUS_VDEV_PROTO_OFF] = DSPLUS_VDEV_PROTO;
    memcpy(desc + DSPLUS_VDEV_USER_OFF, &user_id, sizeof(user_id));
    desc[DSPLUS_VDEV_CLASS_OFF] = DSPLUS_VDEV_CLASS_PAD;

    int32_t handle = -1;
    dsplus_hid_request_t req;
    memset(&req, 0, sizeof(req));
    req.cmd  = DSPLUS_HID_CMD_ADD;
    req.data = desc;
    req.out  = &handle;

    int rc = ioctl(g_hid_fd, DSPLUS_HID_ADD_DEVICE, &req);
    g_add_calls++;
    if (rc != 0) {
        DSPLUS_LOG("HID_ADD_DEVICE failed: errno=%d (add #%d)", errno, g_add_calls);
        return -1;
    }

    g_handle = handle;
    g_active = true;

    memset(&g_report, 0, sizeof(g_report));
    g_report.left_stick_x  = 128;
    g_report.left_stick_y  = 128;
    g_report.right_stick_x = 128;
    g_report.right_stick_y = 128;
    g_report.active        = 1;
    g_report.orient_w      = 1.0f;

    DSPLUS_LOG("HID_ADD_DEVICE ok: add #%d handle=%d user=%u proto=%u class=%u desc=%d bytes",
               g_add_calls, (int)g_handle, (unsigned)user_id,
               (unsigned)DSPLUS_VDEV_PROTO, (unsigned)DSPLUS_VDEV_CLASS_PAD,
               DSPLUS_VDEV_DESC_SIZE);
    return 0;
}

int dsplus_vpad_submit(const dsplus_pad_frame_t *frame)
{
    if (g_hid_fd < 0 || !g_active || !frame)
        return -1;

    g_report.buttons       = frame->buttons;
    g_report.left_stick_x  = frame->left_stick_x;
    g_report.left_stick_y  = frame->left_stick_y;
    g_report.right_stick_x = frame->right_stick_x;
    g_report.right_stick_y = frame->right_stick_y;
    g_report.l2_analog     = frame->l2_analog;
    g_report.r2_analog     = frame->r2_analog;
    g_report.active        = 1;

    dsplus_hid_request_t req;
    memset(&req, 0, sizeof(req));
    req.cmd  = (uint32_t)g_handle;
    req.data = &g_report;

    if (ioctl(g_hid_fd, DSPLUS_HID_INSERT_DATA, &req) != 0)
        return -1;
    return 0;
}

void dsplus_vpad_destroy(void)
{
    if (g_hid_fd < 0 || !g_active)
        return;

    /* A pad left registered outlives the payload, so this must run on every
     * exit path, including SIGTERM. */
    dsplus_hid_del_request_t del;
    memset(&del, 0, sizeof(del));
    del.cmd    = DSPLUS_HID_CMD_DEL;
    del.handle = (uint32_t)g_handle;
    if (ioctl(g_hid_fd, DSPLUS_HID_DEL_DEVICE, &del) != 0)
        DSPLUS_LOG("HID_DEL_DEVICE failed: errno=%d (handle=%d)", errno, (int)g_handle);
    else
        DSPLUS_LOG("virtual pad removed (handle=%d)", (int)g_handle);

    g_active = false;
    g_handle = -1;
}

void dsplus_vpad_close(void)
{
    dsplus_vpad_destroy();

    if (g_hid_fd >= 0) {
        close(g_hid_fd);
        g_hid_fd = -1;
    }
}
