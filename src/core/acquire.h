/* acquire - integrated upstream relay ingestion (docs/ARCHITECTURE-1.md 5,
 * 5.1, Phase B). With acquire = 1 the relay subscribes to each URL of
 * acquire_relays and feeds what they send into the SAME pipeline as a
 * client EVENT: every upstream is a connection-like producer whose
 * ["EVENT", <event>] messages its worker parses, verifies (id, BIP-340),
 * admits and hands to the single writer. The core's OK answer tells this
 * module what happened:
 *   accepted / "duplicate:"  provenance (event_source) recorded by the writer
 *   overload / storage error not stored: the stream is replayed from its
 *                            last durable cursor (nothing is skipped)
 *   any other rejection      counted, never retried
 * Per upstream: a live stream (since = cursor - overlap) and, when history
 * is missing, one bounded backfill window paged downwards with until/limit.
 * Cursors only advance when every event sent before them has its OK, so a
 * crash replays (deduplicated) rather than skips.
 *
 * Threading: one acquisition thread with its own uSockets loop owns every
 * upstream socket. OK callbacks arrive on worker / writer threads and only
 * touch atomics. Metadata (provenance, cursors, relay health) is written by
 * the writer thread (ngb_writer_meta).
 *
 * Transport: ws:// and wss:// (acquire_tls.h: BearSSL client, verified
 * against a CA bundle). Upstream NIP-42 AUTH is not answered; no NIP-77. */
#ifndef ACQUIRE_H_
#define ACQUIRE_H_

#include <stdbool.h>
#include "ng_config.h"

/* Startup, main thread, after storage init and before any writer/worker
 * starts: resolve relay ids and load cursors (relay_source / fetch_cursor)
 * on the init connection. false on a database error. No-op when off. */
bool acquire_prepare(const ng_acquire_t *cfg);
/* Start the acquisition thread (after workers and writer started). */
bool acquire_start(void);
/* Close every upstream and join the thread (before the writer stops). */
void acquire_stop(void);

typedef struct {
    unsigned long long events, accepted, duplicate, rejected, refused;
    unsigned long long connects, disconnects, eose, closed, paused, targeted_reqs, targeted_dropped;
    unsigned long long fetch_asked, fetch_reqs, fetch_events, fetch_timeouts;
    unsigned long long repair_runs, repair_done, repair_failed, repair_need;
} acquire_stats_t;
void acquire_stats(acquire_stats_t *out);

/* On-demand public misses (on a query thread with a storage reader).
 * Bare ids use configured discovery relays. For kinds 0 / 3 / 10002 use
 * the author's signed write relays, or configured relays if no list is
 * known. Only open connections are eligible. True means a lookup is
 * pending and the caller should omit the NIP-67 finish hint. */
bool acquire_fetch(const char (*ids)[65], int nids, const char (*authors)[65], int naut);
/* acquire = 1, acquire_fetch_misses = 1 and a REQ left for it (after acquire_prepare). */
bool acquire_fetch_enabled(void);

#endif /* ACQUIRE_H_ */
