#include "runtime/validation_pool.h"
#include "runtime/threadsync.h"
#include "crypto.h"
#include "json_util.h"
#include "protocol/tag_iter.h"
#include "protocol/parser.h"
#include "protocol/protocol.h"
#include "log.h"
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

/* ============================================================================
 * VALIDATION_POOL.C
 * ============================================================================ */

/* ---- Shared crypto core (sync path + workers) ---- */

#ifdef _WIN32
#include <windows.h>
static uint64_t vpool_now_us(void) {
    static LARGE_INTEGER freq = {0};
    LARGE_INTEGER c;
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&c);
    return (uint64_t)((c.QuadPart * 1000000ULL) / (uint64_t)freq.QuadPart);
}
#else
#include <sys/time.h>
static uint64_t vpool_now_us(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000000ULL + (uint64_t)tv.tv_usec;
}
#endif

bool vpool_peek_is_event(const char *data, size_t len) {
    static const char ev[] = "EVENT";
    size_t i = 0;
    int k;
    if (!data) return false;
    while (i < len && (data[i] == ' ' || data[i] == '\t' ||
                       data[i] == '\n' || data[i] == '\r')) i++;
    if (i >= len || data[i] != '[') return false;
    i++;
    while (i < len && (data[i] == ' ' || data[i] == '\t' ||
                       data[i] == '\n' || data[i] == '\r')) i++;
    if (i >= len || data[i] != '"') return false;
    i++;
    for (k = 0; k < 5; k++) {
        if (i >= len || data[i] != ev[k]) return false;
        i++;
    }
    if (i >= len || data[i] != '"') return false;
    i++;
    if (i >= len) return false; /* truncated: sync path errors properly */
    return data[i] == ',' || data[i] == ']' ||
           data[i] == ' ' || data[i] == '\t' ||
           data[i] == '\n' || data[i] == '\r';
}

bool validate_event_crypto(const event_t *ev,                           size_t max_content_length,
                           int max_event_tags,
                           time_t created_at_lower_limit,
                           time_t created_at_upper_limit,
                           char *reason, size_t reason_size,
                           uint64_t *validate_us_out) {
    uint64_t t0 = vpool_now_us();
    bool ok = false;

    if (!ev) {
        if (reason && reason_size > 0) snprintf(reason, reason_size, "event is null");
        goto done;
    }
    if (!ev->id[0] || !ev->pubkey[0] || !ev->sig[0]) {
        if (reason && reason_size > 0) snprintf(reason, reason_size, "missing required fields");
        goto done;
    }
    if (ev->kind < 0) {
        if (reason && reason_size > 0) snprintf(reason, reason_size, "invalid kind");
        goto done;
    }
    if (ev->created_at == 0) {
        if (reason && reason_size > 0) snprintf(reason, reason_size, "invalid created_at");
        goto done;
    }
    if (max_content_length > 0 && ev->content_len > max_content_length) {
        if (reason && reason_size > 0) snprintf(reason, reason_size, "content too large");
        goto done;
    }
    if (max_event_tags > 0 && ev->tags_json) {
        size_t tag_count = 0;
        tag_iter_t tit;
        struct mg_str tkey, ttag;
        tag_iter_init(&tit, ev);
        while (tag_iter_next(&tit, &tkey, &ttag)) tag_count++;
        if (tag_count > (size_t)max_event_tags) {
            if (reason && reason_size > 0) snprintf(reason, reason_size, "too many tags");
            goto done;
        }
    }
    {
        size_t serialized_size = json_serialized_event_size(ev);
        if (serialized_size + 160 > MAX_EVENT_SERIALIZED_SIZE) {
            if (reason && reason_size > 0) snprintf(reason, reason_size, "event serialization too large");
            goto done;
        }
    }
    /* Timestamp bounds BEFORE crypto: rejects stale/future events without
     * paying for canonical serialization + sha256 + schnorr. */
    {
        time_t now = time(NULL);
        if (created_at_lower_limit > 0 &&
            ev->created_at < now - created_at_lower_limit) {
            if (reason && reason_size > 0)
                snprintf(reason, reason_size, "invalid: created_at is out of the acceptable range");
            goto done;
        }
        if (created_at_upper_limit > 0 &&
            ev->created_at > now + created_at_upper_limit) {
            if (reason && reason_size > 0)
                snprintf(reason, reason_size, "invalid: created_at is out of the acceptable range");
            goto done;
        }
    }
    /* Single canonical build + sha256 feeds BOTH the ID compare and the
     * Schnorr verify. */
    {
        uint8_t digest[32];
        if (!event_compute_digest(ev, digest)) {
            if (reason && reason_size > 0)
                snprintf(reason, reason_size, "invalid: event id, signature or delegation is invalid");
            goto done;
        }
        if (!event_id_matches_digest(ev->id, digest)) {
            if (reason && reason_size > 0)
                snprintf(reason, reason_size, "invalid: event id, signature or delegation is invalid");
            goto done;
        }
        if (!signature_verify(ev->sig, ev->pubkey, digest)) {
            if (reason && reason_size > 0)
                snprintf(reason, reason_size, "invalid: event id, signature or delegation is invalid");
            goto done;
        }
    }
    ok = true;

done:
    if (validate_us_out) *validate_us_out = vpool_now_us() - t0;
    return ok;
}

/* ---- Pool ---- */

struct vpool_link {
    validation_job_t *job;
    struct vpool_link *next;
};

struct validation_pool {
    pthread_t *threads;
    int worker_count;
    rmutex_t queue_lock;
    rcond_t queue_cond;
    struct vpool_link *queue_head;
    struct vpool_link *queue_tail;
    rmutex_t done_lock;
    struct vpool_link *done_head;
    struct vpool_link *done_tail;
    bool shutdown;
    void (*wake)(void *wake_ctx);
    void *wake_ctx;
};

static void vpool_run_job(validation_job_t *job) {
    uint64_t t0 = vpool_now_us();
    job->parse_us = 0;
    if (job->msg) {
        /* Bytes mode: parse the frame on the worker. */
        protocol_message_t proto;
        bool ok;
        memset(&proto, 0, sizeof(proto));
        ok = protocol_parse_client_message(job->msg, job->msg_len,
                                           job->config, &proto,
                                           job->reason, sizeof(job->reason));
        free(job->msg);
        job->msg = NULL;
        job->msg_len = 0;
        job->parse_us = vpool_now_us() - t0;
        if (!ok || proto.command != PROTOCOL_CMD_EVENT) {
            /* Unparseable (or peeked wrong): loop sends the NOTICE, same
             * as the synchronous invalid-proto path. Reason verbatim. */
            if (ok) protocol_free_message(&proto);
            else if (proto.has_rejected_event_id) {
                /* The frame was a refused EVENT with a well-formed id: hand
                 * it to the loop so the publisher gets an OK. */
                memcpy(job->rejected_event_id, proto.rejected_event_id,
                       sizeof(job->rejected_event_id));
                job->has_rejected_event_id = true;
            }
            if (!job->reason[0]) {
                snprintf(job->reason, sizeof(job->reason),
                         "error: invalid request");
            }
            job->parse_error = true;
            job->validate_us = vpool_now_us() - t0;
            return;
        }
        /* Move the parsed event into the job (no second copy); disarm the
         * proto so free only releases the envelope. */
        job->event = event_alloc();
        if (!job->event) {
            protocol_free_message(&proto);
            snprintf(job->reason, sizeof(job->reason),
                     "invalid: event id, signature or delegation is invalid");
            job->valid = false;
            job->validate_us = vpool_now_us() - t0;
            return;
        }
        *job->event = proto.payload.event.event;
        memset(&proto.payload.event.event, 0, sizeof(event_t));
        protocol_free_message(&proto);
        job->parsed_ok = true;
        /* Bloom screen: a hit returns the event UNVALIDATED for the loop's
         * authoritative exact check (resubmit on miss). A stale miss only
         * costs a full validation below; outcomes never depend on it. */
        if (job->bloom_probe &&
            job->bloom_probe(job->bloom_ctx, job->event->id)) {
            job->maybe_dup = true;
            job->validate_us = vpool_now_us() - t0;
            return;
        }
    }
    /* Event mode (pre-parsed resubmit), or bytes mode with bloom miss:
     * full crypto validation. */
    job->valid = validate_event_crypto(job->event,
                                       job->max_content_length,
                                       job->max_event_tags,
                                       job->created_at_lower_limit,
                                       job->created_at_upper_limit,
                                       job->reason, sizeof(job->reason),
                                       NULL);
    job->validate_us = vpool_now_us() - t0;
}

static void vpool_job_free_deep(validation_job_t *job) {
    if (!job) return;
    free(job->msg);
    event_free(job->event);
    free(job);
}

static void *vpool_worker_main(void *arg) {
    validation_pool_t *pool = (validation_pool_t *)arg;
    for (;;) {
        validation_job_t *job = NULL;
        struct vpool_link *link;

        rmutex_lock(&pool->queue_lock);
        while (!pool->queue_head && !pool->shutdown) {
            rcond_wait(&pool->queue_cond, &pool->queue_lock);
        }
        if (!pool->queue_head && pool->shutdown) {
            rmutex_unlock(&pool->queue_lock);
            break;
        }
        link = pool->queue_head;
        pool->queue_head = link->next;
        if (!pool->queue_head) pool->queue_tail = NULL;
        rmutex_unlock(&pool->queue_lock);

        job = link->job;
        free(link);

        vpool_run_job(job);

        rmutex_lock(&pool->done_lock);
        link = (struct vpool_link *)malloc(sizeof(*link));
        if (link) {
            link->job = job;
            link->next = NULL;
            if (pool->done_tail) {
                pool->done_tail->next = link;
                pool->done_tail = link;
            } else {
                pool->done_head = pool->done_tail = link;
            }
        } else {
            /* OOM on a tiny node: drop the job rather than wedge the
             * connection (caller sees no completion; session teardown
             * frees the inbox side). */
            vpool_job_free_deep(job);
        }
        rmutex_unlock(&pool->done_lock);

        if (pool->wake) pool->wake(pool->wake_ctx);
    }
    return NULL;
}

validation_pool_t *validation_pool_create(int workers,
                                          void (*wake)(void *wake_ctx),
                                          void *wake_ctx) {
    validation_pool_t *pool;
    int i;
    if (workers < 1) return NULL;
    pool = (validation_pool_t *)calloc(1, sizeof(*pool));
    if (!pool) return NULL;
    pool->threads = (pthread_t *)calloc((size_t)workers, sizeof(pthread_t));
    if (!pool->threads) {
        free(pool);
        return NULL;
    }
    pool->worker_count = workers;
    pool->wake = wake;
    pool->wake_ctx = wake_ctx;
    rmutex_init(&pool->queue_lock);
    rcond_init(&pool->queue_cond);
    rmutex_init(&pool->done_lock);
    for (i = 0; i < workers; i++) {
        if (pthread_create(&pool->threads[i], NULL, vpool_worker_main, pool) != 0) {
            pool->shutdown = true;
            rcond_broadcast(&pool->queue_cond);
            for (int j = 0; j < i; j++) pthread_join(pool->threads[j], NULL);
            rmutex_destroy(&pool->queue_lock);
            rcond_destroy(&pool->queue_cond);
            rmutex_destroy(&pool->done_lock);
            free(pool->threads);
            free(pool);
            return NULL;
        }
    }
    return pool;
}

void validation_pool_destroy(validation_pool_t *pool) {
    struct vpool_link *link;
    int i;
    if (!pool) return;
    rmutex_lock(&pool->queue_lock);
    pool->shutdown = true;
    rcond_broadcast(&pool->queue_cond);
    rmutex_unlock(&pool->queue_lock);
    for (i = 0; i < pool->worker_count; i++) {
        pthread_join(pool->threads[i], NULL);
    }
    /* Free jobs that never ran. Completed-but-undrained jobs are freed
     * here too; the loop must have stopped consuming before destroy. */
    for (link = pool->queue_head; link;) {
        struct vpool_link *next = link->next;
        vpool_job_free_deep(link->job);
        free(link);
        link = next;
    }
    for (link = pool->done_head; link;) {
        struct vpool_link *next = link->next;
        vpool_job_free_deep(link->job);
        free(link);
        link = next;
    }
    rmutex_destroy(&pool->queue_lock);
    rcond_destroy(&pool->queue_cond);
    rmutex_destroy(&pool->done_lock);
    free(pool->threads);
    free(pool);
}

bool validation_pool_submit(validation_pool_t *pool, validation_job_t *job) {
    struct vpool_link *link;
    if (!pool || !job) return false;
    link = (struct vpool_link *)malloc(sizeof(*link));
    if (!link) return false;
    link->job = job;
    link->next = NULL;
    rmutex_lock(&pool->queue_lock);
    if (pool->shutdown) {
        rmutex_unlock(&pool->queue_lock);
        free(link);
        return false;
    }
    if (pool->queue_tail) {
        pool->queue_tail->next = link;
        pool->queue_tail = link;
    } else {
        pool->queue_head = pool->queue_tail = link;
    }
    rcond_signal(&pool->queue_cond);
    rmutex_unlock(&pool->queue_lock);
    return true;
}

validation_job_t *validation_pool_try_pop(validation_pool_t *pool) {
    struct vpool_link *link;
    validation_job_t *job;
    if (!pool) return NULL;
    rmutex_lock(&pool->done_lock);
    link = pool->done_head;
    if (link) {
        pool->done_head = link->next;
        if (!pool->done_head) pool->done_tail = NULL;
    }
    rmutex_unlock(&pool->done_lock);
    if (!link) return NULL;
    job = link->job;
    free(link);
    return job;
}

/* ---- Inbox ---- */

struct vpool_node {
    validation_job_t *job;
    bool done;
    struct vpool_node *next;
};

void vpool_inbox_init(vpool_inbox_t *inbox) {
    if (!inbox) return;
    inbox->head = inbox->tail = NULL;
    inbox->next_seq = 0;
}

bool vpool_inbox_push(vpool_inbox_t *inbox, validation_job_t *job) {
    vpool_node_t *node;
    if (!inbox || !job) return false;
    /* NOTE: callers submit the job to the pool BEFORE pushing here. If this
     * malloc fails, the in-flight completion later matches no inbox node:
     * mark_done returns false and the drain path frees it (no leak, one
     * EVENT lost to OOM). */
    node = (vpool_node_t *)malloc(sizeof(*node));
    if (!node) return false;
    node->job = job;
    node->done = false;
    node->next = NULL;
    if (inbox->tail) {
        inbox->tail->next = node;
        inbox->tail = node;
    } else {
        inbox->head = inbox->tail = node;
    }
    return true;
}

bool vpool_inbox_mark_done(vpool_inbox_t *inbox, validation_job_t *job) {
    vpool_node_t *node;
    if (!inbox || !job) return false;
    for (node = inbox->head; node; node = node->next) {
        if (node->job == job) {
            node->done = true;
            return true;
        }
    }
    return false;
}

validation_job_t *vpool_inbox_pop_ready(vpool_inbox_t *inbox) {
    vpool_node_t *node;
    validation_job_t *job;
    if (!inbox || !inbox->head || !inbox->head->done) return NULL;
    node = inbox->head;
    inbox->head = node->next;
    if (!inbox->head) inbox->tail = NULL;
    job = node->job;
    free(node);
    return job;
}

bool vpool_inbox_empty(const vpool_inbox_t *inbox) {
    return !inbox || !inbox->head;
}

size_t vpool_inbox_depth(const vpool_inbox_t *inbox) {
    size_t n = 0;
    vpool_node_t *node;
    if (!inbox) return 0;
    for (node = inbox->head; node; node = node->next) n++;
    return n;
}

void vpool_inbox_clear(vpool_inbox_t *inbox) {
    vpool_node_t *node;
    if (!inbox) return;
    node = inbox->head;
    inbox->head = inbox->tail = NULL;
    while (node) {
        vpool_node_t *next = node->next;
        /* The job may still be queued/in flight in the pool: the worker
         * owns it until completion, and completion with no live inbox is
         * dropped. Only unlink here, never free the job. */
        free(node);
        node = next;
    }
}
