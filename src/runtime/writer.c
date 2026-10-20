#include "runtime/writer.h"
#include "runtime/threadsync.h"
#include "storage.h"
#include <stdlib.h>
#include <pthread.h>

/* ============================================================================
 * WRITER.C - single SQLite writer thread (see header).
 * ============================================================================ */

#ifdef _WIN32
#include <windows.h>
static uint64_t writer_now_us(void) {
    static LARGE_INTEGER freq = {0};
    LARGE_INTEGER c;
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&c);
    return (uint64_t)((c.QuadPart * 1000000ULL) / (uint64_t)freq.QuadPart);
}
#else
#include <sys/time.h>
static uint64_t writer_now_us(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000000ULL + (uint64_t)tv.tv_usec;
}
#endif

struct writer_link {
    event_cache_batch_t batch; /* arrays owned; events borrowed */
    struct writer_link *next;
};

struct writer_done_link {
    writer_done_t *done;
    struct writer_done_link *next;
};

struct writer {
    pthread_t thread;
    storage_context_t *storage; /* BORROWED */
    rmutex_t queue_lock;
    rcond_t queue_cond;
    struct writer_link *queue_head;
    struct writer_link *queue_tail;
    rmutex_t done_lock;
    struct writer_done_link *done_head;
    struct writer_done_link *done_tail;
    bool shutdown;
    void (*wake)(void *wake_ctx);
    void *wake_ctx;
    void (*notify)(void *notify_ctx);
    void *notify_ctx;
};

static void writer_push_done(writer_t *w, size_t flushed, uint64_t frontier,
                             bool committed, uint64_t flush_us) {
    writer_done_t *done = (writer_done_t *)calloc(1, sizeof(*done));
    struct writer_done_link *link;
    if (!done) return; /* completion lost: loop retries on next trigger */
    done->flushed = flushed;
    done->frontier = frontier;
    done->committed = committed;
    done->flush_us = flush_us;
    link = (struct writer_done_link *)malloc(sizeof(*link));
    if (!link) {
        free(done);
        return;
    }
    link->done = done;
    link->next = NULL;
    rmutex_lock(&w->done_lock);
    if (w->done_tail) {
        w->done_tail->next = link;
        w->done_tail = link;
    } else {
        w->done_head = w->done_tail = link;
    }
    rmutex_unlock(&w->done_lock);
    /* Notify the synchronous waiter (condvar) AND the loop (wakeup).
     * Either consumer pops completions exactly once via the queue. */
    if (w->notify) w->notify(w->notify_ctx);
    if (w->wake) w->wake(w->wake_ctx);
}

static void *writer_thread_main(void *arg) {
    writer_t *w = (writer_t *)arg;
    for (;;) {
        struct writer_link *link;
        event_cache_batch_t batch;
        size_t flushed = 0;
        bool ok;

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

        batch = link->batch;
        free(link);

        /* Whole batch under the write lock: no loop kind-write or module
         * write interleaves mid-transaction. */
        {
            uint64_t t0 = writer_now_us();
            storage_write_lock_acquire();
            ok = event_cache_write_batch(w->storage, batch.events, batch.seqs,
                                         batch.count, &flushed);
            storage_write_lock_release();
            writer_push_done(w, flushed, batch.frontier, ok && flushed > 0,
                             writer_now_us() - t0);
        }
        /* Arrays freed here; ring events stay cache-owned. */
        free(batch.events);
        free(batch.seqs);
    }
    return NULL;
}

writer_t *writer_create(storage_context_t *storage,
                        void (*wake)(void *wake_ctx), void *wake_ctx,
                        void (*notify)(void *notify_ctx), void *notify_ctx) {
    writer_t *w;
    if (!storage) return NULL;
    w = (writer_t *)calloc(1, sizeof(*w));
    if (!w) return NULL;
    w->storage = storage;
    w->wake = wake;
    w->wake_ctx = wake_ctx;
    w->notify = notify;
    w->notify_ctx = notify_ctx;
    rmutex_init(&w->queue_lock);
    rcond_init(&w->queue_cond);
    rmutex_init(&w->done_lock);
    if (pthread_create(&w->thread, NULL, writer_thread_main, w) != 0) {
        rmutex_destroy(&w->queue_lock);
        rcond_destroy(&w->queue_cond);
        rmutex_destroy(&w->done_lock);
        free(w);
        return NULL;
    }
    return w;
}

void writer_destroy(writer_t *w) {
    struct writer_link *link;
    struct writer_done_link *dlink;
    if (!w) return;
    rmutex_lock(&w->queue_lock);
    w->shutdown = true;
    rcond_broadcast(&w->queue_cond);
    rmutex_unlock(&w->queue_lock);
    pthread_join(w->thread, NULL);
    for (link = w->queue_head; link;) {
        struct writer_link *next = link->next;
        free(link->batch.events);
        free(link->batch.seqs);
        free(link);
        link = next;
    }
    for (dlink = w->done_head; dlink;) {
        struct writer_done_link *next = dlink->next;
        writer_done_free(dlink->done);
        free(dlink);
        dlink = next;
    }
    rmutex_destroy(&w->queue_lock);
    rcond_destroy(&w->queue_cond);
    rmutex_destroy(&w->done_lock);
    free(w);
}

bool writer_submit(writer_t *w, event_cache_batch_t *batch) {
    struct writer_link *link;
    if (!w || !batch || !batch->events || batch->count == 0) return false;
    link = (struct writer_link *)malloc(sizeof(*link));
    if (!link) return false;
    link->batch = *batch;
    link->next = NULL;
    batch->events = NULL; /* ownership moved */
    batch->seqs = NULL;
    batch->count = 0;
    batch->frontier = 0;
    rmutex_lock(&w->queue_lock);
    if (w->shutdown) {
        rmutex_unlock(&w->queue_lock);
        free(link->batch.events);
        free(link->batch.seqs);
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

writer_done_t *writer_try_pop(writer_t *w) {
    struct writer_done_link *link;
    writer_done_t *done;
    if (!w) return NULL;
    rmutex_lock(&w->done_lock);
    link = w->done_head;
    if (link) {
        w->done_head = link->next;
        if (!w->done_head) w->done_tail = NULL;
    }
    rmutex_unlock(&w->done_lock);
    if (!link) return NULL;
    done = link->done;
    free(link);
    return done;
}

void writer_done_free(writer_done_t *done) {
    free(done);
}
