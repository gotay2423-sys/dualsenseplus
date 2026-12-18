/*
 * DualSensePlus+ - Phase 1A/1B runtime with two USB players.
 *
 * Owns up to two USB DualSense/DualSense Edge controllers through ugen,
 * reports each controller's identity, firmware and read-only NVS lock state
 * once per connect, and forwards live input through its own /dev/hid virtual
 * pad with per-stick deadzone, curves and button remap.
 *
 * Two pads, two lifetimes:
 *
 *   player 1 (pad 0) is registered at start-up and lives for the whole
 *   process; unplugging the cable makes it report neutral frames instead of
 *   disappearing, so the system never re-opens the "who is using this
 *   controller" picker and never shows a second slot.
 *
 *   player 2 (pad 1) is registered the first time a second controller is
 *   attached. It also stays registered afterwards and simply reports neutral
 *   frames while that controller is away.
 *
 * Deliberately absent: any game hook, any libScePad patching, any automatic
 * NVS or calibration write. Hardware stick calibration exists only as the
 * Phase 3B endpoint-driven wizard, one step per request, with permanent writes
 * behind an explicit confirmation.
 */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#endif

#include "ds5_hid.h"
#include "dsplus_config.h"
#ifdef _WIN32
#include <shellapi.h>
#endif
#include "dsplus_notify.h"
#include "profile.h"
#include "transform.h"
#include "usb_ugen.h"
#include "vpad.h"
#include "webui.h"

static volatile sig_atomic_t g_stop;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

#ifdef _WIN32
static BOOL WINAPI on_win_console_ctrl(DWORD ctrl_type)
{
    (void)ctrl_type;
    g_stop = 1;
    return TRUE;
}
#endif

static uint64_t mono_ms(void)
{
    return dsplus_mono_ms();
}

static void sleep_ms(int ms)
{
    dsplus_sleep_ms(ms);
}

#ifndef _WIN32

/* ---- Single instance ----------------------------------------------------
 *
 * A second copy of the payload would claim nothing (ugen interface 0 is
 * already claimed) but would still register another /dev/hid device and
 * compete for player 1, so an existing instance is asked to stop before this
 * one starts. If it refuses, this copy exits rather than fight it.
 */

static bool pid_alive(long pid)
{
    return pid > 0 && kill((pid_t)pid, 0) == 0;
}

/* One short-timeout loopback connection to the local web UI port. Returns the
 * connected socket, or -1 within a second when nothing is listening there. */
static int probe_loopback(int timeout_ms)
{
    struct sockaddr_in addr;
    struct timeval tv;
    int fd = socket(AF_INET, SOCK_STREAM, 0);

    if (fd < 0)
        return -1;

    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (long)(timeout_ms % 1000) * 1000L;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(DSPLUS_WEBUI_PORT);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }

    return fd;
}

/* ---- Clean hand-over ---------------------------------------------------
 *
 * A redeploy that starts before the old copy has released USB interface 0 and
 * /dev/hid would run blind, so the previous instance is asked to leave through
 * its own POST /api/shutdown first. That endpoint answers 200 and then stops
 * the listener, which makes "port 8899 refuses connections" exactly the proof
 * that the old copy finished its normal exit path.
 *
 * Returns true only when an old instance was found and did exit. false means
 * "no old instance" (nothing listening) or "it is still there after 3 s"; in
 * both cases the caller falls back to the pid-file path below.
 */
static bool request_old_instance_shutdown(void)
{
    static const char req[] =
        "POST /api/shutdown HTTP/1.1\r\n"
        "Host: 127.0.0.1\r\n"
        "Content-Length: 0\r\n"
        "Connection: close\r\n"
        "\r\n";
    char drain[128];
    int fd = probe_loopback(1000);

    /* ECONNREFUSED here is the common case: no previous copy is running. */
    if (fd < 0)
        return false;

    DSPLUS_LOG("existing instance answered on 127.0.0.1:%d, waiting for clean exit",
               DSPLUS_WEBUI_PORT);

    ssize_t ignored = send(fd, req, sizeof(req) - 1, 0);
    (void)ignored;

    /* Read to EOF so the 200 reply and the peer's close are both consumed
     * before the socket is dropped. */
    for (;;) {
        ssize_t n = recv(fd, drain, sizeof(drain), 0);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (n == 0)
            break;
    }

    close(fd);

    /* Up to 3 s for the port to stop accepting, probed every 100 ms. */
    for (int i = 0; i < 30; i++) {
        int probe = probe_loopback(200);

        if (probe < 0) {
            /* The listener is gone; the descriptors behind it are closed a
             * moment later, so give the hand-over one more beat. */
            sleep_ms(200);
            DSPLUS_LOG("previous instance exited cleanly, taking over");
            return true;
        }

        close(probe);
        sleep_ms(100);
    }

    DSPLUS_LOG("previous instance on port %d did not stop within 3 s",
               DSPLUS_WEBUI_PORT);
    return false;
}

static int check_instance(void)
{
    char buf[32];
    long self = (long)getpid();

    /* Before the pid file and before /dev/hid: a payload host can give two
     * copies the same pid, and only the old copy can release the controller. */
    (void)request_old_instance_shutdown();

    int fd = open(DSPLUS_PID_PATH, O_RDONLY);
    if (fd >= 0) {
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        close(fd);

        if (n > 0) {
            buf[n] = '\0';
            long other = strtol(buf, NULL, 10);

            if (other > 0 && other == self) {
                /* Inside a payload host every payload can share a pid, in
                 * which case the pid file cannot distinguish instances. */
                DSPLUS_LOG("pid file names this process (%ld); cannot guard further",
                           self);
            } else if (pid_alive(other)) {
                DSPLUS_LOG("instance pid %ld is running, sending SIGTERM", other);
                kill((pid_t)other, SIGTERM);

                for (int i = 0; i < 20 && pid_alive(other); i++)
                    sleep_ms(100);

                if (pid_alive(other)) {
                    DSPLUS_LOG("pid %ld did not stop within 2 s; refusing to start "
                               "a second instance", other);
                    return -1;
                }
                DSPLUS_LOG("pid %ld stopped, taking over", other);
            } else {
                DSPLUS_LOG("stale pid file (%ld not running), taking over", other);
            }
        }
    }

    fd = open(DSPLUS_PID_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) {
        DSPLUS_LOG("cannot record pid in %s errno=%d", DSPLUS_PID_PATH, errno);
        return 0;
    }

    int len = snprintf(buf, sizeof(buf), "%ld\n", self);
    ssize_t ignored = write(fd, buf, (size_t)len);
    (void)ignored;
    close(fd);

    DSPLUS_LOG("instance pid %ld recorded in %s", self, DSPLUS_PID_PATH);
    return 0;
}

static void clear_pid_file(void)
{
    char buf[32];
    int fd = open(DSPLUS_PID_PATH, O_RDONLY);
    if (fd < 0)
        return;

    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return;

    buf[n] = '\0';
    if (strtol(buf, NULL, 10) == (long)getpid())
        unlink(DSPLUS_PID_PATH);
}
#else
static int check_instance(void) { return 0; }
static void clear_pid_file(void) {}
#endif /* !_WIN32 */

/* ---- Per-pad runtime ----------------------------------------------------
 *
 * Everything that used to be a single file-scope variable lives here once per
 * pad: the USB node, the transform, the telemetry snapshot and the virtual pad
 * registration. The loop keeps two of these and touches them symmetrically, so
 * neither player's cable, driver state or vpad can disturb the other.
 */

typedef struct {
    const char          *tag;       /* "p1" / "p2", for every log line       */
    uint32_t             vpad_user; /* DSPLUS_VPAD_USER_P1 / _P2             */

    dsplus_ugen_t        usb;
    dsplus_transform_t   transform;
    dsplus_telemetry_t   tel;
    dsplus_vpad_t        vpad;

    bool                 connected;
    bool                 piped;
    bool                 vpad_tried;   /* /dev/hid registration attempted    */

    int                  submit_failures;
    int                  eagain_streak;

    bool                 rate_logged;
    uint64_t             rate_start_ms;
    uint64_t             rate_start_frames;
    uint64_t             hz_win_ms;
    uint64_t             hz_win_frames;
    uint16_t             poll_hz;
    uint64_t             frames;
    uint64_t             last_idle_ms;

    /* v1.4: when the current rumble pulse must stop, 0 when none is running.
     * The main loop clears it and writes a zero-motor report, so a pulse can
     * never outlive the request that started it. */
    uint64_t             rumble_until_ms;

    /* v1.7: per-pad hardware Test Lock (mutes virtual pad output while keeping
     * 500/1000 Hz telemetry and circularity active). */
    bool                 test_lock;
    uint64_t             test_lock_last_activity_ms;
    bool                 tl_combo_held;
    bool                 tl_combo_fired;
    uint64_t             tl_combo_start_ms;
    uint32_t             prev_raw_buttons;

    char                 fw_text[24];
} dsplus_pad_ctx_t;

/* The user id the other player's virtual pad is bound to, or 0 when it has
 * none yet. Player 2 asks for this so SceUserService hands it a different
 * account than player 1: two pads under one user would collapse into one. */
static uint32_t other_pad_user(const dsplus_pad_ctx_t *pads, int pad)
{
    for (int j = 0; j < DSPLUS_MAX_PADS; j++) {
        if (j != pad && pads[j].vpad_user)
            return pads[j].vpad_user;
    }
    return 0;
}

/* A failed insert is usually transient; only a sustained run of failures
 * means the kernel dropped the pad. Re-registering first removes the old
 * handle, so a recovery never leaves two devices behind on one player. */
static void submit_frame(dsplus_pad_ctx_t *p, const dsplus_pad_frame_t *frame)
{
    /* Nothing registered: a failed insert here would be counted as a pad
     * failure and trigger a re-register loop, so do not even try. */
    if (!dsplus_vpad_is_active(&p->vpad))
        return;

    if (dsplus_vpad_submit(&p->vpad, frame) == 0) {
        p->submit_failures = 0;
        return;
    }

    p->submit_failures++;
    if (p->submit_failures == 1)
        DSPLUS_LOG("%s vpad submit failed errno=%d", p->tag, errno);

    if (p->submit_failures < DSPLUS_VPAD_MAX_FAILURES)
        return;

    DSPLUS_LOG("%s vpad submit failed %d times, re-registering the pad",
               p->tag, p->submit_failures);
    dsplus_vpad_destroy(&p->vpad);
    dsplus_vpad_create(&p->vpad, p->vpad_user);
    p->tel.vpad_user = p->vpad_user;
    p->tel.vpad_handle = p->vpad.handle;
    p->submit_failures = 0;
}

static void submit_neutral(dsplus_pad_ctx_t *p)
{
    dsplus_pad_frame_t idle;

    memset(&idle, 0, sizeof(idle));
    idle.left_stick_x  = 128;
    idle.left_stick_y  = 128;
    idle.right_stick_x = 128;
    idle.right_stick_y = 128;

    submit_frame(p, &idle);
}

/* Registers this pad's virtual DualSense. Player 1 does it at start-up; player
 * 2 the first time a second controller appears. The owning user id comes from
 * SceUserService, not a constant. A failure is logged once and leaves that pad
 * running blind rather than retrying forever. */
static void vpad_provision(dsplus_pad_ctx_t *pads, int pad)
{
    dsplus_pad_ctx_t *p = &pads[pad];
    const char *source = "fallback";

    if (p->vpad_tried)
        return;
    p->vpad_tried = true;

    if (dsplus_vpad_open(&p->vpad) != 0) {
        DSPLUS_LOG("%s: /dev/hid unavailable, input will run blind", p->tag);
        return;
    }

    p->vpad_user = dsplus_vpad_resolve_user(pad, other_pad_user(pads, pad),
                                            &source);
    p->tel.vpad_user = p->vpad_user;

    DSPLUS_LOG("%s resolved user_id=0x%08X (%u) source=%s", p->tag,
               (unsigned)p->vpad_user, (unsigned)p->vpad_user, source);

    if (dsplus_vpad_create(&p->vpad, p->vpad_user) != 0) {
        DSPLUS_LOG("%s: virtual pad unavailable, input will run blind", p->tag);
        return;
    }

    p->tel.vpad_handle = p->vpad.handle;

    submit_neutral(p);
    DSPLUS_LOG("%s virtual pad registered (user_id=0x%08X (%u), handle %d), "
               "persistent across unplug",
               p->tag, (unsigned)p->vpad_user, (unsigned)p->vpad_user,
               (int)p->vpad.handle);
}

/* ---- On-demand rebind (POST /api/rebind) --------------------------------
 *
 * Re-attaches one virtual pad to whatever user SceUserService names now, which
 * is what fixes a pad registered under the wrong profile after a user switch
 * on the console. Runs on the input loop only: /dev/hid is never touched by
 * the HTTP thread.
 */
static void rebind_pad(dsplus_pad_ctx_t *pads, int pad)
{
    dsplus_pad_ctx_t *p = &pads[pad];
    const char *source = "fallback";
    int32_t old_handle = p->vpad.handle;
    uint32_t uid;

    p->vpad_tried = true;

    if (p->vpad.fd < 0 && dsplus_vpad_open(&p->vpad) != 0) {
        /* Leave the slot claimable: the next controller connect (or a second
         * Rebind tap) retries provisioning instead of the player staying
         * permanently without a virtual pad. */
        p->vpad_tried = false;
        DSPLUS_LOG("%s rebind: /dev/hid unavailable", p->tag);
        dsplus_notify_send(DSPLUS_NOTIFY_KEY_NONE,
                           "%s [P%d]: rebind failed (no /dev/hid)",
                           DSPLUS_NAME, pad + 1);
        return;
    }

    /* Remove first: the kernel only names the pad once, so re-registering a
     * live handle would leave the old one behind under the old user. */
    dsplus_vpad_destroy(&p->vpad);

    uid = dsplus_vpad_resolve_user(pad, other_pad_user(pads, pad), &source);
    p->vpad_user = uid;
    p->tel.vpad_user = uid;
    p->tel.vpad_handle = -1;
    p->submit_failures = 0;

    if (dsplus_vpad_create(&p->vpad, uid) != 0) {
        p->vpad_tried = false;
        dsplus_webui_publish_pad(pad, &p->transform, &p->tel);
        DSPLUS_LOG("%s rebind failed: user_id=0x%08X (%u) source=%s", p->tag,
                   (unsigned)uid, (unsigned)uid, source);
        dsplus_notify_send(DSPLUS_NOTIFY_KEY_NONE,
                           "%s [P%d]: rebind failed", DSPLUS_NAME, pad + 1);
        return;
    }

    submit_neutral(p);

    p->tel.vpad_handle = p->vpad.handle;
    dsplus_webui_publish_pad(pad, &p->transform, &p->tel);

    DSPLUS_LOG("%s rebound: handle=%d (was %d) user_id=0x%08X (%u) source=%s",
               p->tag, (int)p->vpad.handle, (int)old_handle, (unsigned)uid,
               (unsigned)uid, source);

    dsplus_notify_send(DSPLUS_NOTIFY_KEY_NONE, "%s [P%d] Rebound (0x%08X)",
                       DSPLUS_NAME, pad + 1, (unsigned)uid);
}

/* Applies every rebind the web UI queued, on the pad it was queued for. */
static void service_rebind(dsplus_pad_ctx_t *pads)
{
    uint32_t mask = dsplus_webui_take_rebind_mask();

    if (!mask)
        return;

    for (int i = 0; i < DSPLUS_MAX_PADS; i++) {
        if (mask & (1u << i))
            rebind_pad(pads, i);
    }
}

/* ---- Connect banner ----------------------------------------------------- */

/* nvs_out is zeroed here and only filled when the read-only status query is
 * enabled and answers, so the caller can publish it without extra checks. */
static void log_banner(dsplus_pad_ctx_t *p, dsplus_nvs_status_t *nvs_out)
{
    dsplus_ugen_t *usb = &p->usb;
    dsplus_model_t model = dsplus_hid_model_for(usb->pid);
    dsplus_fw_info_t fw;
    dsplus_nvs_status_t nvs;

    memset(&nvs, 0, sizeof(nvs));
    if (nvs_out)
        memset(nvs_out, 0, sizeof(*nvs_out));

    DSPLUS_LOG("-----------------------------------------------");
    DSPLUS_LOG("%s %s phase 1a online", p->tag, DSPLUS_NAME);
    DSPLUS_LOG("%s ugen     /dev/usb/%s.0 (HID iface %d, IN ep%d, OUT %s%d)",
               p->tag, usb->name, usb->iface, usb->in_ep,
               usb->out_fd >= 0 ? "ep" : "none ",
               usb->out_fd >= 0 ? usb->out_ep : 0);
    DSPLUS_LOG("%s VID:PID  %04X:%04X", p->tag, usb->vid, usb->pid);
    DSPLUS_LOG("%s model    %s", p->tag, dsplus_model_name(model));

    if (dsplus_hid_read_fw_info(usb, &fw) == 0) {
        snprintf(p->fw_text, sizeof(p->fw_text), "%02X.%02X.%04X",
                 (unsigned)((fw.fw_version >> 24) & 0xFF),
                 (unsigned)((fw.fw_version >> 16) & 0xFF),
                 (unsigned)(fw.fw_version & 0xFFFF));

        DSPLUS_LOG("%s firmware %02X.%02X.%04X build %s %s hw 0x%08X update 0x%04X",
                   p->tag,
                   (unsigned)((fw.fw_version >> 24) & 0xFF),
                   (unsigned)((fw.fw_version >> 16) & 0xFF),
                   (unsigned)(fw.fw_version & 0xFFFF),
                   fw.build_date, fw.build_time,
                   (unsigned)fw.hw_version, (unsigned)fw.update_version);
    } else {
        snprintf(p->fw_text, sizeof(p->fw_text), "%s", "unavailable");
        DSPLUS_LOG("%s firmware unavailable (control transfer failed)", p->tag);
    }

#if DSPLUS_ENABLE_NVS_STATUS
    if (dsplus_hid_read_nvs_status(usb, &nvs) == 0) {
        DSPLUS_LOG("%s NVS      %s (0x%08X)", p->tag,
                   nvs.locked ? "LOCKED" : "UNLOCKED", (unsigned)nvs.raw);
        if (nvs_out)
            *nvs_out = nvs;
    } else {
        DSPLUS_LOG("%s NVS      unknown (read-only status query failed)", p->tag);
    }
#else
    (void)nvs;
    (void)nvs_out;
    DSPLUS_LOG("%s NVS      status query disabled in this build (no SET_REPORT)",
               p->tag);
#endif

    DSPLUS_LOG("%s guardrail NVS writes disabled, no unlock code present", p->tag);
    DSPLUS_LOG("-----------------------------------------------");
}

/* One profile in the log: the slot line is what a live test greps for, the
 * detail line carries the tuning that is actually in force. */
static void log_profile(const dsplus_pad_ctx_t *p)
{
    const dsplus_transform_t *t = &p->transform;
    const dsplus_profile_t *prof = &t->profile;

    DSPLUS_LOG("%s profile=%d (%s)", p->tag, t->slot, prof->name);
    DSPLUS_LOG("  LS dz %d%% outer %d%% %s trim %d rest %s, "
               "RS dz %d%% outer %d%% %s trim %d rest %s",
               prof->ls.deadzone_pct, prof->ls.outer_pct,
               dsplus_curve_name(prof->ls.curve), prof->ls.curve_adj,
               prof->ls.auto_drift ? "auto" : "fixed",
               prof->rs.deadzone_pct, prof->rs.outer_pct,
               dsplus_curve_name(prof->rs.curve), prof->rs.curve_adj,
               prof->rs.auto_drift ? "auto" : "fixed");
    DSPLUS_LOG("  L2 dz %d%% hair %d%% trig %s(%d,%d), R2 dz %d%% hair %d%% trig %s(%d,%d)",
               prof->l2.deadzone_pct, prof->l2.hair_pct,
               dsplus_trig_mode_name(prof->l2.mode), prof->l2.start_zone,
               prof->l2.strength,
               prof->r2.deadzone_pct, prof->r2.hair_pct,
               dsplus_trig_mode_name(prof->r2.mode), prof->r2.start_zone,
               prof->r2.strength);
}

/* ---- TV toast helper ----------------------------------------------------
 *
 * One line the player can read from the couch, keyed by pad so a burst of
 * slot changes on one controller rewrites the pending toast instead of
 * queueing a row of outdated names (dsplus_notify.h owns the coalescing).
 * Never called with a lock held: it only enqueues and returns.
 */
static void notify_profile(const dsplus_pad_ctx_t *p, int pad)
{
    dsplus_notify_send(pad, "%s [P%d]: Slot %d - %s", DSPLUS_NAME, pad + 1,
                       p->transform.slot, p->transform.profile.name);
}

/* v1.6: subtle 90 ms haptic confirmation pulse when the active slot changes.
 * Reuses the existing rumble_until_ms auto-stop path in service_live_output(). */
static void pulse_slot_switch(dsplus_pad_ctx_t *p)
{
    if (!p || !p->connected || !p->usb.open || p->usb.out_fd < 0)
        return;
    if (!dsplus_webui_slot_haptic_enabled())
        return;

    dsplus_hid_send_rumble(&p->usb, &p->transform.profile, 70, 140);
    p->rumble_until_ms = mono_ms() + 90u;
}

/* ---- Controller output (LEDs + adaptive triggers) ------------------------
 *
 * The player indicator is a five-LED ring and firmware lights 1-4 in the
 * standard pattern, so slot n shows player n+1. The lightbar colour and the
 * L2/R2 adaptive trigger effect come from the active profile and travel in the
 * same Output Report 0x02, so a slot switch changes all of them atomically in
 * one Interrupt OUT transfer. Only re-sent when the profile under the
 * controller changes, plus once per connect.
 */

/* One player indicator pattern per slot: firmware lights LEDs 1..4 in the
 * standard ring order, so slot n shows player n+1. Shared with the v1.4
 * preview path, which must not blank the ring while showing a lightbar and
 * trigger look. */
static const uint8_t k_player_masks[DSPLUS_PROFILE_SLOTS] = {
    0x04,   /* slot 0, outer ring only: player 1 */
    0x0A,   /* slot 1: player 2                 */
    0x15,   /* slot 2: player 3                 */
    0x1B    /* slot 3, all five: player 4       */
};

static void sync_controller_output(dsplus_ugen_t *usb, const dsplus_transform_t *t)
{
    int slot;

    if (!usb || !t || !usb->open || usb->out_fd < 0)
        return;

    slot = t->slot;
    if (slot < 0 || slot >= DSPLUS_PROFILE_SLOTS)
        slot = 0;

    dsplus_hid_set_output(usb, t->profile.led_r, t->profile.led_g,
                          t->profile.led_b, k_player_masks[slot],
                          &t->profile.l2, &t->profile.r2);
}

/* ---- v1.4 live output service -------------------------------------------
 *
 * Runs once per main-loop pass, on this thread, between two frame writes. It
 * drains the two queues POST /api/rumble and POST /api/preview fill and owns
 * every rumble deadline, so a pulse always stops even if the browser that
 * started it went away.
 */

static void service_live_output(dsplus_pad_ctx_t *pads)
{
    for (int i = 0; i < DSPLUS_MAX_PADS; i++) {
        dsplus_pad_ctx_t *p = &pads[i];
        uint8_t left = 0, right = 0;
        uint16_t ms = 0;
        dsplus_preview_t pv;
        uint64_t now = mono_ms();

        if (!p->connected)
            continue;

        if (dsplus_webui_take_preview(i, &pv)) {
            int slot = p->transform.slot;

            if (slot < 0 || slot >= DSPLUS_PROFILE_SLOTS)
                slot = 0;

            dsplus_hid_set_output(&p->usb, pv.r, pv.g, pv.b,
                                  k_player_masks[slot], &pv.l2, &pv.r2);
            DSPLUS_LOG("%s preview applied in RAM", p->tag);
        }

        if (dsplus_webui_take_rumble(i, &left, &right, &ms)) {
            dsplus_hid_send_rumble(&p->usb, &p->transform.profile, left, right);
            p->rumble_until_ms = now + (uint64_t)ms;
            DSPLUS_LOG("%s rumble L=%u R=%u for %u ms", p->tag,
                       (unsigned)left, (unsigned)right, (unsigned)ms);
        }

        /* Deadline reached (or a zero-length pulse): stop the motors once. The
         * pad keeps its lightbar and trigger effects, because the stop report
         * carries the profile's values along with valid rumble bytes. */
        if (p->rumble_until_ms && now >= p->rumble_until_ms) {
            p->rumble_until_ms = 0;
            if (p->usb.open && p->usb.out_fd >= 0)
                dsplus_hid_send_rumble(&p->usb, &p->transform.profile, 0, 0);
        }
    }
}

/* ---- Web UI telemetry ---------------------------------------------------
 *
 * The input loop owns the controller and the transform; the web UI thread only
 * ever receives a copy. Both helpers are plain field copies with no I/O, so
 * the shared lock is held for microseconds at most.
 */

static void telemetry_idle(dsplus_telemetry_t *tel)
{
    tel->connected = false;
    tel->drift_ready = false;
    tel->raw_lx = tel->raw_ly = 128;
    tel->raw_rx = tel->raw_ry = 128;
    tel->out_lx = tel->out_ly = 128;
    tel->out_rx = tel->out_ry = 128;
    tel->raw_l2 = tel->raw_r2 = 0;
    tel->out_l2 = tel->out_r2 = 0;
    tel->raw_buttons = 0;
    tel->out_buttons = 0;
    tel->edge_lb = tel->edge_rb = tel->edge_fn_l = tel->edge_fn_r = false;
    tel->battery_pct = 0;
    tel->battery_state = 3;
    tel->mute = false;
    tel->nvs_valid = false;
    tel->nvs_locked = false;
    tel->nvs_raw = 0;
    tel->touch_count = 0;
    tel->touch_x[0] = tel->touch_x[1] = 0;
    tel->touch_y[0] = tel->touch_y[1] = 0;
    for (int i = 0; i < 3; i++) {
        tel->gyro[i] = 0.0f;
        tel->accel[i] = 0.0f;
    }
    tel->poll_hz = 0;
    tel->test_lock = false;
    tel->test_lock_rem_ms = 0;
}

static void telemetry_frame(dsplus_telemetry_t *tel,
                            const dsplus_transform_t *t,
                            const dsplus_input_t *in,
                            const dsplus_pad_frame_t *frame,
                            uint64_t frames,
                            uint16_t poll_hz)
{
    tel->drift_ready = t->baseline_ready;
    tel->drift_lx = t->rest_lx;
    tel->drift_ly = t->rest_ly;
    tel->drift_rx = t->rest_rx;
    tel->drift_ry = t->rest_ry;

    tel->raw_lx = in->lx;
    tel->raw_ly = in->ly;
    tel->raw_rx = in->rx;
    tel->raw_ry = in->ry;
    tel->raw_l2 = in->l2;
    tel->raw_r2 = in->r2;
    tel->raw_buttons = dsplus_transform_raw_buttons(in);

    tel->out_lx = frame->left_stick_x;
    tel->out_ly = frame->left_stick_y;
    tel->out_rx = frame->right_stick_x;
    tel->out_ry = frame->right_stick_y;
    tel->out_l2 = frame->l2_analog;
    tel->out_r2 = frame->r2_analog;
    tel->out_buttons = frame->buttons;

    tel->edge_lb = in->left_paddle;
    tel->edge_rb = in->right_paddle;
    tel->edge_fn_l = in->fn1;
    tel->edge_fn_r = in->fn2;

    tel->battery_pct = in->battery_pct;
    tel->battery_state = in->battery_state;
    tel->mute = in->mute;

    /* v1.2: report exactly what was injected, so switching a passthrough off
     * in the UI visibly parks the mini pad and the motion readout. */
    tel->touch_count = frame->touch_count;
    tel->touch_x[0] = frame->touch_x[0];
    tel->touch_y[0] = frame->touch_y[0];
    tel->touch_x[1] = frame->touch_x[1];
    tel->touch_y[1] = frame->touch_y[1];
    for (int i = 0; i < 3; i++) {
        tel->gyro[i] = frame->gyro[i];
        tel->accel[i] = frame->accel[i];
    }

    tel->frames = frames;
    tel->poll_hz = poll_hz;
}

/* ---- Phase 3B: guided hardware calibration ------------------------------
 *
 * The web UI queues one step at a time; the input loop executes it here,
 * between two transform passes, so the 40 ms feature transactions never run on
 * the server thread. A permanent run unlocks NVS only for the step that needs
 * it, and the Finish step always checks the lock state and re-locks when it is
 * unlocked, even when the store itself failed: leaving the controller unlocked
 * is the one outcome that must never depend on a successful write.
 */

static void run_calibration(dsplus_pad_ctx_t *p, int pad, dsplus_cal_op_t op,
                            bool permanent)
{
    dsplus_ugen_t *usb = &p->usb;
    dsplus_transform_t *transform = &p->transform;
    dsplus_telemetry_t *tel = &p->tel;
    bool connected = p->connected;

    dsplus_nvs_status_t nvs;
    dsplus_cal_result_t res;
    bool nvs_read = false;
    bool ok = false;
    const char *stage = "idle";
    char msg[96];

    memset(&nvs, 0, sizeof(nvs));
    memset(&res, 0, sizeof(res));
    snprintf(msg, sizeof(msg), "%s", "request dropped");

    if (!connected || !usb->open) {
        snprintf(msg, sizeof(msg), "%s", "controller is not connected");
        goto out;
    }

    if (usb->pid != DSPLUS_PID_DUALSENSE) {
        snprintf(msg, sizeof(msg), "%s",
                 "Standard DualSense (054C:0CE6) only");
        goto out;
    }

    switch (op) {
    case DSPLUS_CAL_OP_CENTER_BEGIN:
    case DSPLUS_CAL_OP_RANGE_BEGIN: {
        uint8_t target = (op == DSPLUS_CAL_OP_CENTER_BEGIN)
                             ? DSPLUS_CAL_TARGET_CENTER
                             : DSPLUS_CAL_TARGET_RANGE;

        stage = (target == DSPLUS_CAL_TARGET_CENTER) ? "center" : "range";

        if (permanent) {
            nvs_read = true;
            if (dsplus_hid_nvs_unlock(usb, &nvs) != 0) {
                snprintf(msg, sizeof(msg),
                         "NVS unlock failed (%s), %s calibration not started",
                         nvs.valid ? (nvs.locked ? "still LOCKED" : "UNLOCKED")
                                   : "no status",
                         stage);
                break;
            }
        }

        ok = dsplus_hid_cal_step(usb, DSPLUS_CAL_CMD_BEGIN, target, &res) == 0;
        snprintf(msg, sizeof(msg), "%s", res.msg);

        /* A failed Begin after a permanent unlock must never leave NVS open:
         * re-lock right here and say whether that worked. */
        if (!ok && nvs_read) {
            if (dsplus_hid_nvs_lock(usb, &nvs) == 0)
                snprintf(msg, sizeof(msg), "%s, NVS re-locked", res.msg);
            else
                snprintf(msg, sizeof(msg), "%s, NVS re-lock FAILED", res.msg);
        }
        break;
    }

    case DSPLUS_CAL_OP_CENTER_SAMPLE:
        stage = "center";
        ok = dsplus_hid_cal_step(usb, DSPLUS_CAL_CMD_SAMPLE,
                                 DSPLUS_CAL_TARGET_CENTER, &res) == 0;
        snprintf(msg, sizeof(msg), "%s", res.msg);
        break;

    case DSPLUS_CAL_OP_CENTER_FINISH:
    case DSPLUS_CAL_OP_RANGE_FINISH: {
        uint8_t target = (op == DSPLUS_CAL_OP_CENTER_FINISH)
                             ? DSPLUS_CAL_TARGET_CENTER
                             : DSPLUS_CAL_TARGET_RANGE;

        stage = (target == DSPLUS_CAL_TARGET_CENTER) ? "center" : "range";

        ok = dsplus_hid_cal_step(usb, DSPLUS_CAL_CMD_STORE, target, &res) == 0;
        snprintf(msg, sizeof(msg), "%s", res.msg);

        /* One read-only status query, then a lock whenever the controller is
         * unlocked or this was a permanent run. */
        nvs_read = true;

        if (dsplus_hid_read_nvs_status(usb, &nvs) != 0) {
            ok = false;
            snprintf(msg, sizeof(msg),
                     "%s; NVS status unreadable, use Refresh NVS", res.msg);
            break;
        }

        if (permanent || !nvs.locked) {
            if (dsplus_hid_nvs_lock(usb, &nvs) != 0) {
                ok = false;
                snprintf(msg, sizeof(msg),
                         "%s; NVS re-lock FAILED, use Re-Lock NVS", res.msg);
                break;
            }
            snprintf(msg, sizeof(msg), "%s, %s", res.msg,
                     nvs.locked ? "NVS LOCKED" : "NVS still UNLOCKED");
        } else {
            snprintf(msg, sizeof(msg), "%s, NVS LOCKED", res.msg);
        }

        /* The stored centre is what the drift baseline was sampled against,
         * so a successful store restarts the software baseline: the live
         * canvases then show the newly calibrated centre immediately. */
        if (ok)
            dsplus_transform_restart_baseline(transform, mono_ms());
        break;
    }

    case DSPLUS_CAL_OP_NVS_LOCK:
        stage = "nvs";
        nvs_read = true;
        ok = dsplus_hid_nvs_lock(usb, &nvs) == 0;
        snprintf(msg, sizeof(msg), "%s",
                 ok ? (nvs.locked ? "NVS LOCKED" : "NVS still UNLOCKED")
                    : "NVS lock failed");
        break;

    case DSPLUS_CAL_OP_NVS_REFRESH:
        stage = "nvs";
        nvs_read = true;
        ok = dsplus_hid_read_nvs_status(usb, &nvs) == 0;
        snprintf(msg, sizeof(msg), "%s",
                 ok ? (nvs.locked ? "NVS LOCKED" : "NVS UNLOCKED")
                    : "NVS status read failed");
        break;

    default:
        snprintf(msg, sizeof(msg), "%s", "unknown calibration request");
        break;
    }

out:
    DSPLUS_LOG("%s cal %s: %s", p->tag, ok ? "ok" : "failed", msg);

    /* Only the outcomes worth a glance from the sofa: a stored calibration,
     * a lock change, or any failure. The wizard's per-step chatter (begin,
     * sample) is already in the web UI and does not need a toast each. */
    if (!ok || op == DSPLUS_CAL_OP_CENTER_FINISH ||
        op == DSPLUS_CAL_OP_RANGE_FINISH || op == DSPLUS_CAL_OP_NVS_LOCK)
        dsplus_notify_send(DSPLUS_NOTIFY_KEY_NONE,
                           "%s [P%d]: cal %s - %s", DSPLUS_NAME, pad + 1,
                           ok ? "ok" : "failed", msg);

    if (nvs_read) {
        tel->nvs_valid = nvs.valid;
        tel->nvs_locked = nvs.locked;
        tel->nvs_raw = nvs.raw;
    }

    /* Publish first: it copies the caller's snapshot wholesale, so the
     * calibration status has to be written by cal_done() after it. */
    dsplus_webui_publish_pad(pad, transform, tel);
    dsplus_webui_cal_done(pad, ok, stage, msg, nvs_read ? &nvs : NULL);
}

/* Pops at most one queued request and runs it on the pad it was queued for.
 * A request for a pad that is no longer connected is answered from here, with
 * the reason, instead of waiting for that pad's next packet. */
static void service_calibration(dsplus_pad_ctx_t *pads)
{
    bool permanent = false;
    dsplus_cal_op_t op = DSPLUS_CAL_OP_NONE;
    int pad = dsplus_webui_take_cal(&op, &permanent);

    if (pad < 0)
        return;

    run_calibration(&pads[pad], pad, op, permanent);
}

/* ---- One pad's input step ----------------------------------------------
 *
 * Reads at most one report from this pad's IN endpoint and runs everything
 * that follows from it. All of it is per-pad state, so a silent or stalling
 * endpoint only ever costs its own player a frame.
 *
 * Returns 1 when the caller must not block in poll() (a report was handled, a
 * disconnect was cleaned up, or the empty-read guard yielded), 0 when the
 * endpoint was simply empty, and -1 after a disconnect so the caller can force
 * an immediate rescan.
 */
static int pad_read_once(dsplus_pad_ctx_t *p, int pad)
{
    uint8_t report[DSPLUS_DS5_REPORT_LEN];
    dsplus_input_t input;
    dsplus_pad_frame_t frame;
    uint64_t now;
    int n = dsplus_ugen_read(&p->usb, report, sizeof(report));

    if (n < 0) {
        /* The node is gone: cable out, controller reset, or a USB stall. The
         * pad stays registered and goes neutral, so the system does not re-run
         * its controller assignment. */
        DSPLUS_LOG("%s usb read failed (errno=%d), closing ugen node",
                   p->tag, errno);

        /* v1.4: park the motors before the node goes, so an in-flight test
         * pulse cannot keep buzzing a controller that is already unplugging. */
        p->rumble_until_ms = 0;
        dsplus_hid_send_rumble(&p->usb, &p->transform.profile, 0, 0);

        dsplus_ugen_close(&p->usb);
        p->connected = false;
        p->piped = false;
        p->eagain_streak = 0;
        p->rate_logged = false;
        p->rate_start_ms = 0;
        p->rate_start_frames = 0;
        p->hz_win_ms = 0;
        p->hz_win_frames = 0;
        p->poll_hz = 0;
        p->test_lock = false;
        p->tl_combo_held = false;
        p->tl_combo_fired = false;
        p->last_idle_ms = 0;
        submit_neutral(p);
        telemetry_idle(&p->tel);
        dsplus_webui_publish_pad(pad, &p->transform, &p->tel);
        dsplus_webui_bump_rev();
        DSPLUS_LOG("%s virtual pad kept registered, reporting neutral input",
                   p->tag);
        dsplus_notify_send(DSPLUS_NOTIFY_KEY_NONE,
                           "%s [P%d]: %s disconnected", DSPLUS_NAME, pad + 1,
                           p->tel.model);
        return -1;
    }

    if (n == 0) {
        /* Nothing queued on the IN endpoint yet. A long run of empty reads
         * means ugen keeps waking us without data, so yield once to avoid
         * spinning; otherwise let the caller block in poll(). */
        if (++p->eagain_streak >= 8) {
            sleep_ms(1);
            p->eagain_streak = 0;
            return 1;
        }
        return 0;
    }

    /* Real data arrived, so the empty-read streak is over. */
    p->eagain_streak = 0;

    if (n < DSPLUS_DS5_REPORT_LEN) {
        /* A short report at the USB boundary is not a usable frame. Yield so a
         * misbehaving endpoint cannot spin this loop. */
        sleep_ms(DSPLUS_FRAME_MS);
        return 1;
    }

    if (dsplus_hid_parse(report, n, &input) != 0)
        return 1;

    now = mono_ms();

    /* v1.7: raw-USB Test Lock toggle combo (CREATE + OPTIONS hold 800 ms,
     * pre-remap, edge-triggered so holding longer never double-toggles). */
    if (input.create && input.options) {
        if (!p->tl_combo_held) {
            p->tl_combo_held = true;
            p->tl_combo_start_ms = now;
            p->tl_combo_fired = false;
        } else if (!p->tl_combo_fired &&
                   (now - p->tl_combo_start_ms >= DSPLUS_TEST_LOCK_HOLD_MS)) {
            p->tl_combo_fired = true;
            p->test_lock = !p->test_lock;
            if (p->test_lock)
                p->test_lock_last_activity_ms = now;
            pulse_slot_switch(p);
            dsplus_notify_send(DSPLUS_NOTIFY_KEY_NONE,
                               p->test_lock
                                   ? "%s [P%d]: Test Lock ON - input muted"
                                   : "%s [P%d]: Test Lock OFF - input live",
                               DSPLUS_NAME, pad + 1);
            DSPLUS_LOG("%s test_lock=%d (combo)", p->tag,
                       p->test_lock ? 1 : 0);
            dsplus_webui_bump_rev();
        }
    } else {
        p->tl_combo_held = false;
        p->tl_combo_fired = false;
    }

    {
        uint32_t raw_btns = dsplus_transform_raw_buttons(&input);
        if (p->test_lock) {
            int rl_x = p->transform.baseline_ready ? p->transform.rest_lx : 128;
            int rl_y = p->transform.baseline_ready ? p->transform.rest_ly : 128;
            int rr_x = p->transform.baseline_ready ? p->transform.rest_rx : 128;
            int rr_y = p->transform.baseline_ready ? p->transform.rest_ry : 128;
            bool active =
                abs((int)input.lx - rl_x) > 4 ||
                abs((int)input.ly - rl_y) > 4 ||
                abs((int)input.rx - rr_x) > 4 ||
                abs((int)input.ry - rr_y) > 4 ||
                input.l2 > 8 || input.r2 > 8 ||
                raw_btns != p->prev_raw_buttons ||
                input.touch_active[0] || input.touch_active[1];
            if (active)
                p->test_lock_last_activity_ms = now;
        }
        p->prev_raw_buttons = raw_btns;
    }

    if (dsplus_transform_apply(&p->transform, &input, now, &frame)) {
        log_profile(p);
        /* L3 + R3 (or the Edge shortcut) changed the profile: light it
         * immediately instead of on the next frame, and say so on the TV. */
        sync_controller_output(&p->usb, &p->transform);
        notify_profile(p, pad);
        pulse_slot_switch(p);
    }

    if (p->test_lock)
        submit_neutral(p);
    else
        submit_frame(p, &frame);

    p->frames++;
    if (p->hz_win_ms == 0) {
        p->hz_win_ms = now;
        p->hz_win_frames = p->frames;
    } else if (now - p->hz_win_ms >= 500) {
        uint64_t dt = now - p->hz_win_ms;
        uint64_t df = p->frames - p->hz_win_frames;
        uint64_t hz = (df * 1000u + dt / 2u) / dt;
        if (hz > 65535u)
            hz = 65535u;
        p->poll_hz = (uint16_t)hz;
        p->hz_win_ms = now;
        p->hz_win_frames = p->frames;
    }
    telemetry_frame(&p->tel, &p->transform, &input, &frame, p->frames, p->poll_hz);
    p->tel.test_lock = p->test_lock;
    if (p->test_lock) {
        uint64_t el = (now >= p->test_lock_last_activity_ms)
                          ? (now - p->test_lock_last_activity_ms)
                          : 0;
        p->tel.test_lock_rem_ms = (el >= DSPLUS_TEST_LOCK_IDLE_MS)
                                      ? 0u
                                      : (uint32_t)(DSPLUS_TEST_LOCK_IDLE_MS - el);
    } else {
        p->tel.test_lock_rem_ms = 0;
    }
    dsplus_webui_publish_pad(pad, &p->transform, &p->tel);

    if (!p->piped) {
        p->piped = true;
        p->rate_start_ms = now;
        p->rate_start_frames = p->frames;
        DSPLUS_LOG("%s piping input through the virtual pad", p->tag);
    }

    /* One measured-rate line per connection, two seconds in: proof of the real
     * endpoint cadence rather than an assumed one. */
    if (p->piped && !p->rate_logged && now - p->rate_start_ms >= 2000) {
        uint64_t elapsed = now - p->rate_start_ms;
        uint64_t df = p->frames - p->rate_start_frames;
        uint64_t hz = elapsed ? (df * 1000u) / elapsed : 0;

        DSPLUS_LOG("%s measured input rate: %llu Hz (%llu frames in %llu ms)",
                   p->tag, (unsigned long long)hz, (unsigned long long)df,
                   (unsigned long long)elapsed);
        p->rate_logged = true;
    }

    return 1;
}

/* Claims one unconnected pad's ugen node, skipping the node the other player
 * already owns, then brings that player up: virtual pad (player 2 only, and
 * only once), banner, output report and a fresh drift window. */
static void try_connect_pad(dsplus_pad_ctx_t *pads, int pad)
{
    dsplus_pad_ctx_t *p = &pads[pad];
    const char *taken = NULL;
    dsplus_nvs_status_t nvs;

    for (int j = 0; j < DSPLUS_MAX_PADS; j++) {
        if (j != pad && pads[j].connected) {
            taken = pads[j].usb.name;
            break;
        }
    }

    if (dsplus_ugen_open_excluding(&p->usb, taken) != 0)
        return;

    p->connected = true;
    p->piped = false;
    p->rumble_until_ms = 0;

    /* Fresh session: no streak, and the rate window starts from this connect. */
    p->eagain_streak = 0;
    p->rate_logged = false;
    p->rate_start_ms = 0;
    p->rate_start_frames = 0;
    p->hz_win_ms = 0;
    p->hz_win_frames = 0;
    p->poll_hz = 0;
    p->tel.poll_hz = 0;
    p->test_lock = false;
    p->tl_combo_held = false;
    p->tl_combo_fired = false;
    p->tel.test_lock = false;
    p->tel.test_lock_rem_ms = 0;

    /* Player 1 is already registered; player 2 claims its slot here, on the
     * first controller it ever sees, and keeps it across unplugs. */
    vpad_provision(pads, pad);

    dsplus_hid_reset();
    log_banner(p, &nvs);

    /* The controller forgets its lightbar state across a reconnect, so the
     * active profile is re-applied here. */
    sync_controller_output(&p->usb, &p->transform);

    p->tel.connected = true;
    p->tel.vid = p->usb.vid;
    p->tel.pid = p->usb.pid;
    snprintf(p->tel.model, sizeof(p->tel.model), "%s",
             dsplus_model_name(dsplus_hid_model_for(p->usb.pid)));
    snprintf(p->tel.firmware, sizeof(p->tel.firmware), "%s", p->fw_text);

    /* Read-only lock state, straight from the banner query: the UI shows it
     * until the next unplug. */
    p->tel.nvs_valid = nvs.valid;
    p->tel.nvs_locked = nvs.locked;
    p->tel.nvs_raw = nvs.raw;

    dsplus_webui_publish_pad(pad, &p->transform, &p->tel);
    dsplus_webui_bump_rev();

    DSPLUS_LOG("%s sampling resting drift for %d ms", p->tag,
               DSPLUS_DRIFT_SAMPLE_MS);
    dsplus_transform_restart_baseline(&p->transform, mono_ms());

    DSPLUS_LOG("%s virtual pad reused, no new slot registered", p->tag);

    dsplus_notify_send(DSPLUS_NOTIFY_KEY_NONE, "%s [P%d]: %s connected",
                       DSPLUS_NAME, pad + 1, p->tel.model);
}

static void service_testlock(dsplus_pad_ctx_t *pads, uint64_t now)
{
    for (int i = 0; i < DSPLUS_MAX_PADS; i++) {
        dsplus_pad_ctx_t *p = &pads[i];
        bool want = false;

        if (dsplus_webui_take_testlock(i, &want)) {
            p->test_lock = want;
            if (want) {
                p->test_lock_last_activity_ms = now;
                submit_neutral(p);
            }
            p->tel.test_lock = want;
            p->tel.test_lock_rem_ms = want ? DSPLUS_TEST_LOCK_IDLE_MS : 0;
            dsplus_webui_publish_pad(i, &p->transform, &p->tel);
            dsplus_webui_bump_rev();
        }

        if (p->test_lock) {
            uint64_t el = (now >= p->test_lock_last_activity_ms)
                              ? (now - p->test_lock_last_activity_ms)
                              : 0;
            if (el >= DSPLUS_TEST_LOCK_IDLE_MS) {
                p->test_lock = false;
                p->tel.test_lock = false;
                p->tel.test_lock_rem_ms = 0;
                dsplus_webui_publish_pad(i, &p->transform, &p->tel);
                dsplus_webui_bump_rev();
                DSPLUS_LOG("%s test_lock auto-unlocked (idle)", p->tag);
                dsplus_notify_send(DSPLUS_NOTIFY_KEY_NONE,
                                   "%s [P%d]: Test Lock auto-unlocked (idle)",
                                   DSPLUS_NAME, i + 1);
            } else {
                p->tel.test_lock_rem_ms =
                    (uint32_t)(DSPLUS_TEST_LOCK_IDLE_MS - el);
            }
        }
    }
}

#ifdef _WIN32
int main(int argc, char **argv)
#else
int main(void)
#endif
{
    dsplus_pad_ctx_t pads[DSPLUS_MAX_PADS];
    dsplus_pad_ctx_t *p1 = &pads[0];
    dsplus_pad_ctx_t *p2 = &pads[1];
    uint64_t last_scan_ms = 0;
#ifdef _WIN32
    uint16_t win_port = DSPLUS_WEBUI_PORT;
    bool win_lan = false;
    bool win_open_browser = true;

    for (int a = 1; a < argc; a++) {
        if (strcmp(argv[a], "--version") == 0) {
            printf("%s %s (Windows PC Edition)\n", DSPLUS_NAME, DSPLUS_VERSION);
            return 0;
        } else if (strcmp(argv[a], "--help") == 0 || strcmp(argv[a], "-h") == 0) {
            printf("Usage: DualSensePlus.exe [--port N] [--lan] [--no-browser] [--data-dir PATH] [--version]\n");
            return 0;
        } else if (strcmp(argv[a], "--lan") == 0) {
            win_lan = true;
        } else if (strcmp(argv[a], "--no-browser") == 0) {
            win_open_browser = false;
        } else if (strcmp(argv[a], "--port") == 0 && a + 1 < argc) {
            long pv = strtol(argv[++a], NULL, 10);
            if (pv > 0 && pv <= 65535)
                win_port = (uint16_t)pv;
        } else if (strcmp(argv[a], "--data-dir") == 0 && a + 1 < argc) {
            dsplus_set_data_dir(argv[++a]);
        }
    }
    dsplus_webui_configure(win_port, win_lan);
    timeBeginPeriod(1);
    SetConsoleCtrlHandler(on_win_console_ctrl, TRUE);
#endif

    memset(pads, 0, sizeof(pads));

    for (int i = 0; i < DSPLUS_MAX_PADS; i++) {
        dsplus_pad_ctx_t *p = &pads[i];

        p->tag = i == 0 ? "p1" : "p2";
        p->vpad_user = i == 0 ? DSPLUS_VPAD_USER_P1 : DSPLUS_VPAD_USER_P2;

        /* -1, not 0: fd 0 is a real descriptor on this platform. */
        p->usb.ctl_fd = p->usb.in_fd = p->usb.out_fd = -1;
        dsplus_vpad_init(&p->vpad);
        dsplus_transform_init(&p->transform);
        p->transform.tag = p->tag;

        memset(&p->tel, 0, sizeof(p->tel));
        telemetry_idle(&p->tel);
        snprintf(p->tel.model, sizeof(p->tel.model), "%s", "unknown");
        snprintf(p->tel.firmware, sizeof(p->tel.firmware), "%s", "-");
        snprintf(p->tel.cal_stage, sizeof(p->tel.cal_stage), "%s", "idle");
        snprintf(p->tel.cal_msg, sizeof(p->tel.cal_msg), "%s",
                 "no calibration request yet");
        /* Nothing has failed before the first request. */
        p->tel.cal_ok = true;
        /* No /dev/hid handle before vpad_provision() resolves a user. */
        p->tel.vpad_user = p->vpad_user;
        p->tel.vpad_handle = -1;
        snprintf(p->fw_text, sizeof(p->fw_text), "%s", "unavailable");
    }

    /* Player 2 cycles its own profile but must never rewrite the persisted
     * startup slot, which belongs to player 1. */
    p2->transform.persist_active = false;

    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);

    /* Logging first: everything below, including a refusal to start, has to
     * be visible in the file and on the socket. */
    dsplus_log_open();

    DSPLUS_LOG("=== %s ===", DSPLUS_NAME);
    DSPLUS_LOG("phase 1a: profiles + per-stick/trigger tuning + vpad bridge");
    DSPLUS_LOG("data dir %s/ (log %s)", DSPLUS_DATA_DIR, DSPLUS_LOG_PATH);

    if (check_instance() != 0) {
        DSPLUS_LOG("exiting: another instance owns the controller");
        dsplus_log_close();
        return 1;
    }

    if (dsplus_profile_ensure() != 0)
        DSPLUS_LOG("profiles: %s unusable, running on built-in defaults",
                   DSPLUS_PROFILE_DIR);

    /* Toasts come up before anything can want one: the settings file lives in
     * the data dir the call above just created. A failure only costs the TV
     * notifications, so it is logged and otherwise ignored. */
    dsplus_notify_init();

    dsplus_transform_load_profile(&p1->transform, dsplus_profile_active_load());
    dsplus_transform_load_profile(&p2->transform, 0);
    log_profile(p1);
    log_profile(p2);

    /* The web UI reads every slot once at start, so it is started after the
     * profile directory exists and before the first controller is waited for:
     * a phone can already tune while nothing is plugged in. */
    if (dsplus_webui_start() == 0) {
        dsplus_webui_publish_pad(0, &p1->transform, &p1->tel);
        dsplus_webui_publish_pad(1, &p2->transform, &p2->tel);

        /* The one toast that says "the payload is up and reachable" - sent
         * only once the server thread owns the port, so the address it prints
         * is already answering. */
        dsplus_notify_send(DSPLUS_NOTIFY_KEY_NONE,
                           "%s %s Ready\nWeb UI: port %d", DSPLUS_NAME,
                           DSPLUS_VERSION, (int)DSPLUS_WEBUI_PORT);
#ifdef _WIN32
        if (win_open_browser) {
            char url[64];
            snprintf(url, sizeof(url), "http://127.0.0.1:%u", (unsigned)win_port);
            ShellExecuteA(NULL, "open", url, NULL, NULL, SW_SHOWNORMAL);
        }
#endif
    } else {
        DSPLUS_LOG("webui: not started, tuning stays file-only");
    }

    DSPLUS_LOG("drift sample %d ms, idle frames every %d ms",
               DSPLUS_DRIFT_SAMPLE_MS, DSPLUS_IDLE_SUBMIT_MS);
    DSPLUS_LOG("profile cycle combo: hold %s for %d ms (masked from pad output)",
               DSPLUS_PROFILE_COMBO_NAME, DSPLUS_PROFILE_HOLD_MS);
    DSPLUS_LOG("edge shortcut: Fn + Triangle/Circle/Cross/Square jumps to slot "
               "1/2/3/4 (face press masked from pad output)");

    if (dsplus_vpad_open(&p1->vpad) != 0) {
        DSPLUS_LOG("fatal: /dev/hid unavailable");
        clear_pid_file();
        dsplus_log_close();
        return 1;
    }

    /* Player 1 is registered once, before a controller is even attached, so
     * the system sees a single stable slot for the lifetime of the payload.
     * Player 2 registers its slot the first time a second controller shows
     * up (vpad_provision() in the scan below). */
    vpad_provision(pads, 0);

    DSPLUS_LOG("waiting for a USB DualSense (VID %04X), up to two players...",
               DSPLUS_VID);

    while (!g_stop && !dsplus_webui_shutdown_requested()) {
        uint64_t now = mono_ms();
#ifndef _WIN32
        struct pollfd pfds[DSPLUS_MAX_PADS];
#endif
        int pf_pad[DSPLUS_MAX_PADS];
        int nfds = 0;
        bool yielded = false;

        /* Anything the web UI queued (slot switch, saved profile) lands here,
         * at a safe point between two transform passes, for both players. A
         * slot switch or an edit of a running profile changes what that
         * controller should be showing, so its LEDs are pushed once from here
         * instead of on every frame. The comparison is on a copy, because
         * sync_pad() may replace the whole profile in place. */
        for (int i = 0; i < DSPLUS_MAX_PADS; i++) {
            dsplus_pad_ctx_t *p = &pads[i];
            dsplus_profile_t before = p->transform.profile;
            int prev_slot = p->transform.slot;

            dsplus_webui_sync_pad(i, &p->transform);

            if (p->transform.slot != prev_slot ||
                memcmp(&before, &p->transform.profile, sizeof(before)) != 0)
                sync_controller_output(&p->usb, &p->transform);

            /* POST /api/select is the third way to change slot (besides
             * L3 + R3 and the Edge shortcut), so it toasts the same way. An
             * edited profile on the current slot is not a switch and stays
             * silent. */
            if (p->transform.slot != prev_slot) {
                notify_profile(p, i);
                pulse_slot_switch(p);
            }
        }

        /* One queued hardware calibration step (Phase 3B), run on the pad it
         * was queued for so the 40 ms feature transactions stay off the web
         * UI thread. */
        service_calibration(pads);

        /* A pad re-attach requested from the web UI (POST /api/rebind): the
         * kernel devices are only ever touched from here. */
        service_rebind(pads);

        /* v1.4 rumble pulses and RAM-only output previews: same rule, the USB
         * endpoint is only ever written from this thread. */
        service_live_output(pads);

        /* v1.7 per-pad hardware Test Lock queue and 15 s idle failsafe. */
        service_testlock(pads, now);

        /* Both pads keep reporting while their controller is away: a silent
         * slot is what makes the system think the pad went away. */
        for (int i = 0; i < DSPLUS_MAX_PADS; i++) {
            dsplus_pad_ctx_t *p = &pads[i];

            if (p->connected)
                continue;

            if (now - p->last_idle_ms >= DSPLUS_IDLE_SUBMIT_MS) {
                p->last_idle_ms = now;
                submit_neutral(p);
                dsplus_webui_publish_pad(i, &p->transform, &p->tel);
            }
        }

        /* Rescan for a missing player. The node the other player owns is
         * skipped without being rejected, so it stays a candidate next time. */
        if (now - last_scan_ms >= DSPLUS_SCAN_INTERVAL_MS) {
            last_scan_ms = now;

            for (int i = 0; i < DSPLUS_MAX_PADS; i++) {
                if (!pads[i].connected)
                    try_connect_pad(pads, i);
            }
        }

        for (int i = 0; i < DSPLUS_MAX_PADS; i++) {
            if (!pads[i].connected)
                continue;

            pf_pad[nfds] = i;
#ifndef _WIN32
            pfds[nfds].fd = pads[i].usb.in_fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
#endif
            nfds++;
        }

        /* No controller at all: sleep instead of spinning, so the scan above
         * still runs on time. */
        if (nfds == 0) {
            sleep_ms(10);
            continue;
        }

        /* Drain every pad that has data before blocking: one player's burst
         * must never delay the other player's frame. */
        for (int k = 0; k < nfds; k++) {
            int rc = pad_read_once(&pads[pf_pad[k]], pf_pad[k]);

            /* An unplugged pad gets a rescan on the next pass. */
            if (rc < 0)
                last_scan_ms = 0;
            if (rc != 0)
                yielded = true;
        }

        /* Block only when nothing moved: this is what lets both endpoints
         * deliver at their own rate (~500/1000 Hz) instead of being throttled
         * to a fixed frame delay. */
#ifdef _WIN32
        if (!yielded)
            sleep_ms(1);
#else
        if (!yielded &&
            poll(pfds, (nfds_t)nfds, DSPLUS_INPUT_POLL_MS) == 0) {
            for (int k = 0; k < nfds; k++)
                pads[pf_pad[k]].eagain_streak = 0;
        }
#endif
    }

    DSPLUS_LOG("shutdown requested, frames forwarded: p1 %llu, p2 %llu",
               (unsigned long long)p1->frames,
               (unsigned long long)p2->frames);

    /* v1.4/v1.7: never leave a test pulse or test lock active past shutdown. */
    for (int i = 0; i < DSPLUS_MAX_PADS; i++) {
        pads[i].test_lock = false;
        pads[i].rumble_until_ms = 0;
        if (pads[i].connected)
            dsplus_hid_send_rumble(&pads[i].usb, &pads[i].transform.profile,
                                   0, 0);
    }

    dsplus_notify_send(DSPLUS_NOTIFY_KEY_NONE, "%s Stopped", DSPLUS_NAME);

    dsplus_webui_stop();
    dsplus_vpad_close(&p1->vpad);
    dsplus_vpad_close(&p2->vpad);
    dsplus_ugen_close(&p1->usb);
    dsplus_ugen_close(&p2->usb);
    clear_pid_file();

    /* Last thing that can take time: drain the queue (one "Stopped" at most)
     * within its own 150 ms window, then join. Exit never waits on the
     * notification service beyond that. */
    dsplus_notify_shutdown();

    DSPLUS_LOG("%s stopped", DSPLUS_NAME);
    dsplus_log_close();
#ifdef _WIN32
    timeEndPeriod(1);
#endif

    return 0;
}
