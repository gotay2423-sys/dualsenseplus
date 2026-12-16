/*
 * DualSensePlus+ - Phase 1B local web UI.
 *
 * One dedicated thread serves a small HTTP/1.1 API on 0.0.0.0:8899 so a phone
 * or laptop on the same network can watch live telemetry and retune the four
 * profile slots without touching FTP. Everything is plain POSIX sockets and
 * pthreads from libkernel_web: no third-party server, no CDN, no external
 * asset of any kind (the whole UI is a single embedded HTML document).
 *
 * Threading model, which is the whole point of this module:
 *
 *   input loop (USB -> transform -> /dev/hid)
 *        |  dsplus_webui_publish()   copy a small snapshot in, microseconds
 *        |  dsplus_webui_sync()      apply a queued slot/profile change
 *        v
 *   shared state, one pthread_mutex_t
 *        ^
 *        |  dsplus_webui_* handlers  copy out, then answer on the socket
 *   server thread (blocking recv/send, 2 s socket timeouts)
 *
 * The input loop never performs network I/O and never waits for a browser: a
 * stalled client only ever blocks the server thread, which gives up after the
 * socket timeout and drops the connection.
 *
 * GUARDRAIL: this module reads and writes /data/dualsenseplus only. It never
 * talks to the controller, so there is no NVS traffic, no unlock opcode and
 * no calibration write reachable through the HTTP surface.
 */

#ifndef DSPLUS_WEBUI_H
#define DSPLUS_WEBUI_H

#include <stdbool.h>
#include <stdint.h>

#include "dsplus_config.h"
#include "profile.h"
#include "transform.h"

#define DSPLUS_WEBUI_PORT        8899
#define DSPLUS_WEBUI_TIMEOUT_SEC 2

/* One snapshot of the live controller, filled by the input loop on every
 * parsed HID packet and copied whole under the shared lock. */
typedef struct {
    bool     connected;
    uint16_t vid;
    uint16_t pid;
    char     model[24];
    char     firmware[24];

    bool     drift_ready;
    int      drift_lx, drift_ly, drift_rx, drift_ry;

    uint8_t  raw_lx, raw_ly, raw_rx, raw_ry;
    uint8_t  out_lx, out_ly, out_rx, out_ry;

    uint8_t  raw_l2, raw_r2;
    uint8_t  out_l2, out_r2;

    uint32_t raw_buttons;
    uint32_t out_buttons;

    bool     edge_lb, edge_rb, edge_fn_l, edge_fn_r;

    uint64_t frames;
} dsplus_telemetry_t;

/* Create the shared state, load all four slots and start the server thread.
 * Returns 0 when the thread was created; a bind failure is reported from the
 * thread and only disables the UI, it never stops the input loop. */
int  dsplus_webui_start(void);

/* Signal the thread, close the listening socket and join. Safe to call when
 * the UI never started. */
void dsplus_webui_stop(void);

/* Copy one telemetry snapshot in and mirror the transform's live profile for
 * its slot. Called from the input loop; holds the lock for a few microseconds
 * and never blocks on I/O. */
void dsplus_webui_publish(const dsplus_transform_t *t,
                          const dsplus_telemetry_t *tel);

/* Apply anything the HTTP side queued: a slot switch or an edited profile.
 * Called from the input loop before the next transform pass. */
void dsplus_webui_sync(dsplus_transform_t *t);

#endif /* DSPLUS_WEBUI_H */
