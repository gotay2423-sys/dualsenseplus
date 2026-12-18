/*
 * DualSensePlus+ - USB access through FreeBSD ugen nodes.
 *
 * On this firmware there is no /dev/uhid. The PS5's internal USB stack is
 * FreeBSD's, so ugen exposes each attached device as /dev/usb/<bus>.<addr>
 * with per-endpoint nodes /dev/usb/<bus>.<addr>.<ep>. Layout verified against
 * AnyController (src/transport/usb.c) and FGG-XSense.
 */

#ifndef DSPLUS_USB_UGEN_H
#define DSPLUS_USB_UGEN_H

#include <stdbool.h>
#include <stdint.h>

/* ugen names each endpoint node by the 4-bit endpoint number with the
 * direction bit stripped (bEndpointAddress & 0x0F), so the DualSense HID
 * Interrupt IN 0x84 is /dev/usb/B.A.4 opened O_RDONLY and the Interrupt OUT
 * 0x03 is /dev/usb/B.A.3 opened O_WRONLY. ugen still refuses a direction the
 * endpoint does not carry, so both opens are checked. */

typedef struct {
    char     name[16];   /* "<bus>.<addr>" suffix of the ugen node      */
    int      ctl_fd;     /* /dev/usb/<name>.0, used for control xfers   */
    int      in_fd;      /* HID Interrupt IN node, opened O_RDONLY      */
    int      out_fd;     /* HID Interrupt OUT node, O_WRONLY, or -1     */
    int      in_ep;      /* bEndpointNumber of the Interrupt IN         */
    int      out_ep;     /* bEndpointNumber of the Interrupt OUT, or -1 */
    int      iface;      /* bInterfaceNumber of the HID interface       */
    uint16_t vid;
    uint16_t pid;
    bool     open;
#ifdef _WIN32
    void    *hid_handle;
    void    *read_ev;
    void    *write_ev;
    void    *read_ov;     /* OVERLAPPED* for persistent async IN read    */
    uint8_t  read_buf[128];
    bool     read_pending;
    char     dev_path[260];
    uint16_t in_len;
    uint16_t out_len;
    uint16_t feat_len;
#endif
} dsplus_ugen_t;

/* Scan /dev for ugen nodes and claim the first Sony DualSense found.
 * Returns 0 on success, -1 when no DualSense is attached. Never leaves a
 * half-open device behind. */
int dsplus_ugen_open(dsplus_ugen_t *dev);

/* Same scan, but a node already claimed by another pad (exclude_name is that
 * pad's "bus.addr") is skipped without being rejected: it stays a candidate
 * for the next scan, unlike a node that is not a DualSense. NULL is exactly
 * dsplus_ugen_open(). */
int dsplus_ugen_open_excluding(dsplus_ugen_t *dev, const char *exclude_name);

/* Release the claim and close every descriptor we own. Safe on a closed or
 * zeroed struct. */
void dsplus_ugen_close(dsplus_ugen_t *dev);

/* Non-blocking read of one input report.
 *   >0  bytes read (a complete report, zero padded by the kernel to the
 *       descriptor's report length)
 *    0  nothing pending right now
 *   -1  the device is gone (errno tells the caller whether to retry) */
int dsplus_ugen_read(dsplus_ugen_t *dev, uint8_t *buf, int len);

/* USB HID class GET_REPORT on the claimed interface. len is the descriptor's
 * exact report length; the caller's buffer is zero padded/truncated to it. */
int dsplus_ugen_get_feature(dsplus_ugen_t *dev, uint8_t report_id,
                            uint8_t *buf, int len);

/* USB HID class SET_REPORT. Only ever used by the narrow NVS lock-status
 * query in ds5_hid.c; nothing else in this project writes to the controller. */
int dsplus_ugen_set_feature(dsplus_ugen_t *dev, uint8_t report_id,
                            const uint8_t *buf, int len);

/* One raw write to the HID Interrupt OUT endpoint (ep3). The node is opened
 * O_NONBLOCK, so a transient EAGAIN is retried a few times with a 1 ms pause.
 * Returns the byte count handed to the kernel, or -1 when the endpoint is
 * missing, the device is closed, or the write finally failed. */
int dsplus_ugen_write(dsplus_ugen_t *dev, const uint8_t *buf, int len);

#endif /* DSPLUS_USB_UGEN_H */
