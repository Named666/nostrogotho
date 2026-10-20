#ifndef EVENT_TAGS_H
#define EVENT_TAGS_H

#include <stdbool.h>
#include <stddef.h>
#include "nostrogotho.h"
#include "storage.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * Event Tag Helpers - Generic, Future-Proof API
 * ============================================================================
 * 
 * Events are the primary object. Tags are JSON arrays of strings inside events.
 * Every tag: ["name", "value1", "value2", ...]
 * 
 * This API makes NO assumptions about tag structure. NIPs decide which tags
 * to parse and how to interpret their values.
 * 
 * All functions return malloc'd memory. Free with corresponding free function.
 * ============================================================================ */

/* ---- Core: Iteration ---- */

/* Iterate all tags in event. Callback receives (name, values_array, count).
 * values_array = tag[1..] (NULL-terminated).
 * Return false to stop iteration. */
typedef bool (*event_tag_iter_cb)(const char *name, char **values, size_t count, void *ctx);

void event_tags_foreach(const event_t *event, event_tag_iter_cb cb, void *ctx);

/* ---- Core: Lookup by Name ---- */

/* Get FIRST tag matching name. Returns malloc'd NULL-terminated array of values (tag[1..]).
 * Example: ["e", "id", "relay", "reply"] -> ["id", "relay", "reply", NULL]
 * Free with event_tag_free(). */
char **event_tag_get(const event_t *event, const char *name);

/* Get ALL tags matching name. Returns malloc'd array of value-arrays (NULL-terminated outer).
 * Example: multiple ["p", "pk1"], ["p", "pk2"] -> [ ["pk1", NULL], ["pk2", NULL], NULL ]
 * Free with event_tag_free_all(). */
char ***event_tag_get_all(const event_t *event, const char *name, size_t *out_count);

/* ---- Core: First Value (Most Common) ---- */

/* Get first value (tag[1]) for a tag name. Returns strdup'd string or NULL.
 * Free with free(). */
char *event_tag_value(const event_t *event, const char *name);

/* ---- Existence / Counting ---- */

bool event_tag_has(const event_t *event, const char *name);
bool event_tag_has_value(const event_t *event, const char *name, const char *value);
size_t event_tag_count(const event_t *event, const char *name);

/* ---- Free Helpers ---- */

void event_tag_free(char **values);              // for event_tag_get()
void event_tag_free_all(char ***values, size_t count); // for event_tag_get_all()

/* ---- Tag Index Extraction (NIP-01 queryable set: e, p, a) ----
 *
 * Growable list of (tag_name, tag_value) entries fed to the storage
 * event_tag_index. tag_name points to a static string; tag_value owns a
 * heap copy. Unlike the old fixed 64-slot stack extractors in nip01.c /
 * event_cache.c, the list grows with the event, so multi-thousand-entry
 * follow lists (NIP-02 kind 3) stay fully searchable via #p at every
 * position.
 *
 * e/p policy: values that are not 64-char lowercase hex are skipped. The
 * filter parser accepts only hex64 values for #e/#p, so a non-hex element
 * (relay URL, petname) can never match a parsed filter and would only
 * amplify index rows; event_tag_has_value() live matching keeps the full
 * semantics. All 'a' values are indexed (addressable ids are not hex).
 */

typedef struct event_tags_index_list {
    storage_tag_match_t *items; /* owned array; freed by event_tags_index_free */
    size_t count;
    size_t capacity;
} event_tags_index_list_t;

/* Append one entry: name is borrowed (static), value is strdup'd.
 * Returns false on allocation failure; the list stays valid for freeing. */
bool event_tags_index_push(event_tags_index_list_t *list, const char *name, const char *value);

/* Collect the queryable index entries of event (e/p/a). Returns false only
 * on allocation failure, in which case *list is reset to empty. */
bool event_tags_collect_indexed(const event_t *event, event_tags_index_list_t *list);

/* Release list contents (call after the storage insert). */
void event_tags_index_free(event_tags_index_list_t *list);

#ifdef __cplusplus
}
#endif

#endif