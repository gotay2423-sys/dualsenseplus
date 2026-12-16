/*
 * DualSensePlus+ - v1.1a on-screen (TV) toast notifications.
 *
 * A toast is the PS5 system notification that appears in the top-right corner
 * of the screen. Sending one is a blocking call into the notification service,
 * so it must never happen on the USB input loop: a slow or stalled shell UI
 * would then stall a controller frame, which is exactly the failure this
 * project is built to avoid.
 *
 *   input loop / HTTP thread            notify worker (one pthread)
 *        |  dsplus_notify_send()             |
 *        |  lock, format, enqueue, signal -> |  wait on condvar
 *        |  unlock (microseconds)            |  lock, pop, unlock
 *        v                                   v  sceKernelSendNotificationRequest()
 *   bounded queue (8 x 160 chars)
 *
 * Everything the caller does is bounded: no allocation, no I/O, no wait for
 * the worker. When the queue is full the oldest toast is dropped, because the
 * newest one describes what the player just did.
 *
 * Coalescing: rapid profile changes on one player (L3+R3 held, Edge Fn+face,
 * or a burst of /api/select presses) would otherwise queue a burst of obsolete
 * slot names. A caller that passes a key (the pad index) gets its pending
 * toast rewritten instead, as long as that entry is younger than
 * DSPLUS_NOTIFY_COALESCE_MS. Key DSPLUS_NOTIFY_KEY_NONE always queues.
 *
 * The enable flag is global and persisted in
 * /data/dualsenseplus/settings.cfg as "toasts_enabled=0|1" (default 1), the
 * same plain key=value format the profile files use. A missing or unreadable
 * file means enabled: the UI is the only thing that ever turns them off.
 */

#ifndef DSPLUS_NOTIFY_H
#define DSPLUS_NOTIFY_H

#include <stdbool.h>

/* Queue depth, text budget per toast (the notification service accepts far
 * more, but a toast is one glance), per-key coalescing window, and the total
 * time a shutdown may spend flushing. */
#define DSPLUS_NOTIFY_QUEUE        8
#define DSPLUS_NOTIFY_TEXT_MAX     160
#define DSPLUS_NOTIFY_COALESCE_MS  250
#define DSPLUS_NOTIFY_FLUSH_MS     150

/* Pass as `key` to never coalesce. Any other value is a coalescing group:
 * use the pad index for per-player toasts. */
#define DSPLUS_NOTIFY_KEY_NONE     (-1)

/* Load the persisted enable flag and start the worker thread. Returns 0 when
 * the thread is up, -1 when it is not; a failure only disables toasts and
 * never affects the input path. Safe to call once, at start-up. */
int  dsplus_notify_init(void);

/* Send "DualSensePlus+ Stopped", give the worker DSPLUS_NOTIFY_FLUSH_MS to
 * drain, then join it. Safe to call when init() failed or was never called. */
void dsplus_notify_shutdown(void);

/* Queue one toast. Non-blocking by construction: format into a local buffer,
 * take the lock, enqueue (or rewrite a coalesced entry), signal, release.
 * Dropped when toasts are disabled, the worker never started, or the queue is
 * full (oldest entry goes). `key` is DSPLUS_NOTIFY_KEY_NONE or a pad index. */
void dsplus_notify_send(int key, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

/* Fire "DualSensePlus+ Test Toast" immediately, ignoring the enable flag: the
 * UI's Test button exists to prove the notification path works, which a
 * silently dropped toast would not do. */
void dsplus_notify_test(void);

/* Global switch, persisted on change. Turning it off also discards anything
 * already queued, so a disabled UI never shows a leftover toast. */
void dsplus_notify_set_enabled(bool on);
bool dsplus_notify_is_enabled(void);

#endif /* DSPLUS_NOTIFY_H */