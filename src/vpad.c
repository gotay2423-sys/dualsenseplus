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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* ---- SceUserService -----------------------------------------------------
 *
 * The payload SDK ships libSceUserService.so but no header for it, so the four
 * prototypes are declared here with the signatures the SDK sample
 * (samples/browser/main.c) uses for Initialize and AnyController matches for
 * the getters. -lSceUserService is the link flag.
 */
extern int sceUserServiceInitialize(void *param);
extern int sceUserServiceGetForegroundUser(int32_t *userId);
extern int sceUserServiceGetInitialUser(int32_t *userId);
extern int sceUserServiceGetLoginUserIdList(dsplus_login_user_list_t *list);

/* SCE_USER_SERVICE_ERROR_ALREADY_INITIALIZED: success for our purposes. */
#define USER_SERVICE_ALREADY_INITIALIZED 0x80960003

/* The PS5 uses -1 (0xFFFFFFFF) for "no user"; 0 is not a real account either. */
static bool user_id_valid(int32_t uid)
{
    return uid > 0;
}

/* Library init runs once, lazy, from whichever thread resolves first. The
 * input loop is single threaded, so a plain flag is enough here. */
static bool g_user_service_ready;
static bool g_user_service_tried;

static void user_service_init_once(void)
{
    if (g_user_service_tried)
        return;
    g_user_service_tried = true;

    int rc = sceUserServiceInitialize(NULL);
    if (rc == 0 || (uint32_t)rc == USER_SERVICE_ALREADY_INITIALIZED) {
        g_user_service_ready = true;
        DSPLUS_LOG("SceUserService ready (init 0x%08X)", (unsigned)rc);
    } else {
        DSPLUS_LOG("SceUserService unavailable (init 0x%08X), using fallback "
                   "user ids", (unsigned)rc);
    }
}

/* /data/dualsenseplus/bind_user: one user id, hex (0x...) or decimal. Only
 * player 1 consults it. Returns 0 and fills *uid when a usable value is there. */
static int read_bind_override(uint32_t *uid)
{
    char buf[48];
    int fd = open(DSPLUS_BIND_PATH, O_RDONLY);

    if (fd < 0)
        return -1;

    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return -1;

    buf[n] = '\0';

    char *end = NULL;
    unsigned long v = strtoul(buf, &end, 0);

    /* An FTP upload normally ends with a newline, so trailing whitespace is
     * fine; anything else is an editing mistake and the file is ignored
     * rather than bound to a quietly different user. The 32-bit checks keep a
     * 64-bit parse (and the 0xFFFFFFFF "no user" sentinel) from slipping
     * through. */
    while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n')
        end++;

    if (end == buf || *end != '\0' || v == 0 || v > 0xFFFFFFFFul)
        return -1;
    if ((uint32_t)v == 0xFFFFFFFFu)
        return -1;

    *uid = (uint32_t)v;
    return 0;
}

uint32_t dsplus_vpad_resolve_user(int pad_index, uint32_t exclude_user,
                                  const char **source_out)
{
    const char *source = "fallback";
    uint32_t uid = (pad_index == 0) ? DSPLUS_VPAD_USER_P1 : DSPLUS_VPAD_USER_P2;

    user_service_init_once();

    if (pad_index == 0) {
        uint32_t override_id = 0;

        if (read_bind_override(&override_id) == 0) {
            DSPLUS_LOG("bind override %s -> user 0x%08X (%u)", DSPLUS_BIND_PATH,
                       (unsigned)override_id, (unsigned)override_id);
            source = "override";
            uid = override_id;
            goto out;
        }

        if (g_user_service_ready) {
            int32_t got = -1;

            if (sceUserServiceGetForegroundUser(&got) == 0 && user_id_valid(got)) {
                source = "foreground";
                uid = (uint32_t)got;
                goto out;
            }

            got = -1;
            if (sceUserServiceGetInitialUser(&got) == 0 && user_id_valid(got)) {
                source = "initial";
                uid = (uint32_t)got;
                goto out;
            }
        }
    } else if (g_user_service_ready) {
        dsplus_login_user_list_t list;

        memset(&list, 0, sizeof(list));
        if (sceUserServiceGetLoginUserIdList(&list) == 0) {
            for (int i = 0; i < 4; i++) {
                int32_t got = list.userId[i];

                if (!user_id_valid(got))
                    continue;
                if (exclude_user && (uint32_t)got == exclude_user)
                    continue;

                source = "login_list";
                uid = (uint32_t)got;
                goto out;
            }
        }
    }

out:
    if (source_out)
        *source_out = source;

    return uid;
}

void dsplus_vpad_init(dsplus_vpad_t *vp)
{
    if (!vp)
        return;

    memset(vp, 0, sizeof(*vp));
    vp->fd = -1;
    vp->handle = -1;
    vp->active = false;
    vp->add_calls = 0;
    vp->bound_user = 0;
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
    vp->bound_user = user_id;

    memset(&vp->report, 0, sizeof(vp->report));
    vp->report.left_stick_x  = 128;
    vp->report.left_stick_y  = 128;
    vp->report.right_stick_x = 128;
    vp->report.right_stick_y = 128;
    vp->report.active        = 1;
    vp->report.orient_w      = 1.0f;

    DSPLUS_LOG("HID_ADD_DEVICE ok: add #%d handle=%d user_id=0x%08X (%u) "
               "proto=%u class=%u desc=%d bytes",
               vp->add_calls, (int)vp->handle, (unsigned)user_id,
               (unsigned)user_id, (unsigned)DSPLUS_VDEV_PROTO,
               (unsigned)DSPLUS_VDEV_CLASS_PAD, DSPLUS_VDEV_DESC_SIZE);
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

    /* Touch and IMU are copied field by field: the report's unused bytes are
     * never touched, so they stay at the zero the create path left there. */
    vp->report.touch_count = (frame->touch_count > 2) ? 2 : frame->touch_count;

    for (int i = 0; i < 2; i++) {
        vp->report.touch[i].id = frame->touch_id[i];
        vp->report.touch[i].x  = frame->touch_x[i];
        vp->report.touch[i].y  = frame->touch_y[i];
    }

    vp->report.gyro_x  = frame->gyro[0];
    vp->report.gyro_y  = frame->gyro[1];
    vp->report.gyro_z  = frame->gyro[2];
    vp->report.accel_x = frame->accel[0];
    vp->report.accel_y = frame->accel[1];
    vp->report.accel_z = frame->accel[2];

    /* The DS5 report carries no orientation sample, so the quaternion is the
     * identity every frame. Written explicitly so a reused report buffer can
     * never hand the system a stale rotation. */
    vp->report.orient_x = 0.0f;
    vp->report.orient_y = 0.0f;
    vp->report.orient_z = 0.0f;
    vp->report.orient_w = 1.0f;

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