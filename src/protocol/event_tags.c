#include "event_tags.h"
#include "tag_iter.h"
#include "storage.h"
#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * Internal: Build values array from a tag (mg_str)
 * Returns malloc'd NULL-terminated array of tag[1..] values.
 * Caller frees with event_tag_free().
 *
 * Decodes through tag_iter_element (mg_json_get_str + fallback decoder),
 * never raw tokens: the old raw-token copy kept the surrounding JSON
 * quotes (e.g. `"abc..."` instead of `abc...`), so indexed tag values
 * never equalled filter values and every stored tag query came back empty.
 * ============================================================================ */
static char **build_values_array(struct mg_str tag) {
    size_t elem_count = 0;
    char **values = NULL;
    size_t idx = 0;
    tag_iter_t it;

    /* Count values (tag[1..]); element 0 is the tag name. */
    tag_iter_init_tag(&it, tag);
    for (;;) {
        char *v = tag_iter_element(&it, elem_count + 1);
        if (!v) break;
        free(v);
        elem_count++;
        if (elem_count > MAX_TAG_ELEMENTS) break;
    }
    if (elem_count == 0 || elem_count > MAX_TAG_ELEMENTS) return NULL;

    values = calloc(elem_count + 1, sizeof(char *));
    if (!values) return NULL;

    tag_iter_init_tag(&it, tag);
    for (idx = 0; idx < elem_count; idx++) {
        values[idx] = tag_iter_element(&it, idx + 1);
        if (!values[idx]) break;
    }
    if (idx != elem_count) {
        for (size_t k = 0; k < idx; k++) free(values[k]);
        free(values);
        return NULL;
    }
    return values;
}

/* ============================================================================
 * Internal: Walk the event's tags
 * ============================================================================
 *
 * Every lookup below (get / get_all / value / has_value / count) used to
 * repeat the same preamble: open a tag iterator, walk the tags, spin up a
 * sub-iterator over the current tag, decode element 0 as the tag name and
 * compare it. Only the comparison and the action differed, so the
 * preamble is factored out here.
 *
 * The callback owns nothing: `name` is owned by this walker and is freed as
 * soon as the callback returns. `sub` is a sub-iterator over the current
 * tag and may be passed to tag_iter_element() to read tag[1..].
 *
 * NOTE: element() must run on a sub-iterator over the current tag.
 * Calling it on the outer iterator always yields NULL (mongoose
 * returns NULL for non-string tokens), which silently disabled every
 * name lookup.
 */
typedef enum {
    PRV_TAG_CONTINUE = 0, /* keep walking tags */
    PRV_TAG_STOP,          /* answer found; stop walking */
    PRV_TAG_ERROR          /* allocation failure; stop walking */
} prv_tag_walk_t;

typedef prv_tag_walk_t (*prv_tag_walk_cb)(const char *name, tag_iter_t *sub,
                                          struct mg_str tag, void *ctx);

static prv_tag_walk_t prv_event_tag_walk(const event_t *event,
                                         prv_tag_walk_cb cb, void *ctx) {
    tag_iter_t it;
    tag_iter_init(&it, event);

    struct mg_str key, tag;
    while (tag_iter_next(&it, &key, &tag)) {
        tag_iter_t sub;
        char *name;
        prv_tag_walk_t action;
        tag_iter_init_tag(&sub, tag);
        name = tag_iter_element(&sub, 0);
        if (!name) continue;

        action = cb(name, &sub, tag, ctx);
        free(name);
        if (action != PRV_TAG_CONTINUE) return action;
    }
    return PRV_TAG_CONTINUE;
}

/* ============================================================================
 * Iteration
 * ============================================================================ */

/* Context for event_tags_foreach: the user callback plus its context. */
typedef struct {
    event_tag_iter_cb cb;
    void *ctx;
} prv_foreach_ctx_t;

static prv_tag_walk_t prv_foreach_step(const char *name, tag_iter_t *sub,
                                       struct mg_str tag, void *ctx) {
    prv_foreach_ctx_t *fc = (prv_foreach_ctx_t *)ctx;
    char **values = build_values_array(tag);
    size_t count = 0;
    (void)sub;
    if (values) {
        while (values[count]) count++;
    }

    if (!fc->cb(name, values, count, fc->ctx)) {
        if (values) event_tag_free(values);
        return PRV_TAG_STOP;
    }
    if (values) event_tag_free(values);
    return PRV_TAG_CONTINUE;
}

void event_tags_foreach(const event_t *event, event_tag_iter_cb cb, void *ctx) {
    prv_foreach_ctx_t fc;
    if (!event || !event->tags_json || !cb) return;
    fc.cb = cb;
    fc.ctx = ctx;
    (void)prv_event_tag_walk(event, prv_foreach_step, &fc);
}

/* ============================================================================
 * Lookup by Name
 * ============================================================================ */

/* Context for the "first match wins" lookups. */
typedef enum {
    PRV_FIRST_VALUES = 0, /* collect tag[1..] (event_tag_get) */
    PRV_FIRST_VALUE         /* collect tag[1]   (event_tag_value) */
} prv_first_mode_t;

typedef struct {
    const char *name;
    prv_first_mode_t mode;
    char **values;  /* out: first matching tag's values (event_tag_get) */
    char *value;    /* out: first matching tag's tag[1] (event_tag_value) */
} prv_first_ctx_t;

static prv_tag_walk_t prv_first_step(const char *name, tag_iter_t *sub,
                                     struct mg_str tag, void *ctx) {
    prv_first_ctx_t *fc = (prv_first_ctx_t *)ctx;
    if (strcmp(name, fc->name) != 0) return PRV_TAG_CONTINUE;
    if (fc->mode == PRV_FIRST_VALUES) {
        fc->values = build_values_array(tag);
    } else {
        fc->value = tag_iter_element(sub, 1); /* already strdup'd */
    }
    return PRV_TAG_STOP;
}

char **event_tag_get(const event_t *event, const char *name) {
    prv_first_ctx_t fc;
    if (!event || !name || !event->tags_json) return NULL;
    fc.name = name;
    fc.mode = PRV_FIRST_VALUES;
    fc.values = NULL;
    fc.value = NULL;
    (void)prv_event_tag_walk(event, prv_first_step, &fc);
    return fc.values;
}

/* Context for event_tag_get_all: the growing result set. */
typedef struct {
    const char *name;
    char ***results;
    size_t count;
    size_t capacity;
} prv_all_ctx_t;

static prv_tag_walk_t prv_all_step(const char *name, tag_iter_t *sub,
                                   struct mg_str tag, void *ctx) {
    prv_all_ctx_t *ac = (prv_all_ctx_t *)ctx;
    char **values;
    (void)sub;
    if (strcmp(name, ac->name) != 0) return PRV_TAG_CONTINUE;
    values = build_values_array(tag);
    if (!values) return PRV_TAG_CONTINUE;
    if (ac->count >= ac->capacity) {
        size_t capacity = ac->capacity * 2;
        char ***grown = realloc(ac->results, (capacity + 1) * sizeof(char **));
        if (!grown) {
            event_tag_free(values);
            return PRV_TAG_ERROR;
        }
        ac->results = grown;
        ac->capacity = capacity;
    }
    ac->results[ac->count++] = values;
    return PRV_TAG_CONTINUE;
}

char ***event_tag_get_all(const event_t *event, const char *name, size_t *out_count) {
    prv_all_ctx_t ac;
    if (!event || !name || !event->tags_json || !out_count) return NULL;

    ac.name = name;
    ac.count = 0;
    ac.capacity = 4;
    ac.results = calloc(ac.capacity + 1, sizeof(char **));
    if (!ac.results) { *out_count = 0; return NULL; }

    if (prv_event_tag_walk(event, prv_all_step, &ac) == PRV_TAG_ERROR) {
        event_tag_free_all(ac.results, ac.count);
        *out_count = 0;
        return NULL;
    }

    *out_count = ac.count;
    return ac.results;
}

/* ============================================================================
 * First Value
 * ============================================================================ */
char *event_tag_value(const event_t *event, const char *name) {
    prv_first_ctx_t fc;
    if (!event || !name || !event->tags_json) return NULL;
    fc.name = name;
    fc.mode = PRV_FIRST_VALUE;
    fc.values = NULL;
    fc.value = NULL;
    (void)prv_event_tag_walk(event, prv_first_step, &fc);
    return fc.value;
}

/* ============================================================================
 * Existence / Counting
 * ============================================================================ */
bool event_tag_has(const event_t *event, const char *name) {
    char *v = event_tag_value(event, name);
    bool found = v != NULL;
    free(v);
    return found;
}

/* Context for event_tag_has_value. */
typedef struct {
    const char *name;
    const char *value;
    bool found;
} prv_has_value_ctx_t;

static prv_tag_walk_t prv_has_value_step(const char *name, tag_iter_t *sub,
                                          struct mg_str tag, void *ctx) {
    prv_has_value_ctx_t *hc = (prv_has_value_ctx_t *)ctx;
    (void)tag;
    if (strcmp(name, hc->name) != 0) return PRV_TAG_CONTINUE;

    /* NIP-01: a filter value matches if ANY element after the tag
     * name equals it (tag[1..]), across ALL tags with this name.
     * The old code only compared tag[1], so multi-value tags such
     * as ["e", "a", "b"] never matched a filter for "b". */
    for (size_t idx = 1;; idx++) {
        char *v = tag_iter_element(sub, idx);
        if (!v) break;
        bool match = strcmp(v, hc->value) == 0;
        free(v);
        if (match) {
            hc->found = true;
            return PRV_TAG_STOP;
        }
    }
    return PRV_TAG_CONTINUE;
}

bool event_tag_has_value(const event_t *event, const char *name, const char *value) {
    prv_has_value_ctx_t hc;
    if (!event || !name || !value || !event->tags_json) return false;
    hc.name = name;
    hc.value = value;
    hc.found = false;
    (void)prv_event_tag_walk(event, prv_has_value_step, &hc);
    return hc.found;
}

/* Context for event_tag_count. */
typedef struct {
    const char *name;
    size_t count;
} prv_count_ctx_t;

static prv_tag_walk_t prv_count_step(const char *name, tag_iter_t *sub,
                                     struct mg_str tag, void *ctx) {
    prv_count_ctx_t *cc = (prv_count_ctx_t *)ctx;
    (void)sub;
    (void)tag;
    if (strcmp(name, cc->name) == 0) cc->count++;
    return PRV_TAG_CONTINUE;
}

size_t event_tag_count(const event_t *event, const char *name) {
    prv_count_ctx_t cc;
    if (!event || !name || !event->tags_json) return 0;
    cc.name = name;
    cc.count = 0;
    (void)prv_event_tag_walk(event, prv_count_step, &cc);
    return cc.count;
}

/* ============================================================================
 * Free Helpers
 * ============================================================================ */
void event_tag_free(char **values) {
    if (!values) return;
    for (size_t i = 0; values[i]; i++) free(values[i]);
    free(values);
}

void event_tag_free_all(char ***values, size_t count) {
    if (!values) return;
    for (size_t i = 0; i < count; i++) event_tag_free(values[i]);
    free(values);
}

/* ============================================================================
 * Tag Index Extraction (NIP-01 queryable set: e, p, a)
 * ============================================================================
 *
 * Shared by the replaceable/addressable insert path (nip01.c) and the
 * cache flush path (event_cache.c) so both agree on the index content for
 * every event size. Grows with the event instead of clipping at 64
 * entries, and skips non-hex64 e/p values (relay URLs, petnames) that the
 * filter parser can never match under #e/#p.
 * ============================================================================ */

/* Filter-parser contract (json_util.c): #e/#p values must be 64-char
 * lowercase hex. Anything else in tag[1..] is unreachable by queries. */
static bool event_tags_is_hex64(const char *value) {
    size_t len = strlen(value);
    if (len != 64) return false;
    for (size_t i = 0; i < 64; i++) {
        char c = value[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

bool event_tags_index_push(event_tags_index_list_t *list, const char *name, const char *value) {
    char *copy;
    storage_tag_match_t *items;
    size_t capacity;
    if (!list || !name || !value) return false;
    if (list->count == list->capacity) {
        capacity = list->capacity > 0 ? list->capacity * 2 : 16;
        items = (storage_tag_match_t *) realloc(list->items,
                                                capacity * sizeof(storage_tag_match_t));
        if (!items) return false;
        list->items = items;
        list->capacity = capacity;
    }
    copy = strdup(value);
    if (!copy) return false;
    list->items[list->count].tag_name = (char *)name;
    list->items[list->count].tag_value = copy;
    list->items[list->count].filter_index = 0;
    list->count++;
    return true;
}

void event_tags_index_free(event_tags_index_list_t *list) {
    if (!list) return;
    if (list->items) {
        for (size_t i = 0; i < list->count; i++) free(list->items[i].tag_value);
        free(list->items);
    }
    list->items = NULL;
    list->count = 0;
    list->capacity = 0;
}

static bool event_tags_collect_for_name(const event_t *event, const char *name,
                                     event_tags_index_list_t *list, bool hex64_only) {
    size_t tag_count = 0;
    char ***all = event_tag_get_all(event, name, &tag_count);
    if (!all) return true;
    bool ok = true;
    for (size_t t = 0; t < tag_count; t++) {
        if (!all[t]) continue;
        for (size_t i = 0; all[t][i]; i++) {
            if (hex64_only && !event_tags_is_hex64(all[t][i])) continue;
            if (!event_tags_index_push(list, name, all[t][i])) { ok = false; goto done; }
        }
    }
done:
    event_tag_free_all(all, tag_count);
    return ok;
}

bool event_tags_collect_indexed(const event_t *event, event_tags_index_list_t *list) {
    if (!event || !list) return false;
    list->items = NULL;
    list->count = 0;
    list->capacity = 0;
    if (!event_tags_collect_for_name(event, "e", list, true) ||
        !event_tags_collect_for_name(event, "p", list, true) ||
        !event_tags_collect_for_name(event, "a", list, false)) {
        event_tags_index_free(list);
        return false;
    }
    return true;
}
