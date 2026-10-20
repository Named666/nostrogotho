#ifndef EVENT_CACHE_H_
#define EVENT_CACHE_H_

#include "nostrogotho.h"
#include "storage.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ============================================================================
 * EVENT_CACHE.H - In-Memory Event Cache with Monotonic Sequence
 * 
 * Provides a bounded ring buffer cache for recently accepted events with
 * a monotonic sequence number for replay/federation. Cache is loop-local
 * (single-threaded) and designed for write-behind durability.
 * 
 * Thread safety: NOT thread-safe; must be used from the event loop thread only
 * ============================================================================ */

/* Cached event entry in the ring buffer */
typedef struct {
    uint64_t seq;       /* Monotonic sequence number */
    event_t *event;     /* Deep-copied event (owned by cache) */
} cached_event_t;

/* Event cache configuration */
typedef struct {
    size_t capacity;        /* Maximum events in ring buffer (default: 16384) */
    unsigned flush_ms;      /* Flush interval in milliseconds (default: 50) */
    size_t flush_batch;     /* Max events per flush batch (default: 500) */
    int *durable_kinds;     /* Kinds that bypass cache (sync write) */
    size_t durable_kinds_count;
    /* OK coalescing */
    unsigned ok_batch_size;       /* Max OKs per batch (default: 64) */
    unsigned ok_batch_timeout_us; /* Batch flush deadline (default: 1000us) */
    bool durable_writes;          /* Ack after flush commit (default: true) */
} event_cache_config_t;

/* Event cache context - created by relay, owned by event loop */
typedef struct event_cache {
    cached_event_t *ring;           /* Ring buffer of cached events */
    size_t cap;                     /* Capacity of ring buffer */
    size_t head;                    /* Next write position (0..cap-1) */
    size_t count;                   /* Number of valid entries */
    uint64_t next_seq;              /* Next sequence number to assign */
    uint64_t persisted_seq;         /* Highest sequence persisted to DB */
    unsigned flush_ms;              /* Flush interval */
    size_t flush_batch;             /* Max events per flush */
    int *durable_kinds;             /* Kinds that bypass cache */
    size_t durable_kinds_count;
    /* OK coalescing */
    unsigned ok_batch_size;       /* Max OKs per batch */
    unsigned ok_batch_timeout_us; /* Batch flush deadline in microseconds */
    bool durable_writes;          /* Ack after flush commit */
    /* Assigned-but-unflushed entries (drives the count-based flush
     * trigger). Maintained exactly: ++ on append, -= flushed on flush,
     * -= removed-unflushed on invalidate. */
    size_t pending;
    /* Dedup hash index: open-addressed map from event ID (which is already
     * a hash) to ring slot. id_index_cap is a power of two >= 2*cap;
     * id_index_slots holds a ring index or IDX_EMPTY. Rebuilt on every
     * compaction, updated incrementally on append/evict. */
    char *id_index_ids;             /* id_index_cap x (MAX_ID_SIZE+1) bytes */
    size_t *id_index_slots;         /* ring index or IDX_EMPTY */
    size_t id_index_cap;
    /* Duplicate pre-screen bloom: probabilistic ID set over cached events.
     * A miss means definitely-new (skip straight to validation); a hit
     * needs the exact index check above (false positives possible, false
     * negatives impossible). Lets the hot path skip the ~60µs Schnorr
     * round-trip for republishes. Loop-owned, like the index. */
    uint8_t *id_bloom;              /* id_bloom_bytes, zeroed */
    size_t id_bloom_bytes;
    uint32_t id_bloom_mask;         /* (bits - 1): bits is a power of two */
    uint64_t id_bloom_adds;         /* adds since last rebuild (churn guard) */
} event_cache_t;

#define EVENT_CACHE_IDX_EMPTY ((size_t)-1)

/* Create and initialize event cache */
event_cache_t *event_cache_create(const event_cache_config_t *config);

/* Destroy event cache and free all resources */
void event_cache_destroy(event_cache_t *cache);

/* Append event to cache (deep copy), assign sequence number.
 * Returns assigned sequence number on success, 0 on failure (cache full/backpressure).
 * Event is deep-copied; caller retains ownership of original. */
uint64_t event_cache_append(event_cache_t *cache, const event_t *event);

/* Append an owned event (adopt, no copy), assign sequence number.
 * TAKES ownership on success (returns seq != 0); on failure (0) the caller
 * retains ownership and must free. Async paths use this to skip the second
 * deep copy: the pool job's event moves straight into the ring. */
uint64_t event_cache_append_owned(event_cache_t *cache, event_t *event);

/* Get event by ID from cache (hash-indexed) */
event_t *event_cache_get_by_id(event_cache_t *cache, const char *id);

/* Duplicate screen: bloom pre-check + exact index verify. Returns true iff
 * id is a cached event (which passed signature validation when accepted,
 * so callers may skip re-validation). False positives impossible to miss:
 * a bloom hit on an absent ID falls through to the exact check and
 * returns false. Loop-thread only. */
bool event_cache_is_duplicate(event_cache_t *cache, const char *id);

/* Lock-free bloom probe for pool workers (pre-screen only). Safe under
 * concurrent loop-side mutation by construction: appends/rebuilds only
 * ever flip bits toward "seen", and a stale miss merely costs a full
 * validation — outcomes never depend on it. The exact check above stays
 * authoritative on the loop. Single-byte reads; never follow the result
 * without the exact check. */
bool event_cache_bloom_probe(event_cache_t *cache, const char *id);

/* Scan cache for events matching filter (newest-first).
 *
 * `after_seq` bounds the scan to the events the storage does not have yet
 * (seq > after_seq): the ring is in insertion order, so once a persisted
 * event shows up, everything older is in the database too and the storage
 * query returns it. Pass 0 to scan the whole cache.
 *
 * Returns array of matching events (caller owns events and array).
 * Uses event_matches_filter for filter matching. */
event_t **event_cache_scan_matches(event_cache_t *cache,
                                    const filter_t *filter,
                                    uint64_t after_seq,
                                    size_t *out_count);

/* Invalidate cache entries matching pubkey/kind/d_tag (for replaceable/addressable updates).
 * Also purges by event ID for deletions. */
void event_cache_invalidate(event_cache_t *cache, const char *pubkey, int kind, const char *d_tag);
void event_cache_invalidate_by_id(event_cache_t *cache, const char *id);

/* Invalidate cached events from pubkey created at or before `before`
 * (NIP-62 vanish scope). Rebuilds the ring compacted oldest-first. */
void event_cache_invalidate_by_pubkey(event_cache_t *cache, const char *pubkey,
                                      long long before_created_at);

/* Flush pending events to storage using batch transaction.
 * Legacy synchronous entry point (unit tests, writer-less relay):
 * snapshots the ring, writes, and applies. Single-threaded use only. */
size_t event_cache_flush(event_cache_t *cache, storage_context_t *storage);

/* Borrowed-pointer flush batch for the storage writer: the loop snapshots
 * ring pointers (no copies) and the writer inserts them. Entries stay
 * valid until the completion is applied: eviction only frees seq <=
 * persisted_seq (below any frontier), and invalidations wait out an
 * in-flight flush on the special-kind path. */
typedef struct {
    event_t **events;  /* BORROWED ring pointers, oldest-first */
    uint64_t *seqs;    /* parallel seq numbers (committed-prefix frontier) */
    size_t count;
    uint64_t frontier; /* max seq in batch */
} event_cache_batch_t;

/* Snapshot up to max_batch unflushed events, oldest-first. False when
 * nothing is pending or on OOM. Caller hands the array to the writer
 * (which never frees it) and frees it after the completion is applied. */
bool event_cache_snapshot_batch(event_cache_t *cache, size_t max_batch,
                                event_cache_batch_t *batch);

/* Free a snapshot array (never the events). */
void event_cache_batch_free(event_cache_batch_t *batch);

/* Insert a borrowed batch + meta(max_seq) in one transaction (= one
 * fsync). No cache state touched: reports flushed count for the caller to
 * apply. The meta seq is the committed PREFIX frontier (seqs[flushed-1]):
 * partial batches must not advance past uncommitted entries. Partial
 * prefix commits on row error (same as the legacy flush); commit failure
 * reports false (caller retries, nothing advanced).
 * Caller must hold storage_write_lock (writer tx / relay section). */
bool event_cache_write_batch(storage_context_t *storage,
                             event_t **events, const uint64_t *seqs,
                             size_t count, size_t *flushed_out);

/* Advance the loop mirror after a committed batch: persisted_seq and
 * pending move exactly as the legacy flush did on success. */
void event_cache_apply_flushed(event_cache_t *cache, size_t flushed,
                               uint64_t frontier);

/* Get current sequence numbers */
uint64_t event_cache_next_seq(const event_cache_t *cache);
uint64_t event_cache_persisted_seq(const event_cache_t *cache);

/* Assigned-but-unflushed entry count (flush trigger / introspection) */
size_t event_cache_pending_count(const event_cache_t *cache);

/* Check if cache is full (backpressure) */
bool event_cache_is_full(const event_cache_t *cache);

/* Replay events since sequence number (internal/federation use).
 * Returns array of events with seq >= since_seq (caller owns events and array). */
event_t **event_cache_replay_since(event_cache_t *cache,
                                    uint64_t since_seq,
                                    size_t *out_count);

/* Load persisted max_seq from storage meta table (called at startup) */
uint64_t event_cache_load_max_seq(storage_context_t *storage);

/* Save max_seq to storage meta table (called on flush) */
bool event_cache_save_max_seq(storage_context_t *storage, uint64_t max_seq);

#endif /* EVENT_CACHE_H_ */