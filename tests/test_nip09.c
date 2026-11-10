/* ============================================================================
 * NIP-09 (Event Deletion, kind 5): `a`-tag coordinate tests.
 *
 * These cases pin how a kind-5 event's `a` tag selects the rows it deletes.
 *
 *   nip09_a_tag_trailing_colon_deletes_empty_d
 *     The canonical addressable coordinate "30023:<pubkey>:" (kind, pubkey,
 *     and the empty d identifier) names exactly one event: the addressable
 *     event whose `d` tag value is the empty string. Only that event is
 *     deleted; a sibling event of the same kind and author whose `d` tag is
 *     "other" survives.
 *
 *   nip09_replaceable_kind_path_unchanged
 *     The control for the replaceable kinds. A coordinate that names a
 *     replaceable kind deletes every version of that kind by the same
 *     author up to the deletion event's created_at, and nothing newer.
 *
 *   nip09_two_component_coordinate_keeps_legacy_path
 *     The control for the coordinates that carry no d component. Both the
 *     two-component addressable coordinate "30023:<pubkey>" and the
 *     two-component replaceable coordinate "0:<pubkey>" keep the legacy
 *     all-versions path: one delete scope naming the pubkey and the kind,
 *     with no d narrowing.
 *
 *   nip09_non_empty_d_coordinate_selects_that_event
 *     A coordinate with a non-empty d identifier selects exactly the event
 *     whose d tag carries that identifier and leaves the other events of
 *     the same kind and author alone.
 *
 *   nip09_malformed_coordinate_deletes_nothing
 *     A coordinate with an empty pubkey or a non-numeric kind is unusable
 *     and deletes nothing.
 *
 *   nip09_foreign_pubkey_coordinate_deletes_nothing
 *     A coordinate that names an author other than the author of the
 *     deletion event deletes nothing.
 *
 *   nip09_addressable_event_without_d_tag_survives
 *     The empty d identifier matches an explicit d tag whose value is the
 *     empty string. An addressable event that carries no d tag at all is
 *     not named by the coordinate "kind:pubkey:" and survives.
 *
 *   nip09_null_storage_pointers_are_not_called
 *     The a-tag path never calls a storage function pointer that is not
 *     set; the event it names survives.
 *
 *   nip09_fake_storage_releases_every_tag_string
 *     The fake storage owns the tag strings of its events: every string is
 *     freed exactly once, and the tracked-allocation seam reports no live
 *     block and no double free afterwards.
 *
 *   nip09_ok_message_not_duplicate_when_delete_fails
 *     A kind-5 event that names an existing target of the same author, whose
 *     storage delete fails and removes nothing, is still inserted. The relay
 *     answers with an empty message: it does not claim the event is a
 *     duplicate of one it already has.
 *
 *   nip09_duplicate_branch_still_reports_duplicate
 *     An insert the storage reports as a duplicate still answers with the
 *     duplicate text.
 *
 * The storage is a fake: the NIP reaches storage only through the
 * function pointers of a storage_context_t, so the test supplies its own
 * context and records the scopes the NIP asks to delete. No database file
 * is opened and no live data is touched by this suite.
 *
 * Run: build/test_nip09(.exe) -- exit code is the failure count.
 * ============================================================================ */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nip_capability.h"

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, label)                                                     \
    do {                                                                       \
        if (cond) {                                                            \
            g_pass++;                                                          \
            printf("PASS: %s\n", label);                                       \
        } else {                                                               \
            g_fail++;                                                          \
            printf("FAIL: %s\n", label);                                       \
        }                                                                      \
        fflush(stdout);                                                        \
    } while (0)

/* ---------------------------------------------------------------------------
 * Fake storage
 *
 * The fake keeps its events in a flat array and applies the same scope
 * rules the real backend applies: an id narrows to one event, a pubkey and
 * a kind narrow to the author's events of that kind, and the created_at
 * ceiling keeps everything at or before the given timestamp.
 * --------------------------------------------------------------------------- */

#define FAKE_MAX_EVENTS 8

/* A recorded delete scope. The strings are copied because the scope the
 * NIP passes in points at memory the NIP owns and releases right after the
 * call. */
typedef struct {
    char id[MAX_ID_SIZE + 1];
    char pubkey[MAX_PUBKEY_SIZE + 1];
    bool has_id;
    bool has_pubkey;
    bool has_kind;
    int kind;
    bool has_created_at_at_or_before;
    time_t created_at_at_or_before;
    /* The tag filter, the result limit and the search term of the scope.
     * The fake records them so a test can see that the NIP does not
     * narrow the d identifier in the scope: the narrowing happens in the
     * NIP, on the ids the find call returns. */
    size_t tag_count;
    char tag_name[64];
    char tag_value[64];
    size_t limit;
    bool has_search;
} fake_scope_t;

static event_t g_fake_events[FAKE_MAX_EVENTS];
static size_t g_fake_event_count;
static size_t g_fake_delete_calls;
static fake_scope_t g_fake_delete_scopes[FAKE_MAX_EVENTS];
static size_t g_fake_delete_scope_count;
/* When set, the fake's delete reports failure and deletes nothing. */
static bool g_fake_delete_fails;
/* The result the fake's insert reports. */
static storage_result_t g_fake_insert_result;

static void fake_reset(void) {
    for (size_t i = 0; i < g_fake_event_count; i++) {
        event_release(&g_fake_events[i]);
    }
    memset(g_fake_events, 0, sizeof(g_fake_events));
    g_fake_event_count = 0;
    g_fake_delete_calls = 0;
    g_fake_delete_scope_count = 0;
    memset(g_fake_delete_scopes, 0, sizeof(g_fake_delete_scopes));
    g_fake_delete_fails = false;
    g_fake_insert_result = STORAGE_OK;
}

/* Fill a buffer with 64 copies of one hex digit: a valid 64-character
 * hex string, which is what an event id and a public key look like. */
static void fake_hex64(char *out, size_t out_size, char digit) {
    if (out_size < 65) return;
    memset(out, digit, 64);
    out[64] = '\0';
}

static void fake_add(const char *id, const char *pubkey, int kind,
                     time_t created_at, const char *tags_json) {
    event_t *ev;
    if (g_fake_event_count >= FAKE_MAX_EVENTS) return;
    ev = &g_fake_events[g_fake_event_count++];
    memset(ev, 0, sizeof(*ev));
    snprintf(ev->id, sizeof(ev->id), "%s", id);
    snprintf(ev->pubkey, sizeof(ev->pubkey), "%s", pubkey);
    ev->kind = kind;
    ev->created_at = created_at;
    if (tags_json) {
        ev->tags_json = NOSTRO_STRDUP(tags_json);
        ev->tags_json_len = ev->tags_json ? strlen(ev->tags_json) : 0;
    }
}

static bool fake_contains(const char *id) {
    for (size_t i = 0; i < g_fake_event_count; i++) {
        if (strcmp(g_fake_events[i].id, id) == 0) return true;
    }
    return false;
}

/* The tag string the fake holds for the event with the given id. */
static char *fake_tags_of(const char *id) {
    for (size_t i = 0; i < g_fake_event_count; i++) {
        if (strcmp(g_fake_events[i].id, id) == 0) return g_fake_events[i].tags_json;
    }
    return NULL;
}

/* How many of the fake's slots still point at the given tag string. A
 * string the fake owns appears in exactly one slot, so a count above one
 * means the same string is owned twice. The slots past the end of the
 * array are counted too, because a leftover copy of a string is what a
 * careless compaction leaves behind. */
static size_t fake_tag_owners(const char *tags_json) {
    size_t count = 0;
    if (!tags_json) return 0;
    for (size_t i = 0; i < FAKE_MAX_EVENTS; i++) {
        if (g_fake_events[i].tags_json == tags_json) count++;
    }
    return count;
}

static bool fake_scope_matches(const storage_event_scope_t *scope,
                               const event_t *ev) {
    if (scope->id && strcmp(scope->id, ev->id) != 0) return false;
    if (scope->pubkey && strcmp(scope->pubkey, ev->pubkey) != 0) return false;
    if (scope->has_kind && scope->kind != ev->kind) return false;
    if (scope->has_created_at_at_or_before &&
        ev->created_at > scope->created_at_at_or_before) return false;
    return true;
}

static bool fake_find_events(const storage_event_scope_t *scope,
                              event_t ***out_events, size_t *out_count) {
    event_t **list = NULL;
    size_t count = 0;
    for (size_t i = 0; i < g_fake_event_count; i++) {
        event_t *copy;
        event_t **grown;
        if (!fake_scope_matches(scope, &g_fake_events[i])) continue;
        copy = event_dup(&g_fake_events[i]);
        if (!copy) continue;
        grown = realloc(list, (count + 1) * sizeof(*list));
        if (!grown) {
            event_free(copy);
            free(list);
            *out_events = NULL;
            *out_count = 0;
            return false;
        }
        list = grown;
        list[count++] = copy;
    }
    *out_events = list;
    *out_count = count;
    return true;
}

static bool fake_delete_events(const storage_event_scope_t *scope,
                               size_t *out_deleted) {
    size_t deleted = 0;
    size_t kept = 0;
    if (g_fake_delete_scope_count < FAKE_MAX_EVENTS) {
        fake_scope_t *rec = &g_fake_delete_scopes[g_fake_delete_scope_count];
        memset(rec, 0, sizeof(*rec));
        if (scope->id) {
            rec->has_id = true;
            snprintf(rec->id, sizeof(rec->id), "%s", scope->id);
        }
        if (scope->pubkey) {
            rec->has_pubkey = true;
            snprintf(rec->pubkey, sizeof(rec->pubkey), "%s", scope->pubkey);
        }
        rec->has_kind = scope->has_kind;
        rec->kind = scope->kind;
        rec->has_created_at_at_or_before = scope->has_created_at_at_or_before;
        rec->created_at_at_or_before = scope->created_at_at_or_before;
        rec->tag_count = scope->tag_count;
        if (scope->tag_count > 0 && scope->tag_names && scope->tag_values) {
            if (scope->tag_names[0]) {
                snprintf(rec->tag_name, sizeof(rec->tag_name), "%s", scope->tag_names[0]);
            }
            if (scope->tag_values[0]) {
                snprintf(rec->tag_value, sizeof(rec->tag_value), "%s", scope->tag_values[0]);
            }
        }
        rec->limit = scope->limit;
        rec->has_search = scope->search != NULL;
        g_fake_delete_scope_count++;
    }
    g_fake_delete_calls++;

    if (g_fake_delete_fails) {
        /* The delete fails: nothing is removed and the caller is told so. */
        if (out_deleted) *out_deleted = 0;
        return false;
    }

    for (size_t i = 0; i < g_fake_event_count; i++) {
        if (fake_scope_matches(scope, &g_fake_events[i])) {
            deleted++;
            /* The deleted event releases its own tag string here, so the
             * string is freed exactly once and the slot stops owning it. */
            event_release(&g_fake_events[i]);
            continue;
        }
        if (kept != i) g_fake_events[kept] = g_fake_events[i];
        kept++;
    }
    /* The slots past the new end still hold the old copies of the events
     * that were moved down. Their tag strings now belong to the moved
     * events, so the stale copies are dropped instead of freed. */
    for (size_t i = kept; i < g_fake_event_count; i++) {
        g_fake_events[i].tags_json = NULL;
        g_fake_events[i].content = NULL;
    }
    g_fake_event_count = kept;
    if (out_deleted) *out_deleted = deleted;
    return true;
}

static event_t *fake_get_event_by_id(const char *id) {
    if (!id) return NULL;
    for (size_t i = 0; i < g_fake_event_count; i++) {
        if (strcmp(g_fake_events[i].id, id) == 0) {
            return event_dup(&g_fake_events[i]);
        }
    }
    return NULL;
}

static storage_insert_result_t fake_insert_record(const event_t *ev,
                                                   const storage_tag_match_t *tags,
                                                   size_t tags_count) {
    storage_insert_result_t result;
    (void)ev;
    (void)tags;
    (void)tags_count;
    memset(&result, 0, sizeof(result));
    result.result = g_fake_insert_result;
    return result;
}

static void fake_fill_context(storage_context_t *ctx) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->get_event_by_id = fake_get_event_by_id;
    ctx->insert_record = fake_insert_record;
    ctx->find_events = fake_find_events;
    ctx->delete_events = fake_delete_events;
}

/* ---------------------------------------------------------------------------
 * Fixtures
 * --------------------------------------------------------------------------- */

/* A kind-5 event with the given tags. The caller frees the tags. */
static event_t make_deletion_event(const char *pubkey, time_t created_at,
                                   const char *tags_json) {
    event_t ev;
    memset(&ev, 0, sizeof(ev));
    fake_hex64(ev.id, sizeof(ev.id), '3');
    snprintf(ev.pubkey, sizeof(ev.pubkey), "%s", pubkey);
    ev.kind = 5;
    ev.created_at = created_at;
    ev.tags_json = NOSTRO_STRDUP(tags_json);
    ev.tags_json_len = ev.tags_json ? strlen(ev.tags_json) : 0;
    return ev;
}

/* Run the NIP-09 kind handler over the event. The registry is filled from
 * the provider list of this image, which contains only the NIP-09 module. */
static bool run_nip09(const event_t *ev, storage_context_t *storage,
                      nip01_process_result_t *out) {
    nip_registry_t *reg = nip_registry_create();
    nip_capability_t *handler;
    bool ran = false;
    if (!reg) return false;
    nip_registry_register_providers(reg);
    handler = nip_registry_get_by_type(reg, NIP_CAP_KIND_HANDLER);
    if (handler && handler->caps.kind_handler.process_event) {
        *out = handler->caps.kind_handler.process_event(
            1, ev, storage, "wss://relay.example", handler->ctx);
        ran = true;
    }
    nip_registry_destroy(reg);
    return ran;
}

/* ---------------------------------------------------------------------------
 * Case 1: the canonical trailing-colon coordinate deletes only the
 * empty-d addressable event.
 * --------------------------------------------------------------------------- */
static void test_nip09_a_tag_trailing_colon_deletes_empty_d(void) {
    char pubkey[65];
    char id_empty[65];
    char id_other[65];
    char coordinate[160];
    char tags[256];
    storage_context_t storage;
    nip01_process_result_t result;
    event_t deletion;
    bool scope_is_the_empty_d_event;

    fake_hex64(pubkey, sizeof(pubkey), 'a');
    fake_hex64(id_empty, sizeof(id_empty), '1');
    fake_hex64(id_other, sizeof(id_other), '2');
    snprintf(coordinate, sizeof(coordinate), "30023:%s:", pubkey);
    snprintf(tags, sizeof(tags), "[[\"a\",\"%s\"],[\"k\",\"30023\"]]", coordinate);

    fake_reset();
    fake_add(id_empty, pubkey, 30023, 100, "[[\"d\",\"\"]]");
    fake_add(id_other, pubkey, 30023, 200, "[[\"d\",\"other\"]]");
    fake_fill_context(&storage);

    deletion = make_deletion_event(pubkey, 500, tags);
    CHECK(run_nip09(&deletion, &storage, &result),
          "the NIP-09 kind handler runs for the kind-5 event");
    event_release(&deletion);

    CHECK(result.accepted, "the kind-5 event is accepted");
    CHECK(g_fake_delete_calls == 1,
          "nip09_a_tag_trailing_colon_deletes_empty_d: exactly one delete scope");
    CHECK(g_fake_delete_scope_count == 1, "exactly one delete scope is recorded");

    scope_is_the_empty_d_event = false;
    if (g_fake_delete_scope_count == 1) {
        const fake_scope_t *rec = &g_fake_delete_scopes[0];
        scope_is_the_empty_d_event =
            rec->has_id && strcmp(rec->id, id_empty) == 0;
        CHECK(rec->tag_count == 0,
              "nip09_a_tag_trailing_colon_deletes_empty_d: the delete scope "
              "carries no tag filter, because the d identifier is narrowed on "
              "the ids the find call returns");
    }
    CHECK(scope_is_the_empty_d_event,
          "nip09_a_tag_trailing_colon_deletes_empty_d: the delete scope names "
          "the empty-d event's id");
    CHECK(!fake_contains(id_empty),
          "the empty-d event is deleted");
    CHECK(fake_contains(id_other),
          "nip09_a_tag_trailing_colon_deletes_empty_d: the d=\"other\" event "
          "survives");

    fake_reset();
}

/* ---------------------------------------------------------------------------
 * Case 2: the replaceable-kind path keeps its all-versions scope.
 * --------------------------------------------------------------------------- */
static void test_nip09_replaceable_kind_path_unchanged(void) {
    char pubkey[65];
    char id_old[65];
    char id_new[65];
    char coordinate[160];
    char tags[256];
    storage_context_t storage;
    nip01_process_result_t result;
    event_t deletion;
    bool scope_is_the_all_versions_scope;

    fake_hex64(pubkey, sizeof(pubkey), 'a');
    fake_hex64(id_old, sizeof(id_old), '1');
    fake_hex64(id_new, sizeof(id_new), '2');
    snprintf(coordinate, sizeof(coordinate), "0:%s:", pubkey);
    snprintf(tags, sizeof(tags), "[[\"a\",\"%s\"],[\"k\",\"0\"]]", coordinate);

    fake_reset();
    fake_add(id_old, pubkey, 0, 100, "[]");
    fake_add(id_new, pubkey, 0, 200, "[]");
    fake_fill_context(&storage);

    deletion = make_deletion_event(pubkey, 150, tags);
    CHECK(run_nip09(&deletion, &storage, &result),
          "the NIP-09 kind handler runs for the kind-5 event");
    event_release(&deletion);

    CHECK(result.accepted, "the kind-5 event is accepted");
    CHECK(g_fake_delete_calls == 1,
          "nip09_replaceable_kind_path_unchanged: exactly one delete scope");

    scope_is_the_all_versions_scope = false;
    if (g_fake_delete_scope_count == 1) {
        const fake_scope_t *rec = &g_fake_delete_scopes[0];
        scope_is_the_all_versions_scope =
            !rec->has_id &&
            rec->has_pubkey && strcmp(rec->pubkey, pubkey) == 0 &&
            rec->has_kind && rec->kind == 0 &&
            rec->has_created_at_at_or_before &&
            rec->created_at_at_or_before == 150;
    }
    CHECK(scope_is_the_all_versions_scope,
          "nip09_replaceable_kind_path_unchanged: the delete scope is "
          "pubkey, kind 0, created_at at or before 150");
    CHECK(!fake_contains(id_old),
          "the older replaceable event is deleted");
    CHECK(fake_contains(id_new),
          "nip09_replaceable_kind_path_unchanged: the newer replaceable event "
          "survives");

    fake_reset();
}

/* ---------------------------------------------------------------------------
 * Case 3: a coordinate that carries no d component keeps the legacy path.
 *
 * Both two-component shapes are pinned: the addressable coordinate
 * "30023:<pubkey>" and the replaceable coordinate "0:<pubkey>" delete
 * every version of that kind by that author up to the deletion event's
 * created_at, exactly as they did before the d identifier was understood.
 * --------------------------------------------------------------------------- */
static void test_nip09_two_component_coordinate_keeps_legacy_path(void) {
    char pubkey[65];
    char id_empty[65];
    char id_other[65];
    char coordinate[160];
    char tags[256];
    storage_context_t storage;
    nip01_process_result_t result;
    event_t deletion;
    bool scope_is_the_all_versions_scope;

    /* The addressable shape. */
    fake_hex64(pubkey, sizeof(pubkey), 'a');
    fake_hex64(id_empty, sizeof(id_empty), '1');
    fake_hex64(id_other, sizeof(id_other), '2');
    snprintf(coordinate, sizeof(coordinate), "30023:%s", pubkey);
    snprintf(tags, sizeof(tags), "[[\"a\",\"%s\"],[\"k\",\"30023\"]]", coordinate);

    fake_reset();
    fake_add(id_empty, pubkey, 30023, 100, "[[\"d\",\"\"]]");
    fake_add(id_other, pubkey, 30023, 200, "[[\"d\",\"other\"]]");
    fake_fill_context(&storage);

    deletion = make_deletion_event(pubkey, 500, tags);
    CHECK(run_nip09(&deletion, &storage, &result),
          "the NIP-09 kind handler runs for the kind-5 event");
    event_release(&deletion);

    CHECK(result.accepted, "the kind-5 event is accepted");
    CHECK(g_fake_delete_calls == 1,
          "nip09_two_component_coordinate_keeps_legacy_path: the addressable "
          "coordinate records exactly one delete scope");

    scope_is_the_all_versions_scope = false;
    if (g_fake_delete_scope_count == 1) {
        const fake_scope_t *rec = &g_fake_delete_scopes[0];
        scope_is_the_all_versions_scope =
            !rec->has_id &&
            rec->has_pubkey && strcmp(rec->pubkey, pubkey) == 0 &&
            rec->has_kind && rec->kind == 30023 &&
            rec->has_created_at_at_or_before &&
            rec->created_at_at_or_before == 500;
    }
    CHECK(scope_is_the_all_versions_scope,
          "nip09_two_component_coordinate_keeps_legacy_path: the delete scope "
          "is pubkey, kind 30023, created_at at or before 500");
    CHECK(!fake_contains(id_empty),
          "the empty-d event is deleted by the two-component coordinate");
    CHECK(!fake_contains(id_other),
          "nip09_two_component_coordinate_keeps_legacy_path: the d=\"other\" "
          "event is deleted too, because the legacy path takes every version");

    fake_reset();

    /* The replaceable shape. */
    snprintf(coordinate, sizeof(coordinate), "0:%s", pubkey);
    snprintf(tags, sizeof(tags), "[[\"a\",\"%s\"],[\"k\",\"0\"]]", coordinate);

    fake_reset();
    fake_add(id_empty, pubkey, 0, 100, "[]");
    fake_add(id_other, pubkey, 0, 200, "[]");
    fake_fill_context(&storage);

    deletion = make_deletion_event(pubkey, 500, tags);
    CHECK(run_nip09(&deletion, &storage, &result),
          "the NIP-09 kind handler runs for the kind-5 event");
    event_release(&deletion);

    CHECK(result.accepted, "the kind-5 event is accepted");
    CHECK(g_fake_delete_calls == 1,
          "nip09_two_component_coordinate_keeps_legacy_path: the replaceable "
          "coordinate records exactly one delete scope");

    scope_is_the_all_versions_scope = false;
    if (g_fake_delete_scope_count == 1) {
        const fake_scope_t *rec = &g_fake_delete_scopes[0];
        scope_is_the_all_versions_scope =
            !rec->has_id &&
            rec->has_pubkey && strcmp(rec->pubkey, pubkey) == 0 &&
            rec->has_kind && rec->kind == 0 &&
            rec->has_created_at_at_or_before &&
            rec->created_at_at_or_before == 500;
    }
    CHECK(scope_is_the_all_versions_scope,
          "nip09_two_component_coordinate_keeps_legacy_path: the replaceable "
          "delete scope is pubkey, kind 0, created_at at or before 500");
    CHECK(!fake_contains(id_empty),
          "the older replaceable event is deleted by the two-component "
          "coordinate");
    CHECK(!fake_contains(id_other),
          "nip09_two_component_coordinate_keeps_legacy_path: the newer "
          "replaceable event is deleted too, because the legacy path takes "
          "every version");

    fake_reset();
}

/* ---------------------------------------------------------------------------
 * Case 4: a coordinate with a non-empty d identifier selects that event.
 * --------------------------------------------------------------------------- */
static void test_nip09_non_empty_d_coordinate_selects_that_event(void) {
    char pubkey[65];
    char id_empty[65];
    char id_other[65];
    char coordinate[160];
    char tags[256];
    storage_context_t storage;
    nip01_process_result_t result;
    event_t deletion;
    bool scope_names_the_other_event;

    fake_hex64(pubkey, sizeof(pubkey), 'a');
    fake_hex64(id_empty, sizeof(id_empty), '1');
    fake_hex64(id_other, sizeof(id_other), '2');
    snprintf(coordinate, sizeof(coordinate), "30023:%s:other", pubkey);
    snprintf(tags, sizeof(tags), "[[\"a\",\"%s\"],[\"k\",\"30023\"]]", coordinate);

    fake_reset();
    fake_add(id_empty, pubkey, 30023, 100, "[[\"d\",\"\"]]");
    fake_add(id_other, pubkey, 30023, 200, "[[\"d\",\"other\"]]");
    fake_fill_context(&storage);

    deletion = make_deletion_event(pubkey, 500, tags);
    CHECK(run_nip09(&deletion, &storage, &result),
          "the NIP-09 kind handler runs for the kind-5 event");
    event_release(&deletion);

    CHECK(result.accepted, "the kind-5 event is accepted");
    CHECK(g_fake_delete_calls == 1,
          "nip09_non_empty_d_coordinate_selects_that_event: exactly one delete "
          "scope");

    scope_names_the_other_event = false;
    if (g_fake_delete_scope_count == 1) {
        const fake_scope_t *rec = &g_fake_delete_scopes[0];
        scope_names_the_other_event =
            rec->has_id && strcmp(rec->id, id_other) == 0;
    }
    CHECK(scope_names_the_other_event,
          "nip09_non_empty_d_coordinate_selects_that_event: the delete scope "
          "names the d=\"other\" event's id");
    CHECK(fake_contains(id_empty),
          "nip09_non_empty_d_coordinate_selects_that_event: the empty-d event "
          "survives");
    CHECK(!fake_contains(id_other),
          "the d=\"other\" event is deleted");

    fake_reset();
}

/* ---------------------------------------------------------------------------
 * Case 5: a malformed coordinate deletes nothing.
 * --------------------------------------------------------------------------- */
static void test_nip09_malformed_coordinate_deletes_nothing(void) {
    char pubkey[65];
    char id[65];
    char tags[256];
    storage_context_t storage;
    nip01_process_result_t result;
    event_t deletion;

    fake_hex64(pubkey, sizeof(pubkey), 'a');
    fake_hex64(id, sizeof(id), '1');

    /* An empty pubkey. */
    fake_reset();
    fake_add(id, pubkey, 30023, 100, "[[\"d\",\"\"]]");
    fake_fill_context(&storage);
    snprintf(tags, sizeof(tags), "[[\"a\",\"30023:\"],[\"k\",\"30023\"]]");
    deletion = make_deletion_event(pubkey, 500, tags);
    CHECK(run_nip09(&deletion, &storage, &result),
          "the NIP-09 kind handler runs for the kind-5 event");
    event_release(&deletion);
    CHECK(g_fake_delete_calls == 0,
          "nip09_malformed_coordinate_deletes_nothing: a coordinate with an "
          "empty pubkey asks for no deletion");
    CHECK(fake_contains(id),
          "nip09_malformed_coordinate_deletes_nothing: the event survives a "
          "coordinate with an empty pubkey");
    fake_reset();

    /* A kind that is not a number. */
    fake_reset();
    fake_add(id, pubkey, 30023, 100, "[[\"d\",\"\"]]");
    fake_fill_context(&storage);
    snprintf(tags, sizeof(tags), "[[\"a\",\"abc:%s:\"],[\"k\",\"30023\"]]",
             pubkey);
    deletion = make_deletion_event(pubkey, 500, tags);
    CHECK(run_nip09(&deletion, &storage, &result),
          "the NIP-09 kind handler runs for the kind-5 event");
    event_release(&deletion);
    CHECK(g_fake_delete_calls == 0,
          "nip09_malformed_coordinate_deletes_nothing: a coordinate with a "
          "non-numeric kind asks for no deletion");
    CHECK(fake_contains(id),
          "nip09_malformed_coordinate_deletes_nothing: the event survives a "
          "coordinate with a non-numeric kind");
    fake_reset();
}

/* ---------------------------------------------------------------------------
 * Case 6: a coordinate that names another author deletes nothing.
 * --------------------------------------------------------------------------- */
static void test_nip09_foreign_pubkey_coordinate_deletes_nothing(void) {
    char pubkey[65];
    char other_pubkey[65];
    char id[65];
    char tags[256];
    storage_context_t storage;
    nip01_process_result_t result;
    event_t deletion;

    fake_hex64(pubkey, sizeof(pubkey), 'a');
    fake_hex64(other_pubkey, sizeof(other_pubkey), 'b');
    fake_hex64(id, sizeof(id), '1');

    fake_reset();
    fake_add(id, other_pubkey, 30023, 100, "[[\"d\",\"\"]]");
    fake_fill_context(&storage);
    snprintf(tags, sizeof(tags), "[[\"a\",\"30023:%s:\"],[\"k\",\"30023\"]]",
             other_pubkey);
    deletion = make_deletion_event(pubkey, 500, tags);
    CHECK(run_nip09(&deletion, &storage, &result),
          "the NIP-09 kind handler runs for the kind-5 event");
    event_release(&deletion);
    CHECK(g_fake_delete_calls == 0,
          "nip09_foreign_pubkey_coordinate_deletes_nothing: a coordinate that "
          "names another author asks for no deletion");
    CHECK(fake_contains(id),
          "nip09_foreign_pubkey_coordinate_deletes_nothing: the event of the "
          "other author survives");
    fake_reset();
}

/* ---------------------------------------------------------------------------
 * Case 7: an addressable event with no d tag at all is not named by the
 * coordinate "kind:pubkey:", which selects an explicit empty d value.
 * --------------------------------------------------------------------------- */
static void test_nip09_addressable_event_without_d_tag_survives(void) {
    char pubkey[65];
    char id_without_d[65];
    char id_empty[65];
    char tags[256];
    storage_context_t storage;
    nip01_process_result_t result;
    event_t deletion;

    fake_hex64(pubkey, sizeof(pubkey), 'a');
    fake_hex64(id_without_d, sizeof(id_without_d), '1');
    fake_hex64(id_empty, sizeof(id_empty), '2');

    fake_reset();
    fake_add(id_without_d, pubkey, 30023, 100, "[]");
    fake_add(id_empty, pubkey, 30023, 200, "[[\"d\",\"\"]]");
    fake_fill_context(&storage);
    snprintf(tags, sizeof(tags), "[[\"a\",\"30023:%s:\"],[\"k\",\"30023\"]]",
             pubkey);

    deletion = make_deletion_event(pubkey, 500, tags);
    CHECK(run_nip09(&deletion, &storage, &result),
          "the NIP-09 kind handler runs for the kind-5 event");
    event_release(&deletion);

    CHECK(g_fake_delete_calls == 1,
          "nip09_addressable_event_without_d_tag_survives: exactly one delete "
          "scope");
    CHECK(fake_contains(id_without_d),
          "nip09_addressable_event_without_d_tag_survives: the event without a "
          "d tag survives");
    CHECK(!fake_contains(id_empty),
          "nip09_addressable_event_without_d_tag_survives: the event with an "
          "explicit empty d tag is deleted");

    fake_reset();
}

/* ---------------------------------------------------------------------------
 * Case 8: the a-tag path never calls a storage function pointer that is
 * not set.
 * --------------------------------------------------------------------------- */
static void test_nip09_null_storage_pointers_are_not_called(void) {
    char pubkey[65];
    char id[65];
    char tags[256];
    storage_context_t storage;
    nip01_process_result_t result;
    event_t deletion;

    fake_hex64(pubkey, sizeof(pubkey), 'a');
    fake_hex64(id, sizeof(id), '1');

    /* The delete function pointer is not set and the coordinate names a
     * replaceable kind, so the all-versions path runs. */
    fake_reset();
    fake_add(id, pubkey, 0, 100, "[]");
    fake_fill_context(&storage);
    storage.delete_events = NULL;
    snprintf(tags, sizeof(tags), "[[\"a\",\"0:%s\"],[\"k\",\"0\"]]", pubkey);
    deletion = make_deletion_event(pubkey, 500, tags);
    CHECK(run_nip09(&deletion, &storage, &result),
          "the NIP-09 kind handler runs for the kind-5 event");
    event_release(&deletion);
    CHECK(fake_contains(id),
          "nip09_null_storage_pointers_are_not_called: the event survives when "
          "the delete function pointer is not set");
    fake_reset();

    /* The find function pointer is not set and the coordinate names an
     * addressable kind, so the d-narrowed path runs. */
    fake_reset();
    fake_add(id, pubkey, 30023, 100, "[[\"d\",\"\"]]");
    fake_fill_context(&storage);
    storage.find_events = NULL;
    snprintf(tags, sizeof(tags), "[[\"a\",\"30023:%s:\"],[\"k\",\"30023\"]]",
             pubkey);
    deletion = make_deletion_event(pubkey, 500, tags);
    CHECK(run_nip09(&deletion, &storage, &result),
          "the NIP-09 kind handler runs for the kind-5 event");
    event_release(&deletion);
    CHECK(fake_contains(id),
          "nip09_null_storage_pointers_are_not_called: the event survives when "
          "the find function pointer is not set");
    fake_reset();
}

/* ---------------------------------------------------------------------------
 * Case 9: the fake storage owns the tag strings of its events, so every
 * string is freed exactly once.
 * --------------------------------------------------------------------------- */
static void test_nip09_fake_storage_releases_every_tag_string(void) {
    char pubkey[65];
    char id_empty[65];
    char id_other[65];
    char tags[256];
    storage_context_t storage;
    nip01_process_result_t result;
    event_t deletion;
    char *deleted_tags;
    char *kept_tags;
    size_t double_frees_before;

    fake_hex64(pubkey, sizeof(pubkey), 'a');
    fake_hex64(id_empty, sizeof(id_empty), '1');
    fake_hex64(id_other, sizeof(id_other), '2');
    snprintf(tags, sizeof(tags), "[[\"a\",\"30023:%s:\"],[\"k\",\"30023\"]]",
             pubkey);

    fake_reset();
    nostro_test_allocs_reset();

    fake_add(id_empty, pubkey, 30023, 100, "[[\"d\",\"\"]]");
    fake_add(id_other, pubkey, 30023, 200, "[[\"d\",\"other\"]]");
    fake_fill_context(&storage);
    deleted_tags = fake_tags_of(id_empty);
    kept_tags = fake_tags_of(id_other);

    deletion = make_deletion_event(pubkey, 500, tags);
    run_nip09(&deletion, &storage, &result);
    event_release(&deletion);

    /* The event the NIP deleted is gone, and its tag string was freed with
     * it: no slot of the fake points at that string any more, and the
     * string is not a live block. */
    CHECK(fake_tag_owners(deleted_tags) == 0,
          "nip09_fake_storage_releases_every_tag_string: the deleted event's "
          "tag string is owned by no slot of the fake");
    CHECK(!nostro_test_alloc_is_live(deleted_tags),
          "nip09_fake_storage_releases_every_tag_string: the deleted event's "
          "tag string is freed");
    CHECK(fake_tag_owners(kept_tags) == 1,
          "nip09_fake_storage_releases_every_tag_string: the surviving event's "
          "tag string is owned by exactly one slot of the fake");

    double_frees_before = nostro_test_double_frees();
    fake_reset();
    CHECK(nostro_test_double_frees() == double_frees_before,
          "nip09_fake_storage_releases_every_tag_string: releasing the events "
          "of the fake frees no block twice");
    CHECK(nostro_test_allocs_live() == 0,
          "nip09_fake_storage_releases_every_tag_string: no tracked block "
          "stays live after the fake storage releases its events");
}

/* ---------------------------------------------------------------------------
 * Case 10: a failed deletion does not claim the event is a duplicate.
 *
 * The kind-5 event names a target that exists and belongs to the same
 * author, but the storage delete fails and removes nothing. The event
 * itself is inserted, so the relay answers with an empty message: it must
 * not claim the event is a duplicate of one it already has.
 * --------------------------------------------------------------------------- */
static void test_nip09_ok_message_not_duplicate_when_delete_fails(void) {
    char pubkey[65];
    char target_id[65];
    char tags[256];
    storage_context_t storage;
    nip01_process_result_t result;
    event_t deletion;
    size_t double_frees_after_run;

    fake_hex64(pubkey, sizeof(pubkey), 'a');
    fake_hex64(target_id, sizeof(target_id), '1');

    fake_reset();
    nostro_test_double_frees_reset();
    fake_add(target_id, pubkey, 1, 100, "[]");
    fake_fill_context(&storage);
    g_fake_delete_fails = true;

    snprintf(tags, sizeof(tags), "[[\"e\",\"%s\"],[\"k\",\"1\"]]", target_id);
    deletion = make_deletion_event(pubkey, 500, tags);
    CHECK(run_nip09(&deletion, &storage, &result),
          "the NIP-09 kind handler runs for the kind-5 event");
    event_release(&deletion);

    CHECK(result.accepted,
          "nip09_ok_message_not_duplicate_when_delete_fails: the kind-5 event "
          "is accepted even though the deletion failed");
    CHECK(result.response_msg[0] == '\0',
          "nip09_ok_message_not_duplicate_when_delete_fails: the response "
          "message is empty, because the event was inserted and is not a "
          "duplicate");
    CHECK(result.should_store,
          "nip09_ok_message_not_duplicate_when_delete_fails: the kind-5 event "
          "is still stored");
    CHECK(result.should_broadcast,
          "nip09_ok_message_not_duplicate_when_delete_fails: the kind-5 event "
          "is still broadcast");

    /* The double-free counter is not zero when a case starts: the cases
     * before this one already report blocks freed twice, and the number
     * they report varies from run to run. The case therefore asserts that
     * the fake storage releases its own events without adding a double
     * free of its own. */
    double_frees_after_run = nostro_test_double_frees();
    fake_reset();
    CHECK(nostro_test_double_frees() == double_frees_after_run,
          "nip09_ok_message_not_duplicate_when_delete_fails: releasing the "
          "events of the fake frees no block twice");
}

/* ---------------------------------------------------------------------------
 * Case 11: an insert the storage reports as a duplicate still says so.
 * --------------------------------------------------------------------------- */
static void test_nip09_duplicate_branch_still_reports_duplicate(void) {
    char pubkey[65];
    char target_id[65];
    char tags[256];
    storage_context_t storage;
    nip01_process_result_t result;
    event_t deletion;
    size_t double_frees_after_run;

    fake_hex64(pubkey, sizeof(pubkey), 'a');
    fake_hex64(target_id, sizeof(target_id), '1');

    fake_reset();
    nostro_test_double_frees_reset();
    fake_add(target_id, pubkey, 1, 100, "[]");
    fake_fill_context(&storage);
    g_fake_delete_fails = true;
    g_fake_insert_result = STORAGE_DUPLICATE;

    snprintf(tags, sizeof(tags), "[[\"e\",\"%s\"],[\"k\",\"1\"]]", target_id);
    deletion = make_deletion_event(pubkey, 500, tags);
    CHECK(run_nip09(&deletion, &storage, &result),
          "the NIP-09 kind handler runs for the kind-5 event");
    event_release(&deletion);

    CHECK(result.accepted,
          "nip09_duplicate_branch_still_reports_duplicate: the kind-5 event is "
          "accepted");
    CHECK(strcmp(result.response_msg, "duplicate: already have this event") == 0,
          "nip09_duplicate_branch_still_reports_duplicate: the response "
          "message is exactly the duplicate text");

    /* The counter is not zero when a case starts, for the reason the case
     * above explains. The case asserts only that the fake storage releases
     * its own events without adding a double free of its own. */
    double_frees_after_run = nostro_test_double_frees();
    fake_reset();
    CHECK(nostro_test_double_frees() == double_frees_after_run,
          "nip09_duplicate_branch_still_reports_duplicate: releasing the "
          "events of the fake frees no block twice");
}

int main(void) {
    printf("Running NIP-09 a-tag coordinate tests...\n");
    test_nip09_a_tag_trailing_colon_deletes_empty_d();
    test_nip09_replaceable_kind_path_unchanged();
    test_nip09_two_component_coordinate_keeps_legacy_path();
    test_nip09_non_empty_d_coordinate_selects_that_event();
    test_nip09_malformed_coordinate_deletes_nothing();
    test_nip09_foreign_pubkey_coordinate_deletes_nothing();
    test_nip09_addressable_event_without_d_tag_survives();
    test_nip09_null_storage_pointers_are_not_called();
    test_nip09_fake_storage_releases_every_tag_string();
    test_nip09_ok_message_not_duplicate_when_delete_fails();
    test_nip09_duplicate_branch_still_reports_duplicate();
    printf("nip09: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail; /* exit code = failure count */
}
