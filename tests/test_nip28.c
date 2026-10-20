/* ============================================================================
 * NIP-28 (Public Chat Channels, kinds 40-44): kind-claim composition tests.
 *
 * NIP-28 spec: specs/nip28-public-chats/spec.md — slice S-1, AC-1
 * (`test_nip28_c_handles_only_kinds_40_to_44`), slice S-2, AC-2
 * (`test_nip28_c_create_channel_accepts_valid_kind40`), and slice S-3, AC-3
 * (`test_nip28_c_create_channel_rejects_non_object_content`; the accepts
 * test also pins whitespace around the object as an ACCEPT so the S-3
 * reject cannot widen into over-rejection).
 *
 * Kind-41 channel metadata is pinned separately: a metadata event without
 * at least one e tag with a non-empty value is rejected on publish
 * (`test_nip28_c_metadata_requires_e_tag`) — empty tags, tags without an
 * e tag, an empty e value, and a name-only e tag all count as absent, and
 * the name-only shape must be handled without ever dereferencing a values
 * array that does not exist.
 *
 * The accept side of the same kind is pinned too: metadata that identifies
 * its channel through an e tag with a non-empty value (even one carrying a
 * relay URL and a marker, next to a t-category tag — none of those extra
 * fields are validated) is accepted with the full vector and stored and
 * broadcast through the default path.
 *
 * Channel message (kind 42) publishes are pinned next: a message that
 * carries no e tag with a non-empty value — no tags at all, an e-free
 * p-only tag set, a name-only e tag with no value element, or an e tag
 * with an empty value — is rejected on publish with the exact negative
 * message. Name-only and empty-valued shapes are defined behavior: the
 * implementation must never dereference a values array that does not
 * exist, and both shapes count as absent.
 *
 * The accept side of the same kind is pinned too: a message that does
 * carry a value is accepted with the full vector — stored and broadcast
 * with an empty response message. The exemplar is a channel reference
 * qualified with a relay URL and a root marker; presence is
 * marker-agnostic, so neither the marker nor the relay URL is validated —
 * and the leniency end of that policy is pinned by its own test: a
 * reply-marked value with no root marker anywhere, and a bare unmarked
 * value, are accepted exactly like a root-marked one.
 *
 * Hide message (kind 43) publishes are pinned next: a hide that carries
 * no e tag with a non-empty value — no tags at all, an e tag with an
 * empty value, or a name-only e tag with no value element — is rejected
 * on publish with the exact negative message. The same defined behavior
 * holds as for the other tag-shape kinds: a name-only tag yields no
 * values array, so one that does not exist is never dereferenced, and
 * both the empty-valued and the name-only shape count as absent.
 *
 * The accept side of the same kind is pinned too: a hide that does
 * carry an e tag with a non-empty value is accepted with the full
 * vector even when the id it names exists in no store the relay can
 * reach. The relay performs no referent lookup and validates tag shape
 * only: the id may never have been seen, and the marker, relay URL, and
 * any further fields around it are never inspected. Processing runs
 * against a NULL storage context, so an implementation that consulted
 * the store could not answer at all.
 *
 * Mute user (kind 44) publishes are pinned next: a mute that carries no
 * p tag with a non-empty value — no tags at all, a channel-pointing e
 * tag instead of a p tag, a p tag with an empty value, or a name-only p
 * tag with no value element — is rejected on publish with the exact
 * negative message. The same defined behavior holds as for the other
 * tag-shape kinds: a name-only tag yields no values array, so one that
 * does not exist is never dereferenced, and both the empty-valued and
 * the name-only shape count as absent.
 *
 * The accept side of the same kind is pinned too: a mute that does
 * carry a p tag with a non-empty value is accepted on publish with the
 * full vector — stored and broadcast, with an empty response message.
 *
 * The test image links only src/nips/nip28.c and src/nips/nip_capability.c
 * (plus their tag/json link deps, see nip28_test_srcs in
 * src_build/nob_common.h), so the constructor-filled provider list contains
 * exactly the nip28 provider. A registry filled via
 * nip_registry_register_providers() must expose one NIP_CAP_KIND_HANDLER
 * whose handles_kind returns true exactly for kinds 40, 41, 42, 43, 44 —
 * and false for the foreign set {1, 5, 7, 62, 45, 1301, 20001, 22242,
 * 30000}. For two foreign kinds (1 and 22242) the composed behavior
 * `nip_composition_process_kind()` must report `any_handler_matched ==
 * false`: nip28 neither votes nor stores on kinds it does not claim.
 *
 * Run: build/test_nip28(.exe) — exit code is the failure count.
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
    } while (0)

/* Synthetic unsigned event: only the fields the composition path reads
 * (kind) and the registry identity (id/pubkey strings) are set, exactly as
 * dummy_event() does in tests/test_nip_composition.c. Signatures are never
 * verified here (need_secp = false). */
static event_t dummy_event(int kind) {
    event_t ev;
    memset(&ev, 0, sizeof(ev));
    snprintf(ev.id, sizeof(ev.id),
             "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
    snprintf(ev.pubkey, sizeof(ev.pubkey),
             "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb");
    ev.kind = kind;
    return ev;
}

/* Same fixture carrying a raw tags JSON array string, for tag-shape
 * exemplars the wire parser would normally produce ([] and the name-only /
 * empty-value tag shapes). tags_json is strdup'd; the caller frees it. */
static event_t dummy_event_with_tags(int kind, const char *tags_json) {
    event_t ev = dummy_event(kind);
    ev.tags_json = strdup(tags_json);
    ev.tags_json_len = ev.tags_json ? strlen(tags_json) : 0;
    return ev;
}

static void test_nip28_c_handles_only_kinds_40_to_44(void) {
    static const int own_kinds[] = {40, 41, 42, 43, 44};
    static const int foreign_kinds[] = {1, 5, 7, 62, 45, 1301, 20001, 22242, 30000};
    nip_registry_t *reg = nip_registry_create();
    nip_capability_t *kh;
    bool own_ok = false, foreign_ok = false;
    size_t i;

    CHECK(reg != NULL, "registry creates");
    if (reg == NULL) return;

    /* Given: registry filled from the provider list of this image. Only
     * nip28.c is linked besides the registry itself, so exactly one
     * provider's capabilities land here. */
    nip_registry_register_providers(reg);
    CHECK(reg->count == 1, "provider list fills exactly the linked nip28 provider");

    kh = nip_registry_get_by_type(reg, NIP_CAP_KIND_HANDLER);
    CHECK(kh != NULL, "nip28 registers a NIP_CAP_KIND_HANDLER capability");
    CHECK(kh != NULL && kh->caps.kind_handler.handles_kind != NULL,
          "kind handler exposes handles_kind");
    CHECK(kh != NULL && kh->caps.kind_handler.process_event != NULL,
          "kind handler exposes process_event");

    if (kh != NULL && kh->caps.kind_handler.handles_kind != NULL) {
        own_ok = true;
        foreign_ok = true;
        for (i = 0; i < sizeof(own_kinds) / sizeof(own_kinds[0]); i++) {
            if (!kh->caps.kind_handler.handles_kind(own_kinds[i], kh->ctx))
                own_ok = false;
        }
        for (i = 0; i < sizeof(foreign_kinds) / sizeof(foreign_kinds[0]); i++) {
            if (kh->caps.kind_handler.handles_kind(foreign_kinds[i], kh->ctx))
                foreign_ok = false;
        }
    }
    CHECK(own_ok,
          "test_nip28_c_handles_only_kinds_40_to_44: claims every kind in {40,41,42,43,44}");
    CHECK(foreign_ok,
          "test_nip28_c_handles_only_kinds_40_to_44: claims no foreign kind "
          "in {1,5,7,62,45,1301,20001,22242,30000}");

    /* Composed registry view of two foreign kinds: no handler matched means
     * nip28 neither votes nor stores on kinds it does not claim. */
    {
        static const int composition_kinds[] = {1, 22242};
        bool comp_ok = true;
        size_t j;
        for (j = 0; j < sizeof(composition_kinds) / sizeof(composition_kinds[0]); j++) {
            event_t ev = dummy_event(composition_kinds[j]);
            nip_kind_composition_result_t r =
                nip_composition_process_kind(reg, 1, &ev, NULL, "wss://relay.example");
            char label[96];
            snprintf(label, sizeof(label),
                     "composition leaves kind %d with any_handler_matched == false",
                     composition_kinds[j]);
            CHECK(!r.any_handler_matched, label);
            if (r.any_handler_matched) comp_ok = false;
        }
        CHECK(own_ok && foreign_ok && comp_ok,
              "test_nip28_c_handles_only_kinds_40_to_44");
    }

    nip_registry_destroy(reg);
}

/* ---------------------------------------------------------------------------
 * S-2 / AC-2: a valid kind-40 channel-create event is accepted with the full
 * accept vector (`nip_composition_process_kind`, NULL storage permitted —
 * the handler is vote-only).
 *
 * This slice is also the module's first dereference of `event`, so
 * `nip28_process_event` carries the nip01.c:67-71 NULL guard ("error: invalid
 * event"; quality-review advisory anchored at nip28.c:32-45). The guard is
 * asserted through the hook directly: the composition wrapper dereferences
 * `event->kind` before dispatch (nip_capability.c:145), so a NULL event can
 * only reach the hook through a direct call.
 * --------------------------------------------------------------------------- */
static void test_nip28_c_create_channel_accepts_valid_kind40(void) {
    static const char *content =
        "{\"name\":\"Demo Channel\",\"about\":\"A test channel.\","
        "\"picture\":\"https://placekitten.com/200/200\",\"relays\":[]}";
    nip_registry_t *reg = nip_registry_create();
    nip_capability_t *kh;

    CHECK(reg != NULL, "registry creates");
    if (reg == NULL) return;

    nip_registry_register_providers(reg);

    /* NULL-event guard: first dereference contract (nip01.c:67-71 mirror). */
    kh = nip_registry_get_by_type(reg, NIP_CAP_KIND_HANDLER);
    if (kh != NULL && kh->caps.kind_handler.process_event != NULL) {
        nip01_process_result_t guard = kh->caps.kind_handler.process_event(
            1, NULL, NULL, "wss://relay.example", kh->ctx);
        CHECK(guard.accepted == false, "NULL event is not accepted by the kind handler");
        CHECK(strcmp(guard.response_msg, "error: invalid event") == 0,
              "NULL event guard says 'error: invalid event'");
    } else {
        CHECK(false, "kind handler exposes process_event for the guard check");
    }

    /* Given: synthetic kind 40 with signed shape and channel-metadata JSON
     * object content; NULL storage (vote-only — never dereferenced). */
    {
        event_t ev = dummy_event(40);
        nip_kind_composition_result_t r;
        ev.content = strdup(content);
        ev.content_len = strlen(content);
        CHECK(ev.content != NULL, "kind 40 fixture content is set");

        /* When: processed through composition (NULL storage permitted). */
        r = nip_composition_process_kind(reg, 1, &ev, NULL, "wss://relay.example");

        /* Then: the full accept vector, empty response message. */
        CHECK(r.any_handler_matched, "kind 40 matches the nip28 kind handler");
        CHECK(r.result.accepted,
              "test_nip28_c_create_channel_accepts_valid_kind40: accepted");
        CHECK(r.result.should_store,
              "test_nip28_c_create_channel_accepts_valid_kind40: should_store");
        CHECK(r.result.should_broadcast,
              "test_nip28_c_create_channel_accepts_valid_kind40: should_broadcast");
        CHECK(r.result.response_msg[0] == '\0',
              "test_nip28_c_create_channel_accepts_valid_kind40: response_msg empty");

        free(ev.content);
    }

    /* Whitespace around the single JSON object is legal (RFC 8259). This
     * fixture spans the full blank class — tab head, space + CR + LF tail
     * — so an accept can never silently narrow what json_tail_is_blank
     * calls blank. */
    {
        char wrapped[256];
        event_t ev = dummy_event(40);
        nip_kind_composition_result_t r;

        snprintf(wrapped, sizeof(wrapped), "\t %s \r\n", content);
        ev.content = strdup(wrapped);
        ev.content_len = strlen(wrapped);
        r = nip_composition_process_kind(reg, 1, &ev, NULL, "wss://relay.example");
        CHECK(ev.content != NULL &&
                  r.result.accepted && r.result.should_store && r.result.should_broadcast,
              "test_nip28_c_create_channel_accepts_valid_kind40: whitespace-wrapped content accepted");
        free(ev.content);
    }

    nip_registry_destroy(reg);
}

/* ---------------------------------------------------------------------------
 * S-3 / AC-3: kind 40 content that is not exactly one JSON object is
 * rejected on publish. Every exemplar is the spec's exact input (AC-3,
 * verbatim); each must be rejected with accepted == false, should_store ==
 * false, should_broadcast == false, and the exact reject string. Processing
 * goes through composition exactly as the S-2 test does — the reject must be
 * nip28's vote on a matched kind, not a silent no-match.
 * --------------------------------------------------------------------------- */
static void test_nip28_c_create_channel_rejects_non_object_content(void) {
    static const char *exemplars[] = {
        "",                          /* empty content is a reject */
        "not json",                  /* no JSON token at all */
        "42",                        /* one JSON value, not an object */
        "[]",                        /* an array, not an object */
        "{x}",                       /* amputated object */
        "{} extra",                  /* trailing garbage after the object */
        "{\"name\":1},{\"name\":2}", /* two objects, not one */
    };
    static const char *reject_msg =
        "error: NIP-28 kind 40 content must be a JSON object";
    nip_registry_t *reg = nip_registry_create();
    bool all_ok = true;
    size_t i;

    CHECK(reg != NULL, "registry creates");
    if (reg == NULL) return;

    nip_registry_register_providers(reg);

    for (i = 0; i < sizeof(exemplars) / sizeof(exemplars[0]); i++) {
        event_t ev = dummy_event(40);
        nip_kind_composition_result_t r;
        char label[160];

        ev.content = strdup(exemplars[i]);
        ev.content_len = strlen(exemplars[i]);
        r = nip_composition_process_kind(reg, 1, &ev, NULL, "wss://relay.example");

        snprintf(label, sizeof(label),
                 "test_nip28_c_create_channel_rejects_non_object_content: "
                 "exemplar %u is voted on by a matched kind handler",
                 (unsigned)i);
        CHECK(r.any_handler_matched, label);
        if (!r.any_handler_matched) all_ok = false;

        snprintf(label, sizeof(label),
                 "test_nip28_c_create_channel_rejects_non_object_content: "
                 "exemplar %u ('%s') is not accepted", (unsigned)i, exemplars[i]);
        CHECK(!r.result.accepted, label);
        if (r.result.accepted) all_ok = false;

        snprintf(label, sizeof(label),
                 "test_nip28_c_create_channel_rejects_non_object_content: "
                 "exemplar %u stores nothing", (unsigned)i);
        CHECK(!r.result.should_store, label);
        if (r.result.should_store) all_ok = false;

        snprintf(label, sizeof(label),
                 "test_nip28_c_create_channel_rejects_non_object_content: "
                 "exemplar %u broadcasts nothing", (unsigned)i);
        CHECK(!r.result.should_broadcast, label);
        if (r.result.should_broadcast) all_ok = false;

        snprintf(label, sizeof(label),
                 "test_nip28_c_create_channel_rejects_non_object_content: "
                 "exemplar %u carries the exact reject string", (unsigned)i);
        CHECK(strcmp(r.result.response_msg, reject_msg) == 0, label);
        if (strcmp(r.result.response_msg, reject_msg) != 0) all_ok = false;

        free(ev.content);
    }

    CHECK(all_ok, "test_nip28_c_create_channel_rejects_non_object_content");

    nip_registry_destroy(reg);
}

/* ---------------------------------------------------------------------------
 * Channel metadata (kind 41) without a channel reference: rejected on
 * publish. Every exemplar is one shape class of "no e tag with a value" —
 * an empty tags array, tags that carry no e tag, an e tag with an empty
 * value, and a name-only e tag with no value element at all. The name-only
 * shape is defined behavior: the tag API yields no values array for it, so
 * the implementation must not dereference one — it counts as absent and
 * takes the same reject path as a missing tag. Each exemplar must carry
 * the full reject vector and the exact negative message. Processing goes
 * through composition exactly as the kind-40 tests do — the reject must be
 * nip28's vote on a matched kind, not a silent no-match.
 * --------------------------------------------------------------------------- */
static void test_nip28_c_metadata_requires_e_tag(void) {
    static const char *exemplars[] = {
        "[]",                 /* empty tags array */
        "[[\"t\",\"pets\"]]", /* tags without an e tag */
        "[[\"e\",\"\"]]",     /* e tag with an empty value counts as absent */
        "[[\"e\"]]",          /* name-only tag, no values array, counts as absent */
    };
    static const char *reject_msg =
        "error: NIP-28 kind 41 requires an e tag identifying the channel";
    nip_registry_t *reg = nip_registry_create();
    bool all_ok = true;
    size_t i;

    CHECK(reg != NULL, "registry creates");
    if (reg == NULL) return;

    nip_registry_register_providers(reg);

    for (i = 0; i < sizeof(exemplars) / sizeof(exemplars[0]); i++) {
        event_t ev = dummy_event_with_tags(41, exemplars[i]);
        nip_kind_composition_result_t r;
        char label[160];

        CHECK(ev.tags_json != NULL, "kind 41 fixture tags are set");
        if (ev.tags_json == NULL) {
            all_ok = false;
            continue;
        }

        r = nip_composition_process_kind(reg, 1, &ev, NULL, "wss://relay.example");

        snprintf(label, sizeof(label),
                 "test_nip28_c_metadata_requires_e_tag: "
                 "exemplar %u ('%s') is voted on by a matched kind handler",
                 (unsigned)i, exemplars[i]);
        CHECK(r.any_handler_matched, label);
        if (!r.any_handler_matched) all_ok = false;

        snprintf(label, sizeof(label),
                 "test_nip28_c_metadata_requires_e_tag: "
                 "exemplar %u ('%s') is not accepted", (unsigned)i, exemplars[i]);
        CHECK(!r.result.accepted, label);
        if (r.result.accepted) all_ok = false;

        snprintf(label, sizeof(label),
                 "test_nip28_c_metadata_requires_e_tag: "
                 "exemplar %u stores nothing", (unsigned)i);
        CHECK(!r.result.should_store, label);
        if (r.result.should_store) all_ok = false;

        snprintf(label, sizeof(label),
                 "test_nip28_c_metadata_requires_e_tag: "
                 "exemplar %u broadcasts nothing", (unsigned)i);
        CHECK(!r.result.should_broadcast, label);
        if (r.result.should_broadcast) all_ok = false;

        snprintf(label, sizeof(label),
                 "test_nip28_c_metadata_requires_e_tag: "
                 "exemplar %u carries the exact reject string", (unsigned)i);
        CHECK(strcmp(r.result.response_msg, reject_msg) == 0, label);
        if (strcmp(r.result.response_msg, reject_msg) != 0) all_ok = false;

        free(ev.tags_json);
    }

    CHECK(all_ok, "test_nip28_c_metadata_requires_e_tag");

    nip_registry_destroy(reg);
}

/* ---------------------------------------------------------------------------
 * Channel metadata (kind 41) that identifies its channel through at least
 * one e tag with a non-empty value is accepted on publish with the full
 * accept vector: stored and broadcast with an empty response message. The
 * exemplar carries a marked, relay-qualified e tag next to a t-category tag
 * — marker names, relay URLs, and secondary tags are not validated; only
 * value presence is, exactly as in the reject test above. Processing goes
 * through composition exactly as the other kind-41 test does — the vote
 * must be nip28's on a matched kind, not a silent no-match.
 * --------------------------------------------------------------------------- */
static void test_nip28_c_metadata_with_e_tag_accepts(void) {
    static const char *tags_json =
        "[[\"e\",\"cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc\","
        "\"wss://relay.example\",\"root\"],[\"t\",\"pets\"]]";
    static const char *content = "{\"name\":\"Updated Demo Channel\"}";
    nip_registry_t *reg = nip_registry_create();

    CHECK(reg != NULL, "registry creates");
    if (reg == NULL) return;

    nip_registry_register_providers(reg);

    /* Given: synthetic kind 41 pointing at a channel through a 64-hex
     * e-tag value with relay URL and root marker, plus a t tag, and the
     * channel-metadata content object. NULL storage (vote-only — never
     * dereferenced). */
    {
        event_t ev = dummy_event_with_tags(41, tags_json);
        nip_kind_composition_result_t r;

        CHECK(ev.tags_json != NULL, "kind 41 fixture tags are set");
        if (ev.tags_json == NULL) {
            nip_registry_destroy(reg);
            return;
        }
        ev.content = strdup(content);
        ev.content_len = ev.content ? strlen(content) : 0;
        CHECK(ev.content != NULL, "kind 41 fixture content is set");
        if (ev.content == NULL) {
            free(ev.tags_json);
            nip_registry_destroy(reg);
            return;
        }

        /* When: processed through composition (NULL storage permitted). */
        r = nip_composition_process_kind(reg, 1, &ev, NULL, "wss://relay.example");

        /* Then: the full accept vector, empty response message. */
        CHECK(r.any_handler_matched, "kind 41 matches the nip28 kind handler");
        CHECK(r.result.accepted,
              "test_nip28_c_metadata_with_e_tag_accepts: accepted");
        CHECK(r.result.should_store,
              "test_nip28_c_metadata_with_e_tag_accepts: should_store");
        CHECK(r.result.should_broadcast,
              "test_nip28_c_metadata_with_e_tag_accepts: should_broadcast");
        CHECK(r.result.response_msg[0] == '\0',
              "test_nip28_c_metadata_with_e_tag_accepts: response_msg empty");

        free(ev.content);
        free(ev.tags_json);
    }

    nip_registry_destroy(reg);
}

/* ---------------------------------------------------------------------------
 * Channel message (kind 42) with no channel reference: rejected on publish.
 * Every exemplar is one shape class of "no e tag with a value" — an empty
 * tags array (no tags at all), tags that point at a user through a p tag
 * but carry no e tag, a name-only e tag with no value element at all, and
 * an e tag with an empty value. Name-only and empty-valued are defined
 * behavior: the tag API yields no values array for a name-only tag, so the
 * implementation must not dereference one — both shapes count as absent
 * and take the same reject path as a missing tag. Each exemplar must carry
 * the full reject vector and the exact negative message. Processing goes
 * through composition exactly as the kind-40 and kind-41 tests do — the
 * reject must be nip28's vote on a matched kind, not a silent no-match.
 * --------------------------------------------------------------------------- */
static void test_nip28_c_message_requires_e_tag(void) {
    static const char *exemplars[] = {
        "[]",                 /* tagless kind 42 */
        "[[\"p\",\"dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd\"]]",
        "[[\"e\"]]",          /* name-only tag, no values array, counts as absent */
        "[[\"e\",\"\"]]",     /* e tag with an empty value counts as absent */
    };
    static const char *reject_msg =
        "error: NIP-28 kind 42 requires an e tag identifying the channel";
    nip_registry_t *reg = nip_registry_create();
    bool all_ok = true;
    size_t i;

    CHECK(reg != NULL, "registry creates");
    if (reg == NULL) return;

    nip_registry_register_providers(reg);

    for (i = 0; i < sizeof(exemplars) / sizeof(exemplars[0]); i++) {
        event_t ev = dummy_event_with_tags(42, exemplars[i]);
        nip_kind_composition_result_t r;
        char label[160];

        CHECK(ev.tags_json != NULL, "kind 42 fixture tags are set");
        if (ev.tags_json == NULL) {
            all_ok = false;
            continue;
        }

        r = nip_composition_process_kind(reg, 1, &ev, NULL, "wss://relay.example");

        snprintf(label, sizeof(label),
                 "test_nip28_c_message_requires_e_tag: "
                 "exemplar %u ('%s') is voted on by a matched kind handler",
                 (unsigned)i, exemplars[i]);
        CHECK(r.any_handler_matched, label);
        if (!r.any_handler_matched) all_ok = false;

        snprintf(label, sizeof(label),
                 "test_nip28_c_message_requires_e_tag: "
                 "exemplar %u ('%s') is not accepted", (unsigned)i, exemplars[i]);
        CHECK(!r.result.accepted, label);
        if (r.result.accepted) all_ok = false;

        snprintf(label, sizeof(label),
                 "test_nip28_c_message_requires_e_tag: "
                 "exemplar %u stores nothing", (unsigned)i);
        CHECK(!r.result.should_store, label);
        if (r.result.should_store) all_ok = false;

        snprintf(label, sizeof(label),
                 "test_nip28_c_message_requires_e_tag: "
                 "exemplar %u broadcasts nothing", (unsigned)i);
        CHECK(!r.result.should_broadcast, label);
        if (r.result.should_broadcast) all_ok = false;

        snprintf(label, sizeof(label),
                 "test_nip28_c_message_requires_e_tag: "
                 "exemplar %u carries the exact reject string", (unsigned)i);
        CHECK(strcmp(r.result.response_msg, reject_msg) == 0, label);
        if (strcmp(r.result.response_msg, reject_msg) != 0) all_ok = false;

        free(ev.content);
        free(ev.tags_json);
    }

    CHECK(all_ok, "test_nip28_c_message_requires_e_tag");

    nip_registry_destroy(reg);
}

/* ---------------------------------------------------------------------------
 * Channel message (kind 42) that identifies its channel through at least
 * one e tag with a non-empty value is accepted on publish with the full
 * accept vector: stored and broadcast with an empty response message.
 * The exemplar is the channel reference the NIP's reply shape points at:
 * a 64-hex value with a relay URL and a root marker. Presence is
 * marker-agnostic — neither the marker, the relay URL, nor any further
 * tag field is validated, exactly as in the reject test above. Processing
 * goes through composition exactly as the other kind-42 test does — the
 * vote must be nip28's on a matched kind, not a silent no-match.
 * --------------------------------------------------------------------------- */
static void test_nip28_c_message_with_root_e_tag_accepts(void) {
    static const char *tags_json =
        "[[\"e\",\"eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee\","
        "\"wss://relay.example\",\"root\"]]";
    static const char *content = "hello from the channel";
    nip_registry_t *reg = nip_registry_create();

    CHECK(reg != NULL, "registry creates");
    if (reg == NULL) return;

    nip_registry_register_providers(reg);

    /* Given: synthetic kind 42 pointing at a channel through a 64-hex
     * e-tag value with relay URL and root marker, carrying the chat
     * message as content. NULL storage (vote-only — never dereferenced). */
    {
        event_t ev = dummy_event_with_tags(42, tags_json);
        nip_kind_composition_result_t r;

        CHECK(ev.tags_json != NULL, "kind 42 exemplar tags are set");
        if (ev.tags_json == NULL) {
            nip_registry_destroy(reg);
            return;
        }
        ev.content = strdup(content);
        ev.content_len = ev.content ? strlen(content) : 0;
        CHECK(ev.content != NULL, "kind 42 exemplar content is set");
        if (ev.content == NULL) {
            free(ev.tags_json);
            nip_registry_destroy(reg);
            return;
        }

        /* When: processed through composition. */
        r = nip_composition_process_kind(reg, 1, &ev, NULL, "wss://relay.example");

        /* Then: the full accept vector, empty response message. */
        CHECK(r.any_handler_matched, "kind 42 matches the nip28 kind handler");
        CHECK(r.result.accepted,
              "test_nip28_c_message_with_root_e_tag_accepts: accepted");
        CHECK(r.result.should_store,
              "test_nip28_c_message_with_root_e_tag_accepts: should_store");
        CHECK(r.result.should_broadcast,
              "test_nip28_c_message_with_root_e_tag_accepts: should_broadcast");
        CHECK(r.result.response_msg[0] == '\0',
              "test_nip28_c_message_with_root_e_tag_accepts: response_msg empty");

        free(ev.content);
        free(ev.tags_json);
    }

    nip_registry_destroy(reg);
}

/* ---------------------------------------------------------------------------
 * Channel message (kind 42) marker leniency: a message that points at its
 * channel through an e tag with a non-empty value is accepted even when no
 * "root" marker exists anywhere in the tag set. The two exemplars are the
 * lenient ends of that policy: a 64-hex value qualified with a relay URL
 * and a "reply" marker (the NIP's reply reference shape, with no root
 * marker), and a bare unmarked 64-hex value with no relay URL and no
 * marker at all. Marker names, relay URLs, and tag positions are not
 * validated — only value presence is. Processing goes through composition
 * exactly as the other kind-42 tests do — the vote must be nip28's on a
 * matched kind, not a silent no-match.
 * --------------------------------------------------------------------------- */
static void test_nip28_c_message_reply_marker_accepts(void) {
    static const char *exemplars[] = {
        "[[\"e\","
        "\"ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff\"," /* 64-hex id */
        "\"wss://relay.example\",\"reply\"]]", /* reply-marked value, no root marker */
        "[[\"e\",\"9999999999999999999999999999999999999999999999999999999999999999\"]]",
                                               /* bare unmarked value */
    };
    static const char *content = "hello from the channel again";
    nip_registry_t *reg = nip_registry_create();
    bool all_ok = true;
    size_t i;

    CHECK(reg != NULL, "registry creates");
    if (reg == NULL) return;

    nip_registry_register_providers(reg);

    for (i = 0; i < sizeof(exemplars) / sizeof(exemplars[0]); i++) {
        event_t ev = dummy_event_with_tags(42, exemplars[i]);
        nip_kind_composition_result_t r;
        char label[256];

        ev.content = strdup(content);
        ev.content_len = ev.content ? strlen(content) : 0;
        CHECK(ev.content != NULL, "kind 42 leniency fixture content is set");

        CHECK(ev.tags_json != NULL, "kind 42 leniency fixture tags are set");
        if (ev.content == NULL || ev.tags_json == NULL) {
            all_ok = false;
            free(ev.content);
            free(ev.tags_json);
            continue;
        }

        r = nip_composition_process_kind(reg, 1, &ev, NULL, "wss://relay.example");

        snprintf(label, sizeof(label),
                 "test_nip28_c_message_reply_marker_accepts: "
                 "exemplar %u is voted on by a matched kind handler", (unsigned)i);
        CHECK(r.any_handler_matched, label);
        if (!r.any_handler_matched) all_ok = false;

        snprintf(label, sizeof(label),
                 "test_nip28_c_message_reply_marker_accepts: "
                 "exemplar %u ('%s') is accepted", (unsigned)i, exemplars[i]);
        CHECK(r.result.accepted, label);
        if (!r.result.accepted) all_ok = false;

        snprintf(label, sizeof(label),
                 "test_nip28_c_message_reply_marker_accepts: "
                 "exemplar %u is stored", (unsigned)i);
        CHECK(r.result.should_store, label);
        if (!r.result.should_store) all_ok = false;

        snprintf(label, sizeof(label),
                 "test_nip28_c_message_reply_marker_accepts: "
                 "exemplar %u is broadcast", (unsigned)i);
        CHECK(r.result.should_broadcast, label);
        if (!r.result.should_broadcast) all_ok = false;

        snprintf(label, sizeof(label),
                 "test_nip28_c_message_reply_marker_accepts: "
                 "exemplar %u has an empty response message", (unsigned)i);
        CHECK(r.result.response_msg[0] == '\0', label);
        if (r.result.response_msg[0] != '\0') all_ok = false;

        free(ev.content);
        free(ev.tags_json);
    }

    CHECK(all_ok, "test_nip28_c_message_reply_marker_accepts");

    nip_registry_destroy(reg);
}

/* ---------------------------------------------------------------------------
 * Hide message (kind 43) with no message reference: rejected on publish.
 * Every exemplar is one shape class of "no e tag with a value" — no tags
 * at all, an e tag with an empty value, and a name-only e tag with no
 * value element at all. Name-only and empty-valued shapes are defined
 * behavior: the tag API yields no values array for a name-only tag, so
 * the implementation must not dereference one — both shapes count as
 * absent and take the same reject path as a missing tag. Each exemplar
 * carries a hide-reason content object and must be rejected with the
 * full reject vector and the exact negative message. Processing goes
 * through composition exactly as the kind-40, kind-41, and kind-42 tests
 * do — the reject must be nip28's vote on a matched kind, not a silent
 * no-match.
 * --------------------------------------------------------------------------- */
static void test_nip28_c_hide_requires_e_tag(void) {
    static const char *exemplars[] = {
        "[]",             /* tagless kind 43 */
        "[[\"e\",\"\"]]", /* e tag with an empty value counts as absent */
        "[[\"e\"]]",      /* name-only tag, no values array, counts as absent */
    };
    static const char *reject_msg =
        "error: NIP-28 kind 43 requires an e tag with the hidden message id";
    static const char *content = "{\"reason\":\"Dick pic\"}";
    nip_registry_t *reg = nip_registry_create();
    bool all_ok = true;
    size_t i;

    CHECK(reg != NULL, "registry creates");
    if (reg == NULL) return;

    nip_registry_register_providers(reg);

    for (i = 0; i < sizeof(exemplars) / sizeof(exemplars[0]); i++) {
        event_t ev = dummy_event_with_tags(43, exemplars[i]);
        nip_kind_composition_result_t r;
        char label[160];

        ev.content = strdup(content);
        ev.content_len = ev.content ? strlen(content) : 0;
        CHECK(ev.content != NULL, "kind 43 fixture content is set");

        CHECK(ev.tags_json != NULL, "kind 43 fixture tags are set");
        if (ev.content == NULL || ev.tags_json == NULL) {
            all_ok = false;
            free(ev.content);
            free(ev.tags_json);
            continue;
        }

        r = nip_composition_process_kind(reg, 1, &ev, NULL, "wss://relay.example");

        snprintf(label, sizeof(label),
                 "test_nip28_c_hide_requires_e_tag: "
                 "exemplar %u is voted on by a matched kind handler", (unsigned)i);
        CHECK(r.any_handler_matched, label);
        if (!r.any_handler_matched) all_ok = false;

        snprintf(label, sizeof(label),
                 "test_nip28_c_hide_requires_e_tag: "
                 "exemplar %u ('%s') is not accepted", (unsigned)i, exemplars[i]);
        CHECK(!r.result.accepted, label);
        if (r.result.accepted) all_ok = false;

        snprintf(label, sizeof(label),
                 "test_nip28_c_hide_requires_e_tag: "
                 "exemplar %u stores nothing", (unsigned)i);
        CHECK(!r.result.should_store, label);
        if (r.result.should_store) all_ok = false;

        snprintf(label, sizeof(label),
                 "test_nip28_c_hide_requires_e_tag: "
                 "exemplar %u broadcasts nothing", (unsigned)i);
        CHECK(!r.result.should_broadcast, label);
        if (r.result.should_broadcast) all_ok = false;

        snprintf(label, sizeof(label),
                 "test_nip28_c_hide_requires_e_tag: "
                 "exemplar %u carries the exact reject string", (unsigned)i);
        CHECK(strcmp(r.result.response_msg, reject_msg) == 0, label);
        if (strcmp(r.result.response_msg, reject_msg) != 0) all_ok = false;

        free(ev.content);
        free(ev.tags_json);
    }

    CHECK(all_ok, "test_nip28_c_hide_requires_e_tag");

    nip_registry_destroy(reg);
}

/* ---------------------------------------------------------------------------
 * Hide message (kind 43) accept side: a hide that does carry an e tag with
 * a non-empty value is accepted with the full accept vector even though the
 * relay performs no referent lookup. The exemplars name message ids that
 * exist in no store the relay can reach — a well-formed 64-hex id that was
 * never seen, and the same id qualified with a relay URL, a marker, and a
 * further value — and processing runs against a NULL storage context, so
 * an implementation that consulted the store could not answer at all. Tag
 * shape is the only thing validated; the id the tag names, and every field
 * around it, are never inspected. Processing goes through composition
 * exactly as the kind-40 through kind-43 reject tests do — the accept must
 * be nip28's vote on a matched kind, not a silent no-match.
 * --------------------------------------------------------------------------- */
static void test_nip28_c_hide_accepts_unknown_referent(void) {
    static const char *exemplars[] = {
        "[[\"e\",\"abcdabcdabcdabcdabcdabcdabcdabcdabcdabcdabcdabcdabcdabcdabcd\"]]",
            /* well-formed 64-hex id that exists nowhere in any store */
        "[[\"e\",\"abcdabcdabcdabcdabcdabcdabcdabcdabcdabcdabcdabcdabcdabcdabcd\","
        "\"wss://relay.example\",\"reply\",\"fifth-field\"]]",
            /* same unknown id with relay URL, marker, and a further value */
    };
    static const char *content = "{\"reason\":\"Dick pic\"}";
    nip_registry_t *reg = nip_registry_create();
    bool all_ok = true;
    size_t i;

    CHECK(reg != NULL, "registry creates");
    if (reg == NULL) return;

    nip_registry_register_providers(reg);

    for (i = 0; i < sizeof(exemplars) / sizeof(exemplars[0]); i++) {
        event_t ev = dummy_event_with_tags(43, exemplars[i]);
        nip_kind_composition_result_t r;
        char label[256];

        ev.content = strdup(content);
        ev.content_len = ev.content ? strlen(content) : 0;
        CHECK(ev.content != NULL, "kind 43 accept fixture content is set");

        CHECK(ev.tags_json != NULL, "kind 43 accept fixture tags are set");
        if (ev.content == NULL || ev.tags_json == NULL) {
            all_ok = false;
            free(ev.content);
            free(ev.tags_json);
            continue;
        }

        r = nip_composition_process_kind(reg, 1, &ev, NULL, "wss://relay.example");

        snprintf(label, sizeof(label),
                 "test_nip28_c_hide_accepts_unknown_referent: "
                 "exemplar %u is voted on by a matched kind handler", (unsigned)i);
        CHECK(r.any_handler_matched, label);
        if (!r.any_handler_matched) all_ok = false;

        snprintf(label, sizeof(label),
                 "test_nip28_c_hide_accepts_unknown_referent: "
                 "exemplar %u ('%s') is accepted", (unsigned)i, exemplars[i]);
        CHECK(r.result.accepted, label);
        if (!r.result.accepted) all_ok = false;

        snprintf(label, sizeof(label),
                 "test_nip28_c_hide_accepts_unknown_referent: "
                 "exemplar %u is stored", (unsigned)i);
        CHECK(r.result.should_store, label);
        if (!r.result.should_store) all_ok = false;

        snprintf(label, sizeof(label),
                 "test_nip28_c_hide_accepts_unknown_referent: "
                 "exemplar %u is broadcast", (unsigned)i);
        CHECK(r.result.should_broadcast, label);
        if (!r.result.should_broadcast) all_ok = false;

        snprintf(label, sizeof(label),
                 "test_nip28_c_hide_accepts_unknown_referent: "
                 "exemplar %u has an empty response message", (unsigned)i);
        CHECK(r.result.response_msg[0] == '\0', label);
        if (r.result.response_msg[0] != '\0') all_ok = false;

        free(ev.content);
        free(ev.tags_json);
    }

    CHECK(all_ok, "test_nip28_c_hide_accepts_unknown_referent");

    nip_registry_destroy(reg);
}

/* ---------------------------------------------------------------------------
 * Mute user (kind 44) without the muted user's pubkey: rejected on publish.
 * Every exemplar is one shape class of "no p tag with a value" — no tags
 * at all, tags that point at a channel through an e tag but carry no p
 * tag, a p tag with an empty value, and a name-only p tag with no value
 * element at all. Name-only and empty-valued shapes are defined behavior:
 * the tag API yields no values array for a name-only tag, so the
 * implementation must not dereference one — both shapes count as absent
 * and take the same reject path as a missing tag. Each exemplar carries a
 * mute-reason content object and must be rejected with the full reject
 * vector and the exact negative message. Processing goes through
 * composition exactly as the kind-40 through kind-43 reject tests do —
 * the reject must be nip28's vote on a matched kind, not a silent
 * no-match.
 * --------------------------------------------------------------------------- */
static void test_nip28_c_mute_requires_p_tag(void) {
    static const char *exemplars[] = {
        "[]",             /* tagless kind 44 */
        "[[\"e\","
        "\"eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee\"]]",
                          /* e-pointing kind 44: tags a channel, not a user */
        "[[\"p\",\"\"]]", /* p tag with an empty value counts as absent */
        "[[\"p\"]]",      /* name-only tag, no values array, counts as absent */
    };
    static const char *reject_msg =
        "error: NIP-28 kind 44 requires a p tag with the muted user pubkey";
    static const char *content = "{\"reason\":\"muted\"}";
    nip_registry_t *reg = nip_registry_create();
    bool all_ok = true;
    size_t i;

    CHECK(reg != NULL, "registry creates");
    if (reg == NULL) return;

    nip_registry_register_providers(reg);

    for (i = 0; i < sizeof(exemplars) / sizeof(exemplars[0]); i++) {
        event_t ev = dummy_event_with_tags(44, exemplars[i]);
        nip_kind_composition_result_t r;
        char label[256];

        ev.content = strdup(content);
        ev.content_len = ev.content ? strlen(content) : 0;
        CHECK(ev.content != NULL, "kind 44 fixture content is set");

        CHECK(ev.tags_json != NULL, "kind 44 fixture tags are set");
        if (ev.content == NULL || ev.tags_json == NULL) {
            all_ok = false;
            free(ev.content);
            free(ev.tags_json);
            continue;
        }

        r = nip_composition_process_kind(reg, 1, &ev, NULL, "wss://relay.example");

        snprintf(label, sizeof(label),
                 "test_nip28_c_mute_requires_p_tag: "
                 "exemplar %u is voted on by a matched kind handler", (unsigned)i);
        CHECK(r.any_handler_matched, label);
        if (!r.any_handler_matched) all_ok = false;

        snprintf(label, sizeof(label),
                 "test_nip28_c_mute_requires_p_tag: "
                 "exemplar %u ('%s') is not accepted", (unsigned)i, exemplars[i]);
        CHECK(!r.result.accepted, label);
        if (r.result.accepted) all_ok = false;

        snprintf(label, sizeof(label),
                 "test_nip28_c_mute_requires_p_tag: "
                 "exemplar %u stores nothing", (unsigned)i);
        CHECK(!r.result.should_store, label);
        if (r.result.should_store) all_ok = false;

        snprintf(label, sizeof(label),
                 "test_nip28_c_mute_requires_p_tag: "
                 "exemplar %u broadcasts nothing", (unsigned)i);
        CHECK(!r.result.should_broadcast, label);
        if (r.result.should_broadcast) all_ok = false;

        snprintf(label, sizeof(label),
                 "test_nip28_c_mute_requires_p_tag: "
                 "exemplar %u carries the exact reject string", (unsigned)i);
        CHECK(strcmp(r.result.response_msg, reject_msg) == 0, label);
        if (strcmp(r.result.response_msg, reject_msg) != 0) all_ok = false;

        free(ev.content);
        free(ev.tags_json);
    }

    CHECK(all_ok, "test_nip28_c_mute_requires_p_tag");

    nip_registry_destroy(reg);
}

/* ---------------------------------------------------------------------------
 * Mute user (kind 44) accept side: a mute that does carry a p tag with a
 * non-empty value is accepted on publish with the full accept vector:
 * stored and broadcast with an empty response message. The exemplar is the
 * bare mute shape the NIP names — a 64-hex pubkey as the p value, over a
 * mute-reason content object. Only value presence is validated: the relay
 * performs no lookup of the muted user, and marker names, relay URLs, and
 * further tag fields around the value are never inspected. Processing goes
 * through composition exactly as the kind-40 through kind-43 accept tests
 * do — the accept must be nip28's vote on a matched kind, not a silent
 * no-match.
 * --------------------------------------------------------------------------- */
static void test_nip28_c_mute_with_p_tag_accepts(void) {
    static const char *tags_json =
        "[[\"p\",\"cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc\"]]";
    static const char *content = "{\"reason\":\"Posting dick pics\"}";
    nip_registry_t *reg = nip_registry_create();

    CHECK(reg != NULL, "registry creates");
    if (reg == NULL) return;

    nip_registry_register_providers(reg);

    /* Given: synthetic kind 44 pointing at the muted user through a 64-hex
     * p-tag value, carrying the mute-reason content object. NULL storage
     * (vote-only — never dereferenced). */
    {
        event_t ev = dummy_event_with_tags(44, tags_json);
        nip_kind_composition_result_t r;

        CHECK(ev.tags_json != NULL, "kind 44 exemplar tags are set");
        if (ev.tags_json == NULL) {
            nip_registry_destroy(reg);
            return;
        }
        ev.content = strdup(content);
        ev.content_len = ev.content ? strlen(content) : 0;
        CHECK(ev.content != NULL, "kind 44 exemplar content is set");
        if (ev.content == NULL) {
            free(ev.tags_json);
            nip_registry_destroy(reg);
            return;
        }

        /* When: processed through composition (NULL storage permitted). */
        r = nip_composition_process_kind(reg, 1, &ev, NULL, "wss://relay.example");

        /* Then: the full accept vector, empty response message. */
        CHECK(r.any_handler_matched, "kind 44 matches the nip28 kind handler");
        CHECK(r.result.accepted,
              "test_nip28_c_mute_with_p_tag_accepts: accepted");
        CHECK(r.result.should_store,
              "test_nip28_c_mute_with_p_tag_accepts: should_store");
        CHECK(r.result.should_broadcast,
              "test_nip28_c_mute_with_p_tag_accepts: should_broadcast");
        CHECK(r.result.response_msg[0] == '\0',
              "test_nip28_c_mute_with_p_tag_accepts: response_msg empty");

        free(ev.content);
        free(ev.tags_json);
    }

    nip_registry_destroy(reg);
}

int main(void) {
    printf("Running nip28 kind-claim composition tests...\n");
    test_nip28_c_handles_only_kinds_40_to_44();
    test_nip28_c_create_channel_accepts_valid_kind40();
    test_nip28_c_create_channel_rejects_non_object_content();
    test_nip28_c_metadata_requires_e_tag();
    test_nip28_c_metadata_with_e_tag_accepts();
    test_nip28_c_message_requires_e_tag();
    test_nip28_c_message_with_root_e_tag_accepts();
    test_nip28_c_message_reply_marker_accepts();
    test_nip28_c_hide_requires_e_tag();
    test_nip28_c_hide_accepts_unknown_referent();
    test_nip28_c_mute_requires_p_tag();
    test_nip28_c_mute_with_p_tag_accepts();
    printf("nip28: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail; /* exit code = failure count */
}
