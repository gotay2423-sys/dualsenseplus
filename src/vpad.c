/*
 * DualSensePlus+ - /dev/hid virtual pad registration.
 *
 * Magic numbers and layouts verified against AnyController (src/vpad.c) and
 * FGG-XSense, which agree byte for byte.
 *
 * Every piece of state lives in the caller's dsplus_vpad_t, so two pads can be
 * registered side by side: each has its own /dev/hid fd, kernel handle and
 * report buffer.
 */

#include "vpad.h"
#include "dsplus_config.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

void dsplus_vpad_init(dsplus_vpad_t *vp)
{
    if (!vp)
        return;

    memset(vp, 0, sizeof(*vp));
    vp->fd = -1;
    vp->handle = -1;
    vp->active = false;
    vp->add_calls = 0;
}

int dsplus_vpad_open(dsplus_vpad_t *vp)
{
    if (!vp)
        return -1;

    if (vp->fd >= 0)
        return 0;

    vp->fd = open("/dev/hid", O_RDWR);
    if (vp->fd < 0) {
        DSPLUS_LOG("cannot open /dev/hid: errno=%d", errno);
        return -1;
    }
    return 0;
}

bool dsplus_vpad_is_active(const dsplus_vpad_t *vp)
{
    return vp && vp->active;
}

int dsplus_vpad_create(dsplus_vpad_t *vp, uint32_t user_id)
{
    if (!vp || vp->fd < 0)
        return -1;

    /* Exactly one registration per instance. Registering the same instance
     * again would create a second controller slot, which is how a stale copy
     * ends up fighting the live one for the same player. */
    if (vp->active) {
        DSPLUS_LOG("virtual pad already registered (handle=%d), not adding a second",
                   (int)vp->handle);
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

    int rc = ioctl(vp->fd, DSPLUS_HID_ADD_DEVICE, &req);
    vp->add_calls++;
    if (rc != 0) {
        DSPLUS_LOG("HID_ADD_DEVICE failed: errno=%d (add #%d)", errno,
                   vp->add_calls);
        return -1;
    }

    vp->handle = handle;
    vp->active = true;

    memset(&vp->report, 0, sizeof(vp->report));
    vp->report.left_stick_x  = 128;
    vp->report.left_stick_y  = 128;
    vp->report.right_stick_x = 128;
    vp->report.right_stick_y = 128;
    vp->report.active        = 1;
    vp->report.orient_w      = 1.0f;

    DSPLUS_LOG("HID_ADD_DEVICE ok: add #%d handle=%d user=%u proto=%u class=%u desc=%d bytes",
               vp->add_calls, (int)vp->handle, (unsigned)user_id,
               (unsigned)DSPLUS_VDEV_PROTO, (unsigned)DSPLUS_VDEV_CLASS_PAD,
               DSPLUS_VDEV_DESC_SIZE);
    return 0;
}

int dsplus_vpad_submit(dsplus_vpad_t *vp, const dsplus_pad_frame_t *frame)
{
    if (!vp || vp->fd < 0 || !vp->active || !frame)
        return -1;

    vp->report.buttons       = frame->buttons;
    vp->report.left_stick_x  = frame->left_stick_x;
    vp->report.left_stick_y  = frame->left_stick_y;
    vp->report.right_stick_x = frame->right_stick_x;
    vp->report.right_stick_y = frame->right_stick_y;
    vp->report.l2_analog     = frame->l2_analog;
    vp->report.r2_analog     = frame->r2_analog;
    vp->report.active        = 1;

    dsplus_hid_request_t req;
    memset(&req, 0, sizeof(req));
    req.cmd  = (uint32_t)vp->handle;
    req.data = &vp->report;

    if (ioctl(vp->fd, DSPLUS_HID_INSERT_DATA, &req) != 0)
        return -1;
    return 0;
}

void dsplus_vpad_destroy(dsplus_vpad_t *vp)
{
    if (!vp || vp->fd < 0 || !vp->active)
        return;

    /* A pad left registered outlives the payload, so this must run on every
     * exit path, including SIGTERM. */
    dsplus_hid_del_request_t del;
    memset(&del, 0, sizeof(del));
    del.cmd    = DSPLUS_HID_CMD_DEL;
    del.handle = (uint32_t)vp->handle;
    if (ioctl(vp->fd, DSPLUS_HID_DEL_DEVICE, &del) != 0)
        DSPLUS_LOG("HID_DEL_DEVICE failed: errno=%d (handle=%d)", errno,
                   (int)vp->handle);
    else
        DSPLUS_LOG("virtual pad removed (handle=%d)", (int)vp->handle);

    vp->active = false;
    vp->handle = -1;
}

void dsplus_vpad_close(dsplus_vpad_t *vp)
{
    if (!vp)
        return;

    dsplus_vpad_destroy(vp);

    if (vp->fd >= 0) {
        close(vp->fd);
        vp->fd = -1;
    }
}