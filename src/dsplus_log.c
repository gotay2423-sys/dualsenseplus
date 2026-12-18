/*
 * DualSensePlus+ - logging.
 *
 * One line in, three destinations out:
 *
 *   klog       the kernel log, which is how the payload was debugged so far;
 *   stdout     line buffered, so a payload listener that keeps reading the
 *              socket after the upload streams the output live;
 *   log file   /data/dualsenseplus/dsplus.log, truncated on every launch and
 *              flushed per line, so it can be pulled over FTP while the
 *              payload is still running.
 *
 * The file is best effort: if /data is not writable the payload keeps running
 * on klog and stdout alone rather than failing to start.
 */

#include "dsplus_config.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

/* Room for the prefix, the formatted body, and the newline. Long lines are
 * truncated rather than dropped. */
#define LOG_LINE_MAX 1024

/* Hard ceiling for the log file per launch. A payload that runs for days with
 * a chatty controller must never fill /data: once this is reached the file is
 * closed and the session continues on klog and stdout alone. */
#define LOG_FILE_CAP (2u * 1024u * 1024u)

static int           g_log_fd = -1;
static unsigned long g_log_bytes;

/* In-memory ring buffer of the most recent log lines for GET /api/diagnostics.
 * Protected by its own mutex so any thread can log while the HTTP thread reads
 * the tail safely. */
static dsplus_mutex_t g_ring_lock;
static bool           g_ring_lock_ready;
static char           g_ring[DSPLUS_LOG_TAIL_MAX_LINES][DSPLUS_LOG_TAIL_LINE_CAP];
static size_t         g_ring_head;
static size_t         g_ring_count;

static void ring_push(const char *line, size_t len)
{
    if (!g_ring_lock_ready)
        return;

    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
        len--;
    if (len >= DSPLUS_LOG_TAIL_LINE_CAP)
        len = DSPLUS_LOG_TAIL_LINE_CAP - 1;

    dsplus_mutex_lock(&g_ring_lock);
    memcpy(g_ring[g_ring_head], line, len);
    g_ring[g_ring_head][len] = '\0';
    g_ring_head = (g_ring_head + 1) % DSPLUS_LOG_TAIL_MAX_LINES;
    if (g_ring_count < DSPLUS_LOG_TAIL_MAX_LINES)
        g_ring_count++;
    dsplus_mutex_unlock(&g_ring_lock);
}

size_t dsplus_log_tail(char out[][DSPLUS_LOG_TAIL_LINE_CAP], size_t max_lines)
{
    if (!out || max_lines == 0 || !g_ring_lock_ready)
        return 0;

    dsplus_mutex_lock(&g_ring_lock);
    size_t n = g_ring_count;
    if (n > max_lines)
        n = max_lines;

    /* Oldest line in the slice we want to return. */
    size_t start = (g_ring_head + DSPLUS_LOG_TAIL_MAX_LINES - n) %
                   DSPLUS_LOG_TAIL_MAX_LINES;
    for (size_t i = 0; i < n; i++) {
        size_t idx = (start + i) % DSPLUS_LOG_TAIL_MAX_LINES;
        memcpy(out[i], g_ring[idx], DSPLUS_LOG_TAIL_LINE_CAP);
    }
    dsplus_mutex_unlock(&g_ring_lock);

    return n;
}

/* Written into the file as its very last line, then echoed to the two
 * remaining destinations. Kept at file scope so the cap check can reserve
 * room for it and the file never grows past LOG_FILE_CAP. */
static const char k_log_cap_warn[] =
    DSPLUS_LOG_PREFIX " log file cap (2 MB) reached; "
    "continuing on klog/stdout only\n";

#ifdef _WIN32
static char g_win_data_dir[260];

const char *dsplus_data_dir(void)
{
    if (g_win_data_dir[0] == '\0') {
        char exe[260];
        DWORD n = GetModuleFileNameA(NULL, exe, (DWORD)(sizeof(exe) - 1));
        if (n > 0 && n < sizeof(exe)) {
            exe[n] = '\0';
            char *sep = strrchr(exe, '\\');
            if (!sep)
                sep = strrchr(exe, '/');
            if (sep) {
                *sep = '\0';
                snprintf(g_win_data_dir, sizeof(g_win_data_dir),
                         "%s\\dsplus_data", exe);
            }
        }
        if (g_win_data_dir[0] == '\0')
            snprintf(g_win_data_dir, sizeof(g_win_data_dir), "dsplus_data");
    }
    return g_win_data_dir;
}

void dsplus_set_data_dir(const char *dir)
{
    if (!dir || !*dir)
        return;
    snprintf(g_win_data_dir, sizeof(g_win_data_dir), "%s", dir);
}

void dsplus_data_path(char *buf, size_t cap, const char *rel)
{
    if (!rel || !*rel)
        snprintf(buf, cap, "%s", dsplus_data_dir());
    else
        snprintf(buf, cap, "%s/%s", dsplus_data_dir(), rel);
}
#endif

static void make_data_dir(void)
{
#ifdef _WIN32
    const char *dir = dsplus_data_dir();
    if (dsplus_mkdir(dir) != 0 && errno != EEXIST)
        fprintf(stderr, DSPLUS_LOG_PREFIX " mkdir %s failed errno=%d\n",
                dir, errno);
#else
    if (dsplus_mkdir(DSPLUS_DATA_DIR) != 0 && errno != EEXIST)
        fprintf(stderr, DSPLUS_LOG_PREFIX " mkdir %s failed errno=%d\n",
                DSPLUS_DATA_DIR, errno);
#endif
}

void dsplus_log_open(void)
{
    /* Line buffered stdout on PS5; unbuffered on Windows UCRT because MSVC
     * rejects size==0 with _IOLBF as an invalid parameter. */
#ifdef _WIN32
    setvbuf(stdout, NULL, _IONBF, 0);
#else
    setvbuf(stdout, NULL, _IOLBF, 0);
#endif

    make_data_dir();

    if (!g_ring_lock_ready) {
        dsplus_mutex_init(&g_ring_lock);
        g_ring_head = 0;
        g_ring_count = 0;
        g_ring_lock_ready = true;
    }

    /* O_TRUNC: a fresh launch starts a fresh log, so the file always
     * describes the currently running instance. */
    g_log_bytes = 0;
#ifdef _WIN32
    char log_path[300];
    dsplus_data_path(log_path, sizeof(log_path), "dsplus.log");
    g_log_fd = open(log_path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (g_log_fd < 0)
        fprintf(stderr, DSPLUS_LOG_PREFIX " cannot open %s errno=%d\n",
                log_path, errno);
#else
    g_log_fd = open(DSPLUS_LOG_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (g_log_fd < 0)
        fprintf(stderr, DSPLUS_LOG_PREFIX " cannot open %s errno=%d\n",
                DSPLUS_LOG_PATH, errno);
#endif
}

/* Writes one finished line to the log file, enforcing LOG_FILE_CAP. The cap
 * also reserves room for the closing warning, so the file itself never ends
 * up larger than 2 MB. After that one line the descriptor is closed and the
 * rest of the session logs to klog and stdout only. */
static void log_file_write(const char *line, size_t len)
{
    if (g_log_fd < 0)
        return;

    if (g_log_bytes + len + sizeof(k_log_cap_warn) - 1 >
        (unsigned long)LOG_FILE_CAP) {
        ssize_t w = write(g_log_fd, k_log_cap_warn,
                          sizeof(k_log_cap_warn) - 1);
        (void)w;

        close(g_log_fd);
        g_log_fd = -1;

        /* The warning itself has to reach the two remaining destinations, so
         * it is not lost with the file. */
        klog_puts(k_log_cap_warn);
        fputs(k_log_cap_warn, stdout);
        fflush(stdout);
        return;
    }

    ssize_t w = write(g_log_fd, line, len);
    if (w > 0)
        g_log_bytes += (unsigned long)w;
}

void dsplus_log_close(void)
{
    if (g_log_fd >= 0) {
        close(g_log_fd);
        g_log_fd = -1;
    }
    fflush(stdout);
}

void dsplus_log_emit(const char *fmt, ...)
{
    char line[LOG_LINE_MAX];
    va_list ap;
    int n;

    n = snprintf(line, sizeof(line), "%s ", DSPLUS_LOG_PREFIX);
    if (n < 0 || n >= (int)sizeof(line))
        n = (int)sizeof(line) - 1;

    va_start(ap, fmt);
    vsnprintf(line + n, sizeof(line) - (size_t)n, fmt, ap);
    va_end(ap);

    size_t len = strlen(line);
    if (len + 1 < sizeof(line)) {
        line[len++] = '\n';
        line[len] = '\0';
    }

    klog_puts(line);

    fputs(line, stdout);
    fflush(stdout);

    log_file_write(line, len);
    ring_push(line, len);
}
