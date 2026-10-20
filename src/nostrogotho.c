#include "nostrogotho.h"
#include <string.h>
#include <stdio.h>

static void tag_release(tag_t *tag);

/* ============================================================================
 * Event Allocation and Deallocation
 * ============================================================================ */

/* event_alloc - Allocate a new zero-initialized event structure
 * 
 * Allocates and initializes a new event_t on the heap. All fields are
 * zero-initialized: fixed buffers are cleared, pointers are NULL, and
 * numeric fields are 0.
 * 
 * Returns: pointer to new event_t on success, NULL on malloc failure
 * 
 * Caller responsibility: Must call event_free() to release memory
 */
event_t *event_alloc(void) {
    event_t *ev = (event_t *)malloc(sizeof(event_t));
    if (!ev) return NULL;
    
    memset(ev, 0, sizeof(event_t));
    return ev;
}

/* event_release - Release an event's dynamically allocated fields
 * 
 * Frees the heap-allocated fields of an event_t (tags_json and content)
 * and nulls them out. Does NOT free the event_t struct itself, so it is
 * safe to call on stack-allocated events.
 * 
 * Args: ev - pointer to event (NULL-safe, does nothing if NULL)
 */
void event_release(event_t *ev) {
    if (!ev) return;
    
    if (ev->tags_json) {
        free(ev->tags_json);
        ev->tags_json = NULL;
    }
    if (ev->content) {
        free(ev->content);
        ev->content = NULL;
    }
}

/* event_free - Free an event and all its dynamically allocated memory
 * 
 * Safely releases an event_t structure and its contents:
 * - Frees tags_json if allocated
 * - Frees content if allocated
 * - Frees the event structure itself
 * 
 * Args: ev - pointer to event (NULL-safe, does nothing if NULL)
 * Note: Only use for heap-allocated events (from event_alloc()).
 *       For stack-allocated events, use event_release() instead.
 */
void event_free(event_t *ev) {
    if (!ev) return;
    
    event_release(ev);
    free(ev);
}

/* event_dup - Deep-copy an event onto the heap. The single deep-copy
 * implementation in the codebase: the event cache and the worker threads
 * both use it to take ownership across a handoff. */
event_t *event_dup(const event_t *src) {
    event_t *dst;
    if (!src) return NULL;

    dst = event_alloc();
    if (!dst) return NULL;

    memcpy(dst->id, src->id, sizeof(dst->id));
    memcpy(dst->pubkey, src->pubkey, sizeof(dst->pubkey));
    memcpy(dst->sig, src->sig, sizeof(dst->sig));
    dst->created_at = src->created_at;
    dst->kind = src->kind;

    if (src->tags_json && src->tags_json_len > 0) {
        dst->tags_json = (char *)malloc(src->tags_json_len + 1);
        if (!dst->tags_json) {
            event_free(dst);
            return NULL;
        }
        memcpy(dst->tags_json, src->tags_json, src->tags_json_len + 1);
        dst->tags_json_len = src->tags_json_len;
    }

    if (src->content && src->content_len > 0) {
        dst->content = (char *)malloc(src->content_len + 1);
        if (!dst->content) {
            event_free(dst);
            return NULL;
        }
        memcpy(dst->content, src->content, src->content_len + 1);
        dst->content_len = src->content_len;
    }

    return dst;
}

/* ============================================================================
 * Filter Deallocation
 * ============================================================================ */

/* filter_release - Release a filter's dynamically allocated fields
 *
 * Frees ids/authors/kinds/tags/search and nulls them out. Does NOT free the
 * filter_t struct itself, so it is safe for stack-allocated filters.
 */
void filter_release(filter_t *f) {
    if (!f) return;

    if (f->ids) {
        for (size_t i = 0; i < f->ids_count; i++) {
            free(f->ids[i]);
        }
        free(f->ids);
        f->ids = NULL;
        f->ids_count = 0;
    }

    if (f->authors) {
        for (size_t i = 0; i < f->authors_count; i++) {
            free(f->authors[i]);
        }
        free(f->authors);
        f->authors = NULL;
        f->authors_count = 0;
    }

    free(f->author_slots);
    f->author_slots = NULL;
    f->author_slots_mask = 0;

    if (f->kinds) {
        free(f->kinds);
        f->kinds = NULL;
        f->kinds_count = 0;
    }

    if (f->tags) {
        for (size_t i = 0; i < f->tags_count; i++) {
            tag_release(&f->tags[i]);
        }
        free(f->tags);
        f->tags = NULL;
        f->tags_count = 0;
    }

    if (f->search) {
        free(f->search);
        f->search = NULL;
    }
}

/* ============================================================================
 * Author membership index
 * ============================================================================
 *
 * A filter's author values are 64-char lowercase hex (the parser rejects
 * anything else), so their first 16 bytes carry 64 bits of entropy: enough
 * to hash them. The index turns "is this event's author in the filter?"
 * from a scan over every author into one probe.
 *
 * The matching path runs once per event per filter, so this is the
 * difference between a follow feed of a few thousand people arriving in
 * milliseconds and arriving in seconds.
 */

/* Author values shorter than this cannot be hashed safely (the hash reads
 * the first 16 bytes). Such a filter keeps the linear scan. */
#define FILTER_AUTHOR_HASH_BYTES 16

/* author_hash - Hash a 64-char hex value by its leading bytes.
 *
 * Reads FILTER_AUTHOR_HASH_BYTES bytes: callers guarantee the value is
 * long enough (the parser's values are 64 chars).
 */
static uint64_t author_hash(const char *value) {
    uint64_t low, high;
    memcpy(&low, value, 8);
    memcpy(&high, value + 8, 8);
    uint64_t h = low ^ (high * 0x9E3779B97F4A7C15ULL);
    h ^= h >> 29;
    h *= 0xBF58476D1CE4E5B9ULL;
    h ^= h >> 32;
    return h;
}

/* filter_build_author_index - Build the author membership index.
 *
 * Returns true when the index was built. A filter without authors, or with
 * an author value too short to hash, keeps the linear scan (the matcher
 * falls back to it).
 */
bool filter_build_author_index(filter_t *f) {
    if (!f) return false;
    free(f->author_slots);
    f->author_slots = NULL;
    f->author_slots_mask = 0;
    if (!f->authors || f->authors_count == 0) return false;

    for (size_t i = 0; i < f->authors_count; i++) {
        if (!f->authors[i] || strlen(f->authors[i]) < FILTER_AUTHOR_HASH_BYTES) {
            return false;
        }
    }

    size_t slots = 16;
    while (slots < f->authors_count * 2) slots *= 2;
    uint32_t *table = (uint32_t *)calloc(slots, sizeof(uint32_t));
    if (!table) return false;

    for (size_t i = 0; i < f->authors_count; i++) {
        size_t slot = (size_t)author_hash(f->authors[i]) & (slots - 1);
        while (table[slot] != 0) {
            slot = (slot + 1) & (slots - 1);
        }
        table[slot] = (uint32_t)(i + 1);
    }

    f->author_slots = table;
    f->author_slots_mask = slots - 1;
    return true;
}

/* filter_has_author - Is `pubkey` one of the filter's authors?
 *
 * A filter value matches when it is a prefix of the pubkey (the values the
 * parser accepts are full 64-char hex, so this is an exact match). With an
 * index the answer is one probe; without one it is a scan.
 */
bool filter_has_author(const filter_t *f, const char *pubkey) {
    if (!f || !f->authors || f->authors_count == 0) return true;
    if (!pubkey) return false;

    if (f->author_slots) {
        /* The hash reads 16 bytes: a shorter pubkey cannot be hashed (and
         * cannot match a 64-char filter value either). */
        if (memchr(pubkey, '\0', FILTER_AUTHOR_HASH_BYTES) != NULL) {
            return false;
        }
        size_t slot = (size_t)author_hash(pubkey) & f->author_slots_mask;
        while (f->author_slots[slot] != 0) {
            const char *value = f->authors[f->author_slots[slot] - 1];
            if (strncmp(pubkey, value, strlen(value)) == 0) return true;
            slot = (slot + 1) & f->author_slots_mask;
        }
        return false;
    }

    for (size_t i = 0; i < f->authors_count; i++) {
        if (strncmp(pubkey, f->authors[i], strlen(f->authors[i])) == 0) return true;
    }
    return false;
}

/* ============================================================================
 * Tag Allocation and Deallocation
 * ============================================================================ */

/* tag_alloc - Allocate a tag structure with capacity for element_count elements
 * 
 * Creates a new tag_t with a pre-allocated elements array. The tag is
 * initialized with count=0 (no elements yet), but can hold up to
 * element_count string pointers.
 * 
 * Args: element_count - maximum number of elements this tag can hold
 * Returns: pointer to new tag_t on success, NULL on malloc failure
 * 
 * Caller responsibility: Must call tag_free() to release memory
 * 
 * Note: The caller should populate elements array and increment count as needed
 */
tag_t *tag_alloc(size_t element_count) {
    tag_t *tag = (tag_t *)malloc(sizeof(tag_t));
    if (!tag) return NULL;
    
    tag->elements = (char **)malloc(element_count * sizeof(char *));
    if (!tag->elements) {
        free(tag);
        return NULL;
    }
    
    tag->count = 0;
    tag->capacity = element_count;
    memset(tag->elements, 0, element_count * sizeof(char *));
    return tag;
}

static void tag_release(tag_t *tag) {
    if (!tag) return;

    if (tag->elements) {
        for (size_t i = 0; i < tag->count; i++) {
            free(tag->elements[i]);
        }
        free(tag->elements);
    }
    tag->elements = NULL;
    tag->count = 0;
    tag->capacity = 0;
}

/* tag_free - Free a tag and all its element strings
 * 
 * Recursively releases a tag_t and all its contents:
 * - Frees each element string in the elements array
 * - Frees the elements array itself
 * - Frees the tag structure
 * 
 * Args: tag - pointer to tag (NULL-safe, does nothing if NULL)
 */
void tag_free(tag_t *tag) {
    if (!tag) return;
    tag_release(tag);
    free(tag);
}
