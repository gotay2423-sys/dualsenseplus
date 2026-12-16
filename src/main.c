/*
 * DualSensePlus+ - Phase 0.5 proof of concept.
 *
 * Owns the USB DualSense through ugen, reports the controller's identity,
 * firmware and read-only NVS lock state once per connect, and forwards live
 * input through a /dev/hid virtual pad with a drift deadzone and an optional
 * Cross/Circle remap.
 *
 * The virtual pad is registered exactly once, at start-up, and lives for the
 * whole process: unplugging the cable makes it report neutral frames instead
 * of disappearing, so the system never re-opens the "who is using this
 * controller" picker and never shows a second slot.
 *
 * Deliberately absent: any NVS unlock, any calibration write, any game hook,
 * any libScePad patching.
 */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "ds5_hid.h"
#include "dsplus_config.h"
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

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);
}

static void sleep_ms(int ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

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

static int check_instance(void)
{
    char buf[32];
    long self = (long)getpid();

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

/* ---- Virtual pad -------------------------------------------------------- */

static int g_submit_failures;

/* A failed insert is usually transient; only a sustained run of failures
 * means the kernel dropped the pad. Re-registering first removes the old
 * handle, so a recovery never leaves two devices behind. */
static void submit_frame(const dsplus_pad_frame_t *frame)
{
    /* Nothing registered: a failed insert here would be counted as a pad
     * failure and trigger a re-register loop, so do not even try. */
    if (!dsplus_vpad_is_active())
        return;

    if (dsplus_vpad_submit(frame) == 0) {
        g_submit_failures = 0;
        return;
    }

    g_submit_failures++;
    if (g_submit_failures == 1)
        DSPLUS_LOG("vpad submit failed errno=%d", errno);

    if (g_submit_failures < DSPLUS_VPAD_MAX_FAILURES)
        return;

    DSPLUS_LOG("vpad submit failed %d times, re-registering the pad", g_submit_failures);
    dsplus_vpad_destroy();
    dsplus_vpad_create(DSPLUS_VPAD_USER);
    g_submit_failures = 0;
}

static void submit_neutral(void)
{
    dsplus_pad_frame_t idle;

    memset(&idle, 0, sizeof(idle));
    idle.left_stick_x  = 128;
    idle.left_stick_y  = 128;
    idle.right_stick_x = 128;
    idle.right_stick_y = 128;

    submit_frame(&idle);
}

/* ---- Connect banner ----------------------------------------------------- */

static void log_banner(dsplus_ugen_t *usb, char *fw_text, size_t fw_cap)
{
    dsplus_model_t model = dsplus_hid_model_for(usb->pid);
    dsplus_fw_info_t fw;
    dsplus_nvs_status_t nvs;

    DSPLUS_LOG("-----------------------------------------------");
    DSPLUS_LOG("%s phase 1a online", DSPLUS_NAME);
    DSPLUS_LOG("ugen     /dev/usb/%s.0 (HID iface %d, IN ep%d, OUT %s%d)",
               usb->name, usb->iface, usb->in_ep,
               usb->out_fd >= 0 ? "ep" : "none ",
               usb->out_fd >= 0 ? usb->out_ep : 0);
    DSPLUS_LOG("VID:PID  %04X:%04X", usb->vid, usb->pid);
    DSPLUS_LOG("model    %s", dsplus_model_name(model));

    if (dsplus_hid_read_fw_info(usb, &fw) == 0) {
        snprintf(fw_text, fw_cap, "%02X.%02X.%04X",
                 (unsigned)((fw.fw_version >> 24) & 0xFF),
                 (unsigned)((fw.fw_version >> 16) & 0xFF),
                 (unsigned)(fw.fw_version & 0xFFFF));

        DSPLUS_LOG("firmware %02X.%02X.%04X build %s %s hw 0x%08X update 0x%04X",
                   (unsigned)((fw.fw_version >> 24) & 0xFF),
                   (unsigned)((fw.fw_version >> 16) & 0xFF),
                   (unsigned)(fw.fw_version & 0xFFFF),
                   fw.build_date, fw.build_time,
                   (unsigned)fw.hw_version, (unsigned)fw.update_version);
    } else {
        snprintf(fw_text, fw_cap, "%s", "unavailable");
        DSPLUS_LOG("firmware unavailable (control transfer failed)");
    }

#if DSPLUS_ENABLE_NVS_STATUS
    if (dsplus_hid_read_nvs_status(usb, &nvs) == 0) {
        DSPLUS_LOG("NVS      %s (0x%08X)", nvs.locked ? "LOCKED" : "UNLOCKED",
                   (unsigned)nvs.raw);
    } else {
        DSPLUS_LOG("NVS      unknown (read-only status query failed)");
    }
#else
    (void)nvs;
    DSPLUS_LOG("NVS      status query disabled in this build (no SET_REPORT)");
#endif

    DSPLUS_LOG("guardrail NVS writes disabled, no unlock code present");
    DSPLUS_LOG("-----------------------------------------------");
}

/* One profile in the log: the slot line is what a live test greps for, the
 * detail line carries the tuning that is actually in force. */
static void log_profile(const dsplus_transform_t *t)
{
    const dsplus_profile_t *p = &t->profile;

    DSPLUS_LOG("profile=%d (%s)", t->slot, p->name);
    DSPLUS_LOG("  LS dz %d%% outer %d%% %s trim %d rest %s, "
               "RS dz %d%% outer %d%% %s trim %d rest %s",
               p->ls.deadzone_pct, p->ls.outer_pct,
               dsplus_curve_name(p->ls.curve), p->ls.curve_adj,
               p->ls.auto_drift ? "auto" : "fixed",
               p->rs.deadzone_pct, p->rs.outer_pct,
               dsplus_curve_name(p->rs.curve), p->rs.curve_adj,
               p->rs.auto_drift ? "auto" : "fixed");
    DSPLUS_LOG("  L2 dz %d%% hair %d%%, R2 dz %d%% hair %d%%",
               p->l2.deadzone_pct, p->l2.hair_pct,
               p->r2.deadzone_pct, p->r2.hair_pct);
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
}

static void telemetry_frame(dsplus_telemetry_t *tel,
                            const dsplus_transform_t *t,
                            const dsplus_input_t *in,
                            const dsplus_pad_frame_t *frame,
                            uint64_t frames)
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

    tel->frames = frames;
}

int main(void)
{
    dsplus_ugen_t usb;
    dsplus_transform_t transform;
    dsplus_input_t input;
    dsplus_pad_frame_t frame;
    uint8_t report[DSPLUS_DS5_REPORT_LEN];

    dsplus_telemetry_t tel;
    char fw_text[24];

    bool connected = false;
    bool piped = false;
    uint64_t last_scan_ms = 0;
    uint64_t last_idle_ms = 0;
    uint64_t frames = 0;

    memset(&usb, 0, sizeof(usb));
    usb.ctl_fd = usb.in_fd = usb.out_fd = -1;

    dsplus_transform_init(&transform);

    memset(&tel, 0, sizeof(tel));
    telemetry_idle(&tel);
    snprintf(tel.model, sizeof(tel.model), "%s", "unknown");
    snprintf(tel.firmware, sizeof(tel.firmware), "%s", "-");
    snprintf(fw_text, sizeof(fw_text), "%s", "unavailable");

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

    dsplus_transform_load_profile(&transform, dsplus_profile_active_load());
    log_profile(&transform);

    /* The web UI reads every slot once at start, so it is started after the
     * profile directory exists and before the first controller is waited for:
     * a phone can already tune while nothing is plugged in. */
    if (dsplus_webui_start() == 0)
        dsplus_webui_publish(&transform, &tel);
    else
        DSPLUS_LOG("webui: not started, tuning stays file-only");

    DSPLUS_LOG("drift sample %d ms, idle frames every %d ms",
               DSPLUS_DRIFT_SAMPLE_MS, DSPLUS_IDLE_SUBMIT_MS);
    DSPLUS_LOG("profile cycle combo: hold %s for %d ms (masked from pad output)",
               DSPLUS_PROFILE_COMBO_NAME, DSPLUS_PROFILE_HOLD_MS);

    if (dsplus_vpad_open() != 0) {
        DSPLUS_LOG("fatal: /dev/hid unavailable");
        clear_pid_file();
        dsplus_log_close();
        return 1;
    }

    /* Register once, before a controller is even attached, so the system sees
     * a single stable slot for the lifetime of the payload. */
    if (dsplus_vpad_create(DSPLUS_VPAD_USER) != 0) {
        DSPLUS_LOG("virtual pad unavailable, input will run blind");
    } else {
        submit_neutral();
        DSPLUS_LOG("virtual pad is persistent: it survives USB unplug and reconnect");
    }

    DSPLUS_LOG("waiting for a USB DualSense (VID %04X)...", DSPLUS_VID);

    while (!g_stop) {
        uint64_t now = mono_ms();

        /* Anything the web UI queued (slot switch, saved profile) lands here,
         * at a safe point between two transform passes. */
        dsplus_webui_sync(&transform);

        if (!connected) {
            /* Keep the registered pad alive and neutral while no controller
             * is attached: a silent slot is what makes the system think the
             * pad went away. */
            if (now - last_idle_ms >= DSPLUS_IDLE_SUBMIT_MS) {
                last_idle_ms = now;
                submit_neutral();
                dsplus_webui_publish(&transform, &tel);
            }

            if (now - last_scan_ms >= DSPLUS_SCAN_INTERVAL_MS) {
                last_scan_ms = now;

                if (dsplus_ugen_open(&usb) == 0) {
                    connected = true;
                    piped = false;

                    dsplus_hid_reset();
                    log_banner(&usb, fw_text, sizeof(fw_text));

                    tel.connected = true;
                    tel.vid = usb.vid;
                    tel.pid = usb.pid;
                    snprintf(tel.model, sizeof(tel.model), "%s",
                             dsplus_model_name(dsplus_hid_model_for(usb.pid)));
                    snprintf(tel.firmware, sizeof(tel.firmware), "%s", fw_text);
                    dsplus_webui_publish(&transform, &tel);

                    DSPLUS_LOG("sampling resting drift for %d ms",
                               DSPLUS_DRIFT_SAMPLE_MS);
                    dsplus_transform_restart_baseline(&transform, mono_ms());

                    DSPLUS_LOG("virtual pad reused, no new slot registered");
                }
            }

            sleep_ms(10);
            continue;
        }

        int n = dsplus_ugen_read(&usb, report, sizeof(report));

        if (n < 0) {
            /* The node is gone: cable out, controller reset, or a USB stall.
             * The pad stays registered and goes neutral, so the system does
             * not re-run its controller assignment. */
            DSPLUS_LOG("usb read failed (errno=%d), closing ugen node", errno);
            dsplus_ugen_close(&usb);
            connected = false;
            piped = false;
            last_scan_ms = 0;
            last_idle_ms = 0;
            submit_neutral();
            telemetry_idle(&tel);
            dsplus_webui_publish(&transform, &tel);
            DSPLUS_LOG("virtual pad kept registered, reporting neutral input");
            continue;
        }

        if (n == 0) {
            sleep_ms(DSPLUS_FRAME_MS);
            continue;
        }

        if (n < DSPLUS_DS5_REPORT_LEN) {
            /* A short report at the USB boundary is not a usable frame. Yield
             * so a misbehaving endpoint cannot spin this loop. */
            sleep_ms(DSPLUS_FRAME_MS);
            continue;
        }

        if (dsplus_hid_parse(report, n, &input) != 0)
            continue;

        if (dsplus_transform_apply(&transform, &input, now, &frame))
            log_profile(&transform);

        submit_frame(&frame);

        frames++;
        telemetry_frame(&tel, &transform, &input, &frame, frames);
        dsplus_webui_publish(&transform, &tel);

        if (!piped) {
            piped = true;
            DSPLUS_LOG("piping input through the virtual pad");
        }
    }

    DSPLUS_LOG("shutdown requested, frames forwarded: %llu",
               (unsigned long long)frames);

    dsplus_webui_stop();
    dsplus_vpad_close();
    dsplus_ugen_close(&usb);
    clear_pid_file();

    DSPLUS_LOG("%s stopped", DSPLUS_NAME);
    dsplus_log_close();

    return 0;
}
