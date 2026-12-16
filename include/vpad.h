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
 */

#ifndef DSPLUS_VPAD_H
#define DSPLUS_VPAD_H

#include <stdbool.h>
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

/* User id the virtual pad is registered under; verified on hardware. */
#define DSPLUS_VPAD_USER        1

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

/* What the kernel reads. NOT a ScePadData: these are the offsets libScePad
 * copies ScePadData fields to. Sticks use PlayStation convention
 * (0..255, centre 128, Y increasing downwards). */
typedef struct __attribute__((packed)) {
    uint8_t  reserved0[0x0C];
    uint32_t buttons;          /* 0x0C: SCE_PAD_BUTTON_* */
    uint8_t  left_stick_x;     /* 0x10 */
    uint8_t  left_stick_y;     /* 0x11 */
    uint8_t  right_stick_x;    /* 0x12 */
    uint8_t  right_stick_y;    /* 0x13 */
    uint8_t  l2_analog;        /* 0x14 */
    uint8_t  r2_analog;        /* 0x15 */
    uint8_t  reserved1;        /* 0x16 */
    uint8_t  active;           /* 0x17: libScePad always writes 1 */
    uint8_t  reserved2[0x60];  /* 0x18 */
    float    orient_x;         /* 0x78: motion block, eight floats */
    float    orient_y;
    float    orient_z;
    float    orient_w;
    float    motion_rest[4];   /* 0x88 */
    uint8_t  reserved3[0x08];  /* 0x98 */
} dsplus_vpad_report_t;

_Static_assert(sizeof(dsplus_vpad_report_t) == 0xA0,
               "kernel reads a 0xA0-byte report");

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

/* One transformed frame, ready for the kernel. */
typedef struct {
    uint32_t buttons;
    uint8_t  left_stick_x;
    uint8_t  left_stick_y;
    uint8_t  right_stick_x;
    uint8_t  right_stick_y;
    uint8_t  l2_analog;
    uint8_t  r2_analog;
} dsplus_pad_frame_t;

/* Open /dev/hid. Returns 0 on success. */
int dsplus_vpad_open(void);

/* Register a virtual DualSense owned by user_id. Returns 0 on success. */
int dsplus_vpad_create(uint32_t user_id);

/* True while a pad is registered with the kernel. */
bool dsplus_vpad_is_active(void);

/* Submit one frame. Returns 0 on success; a failure means the kernel dropped
 * the pad and the caller should recreate it. */
int dsplus_vpad_submit(const dsplus_pad_frame_t *frame);

/* Remove the virtual pad. A pad left registered outlives the payload, so this
 * runs on every exit path including SIGTERM. */
void dsplus_vpad_destroy(void);

/* Remove the pad (if any) and close /dev/hid. */
void dsplus_vpad_close(void);

#endif /* DSPLUS_VPAD_H */
