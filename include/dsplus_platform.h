/*
 * DualSensePlus+ - minimal cross-platform shims (PS5 FreeBSD vs Windows PC).
 *
 * PS5 builds keep every native POSIX / FreeBSD / Sony path untouched behind
 * #ifndef _WIN32. Windows builds use only standard Win32 system libraries
 * (ws2_32, hid, setupapi, shell32, winmm, user32) with zero third-party deps.
 */

#ifndef DSPLUS_PLATFORM_H
#define DSPLUS_PLATFORM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <direct.h>
#include <io.h>
#include <process.h>
#include <mmsystem.h>

#define DSPLUS_PLATFORM_NAME "pc"

typedef CRITICAL_SECTION dsplus_mutex_t;
typedef HANDLE           dsplus_thread_t;
typedef SOCKET           dsplus_sock_t;

#define DSPLUS_INVALID_SOCK INVALID_SOCKET

static inline void dsplus_mutex_init(dsplus_mutex_t *m)
{
    InitializeCriticalSection(m);
}

static inline void dsplus_mutex_lock(dsplus_mutex_t *m)
{
    EnterCriticalSection(m);
}

static inline void dsplus_mutex_unlock(dsplus_mutex_t *m)
{
    LeaveCriticalSection(m);
}

static inline int dsplus_mkdir(const char *path)
{
    return _mkdir(path);
}

static inline uint64_t dsplus_mono_ms(void)
{
    return (uint64_t)GetTickCount64();
}

static inline void dsplus_sleep_ms(int ms)
{
    if (ms > 0)
        Sleep((DWORD)ms);
}

static inline void dsplus_sock_close(dsplus_sock_t s)
{
    if (s != INVALID_SOCKET)
        closesocket(s);
}

static inline void dsplus_sock_shutdown(dsplus_sock_t s)
{
    if (s != INVALID_SOCKET)
        shutdown(s, SD_BOTH);
}

#ifndef strncasecmp
#define strncasecmp _strnicmp
#endif
#ifndef strcasecmp
#define strcasecmp  _stricmp
#endif
#ifndef F_OK
#define F_OK 0
#endif
#if defined(_MSC_VER) || !defined(__MINGW32__)
#ifndef DSPLUS_HAVE_SSIZE_T
#define DSPLUS_HAVE_SSIZE_T
typedef ptrdiff_t ssize_t;
#endif
#endif

/* Portable data directory helpers (implemented in src/dsplus_log.c). */
const char *dsplus_data_dir(void);
void        dsplus_set_data_dir(const char *dir);
void        dsplus_data_path(char *buf, size_t cap, const char *rel);

#else /* PS5 / POSIX */

#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define DSPLUS_PLATFORM_NAME "ps5"

typedef pthread_mutex_t dsplus_mutex_t;
typedef pthread_t       dsplus_thread_t;
typedef int             dsplus_sock_t;

#define DSPLUS_INVALID_SOCK (-1)

static inline void dsplus_mutex_init(dsplus_mutex_t *m)
{
    pthread_mutex_init(m, NULL);
}

static inline void dsplus_mutex_lock(dsplus_mutex_t *m)
{
    pthread_mutex_lock(m);
}

static inline void dsplus_mutex_unlock(dsplus_mutex_t *m)
{
    pthread_mutex_unlock(m);
}

static inline int dsplus_mkdir(const char *path)
{
    return mkdir(path, 0777);
}

static inline uint64_t dsplus_mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);
}

static inline void dsplus_sleep_ms(int ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

static inline void dsplus_sock_close(dsplus_sock_t s)
{
    if (s >= 0)
        close(s);
}

static inline void dsplus_sock_shutdown(dsplus_sock_t s)
{
    if (s >= 0)
        shutdown(s, SHUT_RDWR);
}

#endif /* _WIN32 */

#endif /* DSPLUS_PLATFORM_H */
