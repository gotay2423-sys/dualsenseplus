/*
 * DualSensePlus+ - Phase 1B local web UI server.
 *
 * One thread, one listening socket on 0.0.0.0:8899, four endpoints. The
 * document itself is a single compiled-in string (include/webui_html.h), so
 * there is no web root to install and no external asset to fetch.
 *
 * Design constraints that shaped this file:
 *
 *   - The USB read -> transform -> /dev/hid loop must never wait on a socket.
 *     It only ever calls dsplus_webui_publish_pad()/dsplus_webui_sync_pad(), which
 *     take a mutex and memcpy a small snapshot: no I/O, no allocation, no
 *     lock held across a syscall.
 *   - A stalled browser cannot wedge the server: every accepted socket gets
 *     two-second send/recv timeouts, and only this thread ever touches it.
 *   - Requests are parsed minimally and bodies are handed to profile.c's own
 *     key=value parser, so there is exactly one config format in the project.
 *
 * GUARDRAIL: everything reachable from HTTP is /data/dualsenseplus user data
 * plus the in-memory profile. No controller transaction exists here, so the
 * web surface can never reach NVS: no unlock opcode, no calibration write.
 */

#include "webui.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#ifndef _WIN32
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#include "dsplus_notify.h"
#include "transform.h"
#include "webui_html.h"
#include "webui_icon.h"

#define DSPLUS_WEBUI_REQ_MAX   20480
#define DSPLUS_WEBUI_BODY_MAX  16384
#define DSPLUS_WEBUI_JSON_MAX  16384
#define DSPLUS_WEBUI_POLL_MS   200   /* accept() wake-up granularity        */

typedef struct {
    dsplus_mutex_t     lock;

    /* One telemetry snapshot per pad; the HTTP side always reads the pad the
     * browser selected (view_pad). */
    dsplus_telemetry_t tel[DSPLUS_MAX_PADS];

    /* All four profile slots are shared: either pad may run any of them. */
    dsplus_profile_t   profiles[DSPLUS_PROFILE_SLOTS];

    /* The slot each pad is running right now, so a save of that slot reaches
     * the right transform even when the other pad runs a different one. */
    int                pad_slots[DSPLUS_MAX_PADS];

    /* The persisted startup slot belongs to player 1. */
    int                active_slot;

    /* Pad the browser is looking at; 0 until POST /api/pad says otherwise. */
    int                view_pad;

    /* Queued by the HTTP thread, applied by the input loop. -1 means none. */
    int                pending_select[DSPLUS_MAX_PADS];

    /* Bits of pads whose running slot was saved and needs a reload. */
    uint32_t           pending_apply_mask;

    /* Phase 3B: at most one calibration request per pad may be in flight. The
     * HTTP side only ever fills these in, the input loop only ever takes. */
    dsplus_cal_op_t    pending_cal[DSPLUS_MAX_PADS];
    bool               pending_cal_permanent[DSPLUS_MAX_PADS];

    /* POST /api/rebind: bits of pads the input loop must re-attach to a user.
     * Set here, cleared by dsplus_webui_take_rebind_mask(). */
    uint32_t           pending_rebind_mask;

    /* v1.4: one rumble pulse and one output preview per pad, filled by the
     * HTTP side and consumed by the input loop. Nothing here is persisted. */
    bool               pending_rumble[DSPLUS_MAX_PADS];
    uint8_t            rumble_left[DSPLUS_MAX_PADS];
    uint8_t            rumble_right[DSPLUS_MAX_PADS];
    uint16_t           rumble_ms[DSPLUS_MAX_PADS];

    bool               pending_preview[DSPLUS_MAX_PADS];
    dsplus_preview_t   preview[DSPLUS_MAX_PADS];

    /* v1.3 hardware-rate circularity, one measurement per pad so switching
     * P1/P2 keeps each sweep intact. The input loop updates the bins from
     * dsplus_webui_publish_pad(); the HTTP side only configures and clears. */
    bool               circ_on[DSPLUS_MAX_PADS];
    bool               circ_out[DSPLUS_MAX_PADS];   /* false=Raw, true=Output */
    uint16_t           circ_ls[DSPLUS_MAX_PADS][DSPLUS_CIRC_SECTORS];
    uint16_t           circ_rs[DSPLUS_MAX_PADS][DSPLUS_CIRC_SECTORS];

    /* Monotonic revision of everything /api/live does not carry, so a 30 ms
     * live poll only pulls the full state document when something moved. */
    uint32_t           rev;

    /* v1.6 global preference: subtle 90 ms haptic pulse on slot switch. */
    bool               slot_haptic;

    /* v1.7 per-pad hardware Test Lock queue (POST /api/testlock). */
    bool               pending_testlock[DSPLUS_MAX_PADS];
    bool               pending_testlock_val[DSPLUS_MAX_PADS];

    /* v1.7 virtual pad mode label ("ps5_hid", "vigem_x360", "workbench"). */
    char               vpad_mode[24];
} dsplus_webui_state_t;

static dsplus_webui_state_t g_state;
static dsplus_thread_t      g_thread;
static volatile int         g_stop;
static volatile int         g_shutdown_req;   /* POST /api/shutdown arrived  */
static volatile dsplus_sock_t g_listen_fd = DSPLUS_INVALID_SOCK;
static bool                 g_started;
static uint16_t             g_cfg_port = DSPLUS_WEBUI_PORT;
#ifdef _WIN32
static bool                 g_cfg_lan = false;
static bool                 g_wsa_up = false;
#else
static bool                 g_cfg_lan = true;
#endif

void dsplus_webui_configure(uint16_t port, bool bind_lan)
{
    if (port > 0)
        g_cfg_port = port;
    g_cfg_lan = bind_lan;
}

void dsplus_webui_set_vpad_mode(const char *mode)
{
    if (!mode || !*mode)
        return;
    if (g_started)
        dsplus_mutex_lock(&g_state.lock);
    snprintf(g_state.vpad_mode, sizeof(g_state.vpad_mode), "%s", mode);
    if (g_started) {
        g_state.rev++;
        dsplus_mutex_unlock(&g_state.lock);
    }
}

/* Single server thread, so the request/response scratch stays static instead
 * of eating thread stack. Nothing else in the process touches these. */
static char g_req[DSPLUS_WEBUI_REQ_MAX];
static char g_body[DSPLUS_WEBUI_BODY_MAX];
static char g_json[DSPLUS_WEBUI_JSON_MAX];

/* One refused request gets exactly one diagnostic line, with the numbers that
 * decide whether the body actually survived the trip. */
typedef struct {
    const char *method;
    const char *target;
    int         content_length;
    int         body_bytes;
} dsplus_req_ctx_t;

static void log_400(const dsplus_req_ctx_t *ctx, const char *why)
{
    char snip[81];
    int n = ctx->body_bytes;

    if (n < 0)
        n = 0;
    if (n > 80)
        n = 80;

    for (int i = 0; i < n; i++) {
        unsigned char c = (unsigned char)g_body[i];
        snip[i] = (c >= 0x20 && c < 0x7F) ? (char)c : '.';
    }
    snip[n] = '\0';

    DSPLUS_LOG("webui 400 %s %s content_length=%d body_bytes_read=%d body=\"%s\" (%s)",
               (ctx->method && *ctx->method) ? ctx->method : "-",
               (ctx->target && *ctx->target) ? ctx->target : "-",
               ctx->content_length, ctx->body_bytes, snip, why);
}

/* ---- Small text helpers ------------------------------------------------- */

static size_t jadd(char *buf, size_t cap, size_t len, const char *fmt, ...)
{
    if (len >= cap - 1)
        return len;

    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + len, cap - len, fmt, ap);
    va_end(ap);

    if (n <= 0)
        return len;

    len += (size_t)n;
    if (len >= cap)
        len = cap - 1;

    return len;
}

/* JSON string escaping for the profile name, which is free text typed in a
 * browser. Control characters become spaces so one field can never break the
 * document. */
static void json_escape(char *dst, size_t cap, const char *src)
{
    size_t o = 0;

    if (cap == 0)
        return;

    for (size_t i = 0; src[i] && o + 1 < cap; i++) {
        unsigned char c = (unsigned char)src[i];

        if (c == '"' || c == '\\') {
            if (o + 3 >= cap)
                break;
            dst[o++] = '\\';
            dst[o++] = (char)c;
        } else if (c < 0x20 || c == 0x7F) {
            dst[o++] = ' ';
        } else {
            dst[o++] = (char)c;
        }
    }

    dst[o] = '\0';
}

/* ---- HTTP plumbing ------------------------------------------------------ */

static void send_all(dsplus_sock_t fd, const char *buf, size_t len)
{
    size_t off = 0;

    while (off < len) {
#ifdef _WIN32
        int n = send(fd, buf + off, (int)(len - off), 0);
        if (n <= 0)
            return;
#else
        ssize_t n = send(fd, buf + off, len - off, 0);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return;
        }
        if (n == 0)
            return;
#endif
        off += (size_t)n;
    }
}

static void respond_extra(dsplus_sock_t fd, int code, const char *status,
                          const char *ctype, const char *extra_hdrs,
                          const void *body, size_t blen)
{
    char hdr[512];
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %u\r\n"
                     "%s"
                     "Connection: close\r\n"
                     "\r\n",
                     code, status, ctype, (unsigned)blen,
                     extra_hdrs ? extra_hdrs : "Cache-Control: no-store\r\n");

    if (n > 0)
        send_all(fd, hdr, (size_t)n);
    if (body && blen)
        send_all(fd, (const char *)body, blen);
}

static void respond(dsplus_sock_t fd, int code, const char *status, const char *ctype,
                    const char *body, size_t blen)
{
    respond_extra(fd, code, status, ctype, "Cache-Control: no-store\r\n",
                  body, blen);
}

static void respond_json(dsplus_sock_t fd, int code, const char *status, const char *body)
{
    respond(fd, code, status, "application/json", body,
            body ? strlen(body) : 0);
}

static void respond_text(dsplus_sock_t fd, int code, const char *status, const char *text)
{
    respond(fd, code, status, "text/plain; charset=utf-8", text,
            text ? strlen(text) : 0);
}

/* ---- Request parsing ---------------------------------------------------- */

/* Reads one decimal header value. A header can only begin at the start of a
 * line, so the scan must step from line to line; skipping two bytes at a time
 * lands mid-header and misses Content-Length depending on header order. */
static int header_int(const char *req, int header_end, const char *name)
{
    size_t nlen = strlen(name);
    const char *p = strstr(req, "\r\n");

    while (p && (int)(p - req) < header_end) {
        p += 2;
        if ((int)(p - req) >= header_end)
            break;

        if (strncasecmp(p, name, nlen) == 0) {
            const char *v = p + nlen;

            while (*v == ' ' || *v == '\t')
                v++;
            return (int)strtol(v, NULL, 10);
        }

        p = strstr(p, "\r\n");
    }

    return 0;
}

/* key=value lookup over a request body, used for the one-field endpoints.
 * Lines end at CR, LF or CRLF, and both ends of every value are trimmed, so a
 * browser's line endings never change what is parsed. */
static int body_value(const char *body, int blen, const char *key,
                      char *out, size_t cap)
{
    size_t klen = strlen(key);
    const char *p = body;
    const char *end = body + blen;

    while (p < end) {
        while (p < end && (*p == '\r' || *p == '\n'))
            p++;
        if (p >= end)
            break;

        const char *eol = p;
        while (eol < end && *eol != '\r' && *eol != '\n')
            eol++;

        if ((size_t)(eol - p) > klen && strncasecmp(p, key, klen) == 0 &&
            p[klen] == '=') {
            const char *v = p + klen + 1;
            size_t vlen = (size_t)(eol - v);

            while (vlen > 0 && (v[vlen - 1] == '\r' || v[vlen - 1] == ' ' ||
                                v[vlen - 1] == '\t'))
                vlen--;
            while (vlen > 0 && (*v == ' ' || *v == '\t')) {
                v++;
                vlen--;
            }

            if (vlen >= cap)
                vlen = cap - 1;
            memcpy(out, v, vlen);
            out[vlen] = '\0';
            return 0;
        }

        p = eol;
    }

    return -1;
}

static int parse_slot_value(const char *val, int *slot)
{
    char *end = NULL;
    long v;

    if (!val || !*val)
        return -1;

    v = strtol(val, &end, 10);
    if (end == val || *end != '\0')
        return -1;
    if (v < 0 || v >= DSPLUS_PROFILE_SLOTS)
        return -1;

    *slot = (int)v;
    return 0;
}

/* ?slot=N in the request path, used when the body does not carry one. */
static int query_slot(const char *query, int *slot)
{
    const char *p = query;

    while (p && *p) {
        if (strncasecmp(p, "slot=", 5) == 0) {
            char val[16];
            size_t n = 0;

            while (p[5 + n] && p[5 + n] != '&' && n + 1 < sizeof(val)) {
                val[n] = p[5 + n];
                n++;
            }
            val[n] = '\0';
            return parse_slot_value(val, slot);
        }

        p = strchr(p, '&');
        if (p)
            p++;
    }

    return -1;
}

/* Body first, query string as the fallback: a POST whose body never made it
 * through still switches the right slot instead of failing the whole action. */
static int body_slot(const char *body, int blen, const char *query, int *slot)
{
    char val[16];

    if (body_value(body, blen, "slot", val, sizeof(val)) == 0 &&
        parse_slot_value(val, slot) == 0)
        return 0;

    return query_slot(query, slot);
}

/* ---- v1.3 circularity ---------------------------------------------------
 *
 * The sweep is sampled here, inside the same lock that copies the frame, so a
 * fast stick pass cannot miss sectors between two browser polls. Only the rim
 * counts (r >= 0.65) and a sector keeps its furthest radius, which is what
 * makes a tidy circle read 1.000 in every visited bin.
 */

#define WEBUI_PI_F     3.14159265358979f
#define WEBUI_TWO_PI_F 6.28318530717959f

static void circ_sample_stick(uint16_t bin[DSPLUS_CIRC_SECTORS],
                              unsigned x, unsigned y)
{
    float nx = ((float)x - 128.0f) / 127.0f;
    float ny = ((float)y - 128.0f) / 127.0f;
    float r;
    int i;

    if (nx < -1.0f)
        nx = -1.0f;
    else if (nx > 1.0f)
        nx = 1.0f;
    if (ny < -1.0f)
        ny = -1.0f;
    else if (ny > 1.0f)
        ny = 1.0f;

    r = sqrtf(nx * nx + ny * ny);
    if (r < 0.65f)
        return;

    i = (int)((atan2f(ny, nx) + WEBUI_PI_F) / WEBUI_TWO_PI_F *
              (float)DSPLUS_CIRC_SECTORS);
    if (i < 0)
        i = 0;
    if (i >= DSPLUS_CIRC_SECTORS)
        i = DSPLUS_CIRC_SECTORS - 1;

    if (r > (float)DSPLUS_CIRC_MAX_R / 1000.0f)
        r = (float)DSPLUS_CIRC_MAX_R / 1000.0f;

    uint16_t v = (uint16_t)lroundf(r * 1000.0f);

    if (v > bin[i])
        bin[i] = v;
}

/* One circularity block for /api/state and /api/live. An untouched sweep is
 * sent as two empty arrays, which keeps the fast live document small until the
 * test is actually running. */
static size_t json_circ(char *out, size_t cap, size_t len, bool on, bool use_out,
                        const uint16_t *ls, const uint16_t *rs)
{
    bool any = false;

    for (int i = 0; i < DSPLUS_CIRC_SECTORS; i++) {
        if (ls[i] || rs[i]) {
            any = true;
            break;
        }
    }

    len = jadd(out, cap, len, "\"circ\":{\"on\":%s,\"src\":\"%s\",",
               on ? "true" : "false", use_out ? "out" : "raw");

    if (!any)
        return jadd(out, cap, len, "\"ls\":[],\"rs\":[]}");

    len = jadd(out, cap, len, "\"ls\":[");
    for (int i = 0; i < DSPLUS_CIRC_SECTORS; i++)
        len = jadd(out, cap, len, "%u%s", (unsigned)ls[i],
                   (i + 1 < DSPLUS_CIRC_SECTORS) ? "," : "");

    len = jadd(out, cap, len, "],\"rs\":[");
    for (int i = 0; i < DSPLUS_CIRC_SECTORS; i++)
        len = jadd(out, cap, len, "%u%s", (unsigned)rs[i],
                   (i + 1 < DSPLUS_CIRC_SECTORS) ? "," : "");

    return jadd(out, cap, len, "]}");
}

/* ---- State document ----------------------------------------------------- */

static size_t json_stick(char *out, size_t cap, size_t len, const char *key,
                         const dsplus_stick_cfg_t *s)
{
    return jadd(out, cap, len,
                "\"%s\":{\"dz\":%d,\"outer\":%d,\"cx\":%d,\"cy\":%d,"
                "\"auto\":%s,\"curve\":\"%s\",\"adj\":%d,"
                "\"adz\":%d,\"inv\":%s},",
                key, s->deadzone_pct, s->outer_pct, s->center_x, s->center_y,
                s->auto_drift ? "true" : "false",
                dsplus_curve_name(s->curve), s->curve_adj,
                s->anti_dz, s->invert_y ? "true" : "false");
}

static size_t json_profile(char *out, size_t cap, size_t len, int slot,
                           const dsplus_profile_t *p)
{
    char name[DSPLUS_PROFILE_NAME_MAX * 2 + 4];

    json_escape(name, sizeof(name), p->name);

    len = jadd(out, cap, len, "%s{\"slot\":%d,\"name\":\"%s\",",
               slot ? "," : "", slot, name);
    len = json_stick(out, cap, len, "ls", &p->ls);
    len = json_stick(out, cap, len, "rs", &p->rs);
    len = jadd(out, cap, len,
               "\"l2\":{\"dz\":%d,\"hair\":%d,\"mode\":\"%s\",\"start\":%d,\"str\":%d},",
               p->l2.deadzone_pct, p->l2.hair_pct,
               dsplus_trig_mode_name(p->l2.mode), p->l2.start_zone,
               p->l2.strength);
    len = jadd(out, cap, len,
               "\"r2\":{\"dz\":%d,\"hair\":%d,\"mode\":\"%s\",\"start\":%d,\"str\":%d},",
               p->r2.deadzone_pct, p->r2.hair_pct,
               dsplus_trig_mode_name(p->r2.mode), p->r2.start_zone,
               p->r2.strength);

    len = jadd(out, cap, len, "\"led\":{\"r\":%u,\"g\":%u,\"b\":%u},",
               (unsigned)p->led_r, (unsigned)p->led_g, (unsigned)p->led_b);

    len = jadd(out, cap, len, "\"remap\":[");
    for (int i = 0; i < DSPLUS_BTN_COUNT; i++)
        len = jadd(out, cap, len, "%d%s", (int)p->remap[i],
                   (i + 1 < DSPLUS_BTN_COUNT) ? "," : "");

    /* Chord table travels as the same length, indexed by source, so the page
     * can pair it with the primary selects without a second key. */
    len = jadd(out, cap, len, "],\"remap2\":[");
    for (int i = 0; i < DSPLUS_BTN_COUNT; i++)
        len = jadd(out, cap, len, "%d%s", (int)p->remap2[i],
                   (i + 1 < DSPLUS_BTN_COUNT) ? "," : "");

    len = jadd(out, cap, len,
               "],\"turbo\":{\"mask\":%u,\"hz\":%d},"
               "\"toggle\":{\"mask\":%u},"
               "\"pass\":{\"touch\":%s,\"imu\":%s}}",
               (unsigned)p->turbo_mask, p->turbo_hz,
               (unsigned)p->toggle_mask,
               p->touch_passthrough ? "true" : "false",
               p->imu_passthrough ? "true" : "false");

    return len;
}

/* One poll from the UI renders everything, so telemetry and all four slots
 * travel together. The snapshot is copied out under the lock and formatted
 * after it is released. Top-level keys describe the pad the browser selected
 * (view_pad) and stay exactly what they were before two-player support; the
 * pads array is what the player switcher draws. */
static size_t build_state_json(char *out, size_t cap)
{
    dsplus_telemetry_t tel;
    dsplus_telemetry_t pad_tel[DSPLUS_MAX_PADS];
    dsplus_profile_t   prof[DSPLUS_PROFILE_SLOTS];
    uint16_t           circ_ls[DSPLUS_CIRC_SECTORS];
    uint16_t           circ_rs[DSPLUS_CIRC_SECTORS];
    int slots[DSPLUS_MAX_PADS];
    int active;
    int view;
    bool toasts;
    bool slot_haptic;
    bool circ_on;
    bool circ_out;
    char vpad_mode[24];
    uint32_t rev;

    dsplus_mutex_lock(&g_state.lock);
    view = g_state.view_pad;
    if (view < 0 || view >= DSPLUS_MAX_PADS)
        view = 0;
    tel = g_state.tel[view];
    memcpy(pad_tel, g_state.tel, sizeof(pad_tel));
    memcpy(prof, g_state.profiles, sizeof(prof));
    memcpy(slots, g_state.pad_slots, sizeof(slots));
    active = slots[view];
    memcpy(circ_ls, g_state.circ_ls[view], sizeof(circ_ls));
    memcpy(circ_rs, g_state.circ_rs[view], sizeof(circ_rs));
    circ_on = g_state.circ_on[view];
    circ_out = g_state.circ_out[view];
    rev = g_state.rev;
    slot_haptic = g_state.slot_haptic;
    snprintf(vpad_mode, sizeof(vpad_mode), "%s",
             g_state.vpad_mode[0] ? g_state.vpad_mode : "ps5_hid");
    dsplus_mutex_unlock(&g_state.lock);

    /* Global, not per pad: read outside the state lock so the notify module's
     * own lock is never taken while this one is held. */
    toasts = dsplus_notify_is_enabled();

    size_t len = 0;

    len = jadd(out, cap, len,
               "{\"version\":\"%s\",\"rev\":%u,\"connected\":%s,\"vid\":%u,\"pid\":%u,"
               "\"model\":\"%s\",\"firmware\":\"%s\",\"active\":%d,"
               "\"frames\":%llu,\"hz\":%u,",
               DSPLUS_VERSION, (unsigned)rev,
               tel.connected ? "true" : "false",
               (unsigned)tel.vid, (unsigned)tel.pid,
               tel.model, tel.firmware, active,
               (unsigned long long)tel.frames, (unsigned)tel.poll_hz);

    len = jadd(out, cap, len,
               "\"drift\":{\"ready\":%s,\"lx\":%d,\"ly\":%d,\"rx\":%d,\"ry\":%d},",
               tel.drift_ready ? "true" : "false",
               tel.drift_lx, tel.drift_ly, tel.drift_rx, tel.drift_ry);

    len = jadd(out, cap, len,
               "\"raw\":{\"lx\":%u,\"ly\":%u,\"rx\":%u,\"ry\":%u,"
               "\"l2\":%u,\"r2\":%u,\"buttons\":%u},",
               (unsigned)tel.raw_lx, (unsigned)tel.raw_ly,
               (unsigned)tel.raw_rx, (unsigned)tel.raw_ry,
               (unsigned)tel.raw_l2, (unsigned)tel.raw_r2,
               (unsigned)tel.raw_buttons);

    len = jadd(out, cap, len,
               "\"out\":{\"lx\":%u,\"ly\":%u,\"rx\":%u,\"ry\":%u,"
               "\"l2\":%u,\"r2\":%u,\"buttons\":%u},",
               (unsigned)tel.out_lx, (unsigned)tel.out_ly,
               (unsigned)tel.out_rx, (unsigned)tel.out_ry,
               (unsigned)tel.out_l2, (unsigned)tel.out_r2,
               (unsigned)tel.out_buttons);

    /* v1.4 button matrix: the raw word before tuning and the word the virtual
     * pad actually receives, so a masked press can be seen as masked. */
    len = jadd(out, cap, len, "\"btns\":{\"raw\":%u,\"out\":%u},",
               (unsigned)tel.raw_buttons, (unsigned)tel.out_buttons);

    len = jadd(out, cap, len,
               "\"edge\":{\"lb\":%s,\"rb\":%s,\"fnl\":%s,\"fnr\":%s},",
               tel.edge_lb ? "true" : "false",
               tel.edge_rb ? "true" : "false",
               tel.edge_fn_l ? "true" : "false",
               tel.edge_fn_r ? "true" : "false");

    len = jadd(out, cap, len,
               "\"battery\":{\"pct\":%u,\"state\":%u},\"mute\":%s,",
               (unsigned)tel.battery_pct, (unsigned)tel.battery_state,
               tel.mute ? "true" : "false");

    len = jadd(out, cap, len,
               "\"nvs\":{\"valid\":%s,\"locked\":%s,\"raw\":%u},",
               tel.nvs_valid ? "true" : "false",
               tel.nvs_locked ? "true" : "false",
               (unsigned)tel.nvs_raw);

    /* v1.2 passthrough readout: the packed touch contacts as injected, and the
     * motion vectors in rad/s and g. Kept compact so the 1 Hz-ish poll stays
     * cheap on a phone. */
    len = jadd(out, cap, len,
               "\"touch\":{\"count\":%u,\"x0\":%u,\"y0\":%u,\"x1\":%u,\"y1\":%u},",
               (unsigned)tel.touch_count,
               (unsigned)tel.touch_x[0], (unsigned)tel.touch_y[0],
               (unsigned)tel.touch_x[1], (unsigned)tel.touch_y[1]);

    len = jadd(out, cap, len,
               "\"imu\":{\"gx\":%.3f,\"gy\":%.3f,\"gz\":%.3f,"
               "\"ax\":%.3f,\"ay\":%.3f,\"az\":%.3f},",
               (double)tel.gyro[0], (double)tel.gyro[1], (double)tel.gyro[2],
               (double)tel.accel[0], (double)tel.accel[1], (double)tel.accel[2]);

    /* v1.3 circularity: the same hardware-rate sweep /api/live carries, so the
     * Calibration tab still reads it when only the full document is refreshed. */
    len = json_circ(out, cap, len, circ_on, circ_out, circ_ls, circ_rs);
    len = jadd(out, cap, len, ",");

    /* User binding of the viewed pad: the SceUserService id its /dev/hid
     * device was registered under and the kernel handle it got back. */
    len = jadd(out, cap, len, "\"vpad_user\":%u,\"vpad_handle\":%d,",
               (unsigned)tel.vpad_user, (int)tel.vpad_handle);

    {
        /* Free text from the firmware-facing helpers, so it is escaped like
         * the profile name: one field can never break the document. */
        char stage[sizeof(tel.cal_stage) * 2 + 4];
        char msg[sizeof(tel.cal_msg) * 2 + 4];

        json_escape(stage, sizeof(stage), tel.cal_stage);
        json_escape(msg, sizeof(msg), tel.cal_msg);

        len = jadd(out, cap, len,
                   "\"cal\":{\"supported\":%s,\"busy\":%s,\"ok\":%s,"
                   "\"stage\":\"%s\",\"msg\":\"%s\"},",
                   (tel.connected && tel.pid == DSPLUS_PID_DUALSENSE) ?
                        "true" : "false",
                   tel.cal_busy ? "true" : "false",
                   tel.cal_ok ? "true" : "false",
                   stage, msg);
    }

    len = jadd(out, cap, len, "\"profiles\":[");
    for (int slot = 0; slot < DSPLUS_PROFILE_SLOTS; slot++)
        len = json_profile(out, cap, len, slot, &prof[slot]);

    /* Player switcher: which pad this document describes plus one compact
     * entry per pad. model/firmware are fixed firmware-facing strings, so no
     * escaping is needed. */
    len = jadd(out, cap, len, "],\"pad\":%d,\"pads\":[", view);

    for (int pad = 0; pad < DSPLUS_MAX_PADS; pad++) {
        len = jadd(out, cap, len,
                   "%s{\"pad\":%d,\"connected\":%s,\"model\":\"%s\","
                   "\"firmware\":\"%s\",\"active\":%d,\"frames\":%llu,"
                   "\"vpad_user\":%u,\"vpad_handle\":%d}",
                   pad ? "," : "", pad,
                   pad_tel[pad].connected ? "true" : "false",
                   pad_tel[pad].model, pad_tel[pad].firmware,
                   slots[pad], (unsigned long long)pad_tel[pad].frames,
                   (unsigned)pad_tel[pad].vpad_user,
                   (int)pad_tel[pad].vpad_handle);
    }

    len = jadd(out, cap, len,
               "],\"toasts_enabled\":%s,\"slot_haptic\":%s,"
               "\"test_lock\":%s,\"test_lock_rem_ms\":%u,"
               "\"platform\":\"%s\",\"vpad_mode\":\"%s\"}",
               toasts ? "true" : "false",
               slot_haptic ? "true" : "false",
               tel.test_lock ? "true" : "false",
               (unsigned)tel.test_lock_rem_ms,
               DSPLUS_PLATFORM_NAME, vpad_mode);

    return len;
}

/* ---- Fast live document -------------------------------------------------
 *
 * GET /api/live is polled every 30 ms, so it carries only what changes at the
 * hardware rate plus the circularity bins. Profiles, calibration detail and
 * the pads array stay in /api/state: `rev` moves whenever one of those has
 * changed, and the page pulls the full document then.
 */
static size_t build_live_json(char *out, size_t cap)
{
    dsplus_telemetry_t tel;
    uint16_t circ_ls[DSPLUS_CIRC_SECTORS];
    uint16_t circ_rs[DSPLUS_CIRC_SECTORS];
    bool circ_on;
    bool circ_out;
    uint32_t rev;
    int view;
    int active;

    dsplus_mutex_lock(&g_state.lock);
    view = g_state.view_pad;
    if (view < 0 || view >= DSPLUS_MAX_PADS)
        view = 0;
    tel = g_state.tel[view];
    active = g_state.pad_slots[view];
    memcpy(circ_ls, g_state.circ_ls[view], sizeof(circ_ls));
    memcpy(circ_rs, g_state.circ_rs[view], sizeof(circ_rs));
    circ_on = g_state.circ_on[view];
    circ_out = g_state.circ_out[view];
    rev = g_state.rev;
    dsplus_mutex_unlock(&g_state.lock);

    size_t len = 0;

    len = jadd(out, cap, len,
               "{\"rev\":%u,\"pad\":%d,\"connected\":%s,\"frames\":%llu,"
               "\"hz\":%u,\"active\":%d,\"mute\":%s,"
               "\"test_lock\":%s,\"test_lock_rem_ms\":%u,",
               (unsigned)rev, view, tel.connected ? "true" : "false",
               (unsigned long long)tel.frames, (unsigned)tel.poll_hz, active,
               tel.mute ? "true" : "false",
               tel.test_lock ? "true" : "false",
               (unsigned)tel.test_lock_rem_ms);

    len = jadd(out, cap, len, "\"battery\":{\"pct\":%u,\"state\":%u},",
               (unsigned)tel.battery_pct, (unsigned)tel.battery_state);

    len = jadd(out, cap, len,
               "\"raw\":{\"lx\":%u,\"ly\":%u,\"rx\":%u,\"ry\":%u,"
               "\"l2\":%u,\"r2\":%u},",
               (unsigned)tel.raw_lx, (unsigned)tel.raw_ly,
               (unsigned)tel.raw_rx, (unsigned)tel.raw_ry,
               (unsigned)tel.raw_l2, (unsigned)tel.raw_r2);

    len = jadd(out, cap, len,
               "\"out\":{\"lx\":%u,\"ly\":%u,\"rx\":%u,\"ry\":%u,"
               "\"l2\":%u,\"r2\":%u},",
               (unsigned)tel.out_lx, (unsigned)tel.out_ly,
               (unsigned)tel.out_rx, (unsigned)tel.out_ry,
               (unsigned)tel.out_l2, (unsigned)tel.out_r2);

    len = jadd(out, cap, len, "\"btns\":{\"raw\":%u,\"out\":%u},",
               (unsigned)tel.raw_buttons, (unsigned)tel.out_buttons);

    len = jadd(out, cap, len,
               "\"drift\":{\"ready\":%s,\"lx\":%d,\"ly\":%d,\"rx\":%d,\"ry\":%d},",
               tel.drift_ready ? "true" : "false",
               tel.drift_lx, tel.drift_ly, tel.drift_rx, tel.drift_ry);

    len = jadd(out, cap, len,
               "\"edge\":{\"lb\":%s,\"rb\":%s,\"fnl\":%s,\"fnr\":%s},",
               tel.edge_lb ? "true" : "false",
               tel.edge_rb ? "true" : "false",
               tel.edge_fn_l ? "true" : "false",
               tel.edge_fn_r ? "true" : "false");

    len = jadd(out, cap, len,
               "\"touch\":{\"count\":%u,\"x0\":%u,\"y0\":%u,\"x1\":%u,\"y1\":%u},",
               (unsigned)tel.touch_count,
               (unsigned)tel.touch_x[0], (unsigned)tel.touch_y[0],
               (unsigned)tel.touch_x[1], (unsigned)tel.touch_y[1]);

    len = jadd(out, cap, len,
               "\"imu\":{\"gx\":%.2f,\"gy\":%.2f,\"gz\":%.2f,"
               "\"ax\":%.2f,\"ay\":%.2f,\"az\":%.2f},",
               (double)tel.gyro[0], (double)tel.gyro[1], (double)tel.gyro[2],
               (double)tel.accel[0], (double)tel.accel[1], (double)tel.accel[2]);

    len = json_circ(out, cap, len, circ_on, circ_out, circ_ls, circ_rs);

    return jadd(out, cap, len, "}");
}

/* ---- Endpoint handlers -------------------------------------------------- */

static const char k_ok_true[] = "{\"ok\":true}";

static void handle_state(dsplus_sock_t fd)
{
    size_t len = build_state_json(g_json, sizeof(g_json));
    respond(fd, 200, "OK", "application/json", g_json, len);
}

static void handle_live(dsplus_sock_t fd)
{
    size_t len = build_live_json(g_json, sizeof(g_json));
    respond(fd, 200, "OK", "application/json", g_json, len);
}

/* ---- Profile export -----------------------------------------------------
 *
 * Renders one slot with the same formatter dsplus_profile_save() writes, so an
 * exported file can be imported straight back through /api/save. The body uses
 * g_json as scratch: the server is single threaded, and respond() has copied
 * it onto the socket before this returns. A missing ?slot= means the slot the
 * controller is running right now.
 */
static void handle_export(dsplus_sock_t fd, const char *query)
{
    dsplus_profile_t p;
    int slot;

    if (query_slot(query, &slot) != 0) {
        dsplus_mutex_lock(&g_state.lock);
        int view = g_state.view_pad;
        if (view < 0 || view >= DSPLUS_MAX_PADS)
            view = 0;
        slot = g_state.pad_slots[view];
        dsplus_mutex_unlock(&g_state.lock);
    }

    if (slot < 0 || slot >= DSPLUS_PROFILE_SLOTS)
        slot = 0;

    dsplus_mutex_lock(&g_state.lock);
    p = g_state.profiles[slot];
    dsplus_mutex_unlock(&g_state.lock);

    size_t len = dsplus_profile_format(slot, &p, g_json, sizeof(g_json));

    DSPLUS_LOG("webui export slot=%d bytes=%u", slot, (unsigned)len);

    respond(fd, 200, "OK", "text/plain; charset=utf-8", g_json, len);
}

/* ---- v1.8 Diagnostics (GET /api/diagnostics) ----------------------------
 *
 * Compact JSON diagnostic snapshot for GitHub firmware & bug reports: version,
 * platform, vpad mode, per-pad controller identity/polling/Test Lock state,
 * and the last ~20 log lines from the in-memory ring buffer. Read-only, never
 * touches USB, /dev/hid, or controller NVS.
 */
static void handle_diagnostics(dsplus_sock_t fd)
{
    dsplus_telemetry_t pad_tel[DSPLUS_MAX_PADS];
    int                slots[DSPLUS_MAX_PADS];
    char               vpad_mode[24];
    char               logs[DSPLUS_LOG_TAIL_MAX_LINES][DSPLUS_LOG_TAIL_LINE_CAP];
    char               esc[DSPLUS_LOG_TAIL_LINE_CAP * 2 + 4];
    int                connected_count = 0;

    dsplus_mutex_lock(&g_state.lock);
    memcpy(pad_tel, g_state.tel, sizeof(pad_tel));
    memcpy(slots, g_state.pad_slots, sizeof(slots));
    snprintf(vpad_mode, sizeof(vpad_mode), "%s",
             g_state.vpad_mode[0] ? g_state.vpad_mode : "ps5_hid");
    dsplus_mutex_unlock(&g_state.lock);

    for (int i = 0; i < DSPLUS_MAX_PADS; i++) {
        if (pad_tel[i].connected)
            connected_count++;
    }

    size_t nlogs = dsplus_log_tail(logs, DSPLUS_LOG_TAIL_MAX_LINES);
    size_t len = 0;

#ifdef _WIN32
    const char *plat = "pc";
#else
    const char *plat = "ps5";
#endif

    len = jadd(g_json, sizeof(g_json), len,
               "{\"version\":\"%s\",\"platform\":\"%s\",\"vpad_mode\":\"%s\","
               "\"connected_pads\":%d,\"pads\":[",
               DSPLUS_VERSION, plat, vpad_mode, connected_count);

    for (int i = 0; i < DSPLUS_MAX_PADS; i++) {
        char model_esc[64];
        char fw_esc[64];
        json_escape(model_esc, sizeof(model_esc), pad_tel[i].model);
        json_escape(fw_esc, sizeof(fw_esc), pad_tel[i].firmware);
        len = jadd(g_json, sizeof(g_json), len,
                   "%s{\"pad\":%d,\"connected\":%s,\"vid\":\"0x%04X\","
                   "\"pid\":\"0x%04X\",\"model\":\"%s\",\"firmware\":\"%s\","
                   "\"hz\":%u,\"test_lock\":%s,\"active_slot\":%d}",
                   i ? "," : "", i,
                   pad_tel[i].connected ? "true" : "false",
                   (unsigned)pad_tel[i].vid, (unsigned)pad_tel[i].pid,
                   model_esc, fw_esc, (unsigned)pad_tel[i].poll_hz,
                   pad_tel[i].test_lock ? "true" : "false", slots[i]);
    }

    len = jadd(g_json, sizeof(g_json), len, "],\"logs\":[");
    for (size_t i = 0; i < nlogs; i++) {
        json_escape(esc, sizeof(esc), logs[i]);
        len = jadd(g_json, sizeof(g_json), len, "%s\"%s\"", i ? "," : "", esc);
    }
    len = jadd(g_json, sizeof(g_json), len, "]}");

    respond(fd, 200, "OK", "application/json", g_json, len);
}

/* ---- v1.8 Shareable Profile JSON Export & Import ------------------------
 *
 * GET  /api/profile/export?slot=0..3  -> downloads a single slot as JSON
 * POST /api/profile/import?slot=0..3  -> strictly validates JSON, clamps, and
 *                                        saves into the target slot.
 *
 * Malformed syntax, wrong types, unknown enums, or out-of-range numbers fail
 * cleanly with 400 and never modify the stored slot. Never touches NVS/cal.
 */
static void handle_profile_export_json(dsplus_sock_t fd, const char *query)
{
    dsplus_profile_t p;
    int slot;
    char hdr[160];

    if (query_slot(query, &slot) != 0) {
        dsplus_mutex_lock(&g_state.lock);
        int view = g_state.view_pad;
        if (view < 0 || view >= DSPLUS_MAX_PADS)
            view = 0;
        slot = g_state.pad_slots[view];
        dsplus_mutex_unlock(&g_state.lock);
    }
    if (slot < 0 || slot >= DSPLUS_PROFILE_SLOTS)
        slot = 0;

    dsplus_mutex_lock(&g_state.lock);
    p = g_state.profiles[slot];
    dsplus_mutex_unlock(&g_state.lock);

    /* Reuse json_profile() (pass slot=0 to omit leading comma, then patch
     * the slot value or emit the wrapper cleanly). */
    char name_esc[DSPLUS_PROFILE_NAME_MAX * 2 + 4];
    json_escape(name_esc, sizeof(name_esc), p.name);

    size_t len = 0;
    len = jadd(g_json, sizeof(g_json), len,
               "{\"format\":\"dualsenseplus-profile\",\"version\":1,"
               "\"slot\":%d,\"name\":\"%s\",",
               slot, name_esc);
    len = json_stick(g_json, sizeof(g_json), len, "ls", &p.ls);
    len = json_stick(g_json, sizeof(g_json), len, "rs", &p.rs);
    len = jadd(g_json, sizeof(g_json), len,
               "\"l2\":{\"dz\":%d,\"hair\":%d,\"mode\":\"%s\",\"start\":%d,\"str\":%d},",
               p.l2.deadzone_pct, p.l2.hair_pct,
               dsplus_trig_mode_name(p.l2.mode), p.l2.start_zone, p.l2.strength);
    len = jadd(g_json, sizeof(g_json), len,
               "\"r2\":{\"dz\":%d,\"hair\":%d,\"mode\":\"%s\",\"start\":%d,\"str\":%d},",
               p.r2.deadzone_pct, p.r2.hair_pct,
               dsplus_trig_mode_name(p.r2.mode), p.r2.start_zone, p.r2.strength);
    len = jadd(g_json, sizeof(g_json), len,
               "\"led\":{\"r\":%u,\"g\":%u,\"b\":%u},\"remap\":[",
               (unsigned)p.led_r, (unsigned)p.led_g, (unsigned)p.led_b);
    for (int i = 0; i < DSPLUS_BTN_COUNT; i++)
        len = jadd(g_json, sizeof(g_json), len, "%d%s", (int)p.remap[i],
                   (i + 1 < DSPLUS_BTN_COUNT) ? "," : "");
    len = jadd(g_json, sizeof(g_json), len, "],\"remap2\":[");
    for (int i = 0; i < DSPLUS_BTN_COUNT; i++)
        len = jadd(g_json, sizeof(g_json), len, "%d%s", (int)p.remap2[i],
                   (i + 1 < DSPLUS_BTN_COUNT) ? "," : "");
    len = jadd(g_json, sizeof(g_json), len,
               "],\"turbo\":{\"mask\":%u,\"hz\":%d},"
               "\"toggle\":{\"mask\":%u},"
               "\"pass\":{\"touch\":%s,\"imu\":%s}}",
               (unsigned)p.turbo_mask, p.turbo_hz,
               (unsigned)p.toggle_mask,
               p.touch_passthrough ? "true" : "false",
               p.imu_passthrough ? "true" : "false");

    snprintf(hdr, sizeof(hdr),
             "Cache-Control: no-store\r\n"
             "Content-Disposition: attachment; filename=\"dualsenseplus-slot%d.json\"\r\n",
             slot + 1);

    DSPLUS_LOG("webui json export slot=%d bytes=%u", slot, (unsigned)len);
    respond_extra(fd, 200, "OK", "application/json", hdr, g_json, len);
}

typedef struct {
    const char *p;
    const char *end;
    char        err[128];
} json_cur_t;

static void jcur_err(json_cur_t *c, const char *fmt, ...)
{
    if (c->err[0] != '\0')
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(c->err, sizeof(c->err), fmt, ap);
    va_end(ap);
}

static void jcur_ws(json_cur_t *c)
{
    while (c->p < c->end &&
           (*c->p == ' ' || *c->p == '\t' || *c->p == '\r' || *c->p == '\n'))
        c->p++;
}

static bool jcur_expect(json_cur_t *c, char ch)
{
    jcur_ws(c);
    if (c->p >= c->end || *c->p != ch) {
        jcur_err(c, "expected '%c'", ch);
        return false;
    }
    c->p++;
    return true;
}

static bool jcur_string(json_cur_t *c, char *out, size_t cap)
{
    jcur_ws(c);
    if (c->p >= c->end || *c->p != '"') {
        jcur_err(c, "expected string");
        return false;
    }
    c->p++;
    size_t o = 0;
    while (c->p < c->end) {
        unsigned char ch = (unsigned char)*c->p++;
        if (ch == '"') {
            if (out && cap > 0)
                out[o] = '\0';
            return true;
        }
        if (ch < 0x20) {
            jcur_err(c, "unescaped control character in string");
            return false;
        }
        if (ch == '\\') {
            if (c->p >= c->end) {
                jcur_err(c, "unterminated escape in string");
                return false;
            }
            char esc = *c->p++;
            switch (esc) {
            case '"':  ch = '"';  break;
            case '\\': ch = '\\'; break;
            case '/':  ch = '/';  break;
            case 'b':  ch = '\b'; break;
            case 'f':  ch = '\f'; break;
            case 'n':  ch = '\n'; break;
            case 'r':  ch = '\r'; break;
            case 't':  ch = '\t'; break;
            case 'u':
                if (c->end - c->p < 4) {
                    jcur_err(c, "invalid unicode escape");
                    return false;
                }
                for (int i = 0; i < 4; i++) {
                    char h = c->p[i];
                    if (!((h >= '0' && h <= '9') || (h >= 'a' && h <= 'f') ||
                          (h >= 'A' && h <= 'F'))) {
                        jcur_err(c, "invalid unicode escape");
                        return false;
                    }
                }
                c->p += 4;
                ch = '?';
                break;
            default:
                jcur_err(c, "invalid escape sequence");
                return false;
            }
        }
        if (out && o + 1 < cap)
            out[o++] = (char)ch;
    }
    jcur_err(c, "unterminated string");
    return false;
}

static bool jcur_int(json_cur_t *c, long *val_out)
{
    jcur_ws(c);
    if (c->p >= c->end) {
        jcur_err(c, "expected integer");
        return false;
    }
    const char *start = c->p;
    bool neg = false;
    if (*c->p == '-') {
        neg = true;
        c->p++;
    }
    if (c->p >= c->end || *c->p < '0' || *c->p > '9') {
        jcur_err(c, "expected integer");
        return false;
    }
    if (*c->p == '0' && c->p + 1 < c->end && c->p[1] >= '0' && c->p[1] <= '9') {
        jcur_err(c, "invalid leading zero in number");
        return false;
    }
    long v = 0;
    while (c->p < c->end && *c->p >= '0' && *c->p <= '9') {
        int d = *c->p - '0';
        if (v > 10000000L) {
            jcur_err(c, "integer out of range");
            return false;
        }
        v = v * 10 + d;
        c->p++;
    }
    if (c->p < c->end && (*c->p == '.' || *c->p == 'e' || *c->p == 'E')) {
        jcur_err(c, "expected integer, got float");
        return false;
    }
    (void)start;
    *val_out = neg ? -v : v;
    return true;
}

static bool jcur_int_range(json_cur_t *c, const char *field,
                           long lo, long hi, int *out)
{
    long v = 0;
    if (!jcur_int(c, &v)) {
        if (c->err[0] == '\0')
            jcur_err(c, "%s must be an integer", field);
        return false;
    }
    if (v < lo || v > hi) {
        jcur_err(c, "%s=%ld out of range (%ld..%ld)", field, v, lo, hi);
        return false;
    }
    *out = (int)v;
    return true;
}

static bool jcur_bool(json_cur_t *c, bool *out)
{
    jcur_ws(c);
    if (c->end - c->p >= 4 && memcmp(c->p, "true", 4) == 0) {
        c->p += 4;
        *out = true;
        return true;
    }
    if (c->end - c->p >= 5 && memcmp(c->p, "false", 5) == 0) {
        c->p += 5;
        *out = false;
        return true;
    }
    jcur_err(c, "expected boolean");
    return false;
}

static bool jcur_skip(json_cur_t *c, int depth)
{
    if (depth > 8) {
        jcur_err(c, "JSON nesting too deep");
        return false;
    }
    jcur_ws(c);
    if (c->p >= c->end) {
        jcur_err(c, "unexpected end of JSON");
        return false;
    }
    char ch = *c->p;
    if (ch == '"')
        return jcur_string(c, NULL, 0);
    if (ch == '{') {
        c->p++;
        jcur_ws(c);
        if (c->p < c->end && *c->p == '}') {
            c->p++;
            return true;
        }
        for (;;) {
            if (!jcur_string(c, NULL, 0))
                return false;
            if (!jcur_expect(c, ':'))
                return false;
            if (!jcur_skip(c, depth + 1))
                return false;
            jcur_ws(c);
            if (c->p < c->end && *c->p == ',') {
                c->p++;
                continue;
            }
            return jcur_expect(c, '}');
        }
    }
    if (ch == '[') {
        c->p++;
        jcur_ws(c);
        if (c->p < c->end && *c->p == ']') {
            c->p++;
            return true;
        }
        for (;;) {
            if (!jcur_skip(c, depth + 1))
                return false;
            jcur_ws(c);
            if (c->p < c->end && *c->p == ',') {
                c->p++;
                continue;
            }
            return jcur_expect(c, ']');
        }
    }
    if (ch == 't' && c->end - c->p >= 4 && memcmp(c->p, "true", 4) == 0) {
        c->p += 4;
        return true;
    }
    if (ch == 'f' && c->end - c->p >= 5 && memcmp(c->p, "false", 5) == 0) {
        c->p += 5;
        return true;
    }
    if (ch == 'n' && c->end - c->p >= 4 && memcmp(c->p, "null", 4) == 0) {
        c->p += 4;
        return true;
    }
    if (ch == '-' || (ch >= '0' && ch <= '9')) {
        if (*c->p == '-')
            c->p++;
        if (c->p >= c->end || *c->p < '0' || *c->p > '9') {
            jcur_err(c, "invalid number");
            return false;
        }
        while (c->p < c->end && *c->p >= '0' && *c->p <= '9')
            c->p++;
        if (c->p < c->end && *c->p == '.') {
            c->p++;
            if (c->p >= c->end || *c->p < '0' || *c->p > '9') {
                jcur_err(c, "invalid fraction");
                return false;
            }
            while (c->p < c->end && *c->p >= '0' && *c->p <= '9')
                c->p++;
        }
        if (c->p < c->end && (*c->p == 'e' || *c->p == 'E')) {
            c->p++;
            if (c->p < c->end && (*c->p == '+' || *c->p == '-'))
                c->p++;
            if (c->p >= c->end || *c->p < '0' || *c->p > '9') {
                jcur_err(c, "invalid exponent");
                return false;
            }
            while (c->p < c->end && *c->p >= '0' && *c->p <= '9')
                c->p++;
        }
        return true;
    }
    jcur_err(c, "unexpected token");
    return false;
}

static bool parse_curve_enum(const char *s, dsplus_curve_t *out)
{
    for (int i = 0; i < DSPLUS_CURVE_COUNT; i++) {
        if (strcasecmp(s, dsplus_curve_name((dsplus_curve_t)i)) == 0) {
            *out = (dsplus_curve_t)i;
            return true;
        }
    }
    return false;
}

static bool parse_trig_enum(const char *s, dsplus_trig_mode_t *out)
{
    for (int i = 0; i < DSPLUS_TRIG_MODE_COUNT; i++) {
        if (strcasecmp(s, dsplus_trig_mode_name((dsplus_trig_mode_t)i)) == 0) {
            *out = (dsplus_trig_mode_t)i;
            return true;
        }
    }
    return false;
}

static bool parse_json_stick(json_cur_t *c, const char *prefix,
                             dsplus_stick_cfg_t *s)
{
    if (!jcur_expect(c, '{'))
        return false;
    jcur_ws(c);
    if (c->p < c->end && *c->p == '}') {
        c->p++;
        return true;
    }
    for (;;) {
        char k[32];
        if (!jcur_string(c, k, sizeof(k)))
            return false;
        if (!jcur_expect(c, ':'))
            return false;
        if (strcmp(k, "dz") == 0) {
            if (!jcur_int_range(c, prefix, 0, 40, &s->deadzone_pct))
                return false;
        } else if (strcmp(k, "outer") == 0) {
            if (!jcur_int_range(c, "outer", 0, 20, &s->outer_pct))
                return false;
        } else if (strcmp(k, "cx") == 0) {
            if (!jcur_int_range(c, "cx", -20, 20, &s->center_x))
                return false;
        } else if (strcmp(k, "cy") == 0) {
            if (!jcur_int_range(c, "cy", -20, 20, &s->center_y))
                return false;
        } else if (strcmp(k, "auto") == 0) {
            if (!jcur_bool(c, &s->auto_drift))
                return false;
        } else if (strcmp(k, "curve") == 0) {
            char val[24];
            if (!jcur_string(c, val, sizeof(val)))
                return false;
            if (!parse_curve_enum(val, &s->curve)) {
                jcur_err(c, "invalid %s.curve '%s'", prefix, val);
                return false;
            }
        } else if (strcmp(k, "adj") == 0) {
            if (!jcur_int_range(c, "adj", -5, 5, &s->curve_adj))
                return false;
        } else if (strcmp(k, "adz") == 0) {
            if (!jcur_int_range(c, "adz", 0, 30, &s->anti_dz))
                return false;
        } else if (strcmp(k, "inv") == 0) {
            if (!jcur_bool(c, &s->invert_y))
                return false;
        } else {
            if (!jcur_skip(c, 1))
                return false;
        }
        jcur_ws(c);
        if (c->p < c->end && *c->p == ',') {
            c->p++;
            continue;
        }
        return jcur_expect(c, '}');
    }
}

static bool parse_json_trigger(json_cur_t *c, const char *prefix,
                               dsplus_trigger_cfg_t *t)
{
    if (!jcur_expect(c, '{'))
        return false;
    jcur_ws(c);
    if (c->p < c->end && *c->p == '}') {
        c->p++;
        return true;
    }
    for (;;) {
        char k[32];
        if (!jcur_string(c, k, sizeof(k)))
            return false;
        if (!jcur_expect(c, ':'))
            return false;
        if (strcmp(k, "dz") == 0) {
            if (!jcur_int_range(c, "trigger.dz", 0, 50, &t->deadzone_pct))
                return false;
        } else if (strcmp(k, "hair") == 0) {
            if (!jcur_int_range(c, "trigger.hair", 5, 100, &t->hair_pct))
                return false;
        } else if (strcmp(k, "mode") == 0) {
            char val[24];
            if (!jcur_string(c, val, sizeof(val)))
                return false;
            if (!parse_trig_enum(val, &t->mode)) {
                jcur_err(c, "invalid %s.mode '%s'", prefix, val);
                return false;
            }
        } else if (strcmp(k, "start") == 0) {
            if (!jcur_int_range(c, "trigger.start", 0, 9, &t->start_zone))
                return false;
        } else if (strcmp(k, "str") == 0) {
            if (!jcur_int_range(c, "trigger.str", 1, 8, &t->strength))
                return false;
        } else {
            if (!jcur_skip(c, 1))
                return false;
        }
        jcur_ws(c);
        if (c->p < c->end && *c->p == ',') {
            c->p++;
            continue;
        }
        return jcur_expect(c, '}');
    }
}

static bool parse_json_remap(json_cur_t *c, const char *field, int8_t dst[DSPLUS_BTN_COUNT])
{
    if (!jcur_expect(c, '['))
        return false;
    for (int i = 0; i < DSPLUS_BTN_COUNT; i++) {
        int v = -1;
        if (!jcur_int_range(c, field, -1, DSPLUS_BTN_STANDARD_COUNT - 1, &v))
            return false;
        dst[i] = (int8_t)v;
        jcur_ws(c);
        if (i + 1 < DSPLUS_BTN_COUNT) {
            if (!jcur_expect(c, ',')) {
                jcur_err(c, "%s must have %d entries", field, DSPLUS_BTN_COUNT);
                return false;
            }
        }
    }
    if (!jcur_expect(c, ']')) {
        jcur_err(c, "%s must have %d entries", field, DSPLUS_BTN_COUNT);
        return false;
    }
    return true;
}

static bool parse_profile_json(const char *body, int blen,
                               dsplus_profile_t *p, char *err_out, size_t err_cap)
{
    json_cur_t c;
    memset(&c, 0, sizeof(c));
    c.p = body;
    c.end = body + blen;

    int fields_seen = 0;

    if (!jcur_expect(&c, '{'))
        goto fail;

    jcur_ws(&c);
    if (c.p < c.end && *c.p == '}') {
        jcur_err(&c, "empty profile JSON");
        goto fail;
    }

    for (;;) {
        char k[32];
        if (!jcur_string(&c, k, sizeof(k)))
            goto fail;
        if (!jcur_expect(&c, ':'))
            goto fail;

        if (strcmp(k, "name") == 0) {
            char name[DSPLUS_PROFILE_NAME_MAX];
            if (!jcur_string(&c, name, sizeof(name)))
                goto fail;
            for (size_t i = 0; name[i]; i++) {
                if ((unsigned char)name[i] < 0x20 || name[i] == 0x7F)
                    name[i] = ' ';
            }
            snprintf(p->name, sizeof(p->name), "%s", name);
            fields_seen++;
        } else if (strcmp(k, "ls") == 0) {
            if (!parse_json_stick(&c, "ls", &p->ls))
                goto fail;
            fields_seen++;
        } else if (strcmp(k, "rs") == 0) {
            if (!parse_json_stick(&c, "rs", &p->rs))
                goto fail;
            fields_seen++;
        } else if (strcmp(k, "l2") == 0) {
            if (!parse_json_trigger(&c, "l2", &p->l2))
                goto fail;
            fields_seen++;
        } else if (strcmp(k, "r2") == 0) {
            if (!parse_json_trigger(&c, "r2", &p->r2))
                goto fail;
            fields_seen++;
        } else if (strcmp(k, "led") == 0) {
            if (!jcur_expect(&c, '{'))
                goto fail;
            jcur_ws(&c);
            if (c.p < c.end && *c.p == '}') {
                c.p++;
            } else {
                for (;;) {
                    char lk[16];
                    if (!jcur_string(&c, lk, sizeof(lk)))
                        goto fail;
                    if (!jcur_expect(&c, ':'))
                        goto fail;
                    int v = 0;
                    if (strcmp(lk, "r") == 0) {
                        if (!jcur_int_range(&c, "led.r", 0, 255, &v)) goto fail;
                        p->led_r = (uint8_t)v;
                    } else if (strcmp(lk, "g") == 0) {
                        if (!jcur_int_range(&c, "led.g", 0, 255, &v)) goto fail;
                        p->led_g = (uint8_t)v;
                    } else if (strcmp(lk, "b") == 0) {
                        if (!jcur_int_range(&c, "led.b", 0, 255, &v)) goto fail;
                        p->led_b = (uint8_t)v;
                    } else {
                        if (!jcur_skip(&c, 1)) goto fail;
                    }
                    jcur_ws(&c);
                    if (c.p < c.end && *c.p == ',') { c.p++; continue; }
                    if (!jcur_expect(&c, '}')) goto fail;
                    break;
                }
            }
            fields_seen++;
        } else if (strcmp(k, "remap") == 0) {
            if (!parse_json_remap(&c, "remap", p->remap))
                goto fail;
            fields_seen++;
        } else if (strcmp(k, "remap2") == 0) {
            if (!parse_json_remap(&c, "remap2", p->remap2))
                goto fail;
            fields_seen++;
        } else if (strcmp(k, "turbo") == 0) {
            if (!jcur_expect(&c, '{'))
                goto fail;
            jcur_ws(&c);
            if (c.p < c.end && *c.p == '}') {
                c.p++;
            } else {
                for (;;) {
                    char tk[16];
                    if (!jcur_string(&c, tk, sizeof(tk)))
                        goto fail;
                    if (!jcur_expect(&c, ':'))
                        goto fail;
                    int v = 0;
                    if (strcmp(tk, "mask") == 0) {
                        if (!jcur_int_range(&c, "turbo.mask", 0, 0x3FFF, &v)) goto fail;
                        p->turbo_mask = (uint16_t)v;
                    } else if (strcmp(tk, "hz") == 0) {
                        if (!jcur_int_range(&c, "turbo.hz", 2, 25, &v)) goto fail;
                        p->turbo_hz = v;
                    } else {
                        if (!jcur_skip(&c, 1)) goto fail;
                    }
                    jcur_ws(&c);
                    if (c.p < c.end && *c.p == ',') { c.p++; continue; }
                    if (!jcur_expect(&c, '}')) goto fail;
                    break;
                }
            }
            fields_seen++;
        } else if (strcmp(k, "toggle") == 0) {
            if (!jcur_expect(&c, '{'))
                goto fail;
            jcur_ws(&c);
            if (c.p < c.end && *c.p == '}') {
                c.p++;
            } else {
                for (;;) {
                    char gk[16];
                    if (!jcur_string(&c, gk, sizeof(gk)))
                        goto fail;
                    if (!jcur_expect(&c, ':'))
                        goto fail;
                    int v = 0;
                    if (strcmp(gk, "mask") == 0) {
                        if (!jcur_int_range(&c, "toggle.mask", 0, 0x3FFF, &v)) goto fail;
                        p->toggle_mask = (uint16_t)v;
                    } else {
                        if (!jcur_skip(&c, 1)) goto fail;
                    }
                    jcur_ws(&c);
                    if (c.p < c.end && *c.p == ',') { c.p++; continue; }
                    if (!jcur_expect(&c, '}')) goto fail;
                    break;
                }
            }
            fields_seen++;
        } else if (strcmp(k, "pass") == 0) {
            if (!jcur_expect(&c, '{'))
                goto fail;
            jcur_ws(&c);
            if (c.p < c.end && *c.p == '}') {
                c.p++;
            } else {
                for (;;) {
                    char pk[16];
                    if (!jcur_string(&c, pk, sizeof(pk)))
                        goto fail;
                    if (!jcur_expect(&c, ':'))
                        goto fail;
                    if (strcmp(pk, "touch") == 0) {
                        if (!jcur_bool(&c, &p->touch_passthrough)) goto fail;
                    } else if (strcmp(pk, "imu") == 0) {
                        if (!jcur_bool(&c, &p->imu_passthrough)) goto fail;
                    } else {
                        if (!jcur_skip(&c, 1)) goto fail;
                    }
                    jcur_ws(&c);
                    if (c.p < c.end && *c.p == ',') { c.p++; continue; }
                    if (!jcur_expect(&c, '}')) goto fail;
                    break;
                }
            }
            fields_seen++;
        } else {
            if (!jcur_skip(&c, 1))
                goto fail;
        }

        jcur_ws(&c);
        if (c.p < c.end && *c.p == ',') {
            c.p++;
            continue;
        }
        if (!jcur_expect(&c, '}'))
            goto fail;
        break;
    }

    jcur_ws(&c);
    if (c.p != c.end) {
        jcur_err(&c, "trailing characters after JSON object");
        goto fail;
    }
    if (fields_seen == 0) {
        jcur_err(&c, "no profile fields found in JSON");
        goto fail;
    }
    return true;

fail:
    snprintf(err_out, err_cap, "%s", c.err[0] ? c.err : "invalid JSON");
    return false;
}

static void handle_profile_import_json(dsplus_sock_t fd, int blen,
                                       const char *query,
                                       const dsplus_req_ctx_t *ctx)
{
    int slot;
    char err[128];
    char err_esc[260];
    char name_esc[DSPLUS_PROFILE_NAME_MAX * 2 + 4];
    dsplus_profile_t p;

    if (query_slot(query, &slot) != 0) {
        dsplus_mutex_lock(&g_state.lock);
        int view = g_state.view_pad;
        if (view < 0 || view >= DSPLUS_MAX_PADS)
            view = 0;
        slot = g_state.pad_slots[view];
        dsplus_mutex_unlock(&g_state.lock);
    }
    if (slot < 0 || slot >= DSPLUS_PROFILE_SLOTS) {
        log_400(ctx, "slot must be 0..3");
        respond_json(fd, 400, "Bad Request", "{\"ok\":false,\"error\":\"slot must be 0..3\"}");
        return;
    }

    if (blen <= 0) {
        log_400(ctx, "empty JSON body");
        respond_json(fd, 400, "Bad Request", "{\"ok\":false,\"error\":\"empty JSON body\"}");
        return;
    }

    /* Start from built-in defaults for this slot so omitted optional keys
     * always remain valid, and never mutate live state until validation
     * and disk persistence succeed. */
    dsplus_profile_defaults(slot, &p);

    if (!parse_profile_json(g_body, blen, &p, err, sizeof(err))) {
        log_400(ctx, err);
        json_escape(err_esc, sizeof(err_esc), err);
        snprintf(g_json, sizeof(g_json), "{\"ok\":false,\"error\":\"%s\"}", err_esc);
        respond_json(fd, 400, "Bad Request", g_json);
        return;
    }

    if (dsplus_profile_save(slot, &p) != 0) {
        respond_json(fd, 500, "Internal Server Error",
                     "{\"ok\":false,\"error\":\"cannot write profile file\"}");
        return;
    }

    /* Reload through dsplus_profile_load() for defense-in-depth clamping. */
    dsplus_profile_load(slot, &p);

    dsplus_mutex_lock(&g_state.lock);
    g_state.profiles[slot] = p;
    for (int pad = 0; pad < DSPLUS_MAX_PADS; pad++) {
        if (g_state.pad_slots[pad] == slot)
            g_state.pending_apply_mask |= (1u << pad);
    }
    g_state.rev++;
    dsplus_mutex_unlock(&g_state.lock);

    DSPLUS_LOG("webui json import slot=%d name=%s", slot, p.name);

    json_escape(name_esc, sizeof(name_esc), p.name);
    snprintf(g_json, sizeof(g_json), "{\"ok\":true,\"slot\":%d,\"name\":\"%s\"}",
             slot, name_esc);
    respond_json(fd, 200, "OK", g_json);
}

/* ---- v1.6 settings persistence (slot_haptic in settings.cfg) ------------ */

#define HAPTIC_SETTINGS_KEY "slot_haptic"

static void settings_file_path(char *out, size_t cap)
{
#ifdef _WIN32
    dsplus_data_path(out, cap, "settings.cfg");
#else
    snprintf(out, cap, "%s", DSPLUS_SETTINGS_PATH);
#endif
}

static bool haptic_settings_load(void)
{
    char buf[512];
    char spath[320];
    settings_file_path(spath, sizeof(spath));
    int fd = open(spath, O_RDONLY);
    if (fd < 0)
        return true;

    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return true;
    buf[n] = '\0';

    const size_t klen = sizeof(HAPTIC_SETTINGS_KEY) - 1;
    char *p = buf;
    while (*p) {
        char *eol = p;
        while (*eol && *eol != '\r' && *eol != '\n')
            eol++;
        size_t len = (size_t)(eol - p);

        if (len > klen && strncasecmp(p, HAPTIC_SETTINGS_KEY, klen) == 0 &&
            p[klen] == '=') {
            const char *v = p + klen + 1;
            size_t vlen = len - klen - 1;
            while (vlen > 0 && (*v == ' ' || *v == '\t')) { v++; vlen--; }
            while (vlen > 0 && (v[vlen - 1] == ' ' || v[vlen - 1] == '\t')) vlen--;
            if (vlen == 1 && v[0] == '0')
                return false;
            if (vlen == 5 && strncasecmp(v, "false", 5) == 0)
                return false;
            if (vlen == 3 && strncasecmp(v, "off", 3) == 0)
                return false;
            return true;
        }

        if (*eol == '\0')
            break;
        p = (*eol == '\r' && eol[1] == '\n') ? eol + 2 : eol + 1;
    }

    return true;
}

static void haptic_settings_save(bool on)
{
    char in[1024];
    char out[1024];
    char line[32];
    size_t olen = 0;
    const size_t klen = sizeof(HAPTIC_SETTINGS_KEY) - 1;
    ssize_t n = -1;
    char spath[320];

    settings_file_path(spath, sizeof(spath));
    int fd = open(spath, O_RDONLY);
    if (fd >= 0) {
        n = read(fd, in, sizeof(in) - 1);
        close(fd);
    }

    if (n > 0) {
        in[n] = '\0';
        char *p = in;
        while (*p) {
            char *eol = p;
            while (*eol && *eol != '\r' && *eol != '\n')
                eol++;
            size_t len = (size_t)(eol - p);

            if (len > 0 &&
                !(len > klen &&
                  strncasecmp(p, HAPTIC_SETTINGS_KEY, klen) == 0 &&
                  p[klen] == '=')) {
                if (olen + len + 1 < sizeof(out)) {
                    memcpy(out + olen, p, len);
                    olen += len;
                    out[olen++] = '\n';
                }
            }

            if (*eol == '\0')
                break;
            p = (*eol == '\r' && eol[1] == '\n') ? eol + 2 : eol + 1;
        }
    }

    int ll = snprintf(line, sizeof(line), HAPTIC_SETTINGS_KEY "=%d\n", on ? 1 : 0);
    if (ll > 0 && olen + (size_t)ll < sizeof(out)) {
        memcpy(out + olen, line, (size_t)ll);
        olen += (size_t)ll;
    }

    fd = open(spath, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0)
        return;

    ssize_t ignored = write(fd, out, olen);
    (void)ignored;
    close(fd);
}

/* ---- v1.6 All-4-Slots bundle export/import ------------------------------ */

static void handle_bundle_get(dsplus_sock_t fd)
{
    dsplus_profile_t prof[DSPLUS_PROFILE_SLOTS];
    size_t len = 0;

    dsplus_mutex_lock(&g_state.lock);
    memcpy(prof, g_state.profiles, sizeof(prof));
    dsplus_mutex_unlock(&g_state.lock);

    len = jadd(g_json, sizeof(g_json), len,
               "# DualSensePlus+ 4-slot bundle\n");
    for (int s = 0; s < DSPLUS_PROFILE_SLOTS; s++) {
        len = jadd(g_json, sizeof(g_json), len, "\n[slot %d]\n", s);
        if (len < sizeof(g_json) - 1) {
            size_t n = dsplus_profile_format(s, &prof[s], g_json + len,
                                             sizeof(g_json) - len);
            len += n;
        }
    }

    DSPLUS_LOG("webui bundle export bytes=%u", (unsigned)len);

    respond_extra(fd, 200, "OK", "text/plain; charset=utf-8",
                  "Cache-Control: no-store\r\n"
                  "Content-Disposition: attachment; "
                  "filename=\"dualsenseplus-all-slots.cfg\"\r\n",
                  g_json, len);
}

static int parse_bundle_header(const char *line, size_t len)
{
    while (len > 0 && (*line == ' ' || *line == '\t')) { line++; len--; }
    while (len > 0 && (line[len - 1] == ' ' || line[len - 1] == '\t' ||
                       line[len - 1] == '\r'))
        len--;
    if (len < 8 || line[0] != '[' || line[len - 1] != ']')
        return -1;
    line++;
    len -= 2;
    while (len > 0 && (*line == ' ' || *line == '\t')) { line++; len--; }
    if (len < 5 || strncasecmp(line, "slot", 4) != 0)
        return -1;
    line += 4;
    len -= 4;
    while (len > 0 && (*line == ' ' || *line == '\t')) { line++; len--; }
    if (len != 1 || line[0] < '0' || line[0] > '3')
        return -1;
    return line[0] - '0';
}

static void handle_bundle_post(dsplus_sock_t fd, int blen, const dsplus_req_ctx_t *ctx)
{
    const char *p = g_body;
    const char *end = g_body + blen;
    const char *sec_start = NULL;
    int cur_slot = -1;
    int count = 0;

    while (p <= end) {
        const char *eol = p;
        while (eol < end && *eol != '\n')
            eol++;

        int next_slot = (p < end) ? parse_bundle_header(p, (size_t)(eol - p)) : -2;

        if (next_slot >= 0 || p >= end) {
            if (cur_slot >= 0 && cur_slot < DSPLUS_PROFILE_SLOTS &&
                sec_start && p > sec_start) {
                dsplus_profile_t prof;

                dsplus_mutex_lock(&g_state.lock);
                prof = g_state.profiles[cur_slot];
                dsplus_mutex_unlock(&g_state.lock);

                if (dsplus_profile_apply_text(&prof, sec_start,
                                              (size_t)(p - sec_start)) == 0) {
                    if (dsplus_profile_save(cur_slot, &prof) == 0) {
                        dsplus_mutex_lock(&g_state.lock);
                        g_state.profiles[cur_slot] = prof;
                        for (int pad = 0; pad < DSPLUS_MAX_PADS; pad++) {
                            if (g_state.pad_slots[pad] == cur_slot)
                                g_state.pending_apply_mask |= (1u << pad);
                        }
                        dsplus_mutex_unlock(&g_state.lock);
                        count++;
                    }
                }
            }

            if (p >= end)
                break;

            cur_slot = next_slot;
            sec_start = (eol < end) ? (eol + 1) : end;
        }

        if (eol >= end)
            p = end;
        else
            p = eol + 1;
    }

    if (count == 0) {
        log_400(ctx, "no valid [slot 0..3] sections");
        respond_text(fd, 400, "Bad Request",
                     "no valid [slot 0..3] sections found\n");
        return;
    }

    dsplus_webui_bump_rev();
    DSPLUS_LOG("webui bundle import slots=%d", count);

    snprintf(g_json, sizeof(g_json), "{\"ok\":true,\"count\":%d}", count);
    respond_json(fd, 200, "OK", g_json);
}

static void handle_haptic(dsplus_sock_t fd, int blen, const dsplus_req_ctx_t *ctx)
{
    char text[16];
    bool on;

    if (body_value(g_body, blen, "enabled", text, sizeof(text)) == 0) {
        if (strcmp(text, "0") != 0 && strcmp(text, "1") != 0) {
            log_400(ctx, "enabled must be 0 or 1");
            respond_text(fd, 400, "Bad Request", "enabled must be 0 or 1\n");
            return;
        }
        on = (text[0] == '1');
        dsplus_mutex_lock(&g_state.lock);
        g_state.slot_haptic = on;
        g_state.rev++;
        dsplus_mutex_unlock(&g_state.lock);
        haptic_settings_save(on);
    } else {
        dsplus_mutex_lock(&g_state.lock);
        on = g_state.slot_haptic;
        dsplus_mutex_unlock(&g_state.lock);
    }

    snprintf(g_json, sizeof(g_json), "{\"ok\":true,\"enabled\":%s}",
             on ? "true" : "false");
    respond_json(fd, 200, "OK", g_json);
}

static void handle_testlock(dsplus_sock_t fd, int blen,
                            const dsplus_req_ctx_t *ctx)
{
    char text[16];
    bool on;
    int view;

    if (body_value(g_body, blen, "on", text, sizeof(text)) != 0 ||
        (strcmp(text, "0") != 0 && strcmp(text, "1") != 0)) {
        log_400(ctx, "on must be 0 or 1");
        respond_text(fd, 400, "Bad Request", "on must be 0 or 1\n");
        return;
    }

    on = (text[0] == '1');

    dsplus_mutex_lock(&g_state.lock);
    view = g_state.view_pad;
    if (view < 0 || view >= DSPLUS_MAX_PADS)
        view = 0;
    g_state.pending_testlock[view] = true;
    g_state.pending_testlock_val[view] = on;
    g_state.tel[view].test_lock = on;
    g_state.tel[view].test_lock_rem_ms = on ? DSPLUS_TEST_LOCK_IDLE_MS : 0;
    g_state.rev++;
    dsplus_mutex_unlock(&g_state.lock);

    DSPLUS_LOG("webui testlock pad=%d on=%d", view, on ? 1 : 0);

    snprintf(g_json, sizeof(g_json), "{\"ok\":true,\"test_lock\":%s}",
             on ? "true" : "false");
    respond_json(fd, 200, "OK", g_json);
}

static void handle_select(dsplus_sock_t fd, int blen, const char *query,
                          const dsplus_req_ctx_t *ctx)
{
    int slot;
    int view;

    if (body_slot(g_body, blen, query, &slot) != 0) {
        log_400(ctx, "slot must be 0..3");
        respond_text(fd, 400, "Bad Request", "slot must be 0..3\n");
        return;
    }

    dsplus_mutex_lock(&g_state.lock);
    view = g_state.view_pad;
    if (view < 0 || view >= DSPLUS_MAX_PADS)
        view = 0;
    g_state.pending_select[view] = slot;
    g_state.pad_slots[view] = slot;
    if (view == 0)
        g_state.active_slot = slot;
    g_state.rev++;
    dsplus_mutex_unlock(&g_state.lock);

    /* Persist first: if /data refuses the write the switch still happens in
     * memory and the UI reports success on the live state, which is what the
     * user sees; the file is only the carry-over between launches. Player 2
     * never rewrites it, so the next launch still comes up as player 1. */
    if (view == 0)
        dsplus_profile_active_save(slot);

    respond_json(fd, 200, "OK", k_ok_true);
}

/* POST /api/pad: pick which controller the page is looking at. Purely a view
 * switch - no transform, controller or file is touched. */
static void handle_pad(dsplus_sock_t fd, int blen, const dsplus_req_ctx_t *ctx)
{
    char text[16];

    if (body_value(g_body, blen, "pad", text, sizeof(text)) != 0) {
        log_400(ctx, "pad must be 0 or 1");
        respond_text(fd, 400, "Bad Request", "pad must be 0 or 1\n");
        return;
    }

    char *end = NULL;
    long pad = strtol(text, &end, 10);

    if (end == text || *end != '\0' || pad < 0 || pad >= DSPLUS_MAX_PADS) {
        log_400(ctx, "pad out of range");
        respond_text(fd, 400, "Bad Request", "pad must be 0 or 1\n");
        return;
    }

    dsplus_mutex_lock(&g_state.lock);
    g_state.view_pad = (int)pad;
    g_state.rev++;
    dsplus_mutex_unlock(&g_state.lock);

    respond_json(fd, 200, "OK", k_ok_true);
}

/* POST /api/rebind: re-attach a virtual pad to whatever user SceUserService
 * names right now, without restarting the payload. Optional pad=0|1; absent
 * means the pad the page is looking at.
 *
 * This thread never touches /dev/hid: it only sets a bit and answers, and the
 * input loop does the destroy/resolve/create in dsplus_webui_take_rebind_mask()
 * at a safe point between two transform passes. */
static void handle_rebind(dsplus_sock_t fd, int blen, const dsplus_req_ctx_t *ctx)
{
    char text[16];
    int pad;
    bool busy;

    dsplus_mutex_lock(&g_state.lock);

    pad = g_state.view_pad;
    if (pad < 0 || pad >= DSPLUS_MAX_PADS)
        pad = 0;

    if (body_value(g_body, blen, "pad", text, sizeof(text)) == 0) {
        char *end = NULL;
        long v = strtol(text, &end, 10);

        if (end == text || *end != '\0' || v < 0 || v >= DSPLUS_MAX_PADS) {
            dsplus_mutex_unlock(&g_state.lock);
            log_400(ctx, "pad out of range");
            respond_text(fd, 400, "Bad Request", "pad must be 0 or 1\n");
            return;
        }
        pad = (int)v;
    }

    /* A pending bit already means the input loop has not reached this pad
     * yet, so a second click is coalesced instead of stacking two rebinds. */
    busy = (g_state.pending_rebind_mask & (1u << pad)) != 0;
    if (!busy) {
        g_state.pending_rebind_mask |= (1u << pad);
        g_state.rev++;
    }

    dsplus_mutex_unlock(&g_state.lock);

    DSPLUS_LOG("webui rebind pad=%d%s", pad, busy ? " (already queued)" : "");

    respond_json(fd, 200, "OK", k_ok_true);
}

/* ---- v1.4 live output: rumble + preview ---------------------------------
 *
 * Both handlers only fill a per-pad queue slot. The input loop owns /dev/hid,
 * pops the slot between two transform passes and writes Output Report 0x02
 * itself, so an HTTP request can never race the USB frame. Neither handler
 * touches a .cfg file or the running profile: a preview is a look, not a save,
 * and a rumble pulse stops on its own.
 */

/* Parse one 0..255 motor level. Returns 0 on success. */
static int parse_motor(const char *val, uint8_t *out)
{
    char *end = NULL;
    long v;

    if (!val || !*val)
        return -1;

    v = strtol(val, &end, 10);
    if (end == val || *end != '\0' || v < 0 || v > 255)
        return -1;

    *out = (uint8_t)v;
    return 0;
}

/* POST /api/rumble: left=0..255, right=0..255, ms=100..1500 (default 500).
 * Optional pad=0|1; absent means the pad the page is viewing. */
static void handle_rumble(dsplus_sock_t fd, int blen, const dsplus_req_ctx_t *ctx)
{
    char text[16];
    uint8_t left = 0, right = 0;
    int ms = 500;
    int pad;

    if (body_value(g_body, blen, "left", text, sizeof(text)) != 0 ||
        parse_motor(text, &left) != 0) {
        log_400(ctx, "left must be 0..255");
        respond_text(fd, 400, "Bad Request", "left must be 0..255\n");
        return;
    }

    if (body_value(g_body, blen, "right", text, sizeof(text)) != 0 ||
        parse_motor(text, &right) != 0) {
        log_400(ctx, "right must be 0..255");
        respond_text(fd, 400, "Bad Request", "right must be 0..255\n");
        return;
    }

    if (body_value(g_body, blen, "ms", text, sizeof(text)) == 0) {
        char *end = NULL;
        long v = strtol(text, &end, 10);

        if (end == text || *end != '\0' || v < 100 || v > 1500) {
            log_400(ctx, "ms must be 100..1500");
            respond_text(fd, 400, "Bad Request", "ms must be 100..1500\n");
            return;
        }
        ms = (int)v;
    }

    dsplus_mutex_lock(&g_state.lock);

    pad = g_state.view_pad;
    if (pad < 0 || pad >= DSPLUS_MAX_PADS)
        pad = 0;

    if (body_value(g_body, blen, "pad", text, sizeof(text)) == 0) {
        char *end = NULL;
        long v = strtol(text, &end, 10);

        if (end == text || *end != '\0' || v < 0 || v >= DSPLUS_MAX_PADS) {
            dsplus_mutex_unlock(&g_state.lock);
            log_400(ctx, "pad out of range");
            respond_text(fd, 400, "Bad Request", "pad must be 0 or 1\n");
            return;
        }
        pad = (int)v;
    }

    g_state.pending_rumble[pad] = true;
    g_state.rumble_left[pad] = left;
    g_state.rumble_right[pad] = right;
    g_state.rumble_ms[pad] = (uint16_t)ms;

    dsplus_mutex_unlock(&g_state.lock);

    DSPLUS_LOG("webui rumble pad=%d L=%u R=%u ms=%d", pad,
               (unsigned)left, (unsigned)right, ms);

    snprintf(g_json, sizeof(g_json),
             "{\"ok\":true,\"pad\":%d,\"left\":%u,\"right\":%u,\"ms\":%d}",
             pad, (unsigned)left, (unsigned)right, ms);

    respond_json(fd, 200, "OK", g_json);
}

/* Trigger effect from a form value: the UI sends the mode name, and a bare
 * number is accepted too so a hand-written probe still works. */
static int parse_trig_mode(const char *val, dsplus_trig_mode_t *out)
{
    static const char *const names[] = {
        "OFF", "HAIR_WALL", "CLICK_STOP", "RIGID"
    };

    if (!val || !*val)
        return -1;

    for (int i = 0; i < 4; i++) {
        if (strcasecmp(val, names[i]) == 0) {
            *out = (dsplus_trig_mode_t)i;
            return 0;
        }
    }

    if (*val >= '0' && *val <= '9') {
        char *end = NULL;
        long v = strtol(val, &end, 10);

        if (end != val && *end == '\0' && v >= 0 && v <= 3) {
            *out = (dsplus_trig_mode_t)v;
            return 0;
        }
    }

    return -1;
}

/* One trigger field group: mode/start/strength for l2 or r2. Values left out
 * of the body keep what the profile already has, so a lightbar-only preview is
 * legal. Returns 0 on success. */
static int parse_trig_group(const char *body, int blen, const char *prefix,
                            dsplus_trigger_cfg_t *cfg)
{
    char key[16];
    char text[16];

    snprintf(key, sizeof(key), "%s_mode", prefix);
    if (body_value(body, blen, key, text, sizeof(text)) == 0 &&
        parse_trig_mode(text, &cfg->mode) != 0)
        return -1;

    snprintf(key, sizeof(key), "%s_start", prefix);
    if (body_value(body, blen, key, text, sizeof(text)) == 0) {
        char *end = NULL;
        long v = strtol(text, &end, 10);

        if (end == text || *end != '\0' || v < 0 || v > 9)
            return -1;
        cfg->start_zone = (uint8_t)v;
    }

    snprintf(key, sizeof(key), "%s_strength", prefix);
    if (body_value(body, blen, key, text, sizeof(text)) == 0) {
        char *end = NULL;
        long v = strtol(text, &end, 10);

        if (end == text || *end != '\0' || v < 0 || v > 8)
            return -1;
        cfg->strength = (uint8_t)v;
    }

    return 0;
}

/* Parse one 0..255 colour channel. */
static int parse_channel(const char *val, uint8_t *out)
{
    return parse_motor(val, out);
}

/* POST /api/preview: apply the lightbar colour and both trigger effects the
 * page is showing to the viewed pad, in RAM only. Anything omitted keeps the
 * profile's value, so the Triggers tab can change one trigger without having to
 * echo the whole profile back. */
static void handle_preview(dsplus_sock_t fd, int blen, const dsplus_req_ctx_t *ctx)
{
    char text[16];
    dsplus_preview_t pv;
    const dsplus_profile_t *base;
    int pad;
    int slot;

    dsplus_mutex_lock(&g_state.lock);

    pad = g_state.view_pad;
    if (pad < 0 || pad >= DSPLUS_MAX_PADS)
        pad = 0;

    if (body_value(g_body, blen, "pad", text, sizeof(text)) == 0) {
        char *end = NULL;
        long v = strtol(text, &end, 10);

        if (end == text || *end != '\0' || v < 0 || v >= DSPLUS_MAX_PADS) {
            dsplus_mutex_unlock(&g_state.lock);
            log_400(ctx, "pad out of range");
            respond_text(fd, 400, "Bad Request", "pad must be 0 or 1\n");
            return;
        }
        pad = (int)v;
    }

    /* Start from the slot this pad is running, so omitted fields mean
     * "unchanged" instead of "zero". */
    slot = g_state.pad_slots[pad];
    if (slot < 0 || slot >= DSPLUS_PROFILE_SLOTS)
        slot = 0;

    base = &g_state.profiles[slot];
    pv.l2 = base->l2;
    pv.r2 = base->r2;
    pv.r = base->led_r;
    pv.g = base->led_g;
    pv.b = base->led_b;

    dsplus_mutex_unlock(&g_state.lock);

    if (body_value(g_body, blen, "r", text, sizeof(text)) == 0 &&
        parse_channel(text, &pv.r) != 0) {
        log_400(ctx, "r must be 0..255");
        respond_text(fd, 400, "Bad Request", "r must be 0..255\n");
        return;
    }

    if (body_value(g_body, blen, "g", text, sizeof(text)) == 0 &&
        parse_channel(text, &pv.g) != 0) {
        log_400(ctx, "g must be 0..255");
        respond_text(fd, 400, "Bad Request", "g must be 0..255\n");
        return;
    }

    if (body_value(g_body, blen, "b", text, sizeof(text)) == 0 &&
        parse_channel(text, &pv.b) != 0) {
        log_400(ctx, "b must be 0..255");
        respond_text(fd, 400, "Bad Request", "b must be 0..255\n");
        return;
    }

    if (parse_trig_group(g_body, blen, "l2", &pv.l2) != 0) {
        log_400(ctx, "bad l2 effect");
        respond_text(fd, 400, "Bad Request",
                     "l2 mode/start/strength invalid\n");
        return;
    }

    if (parse_trig_group(g_body, blen, "r2", &pv.r2) != 0) {
        log_400(ctx, "bad r2 effect");
        respond_text(fd, 400, "Bad Request",
                     "r2 mode/start/strength invalid\n");
        return;
    }

    dsplus_mutex_lock(&g_state.lock);
    g_state.preview[pad] = pv;
    g_state.pending_preview[pad] = true;
    dsplus_mutex_unlock(&g_state.lock);

    DSPLUS_LOG("webui preview pad=%d rgb=%u/%u/%u l2=%d r2=%d", pad,
               (unsigned)pv.r, (unsigned)pv.g, (unsigned)pv.b,
               (int)pv.l2.mode, (int)pv.r2.mode);

    snprintf(g_json, sizeof(g_json),
             "{\"ok\":true,\"pad\":%d,\"rgb\":[%u,%u,%u],"
             "\"l2\":\"%s\",\"r2\":\"%s\"}",
             pad, (unsigned)pv.r, (unsigned)pv.g, (unsigned)pv.b,
             dsplus_trig_mode_name(pv.l2.mode),
             dsplus_trig_mode_name(pv.r2.mode));

    respond_json(fd, 200, "OK", g_json);
}

/* POST /api/toasts: the one global UI preference plus a plumbing test.
 *
 *   enabled=0|1   apply and persist the TV toast switch
 *   test=1        fire one toast now, regardless of the switch
 *
 * Both may travel in one body, and an empty body simply reports the current
 * state, so probing the endpoint is always safe. The test bypasses the switch
 * because its whole purpose is proving that the notification path works; a
 * silently dropped test would prove nothing.
 */
static void handle_toasts(dsplus_sock_t fd, int blen, const dsplus_req_ctx_t *ctx)
{
    char text[16];

    if (body_value(g_body, blen, "enabled", text, sizeof(text)) == 0) {
        if (strcmp(text, "0") != 0 && strcmp(text, "1") != 0) {
            log_400(ctx, "enabled must be 0 or 1");
            respond_text(fd, 400, "Bad Request", "enabled must be 0 or 1\n");
            return;
        }

        dsplus_notify_set_enabled(text[0] == '1');
        dsplus_webui_bump_rev();
    }

    if (body_value(g_body, blen, "test", text, sizeof(text)) == 0 &&
        strcmp(text, "1") == 0)
        dsplus_notify_test();

    snprintf(g_json, sizeof(g_json), "{\"ok\":true,\"enabled\":%s}",
             dsplus_notify_is_enabled() ? "true" : "false");

    respond_json(fd, 200, "OK", g_json);
}

static void handle_save(dsplus_sock_t fd, int blen, const char *query,
                        const dsplus_req_ctx_t *ctx)
{
    int slot;

    if (body_slot(g_body, blen, query, &slot) != 0) {
        log_400(ctx, "slot must be 0..3");
        respond_text(fd, 400, "Bad Request", "slot must be 0..3\n");
        return;
    }

    dsplus_profile_t p;

    dsplus_mutex_lock(&g_state.lock);
    p = g_state.profiles[slot];
    dsplus_mutex_unlock(&g_state.lock);

    if (dsplus_profile_apply_text(&p, g_body, (size_t)blen) != 0) {
        log_400(ctx, "empty body");
        respond_text(fd, 400, "Bad Request", "empty body\n");
        return;
    }

    if (dsplus_profile_save(slot, &p) != 0) {
        respond_text(fd, 500, "Internal Server Error",
                     "cannot write profile file\n");
        return;
    }

    dsplus_mutex_lock(&g_state.lock);
    g_state.profiles[slot] = p;
    /* Every pad running this slot picks the new profile up on its next sync. */
    for (int pad = 0; pad < DSPLUS_MAX_PADS; pad++) {
        if (g_state.pad_slots[pad] == slot)
            g_state.pending_apply_mask |= (1u << pad);
    }
    g_state.rev++;
    dsplus_mutex_unlock(&g_state.lock);

    DSPLUS_LOG("webui save slot=%d bytes=%d cross->%d circle->%d",
               slot, blen, (int)p.remap[DSPLUS_BTN_CROSS],
               (int)p.remap[DSPLUS_BTN_CIRCLE]);

    respond_json(fd, 200, "OK", k_ok_true);
}

/* POST /api/circ: configure the hardware-rate circularity sweep.
 *
 *   op=start|stop|clear|source
 *   src=raw|out      required with op=source
 *
 * It always acts on the pad the page is looking at. clear wipes both buffers;
 * a source change also wipes them, because a sweep taken from two different
 * signals is not a measurement. Buffers are per pad, so switching P1/P2 never
 * mixes two controllers. This is UI state only: no controller transaction.
 */
static void handle_circ(dsplus_sock_t fd, int blen, const dsplus_req_ctx_t *ctx)
{
    char op[16];
    char src[16];
    int view;
    bool on;
    bool use_out;

    if (body_value(g_body, blen, "op", op, sizeof(op)) != 0) {
        log_400(ctx, "op is required");
        respond_text(fd, 400, "Bad Request", "op is required\n");
        return;
    }

    if (strcmp(op, "start") != 0 && strcmp(op, "stop") != 0 &&
        strcmp(op, "clear") != 0 && strcmp(op, "source") != 0) {
        log_400(ctx, "unknown circ op");
        respond_text(fd, 400, "Bad Request",
                     "op must be start, stop, clear or source\n");
        return;
    }

    if (strcmp(op, "source") == 0) {
        if (body_value(g_body, blen, "src", src, sizeof(src)) != 0 ||
            (strcmp(src, "raw") != 0 && strcmp(src, "out") != 0)) {
            log_400(ctx, "src must be raw or out");
            respond_text(fd, 400, "Bad Request", "src must be raw or out\n");
            return;
        }
    }

    dsplus_mutex_lock(&g_state.lock);

    view = g_state.view_pad;
    if (view < 0 || view >= DSPLUS_MAX_PADS)
        view = 0;

    if (strcmp(op, "start") == 0) {
        g_state.circ_on[view] = true;
    } else if (strcmp(op, "stop") == 0) {
        g_state.circ_on[view] = false;
    } else if (strcmp(op, "clear") == 0) {
        memset(g_state.circ_ls[view], 0, sizeof(g_state.circ_ls[view]));
        memset(g_state.circ_rs[view], 0, sizeof(g_state.circ_rs[view]));
    } else {
        g_state.circ_out[view] = (strcmp(src, "out") == 0);
        memset(g_state.circ_ls[view], 0, sizeof(g_state.circ_ls[view]));
        memset(g_state.circ_rs[view], 0, sizeof(g_state.circ_rs[view]));
    }

    on = g_state.circ_on[view];
    use_out = g_state.circ_out[view];

    dsplus_mutex_unlock(&g_state.lock);

    snprintf(g_json, sizeof(g_json), "{\"ok\":true,\"on\":%s,\"src\":\"%s\"}",
             on ? "true" : "false", use_out ? "out" : "raw");

    respond_json(fd, 200, "OK", g_json);
}

static void handle_reset(dsplus_sock_t fd, int blen, const char *query,
                         const dsplus_req_ctx_t *ctx)
{
    int slot;

    if (body_slot(g_body, blen, query, &slot) != 0) {
        log_400(ctx, "slot must be 0..3");
        respond_text(fd, 400, "Bad Request", "slot must be 0..3\n");
        return;
    }

    dsplus_profile_t p;
    dsplus_profile_defaults(slot, &p);

    if (dsplus_profile_save(slot, &p) != 0) {
        respond_text(fd, 500, "Internal Server Error",
                     "cannot write profile file\n");
        return;
    }

    dsplus_mutex_lock(&g_state.lock);
    g_state.profiles[slot] = p;
    /* Every pad running this slot picks the defaults up on its next sync. */
    for (int pad = 0; pad < DSPLUS_MAX_PADS; pad++) {
        if (g_state.pad_slots[pad] == slot)
            g_state.pending_apply_mask |= (1u << pad);
    }
    g_state.rev++;
    dsplus_mutex_unlock(&g_state.lock);

    DSPLUS_LOG("webui reset slot=%d", slot);

    respond_json(fd, 200, "OK", k_ok_true);
}

/* ---- Clean shutdown endpoint --------------------------------------------
 *
 * A redeploy cannot claim USB or /dev/hid while the old copy still holds them,
 * and SIGTERM from the uploader is not always reliable across payload hosts
 * that share a pid. This endpoint is the hand-over: it answers 200 first, then
 * stops the listener, so the input loop sees the request in its own loop
 * condition and runs the normal exit path (vpad close, ugen close, pid file).
 */
static void handle_shutdown(dsplus_sock_t fd)
{
    DSPLUS_LOG("webui: shutdown requested via HTTP");

    g_shutdown_req = 1;

    respond_json(fd, 200, "OK", k_ok_true);

    /* Reply is on the socket now; stop accepting anything further. */
    g_stop = 1;
}

/* ---- Phase 3B calibration endpoint -------------------------------------- */

#if DSPLUS_ENABLE_NVS_CAL
static dsplus_cal_op_t cal_op_from_text(const char *name)
{
    if (!name || !*name)
        return DSPLUS_CAL_OP_NONE;
    if (strcmp(name, "center_begin") == 0)
        return DSPLUS_CAL_OP_CENTER_BEGIN;
    if (strcmp(name, "center_sample") == 0)
        return DSPLUS_CAL_OP_CENTER_SAMPLE;
    if (strcmp(name, "center_finish") == 0)
        return DSPLUS_CAL_OP_CENTER_FINISH;
    if (strcmp(name, "range_begin") == 0)
        return DSPLUS_CAL_OP_RANGE_BEGIN;
    if (strcmp(name, "range_finish") == 0)
        return DSPLUS_CAL_OP_RANGE_FINISH;
    if (strcmp(name, "nvs_lock") == 0)
        return DSPLUS_CAL_OP_NVS_LOCK;
    if (strcmp(name, "nvs_refresh") == 0)
        return DSPLUS_CAL_OP_NVS_REFRESH;
    return DSPLUS_CAL_OP_NONE;
}
#endif

static void handle_calibrate(dsplus_sock_t fd, int blen, const dsplus_req_ctx_t *ctx)
{
#if !DSPLUS_ENABLE_NVS_CAL
    (void)blen;
    log_400(ctx, "calibration compiled out");
    respond_text(fd, 403, "Forbidden",
                 "hardware calibration is compiled out of this build\n");
#else
    char op_text[24];
    char perm_text[16];
    char confirm_text[16];
    dsplus_cal_op_t op;
    bool permanent = false;
    bool connected;
    bool busy;
    uint16_t pid;
    int view;

    if (body_value(g_body, blen, "op", op_text, sizeof(op_text)) != 0) {
        log_400(ctx, "op is required");
        respond_text(fd, 400, "Bad Request", "op is required\n");
        return;
    }

    op = cal_op_from_text(op_text);
    if (op == DSPLUS_CAL_OP_NONE) {
        log_400(ctx, "unknown op");
        respond_text(fd, 400, "Bad Request",
                     "op must be center_begin, center_sample, center_finish, "
                     "range_begin, range_finish, nvs_lock or nvs_refresh\n");
        return;
    }

    if (body_value(g_body, blen, "permanent", perm_text, sizeof(perm_text)) == 0 &&
        strcmp(perm_text, "1") == 0)
        permanent = true;

    /* The permanent gate is checked before anything is queued, so a request
     * without the explicit confirmation never reaches the controller. */
    if (permanent &&
        (body_value(g_body, blen, "confirm", confirm_text, sizeof(confirm_text)) != 0 ||
         strcasecmp(confirm_text, "YES") != 0)) {
        log_400(ctx, "permanent without confirm=YES");
        respond_text(fd, 400, "Bad Request",
                     "confirmation required: permanent=1 needs confirm=YES\n");
        return;
    }

    dsplus_mutex_lock(&g_state.lock);

    view = g_state.view_pad;
    if (view < 0 || view >= DSPLUS_MAX_PADS)
        view = 0;

    connected = g_state.tel[view].connected;
    pid = g_state.tel[view].pid;
    busy = g_state.tel[view].cal_busy ||
           g_state.pending_cal[view] != DSPLUS_CAL_OP_NONE;

    if (connected && pid == DSPLUS_PID_DUALSENSE && !busy) {
        g_state.pending_cal[view] = op;
        g_state.pending_cal_permanent[view] = permanent;
        snprintf(g_state.tel[view].cal_stage,
                 sizeof(g_state.tel[view].cal_stage), "%s", "queued");
        snprintf(g_state.tel[view].cal_msg,
                 sizeof(g_state.tel[view].cal_msg), "%s",
                 permanent ? "permanent request queued for the controller"
                           : "temporary request queued for the controller");
        g_state.rev++;
    }

    dsplus_mutex_unlock(&g_state.lock);

    if (!connected) {
        log_400(ctx, "calibration without a controller");
        respond_text(fd, 400, "Bad Request", "controller not connected\n");
        return;
    }

    if (pid != DSPLUS_PID_DUALSENSE) {
        log_400(ctx, "calibration on a non-standard DualSense");
        respond_text(fd, 400, "Bad Request",
                     "Standard DualSense (054C:0CE6) only\n");
        return;
    }

    if (busy) {
        log_400(ctx, "calibration already in flight");
        respond_text(fd, 409, "Conflict",
                     "another calibration step is already pending\n");
        return;
    }

    DSPLUS_LOG("webui calibrate pad=%d op=%s permanent=%d", view, op_text,
               permanent ? 1 : 0);

    respond_json(fd, 200, "OK", k_ok_true);
#endif
}

/* ---- One connection ----------------------------------------------------- */

static void set_timeouts(dsplus_sock_t fd)
{
#ifdef _WIN32
    DWORD ms = (DWORD)(DSPLUS_WEBUI_TIMEOUT_SEC * 1000);
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char *)&ms, sizeof(ms));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, (const char *)&ms, sizeof(ms));
#else
    struct timeval tv;

    tv.tv_sec = DSPLUS_WEBUI_TIMEOUT_SEC;
    tv.tv_usec = 0;

    /* A browser that accepts the connection and then stops talking (a phone
     * that went to sleep, a half-open socket) can only ever stall this thread,
     * and only for two seconds per blocking call. */
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
}

static void handle_client(dsplus_sock_t fd)
{
    int used = 0;
    int header_end = -1;

    for (;;) {
        if (used >= DSPLUS_WEBUI_REQ_MAX - 1)
            break;

#ifdef _WIN32
        int n = recv(fd, g_req + used, DSPLUS_WEBUI_REQ_MAX - 1 - used, 0);
        if (n < 0)
            return;
#else
        ssize_t n = recv(fd, g_req + used,
                         (size_t)(DSPLUS_WEBUI_REQ_MAX - 1 - used), 0);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return;
        }
#endif
        if (n == 0)
            break;

        used += (int)n;
        g_req[used] = '\0';

        char *he = strstr(g_req, "\r\n\r\n");
        if (he) {
            header_end = (int)(he - g_req) + 4;
            break;
        }
    }

    if (header_end < 0) {
        if (used > 0) {
            dsplus_req_ctx_t ctx = { "-", "-", 0, 0 };
            log_400(&ctx, "malformed request");
            respond_text(fd, 400, "Bad Request", "malformed request\n");
        }
        return;
    }

    char method[8];
    char target[192];

    method[0] = '\0';
    target[0] = '\0';

    if (sscanf(g_req, "%7s %191s", method, target) != 2) {
        dsplus_req_ctx_t ctx = { method, target, 0, 0 };
        log_400(&ctx, "malformed request line");
        respond_text(fd, 400, "Bad Request", "malformed request line\n");
        return;
    }

    /* `?slot=N` is a fallback for the body: split the target here and keep the
     * query string pointed at the first parameter. */
    char *query = strchr(target, '?');
    if (query)
        *query++ = '\0';

    const char *qs = query ? query : "";

    int need = header_int(g_req, header_end, "content-length:");
    if (need < 0)
        need = 0;
    if (need > DSPLUS_WEBUI_BODY_MAX - 1) {
        dsplus_req_ctx_t ctx = { method, target, need, 0 };
        log_400(&ctx, "body too large");
        respond_text(fd, 413, "Payload Too Large", "body too large\n");
        return;
    }

    int have = used - header_end;
    if (have < 0)
        have = 0;
    if (have > need)
        have = need;

    if (have > 0)
        memcpy(g_body, g_req + header_end, (size_t)have);

    /* A POST can arrive as several TCP segments: keep reading until the
     * whole advertised body is here, never stopping at the first chunk. */
    while (have < need) {
#ifdef _WIN32
        int n = recv(fd, g_body + have, need - have, 0);
        if (n <= 0)
            break;
#else
        ssize_t n = recv(fd, g_body + have, (size_t)(need - have), 0);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (n == 0)
            break;
#endif
        have += (int)n;
    }

    dsplus_req_ctx_t ctx = { method, target, need, have };

    if (have < need) {
        log_400(&ctx, "incomplete body");
        respond_text(fd, 400, "Bad Request", "incomplete body\n");
        return;
    }

    g_body[have] = '\0';

    bool is_get = (strcmp(method, "GET") == 0);
    bool is_post = (strcmp(method, "POST") == 0);

    if (is_get &&
        (strcmp(target, "/") == 0 || strcmp(target, "/index.html") == 0)) {
        respond(fd, 200, "OK", "text/html; charset=utf-8",
                DSPLUS_WEBUI_HTML, strlen(DSPLUS_WEBUI_HTML));
        return;
    }

    if (is_get && strcmp(target, "/apple-touch-icon.png") == 0) {
        respond_extra(fd, 200, "OK", "image/png",
                      "Cache-Control: public, max-age=86400\r\n",
                      DSPLUS_APPLE_ICON_PNG, DSPLUS_APPLE_ICON_PNG_LEN);
        return;
    }

    if (is_get && strcmp(target, "/manifest.json") == 0) {
        static const char k_manifest[] =
            "{\"name\":\"DualSensePlus+\",\"short_name\":\"DSPlus+\","
            "\"start_url\":\"/\",\"display\":\"standalone\","
            "\"background_color\":\"#0b0d10\",\"theme_color\":\"#0b0d10\","
            "\"icons\":[{\"src\":\"/apple-touch-icon.png\","
            "\"sizes\":\"180x180\",\"type\":\"image/png\"}]}";
        respond_extra(fd, 200, "OK", "application/manifest+json",
                      "Cache-Control: public, max-age=86400\r\n",
                      k_manifest, sizeof(k_manifest) - 1);
        return;
    }

    if (is_get && strcmp(target, "/api/state") == 0) {
        handle_state(fd);
        return;
    }

    if (is_get && strcmp(target, "/api/live") == 0) {
        handle_live(fd);
        return;
    }

    if (is_get && strcmp(target, "/api/export") == 0) {
        handle_export(fd, qs);
        return;
    }

    if (is_get && strcmp(target, "/api/diagnostics") == 0) {
        handle_diagnostics(fd);
        return;
    }

    if (is_get && strcmp(target, "/api/profile/export") == 0) {
        handle_profile_export_json(fd, qs);
        return;
    }

    if (is_post && strcmp(target, "/api/profile/import") == 0) {
        handle_profile_import_json(fd, have, qs, &ctx);
        return;
    }

    if (is_get && strcmp(target, "/api/bundle") == 0) {
        handle_bundle_get(fd);
        return;
    }

    if (is_post && strcmp(target, "/api/bundle") == 0) {
        handle_bundle_post(fd, have, &ctx);
        return;
    }

    if (is_post && strcmp(target, "/api/haptic") == 0) {
        handle_haptic(fd, have, &ctx);
        return;
    }

    if (is_post && strcmp(target, "/api/testlock") == 0) {
        handle_testlock(fd, have, &ctx);
        return;
    }

    if (is_post && strcmp(target, "/api/select") == 0) {
        handle_select(fd, have, qs, &ctx);
        return;
    }

    if (is_post && strcmp(target, "/api/save") == 0) {
        handle_save(fd, have, qs, &ctx);
        return;
    }

    if (is_post && strcmp(target, "/api/reset") == 0) {
        handle_reset(fd, have, qs, &ctx);
        return;
    }

    if (is_post && strcmp(target, "/api/pad") == 0) {
        handle_pad(fd, have, &ctx);
        return;
    }

    if (is_post && strcmp(target, "/api/rebind") == 0) {
        handle_rebind(fd, have, &ctx);
        return;
    }

    if (is_post && strcmp(target, "/api/rumble") == 0) {
        handle_rumble(fd, have, &ctx);
        return;
    }

    if (is_post && strcmp(target, "/api/preview") == 0) {
        handle_preview(fd, have, &ctx);
        return;
    }

    if (is_post && strcmp(target, "/api/toasts") == 0) {
        handle_toasts(fd, have, &ctx);
        return;
    }

    if (is_post && strcmp(target, "/api/circ") == 0) {
        handle_circ(fd, have, &ctx);
        return;
    }

    if (is_post && strcmp(target, "/api/calibrate") == 0) {
        handle_calibrate(fd, have, &ctx);
        return;
    }

    if (is_post && strcmp(target, "/api/shutdown") == 0) {
        handle_shutdown(fd);
        return;
    }

    if (is_get || is_post) {
        respond_text(fd, 404, "Not Found", "no such endpoint\n");
        return;
    }

    respond_text(fd, 405, "Method Not Allowed", "GET or POST only\n");
}

/* ---- Server thread ------------------------------------------------------ */

static dsplus_sock_t listen_socket(uint16_t port)
{
    dsplus_sock_t fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd == DSPLUS_INVALID_SOCK) {
        DSPLUS_LOG("webui: socket() failed");
        return DSPLUS_INVALID_SOCK;
    }

    int on = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&on,
                   sizeof(on)) != 0)
        DSPLUS_LOG("webui: SO_REUSEADDR failed");

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(g_cfg_lan ? INADDR_ANY : INADDR_LOOPBACK);
    addr.sin_port = htons(port);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        DSPLUS_LOG("webui: bind %s:%d failed",
                   g_cfg_lan ? "0.0.0.0" : "127.0.0.1", (int)port);
        dsplus_sock_close(fd);
        return DSPLUS_INVALID_SOCK;
    }

    if (listen(fd, 4) != 0) {
        DSPLUS_LOG("webui: listen failed");
        dsplus_sock_close(fd);
        return DSPLUS_INVALID_SOCK;
    }

    return fd;
}

#ifdef _WIN32
static unsigned __stdcall server_thread(void *arg)
#else
static void *server_thread(void *arg)
#endif
{
    (void)arg;

    g_listen_fd = listen_socket(g_cfg_port);
    if (g_listen_fd == DSPLUS_INVALID_SOCK) {
        DSPLUS_LOG("webui: local UI disabled, input path unaffected");
#ifdef _WIN32
        return 0;
#else
        return NULL;
#endif
    }

    DSPLUS_LOG("webui listening on http://%s:%d",
               g_cfg_lan ? "0.0.0.0" : "127.0.0.1", (int)g_cfg_port);

    while (!g_stop) {
#ifdef _WIN32
        fd_set rfds;
        struct timeval tv;
        FD_ZERO(&rfds);
        FD_SET(g_listen_fd, &rfds);
        tv.tv_sec = 0;
        tv.tv_usec = DSPLUS_WEBUI_POLL_MS * 1000;
        int pr = select(0, &rfds, NULL, NULL, &tv);
        if (pr <= 0)
            continue;
#else
        struct pollfd pfd;

        pfd.fd = g_listen_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;

        int pr = poll(&pfd, 1, DSPLUS_WEBUI_POLL_MS);
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (pr == 0)
            continue;
        if (!(pfd.revents & POLLIN))
            continue;
#endif

        struct sockaddr_in peer;
        socklen_t plen = (socklen_t)sizeof(peer);

        dsplus_sock_t cfd = accept(g_listen_fd, (struct sockaddr *)&peer, &plen);
        if (cfd == DSPLUS_INVALID_SOCK) {
#ifndef _WIN32
            if (errno == EINTR)
                continue;
#endif
            if (g_stop)
                break;
            continue;
        }

        set_timeouts(cfd);

        /* One request per connection, so the 30 ms live poll is a burst of
         * tiny round trips. Nagle would hold the second segment of the reply
         * until the first is acknowledged; the state document is often just
         * over one segment, so turn it off for every client. */
        {
            int one = 1;
            setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, (const char *)&one,
                       sizeof(one));
        }

        handle_client(cfd);
        dsplus_sock_shutdown(cfd);
        dsplus_sock_close(cfd);
    }

    if (g_listen_fd != DSPLUS_INVALID_SOCK) {
        dsplus_sock_close(g_listen_fd);
        g_listen_fd = DSPLUS_INVALID_SOCK;
    }

    DSPLUS_LOG("webui: listener closed");
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

/* ---- Lifecycle ---------------------------------------------------------- */

int dsplus_webui_start(void)
{
    if (g_started)
        return 0;

    dsplus_mutex_init(&g_state.lock);

    memset(g_state.tel, 0, sizeof(g_state.tel));

    for (int pad = 0; pad < DSPLUS_MAX_PADS; pad++) {
        g_state.tel[pad].raw_lx = g_state.tel[pad].raw_ly = 128;
        g_state.tel[pad].raw_rx = g_state.tel[pad].raw_ry = 128;
        g_state.tel[pad].out_lx = g_state.tel[pad].out_ly = 128;
        g_state.tel[pad].out_rx = g_state.tel[pad].out_ry = 128;
        snprintf(g_state.tel[pad].model, sizeof(g_state.tel[pad].model), "%s",
                 "unknown");
        snprintf(g_state.tel[pad].firmware,
                 sizeof(g_state.tel[pad].firmware), "%s", "-");
        snprintf(g_state.tel[pad].cal_stage,
                 sizeof(g_state.tel[pad].cal_stage), "%s", "idle");
        snprintf(g_state.tel[pad].cal_msg,
                 sizeof(g_state.tel[pad].cal_msg), "%s",
                 "no calibration request yet");
        /* Nothing has failed before the first request, so the UI does not
         * open on a red "last step failed" line. */
        g_state.tel[pad].cal_ok = true;
    }

    /* Every slot is read once here, before the thread exists, so the HTTP
     * side never calls the loader (whose scratch buffer is shared) while the
     * input loop might be cycling profiles. */
    for (int slot = 0; slot < DSPLUS_PROFILE_SLOTS; slot++)
        dsplus_profile_load(slot, &g_state.profiles[slot]);

    g_state.active_slot = dsplus_profile_active_load();
    if (g_state.active_slot < 0 || g_state.active_slot >= DSPLUS_PROFILE_SLOTS)
        g_state.active_slot = 0;

    /* Both pads start on the persisted slot; main() gives player 2 its own
     * view of that slot without ever writing it back. */
    for (int pad = 0; pad < DSPLUS_MAX_PADS; pad++) {
        g_state.pad_slots[pad] = g_state.active_slot;
        g_state.pending_select[pad] = -1;
        g_state.pending_cal[pad] = DSPLUS_CAL_OP_NONE;
        g_state.pending_cal_permanent[pad] = false;
    }
    g_state.pending_apply_mask = 0;
    g_state.pending_rebind_mask = 0;
    g_state.view_pad = 0;
    g_state.rev = 0;
    g_state.slot_haptic = haptic_settings_load();
    if (g_state.vpad_mode[0] == '\0')
        snprintf(g_state.vpad_mode, sizeof(g_state.vpad_mode), "%s",
#ifdef _WIN32
                 "workbench"
#else
                 "ps5_hid"
#endif
        );

    for (int pad = 0; pad < DSPLUS_MAX_PADS; pad++) {
        g_state.circ_on[pad] = false;
        g_state.circ_out[pad] = false;
        g_state.pending_testlock[pad] = false;
        g_state.pending_testlock_val[pad] = false;
        memset(g_state.circ_ls[pad], 0, sizeof(g_state.circ_ls[pad]));
        memset(g_state.circ_rs[pad], 0, sizeof(g_state.circ_rs[pad]));
    }

#ifdef _WIN32
    {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
            DSPLUS_LOG("webui: WSAStartup failed");
            return -1;
        }
        g_wsa_up = true;
    }
#else
    /* A dropped browser connection must not raise SIGPIPE and take the whole
     * payload down with it. */
    signal(SIGPIPE, SIG_IGN);
#endif

    g_stop = 0;
    g_shutdown_req = 0;

#ifdef _WIN32
    g_thread = (HANDLE)_beginthreadex(NULL, 0, server_thread, NULL, 0, NULL);
    if (!g_thread) {
        DSPLUS_LOG("webui: cannot create server thread");
        WSACleanup();
        g_wsa_up = false;
        return -1;
    }
#else
    if (pthread_create(&g_thread, NULL, server_thread, NULL) != 0) {
        DSPLUS_LOG("webui: cannot create server thread errno=%d", errno);
        return -1;
    }
#endif

    g_started = true;
    return 0;
}

void dsplus_webui_stop(void)
{
    if (!g_started)
        return;

    g_stop = 1;

    /* Wake a blocked poll()/select()/accept() right away; the thread closes the
     * socket itself so the descriptor is never closed under it. */
    if (g_listen_fd != DSPLUS_INVALID_SOCK)
        dsplus_sock_shutdown(g_listen_fd);

#ifdef _WIN32
    WaitForSingleObject(g_thread, 3000);
    CloseHandle(g_thread);
    g_thread = NULL;
    if (g_wsa_up) {
        WSACleanup();
        g_wsa_up = false;
    }
#else
    pthread_join(g_thread, NULL);
#endif
    g_started = false;
}

bool dsplus_webui_shutdown_requested(void)
{
    return g_shutdown_req != 0;
}

bool dsplus_webui_is_listening(void)
{
    return g_listen_fd != DSPLUS_INVALID_SOCK;
}

void dsplus_webui_bump_rev(void)
{
    if (!g_started)
        return;

    dsplus_mutex_lock(&g_state.lock);
    g_state.rev++;
    dsplus_mutex_unlock(&g_state.lock);
}

void dsplus_webui_publish_pad(int pad, const dsplus_transform_t *t,
                              const dsplus_telemetry_t *tel)
{
    if (!g_started || !tel)
        return;
    if (pad < 0 || pad >= DSPLUS_MAX_PADS)
        return;

    dsplus_mutex_lock(&g_state.lock);

    /* The per-frame snapshot never carries calibration status: that belongs
     * to dsplus_webui_cal_done() and the queued request, so it is copied
     * across instead of being overwritten by every publish. */
    {
        dsplus_telemetry_t next = *tel;

        next.cal_busy = g_state.tel[pad].cal_busy;
        next.cal_ok = g_state.tel[pad].cal_ok;
        memcpy(next.cal_stage, g_state.tel[pad].cal_stage,
               sizeof(next.cal_stage));
        memcpy(next.cal_msg, g_state.tel[pad].cal_msg, sizeof(next.cal_msg));
        g_state.tel[pad] = next;
    }

    /* v1.3: sample the sweep from the frame just parsed, at the hardware rate,
     * using whichever source the browser selected. This is the reason the
     * measurement lives on the console: a 30 ms poll can never see every pass
     * of a stick around the rim. */
    if (g_state.circ_on[pad]) {
        if (g_state.circ_out[pad]) {
            circ_sample_stick(g_state.circ_ls[pad], tel->out_lx, tel->out_ly);
            circ_sample_stick(g_state.circ_rs[pad], tel->out_rx, tel->out_ry);
        } else {
            circ_sample_stick(g_state.circ_ls[pad], tel->raw_lx, tel->raw_ly);
            circ_sample_stick(g_state.circ_rs[pad], tel->raw_rx, tel->raw_ry);
        }
    }

    if (t && t->slot >= 0 && t->slot < DSPLUS_PROFILE_SLOTS) {
        /* Mirror the live profile, but never over a change the HTTP side has
         * queued and the input loop has not applied yet: that copy is newer.
         * Same rule for the slot a pad is running while a select is pending. */
        if (!(g_state.pending_apply_mask & (1u << pad)))
            g_state.profiles[t->slot] = t->profile;
        if (g_state.pending_select[pad] < 0) {
            g_state.pad_slots[pad] = t->slot;
            /* Only player 1's slot survives a restart. */
            if (pad == 0)
                g_state.active_slot = t->slot;
        }
    }
    dsplus_mutex_unlock(&g_state.lock);
}

int dsplus_webui_take_cal(dsplus_cal_op_t *op_out, bool *permanent_out)
{
    int got = -1;

    if (!g_started)
        return -1;

    dsplus_mutex_lock(&g_state.lock);

    for (int pad = 0; pad < DSPLUS_MAX_PADS; pad++) {
        if (g_state.pending_cal[pad] == DSPLUS_CAL_OP_NONE)
            continue;

        dsplus_cal_op_t op = g_state.pending_cal[pad];
        bool permanent = g_state.pending_cal_permanent[pad];

        g_state.pending_cal[pad] = DSPLUS_CAL_OP_NONE;
        g_state.pending_cal_permanent[pad] = false;

        g_state.tel[pad].cal_busy = true;
        snprintf(g_state.tel[pad].cal_msg, sizeof(g_state.tel[pad].cal_msg),
                 "%s", "talking to the controller");
        g_state.rev++;

        if (op_out)
            *op_out = op;
        if (permanent_out)
            *permanent_out = permanent;

        got = pad;
        break;
    }

    dsplus_mutex_unlock(&g_state.lock);
    return got;
}

void dsplus_webui_cal_done(int pad, bool ok, const char *stage, const char *msg,
                           const dsplus_nvs_status_t *nvs_opt)
{
    if (!g_started)
        return;
    if (pad < 0 || pad >= DSPLUS_MAX_PADS)
        return;

    dsplus_mutex_lock(&g_state.lock);

    g_state.tel[pad].cal_busy = false;
    g_state.tel[pad].cal_ok = ok;
    snprintf(g_state.tel[pad].cal_stage,
             sizeof(g_state.tel[pad].cal_stage), "%s",
             (stage && *stage) ? stage : "idle");
    snprintf(g_state.tel[pad].cal_msg, sizeof(g_state.tel[pad].cal_msg), "%s",
             msg ? msg : "");

    if (nvs_opt) {
        g_state.tel[pad].nvs_valid = nvs_opt->valid;
        g_state.tel[pad].nvs_locked = nvs_opt->locked;
        g_state.tel[pad].nvs_raw = nvs_opt->raw;
    }

    g_state.rev++;
    dsplus_mutex_unlock(&g_state.lock);
}

void dsplus_webui_sync_pad(int pad, dsplus_transform_t *t)
{
    if (!g_started || !t)
        return;
    if (pad < 0 || pad >= DSPLUS_MAX_PADS)
        return;

    dsplus_mutex_lock(&g_state.lock);

    if (g_state.pending_select[pad] >= 0) {
        int slot = g_state.pending_select[pad];
        g_state.pending_select[pad] = -1;

        g_state.pad_slots[pad] = slot;
        t->slot = slot;
        t->profile = g_state.profiles[slot];
    }

    if (g_state.pending_apply_mask & (1u << pad)) {
        g_state.pending_apply_mask &= ~(1u << pad);

        if (t->slot >= 0 && t->slot < DSPLUS_PROFILE_SLOTS)
            t->profile = g_state.profiles[t->slot];
    }

    dsplus_mutex_unlock(&g_state.lock);
}

uint32_t dsplus_webui_take_rebind_mask(void)
{
    uint32_t mask;

    if (!g_started)
        return 0;

    dsplus_mutex_lock(&g_state.lock);
    mask = g_state.pending_rebind_mask;
    g_state.pending_rebind_mask = 0;
    dsplus_mutex_unlock(&g_state.lock);

    return mask;
}

bool dsplus_webui_take_rumble(int pad, uint8_t *left, uint8_t *right,
                              uint16_t *ms)
{
    bool pending;

    if (!g_started || pad < 0 || pad >= DSPLUS_MAX_PADS)
        return false;

    dsplus_mutex_lock(&g_state.lock);

    pending = g_state.pending_rumble[pad];
    if (pending) {
        if (left)
            *left = g_state.rumble_left[pad];
        if (right)
            *right = g_state.rumble_right[pad];
        if (ms)
            *ms = g_state.rumble_ms[pad];
        g_state.pending_rumble[pad] = false;
    }

    dsplus_mutex_unlock(&g_state.lock);

    return pending;
}

bool dsplus_webui_take_preview(int pad, dsplus_preview_t *out)
{
    bool pending;

    if (!g_started || pad < 0 || pad >= DSPLUS_MAX_PADS || !out)
        return false;

    dsplus_mutex_lock(&g_state.lock);

    pending = g_state.pending_preview[pad];
    if (pending) {
        *out = g_state.preview[pad];
        g_state.pending_preview[pad] = false;
    }

    dsplus_mutex_unlock(&g_state.lock);

    return pending;
}

bool dsplus_webui_slot_haptic_enabled(void)
{
    bool on;

    if (!g_started)
        return true;

    dsplus_mutex_lock(&g_state.lock);
    on = g_state.slot_haptic;
    dsplus_mutex_unlock(&g_state.lock);

    return on;
}

bool dsplus_webui_take_testlock(int pad, bool *on_out)
{
    bool pending;

    if (!g_started || pad < 0 || pad >= DSPLUS_MAX_PADS)
        return false;

    dsplus_mutex_lock(&g_state.lock);
    pending = g_state.pending_testlock[pad];
    if (pending) {
        if (on_out)
            *on_out = g_state.pending_testlock_val[pad];
        g_state.pending_testlock[pad] = false;
    }
    dsplus_mutex_unlock(&g_state.lock);

    return pending;
}


