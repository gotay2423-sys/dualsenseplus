/*
 * DualSensePlus+ - Native Windows USB HID backend (implements usb_ugen.h).
 *
 * Uses only standard Windows system libraries (hid.dll, setupapi.dll) with
 * zero third-party dependencies. Supports up to two simultaneous USB DualSense
 * or DualSense Edge controllers (VID 054C, PID 0CE6 / 0DF2), overlapped
 * 500/1000 Hz input reads, Output Report 0x02 writes (RGB, adaptive triggers,
 * rumble), and Feature Report GET/SET (firmware 0x20, NVS 0x80/0x81, gated
 * Phase 3B calibration 0x82/0x83).
 */

#ifdef _WIN32

#include "usb_ugen.h"
#include "dsplus_config.h"

#include <windows.h>
#include <setupapi.h>
#include <hidsdi.h>
#include <hidpi.h>

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t fnv1a_lower(const char *s)
{
    uint32_t h = 2166136261u;
    while (*s) {
        unsigned char c = (unsigned char)tolower((unsigned char)*s++);
        h ^= c;
        h *= 16777619u;
    }
    return h;
}

static bool start_async_read(dsplus_ugen_t *dev)
{
    OVERLAPPED *ov = (OVERLAPPED *)dev->read_ov;
    HANDLE h = (HANDLE)dev->hid_handle;
    DWORD rlen = dev->in_len ? (DWORD)dev->in_len : DSPLUS_DS5_REPORT_LEN;

    if (rlen > sizeof(dev->read_buf))
        rlen = (DWORD)sizeof(dev->read_buf);

    ResetEvent((HANDLE)dev->read_ev);
    memset(ov, 0, sizeof(*ov));
    ov->hEvent = (HANDLE)dev->read_ev;

    DWORD got = 0;
    BOOL ok = ReadFile(h, dev->read_buf, rlen, &got, ov);
    if (ok) {
        SetEvent((HANDLE)dev->read_ev);
        dev->read_pending = true;
        return true;
    }

    DWORD err = GetLastError();
    if (err == ERROR_IO_PENDING) {
        dev->read_pending = true;
        return true;
    }

    dev->read_pending = false;
    return false;
}

int dsplus_ugen_open_excluding(dsplus_ugen_t *dev, const char *exclude_name)
{
    if (!dev)
        return -1;

    memset(dev, 0, sizeof(*dev));
    dev->ctl_fd = -1;
    dev->in_fd = -1;
    dev->out_fd = -1;

    GUID hid_guid;
    HidD_GetHidGuid(&hid_guid);

    HDEVINFO info = SetupDiGetClassDevsA(
        &hid_guid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (info == INVALID_HANDLE_VALUE)
        return -1;

    SP_DEVICE_INTERFACE_DATA ifdata;
    memset(&ifdata, 0, sizeof(ifdata));
    ifdata.cbSize = sizeof(ifdata);

    for (DWORD idx = 0;
         SetupDiEnumDeviceInterfaces(info, NULL, &hid_guid, idx, &ifdata);
         idx++) {
        DWORD req_size = 0;
        SetupDiGetDeviceInterfaceDetailA(info, &ifdata, NULL, 0, &req_size, NULL);
        if (req_size == 0 || req_size > 1024)
            continue;

        SP_DEVICE_INTERFACE_DETAIL_DATA_A *detail =
            (SP_DEVICE_INTERFACE_DETAIL_DATA_A *)calloc(1, req_size);
        if (!detail)
            continue;
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_A);

        if (!SetupDiGetDeviceInterfaceDetailA(info, &ifdata, detail, req_size,
                                              NULL, NULL)) {
            free(detail);
            continue;
        }

        char id_tag[16];
        snprintf(id_tag, sizeof(id_tag), "hid-%08X",
                 (unsigned)fnv1a_lower(detail->DevicePath));

        if (exclude_name && exclude_name[0] &&
            strcmp(id_tag, exclude_name) == 0) {
            free(detail);
            continue;
        }

        HANDLE h = CreateFileA(
            detail->DevicePath,
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            NULL,
            OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED,
            NULL);

        if (h == INVALID_HANDLE_VALUE) {
            free(detail);
            continue;
        }

        HIDD_ATTRIBUTES attr;
        memset(&attr, 0, sizeof(attr));
        attr.Size = sizeof(attr);

        bool match = false;
        HIDP_CAPS caps;
        memset(&caps, 0, sizeof(caps));

        if (HidD_GetAttributes(h, &attr) &&
            attr.VendorID == DSPLUS_VID &&
            (attr.ProductID == DSPLUS_PID_DUALSENSE ||
             attr.ProductID == DSPLUS_PID_DUALSENSE_EDGE)) {
            PHIDP_PREPARSED_DATA ppd = NULL;
            if (HidD_GetPreparsedData(h, &ppd) && ppd) {
                if (HidP_GetCaps(ppd, &caps) == HIDP_STATUS_SUCCESS &&
                    caps.UsagePage == 0x01 && caps.Usage == 0x05 &&
                    caps.InputReportByteLength >= DSPLUS_DS5_REPORT_LEN) {
                    match = true;
                }
                HidD_FreePreparsedData(ppd);
            }
        }

        if (!match) {
            CloseHandle(h);
            free(detail);
            continue;
        }

        HANDLE rev = CreateEventA(NULL, TRUE, FALSE, NULL);
        HANDLE wev = CreateEventA(NULL, TRUE, FALSE, NULL);
        OVERLAPPED *ov = (OVERLAPPED *)calloc(1, sizeof(OVERLAPPED));

        if (!rev || !wev || !ov) {
            if (rev) CloseHandle(rev);
            if (wev) CloseHandle(wev);
            free(ov);
            CloseHandle(h);
            free(detail);
            continue;
        }

        snprintf(dev->name, sizeof(dev->name), "%s", id_tag);
        snprintf(dev->dev_path, sizeof(dev->dev_path), "%s",
                 detail->DevicePath);
        dev->vid = attr.VendorID;
        dev->pid = attr.ProductID;
        dev->in_len = caps.InputReportByteLength;
        dev->out_len = caps.OutputReportByteLength;
        dev->feat_len = caps.FeatureReportByteLength;
        dev->hid_handle = h;
        dev->read_ev = rev;
        dev->write_ev = wev;
        dev->read_ov = ov;
        dev->ctl_fd = 1;
        dev->in_fd = 1;
        dev->out_fd = (caps.OutputReportByteLength >= 48) ? 1 : -1;
        dev->iface = 3;
        dev->in_ep = 4;
        dev->out_ep = 3;
        dev->open = true;

        free(detail);
        SetupDiDestroyDeviceInfoList(info);

        DSPLUS_LOG("winhid opened %s VID:PID %04X:%04X (in=%u out=%u feat=%u)",
                   dev->name, dev->vid, dev->pid,
                   (unsigned)dev->in_len, (unsigned)dev->out_len,
                   (unsigned)dev->feat_len);
        return 0;
    }

    SetupDiDestroyDeviceInfoList(info);
    return -1;
}

int dsplus_ugen_open(dsplus_ugen_t *dev)
{
    return dsplus_ugen_open_excluding(dev, NULL);
}

void dsplus_ugen_close(dsplus_ugen_t *dev)
{
    if (!dev)
        return;

    if (dev->hid_handle && dev->hid_handle != INVALID_HANDLE_VALUE) {
        CancelIoEx((HANDLE)dev->hid_handle, NULL);
        CloseHandle((HANDLE)dev->hid_handle);
    }
    if (dev->read_ev)
        CloseHandle((HANDLE)dev->read_ev);
    if (dev->write_ev)
        CloseHandle((HANDLE)dev->write_ev);
    if (dev->read_ov)
        free(dev->read_ov);

    dev->hid_handle = NULL;
    dev->read_ev = NULL;
    dev->write_ev = NULL;
    dev->read_ov = NULL;
    dev->read_pending = false;
    dev->open = false;
    dev->ctl_fd = dev->in_fd = dev->out_fd = -1;
}

int dsplus_ugen_read(dsplus_ugen_t *dev, uint8_t *buf, int len)
{
    if (!dev || !dev->open || !dev->hid_handle || !buf || len <= 0)
        return -1;

    if (!dev->read_pending) {
        if (!start_async_read(dev))
            return -1;
    }

    DWORD wait = WaitForSingleObject((HANDLE)dev->read_ev, 2);
    if (wait == WAIT_TIMEOUT)
        return 0;
    if (wait != WAIT_OBJECT_0)
        return -1;

    DWORD got = 0;
    OVERLAPPED *ov = (OVERLAPPED *)dev->read_ov;
    BOOL ok = GetOverlappedResult((HANDLE)dev->hid_handle, ov, &got, FALSE);
    dev->read_pending = false;

    if (!ok)
        return -1;

    int copy = (int)got;
    if (copy > len)
        copy = len;
    if (copy > 0)
        memcpy(buf, dev->read_buf, (size_t)copy);

    /* Immediately arm the next overlapped read for 500/1000 Hz continuity. */
    (void)start_async_read(dev);

    return copy;
}

int dsplus_ugen_write(dsplus_ugen_t *dev, const uint8_t *buf, int len)
{
    if (!dev || !dev->open || !dev->hid_handle || !buf || len <= 0)
        return -1;

    uint8_t out[128];
    DWORD wlen = dev->out_len ? (DWORD)dev->out_len : (DWORD)len;
    if (wlen < (DWORD)len)
        wlen = (DWORD)len;
    if (wlen > sizeof(out))
        return -1;

    memset(out, 0, wlen);
    memcpy(out, buf, (size_t)len);

    OVERLAPPED ov;
    memset(&ov, 0, sizeof(ov));
    ResetEvent((HANDLE)dev->write_ev);
    ov.hEvent = (HANDLE)dev->write_ev;

    DWORD written = 0;
    BOOL ok = WriteFile((HANDLE)dev->hid_handle, out, wlen, &written, &ov);
    if (!ok) {
        if (GetLastError() != ERROR_IO_PENDING)
            return -1;
        if (WaitForSingleObject((HANDLE)dev->write_ev, 50) != WAIT_OBJECT_0) {
            CancelIoEx((HANDLE)dev->hid_handle, &ov);
            return -1;
        }
        if (!GetOverlappedResult((HANDLE)dev->hid_handle, &ov, &written, FALSE))
            return -1;
    }

    return (int)written;
}

int dsplus_ugen_get_feature(dsplus_ugen_t *dev, uint8_t report_id,
                            uint8_t *buf, int len)
{
    if (!dev || !dev->open || !dev->hid_handle || !buf || len <= 0)
        return -1;

    uint8_t tmp[512];
    int flen = dev->feat_len ? (int)dev->feat_len : len;
    if (flen < len)
        flen = len;
    if (flen > (int)sizeof(tmp))
        flen = (int)sizeof(tmp);

    memset(tmp, 0, (size_t)flen);
    tmp[0] = report_id;

    if (!HidD_GetFeature((HANDLE)dev->hid_handle, tmp, (ULONG)flen))
        return -1;

    int copy = (len < flen) ? len : flen;
    memcpy(buf, tmp, (size_t)copy);
    return copy;
}

int dsplus_ugen_set_feature(dsplus_ugen_t *dev, uint8_t report_id,
                            const uint8_t *buf, int len)
{
    if (!dev || !dev->open || !dev->hid_handle || !buf || len <= 0)
        return -1;

    uint8_t tmp[512];
    int flen = dev->feat_len ? (int)dev->feat_len : len;
    if (flen < len)
        flen = len;
    if (flen > (int)sizeof(tmp))
        flen = (int)sizeof(tmp);

    memset(tmp, 0, (size_t)flen);
    memcpy(tmp, buf, (size_t)len);
    tmp[0] = report_id;

    if (!HidD_SetFeature((HANDLE)dev->hid_handle, tmp, (ULONG)flen))
        return -1;

    return len;
}

#endif /* _WIN32 */
