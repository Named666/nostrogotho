#include "runtime/fanout_worker.h"
#include "runtime/threadsync.h"
#include <stdlib.h>
#include <pthread.h>

/* ============================================================================
 * FANOUT_WORKER.C - single match+serialize thread (see header).
 * ============================================================================ */

#ifdef _WIN32
#include <windows.h>
static uint64_t fanout_now_us(void) {
    static LARGE_INTEGER freq = {0};
    LARGE_INTEGER c;
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&c);
    return (uint64_t)((c.QuadPart * 1000000ULL) / (uint64_t)freq.QuadPart);
}
#else
#include <sys/time.h>
static uint64_t fanout_now_us(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000000ULL + (uint64_t)tv.tv_usec;
}
#endif

struct fanout_link {
    void *item; /* event_t* on the work queue, fanout_done_t* on done */
    struct fanout_link *next;
};

struct fanout_worker {
    pthread_t thread;
    subscription_manager_t *subs; /* BORROWED */
    rmutex_t queue_lock;
    rcond_t queue_cond;
    struct fanout_link *queue_head;
    struct fanout_link *queue_tail;
    rmutex_t done_lock;
    struct fanout_link *done_head;
    struct fanout_link *done_tail;
    bool shutdown;
    void (*wake)(void *wake_ctx);
    void *wake_ctx;
};

static void *fanout_thread_main(void *arg) {
    fanout_worker_t *w = (fanout_worker_t *)arg;
    for (;;) {
        event_t *event = NULL;
        fanout_done_t *done;
        struct fanout_link *link;
        uint64_t t0;

        rmutex_lock(&w->queue_lock);
        while (!w->queue_head && !w->shutdown) {
            rcond_wait(&w->queue_cond, &w->queue_lock);
        }
        if (!w->queue_head && w->shutdown) {
            rmutex_unlock(&w->queue_lock);
            break;
        }
        link = w->queue_head;
        w->queue_head = link->next;
        if (!w->queue_head) w->queue_tail = NULL;
        rmutex_unlock(&w->queue_lock);

        event = (event_t *)link->item;
        free(link);

        done = (fanout_done_t *)calloc(1, sizeof(*done));
        if (!done) {
            event_free(event);
            continue;
        }
        done->event = event;
        t0 = fanout_now_us();
        /* Manager lock is taken inside match_collect; the loop's
         * create/close/remove take the same lock. */
        subscription_manager_match_collect(w->subs, event,
                                           &done->deliveries,
                                           &done->delivery_count);
        done->match_us = fanout_now_us() - t0;

        link = (struct fanout_link *)malloc(sizeof(*link));
        if (!link) {
            fanout_done_free(done);
        } else {
            link->item = done;
            link->next = NULL;
            rmutex_lock(&w->done_lock);
            if (w->done_tail) {
                w->done_tail->next = link;
                w->done_tail = link;
            } else {
                w->done_head = w->done_tail = link;
            }
            rmutex_unlock(&w->done_lock);
        }
        if (w->wake) w->wake(w->wake_ctx);
    }
    return NULL;
}

fanout_worker_t *fanout_worker_create(subscription_manager_t *subs,
                                      void (*wake)(void *wake_ctx),
                                      void *wake_ctx) {
    fanout_worker_t *w;
    if (!subs) return NULL;
    w = (fanout_worker_t *)calloc(1, sizeof(*w));
    if (!w) return NULL;
    w->subs = subs;
    w->wake = wake;
    w->wake_ctx = wake_ctx;
    rmutex_init(&w->queue_lock);
    rcond_init(&w->queue_cond);
    rmutex_init(&w->done_lock);
    if (pthread_create(&w->thread, NULL, fanout_thread_main, w) != 0) {
        rmutex_destroy(&w->queue_lock);
        rcond_destroy(&w->queue_cond);
        rmutex_destroy(&w->done_lock);
        free(w);
        return NULL;
    }
    return w;
}

void fanout_worker_destroy(fanout_worker_t *w) {
    struct fanout_link *link;
    if (!w) return;
    rmutex_lock(&w->queue_lock);
    w->shutdown = true;
    rcond_broadcast(&w->queue_cond);
    rmutex_unlock(&w->queue_lock);
    pthread_join(w->thread, NULL);
    for (link = w->queue_head; link;) {
        struct fanout_link *next = link->next;
        event_free((event_t *)link->item);
        free(link);
        link = next;
    }
    for (link = w->done_head; link;) {
        struct fanout_link *next = link->next;
        fanout_done_free((fanout_done_t *)link->item);
        free(link);
        link = next;
    }
    rmutex_destroy(&w->queue_lock);
    rcond_destroy(&w->queue_cond);
    rmutex_destroy(&w->done_lock);
    free(w);
}

bool fanout_worker_submit(fanout_worker_t *w, event_t *event_owned) {
    struct fanout_link *link;
    if (!w || !event_owned) return false;
    link = (struct fanout_link *)malloc(sizeof(*link));
    if (!link) return false;
    link->item = event_owned;
    link->next = NULL;
    rmutex_lock(&w->queue_lock);
    if (w->shutdown) {
        rmutex_unlock(&w->queue_lock);
        free(link);
        return false;
    }
    if (w->queue_tail) {
        w->queue_tail->next = link;
        w->queue_tail = link;
    } else {
        w->queue_head = w->queue_tail = link;
    }
    rcond_signal(&w->queue_cond);
    rmutex_unlock(&w->queue_lock);
    return true;
}

fanout_done_t *fanout_worker_try_pop(fanout_worker_t *w) {
    struct fanout_link *link;
    fanout_done_t *done;
    if (!w) return NULL;
    rmutex_lock(&w->done_lock);
    link = w->done_head;
    if (link) {
        w->done_head = link->next;
        if (!w->done_head) w->done_tail = NULL;
    }
    rmutex_unlock(&w->done_lock);
    if (!link) return NULL;
    done = (fanout_done_t *)link->item;
    free(link);
    return done;
}

void fanout_done_free(fanout_done_t *done) {
    if (!done) return;
    event_free(done->event);
    subscription_manager_free_deliveries(done->deliveries, done->delivery_count);
    free(done);
}
