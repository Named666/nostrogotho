#include "event_cache.h"
#include "protocol/event_tags.h"
#include "protocol/tag_iter.h"
#include "storage.h"
#include "subscriptions/subscription_manager.h"
#include "log.h"
#include <sqlite3.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* Forward declaration for filter matching (defined in subscription_manager.c) */
extern bool event_matches_filter(const filter_t *filter, const event_t *event);

/* ============================================================================
 * EVENT_CACHE.C - In-Memory Event Cache Implementation
 * 
 * Bounded ring buffer with monotonic sequence numbers for replay.
 * All operations are single-threaded (event loop).
 * ============================================================================ */

/* Default configuration values */
#define DEFAULT_CACHE_CAPACITY 16384
#define DEFAULT_FLUSH_MS 50
#define DEFAULT_FLUSH_BATCH 500
#define DEFAULT_OK_BATCH_SIZE 64
#define DEFAULT_OK_BATCH_TIMEOUT_US 1000

/* Helper: Check if kind is in durable_kinds list */
static bool is_durable_kind(const event_cache_t *cache, int kind) {
    if (!cache || !cache->durable_kinds || cache->durable_kinds_count == 0) return false;
    for (size_t i = 0; i < cache->durable_kinds_count; i++) {
        if (cache->durable_kinds[i] == kind) return true;
    }
    return false;
}

/* Ring slot of the i-th live entry, oldest first (i = 0 is the oldest).
 * The live window is the `count` slots ending just before `head`, so the
 * slot walks the ring from the oldest entry forward. */
static size_t event_cache_slot_at(const event_cache_t *cache, size_t i) {
    return (cache->head + cache->cap - cache->count + i) % cache->cap;
}

/* Helper: Extract indexable tags (e, p, a) from event for tag index.
 * Shared with nip01.c via event_tags_collect_indexed(): grows with the
 * event (no 64-entry clip) and matches the parser-reachable query set
 * (hex64-only e/p values). Both insert paths must agree so stored/live
 * #p semantics stay identical. */

/* ============================================================================
 * Dedup hash index (event ID -> ring slot)
 *
 * The event ID is already a hash (64 hex chars of sha256), so the index key
 * is the ID itself. Open addressing with linear probing; no tombstones —
 * deletion shifts the trailing cluster back. Load is kept <= 0.5 by sizing
 * the table at >= 2x ring capacity.
 * ============================================================================ */

/* The event ID is already a hash (sha256, hex-encoded), so no hash function
 * is needed: decode the first 8 hex chars into 32 uniform bits and mask to
 * the table size. Hex carries 4 entropy bits per char; using raw chars as
 * an index would give 16 buckets, decoding gives 2^32. */
static unsigned id_hex_val(char c) {
    if (c >= '0' && c <= '9') return (unsigned)(c - '0');
    if (c >= 'a' && c <= 'f') return (unsigned)(c - 'a' + 10);
    if (c >= 'A' && c <= 'F') return (unsigned)(c - 'A' + 10);
    return 0;
}

/* Decode 8 hex chars starting at byte offset `off` into 32 bits.
 * Short input yields a partial value; never reads past the terminator. */
static uint32_t id_prefix32_at(const char *id, size_t off) {
    uint32_t v = 0;
    size_t i;
    for (i = 0; i < 8 && id[off + i]; i++) {
        v = (v << 4) | id_hex_val(id[off + i]);
    }
    return v;
}

#define id_prefix32(id) id_prefix32_at((id), 0)

/* Duplicate pre-screen bloom. The ID is already uniform hash output, so
 * h1/h2 come straight from its hex: Kirsch-Mitzenmacher double hashing
 * gives k=7 probes with no second hash function. */
#define ID_BLOOM_K 7

/* The k probe bit positions for one ID (double hashing: h1 + i*h2). */
static void id_bloom_probes(const event_cache_t *cache, const char *id,
                            uint32_t *bits) {
    uint32_t h1 = id_prefix32(id);
    uint32_t h2 = id_prefix32_at(id, 8) | 1u; /* odd: full period over 2^n */
    for (int i = 0; i < ID_BLOOM_K; i++) {
        bits[i] = (h1 + (uint32_t)i * h2) & cache->id_bloom_mask;
    }
}

static void id_bloom_add(event_cache_t *cache, const char *id) {
    uint32_t bits[ID_BLOOM_K];
    if (!cache || !cache->id_bloom || !id) return;
    id_bloom_probes(cache, id, bits);
    for (int i = 0; i < ID_BLOOM_K; i++) {
        cache->id_bloom[bits[i] >> 3] |= (uint8_t)(1u << (bits[i] & 7));
    }
    cache->id_bloom_adds++;
}

static bool id_bloom_maybe_seen(event_cache_t *cache, const char *id) {
    uint32_t bits[ID_BLOOM_K];
    if (!cache || !cache->id_bloom || !id) return false;
    id_bloom_probes(cache, id, bits);
    for (int i = 0; i < ID_BLOOM_K; i++) {
        if (!(cache->id_bloom[bits[i] >> 3] & (uint8_t)(1u << (bits[i] & 7)))) {
            return false;
        }
    }
    return true;
}

/* Rebuild the bloom from the live ring (after compactions and when churn
 * from evictions outgrows the live set: evicted IDs can't be deleted, so
 * without rebuilds the false-positive rate would climb with total adds). */
static void id_bloom_rebuild(event_cache_t *cache) {
    size_t i;
    if (!cache || !cache->id_bloom) return;
    memset(cache->id_bloom, 0, cache->id_bloom_bytes);
    cache->id_bloom_adds = 0;
    for (i = 0; i < cache->count; i++) {
        size_t idx = event_cache_slot_at(cache, i);
        if (cache->ring[idx].event) {
            id_bloom_add(cache, cache->ring[idx].event->id);
        }
    }
    /* Adds during rebuild counted above; reset so the churn trigger below
     * measures evictions since a clean table. */
    cache->id_bloom_adds = 0;
}

static bool id_bloom_init(event_cache_t *cache, size_t ring_cap) {
    size_t bits = 64;
    /* 32 bits per live slot at 2x churn headroom keeps fp ~1e-4; power of
     * two for mask indexing. 64KB at the default 16k capacity. */
    while (bits < ring_cap * 32) bits *= 2;
    cache->id_bloom = (uint8_t *)calloc(1, bits / 8);
    if (!cache->id_bloom) return false;
    cache->id_bloom_bytes = bits / 8;
    cache->id_bloom_mask = (uint32_t)(bits - 1);
    cache->id_bloom_adds = 0;
    return true;
}

static char *id_slot_key(event_cache_t *cache, size_t pos) {
    return cache->id_index_ids + pos * (MAX_ID_SIZE + 1);
}

/* Insert without load check (callers guarantee room). Overwrites on rehash. */
static void id_index_insert_at(event_cache_t *cache, const char *id, size_t slot) {
    size_t mask = cache->id_index_cap - 1;
    size_t pos = (size_t)(id_prefix32(id) & (uint32_t)mask);
    while (cache->id_index_slots[pos] != EVENT_CACHE_IDX_EMPTY) {
        pos = (pos + 1) & mask;
    }
    memcpy(id_slot_key(cache, pos), id, MAX_ID_SIZE + 1);
    cache->id_index_slots[pos] = slot;
}

static bool id_index_init(event_cache_t *cache, size_t ring_cap) {
    size_t cap = 64;
    while (cap < ring_cap * 2) cap *= 2;
    cache->id_index_ids = (char *)calloc(cap, MAX_ID_SIZE + 1);
    cache->id_index_slots = (size_t *)malloc(cap * sizeof(size_t));
    if (!cache->id_index_ids || !cache->id_index_slots) {
        free(cache->id_index_ids);
        free(cache->id_index_slots);
        cache->id_index_ids = NULL;
        cache->id_index_slots = NULL;
        return false;
    }
    for (size_t i = 0; i < cap; i++) cache->id_index_slots[i] = EVENT_CACHE_IDX_EMPTY;
    cache->id_index_cap = cap;
    return true;
}

static void id_index_clear(event_cache_t *cache) {
    if (!cache || !cache->id_index_slots) return;
    for (size_t i = 0; i < cache->id_index_cap; i++) {
        cache->id_index_slots[i] = EVENT_CACHE_IDX_EMPTY;
    }
}

/* Rebuild the whole index from the ring (after compactions). O(n). */
static void id_index_rebuild(event_cache_t *cache) {
    if (!cache || !cache->id_index_slots) return;
    id_index_clear(cache);
    for (size_t i = 0; i < cache->count; i++) {
        size_t idx = event_cache_slot_at(cache, i);
        if (cache->ring[idx].event) {
            id_index_insert_at(cache, cache->ring[idx].event->id, idx);
        }
    }
}

/* Find the table position holding id; false when absent. */
static bool id_index_locate(event_cache_t *cache, const char *id, size_t *pos_out) {
    size_t mask, pos, guard;
    if (!cache || !cache->id_index_slots || !id) return false;
    mask = cache->id_index_cap - 1;
    pos = (size_t)(id_prefix32(id) & (uint32_t)mask);
    guard = 0;
    while (cache->id_index_slots[pos] != EVENT_CACHE_IDX_EMPTY && guard <= cache->id_index_cap) {
        if (strcmp(id_slot_key(cache, pos), id) == 0) {
            if (pos_out) *pos_out = pos;
            return true;
        }
        pos = (pos + 1) & mask;
        guard++;
    }
    return false;
}

/* Delete id from the index, shifting the trailing cluster back so probes
 * that passed through this slot still terminate correctly. */
static void id_index_remove(event_cache_t *cache, const char *id) {
    size_t mask, pos;
    if (!id_index_locate(cache, id, &pos)) return;
    mask = cache->id_index_cap - 1;
    cache->id_index_slots[pos] = EVENT_CACHE_IDX_EMPTY;
    /* Reinsert the trailing cluster so probes stay intact. */
    pos = (pos + 1) & mask;
    while (cache->id_index_slots[pos] != EVENT_CACHE_IDX_EMPTY) {
        char tmp[MAX_ID_SIZE + 1];
        size_t moved_slot = cache->id_index_slots[pos];
        memcpy(tmp, id_slot_key(cache, pos), sizeof(tmp));
        cache->id_index_slots[pos] = EVENT_CACHE_IDX_EMPTY;
        id_index_insert_at(cache, tmp, moved_slot);
        pos = (pos + 1) & mask;
    }
}

/* Create event cache with configuration */
event_cache_t *event_cache_create(const event_cache_config_t *config) {
    event_cache_t *cache = (event_cache_t *)calloc(1, sizeof(event_cache_t));
    if (!cache) return NULL;
    
    size_t capacity = config && config->capacity > 0 ? config->capacity : DEFAULT_CACHE_CAPACITY;
    cache->cap = capacity;
    cache->ring = (cached_event_t *)calloc(capacity, sizeof(cached_event_t));
    if (!cache->ring) {
        free(cache);
        return NULL;
    }
    if (!id_index_init(cache, capacity)) {
        free(cache->ring);
        free(cache);
        return NULL;
    }
    if (!id_bloom_init(cache, capacity)) {
        free(cache->id_index_ids);
        free(cache->id_index_slots);
        free(cache->ring);
        free(cache);
        return NULL;
    }
    
    cache->head = 0;
    cache->count = 0;
    cache->next_seq = 1;
    cache->persisted_seq = 0;
    cache->flush_ms = config && config->flush_ms > 0 ? config->flush_ms : DEFAULT_FLUSH_MS;
    cache->flush_batch = config && config->flush_batch > 0 ? config->flush_batch : DEFAULT_FLUSH_BATCH;
    cache->ok_batch_size = config && config->ok_batch_size > 0 ? config->ok_batch_size : DEFAULT_OK_BATCH_SIZE;
    cache->ok_batch_timeout_us = config && config->ok_batch_timeout_us > 0 ? config->ok_batch_timeout_us : DEFAULT_OK_BATCH_TIMEOUT_US;
    cache->durable_writes = config && config->durable_writes;
    
    if (config && config->durable_kinds_count > 0 && config->durable_kinds) {
        cache->durable_kinds = (int *)malloc(config->durable_kinds_count * sizeof(int));
        if (cache->durable_kinds) {
            memcpy(cache->durable_kinds, config->durable_kinds,
                   config->durable_kinds_count * sizeof(int));
            cache->durable_kinds_count = config->durable_kinds_count;
        }
    }
    
    log_storage_info("EVENT_CACHE", "created: capacity=%zu flush_ms=%u flush_batch=%zu ok_batch_size=%u ok_batch_timeout_us=%u durable_writes=%d",
                     cache->cap, cache->flush_ms, cache->flush_batch, cache->ok_batch_size, cache->ok_batch_timeout_us, cache->durable_writes);
    return cache;
}

/* Destroy event cache */
void event_cache_destroy(event_cache_t *cache) {
    if (!cache) return;
    
    /* Free all cached events */
    for (size_t i = 0; i < cache->count; i++) {
        size_t idx = event_cache_slot_at(cache, i);
        if (cache->ring[idx].event) {
            event_free(cache->ring[idx].event);
            cache->ring[idx].event = NULL;
        }
    }
    
    free(cache->ring);
    cache->ring = NULL;
    free(cache->id_index_ids);
    cache->id_index_ids = NULL;
    free(cache->id_index_slots);
    cache->id_index_slots = NULL;
    cache->id_index_cap = 0;
    free(cache->id_bloom);
    cache->id_bloom = NULL;
    cache->id_bloom_bytes = 0;
    free(cache->durable_kinds);
    cache->durable_kinds = NULL;
    cache->durable_kinds_count = 0;
    
    log_storage_info("EVENT_CACHE", "destroyed");
    free(cache);
}

/* Append core: copy unless adopt (caller transfers an owned event). */
static uint64_t event_cache_append_impl(event_cache_t *cache, event_t *event, bool adopt) {
    if (!cache || !event) return 0;
    
    /* Check if kind is durable (bypasses cache) */
    if (is_durable_kind(cache, event->kind)) {
        return 0;  /* Caller should write synchronously */
    }
    
    /* Backpressure: evict oldest already-persisted entries first.
     * Only reject when every slot holds an unflushed event. */
    while (cache->count >= cache->cap) {
        size_t oldest = (cache->head + cache->cap - cache->count) % cache->cap;
        if (cache->ring[oldest].seq != 0 &&
            cache->ring[oldest].seq <= cache->persisted_seq) {
            if (cache->ring[oldest].event) {
                id_index_remove(cache, cache->ring[oldest].event->id);
                event_free(cache->ring[oldest].event);
            }
            cache->ring[oldest].event = NULL;
            cache->ring[oldest].seq = 0;
            cache->count--;
        } else {
            log_storage_warn("EVENT_CACHE", "full of unflushed events, rejecting (backpressure)");
            return 0;
        }
    }

    /* Take ownership: adopt the caller's event, else deep-copy it. */
    event_t *copy;
    if (adopt) {
        copy = event;
    } else {
        copy = event_dup(event);
        if (!copy) {
            log_storage_error("EVENT_CACHE", "failed to copy event");
            return 0;
        }
    }

    /* Assign sequence and store */
    uint64_t seq = cache->next_seq++;
    size_t slot = cache->head;
    cache->ring[slot].seq = seq;
    cache->ring[slot].event = copy;
    id_index_insert_at(cache, copy->id, slot);
    id_bloom_add(cache, copy->id);
    /* Evictions leave stale bloom bits (no delete); once churn outgrows
     * the live set, rebuild to pin the false-positive rate. Amortized O(1)
     * per append: one O(n) pass per n evicted adds. */
    if (cache->count > 0 && cache->id_bloom_adds > cache->count) {
        id_bloom_rebuild(cache);
    }
    cache->head = (cache->head + 1) % cache->cap;
    cache->count++;
    cache->pending++;
    
    log_storage_debug("EVENT_CACHE", "appended seq=%llu kind=%d id=%.16s count=%zu",
                      (unsigned long long)seq, event->kind, event->id, cache->count);
    return seq;
}

/* Append event to cache (deep copy; caller retains ownership). */
uint64_t event_cache_append(event_cache_t *cache, const event_t *event) {
    return event_cache_append_impl(cache, (event_t *)event, false);
}

/* Append an owned event (adopt, no copy). Caller retains ownership on
 * failure (0) and must free. */
uint64_t event_cache_append_owned(event_cache_t *cache, event_t *event) {
    return event_cache_append_impl(cache, event, true);
}

/* Get event by ID from cache (hash index; bytes-compare on the ID hash). */
event_t *event_cache_get_by_id(event_cache_t *cache, const char *id) {
    size_t pos, slot;
    event_t *ev;
    if (!cache || !id || cache->count == 0) return NULL;
    if (!id_index_locate(cache, id, &pos)) return NULL;
    slot = cache->id_index_slots[pos];
    if (slot >= cache->cap) return NULL;
    ev = cache->ring[slot].event;
    /* Stale-slot guard: index and ring are maintained together, but never
     * trust a slot without verifying the bytes. */
    if (!ev || strcmp(ev->id, id) != 0) return NULL;
    return event_dup(ev);
}

bool event_cache_is_duplicate(event_cache_t *cache, const char *id) {
    size_t pos, slot;
    event_t *ev;
    if (!cache || !id || cache->count == 0) return false;
    /* Bloom first: a miss is a definite non-duplicate (no false
     * negatives), skipping the index probe for genuinely new events. */
    if (!id_bloom_maybe_seen(cache, id)) return false;
    /* Hit needs the exact check (bloom false positives possible). Same
     * stale-slot guard as get_by_id; no copy: boolean only. */
    if (!id_index_locate(cache, id, &pos)) return false;
    slot = cache->id_index_slots[pos];
    if (slot >= cache->cap) return false;
    ev = cache->ring[slot].event;
    if (!ev || strcmp(ev->id, id) != 0) return false;
    return true;
}

bool event_cache_bloom_probe(event_cache_t *cache, const char *id) {
    if (!cache || !id) return false;
    return id_bloom_maybe_seen(cache, id);
}

/* Match filter against event (exposed from subscription_manager) */
extern bool event_matches_filter(const filter_t *filter, const event_t *event);

/* Scan cache for events matching filter */
event_t **event_cache_scan_matches(event_cache_t *cache,
                                    const filter_t *filter,
                                    uint64_t after_seq,
                                    size_t *out_count) {
    if (!cache || !filter || !out_count) return NULL;
    *out_count = 0;
    if (cache->count == 0) return NULL;
    
    /* Pre-allocate array for matches */
    size_t capacity = 16;
    event_t **matches = (event_t **)malloc(capacity * sizeof(event_t *));
    if (!matches) return NULL;
    
    size_t match_count = 0;
    
    /* Search newest-first */
    for (size_t i = 0; i < cache->count; i++) {
        size_t idx = (cache->head + cache->cap - 1 - i) % cache->cap;
        event_t *ev = cache->ring[idx].event;
        if (!ev) continue;
        /* The ring is in insertion order: a persisted event means every
         * older one is in the storage too, and the storage query finds it
         * there. Stopping here keeps the scan proportional to the flush
         * window instead of the whole cache. */
        if (cache->ring[idx].seq <= after_seq) break;
        if (event_matches_filter(filter, ev)) {
            if (match_count >= capacity) {
                capacity *= 2;
                event_t **grown = (event_t **)realloc(matches, capacity * sizeof(event_t *));
                if (!grown) {
                    for (size_t j = 0; j < match_count; j++) event_free(matches[j]);
                    free(matches);
                    return NULL;
                }
                matches = grown;
            }
            matches[match_count++] = event_dup(ev);  /* Return copies */
        }
    }
    
    *out_count = match_count;
    if (match_count == 0) {
        free(matches);
        return NULL;
    }
    return matches;
}

/* Internal: compact ring in-place after removals. Returns new count. */
static size_t event_cache_compact_ring(event_cache_t *cache, bool (*should_remove)(const event_t *ev, void *ctx), void *ctx) {
    size_t src = 0;
    size_t dst = 0;
    for (size_t i = 0; i < cache->count; i++) {
        size_t idx = event_cache_slot_at(cache, i);
        event_t *ev = cache->ring[idx].event;
        if (!ev) continue;
        if (should_remove(ev, ctx)) {
            if (cache->ring[idx].seq > cache->persisted_seq && cache->pending > 0) {
                cache->pending--;
            }
            event_free(ev);
            cache->ring[idx].event = NULL;
            cache->ring[idx].seq = 0;
        } else {
            if (dst != src) {
                cache->ring[dst] = cache->ring[idx];
            }
            dst++;
        }
        src++;
    }
    cache->count = dst;
    cache->head = dst % cache->cap;
    id_index_rebuild(cache);
    /* Removals can't clear bloom bits: rebuild so deleted IDs stop
     * producing (exact-resolved) false positives. */
    id_bloom_rebuild(cache);
    return cache->count;
}

static bool invalidate_pubkey_kind_dtag(const event_t *ev, void *ctx) {
    const struct { const char *pubkey; int kind; const char *d_tag; } *params = ctx;
    if (strcmp(ev->pubkey, params->pubkey) == 0 && ev->kind == params->kind) {
        if (!params->d_tag) {
            return true;  /* Replaceable: same pubkey+kind */
        } else if (event_tag_has_value(ev, "d", params->d_tag)) {
            return true;  /* Addressable: also same d */
        }
    }
    return false;
}

static bool invalidate_by_id(const event_t *ev, void *ctx) {
    const char *id = (const char *)ctx;
    return strcmp(ev->id, id) == 0;
}

static bool invalidate_by_pubkey_before(const event_t *ev, void *ctx) {
    const struct { const char *pubkey; long long before_created_at; } *params = ctx;
    return strcmp(ev->pubkey, params->pubkey) == 0 &&
           (long long)ev->created_at <= params->before_created_at;
}

/* Invalidate cache entries by pubkey/kind/d_tag (for replaceable/addressable).
 * Compacts ring in-place; O(n), no extra allocation. */
void event_cache_invalidate(event_cache_t *cache, const char *pubkey, int kind, const char *d_tag) {
    if (!cache || !pubkey || cache->count == 0) return;
    struct { const char *pubkey; int kind; const char *d_tag; } params = { pubkey, kind, d_tag };
    event_cache_compact_ring(cache, invalidate_pubkey_kind_dtag, &params);
}

/* Invalidate cache entry by event ID (for deletions).
 * Compacts ring in-place. */
void event_cache_invalidate_by_id(event_cache_t *cache, const char *id) {
    if (!cache || !id || cache->count == 0) return;
    event_cache_compact_ring(cache, invalidate_by_id, (void *)id);
}

/* Invalidate cached events from pubkey created at or before `before`
 * (NIP-62 vanish scope). Compacts ring in-place. */
void event_cache_invalidate_by_pubkey(event_cache_t *cache, const char *pubkey,
                                       long long before_created_at) {
    if (!cache || !pubkey || cache->count == 0) return;
    struct { const char *pubkey; long long before_created_at; } params = { pubkey, before_created_at };
    event_cache_compact_ring(cache, invalidate_by_pubkey_before, &params);
}

/* Flush pending events to storage using batch transaction.
 * Legacy synchronous entry point (unit tests, writer-less relay):
 * snapshots the ring, writes, and applies. Single-threaded use only. */
size_t event_cache_flush(event_cache_t *cache, storage_context_t *storage) {
    event_cache_batch_t batch = {0};
    size_t flushed = 0;
    if (!cache || !storage) return 0;
    if (!event_cache_snapshot_batch(cache, cache->flush_batch, &batch)) {
        return 0;
    }
    if (!event_cache_write_batch(storage, batch.events, batch.seqs,
                                 batch.count, &flushed)) {
        event_cache_batch_free(&batch);
        return 0;
    }
    if (flushed > 0) {
        event_cache_apply_flushed(cache, flushed, batch.frontier);
    }
    event_cache_batch_free(&batch);
    return flushed;
}

bool event_cache_snapshot_batch(event_cache_t *cache, size_t max_batch,
                                event_cache_batch_t *batch) {
    size_t to_flush = 0;
    size_t filled = 0;
    if (!cache || !batch || max_batch == 0) return false;
    batch->events = NULL;
    batch->seqs = NULL;
    batch->count = 0;
    batch->frontier = 0;
    if (cache->count == 0) return false;
    for (size_t i = 0; i < cache->count; i++) {
        size_t idx = event_cache_slot_at(cache, i);
        if (cache->ring[idx].seq > cache->persisted_seq) to_flush++;
    }
    if (to_flush == 0) return false;
    if (to_flush > max_batch) to_flush = max_batch;
    batch->events = (event_t **)malloc(to_flush * sizeof(event_t *));
    if (!batch->events) return false;
    batch->seqs = (uint64_t *)malloc(to_flush * sizeof(uint64_t));
    if (!batch->seqs) {
        free(batch->events);
        batch->events = NULL;
        return false;
    }
    for (size_t i = 0; i < cache->count && filled < to_flush; i++) {
        size_t idx = event_cache_slot_at(cache, i);
        if (cache->ring[idx].seq <= cache->persisted_seq) continue;
        if (!cache->ring[idx].event) continue;
        batch->events[filled] = cache->ring[idx].event;
        batch->seqs[filled] = cache->ring[idx].seq;
        batch->frontier = cache->ring[idx].seq;
        filled++;
    }
    if (filled == 0) {
        free(batch->events);
        free(batch->seqs);
        batch->events = NULL;
        batch->seqs = NULL;
        return false;
    }
    batch->count = filled;
    return true;
}

void event_cache_batch_free(event_cache_batch_t *batch) {
    if (!batch) return;
    free(batch->events);
    free(batch->seqs);
    batch->events = NULL;
    batch->seqs = NULL;
    batch->count = 0;
    batch->frontier = 0;
}

bool event_cache_write_batch(storage_context_t *storage,
                             event_t **events, const uint64_t *seqs,
                             size_t count, size_t *flushed_out) {
    storage_transaction_t *tx;
    size_t flushed = 0;
    if (flushed_out) *flushed_out = 0;
    if (!storage || !events || !seqs || count == 0) return false;

    tx = storage->transaction_begin();
    if (!tx) {
        log_storage_error("EVENT_CACHE", "failed to begin transaction for flush");
        return false;
    }

    for (size_t i = 0; i < count; i++) {
        event_tags_index_list_t indexed = {0};
        storage_insert_result_t result;
        if (!events[i]) continue;
        if (!event_tags_collect_indexed(events[i], &indexed)) {
            log_storage_error("EVENT_CACHE", "flush OOM collecting index tags for event %zu", i);
            break; /* Stop on error, keep unflushed entries */
        }
        /* Single-row INSERT, no nested BEGIN/COMMIT: N calls commit
         * atomically on transaction_commit. Cached prepared statements. */
        result = storage->insert_record(events[i], indexed.items, indexed.count);
        event_tags_index_free(&indexed);
        if (result.result == STORAGE_OK || result.result == STORAGE_DUPLICATE) {
            flushed++;
        } else {
            log_storage_error("EVENT_CACHE", "flush failed for event %zu: %s",
                              i, result.error_message);
            break; /* Stop on error, keep unflushed entries */
        }
    }

    /* Commit (meta save folded in: one flush = one fsync). The meta seq is
     * the committed PREFIX frontier (seqs[flushed-1]): partial batches must
     * not advance past uncommitted entries. */
    if (flushed > 0) {
        if (!storage_save_max_seq_tx(tx, seqs[flushed - 1])) {
            log_storage_error("EVENT_CACHE", "failed to save max_seq in flush transaction");
            storage->transaction_rollback(tx);
            return false;
        }
        if (!storage->transaction_commit(tx)) {
            log_storage_error("EVENT_CACHE", "failed to commit flush transaction");
            storage->transaction_rollback(tx);
            return false;
        }
    } else {
        storage->transaction_rollback(tx);
    }

    if (flushed_out) *flushed_out = flushed;
    return true;
}

void event_cache_apply_flushed(event_cache_t *cache, size_t flushed,
                               uint64_t frontier) {
    if (!cache || flushed == 0) return;
    /* Advance over the committed oldest-first prefix. Recompute from live
     * entries (defensive: never advance past a hole); clamp to the batch
     * frontier the writer reported. */
    for (size_t i = 0; i < cache->count && flushed > 0; i++) {
        size_t idx = event_cache_slot_at(cache, i);
        if (cache->ring[idx].seq <= cache->persisted_seq) continue;
        if (!cache->ring[idx].event) continue;
        cache->persisted_seq = cache->ring[idx].seq;
        flushed--;
    }
    if (cache->persisted_seq > frontier) cache->persisted_seq = frontier;
    /* Recompute pending exactly (assigned-but-unflushed). */
    {
        size_t unflushed = 0;
        for (size_t j = 0; j < cache->count; j++) {
            size_t idx = event_cache_slot_at(cache, j);
            if (cache->ring[idx].seq > cache->persisted_seq) unflushed++;
        }
        cache->pending = unflushed;
    }
    log_storage_info("EVENT_CACHE", "flushed events, persisted_seq=%llu",
                     (unsigned long long)cache->persisted_seq);
}

/* Get next sequence number */
uint64_t event_cache_next_seq(const event_cache_t *cache) {
    return cache ? cache->next_seq : 0;
}


/* Get persisted sequence number */
uint64_t event_cache_persisted_seq(const event_cache_t *cache) {
    return cache ? cache->persisted_seq : 0;
}

/* Assigned-but-unflushed entry count (flush trigger / introspection) */
size_t event_cache_pending_count(const event_cache_t *cache) {
    return cache ? cache->pending : 0;
}

/* Check if cache is full */
bool event_cache_is_full(const event_cache_t *cache) {
    return cache && cache->count >= cache->cap;
}

/* Replay events since sequence number */
event_t **event_cache_replay_since(event_cache_t *cache,
                                    uint64_t since_seq,
                                    size_t *out_count) {
    if (!cache || !out_count) return NULL;
    *out_count = 0;
    if (cache->count == 0) return NULL;
    
    /* Count matches first */
    size_t match_count = 0;
    for (size_t i = 0; i < cache->count; i++) {
        size_t idx = event_cache_slot_at(cache, i);  /* Oldest-first */
        if (cache->ring[idx].seq >= since_seq && cache->ring[idx].event) {
            match_count++;
        }
    }
    
    if (match_count == 0) return NULL;
    
    event_t **events = (event_t **)malloc(match_count * sizeof(event_t *));
    if (!events) return NULL;
    
    size_t filled = 0;
    for (size_t i = 0; i < cache->count && filled < match_count; i++) {
        size_t idx = event_cache_slot_at(cache, i);  /* Oldest-first */
        if (cache->ring[idx].seq >= since_seq && cache->ring[idx].event) {
            events[filled++] = event_dup(cache->ring[idx].event);
        }
    }
    
    *out_count = filled;
    return events;
}

/* ============================================================================
 * Meta table for max_seq persistence
 * ============================================================================ */

/* Load max_seq from meta table */
uint64_t event_cache_load_max_seq(storage_context_t *storage) {
    (void)storage;  /* Uses internal db_conn via storage_load_max_seq */
    return storage_load_max_seq();
}

/* Save max_seq to meta table */
bool event_cache_save_max_seq(storage_context_t *storage, uint64_t max_seq) {
    (void)storage;  /* Uses internal db_conn via storage_save_max_seq */
    return storage_save_max_seq(max_seq);
}