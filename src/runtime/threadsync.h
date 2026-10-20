#ifndef THREADSYNC_H_
#define THREADSYNC_H_

#include <pthread.h>
#include <stdbool.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#endif

/* ============================================================================
 * THREADSYNC.H - Minimal portable thread-sync wrappers.
 *
 * pthread_mutex_t / pthread_cond_t directly (winpthread on Windows, native
 * on Linux; -lwinpthread is already in every link). No home-grown atomics:
 * cross-thread payload handoff uses these plus the SPSC discipline documented
 * in validation_pool.h / fanout_worker.h.
 * ============================================================================ */

typedef pthread_mutex_t rmutex_t;
typedef pthread_cond_t rcond_t;

static inline void rmutex_init(rmutex_t *m) { pthread_mutex_init(m, NULL); }
static inline void rmutex_destroy(rmutex_t *m) { pthread_mutex_destroy(m); }
static inline void rmutex_lock(rmutex_t *m) { pthread_mutex_lock(m); }
static inline void rmutex_unlock(rmutex_t *m) { pthread_mutex_unlock(m); }

/* Recursive variant: same thread may hold across nested storage calls
 * (relay special-kind section -> NIP/module handler -> storage shim).
 * Single lock in the whole storage layer, so no lock-ordering hazard. */
static inline void rmutex_init_recursive(rmutex_t *m) {
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(m, &attr);
    pthread_mutexattr_destroy(&attr);
}

static inline void rcond_init(rcond_t *c) { pthread_cond_init(c, NULL); }
static inline void rcond_destroy(rcond_t *c) { pthread_cond_destroy(c); }
static inline void rcond_wait(rcond_t *c, rmutex_t *m) { pthread_cond_wait(c, m); }
static inline void rcond_signal(rcond_t *c) { pthread_cond_signal(c); }
static inline void rcond_broadcast(rcond_t *c) { pthread_cond_broadcast(c); }

/* Timed wait in milliseconds. Returns true when signaled, false on timeout.
 * Uses CLOCK_REALTIME abstime (matches pthread_cond_timedwait default). */
static inline bool rcond_timedwait_ms(rcond_t *c, rmutex_t *m, unsigned long ms) {
    struct timespec ts;
    int rc;
#ifdef _WIN32
    {
        ULONGLONG now_ms = GetTickCount64();
        ULONGLONG abs_ms = now_ms + ms;
        ts.tv_sec = (time_t)(abs_ms / 1000ULL);
        ts.tv_nsec = (long)((abs_ms % 1000ULL) * 1000000ULL);
    }
#else
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += (time_t)(ms / 1000UL);
    ts.tv_nsec += (long)((ms % 1000UL) * 1000000UL);
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
#endif
    rc = pthread_cond_timedwait(c, m, &ts);
    return rc == 0;
}

#endif /* THREADSYNC_H_ */
