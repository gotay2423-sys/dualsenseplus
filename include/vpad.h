/*
 * DualSensePlus+ - /dev/hid virtual pad.
 *
 * libScePad's virtual device functions are thin wrappers over three ioctls on
 * /dev/hid that do not check the caller, so a payload can register a pad the
 * whole system (home screen, user picker, games) treats as a DualSense.
 *
 * Magic numbers, the 168-byte device descriptor offsets, the 0xA0-byte report
 * layout and the request struct shapes are verified against AnyController and
 * FGG-XSense, which agree byte for byte. Nothing here is guessed.
 *
 * One instance per pad: P1 is created at start-up and never removed, P2 only
 * after a second controller shows up. They share the ioctl numbers but keep
 * their own /dev/hid fd, kernel handle and report buffer, so a failure or a
 * re-register on one pad can never disturb the other.
 */

#ifndef DSPLUS_VPAD_H
#define DSPLUS_VPAD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DSPLUS_HID_ADD_DEVICE   0xC018482AUL  /* _IOWR('H', 0x2A, 24) */
#define DSPLUS_HID_INSERT_DATA  0x8018482CUL  /* _IOW ('H', 0x2C, 24) */
#define DSPLUS_HID_DEL_DEVICE   0x80104850UL  /* _IOW ('H', 0x50, 16) */

#define DSPLUS_HID_CMD_ADD      3
#define DSPLUS_HID_CMD_DEL      5

#define DSPLUS_VDEV_DESC_SIZE   168
#define DSPLUS_VDEV_PROTO_OFF   0x00
#define DSPLUS_VDEV_USER_OFF    0x1C
#define DSPLUS_VDEV_CLASS_OFF   0x20
#define DSPLUS_VDEV_PROTO       3   /* DualSense */
#define DSPLUS_VDEV_CLASS_PAD   1

/* Fallback user ids, used only when SceUserService cannot name a real account.
 * P1 keeps its own id and P2 a different one, so the system's user picker can
 * still tell the two virtual pads apart. The resolved id is what is actually
 * registered; see dsplus_vpad_resolve_user(). */
#define DSPLUS_VPAD_USER_P1     1
#define DSPLUS_VPAD_USER_P2     2
#define DSPLUS_VPAD_USER        DSPLUS_VPAD_USER_P1

/* Request taken by HID_ADD_DEVICE and HID_INSERT_DATA. */
typedef struct {
    uint32_t cmd;       /* HID_CMD_ADD, or the device handle for insert */
    uint32_t reserved;
    void    *data;      /* descriptor (add) or report (insert)          */
    void    *out;       /* int32_t handle (add)                         */
} dsplus_hid_request_t;

/* Request taken by HID_DEL_DEVICE. */
typedef struct {
    uint8_t  cmd;       /* HID_CMD_DEL */
    uint8_t  pad[7];
    uint32_t handle;
    uint32_t pad2;
} dsplus_hid_del_request_t;

/* One touch contact inside the report: id, three zero bytes, then the X/Y pair
 * as two little-endian u16 (X first). libScePad reads the pair as one u32. */
typedef struct __attribute__((packed)) {
    uint8_t  id;            /* 0x00: contact id, 0..127 */
    uint8_t  reserved[3];   /* 0x01 */
    uint16_t x;             /* 0x04: 0..1919 */
    uint16_t y;             /* 0x06: 0..1079 */
} dsplus_vpad_touch_t;

_Static_assert(sizeof(dsplus_vpad_touch_t) == 8,
               "one touch contact is eight bytes wide");

/* What the kernel reads. NOT a ScePadData: these are the offsets libScePad
 * copies ScePadData fields to. Sticks use PlayStation convention
 * (0..255, centre 128, Y increasing downwards).
 *
 * v1.2: 0x1C..0x2F carries the touchpad block (count, then two contacts) and
 * 0x88..0x9F the two three-float motion vectors. Everything the verified
 * layout leaves unused stays an explicitly named, zero-filled reserved field,
 * so no byte is ever written by accident. */
typedef struct __attribute__((packed)) {
    uint8_t  reserved0[0x0C];  /* 0x00: opaque, forwarded untouched        */
    uint32_t buttons;          /* 0x0C: SCE_PAD_BUTTON_* */
    uint8_t  left_stick_x;     /* 0x10 */
    uint8_t  left_stick_y;     /* 0x11 */
    uint8_t  right_stick_x;    /* 0x12 */
    uint8_t  right_stick_y;    /* 0x13 */
    uint8_t  l2_analog;        /* 0x14 */
    uint8_t  r2_analog;        /* 0x15 */
    uint8_t  reserved1;        /* 0x16: never written */
    uint8_t  active;           /* 0x17: libScePad always writes 1 */
    uint8_t  reserved2[0x04];  /* 0x18: never written */
    uint8_t  touch_count;      /* 0x1C: 0..2 active contacts */
    uint8_t  reserved3[0x03];  /* 0x1D */
    dsplus_vpad_touch_t touch[2]; /* 0x20, 0x28 */
    uint8_t  reserved4[0x48];  /* 0x30: never written */
    float    orient_x;         /* 0x78: qX */
    float    orient_y;         /* 0x7C: qY */
    float    orient_z;         /* 0x80: qZ */
    float    orient_w;         /* 0x84: qW, 1.0 = identity */
    float    gyro_x;           /* 0x88: vector B.x, rad/s */
    float    gyro_y;           /* 0x8C: vector B.y */
    float    gyro_z;           /* 0x90: vector B.z */
    float    accel_x;          /* 0x94: vector A.x, g */
    float    accel_y;          /* 0x98: vector A.y */
    float    accel_z;          /* 0x9C: vector A.z */
} dsplus_vpad_report_t;

_Static_assert(sizeof(dsplus_vpad_report_t) == 0xA0,
               "kernel reads a 0xA0-byte report");

/* Every offset above is the verified one; a layout change has to break the
 * build here rather than silently shift a field the kernel reads. */
_Static_assert(offsetof(dsplus_vpad_report_t, buttons)      == 0x0C, "buttons @0x0C");
_Static_assert(offsetof(dsplus_vpad_report_t, left_stick_x) == 0x10, "LS X @0x10");
_Static_assert(offsetof(dsplus_vpad_report_t, left_stick_y) == 0x11, "LS Y @0x11");
_Static_assert(offsetof(dsplus_vpad_report_t, right_stick_x) == 0x12, "RS X @0x12");
_Static_assert(offsetof(dsplus_vpad_report_t, right_stick_y) == 0x13, "RS Y @0x13");
_Static_assert(offsetof(dsplus_vpad_report_t, l2_analog)    == 0x14, "L2 @0x14");
_Static_assert(offsetof(dsplus_vpad_report_t, r2_analog)    == 0x15, "R2 @0x15");
_Static_assert(offsetof(dsplus_vpad_report_t, active)       == 0x17, "active @0x17");
_Static_assert(offsetof(dsplus_vpad_report_t, touch_count)  == 0x1C, "touch count @0x1C");
_Static_assert(offsetof(dsplus_vpad_report_t, touch)        == 0x20, "touch[0] @0x20");
_Static_assert(offsetof(dsplus_vpad_report_t, touch[0].id)  == 0x20, "touch[0].id @0x20");
_Static_assert(offsetof(dsplus_vpad_report_t, touch[0].x)   == 0x24, "touch[0].x @0x24");
_Static_assert(offsetof(dsplus_vpad_report_t, touch[0].y)   == 0x26, "touch[0].y @0x26");
_Static_assert(offsetof(dsplus_vpad_report_t, touch[1].id)  == 0x28, "touch[1].id @0x28");
_Static_assert(offsetof(dsplus_vpad_report_t, touch[1].x)   == 0x2C, "touch[1].x @0x2C");
_Static_assert(offsetof(dsplus_vpad_report_t, touch[1].y)   == 0x2E, "touch[1].y @0x2E");
_Static_assert(offsetof(dsplus_vpad_report_t, orient_x)     == 0x78, "qX @0x78");
_Static_assert(offsetof(dsplus_vpad_report_t, orient_y)     == 0x7C, "qY @0x7C");
_Static_assert(offsetof(dsplus_vpad_report_t, orient_z)     == 0x80, "qZ @0x80");
_Static_assert(offsetof(dsplus_vpad_report_t, orient_w)     == 0x84, "qW @0x84");
_Static_assert(offsetof(dsplus_vpad_report_t, gyro_x)       == 0x88, "B.x @0x88");
_Static_assert(offsetof(dsplus_vpad_report_t, gyro_y)       == 0x8C, "B.y @0x8C");
_Static_assert(offsetof(dsplus_vpad_report_t, gyro_z)       == 0x90, "B.z @0x90");
_Static_assert(offsetof(dsplus_vpad_report_t, accel_x)      == 0x94, "A.x @0x94");
_Static_assert(offsetof(dsplus_vpad_report_t, accel_y)      == 0x98, "A.y @0x98");
_Static_assert(offsetof(dsplus_vpad_report_t, accel_z)      == 0x9C, "A.z @0x9C");

/* One registered virtual DualSense. Zero it with dsplus_vpad_init() before
 * first use; every other call takes the instance it should act on. */
typedef struct {
    int      fd;         /* /dev/hid for this pad, -1 when not opened      */
    int32_t  handle;     /* kernel device handle from HID_ADD_DEVICE      */
    bool     active;     /* registered with the kernel right now          */
    int      add_calls;  /* HID_ADD_DEVICE attempts, kept across re-adds  */
    uint32_t bound_user; /* SceUserService user id this pad is bound to   */
    dsplus_vpad_report_t report;
} dsplus_vpad_t;

/* SceUserService login list: four slots, each either a real user id or the
 * invalid sentinel. Declared here (not included from a Sony header, which the
 * payload SDK does not ship) so the layout is fixed in one place. */
typedef struct {
    int32_t userId[4];
} dsplus_login_user_list_t;

/* SCE_PAD_BUTTON_* bits, as carried in the report's button word. */
#define DSPLUS_PAD_L3        0x00000002u
#define DSPLUS_PAD_R3        0x00000004u
#define DSPLUS_PAD_OPTIONS   0x00000008u
#define DSPLUS_PAD_UP        0x00000010u
#define DSPLUS_PAD_RIGHT     0x00000020u
#define DSPLUS_PAD_DOWN      0x00000040u
#define DSPLUS_PAD_LEFT      0x00000080u
#define DSPLUS_PAD_L2        0x00000100u
#define DSPLUS_PAD_R2        0x00000200u
#define DSPLUS_PAD_L1        0x00000400u
#define DSPLUS_PAD_R1        0x00000800u
#define DSPLUS_PAD_TRIANGLE  0x00001000u
#define DSPLUS_PAD_CIRCLE    0x00002000u
#define DSPLUS_PAD_CROSS     0x00004000u
#define DSPLUS_PAD_SQUARE    0x00008000u
#define DSPLUS_PAD_PS        0x00010000u
#define DSPLUS_PAD_TOUCH     0x00100000u
#define DSPLUS_PAD_CREATE    0x00200000u

/* One transformed frame, ready for the kernel. The touch slots are already
 * packed (active contacts in slot 0 then slot 1, no gaps) and the motion
 * values are already in rad/s and g, so dsplus_vpad_submit() only copies. */
typedef struct {
    uint32_t buttons;
    uint8_t  left_stick_x;
    uint8_t  left_stick_y;
    uint8_t  right_stick_x;
    uint8_t  right_stick_y;
    uint8_t  l2_analog;
    uint8_t  r2_analog;

    uint8_t  touch_count;      /* 0..2                                   */
    uint8_t  touch_id[2];
    uint16_t touch_x[2];       /* 0..1919                                */
    uint16_t touch_y[2];       /* 0..1079                                */

    float    gyro[3];          /* rad/s, vector B                        */
    float    accel[3];         /* g, vector A                            */
} dsplus_pad_frame_t;

/* Zero the instance: no fd, no handle, not active. */
void dsplus_vpad_init(dsplus_vpad_t *vp);

/* Open this pad's /dev/hid. Returns 0 on success. */
int dsplus_vpad_open(dsplus_vpad_t *vp);

/* Register a virtual DualSense owned by user_id. Returns 0 on success. */
int dsplus_vpad_create(dsplus_vpad_t *vp, uint32_t user_id);

/* Work out which PS5 user this pad should belong to, through SceUserService.
 *
 * pad_index 0 (player 1) prefers the foreground user, then the initial user,
 * and only falls back to DSPLUS_VPAD_USER_P1. pad_index 1 (player 2) takes the
 * first logged-in user that is not exclude_user, then DSPLUS_VPAD_USER_P2.
 *
 * /data/dualsenseplus/bind_user, when it holds a valid user id, overrides all
 * of that for player 1. source_out (optional) receives a short static label:
 * "override", "foreground", "initial", "login_list" or "fallback". */
uint32_t dsplus_vpad_resolve_user(int pad_index, uint32_t exclude_user,
                                  const char **source_out);

/* True while this pad is registered with the kernel. */
bool dsplus_vpad_is_active(const dsplus_vpad_t *vp);

/* Submit one frame. Returns 0 on success; a failure means the kernel dropped
 * the pad and the caller should recreate it. */
int dsplus_vpad_submit(dsplus_vpad_t *vp, const dsplus_pad_frame_t *frame);

/* Remove this virtual pad. A pad left registered outlives the payload, so this
 * runs on every exit path including SIGTERM. */
void dsplus_vpad_destroy(dsplus_vpad_t *vp);

/* Remove the pad (if any) and close this pad's /dev/hid. */
void dsplus_vpad_close(dsplus_vpad_t *vp);

#endif /* DSPLUS_VPAD_H */