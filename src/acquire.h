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
} acquire_stats_t;
void acquire_stats(acquire_stats_t *out);

#endif /* ACQUIRE_H_ */
