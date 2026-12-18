/*
 * DualSensePlus+ - v1.1a on-screen (TV) toast notifications.
 *
 * One worker thread owns every call into the notification service; the rest of
 * the process only ever touches a small bounded queue. See dsplus_notify.h for
 * the threading contract and the settings file.
 */

#include "dsplus_notify.h"
#include "dsplus_config.h"

#ifdef _WIN32

#include <stdarg.h>
#include <stdio.h>

static bool g_win_notify_enabled = true;

int dsplus_notify_init(void)
{
    g_win_notify_enabled = true;
    return 0;
}

void dsplus_notify_shutdown(void)
{
}

void dsplus_notify_send(int key, const char *fmt, ...)
{
    char buf[DSPLUS_NOTIFY_TEXT_MAX];
    va_list ap;

    (void)key;
    if (!g_win_notify_enabled || !fmt)
        return;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    DSPLUS_LOG("notify: %s", buf);
}

void dsplus_notify_test(void)
{
    DSPLUS_LOG("notify: %s Test Toast", DSPLUS_NAME);
}

void dsplus_notify_set_enabled(bool on)
{
    g_win_notify_enabled = on;
}

bool dsplus_notify_is_enabled(void)
{
    return g_win_notify_enabled;
}

#else /* PS5 */

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

/* ---- Notification ABI ---------------------------------------------------
 *
 * Verified against ps5-payload-sdk/samples/hello_world/main.c: the request is a
 * 3120-byte struct whose first 45 bytes are unused and whose message field is
 * 3075 bytes. It is always zeroed first and passed with the exact struct size,
 * with user id 0 and flags 0. A return value below zero is a failure the
 * caller can only log: nothing here is on a path that must succeed.
 */
typedef struct {
    char useless1[45];
    char message[3075];
} dsplus_notify_request_t;

int sceKernelSendNotificationRequest(int, dsplus_notify_request_t *, size_t, int);

/* ---- Queue -------------------------------------------------------------- */

typedef struct {
    char     text[DSPLUS_NOTIFY_TEXT_MAX];
    int      key;               /* coalescing group, DSPLUS_NOTIFY_KEY_NONE */
    uint64_t stamp_ms;          /* monotonic, for the coalescing window      */
} dsplus_notify_entry_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cond = PTHREAD_COND_INITIALIZER;
static pthread_t       g_thread;

/* Ring buffer; g_head is the oldest entry, g_count is how many are live. */
static dsplus_notify_entry_t g_queue[DSPLUS_NOTIFY_QUEUE];
static int      g_head;
static int      g_count;

static bool     g_enabled = true;
static bool     g_running;              /* worker thread exists             */
static bool     g_stop;                 /* worker must drain and exit       */
static uint64_t g_stop_deadline_ms;     /* hard end of the shutdown flush   */

static uint64_t now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);
}

/* ---- Settings: /data/dualsenseplus/settings.cfg -------------------------
 *
 * Same plain key=value text as the profile files, with exactly one key today.
 * A rewrite keeps every other line (so a hand-added or future key survives an
 * off/on toggle from the UI) and replaces or appends ours. Every failure is
 * non-fatal: the in-memory flag is what the running process uses.
 */

#define SETTINGS_KEY "toasts_enabled"

static bool setting_truthy(const char *val)
{
    return strcmp(val, "1") == 0 || strcasecmp(val, "true") == 0 ||
           strcasecmp(val, "on") == 0 || strcasecmp(val, "yes") == 0;
}

static void settings_load(void)
{
    char buf[512];
    int fd = open(DSPLUS_SETTINGS_PATH, O_RDONLY);

    if (fd < 0)
        return;

    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);

    if (n <= 0)
        return;

    buf[n] = '\0';

    char *p = buf;
    while (*p) {
        char *eol = p;
        size_t len;
        const size_t klen = sizeof(SETTINGS_KEY) - 1;

        while (*eol && *eol != '\r' && *eol != '\n')
            eol++;

        len = (size_t)(eol - p);

        if (len > klen && strncasecmp(p, SETTINGS_KEY, klen) == 0 &&
            p[klen] == '=') {
            char val[16];
            const char *v = p + klen + 1;
            size_t vlen = len - klen - 1;

            while (vlen > 0 && (v[vlen - 1] == ' ' || v[vlen - 1] == '\t'))
                vlen--;
            while (vlen > 0 && (*v == ' ' || *v == '\t')) {
                v++;
                vlen--;
            }

            if (vlen >= sizeof(val))
                vlen = sizeof(val) - 1;

            memcpy(val, v, vlen);
            val[vlen] = '\0';

            g_enabled = setting_truthy(val);
            return;
        }

        p = (*eol == '\r' && eol[1] == '\n') ? eol + 2 : eol + 1;
        if (*eol == '\0')
            break;
    }
}

static void settings_save(bool on)
{
    char in[1024];
    char out[1024];
    char line[32];
    size_t olen = 0;
    const size_t klen = sizeof(SETTINGS_KEY) - 1;
    ssize_t n = -1;

    int fd = open(DSPLUS_SETTINGS_PATH, O_RDONLY);
    if (fd >= 0) {
        n = read(fd, in, sizeof(in) - 1);
        close(fd);
    }

    if (n > 0) {
        in[n] = '\0';

        char *p = in;
        while (*p) {
            char *eol = p;
            size_t len;

            while (*eol && *eol != '\r' && *eol != '\n')
                eol++;

            len = (size_t)(eol - p);

            if (len > 0 &&
                !(len > klen && strncasecmp(p, SETTINGS_KEY, klen) == 0 &&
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

    int ll = snprintf(line, sizeof(line), SETTINGS_KEY "=%d\n", on ? 1 : 0);
    if (ll > 0 && olen + (size_t)ll < sizeof(out)) {
        memcpy(out + olen, line, (size_t)ll);
        olen += (size_t)ll;
    }

    fd = open(DSPLUS_SETTINGS_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) {
        DSPLUS_LOG("notify: cannot write %s errno=%d", DSPLUS_SETTINGS_PATH,
                   errno);
        return;
    }

    ssize_t ignored = write(fd, out, olen);
    (void)ignored;
    close(fd);
}

/* ---- Worker ------------------------------------------------------------- */

/* The only place the notification service is ever called. Runs on the worker
 * thread with no lock held, so a slow service can delay the next toast but
 * never an input frame. */
static void notification_send(const char *text)
{
    dsplus_notify_request_t req;

    memset(&req, 0, sizeof(req));
    snprintf(req.message, sizeof(req.message), "%s", text);

    int rc = sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);

    if (rc < 0)
        DSPLUS_LOG("notify: notification request failed rc=0x%08X",
                   (unsigned)rc);
}

/* Call with the lock held. */
static int queue_pop_locked(dsplus_notify_entry_t *out)
{
    if (g_count == 0)
        return 0;

    *out = g_queue[g_head];
    g_head = (g_head + 1) % DSPLUS_NOTIFY_QUEUE;
    g_count--;
    return 1;
}

static void *notify_thread(void *arg)
{
    (void)arg;

    for (;;) {
        dsplus_notify_entry_t job;
        bool have = false;
        bool stopping = false;

        pthread_mutex_lock(&g_lock);

        for (;;) {
            if (g_count > 0) {
                have = true;
                stopping = g_stop;
                break;
            }
            if (g_stop)
                break;

            pthread_cond_wait(&g_cond, &g_lock);
        }

        if (!have) {
            pthread_mutex_unlock(&g_lock);
            break;
        }

        /* A shutdown flush gets DSPLUS_NOTIFY_FLUSH_MS in total. Anything left
         * after that is dropped: stopping must not depend on the notification
         * service answering. */
        if (stopping && now_ms() >= g_stop_deadline_ms) {
            g_head = 0;
            g_count = 0;
            pthread_mutex_unlock(&g_lock);
            DSPLUS_LOG("notify: flush window closed, dropping queued toasts");
            break;
        }

        queue_pop_locked(&job);
        pthread_mutex_unlock(&g_lock);

        notification_send(job.text);
    }

    return NULL;
}

/* Call with the lock held. */
static void enqueue_locked(int key, const char *text, bool forced)
{
    uint64_t now;

    if ((!forced && !g_enabled) || !g_running)
        return;

    now = now_ms();

    /* Coalesce: rewrite the pending toast for this key instead of queueing a
     * stale name behind it. The original timestamp is kept, so the rewrite
     * cannot extend the window indefinitely. */
    if (key != DSPLUS_NOTIFY_KEY_NONE) {
        for (int i = 0; i < g_count; i++) {
            dsplus_notify_entry_t *e =
                &g_queue[(g_head + i) % DSPLUS_NOTIFY_QUEUE];

            if (e->key == key &&
                now - e->stamp_ms <= DSPLUS_NOTIFY_COALESCE_MS) {
                snprintf(e->text, sizeof(e->text), "%s", text);
                return;
            }
        }
    }

    if (g_count == DSPLUS_NOTIFY_QUEUE) {
        g_head = (g_head + 1) % DSPLUS_NOTIFY_QUEUE;
        g_count--;
        DSPLUS_LOG("notify: queue full, dropping the oldest toast");
    }

    dsplus_notify_entry_t *e =
        &g_queue[(g_head + g_count) % DSPLUS_NOTIFY_QUEUE];

    memset(e, 0, sizeof(*e));
    snprintf(e->text, sizeof(e->text), "%s", text);
    e->key = key;
    e->stamp_ms = now;
    g_count++;

    pthread_cond_signal(&g_cond);
}

/* ---- Public API --------------------------------------------------------- */

int dsplus_notify_init(void)
{
    bool enabled_now;

    settings_load();

    pthread_mutex_lock(&g_lock);

    if (g_running) {
        pthread_mutex_unlock(&g_lock);
        return 0;
    }

    g_stop = false;
    g_head = 0;
    g_count = 0;
    /* Set before the thread exists so a send from any other thread enqueues
     * (and is picked up) instead of being dropped during start-up. */
    g_running = true;
    enabled_now = g_enabled;

    pthread_mutex_unlock(&g_lock);

    if (pthread_create(&g_thread, NULL, notify_thread, NULL) != 0) {
        pthread_mutex_lock(&g_lock);
        g_running = false;
        g_head = 0;
        g_count = 0;
        pthread_mutex_unlock(&g_lock);

        DSPLUS_LOG("notify: worker thread unavailable, TV toasts disabled");
        return -1;
    }

    DSPLUS_LOG("notify: TV toasts %s, worker thread up",
               enabled_now ? "enabled" : "disabled");

    return 0;
}

void dsplus_notify_shutdown(void)
{
    pthread_mutex_lock(&g_lock);

    if (!g_running) {
        pthread_mutex_unlock(&g_lock);
        return;
    }

    g_stop = true;
    g_stop_deadline_ms = now_ms() + DSPLUS_NOTIFY_FLUSH_MS;
    pthread_cond_broadcast(&g_cond);

    pthread_mutex_unlock(&g_lock);

    pthread_join(g_thread, NULL);

    pthread_mutex_lock(&g_lock);
    g_running = false;
    g_head = 0;
    g_count = 0;
    pthread_mutex_unlock(&g_lock);
}

void dsplus_notify_send(int key, const char *fmt, ...)
{
    char text[DSPLUS_NOTIFY_TEXT_MAX];
    va_list ap;

    if (!fmt)
        return;

    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);

    pthread_mutex_lock(&g_lock);
    enqueue_locked(key, text, false);
    pthread_mutex_unlock(&g_lock);
}

void dsplus_notify_test(void)
{
    pthread_mutex_lock(&g_lock);
    enqueue_locked(DSPLUS_NOTIFY_KEY_NONE, DSPLUS_NAME " Test Toast", true);
    pthread_mutex_unlock(&g_lock);

    DSPLUS_LOG("notify: test toast requested");
}

void dsplus_notify_set_enabled(bool on)
{
    bool changed;

    pthread_mutex_lock(&g_lock);

    changed = (g_enabled != on);
    g_enabled = on;

    /* Nothing queued before the switch may pop up after it. */
    if (!on) {
        g_head = 0;
        g_count = 0;
    }

    pthread_mutex_unlock(&g_lock);

    if (changed) {
        settings_save(on);
        DSPLUS_LOG("notify: TV toasts %s", on ? "enabled" : "disabled");
    }
}

bool dsplus_notify_is_enabled(void)
{
    bool on;

    pthread_mutex_lock(&g_lock);
    on = g_enabled;
    pthread_mutex_unlock(&g_lock);

    return on;
}

#endif /* _WIN32 */