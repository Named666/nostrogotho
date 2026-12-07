/* projector - see projector.h. */
#include "projector.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <time.h>

#include "ngb_writer.h"
#include "platform/ng_atomic.h"
#include "storage.h"

#define STEP_MAX   1000          /* changes per writer job: bounds the batch it rides in */
#define IDLE_MS    250

static bool enabled, started;
static pthread_t th;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static bool stopping, pending, more;
static ng_atomic_ullong st_steps, st_applied, st_errors;
static ng_atomic_llong st_seq;

void projector_configure(bool on) { enabled = on; }

void projector_stats(projector_stats_t *o) {
    o->steps = ng_atomic_load(&st_steps); o->applied = ng_atomic_load(&st_applied);
    o->errors = ng_atomic_load(&st_errors); o->applied_seq = (int64_t) ng_atomic_load(&st_seq);
}

/* writer thread, inside its batch transaction */
static void pj_run(struct storage_context *st, void *arg, bool in_tx) {
    (void) arg;
    int n = 0;
    int64_t seq = 0;
    if (in_tx && st->project_step) {
        n = st->project_step(STEP_MAX, &seq);
        ng_atomic_fetch_add(&st_steps, 1);
        if (n < 0) ng_atomic_fetch_add(&st_errors, 1);
        else { ng_atomic_fetch_add(&st_applied, (unsigned long long) n); if (n) ng_atomic_store(&st_seq, (long long) seq); }
    }
    pthread_mutex_lock(&mu);
    pending = false;
    more = n >= STEP_MAX;                /* a backlog (rebuild): go again at once */
    if (more) pthread_cond_signal(&cv);
    pthread_mutex_unlock(&mu);
}

static void *pj_thread(void *arg) {
    (void) arg;
    pthread_mutex_lock(&mu);
    while (!stopping) {
        if (!pending) {
            pending = true; more = false;
            pthread_mutex_unlock(&mu);
            bool ok = ngb_writer_meta(pj_run, NULL);
            pthread_mutex_lock(&mu);
            if (!ok) pending = false;
        }
        if (stopping) break;
        if (more && !pending) continue;
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += IDLE_MS * 1000000L;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        while (!stopping && !more) {
            int rc = pthread_cond_timedwait(&cv, &mu, &ts);
            if (rc == ETIMEDOUT) break;
        }
    }
    pthread_mutex_unlock(&mu);
    return NULL;
}

bool projector_start(void) {
    if (started) return true;
    if (!enabled) return true;
    stopping = false; pending = false; more = false;
    started = pthread_create(&th, NULL, pj_thread, NULL) == 0;
    return started;
}

void projector_stop(void) {
    if (!started) return;
    pthread_mutex_lock(&mu);
    stopping = true;
    pthread_cond_signal(&cv);
    pthread_mutex_unlock(&mu);
    pthread_join(th, NULL);
    started = false;
    projector_stats_t s; projector_stats(&s);
    fprintf(stderr, "projector: steps=%llu applied=%llu errors=%llu last_seq=%lld fast_counts=%llu\n",
            s.steps, s.applied, s.errors, (long long) s.applied_seq, storage_projection_fast_reads());
}
