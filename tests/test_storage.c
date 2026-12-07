/* ============================================================================
 * Unit tests for src/storage.c: full storage operations with SQLite3 backend
 *
 * These are storage API regressions, using synthetic unsigned rows rather
 * than NIP-01 wire events. They test insert/query/delete, inclusive created_at
 * cutoffs, counts, tag-index lookup, and this backend's substring search.
 * NIP-09 authorization, NIP-40 expiration tags, and NIP-45 wire messages are
 * exercised by their protocol suites, not by these direct storage calls.
 * ============================================================================ */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "sqlite3.h"
#include "storage.h"
#include "test_heapcheck.h"

static int g_pass = 0;
static int g_fail = 0;

/* The storage layer opens a second (read) connection to the same DSN. With
 * ":memory:" every connection gets its own empty database, so unit tests
 * must use a throwaway file for writer/reader visibility. */
#define STORAGE_TEST_DB "build/test_storage_tmp.sqlite"

static void open_test_storage(storage_context_t *ctx) {
    /* A previous test's connections are still open, with cached prepared
     * statements that make sqlite3_close_v2 defer (zombie connection still
     * holding the Windows file lock). deinit() finalizes those statements
     * and closes both connections so the removals really delete the file. */
    storage_context_init_sqlite3(ctx);
    ctx->deinit();
    remove(STORAGE_TEST_DB);
    remove(STORAGE_TEST_DB "-wal");
    remove(STORAGE_TEST_DB "-shm");
    ctx->init(STORAGE_TEST_DB);
}

#define CHECK(cond, pass_label, fail_label)                                    \
    do {                                                                       \
        if (cond) {                                                            \
            g_pass++;                                                          \
            printf("PASS: %s\n", pass_label);                                  \
        } else {                                                               \
            g_fail++;                                                          \
            printf("FAIL: %s\n", fail_label);                                  \
        }                                                                      \
    } while (0)

/* Test helpers */
static event_t *make_test_event(const char *id, const char *pubkey, int kind,
                                time_t created_at, const char *content) {
    event_t *ev = calloc(1, sizeof(event_t));
    if (!ev) return NULL;
    if (id) snprintf(ev->id, sizeof(ev->id), "%s", id);
    if (pubkey) snprintf(ev->pubkey, sizeof(ev->pubkey), "%s", pubkey);
    ev->created_at = created_at;
    ev->kind = kind;
    ev->tags_json = strdup("[]");
    ev->tags_json_len = 2;
    ev->content = content ? strdup(content) : strdup("");
    ev->content_len = strlen(ev->content);
    snprintf(ev->sig, sizeof(ev->sig), "%s", "sig");
    return ev;
}

static void free_event(event_t *ev) {
    if (ev) {
        free(ev->tags_json);
        free(ev->content);
        free(ev);
    }
}

/* ============================================================================
 * Test: test_insert_event - Insert a single event into the database
 * ============================================================================ */
void test_insert_event() {
    printf("\n--- Test: Insert single event ---\n");

    storage_context_t storage_ctx = {0};
    storage_context_init_sqlite3(&storage_ctx);
    open_test_storage(&storage_ctx);

    event_t *ev = make_test_event("test001", "testpubkey001", 1,
                                   (time_t)1700000000, "hello world");
    if (!ev) {
        printf("FAIL: test_insert_event - could not allocate event\n");
        g_fail++;
        return;
    }

    storage_insert_result_t result = storage_ctx.insert_record(ev, NULL, 0);
    CHECK(result.result == STORAGE_OK, "insert_event succeeded with STORAGE_OK",
          "insert_event failed with result");

    /* Verify the event was stored by reading it back */
    event_t *found = storage_ctx.get_event_by_id(ev->id);
    CHECK(found != NULL, "event found by ID after insert",
          "event NOT found by ID after insert");
    if (found) {
        CHECK(strcmp(found->id, ev->id) == 0, "event ID matches after insert",
              "event ID mismatch after insert");
        CHECK(found->kind == ev->kind, "event kind matches after insert",
              "event kind mismatch after insert");
        CHECK(found->created_at == ev->created_at, "event created_at matches after insert",
              "event created_at mismatch after insert");
        free_event(found);
    }

    free_event(ev);
    printf("  Insert test complete: %d passed, %d failed so far\n", g_pass, g_fail);
}

/* ============================================================================
 * Test: test_query_by_kind - Query events by kind filter
 * ============================================================================ */
void test_query_by_kind() {
    printf("\n--- Test: Query events by kind ---\n");

    storage_context_t storage_ctx = {0};
    storage_context_init_sqlite3(&storage_ctx);
    open_test_storage(&storage_ctx);

    /* Insert events of different kinds */
    event_t *ev1 = make_test_event("ev001", "pubkey1", 1, 1700000000, "kind1 event");
    event_t *ev2 = make_test_event("ev002", "pubkey2", 3, 1700000001, "kind3 event");
    event_t *ev3 = make_test_event("ev003", "pubkey3", 1, 1700000002, "another kind1 event");

    if (!ev1 || !ev2 || !ev3) {
        printf("FAIL: test_query_by_kind - could not allocate events\n");
        if (ev1) free_event(ev1);
        if (ev2) free_event(ev2);
        if (ev3) free_event(ev3);
        g_fail++;
        return;
    }

    storage_insert_result_t r1 = storage_ctx.insert_record(ev1, NULL, 0);
    storage_insert_result_t r2 = storage_ctx.insert_record(ev2, NULL, 0);
    storage_insert_result_t r3 = storage_ctx.insert_record(ev3, NULL, 0);

    CHECK(r1.result == STORAGE_OK, "insert ev1 succeeded", "insert ev1 failed");
    CHECK(r2.result == STORAGE_OK, "insert ev2 succeeded", "insert ev2 failed");
    CHECK(r3.result == STORAGE_OK, "insert ev3 succeeded", "insert ev3 failed");

    /* Query by kind=1 */
    storage_event_scope_t scope1 = {0};
    scope1.has_kind = true;
    scope1.kind = 1;
    event_t **found1 = NULL;
    size_t found_count1 = 0;

    bool q1 = storage_ctx.find_events(&scope1, &found1, &found_count1);
    CHECK(q1 == true, "find_events by kind=1 succeeded",
          "find_events by kind=1 failed");
    CHECK(found_count1 == 2, "found 2 events with kind=1",
          found_count1 == 0 ? "found 0 events" : "found wrong count");
    if (found1) {
        for (size_t i = 0; i < found_count1; i++) {
            printf("  Found kind=1 event id=%s kind=%d\n", found1[i]->id, found1[i]->kind);
            free_event(found1[i]);
        }
        free(found1);
    }

    /* Query by kind=3 */
    storage_event_scope_t scope3 = {0};
    scope3.has_kind = true;
    scope3.kind = 3;
    event_t **found3 = NULL;
    size_t found_count3 = 0;

    bool q3 = storage_ctx.find_events(&scope3, &found3, &found_count3);
    CHECK(q3 == true, "find_events by kind=3 succeeded",
          "find_events by kind=3 failed");
    CHECK(found_count3 == 1, "found 1 event with kind=3",
          found_count3 == 0 ? "found 0 events" : "found wrong count");
    if (found3) {
        for (size_t i = 0; i < found_count3; i++) {
            printf("  Found kind=3 event id=%s kind=%d\n", found3[i]->id, found3[i]->kind);
            free_event(found3[i]);
        }
        free(found3);
    }

    free_event(ev1);
    free_event(ev2);
    free_event(ev3);
    printf("  Query by kind test complete\n");
}

/* ============================================================================
 * Test: test_query_by_pubkey - Query events by pubkey filter
 * ============================================================================ */
void test_query_by_pubkey() {
    printf("\n--- Test: Query events by pubkey ---\n");

    storage_context_t storage_ctx = {0};
    storage_context_init_sqlite3(&storage_ctx);
    open_test_storage(&storage_ctx);

    event_t *ev1 = make_test_event("ev001", "alice_pubkey", 1, 1700000000, "alice event");
    event_t *ev2 = make_test_event("ev002", "alice_pubkey", 3, 1700000001, "alice kind3");
    event_t *ev3 = make_test_event("ev003", "bob_pubkey", 1, 1700000002, "bob event");

    if (!ev1 || !ev2 || !ev3) {
        printf("FAIL: test_query_by_pubkey - could not allocate events\n");
        if (ev1) free_event(ev1);
        if (ev2) free_event(ev2);
        if (ev3) free_event(ev3);
        g_fail++;
        return;
    }

    storage_insert_result_t r1 = storage_ctx.insert_record(ev1, NULL, 0);
    storage_insert_result_t r2 = storage_ctx.insert_record(ev2, NULL, 0);
    storage_insert_result_t r3 = storage_ctx.insert_record(ev3, NULL, 0);

    CHECK(r1.result == STORAGE_OK, "insert ev1 succeeded", "insert ev1 failed");
    CHECK(r2.result == STORAGE_OK, "insert ev2 succeeded", "insert ev2 failed");
    CHECK(r3.result == STORAGE_OK, "insert ev3 succeeded", "insert ev3 failed");

    /* Query by pubkey=alice_pubkey */
    storage_event_scope_t scope = {0};
    scope.pubkey = "alice_pubkey"; /* BORROWED pointer, storage reads in place */
    event_t **found = NULL;
    size_t found_count = 0;

    bool q = storage_ctx.find_events(&scope, &found, &found_count);
    CHECK(q == true, "find_events by pubkey succeeded",
          "find_events by pubkey failed");
    CHECK(found_count == 2, "found 2 events by alice_pubkey",
          found_count == 0 ? "found 0 events" : "found wrong count");
    if (found) {
        for (size_t i = 0; i < found_count; i++) {
            printf("  Found alice event id=%s kind=%d\n", found[i]->id, found[i]->kind);
            free_event(found[i]);
        }
        free(found);
    }

    free_event(ev1);
    free_event(ev2);
    free_event(ev3);
    printf("  Query by pubkey test complete\n");
}

/* ============================================================================
 * Test: test_query_by_id - Query event by exact ID
 * ============================================================================ */
void test_query_by_id() {
    printf("\n--- Test: Query event by exact ID ---\n");

    storage_context_t storage_ctx = {0};
    storage_context_init_sqlite3(&storage_ctx);
    open_test_storage(&storage_ctx);

    event_t *ev = make_test_event("exact_id_123", "pubkey1", 1,
                                   (time_t)1700000000, "exact content");
    if (!ev) {
        printf("FAIL: test_query_by_id - could not allocate event\n");
        g_fail++;
        return;
    }

    storage_insert_result_t result = storage_ctx.insert_record(ev, NULL, 0);
    CHECK(result.result == STORAGE_OK, "insert succeeded", "insert failed");

    /* Query by exact ID */
    storage_event_scope_t scope = {0};
    scope.id = "exact_id_123";
    event_t **found = NULL;
    size_t found_count = 0;

    bool q = storage_ctx.find_events(&scope, &found, &found_count);
    CHECK(q == true, "find_events by ID succeeded", "find_events by ID failed");
    CHECK(found_count == 1, "found exactly 1 event by ID",
          found_count == 0 ? "found 0 events" : "found wrong count");
    if (found && found_count > 0) {
        CHECK(strcmp(found[0]->id, "exact_id_123") == 0, "returned event ID matches",
              "returned event ID mismatch");
        free_event(found[0]);
    }

    free(found);
    free_event(ev);
    printf("  Query by ID test complete\n");
}

/* ============================================================================
 * Test: test_delete_event - Delete event by ID and pubkey
 * ============================================================================ */
void test_delete_event() {
    printf("\n--- Test: Delete event by ID and pubkey ---\n");

    storage_context_t storage_ctx = {0};
    storage_context_init_sqlite3(&storage_ctx);
    open_test_storage(&storage_ctx);

    event_t *ev = make_test_event("delete_me_456", "deleter_pubkey", 1,
                                   (time_t)1700000000, "will be deleted");
    if (!ev) {
        printf("FAIL: test_delete_event - could not allocate event\n");
        g_fail++;
        return;
    }

    storage_insert_result_t result = storage_ctx.insert_record(ev, NULL, 0);
    CHECK(result.result == STORAGE_OK, "insert succeeded", "insert failed");

    /* Delete the event */
    storage_event_scope_t scope = {0};
    scope.id = "delete_me_456";
    scope.pubkey = "deleter_pubkey";
    size_t deleted_count = 0;

    bool del = storage_ctx.delete_events(&scope, &deleted_count);
    CHECK(del == true, "delete_events succeeded", "delete_events failed");
    CHECK(deleted_count == 1, "deleted exactly 1 event",
          deleted_count == 0 ? "deleted 0 events" : "deleted wrong count");

    /* Verify event is gone */
    event_t **found = NULL;
    size_t found_count = 0;
    scope.id = "delete_me_456";
    bool q = storage_ctx.find_events(&scope, &found, &found_count);
    CHECK(q && found_count == 0, "event no longer found after delete",
          "event still found after delete");
    if (found) {
        for (size_t i = 0; i < found_count; i++) free_event(found[i]);
        free(found);
    }

    free_event(ev);
    printf("  Delete event test complete\n");
}

/* ============================================================================
 * Test: test_count_events - COUNT query with various filters
 * ============================================================================ */
void test_count_events() {
    printf("\n--- Test: COUNT queries ---\n");

    storage_context_t storage_ctx = {0};
    storage_context_init_sqlite3(&storage_ctx);
    open_test_storage(&storage_ctx);

    /* Insert multiple events */
    for (int i = 0; i < 5; i++) {
        char id[32], pub[32];
        snprintf(id, sizeof(id), "count_%d", i);
        snprintf(pub, sizeof(pub), "pubkey_%d", i % 2);
        event_t *ev = make_test_event(id, pub, i < 3 ? 1 : 2,
                                      1700000000 + i, "count test");
        if (!ev) continue;
        storage_insert_result_t r = storage_ctx.insert_record(ev, NULL, 0);
        CHECK(r.result == STORAGE_OK, "insert COUNT fixture", "insert COUNT fixture failed");
        free_event(ev);
    }

    /* Count all events */
    storage_event_scope_t scope0 = {0};
    size_t count_all = 0;
    bool c0 = storage_ctx.count_events(&scope0, &count_all);
    CHECK(c0 == true, "count_events (no filter) succeeded", "count_events failed");
    CHECK(count_all == 5, "found 5 total events", count_all == 0 ? "found 0" : count_all == 5 ? "ok" : "found wrong");

    /* Count by kind=1 */
    storage_event_scope_t scope1 = {0};
    scope1.has_kind = true;
    scope1.kind = 1;
    size_t count_kind1 = 0;
    bool c1 = storage_ctx.count_events(&scope1, &count_kind1);
    CHECK(c1 == true, "count_events by kind=1 succeeded", "count_events by kind failed");
    CHECK(count_kind1 == 3, "found only 3 events with kind=1", "wrong kind-filtered count");

    /* Count by pubkey */
    storage_event_scope_t scopePub = {0};
    scopePub.pubkey = "pubkey_0";
    size_t count_pub0 = 0;
    bool cp = storage_ctx.count_events(&scopePub, &count_pub0);
    CHECK(cp == true, "count_events by pubkey succeeded", "count_events by pubkey failed");
    /* pubkey_0 appears 3 times (indices 0, 2 and 4 with i % 2) */
    if (count_pub0 == 3) {
        g_pass++;
        printf("PASS: found 3 events with pubkey_0\n");
    } else {
        g_fail++;
        printf("FAIL: expected 3 events with pubkey_0, got %zu\n", count_pub0);
    }

    printf("  COUNT queries test complete\n");
}

/* ============================================================================
 * Test: test_delete_nonexistent - Delete event that doesn't exist
 * ============================================================================ */
void test_delete_nonexistent() {
    printf("\n--- Test: Delete nonexistent event ---\n");

    storage_context_t storage_ctx = {0};
    storage_context_init_sqlite3(&storage_ctx);
    open_test_storage(&storage_ctx);

    /* Insert one event first */
    event_t *ev = make_test_event("keep_me", "keeper", 1, 1700000000, "keep this");
    if (!ev) {
        printf("FAIL: test_delete_nonexistent - could not allocate event\n");
        g_fail++;
        return;
    }
    storage_insert_result_t r = storage_ctx.insert_record(ev, NULL, 0);
    CHECK(r.result == STORAGE_OK, "initial insert succeeded", "initial insert failed");

    /* Try to delete a nonexistent event */
    storage_event_scope_t scope = {0};
    scope.id = "nonexistent_id";
    scope.pubkey = "keeper";
    size_t deleted_count = 0;

    bool del = storage_ctx.delete_events(&scope, &deleted_count);
    CHECK(del == true, "delete_events on nonexistent event succeeded (0 deleted)",
          "delete_events failed on nonexistent");
    CHECK(deleted_count == 0, "0 events deleted (nonexistent)",
          deleted_count == 0 ? "0 deleted" : "deleted wrong count");

    free_event(ev);
    printf("  Delete nonexistent test complete\n");
}

/* ============================================================================
 * Test: test_created_at_filtering - Inclusive upper timestamp bound
 * ============================================================================ */
void test_created_at_filtering() {
    printf("\n--- Test: Inclusive created_at filtering ---\n");

    storage_context_t storage_ctx = {0};
    storage_context_init_sqlite3(&storage_ctx);
    open_test_storage(&storage_ctx);

    /* Insert events with different timestamps */
    for (int i = 0; i < 3; i++) {
        char id[32];
        snprintf(id, sizeof(id), "exp_%d", i);
        event_t *ev = make_test_event(id, "exp_pubkey", 1,
                                       (time_t)(1700000000 + i * 3600), "exp test");
        if (!ev) continue;
        storage_insert_result_t r = storage_ctx.insert_record(ev, NULL, 0);
        if (r.result != STORAGE_OK) {
            printf("  FAIL: exp_%d insert rejected: %s\n", i, r.error_message);
            g_fail++;
        }
        free_event(ev);
    }

    /* All three inserted rows must be visible to the reader pre-filter. */
    {
        storage_event_scope_t all = {0};
        event_t **rows = NULL;
        size_t rows_n = 0;
        bool qa = storage_ctx.find_events(&all, &rows, &rows_n);
        CHECK(qa && rows_n == 3, "3 inserted events visible before filter",
              "inserted events incomplete before filter");
        if (rows) {
            for (size_t i = 0; i < rows_n; i++) free_event(rows[i]);
            free(rows);
        }
    }

    /* Include the event exactly at the cutoff, as NIP-01's until does. */
    storage_event_scope_t scope = {0};
    scope.has_created_at_at_or_before = true;
    scope.created_at_at_or_before = 1700003600;
    event_t **found = NULL;
    size_t found_count = 0;

    bool q = storage_ctx.find_events(&scope, &found, &found_count);
    CHECK(q == true, "find_events with created_at filter succeeded",
          "find_events with created_at filter failed");
    if (found_count == 2) {
        g_pass++;
        printf("PASS: found 2 events before the cutoff\n");
    } else {
        g_fail++;
        printf("FAIL: expected 2 events before the cutoff, got %zu\n", found_count);
    }
    if (found) {
        for (size_t i = 0; i < found_count; i++) {
            CHECK(found[i]->created_at <= scope.created_at_at_or_before,
                  "returned timestamp is at or before cutoff", "returned timestamp exceeds cutoff");
            free_event(found[i]);
        }
        free(found);
    }

    printf("  Created_at filtering test complete\n");
}

/* ============================================================================
 * Test: test_filter_sql_mapping - Verify filter → SQL mapping
 * ============================================================================ */
void test_filter_sql_mapping() {
    printf("\n--- Test: Filter → SQL mapping verification ---\n");

    storage_context_t storage_ctx = {0};
    storage_context_init_sqlite3(&storage_ctx);
    open_test_storage(&storage_ctx);

    /* A 2x2 matrix distinguishes search, kind, AND, and unfiltered queries. */
    for (int i = 0; i < 4; i++) {
        char id[32], content[64];
        snprintf(id, sizeof(id), "sqlmap_%d", i);
        snprintf(content, sizeof(content), "test content %d with %s", i,
                 i % 2 == 0 ? "keyword" : "other text");
        event_t *ev = make_test_event(id, "sql_pubkey", i < 2 ? 1 : 2,
                                      1700000000, content);
        if (!ev) continue;
        storage_insert_result_t r = storage_ctx.insert_record(ev, NULL, 0);
        CHECK(r.result == STORAGE_OK, "insert search fixture", "insert search fixture failed");
        free_event(ev);
    }

    /* Test 1: This backend's substring search (one possible NIP-50 strategy). */
    storage_event_scope_t scopeSearch = {0};
    scopeSearch.search = "keyword";
    event_t **foundSearch = NULL;
    size_t foundSearchCount = 0;

    bool q1 = storage_ctx.find_events(&scopeSearch, &foundSearch, &foundSearchCount);
    CHECK(q1 == true, "find_events with search term succeeded",
          "find_events with search term failed");
    CHECK(foundSearchCount == 2, "found only 2 events with 'keyword'", "wrong search count");
    if (foundSearch) {
        for (size_t i = 0; i < foundSearchCount; i++) {
            CHECK(strstr(foundSearch[i]->content, "keyword") != NULL,
                  "search result contains keyword", "search returned a nonmatching row");
            free_event(foundSearch[i]);
        }
        free(foundSearch);
    }

    /* Test 2: Query by kind only */
    storage_event_scope_t scopeKind = {0};
    scopeKind.has_kind = true;
    scopeKind.kind = 1;
    event_t **foundKind = NULL;
    size_t foundKindCount = 0;

    bool q2 = storage_ctx.find_events(&scopeKind, &foundKind, &foundKindCount);
    CHECK(q2 == true, "find_events by kind succeeded",
          "find_events by kind failed");
    CHECK(foundKindCount == 2, "found only 2 events with kind=1", "wrong kind count");
    if (foundKind) {
        for (size_t i = 0; i < foundKindCount; i++) {
            CHECK(foundKind[i]->kind == 1, "kind result matches", "wrong kind returned");
            free_event(foundKind[i]);
        }
        free(foundKind);
    }

    /* Test 3: Query with multiple filters combined (kind + search) */
    storage_event_scope_t scopeCombined = {0};
    scopeCombined.has_kind = true;
    scopeCombined.kind = 1;
    scopeCombined.search = "keyword";
    event_t **foundCombined = NULL;
    size_t foundCombinedCount = 0;

    bool q3 = storage_ctx.find_events(&scopeCombined, &foundCombined, &foundCombinedCount);
    CHECK(q3 == true, "find_events with combined filters succeeded",
          "find_events with combined filters failed");
    CHECK(foundCombinedCount == 1, "found only 1 event matching both fields",
          "combined query did not intersect the fields");
    if (foundCombined) {
        for (size_t i = 0; i < foundCombinedCount; i++) {
            CHECK(strcmp(foundCombined[i]->id, "sqlmap_0") == 0,
                  "combined query returns the expected row", "wrong combined result");
            free_event(foundCombined[i]);
        }
        free(foundCombined);
    }

    printf("  Filter → SQL mapping test complete\n");
}

/* ============================================================================
 * Test: test_ids_by_tags - Generic storage tag-index lookup
 * ============================================================================ */
void test_find_ids_by_tag() {
    printf("\n--- Test: Find IDs by indexed tag ---\n");

    storage_context_t storage_ctx = {0};
    storage_context_init_sqlite3(&storage_ctx);
    open_test_storage(&storage_ctx);

    /* Insert events with tags */
    /* We need to use indexed_tags for tag insertion */
    storage_tag_match_t indexed_tags[1];

    for (int i = 0; i < 3; i++) {
        char id[32];
        snprintf(id, sizeof(id), "tag_%d", i);
        indexed_tags[0].tag_name = "author";
        indexed_tags[0].tag_value = i % 2 == 0 ? "alice" : "bob";
        indexed_tags[0].filter_index = i;

        event_t *ev = make_test_event(id, "tag_pubkey", 1, 1700000000 + i, "tagged event");
        if (!ev) continue;
        storage_insert_result_t r = storage_ctx.insert_record(ev, indexed_tags, 1);
        if (r.result == STORAGE_OK) free_event(ev);
    }

    /* Find IDs by tag name="author" and tag_value="alice" */
    const char *tag_names[] = {"author"};
    const char *tag_values[] = {"alice"};
    char **ids = NULL;
    size_t id_count = 0;

    bool found = storage_ctx.find_ids_by_tags(tag_names, tag_values, 1, &ids, &id_count);
    CHECK(found == true, "find_ids_by_tags succeeded",
          "find_ids_by_tags failed");
    /* Events 0 and 2 have author=alice */
    CHECK(id_count == 2, "found 2 IDs with author=alice",
          id_count == 0 ? "found 0" : id_count == 2 ? "ok" : "found wrong");

    /* Free the ID list */
    if (ids) storage_free_id_list(ids, id_count);

    printf("  Find IDs by tag test complete\n");
}

/* ============================================================================
 * Test: test_heapcheck_detects_deliberate_leak - Prove the heap sensor sees a
 * 1 MiB allocation held across two samples, then returns to its baseline.
 * ============================================================================ */
#if HEAPCHECK_AVAILABLE
static void test_heapcheck_detects_deliberate_leak(void) {
    enum {
        LEAK_BLOCK_COUNT = 16,
        LEAK_BLOCK_BYTES = 64 * 1024,
        REQUIRED_GROWTH_BYTES = 1024 * 1024,
        RELEASE_TOLERANCE_BYTES = 64 * 1024
    };
    void *blocks[LEAK_BLOCK_COUNT];
    size_t acquired = 0;
    long long before;
    long long held;
    long long released;
    long long growth;
    long long residual;
    bool verified;
    size_t i;

    printf("\n--- Test: Heap sensor detects a deliberate leak ---\n");

    before = heapcheck_live_bytes();
    while (acquired < LEAK_BLOCK_COUNT) {
        blocks[acquired] = malloc(LEAK_BLOCK_BYTES);
        if (blocks[acquired] == NULL) {
            break;
        }
        acquired++;
    }
    held = heapcheck_live_bytes();
    verified = heapcheck_verify();
    for (i = 0; i < acquired; i++) {
        free(blocks[i]);
    }
    released = heapcheck_live_bytes();

    growth = held - before;
    residual = released - before;
    printf("  heap bytes: before=%lld held=%lld released=%lld growth=%lld residual=%lld\n",
           before, held, released, growth, residual);

    CHECK(before >= 0 && held >= 0 && released >= 0 &&
              acquired == LEAK_BLOCK_COUNT && verified &&
              growth >= REQUIRED_GROWTH_BYTES &&
              residual <= RELEASE_TOLERANCE_BYTES,
          "test_heapcheck_detects_deliberate_leak",
          "test_heapcheck_detects_deliberate_leak");
}
#endif

/* ============================================================================
 * Test: test_heapcheck_stable_on_balanced_loop - Measure the sensor's noise
 * floor by allocating and freeing the same block size many times. Later leak
 * checks subtract a baseline, so drift that a balanced loop alone leaves behind
 * must stay under the bound or a real leak of that size could hide in it.
 * ============================================================================ */
#if HEAPCHECK_AVAILABLE
static void test_heapcheck_stable_on_balanced_loop(void) {
    enum {
        LOOP_ITERATIONS = 1000,
        LOOP_BLOCK_BYTES = 64,
        LOOP_NOISE_BOUND_BYTES = 64 * 1024
    };
    long long before;
    long long after;
    long long delta;
    bool verified;
    bool balanced = true;
    int i;

    printf("\n--- Test: Heap sensor is stable on a balanced loop ---\n");

    before = heapcheck_live_bytes();
    for (i = 0; i < LOOP_ITERATIONS; i++) {
        void *block = malloc(LOOP_BLOCK_BYTES);
        if (block == NULL) {
            balanced = false;
            break;
        }
        free(block);
    }
    after = heapcheck_live_bytes();
    verified = heapcheck_verify();

    delta = after - before;
    if (delta < 0) {
        delta = -delta;
    }
    printf("  heap bytes: before=%lld after=%lld delta=%lld bound=%d\n",
           before, after, delta, (int)LOOP_NOISE_BOUND_BYTES);

    CHECK(before >= 0 && after >= 0 && balanced && verified &&
              delta <= LOOP_NOISE_BOUND_BYTES,
          "test_heapcheck_stable_on_balanced_loop",
          "test_heapcheck_stable_on_balanced_loop");
}
#endif

/* ============================================================================
 * Main - Run all storage tests
 * ============================================================================ */

int main(void) {
    /* Unbuffered: the previous buffered run lost the tail under a crash. */
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("Running storage tests...\n");

#if HEAPCHECK_AVAILABLE
    test_heapcheck_detects_deliberate_leak();
    test_heapcheck_stable_on_balanced_loop();
#else
    printf("SKIP: heap sensor unavailable: %s\n", HEAPCHECK_SKIP_REASON);
    return HEAPCHECK_SKIP_EXIT_CODE;
#endif
    test_insert_event();
    test_query_by_kind();
    test_query_by_pubkey();
    test_query_by_id();
    test_delete_event();
    test_count_events();
    test_delete_nonexistent();
    test_created_at_filtering();
    test_filter_sql_mapping();
    test_find_ids_by_tag();

    {
        storage_context_t cleanup = {0};
        storage_context_init_sqlite3(&cleanup);
        cleanup.deinit();
        remove(STORAGE_TEST_DB);
        remove(STORAGE_TEST_DB "-wal");
        remove(STORAGE_TEST_DB "-shm");
        remove(STORAGE_TEST_DB "-journal");
    }

    printf("\n=== Storage Test Summary ===\n");
    printf("Total: %d passed, %d failed\n", g_pass, g_fail);

    return g_fail ? 1 : 0;
}
