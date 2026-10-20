#ifndef NOSTROGOTHO_H_
#define NOSTROGOTHO_H_

#include <stdint.h>
#include <stdlib.h>
#include <stdbool.h>
#include <time.h>

/* ============================================================================
 * NOSTROGOTHO - C99 Nostr Relay Server
 * 
 * Core data structures and memory management utilities for Nostr events,
 * filters, and tags. All structures using malloc'd memory require explicit
 * cleanup via their corresponding free functions.
 * 
 * OWNERSHIP MODEL:
 * - event_alloc() -> caller owns, must call event_free()
 * - event_release() -> releases fields only, does NOT free struct (for stack events)
 * - event_free() -> releases fields AND frees struct (for heap events from event_alloc())
 * - filter_release() -> releases fields only, does NOT free struct (for stack filters)
 * - tag_alloc() -> caller owns, must call tag_free()
 * - tag_free() -> releases elements AND frees struct
 * ============================================================================ */

/* Maximum sizes for string fields - must fit in stack-allocated arrays */
#define MAX_ID_SIZE 64          /* Event ID (SHA256 hex) */
#define MAX_PUBKEY_SIZE 64      /* Public key (hex) */
#define MAX_SIG_SIZE 128        /* Schnorr signature (hex) */
#define MAX_CONTENT_SIZE 65536  /* Event content payload */
#define MAX_TAGS_SIZE (1024 * 1024) /* Full tags JSON size: bounds multi-thousand-entry follow lists (NIP-02) */
#define MAX_TAG_ELEMENTS 256    /* Maximum elements in a single tag */
#define MAX_TAG_SIZE 512        /* Maximum size of a tag element */
/* Absolute parse-time tag-count ceiling (DoS bound for the tag scanner);
 * the operator-facing cap is limits.max_event_tags at validation time. */
#define MAX_EVENT_TAGS_PARSE 25000
/* Validation-time serialized event bound: replaces 64 KiB so follow lists
 * of several thousand entries publish; WS message cap stays 5 MiB. */
#define MAX_EVENT_SERIALIZED_SIZE (1024 * 1024)

/* ============================================================================
 * event_t - Represents a single Nostr event
 * 
 * A Nostr event is the fundamental data structure containing a message,
 * metadata, and cryptographic proof of authenticity.
 * 
 * Fields:
 *   id[MAX_ID_SIZE+1]      - SHA256 hash of event data (hex string, null-terminated)
 *   pubkey[MAX_PUBKEY_SIZE+1] - Author's public key (hex string, null-terminated)
 *   created_at             - Unix timestamp when event was created
 *   kind                   - Event type code (0-based integer)
 *   tags_json              - Tags as JSON array string (malloc'd, may be NULL)
 *   tags_json_len          - Length of tags JSON (excluding null terminator)
 *   content                - Event content/message (malloc'd, may be NULL)
 *   content_len            - Length of content (excluding null terminator)
 *   sig[MAX_SIG_SIZE+1]    - Schnorr signature proof (hex string, null-terminated)
 * 
 * Memory management:
 *   - tags_json and content are dynamically allocated and must be freed
 *   - Use event_alloc() and event_free() for proper lifecycle management
 *   - Fixed fields (id, pubkey, sig) are stack-allocated (bounded)
 * ============================================================================ */
typedef struct {
    char id[MAX_ID_SIZE + 1];
    char pubkey[MAX_PUBKEY_SIZE + 1];
    time_t created_at;
    int kind;
    char *tags_json;
    size_t tags_json_len;
    char *content;
    size_t content_len;
    char sig[MAX_SIG_SIZE + 1];
} event_t;

/* ============================================================================
 * tag_t - Represents a single Nostr tag
 * 
 * Tags are arrays of strings attached to events. A tag is typically:
 *   ["tag_name", "value1", "value2", ...]
 * 
 * Fields:
 *   elements  - Array of string pointers (malloc'd elements array)
 *   count     - Number of elements currently in the tag (0 to MAX_TAG_ELEMENTS)
 * 
 * Memory management:
 *   - Both the elements array and each element string are malloc'd
 *   - Use tag_alloc() and tag_free() for proper lifecycle management
 *   - tag_alloc(n) allocates capacity for n elements but count starts at 0
 * ============================================================================ */
typedef struct {
    char **elements;
    size_t count;
    size_t capacity;
} tag_t;

/* ============================================================================
 * filter_t - Represents a Nostr subscription filter (NIP-01)
 * 
 * Filters specify which events a client wants to receive. Multiple filters
 * in a subscription are OR'd together (send if ANY filter matches).
 * Within a filter, all criteria are AND'd (event must match ALL).
 * 
 * Fields:
 *   ids, ids_count         - Event IDs to match (can be full or prefixes)
 *   authors, authors_count - Author pubkeys to match (can be full or prefixes)
 *   kinds, kinds_count     - Event kinds to match
 *   tags, tags_count       - Tag filters (e.g., tag name "e" with values)
 *   since                  - Minimum created_at (0 = no limit)
 *   until                  - Maximum created_at (0 = no limit)
 *   limit                  - Maximum number of events to return (default 500)
 *   search                 - Full-text search in content (optional)
 * 
 * Memory management:
 *   - All pointer arrays and strings are malloc'd
 *   - Use filter_release() to release the owned fields
 * ============================================================================ */
typedef struct {
    char **ids;
    size_t ids_count;
    
    char **authors;
    size_t authors_count;
    /* Membership index over `authors` (open addressing; a slot holds the
     * author index + 1, 0 = empty). The matching path runs per event, so a
     * linear scan over the authors made every REQ cost
     * O(cached events x authors) -- the reason a follow feed of a few
     * thousand people missed its latency budget. NULL = no index, and the
     * matcher falls back to a linear scan. */
    uint32_t *author_slots;
    size_t author_slots_mask;
    
    int *kinds;
    size_t kinds_count;
    
    tag_t *tags;
    size_t tags_count;
    
    time_t since;
    time_t until;
    int limit;
    
    char *search;
} filter_t;

/* ============================================================================
 * Memory Management Functions
 * ============================================================================ */

/* event_alloc - Allocate and zero-initialize an event structure
 * Returns: pointer to new event, or NULL on allocation failure
 * OWNERSHIP: TRANSFERS ownership to caller
 * Caller: must call event_free() to release */
event_t *event_alloc(void);

/* event_release - Release an event's dynamically allocated fields
 * Args: ev - pointer to event (NULL-safe) - BORROWED
 * Note: Frees tags_json and content if allocated, but does NOT free the
 *       event_t struct itself. Use this for stack-allocated events.
 *       For heap-allocated events (from event_alloc()), use event_free().
 * OWNERSHIP: BORROWS event - does NOT take ownership */
void event_release(event_t *ev);

/* event_free - Free an event and its dynamically allocated fields
 * Args: ev - pointer to event (NULL-safe) - OWNED
 * Note: Frees tags_json and content if allocated, then frees the struct.
 *       Only use for heap-allocated events (from event_alloc()).
 * OWNERSHIP: TAKES ownership - caller must not use after call */
void event_free(event_t *ev);

/* event_dup - Deep-copy an event onto the heap
 * Args: src - event to copy (NULL-safe) - BORROWED
 * Returns: new heap event owned by caller, or NULL on failure/OOM
 * OWNERSHIP: TRANSFERS ownership of the copy to caller.
 * Thread safety: pure (malloc/memcpy only); safe when src is exclusively
 * owned by the calling thread. Used to hand events to worker threads. */
event_t *event_dup(const event_t *src);

/* filter_release - Release a filter's dynamically allocated fields
 * Args: f - pointer to filter (NULL-safe) - BORROWED
 * Note: Frees ids/authors/kinds/tags/search but does NOT free the filter_t
 *       struct itself. Use this for stack-allocated filters (e.g. those
 *       filled by json_parse_filter()).
 * OWNERSHIP: BORROWS filter - does NOT take ownership */
void filter_release(filter_t *f);

/* filter_build_author_index - Build the O(1) author membership index.
 *
 * Call it once the filter's authors are final (after parsing or building
 * them). Returns false when the filter has no authors or holds a value too
 * short to hash; the matcher then keeps the linear scan.
 * OWNERSHIP: BORROWS filter - the index is freed by filter_release() */
bool filter_build_author_index(filter_t *f);

/* filter_has_author - Is `pubkey` one of the filter's authors?
 *
 * A filter value matches when it is a prefix of the pubkey (the values the
 * parser accepts are full 64-char hex, so this is an exact match). With an
 * index the answer costs one probe; without one it costs a scan.
 * OWNERSHIP: BORROWS filter and pubkey */
bool filter_has_author(const filter_t *f, const char *pubkey);

/* tag_alloc - Allocate a tag structure with capacity for element_count strings
 * Args: element_count - maximum elements this tag can hold
 * Returns: pointer to new tag with count=0, or NULL on failure
 * OWNERSHIP: TRANSFERS ownership to caller
 * Note: Allocates the elements array but leaves count at 0 */
tag_t *tag_alloc(size_t element_count);

/* tag_free - Free a tag and all its element strings
 * Args: tag - pointer to tag (NULL-safe) - OWNED
 * Note: Frees both the elements array and each element string
 * OWNERSHIP: TAKES ownership - caller must not use after call */
void tag_free(tag_t *tag);

#endif /* NOSTROGOTHO_H_ */
