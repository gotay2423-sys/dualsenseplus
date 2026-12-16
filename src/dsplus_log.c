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
#include <sys/stat.h>
#include <unistd.h>

/* Room for the prefix, the formatted body, and the newline. Long lines are
 * truncated rather than dropped. */
#define LOG_LINE_MAX 1024

static int g_log_fd = -1;

static void make_data_dir(void)
{
    if (mkdir(DSPLUS_DATA_DIR, 0777) != 0 && errno != EEXIST)
        fprintf(stderr, DSPLUS_LOG_PREFIX " mkdir %s failed errno=%d\n",
                DSPLUS_DATA_DIR, errno);
}

void dsplus_log_open(void)
{
    /* Line buffered stdout: a listener reading this process's output gets
     * each line as it is produced, not when a 4 KiB block fills. */
    setvbuf(stdout, NULL, _IOLBF, 0);

    make_data_dir();

    /* O_TRUNC: a fresh launch starts a fresh log, so the file always
     * describes the currently running instance. */
    g_log_fd = open(DSPLUS_LOG_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (g_log_fd < 0)
        fprintf(stderr, DSPLUS_LOG_PREFIX " cannot open %s errno=%d\n",
                DSPLUS_LOG_PATH, errno);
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

    if (g_log_fd >= 0) {
        ssize_t ignored = write(g_log_fd, line, len);
        (void)ignored;
    }
}
