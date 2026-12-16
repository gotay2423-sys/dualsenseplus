/*
 * DualSensePlus+ - USB access through FreeBSD ugen nodes.
 *
 * Verified against AnyController (src/transport/usb.c) and FGG-XSense: the
 * PS5 exposes each attached USB device as /dev/usb/<bus>.<addr> plus one node
 * per endpoint, named by the 4-bit endpoint number with the direction bit
 * stripped.
 *
 * On both the DualSense (054C:0CE6) and the DualSense Edge (054C:0DF2) the
 * USB configuration is audio-first: interfaces 0-2 are USB Audio with
 * isochronous endpoints, and the controller is the HID interface whose
 * bInterfaceClass is 0x03. This file therefore walks the whole configuration
 * descriptor instead of assuming interface 0, which belongs to uaudio.
 */

#include "usb_ugen.h"
#include "dsplus_config.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include <dev/usb/usb.h>
#include <dev/usb/usb_ioctl.h>

/* USB 2.0 chapter 9, HID class requests (dev/usb/usbhid.h names them but the
 * SDK does not export the request codes). bmRequestType 0xA1 = device to
 * host, class, interface; 0x21 = host to device, class, interface. */
#define DSPLUS_USB_REQ_GET_REPORT 0x01
#define DSPLUS_USB_REQ_SET_REPORT 0x09
#define DSPLUS_USB_CTL_IN_CLASS   0xA1
#define DSPLUS_USB_CTL_OUT_CLASS  0x21
#define DSPLUS_HID_REPORT_FEATURE 0x03

#define DSPLUS_REJECT_MAX 32

/* Interrupt OUT retry budget: the endpoint is non-blocking, so a few 1 ms
 * attempts ride out the controller's poll window without stalling the loop. */
#define DSPLUS_UGEN_WRITE_RETRIES  5
#define DSPLUS_UGEN_WRITE_PAUSE_MS 1

/* Descriptor tags from USB 2.0 table 9-5. The SDK's dev/usb/usb.h carries the
 * descriptor structures but not these values, and the top-level <usb.h> would
 * collide with it, so they are spelled out here. */
#define DSPLUS_USB_DT_CONFIG    0x02
#define DSPLUS_USB_DT_INTERFACE 0x04
#define DSPLUS_USB_DT_ENDPOINT  0x05

/* One configuration descriptor tree, including the audio and HID class
 * descriptors, is a few hundred bytes on these controllers. */
#define DSPLUS_CFG_DESC_MAX     2048

/* What the descriptor walk found: the HID interface and its interrupt
 * endpoints, with both the raw bEndpointAddress (for logging) and the node
 * number derived from it. */
typedef struct {
    int     iface;      /* bInterfaceNumber of the HID interface        */
    int     in_ep;      /* Interrupt IN node number, -1 when absent     */
    int     out_ep;     /* Interrupt OUT node number, -1 when absent    */
    uint8_t in_addr;    /* raw bEndpointAddress, e.g. 0x84              */
    uint8_t out_addr;   /* raw bEndpointAddress, e.g. 0x03              */
} dsplus_hid_iface_t;

static char g_rejected[DSPLUS_REJECT_MAX][16];
static int  g_rejected_count;

static void reject(const char *name)
{
    if (g_rejected_count < DSPLUS_REJECT_MAX)
        snprintf(g_rejected[g_rejected_count++], sizeof(g_rejected[0]),
                 "%s", name);
}

/* The reject list is rebuilt on every scan from the nodes still present, so a
 * re-enumerated device at the same address is retried instead of ignored. */
static void reject_swap_begin(char prev[DSPLUS_REJECT_MAX][16], int *prev_count)
{
    memcpy(prev, g_rejected, sizeof(g_rejected));
    *prev_count = g_rejected_count;
    g_rejected_count = 0;
}

void dsplus_ugen_close(dsplus_ugen_t *dev)
{
    if (!dev)
        return;

    if (dev->in_fd >= 0)
        close(dev->in_fd);
    if (dev->out_fd >= 0)
        close(dev->out_fd);
    if (dev->ctl_fd >= 0)
        close(dev->ctl_fd);

    dev->in_fd = dev->out_fd = dev->ctl_fd = -1;
    dev->open = false;
}

static bool is_dualsense(uint16_t vid, uint16_t pid)
{
    return vid == DSPLUS_VID &&
           (pid == DSPLUS_PID_DUALSENSE || pid == DSPLUS_PID_DUALSENSE_EDGE);
}

/* Ask the kernel which driver owns an interface. Used to prove that Sony's
 * HID driver is really gone before the interrupt endpoint is opened, instead
 * of assuming DETACH worked. The ioctl and struct are from the SDK's
 * dev/usb/usb_ioctl.h; a failure is logged raw rather than interpreted.
 *
 * Returns 1 when a driver is bound, 0 when the interface is free, and -1 when
 * the question could not be answered. */
static int query_iface_driver(const char *name, int cfd, int iface,
                              const char *when)
{
    struct usb_gen_descriptor ugd;
    char drv[64];

    memset(&ugd, 0, sizeof(ugd));
    memset(drv, 0, sizeof(drv));
    ugd.ugd_data = drv;
    ugd.ugd_maxlen = (uint16_t)(sizeof(drv) - 1);
    ugd.ugd_iface_index = (uint8_t)iface;

    int rc = ioctl(cfd, USB_GET_IFACE_DRIVER, &ugd);
    if (rc == 0 && drv[0]) {
        DSPLUS_LOG("usb %s: driver %s iface %d = \"%.63s\"", name, when, iface, drv);
        return 1;
    }
    if (rc == 0) {
        DSPLUS_LOG("usb %s: driver %s iface %d = (none)", name, when, iface);
        return 0;
    }

    DSPLUS_LOG("usb %s: driver query %s iface %d failed rc=%d errno=%d",
               name, when, iface, rc, errno);
    return -1;
}

/* Walk the full configuration descriptor and locate the HID interface.
 *
 * The node interfaces of these controllers are USB Audio, so interface 0 is
 * the wrong target: its isochronous endpoints open fine and then fail every
 * read with ENXIO. The controller is the interface whose bInterfaceClass is
 * 0x03, and only that interface's Interrupt (bmAttributes & 0x03 == 0x03)
 * endpoints are candidates. A USB descriptor blob can only be walked forward
 * by bLength, so every step is bounds checked against wTotalLength.
 *
 * Returns 0 with out filled in, -1 when the device has no HID interface with
 * an interrupt IN endpoint. */
static int find_hid_interface(const char *name, int cfd, dsplus_hid_iface_t *out)
{
    static uint8_t raw[DSPLUS_CFG_DESC_MAX];
    struct usb_gen_descriptor ugd;
    dsplus_hid_iface_t cand;
    char map[128];
    int map_len = 0;

    memset(&ugd, 0, sizeof(ugd));
    ugd.ugd_data = raw;
    ugd.ugd_maxlen = (uint16_t)sizeof(raw);
    ugd.ugd_config_index = 0;

    if (ioctl(cfd, USB_GET_FULL_DESC, &ugd) != 0) {
        DSPLUS_LOG("usb %s: config descriptor read failed errno=%d", name, errno);
        return -1;
    }

    int got = (int)ugd.ugd_actlen;
    if (got < (int)sizeof(struct usb_config_descriptor) ||
        raw[1] != DSPLUS_USB_DT_CONFIG) {
        DSPLUS_LOG("usb %s: config descriptor unusable (actlen=%d, type=0x%02X)",
                   name, got, got > 1 ? raw[1] : 0);
        return -1;
    }

    const struct usb_config_descriptor *cd =
        (const struct usb_config_descriptor *)(const void *)raw;
    int total = UGETW(cd->wTotalLength);
    if (total < (int)sizeof(*cd) || total > got)
        total = got;

    DSPLUS_LOG("usb %s: config %d descriptor %d bytes, %d interfaces",
               name, cd->bConfigurationValue, total, cd->bNumInterface);

    memset(&cand, 0, sizeof(cand));
    cand.iface = -1;
    cand.in_ep = -1;
    cand.out_ep = -1;

    bool in_hid = false;

    for (int pos = 0; pos + 2 <= total; ) {
        uint8_t blen = raw[pos];
        uint8_t btype = raw[pos + 1];

        if (blen < 2 || pos + blen > total)
            break;

        if (btype == DSPLUS_USB_DT_INTERFACE && blen >= 9) {
            const struct usb_interface_descriptor *id =
                (const struct usb_interface_descriptor *)(const void *)(raw + pos);

            /* A HID interface that already produced an interrupt IN wins;
             * stop at the next interface descriptor rather than letting a
             * later interface overwrite the match. */
            if (in_hid && cand.in_ep >= 0)
                break;

            in_hid = (id->bInterfaceClass == UICLASS_HID);
            if (in_hid) {
                cand.iface = id->bInterfaceNumber;
                cand.in_ep = -1;
                cand.out_ep = -1;
            }

            if (map_len < (int)sizeof(map))
                map_len += snprintf(map + map_len, sizeof(map) - (size_t)map_len,
                                    " %d:%02X", id->bInterfaceNumber,
                                    id->bInterfaceClass);
        } else if (btype == DSPLUS_USB_DT_ENDPOINT && in_hid && blen >= 7) {
            const struct usb_endpoint_descriptor *ed =
                (const struct usb_endpoint_descriptor *)(const void *)(raw + pos);

            /* Interrupt endpoints only: the audio interfaces' isochronous
             * 0x01/0x82 descriptors must never be selected. */
            if (UE_GET_XFERTYPE(ed->bmAttributes) == UE_INTERRUPT) {
                if (UE_GET_DIR(ed->bEndpointAddress) == UE_DIR_IN) {
                    if (cand.in_ep < 0) {
                        cand.in_addr = ed->bEndpointAddress;
                        cand.in_ep = UE_GET_ADDR(ed->bEndpointAddress);
                    }
                } else if (cand.out_ep < 0) {
                    cand.out_addr = ed->bEndpointAddress;
                    cand.out_ep = UE_GET_ADDR(ed->bEndpointAddress);
                }
            }
        }

        pos += blen;
    }

    if (cand.iface < 0 || cand.in_ep < 0) {
        DSPLUS_LOG("usb %s: no HID interface with an interrupt IN endpoint "
                   "(interfaces%s)", name, map_len ? map : " none");
        return -1;
    }

    if (cand.out_ep >= 0)
        DSPLUS_LOG("usb %s: HID interface %d, Interrupt IN 0x%02X (ep%d), "
                   "Interrupt OUT 0x%02X (ep%d)", name, cand.iface,
                   cand.in_addr, cand.in_ep, cand.out_addr, cand.out_ep);
    else
        DSPLUS_LOG("usb %s: HID interface %d, Interrupt IN 0x%02X (ep%d), "
                   "no interrupt OUT", name, cand.iface, cand.in_addr,
                   cand.in_ep);

    *out = cand;
    return 0;
}

static int try_open(const char *name, dsplus_ugen_t *dev)
{
    char path[64];
    struct usb_device_descriptor dd;
    dsplus_hid_iface_t hid;

    snprintf(path, sizeof(path), "/dev/usb/%s.0", name);
    int cfd = open(path, O_RDWR);
    if (cfd < 0)
        return -1;

    memset(&dd, 0, sizeof(dd));
    if (ioctl(cfd, USB_GET_DEVICE_DESC, &dd) != 0) {
        close(cfd);
        return -1;
    }

    uint16_t vid = UGETW(dd.idVendor);
    uint16_t pid = UGETW(dd.idProduct);
    if (!is_dualsense(vid, pid)) {
        reject(name);
        close(cfd);
        return -1;
    }

    /* Everything below targets the HID interface number, not 0. */
    if (find_hid_interface(name, cfd, &hid) != 0) {
        close(cfd);
        reject(name);
        return -1;
    }

    int iface = hid.iface;
    query_iface_driver(name, cfd, iface, "before detach");

    iface = hid.iface;
    int det_rc = ioctl(cfd, USB_IFACE_DRIVER_DETACH, &iface);
    if (det_rc != 0)
        DSPLUS_LOG("usb %s: IFACE_DRIVER_DETACH iface %d rc=%d errno=%d",
                   name, hid.iface, det_rc, errno);
    else
        DSPLUS_LOG("usb %s: IFACE_DRIVER_DETACH iface %d ok", name, hid.iface);

    /* The claim below is only safe if the system driver is really gone; if it
     * is still bound, both drivers would read the same interrupt endpoint, so
     * say so loudly with the name of the driver that is still there. */
    int still_bound = query_iface_driver(name, cfd, hid.iface, "after detach");
    if (still_bound == 1)
        DSPLUS_LOG("usb %s: WARNING HID interface %d is still owned after "
                   "detach; the kernel driver and this payload would both "
                   "read it", name, hid.iface);

    iface = hid.iface;
    if (ioctl(cfd, USB_CLAIM_INTERFACE, &iface) != 0) {
        DSPLUS_LOG("usb %s: claim HID interface %d failed errno=%d",
                   name, hid.iface, errno);
        close(cfd);
        reject(name);
        return -1;
    }

    /* ugen names each endpoint node by the 4-bit endpoint number, so the HID
     * Interrupt IN 0x84 is node .4 and the Interrupt OUT 0x03 is node .3. No
     * probing: an isochronous audio endpoint must never be opened here. */
    int in_fd = -1, out_fd = -1;

    snprintf(path, sizeof(path), "/dev/usb/%s.%d", name, hid.in_ep);
    in_fd = open(path, O_RDONLY | O_NONBLOCK);
    if (in_fd < 0) {
        DSPLUS_LOG("usb %s: HID Interrupt IN node %s (0x%02X) did not open "
                   "errno=%d", name, path, hid.in_addr, errno);
        iface = hid.iface;
        ioctl(cfd, USB_RELEASE_INTERFACE, &iface);
        close(cfd);
        reject(name);
        return -1;
    }

    if (hid.out_ep >= 0) {
        snprintf(path, sizeof(path), "/dev/usb/%s.%d", name, hid.out_ep);
        out_fd = open(path, O_WRONLY | O_NONBLOCK);
        if (out_fd < 0)
            DSPLUS_LOG("usb %s: HID Interrupt OUT node %s (0x%02X) did not "
                       "open errno=%d, output disabled", name, path,
                       hid.out_addr, errno);
    }

    /* Short reads must complete rather than wait for a full pipe buffer:
     * a 64-byte report is the whole message. */
    int one = 1;
    if (ioctl(in_fd, USB_SET_RX_SHORT_XFER, &one) != 0)
        DSPLUS_LOG("usb %s: set rx short xfer failed errno=%d", name, errno);

    memset(dev, 0, sizeof(*dev));
    snprintf(dev->name, sizeof(dev->name), "%s", name);
    dev->ctl_fd = cfd;
    dev->in_fd = in_fd;
    dev->out_fd = out_fd;
    dev->in_ep = hid.in_ep;
    dev->out_ep = hid.out_ep;
    dev->iface = hid.iface;
    dev->vid = vid;
    dev->pid = pid;
    dev->open = true;

    if (out_fd >= 0)
        DSPLUS_LOG("usb %s: claimed HID interface %d, IN ep%d (0x%02X), "
                   "OUT ep%d (0x%02X)", name, dev->iface, dev->in_ep,
                   hid.in_addr, dev->out_ep, hid.out_addr);
    else
        DSPLUS_LOG("usb %s: claimed HID interface %d, IN ep%d (0x%02X), "
                   "OUT none", name, dev->iface, dev->in_ep, hid.in_addr);
    return 0;
}

int dsplus_ugen_open_excluding(dsplus_ugen_t *dev, const char *exclude_name)
{
    if (!dev)
        return -1;

    DIR *d = opendir("/dev");
    if (!d) {
        DSPLUS_LOG("cannot open /dev: errno=%d", errno);
        return -1;
    }

    char prev[DSPLUS_REJECT_MAX][16];
    int prev_count = 0;
    reject_swap_begin(prev, &prev_count);

    int rc = -1;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (strncmp(e->d_name, "ugen", 4) != 0)
            continue;
        const char *name = e->d_name + 4;

        /* The node the other pad already owns. Skipping it here - rather than
         * rejecting it - matters: a reject is remembered for the rest of the
         * scan, and this node is a perfectly good DualSense, just not ours to
         * claim right now. */
        if (exclude_name && *exclude_name &&
            strcmp(name, exclude_name) == 0)
            continue;

        /* Keep a device that was already rejected on this pass rejected, but
         * only while its node is still present. */
        bool held = false;
        for (int i = 0; i < prev_count && !held; i++)
            held = strcmp(prev[i], name) == 0;
        if (held) {
            reject(name);
            continue;
        }

        if (try_open(name, dev) == 0) {
            rc = 0;
            break;
        }
    }

    closedir(d);
    return rc;
}

int dsplus_ugen_open(dsplus_ugen_t *dev)
{
    return dsplus_ugen_open_excluding(dev, NULL);
}

int dsplus_ugen_read(dsplus_ugen_t *dev, uint8_t *buf, int len)
{
    if (!dev || !dev->open || dev->in_fd < 0)
        return -1;

    int n = read(dev->in_fd, buf, (size_t)len);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return 0;
        return -1;
    }
    return n;
}

/* Fill a usb_ctl_request for one HID class control transfer.
 *
 * wIndex is the HID interface number: the report descriptor is per interface,
 * so a request aimed at interface 0 reaches the audio function instead. */
static void build_ctl_request(struct usb_ctl_request *ur, uint8_t type,
                              uint8_t request, uint8_t iface,
                              uint8_t report_id, void *data, uint16_t len)
{
    memset(ur, 0, sizeof(*ur));
    ur->ucr_data = data;
    ur->ucr_flags = 0;
    ur->ucr_actlen = 0;
    ur->ucr_addr = 0;

    ur->ucr_request.bmRequestType = type;
    ur->ucr_request.bRequest = request;
    USETW(ur->ucr_request.wValue,
          (uint16_t)((DSPLUS_HID_REPORT_FEATURE << 8) | report_id));
    USETW(ur->ucr_request.wIndex, (uint16_t)(iface & 0xFF));
    USETW(ur->ucr_request.wLength, len);
}

int dsplus_ugen_get_feature(dsplus_ugen_t *dev, uint8_t report_id,
                            uint8_t *buf, int len)
{
    if (!dev || !dev->open || dev->ctl_fd < 0 || !buf || len <= 0)
        return -1;

    /* The kernel copies exactly the descriptor's report length; anything the
     * controller does not fill stays zero rather than stale. */
    memset(buf, 0, (size_t)len);

    struct usb_ctl_request ur;
    build_ctl_request(&ur, DSPLUS_USB_CTL_IN_CLASS, DSPLUS_USB_REQ_GET_REPORT,
                      (uint8_t)dev->iface, report_id, buf, (uint16_t)len);

    if (ioctl(dev->ctl_fd, USB_DO_REQUEST, &ur) != 0)
        return -1;

    if (ur.ucr_actlen > len)
        return -1;
    return (int)ur.ucr_actlen;
}

int dsplus_ugen_set_feature(dsplus_ugen_t *dev, uint8_t report_id,
                            const uint8_t *buf, int len)
{
    if (!dev || !dev->open || dev->ctl_fd < 0 || !buf || len <= 0)
        return -1;

    struct usb_ctl_request ur;
    build_ctl_request(&ur, DSPLUS_USB_CTL_OUT_CLASS, DSPLUS_USB_REQ_SET_REPORT,
                      (uint8_t)dev->iface, report_id, (void *)buf, (uint16_t)len);

    if (ioctl(dev->ctl_fd, USB_DO_REQUEST, &ur) != 0)
        return -1;
    return (int)ur.ucr_actlen;
}

/* 1 ms pacing for the EAGAIN retries below. */
static void ugen_sleep_ms(int ms)
{
    struct timespec ts;

    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

int dsplus_ugen_write(dsplus_ugen_t *dev, const uint8_t *buf, int len)
{
    if (!dev || !dev->open || dev->out_fd < 0 || !buf || len <= 0)
        return -1;

    /* The Interrupt OUT node is opened O_NONBLOCK, so a controller that is
     * between polls answers EAGAIN instead of queueing the report. A handful
     * of 1 ms retries covers that window; a real stall stays a failure rather
     * than blocking the input loop. EINTR costs nothing to retry because no
     * bytes were consumed. */
    int retries = 0;

    for (;;) {
        ssize_t n = write(dev->out_fd, buf, (size_t)len);

        if (n >= 0)
            return (int)n;

        if (errno == EINTR)
            continue;

        if (errno != EAGAIN && errno != EWOULDBLOCK)
            return -1;

        if (retries >= DSPLUS_UGEN_WRITE_RETRIES)
            return -1;

        retries++;
        ugen_sleep_ms(DSPLUS_UGEN_WRITE_PAUSE_MS);
    }
}
