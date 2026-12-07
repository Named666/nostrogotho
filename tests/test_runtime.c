/* Runtime pool tests: event_dup, shared crypto core, validation-pool
 * roundtrip + inbox ordering, fanout collect equivalence + concurrency.
 *
 * Links the pool/worker/manager objects directly (no relay, no sockets);
 * crypto tests mint their own signatures with a sign context like
 * test_crypto.c. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include <pthread.h>
#include <mongoose.h>
#include <secp256k1.h>
#include <secp256k1_schnorrsig.h>
#include <secp256k1_extrakeys.h>
#include "nostrogotho.h"
#include "crypto.h"
#include "json_util.h"
#include "relay/connection_session.h"
#include "runtime/validation_pool.h"
#include "runtime/fanout_worker.h"
#include "runtime/writer.h"
#include "subscriptions/subscription_manager.h"
#include "event_cache.h"
#include "protocol/parser.h"
#include "test_heapcheck.h"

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

/* G (seckey = 1) x-only pubkey, the standard Nostr test key. */
#define G_XONLY \
    "79be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798"

static secp256k1_context *sign_ctx = NULL;

static int test_sign(const uint8_t seckey[32], const uint8_t msg32[32],
                     uint8_t sig64[64]) {
    static const uint8_t aux[32] = {0};
    secp256k1_keypair kp;
    if (!secp256k1_keypair_create(sign_ctx, &kp, seckey)) return 0;
    if (!secp256k1_schnorrsig_sign32(sign_ctx, sig64, msg32, &kp, aux)) return 0;
    return 1;
}

static void fill_event(event_t *ev, const char *pubkey, time_t created_at,
                       int kind, const char *tags_json, const char *content) {
    memset(ev, 0, sizeof(*ev));
    snprintf(ev->id, sizeof(ev->id),
             "0000000000000000000000000000000000000000000000000000000000000000");
    if (pubkey) snprintf(ev->pubkey, sizeof(ev->pubkey), "%s", pubkey);
    ev->created_at = created_at;
    ev->kind = kind;
    ev->tags_json = tags_json ? strdup(tags_json) : NULL;
    ev->tags_json_len = tags_json ? strlen(tags_json) : 0;
    ev->content = content ? strdup(content) : NULL;
    ev->content_len = content ? strlen(content) : 0;
    memset(ev->sig, '0', MAX_SIG_SIZE);
    ev->sig[MAX_SIG_SIZE] = '\0';
}

/* Stamp computed id + signature onto the event. */
static void stamp_valid(event_t *ev, const uint8_t seckey[32]) {
    uint8_t digest[32];
    uint8_t sig[64];
    char *id_hex;
    char *sig_hex;
    event_compute_digest(ev, digest);
    test_sign(seckey, digest, sig);
    id_hex = bytes_to_hex(digest, 32);
    sig_hex = bytes_to_hex(sig, 64);
    snprintf(ev->id, sizeof(ev->id), "%s", id_hex);
    snprintf(ev->sig, sizeof(ev->sig), "%s", sig_hex);
    free(id_hex);
    free(sig_hex);
}

/* Build a wire-format ["METHOD",{...}] frame for a signed event. */
static char *event_frame_for_method(const char *method, const event_t *ev) {
    char *frame = (char *)malloc(8192);
    if (!frame) return NULL;
    snprintf(frame, 8192,
             "[\"%s\",{\"id\":\"%s\",\"pubkey\":\"%s\",\"created_at\":%lld,"
             "\"kind\":%d,\"tags\":%s,\"content\":\"%s\",\"sig\":\"%s\"}]",
             method, ev->id, ev->pubkey, (long long)ev->created_at, ev->kind,
             ev->tags_json ? ev->tags_json : "[]",
             ev->content ? ev->content : "", ev->sig);
    return frame;
}

/* Build a wire-format ["EVENT",{...}] frame for a signed event. */
static char *event_to_frame(event_t *ev) {
    return event_frame_for_method("EVENT", ev);
}

/* Wrap the same signed event in the AUTH method the parser accepts. */
static char *event_to_auth_frame(event_t *ev) {
    return event_frame_for_method("AUTH", ev);
}

static void test_event_dup(void) {
    event_t src;
    event_t *copy;
    fill_event(&src, G_XONLY, 1700000000, 1, "[[\"p\",\"x\"]]", "hello");
    snprintf(src.id, sizeof(src.id), "%s", "ab");
    snprintf(src.sig, sizeof(src.sig), "%s", "cd");

    copy = event_dup(&src);
    CHECK(copy != NULL, "event_dup copies event");
    if (copy) {
        CHECK(strcmp(copy->id, "ab") == 0 &&
              strcmp(copy->pubkey, G_XONLY) == 0 &&
              strcmp(copy->sig, "cd") == 0 &&
              copy->created_at == 1700000000 && copy->kind == 1 &&
              copy->tags_json_len == src.tags_json_len &&
              strcmp(copy->tags_json, "[[\"p\",\"x\"]]") == 0 &&
              copy->content_len == 5 &&
              strcmp(copy->content, "hello") == 0,
              "event_dup fields match");
        CHECK(copy->tags_json != src.tags_json && copy->content != src.content,
              "event_dup deep-copies buffers");
        /* Mutating the copy leaves the source alone. */
        copy->content[0] = 'J';
        CHECK(src.content[0] == 'h', "event_dup copy is independent");
        event_free(copy);
    }
    CHECK(event_dup(NULL) == NULL, "event_dup NULL-safe");
    {
        event_t bare;
        event_t *bare_copy;
        memset(&bare, 0, sizeof(bare));
        snprintf(bare.pubkey, sizeof(bare.pubkey), "%s", G_XONLY);
        bare_copy = event_dup(&bare);
        CHECK(bare_copy && bare_copy->tags_json == NULL && bare_copy->content == NULL,
              "event_dup handles NULL buffers");
        event_free(bare_copy);
    }
    event_release(&src);
}

static void test_validate_crypto(void) {
    static const uint8_t seckey[32] = {
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1,
    };
    event_t ev;
    char reason[256];
    uint64_t us = 0;
    time_t now = time(NULL);

    fill_event(&ev, G_XONLY, now, 1, "[]", "hello");
    stamp_valid(&ev, seckey);
    memset(reason, 0, sizeof(reason));
    CHECK(validate_event_crypto(&ev, 65536, 100, 0, 0, reason, sizeof(reason), &us),
          "crypto core accepts valid event");
    CHECK(us > 0, "crypto core reports timing");

    /* Tampered content -> id mismatch. */
    ev.content[0] = 'X';
    CHECK(!validate_event_crypto(&ev, 65536, 100, 0, 0, reason, sizeof(reason), NULL) &&
          strcmp(reason, "invalid: event id, signature or delegation is invalid") == 0,
          "crypto core rejects tampered content with id reason");
    ev.content[0] = 'h';

    /* Wrong signature, right id. */
    ev.sig[0] = (ev.sig[0] == 'a') ? 'b' : 'a';
    CHECK(!validate_event_crypto(&ev, 65536, 100, 0, 0, reason, sizeof(reason), NULL),
          "crypto core rejects bad signature");
    stamp_valid(&ev, seckey);

    /* Bounds, each with its exact wire reason. */
    CHECK(!validate_event_crypto(&ev, 4, 100, 0, 0, reason, sizeof(reason), NULL) &&
          strcmp(reason, "content too large") == 0,
          "crypto core rejects oversize content");
    {
        event_t many;
        fill_event(&many, G_XONLY, now, 1, "[[\"a\",\"b\"],[\"c\",\"d\"]]", "x");
        CHECK(!validate_event_crypto(&many, 65536, 1, 0, 0, reason, sizeof(reason), NULL) &&
              strcmp(reason, "too many tags") == 0,
              "crypto core rejects too many tags");
        event_release(&many);
    }
    {
        event_t old;
        fill_event(&old, G_XONLY, now - 100000, 1, "[]", "x");
        CHECK(!validate_event_crypto(&old, 65536, 100, 60, 0, reason, sizeof(reason), NULL) &&
              strcmp(reason, "invalid: created_at is out of the acceptable range") == 0,
              "crypto core rejects stale timestamp");
        event_release(&old);
    }
    {
        event_t future;
        fill_event(&future, G_XONLY, now + 100000, 1, "[]", "x");
        CHECK(!validate_event_crypto(&future, 65536, 100, 0, 60, reason, sizeof(reason), NULL),
              "crypto core rejects future timestamp");
        event_release(&future);
    }
    {
        event_t missing;
        memset(&missing, 0, sizeof(missing));
        CHECK(!validate_event_crypto(&missing, 65536, 100, 0, 0, reason, sizeof(reason), NULL) &&
              strcmp(reason, "missing required fields") == 0,
              "crypto core rejects missing fields");
    }
    CHECK(!validate_event_crypto(NULL, 65536, 100, 0, 0, reason, sizeof(reason), NULL) &&
          strcmp(reason, "event is null") == 0,
          "crypto core NULL-safe");
    event_release(&ev);
}

#if HEAPCHECK_AVAILABLE
/* True only when the free left the whole message zeroed: no command, no
 * rejected subscription id, and no owned pointer anywhere in the payload. */
static bool protocol_message_is_cleared(const protocol_message_t *msg) {
    protocol_message_t empty;
    bool pointers_clear;

    memset(&empty, 0, sizeof(empty));
    pointers_clear = msg->rejected_subscription_id == NULL &&
                     msg->payload.req.subscription_id == NULL &&
                     msg->payload.req.filters == NULL &&
                     msg->payload.close.subscription_id == NULL &&
                     msg->payload.auth.challenge == NULL &&
                     msg->payload.count.subscription_id == NULL &&
                     msg->payload.count.filters == NULL;
    return msg->command == PROTOCOL_CMD_UNKNOWN && pointers_clear &&
           memcmp(msg, &empty, sizeof(empty)) == 0;
}

/* Each generated filter carries this many identical tag entries. A parsed
 * tag reserves MAX_TAG_ELEMENTS pointer slots, so the two filters own more
 * than 512 KiB once parsed. That volume makes a destructor that skips the
 * per-filter releases fail the heap check below instead of hiding inside the
 * 64 KiB noise bound. */
enum {
    LARGE_REQ_TAGS_PER_FILTER = 128,
    LARGE_REQ_ELEMENTS_PER_TAG = 5
};

/* Build a REQ frame whose two filters carry the tag volume above. Every tag
 * entry also carries four values, so the parsed tag strings are counted as
 * well. */
static char *build_large_req_frame(void) {
    static const char prefix[] = "[\"REQ\",\"char-sub\"";
    static const char filter_prefix[] =
        ",{\"kinds\":[1],\"authors\":[\"" G_XONLY "\"]";
    static const char tag_entry[] = ",\"#t\":[\"v0\",\"v1\",\"v2\",\"v3\"]";
    size_t capacity = sizeof(prefix) +
                      2 * (sizeof(filter_prefix) +
                           LARGE_REQ_TAGS_PER_FILTER * sizeof(tag_entry)) +
                      sizeof("]");
    char *frame = malloc(capacity);
    size_t pos;
    size_t filter;
    size_t tag;

    if (!frame) return NULL;
    pos = (size_t)snprintf(frame, capacity, "%s", prefix);
    for (filter = 0; filter < 2; filter++) {
        pos += (size_t)snprintf(frame + pos, capacity - pos, "%s",
                                filter_prefix);
        for (tag = 0; tag < LARGE_REQ_TAGS_PER_FILTER; tag++) {
            pos += (size_t)snprintf(frame + pos, capacity - pos, "%s",
                                    tag_entry);
        }
        pos += (size_t)snprintf(frame + pos, capacity - pos, "}");
    }
    snprintf(frame + pos, capacity - pos, "]");
    return frame;
}

/* True when both parsed filters carry the generated tag volume, so the heap
 * reading below measures the destructor rather than an empty fixture. A
 * parsed tag holds its name plus the four values in the frame. */
static bool large_req_filters_are_populated(const protocol_message_t *msg) {
    const filter_t *first;
    const filter_t *second;

    if (msg->payload.req.filters == NULL) return false;
    first = &msg->payload.req.filters[0];
    second = &msg->payload.req.filters[1];
    return first->tags_count == LARGE_REQ_TAGS_PER_FILTER &&
           second->tags_count == LARGE_REQ_TAGS_PER_FILTER &&
           first->tags[0].count == LARGE_REQ_ELEMENTS_PER_TAG &&
           second->tags[0].count == LARGE_REQ_ELEMENTS_PER_TAG;
}

/* Pin the current destructor behaviour for the three message shapes the
 * runtime feeds through protocol_message_free. Each parse must reach the
 * expected command, each free must wipe the message, and the heap must end
 * where it started, so a replacement destructor can be compared against
 * these exact observations. */
static void test_characterise_protocol_message_free(void) {
    enum { HEAP_NOISE_BOUND_BYTES = 64 * 1024 };
    static const uint8_t seckey[32] = {
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1,
    };
    static const char close_frame[] = "[\"CLOSE\",\"char-sub\"]";
    relay_config_t cfg;
    protocol_message_t msg;
    event_t auth_ev;
    char *req_frame;
    char *auth_frame;
    char reason[128];
    long long baseline;
    long long after_req;
    long long after_close;
    long long after_auth;
    long long delta;
    bool ok = true;

    memset(&cfg, 0, sizeof(cfg));
    cfg.max_ws_message_length = 5 * 1024 * 1024;
    cfg.max_subscription_id_length = 100;
    cfg.max_filters_per_subscription = 10;

    memset(&auth_ev, 0, sizeof(auth_ev));
    fill_event(&auth_ev, G_XONLY, time(NULL), 22242, "[]", "auth");
    stamp_valid(&auth_ev, seckey);
    req_frame = build_large_req_frame();
    if (req_frame == NULL) {
        event_release(&auth_ev);
        CHECK(0, "test_characterise_protocol_message_free");
        return;
    }
    auth_frame = event_to_auth_frame(&auth_ev);
    if (auth_frame == NULL) {
        free(req_frame);
        event_release(&auth_ev);
        CHECK(0, "test_characterise_protocol_message_free");
        return;
    }

    baseline = heapcheck_live_bytes();

    /* REQ with two filters. */
    memset(&msg, 0, sizeof(msg));
    reason[0] = '\0';
    if (!protocol_parse_client_message(req_frame, strlen(req_frame), &cfg, &msg,
                                       reason, sizeof(reason)) ||
        msg.command != PROTOCOL_CMD_REQ || msg.payload.req.filters_count != 2 ||
        !large_req_filters_are_populated(&msg)) {
        printf("  REQ parse: command=%d filters=%zu reason=%s\n",
               (int)msg.command, msg.payload.req.filters_count,
               reason[0] ? reason : "none");
        ok = false;
    }
    protocol_message_free(&msg);
    if (!protocol_message_is_cleared(&msg)) {
        printf("  REQ free left command=%d rejected_id=%p subscription_id=%p filters=%p\n",
               (int)msg.command, (void *)msg.rejected_subscription_id,
               (void *)msg.payload.req.subscription_id,
               (void *)msg.payload.req.filters);
        ok = false;
    }
    after_req = heapcheck_live_bytes();

    /* CLOSE. */
    memset(&msg, 0, sizeof(msg));
    reason[0] = '\0';
    if (!protocol_parse_client_message(close_frame, strlen(close_frame), &cfg,
                                       &msg, reason, sizeof(reason)) ||
        msg.command != PROTOCOL_CMD_CLOSE) {
        printf("  CLOSE parse: command=%d reason=%s\n",
               (int)msg.command, reason[0] ? reason : "none");
        ok = false;
    }
    protocol_message_free(&msg);
    if (!protocol_message_is_cleared(&msg)) {
        printf("  CLOSE free left command=%d subscription_id=%p\n",
               (int)msg.command, (void *)msg.payload.close.subscription_id);
        ok = false;
    }
    after_close = heapcheck_live_bytes();

    /* AUTH carrying a signed event. */
    memset(&msg, 0, sizeof(msg));
    reason[0] = '\0';
    if (!protocol_parse_client_message(auth_frame, strlen(auth_frame), &cfg, &msg,
                                       reason, sizeof(reason)) ||
        msg.command != PROTOCOL_CMD_AUTH || !msg.payload.auth.has_event) {
        printf("  AUTH parse: command=%d has_event=%d reason=%s\n",
               (int)msg.command, (int)msg.payload.auth.has_event,
               reason[0] ? reason : "none");
        ok = false;
    }
    protocol_message_free(&msg);
    if (!protocol_message_is_cleared(&msg)) {
        printf("  AUTH free left command=%d has_event=%d challenge=%p\n",
               (int)msg.command, (int)msg.payload.auth.has_event,
               (void *)msg.payload.auth.challenge);
        ok = false;
    }
    after_auth = heapcheck_live_bytes();

    delta = after_auth - baseline;
    if (delta < 0) delta = -delta;
    printf("  heap bytes: baseline=%lld after_req=%lld after_close=%lld"
           " after_auth=%lld delta=%lld bound=%d\n",
           baseline, after_req, after_close, after_auth, delta,
           (int)HEAP_NOISE_BOUND_BYTES);
    if (baseline < 0 || after_req < 0 || after_close < 0 || after_auth < 0 ||
        delta > HEAP_NOISE_BOUND_BYTES || !heapcheck_verify()) {
        ok = false;
    }

    free(req_frame);
    free(auth_frame);
    event_release(&auth_ev);

    CHECK(ok, "test_characterise_protocol_message_free");
}

static void test_protocol_message_free_preserves_owned_state(void) {
    enum { HEAP_NOISE_BOUND_BYTES = 64 * 1024, INVALID_PARSE_COUNT = 4096 };
    static const uint8_t seckey[32] = {
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1,
    };
    static const char close_frame[] = "[\"CLOSE\",\"char-sub\"]";
    static const char rejected_req[] =
        "[\"REQ\",\"rejected-req-0001\",{\"limit\":-1}]";
    static const char rejected_count[] =
        "[\"COUNT\",\"rejected-count-0001\",{\"limit\":-1}]";
    relay_config_t cfg;
    protocol_message_t msg;
    event_t auth_ev;
    char *req_frame;
    char *auth_frame;
    char reason[128];
    long long baseline;
    long long after_req;
    long long after_close;
    long long after_auth;
    long long after_successful_messages;
    long long before_rejected_loops;
    long long after_rejected_loops;
    long long successful_delta;
    long long rejected_delta;
    bool ok = true;

    memset(&cfg, 0, sizeof(cfg));
    cfg.max_ws_message_length = 5 * 1024 * 1024;
    cfg.max_subscription_id_length = 100;
    cfg.max_filters_per_subscription = 10;
    memset(&auth_ev, 0, sizeof(auth_ev));
    fill_event(&auth_ev, G_XONLY, time(NULL), 22242, "[]", "auth");
    stamp_valid(&auth_ev, seckey);
    req_frame = build_large_req_frame();
    if (req_frame == NULL) {
        event_release(&auth_ev);
        CHECK(0, "test_protocol_message_free_preserves_owned_state");
        return;
    }
    auth_frame = event_to_auth_frame(&auth_ev);
    if (auth_frame == NULL) {
        free(req_frame);
        event_release(&auth_ev);
        CHECK(0, "test_protocol_message_free_preserves_owned_state");
        return;
    }

    baseline = heapcheck_live_bytes();

    memset(&msg, 0, sizeof(msg));
    reason[0] = '\0';
    if (!protocol_parse_client_message(req_frame, strlen(req_frame), &cfg, &msg,
                                       reason, sizeof(reason)) ||
        msg.command != PROTOCOL_CMD_REQ || msg.payload.req.filters_count != 2 ||
        !large_req_filters_are_populated(&msg)) {
        printf("  REQ parse: command=%d filters=%zu reason=%s\n",
               (int)msg.command, msg.payload.req.filters_count,
               reason[0] ? reason : "none");
        ok = false;
    }
    protocol_message_free(&msg);
    if (!protocol_message_is_cleared(&msg)) ok = false;
    after_req = heapcheck_live_bytes();

    memset(&msg, 0, sizeof(msg));
    reason[0] = '\0';
    if (!protocol_parse_client_message(close_frame, strlen(close_frame), &cfg,
                                       &msg, reason, sizeof(reason)) ||
        msg.command != PROTOCOL_CMD_CLOSE) {
        printf("  CLOSE parse: command=%d reason=%s\n",
               (int)msg.command, reason[0] ? reason : "none");
        ok = false;
    }
    protocol_message_free(&msg);
    if (!protocol_message_is_cleared(&msg)) ok = false;
    after_close = heapcheck_live_bytes();

    memset(&msg, 0, sizeof(msg));
    reason[0] = '\0';
    if (!protocol_parse_client_message(auth_frame, strlen(auth_frame), &cfg, &msg,
                                       reason, sizeof(reason)) ||
        msg.command != PROTOCOL_CMD_AUTH || !msg.payload.auth.has_event) {
        printf("  AUTH parse: command=%d has_event=%d reason=%s\n",
               (int)msg.command, (int)msg.payload.auth.has_event,
               reason[0] ? reason : "none");
        ok = false;
    }
    protocol_message_free(&msg);
    if (!protocol_message_is_cleared(&msg)) ok = false;
    after_auth = heapcheck_live_bytes();
    after_successful_messages = after_auth;
    successful_delta = after_successful_messages - baseline;
    if (successful_delta < 0) successful_delta = -successful_delta;
    if (baseline < 0 || after_req < 0 || after_close < 0 || after_auth < 0 ||
        successful_delta > HEAP_NOISE_BOUND_BYTES || !heapcheck_verify()) {
        ok = false;
    }

    before_rejected_loops = heapcheck_live_bytes();
    for (int i = 0; i < INVALID_PARSE_COUNT; i++) {
        memset(&msg, 0, sizeof(msg));
        reason[0] = '\0';
        if (protocol_parse_client_message(rejected_req, strlen(rejected_req),
                                          &cfg, &msg, reason, sizeof(reason)) ||
            msg.command != PROTOCOL_CMD_UNKNOWN ||
            msg.rejected_subscription_id == NULL ||
            strcmp(msg.rejected_subscription_id, "rejected-req-0001") != 0) {
            printf("  invalid REQ parse %d: command=%d rejected_id=%s reason=%s\n",
                   i, (int)msg.command,
                   msg.rejected_subscription_id ? msg.rejected_subscription_id : "none",
                   reason[0] ? reason : "none");
            ok = false;
        }
        protocol_message_free(&msg);
        if (!protocol_message_is_cleared(&msg)) ok = false;
    }
    for (int i = 0; i < INVALID_PARSE_COUNT; i++) {
        memset(&msg, 0, sizeof(msg));
        reason[0] = '\0';
        if (protocol_parse_client_message(rejected_count, strlen(rejected_count),
                                          &cfg, &msg, reason, sizeof(reason)) ||
            msg.command != PROTOCOL_CMD_UNKNOWN ||
            msg.rejected_subscription_id == NULL ||
            strcmp(msg.rejected_subscription_id, "rejected-count-0001") != 0) {
            printf("  invalid COUNT parse %d: command=%d rejected_id=%s reason=%s\n",
                   i, (int)msg.command,
                   msg.rejected_subscription_id ? msg.rejected_subscription_id : "none",
                   reason[0] ? reason : "none");
            ok = false;
        }
        protocol_message_free(&msg);
        if (!protocol_message_is_cleared(&msg)) ok = false;
    }
    after_rejected_loops = heapcheck_live_bytes();
    rejected_delta = after_rejected_loops - before_rejected_loops;
    printf("  successful-message heap delta=%lld bound=%d\n",
           successful_delta, HEAP_NOISE_BOUND_BYTES);
    printf("  rejected-loop heap delta=%lld bound=%d\n",
           rejected_delta, HEAP_NOISE_BOUND_BYTES);
    if (before_rejected_loops < 0 || after_rejected_loops < 0 ||
        rejected_delta < 0 || rejected_delta > HEAP_NOISE_BOUND_BYTES ||
        !heapcheck_verify()) {
        ok = false;
    }

    free(req_frame);
    free(auth_frame);
    event_release(&auth_ev);
    CHECK(ok, "test_protocol_message_free_preserves_owned_state");
}
#endif

/* Duplicate screen: bloom + exact index. No false negatives ever; false
 * positives bounded after churn; invalidation clears entries. */
static void make_indexed_event(event_t *ev, unsigned index) {
    memset(ev, 0, sizeof(*ev));
    snprintf(ev->id, sizeof(ev->id), "%064x", index + 1);
    snprintf(ev->pubkey, sizeof(ev->pubkey), "%s", G_XONLY);
    ev->created_at = 1700000000;
    ev->kind = 1;
    ev->tags_json = strdup("[]");
    ev->tags_json_len = 2;
    ev->content = strdup("x");
    ev->content_len = 1;
    snprintf(ev->sig, sizeof(ev->sig), "%s", "sig");
}

static void test_duplicate_screen(void) {
    event_cache_config_t cfg;
    event_cache_t *cache;
    event_t ev;
    char idbuf[MAX_ID_SIZE + 1];
    int i, fp = 0;
    memset(&cfg, 0, sizeof(cfg));
    cfg.capacity = 128;
    cache = event_cache_create(&cfg);
    CHECK(cache != NULL, "dup screen cache creates");
    if (!cache) return;

    CHECK(!event_cache_is_duplicate(cache, NULL), "dup screen NULL-safe");
    CHECK(!event_cache_is_duplicate(NULL, "abc"), "dup screen NULL-cache-safe");

    /* Fill the ring: every appended ID must screen positive. */
    for (i = 0; i < 100; i++) {
        make_indexed_event(&ev, (unsigned)i);
        CHECK(event_cache_append(cache, &ev) != 0, "dup screen append");
        event_release(&ev);
    }
    for (i = 0; i < 100; i++) {
        snprintf(idbuf, sizeof(idbuf), "%064x", i + 1);
        if (!event_cache_is_duplicate(cache, idbuf)) {
            CHECK(0, "dup screen no false negatives");
            break;
        }
    }
    CHECK(i == 100, "dup screen hits all cached IDs");

    /* Fresh IDs must (almost) never screen positive. */
    for (i = 1000; i < 1200; i++) {
        snprintf(idbuf, sizeof(idbuf), "%064x", i + 1);
        if (event_cache_is_duplicate(cache, idbuf)) fp++;
    }
    CHECK(fp <= 2, "dup screen false positives bounded");

    /* Churn past capacity (evictions + rebuilds): live IDs still hit,
     * evicted IDs may or may not (bloom staleness is exact-resolved).
     * Pretend a flush persisted the first 100 so eviction can proceed
     * (same field relay.c sets on startup). */
    cache->persisted_seq = 100;
    for (i = 100; i < 600; i++) {
        make_indexed_event(&ev, (unsigned)i);
        if (event_cache_append(cache, &ev) == 0) {
            event_release(&ev);
            CHECK(0, "dup screen churn appends succeed once flushed");
            break;
        }
        event_release(&ev);
        /* Simulate the flush keeping up so eviction never stalls. */
        cache->persisted_seq = event_cache_next_seq(cache) - 1;
    }
    CHECK(i == 600, "dup screen churn appends all accepted");
    for (i = 600 - 128; i < 600; i++) {
        snprintf(idbuf, sizeof(idbuf), "%064x", i + 1);
        if (!event_cache_is_duplicate(cache, idbuf)) {
            CHECK(0, "dup screen survives eviction churn");
            break;
        }
    }
    CHECK(i == 600, "dup screen hits live IDs after churn");
    fp = 0;
    for (i = 100000; i < 100200; i++) {
        snprintf(idbuf, sizeof(idbuf), "%064x", i + 1);
        if (event_cache_is_duplicate(cache, idbuf)) fp++;
    }
    CHECK(fp <= 4, "dup screen fp stays bounded after churn");

    /* Invalidation clears the entry (bloom rebuilt on compact). */
    snprintf(idbuf, sizeof(idbuf), "%064x", 600);
    CHECK(event_cache_is_duplicate(cache, idbuf), "dup screen pre-invalidate hit");
    event_cache_invalidate_by_id(cache, idbuf);
    CHECK(!event_cache_is_duplicate(cache, idbuf), "dup screen clears invalidated ID");

    event_cache_destroy(cache);
}

/* append_owned adopts the event (no copy); failure retains ownership. */
static void test_append_owned(void) {
    event_cache_config_t cfg;
    event_cache_t *cache;
    memset(&cfg, 0, sizeof(cfg));
    cfg.capacity = 4;
    cache = event_cache_create(&cfg);
    CHECK(cache != NULL, "owned append cache creates");
    if (!cache) return;
    {
        event_t *owned = event_alloc();
        event_t *hit;
        uint64_t seq;
        make_indexed_event(owned, 7000);
        seq = event_cache_append_owned(cache, owned);
        CHECK(seq != 0, "owned append assigns seq");
        hit = event_cache_get_by_id(cache, "0000000000000000000000000000000000000000000000000000000000001b59");
        if (hit) {
            CHECK(strcmp(hit->content, "x") == 0, "owned append content intact");
            event_free(hit);
        } else {
            CHECK(0, "owned append retrievable");
        }
        /* DO NOT free(owned): adopted. */
    }
    {
        /* Fill with unflushed events so the next append backpressures. */
        int i;
        for (i = 1; i < 4; i++) {
            event_t ev;
            make_indexed_event(&ev, (unsigned)(8000 + i));
            CHECK(event_cache_append(cache, &ev) != 0, "owned test fill");
            event_release(&ev);
        }
        {
            event_t *owned = event_alloc();
            uint64_t seq;
            make_indexed_event(owned, 9000);
            seq = event_cache_append_owned(cache, owned);
            CHECK(seq == 0, "owned append fails when full of unflushed");
            /* Failure retains ownership: still valid, must free. */
            CHECK(strcmp(owned->id, "0000000000000000000000000000000000000000000000000000000000002329") == 0,
                  "owned append failure retains event");
            event_free(owned);
        }
    }
    event_cache_destroy(cache);
}

static void test_inbox_order(void) {    vpool_inbox_t inbox;
    validation_job_t j1, j2, j3;
    validation_job_t *ready;
    memset(&j1, 0, sizeof(j1));
    memset(&j2, 0, sizeof(j2));
    memset(&j3, 0, sizeof(j3));
    vpool_inbox_init(&inbox);
    CHECK(vpool_inbox_empty(&inbox), "inbox starts empty");
    CHECK(vpool_inbox_push(&inbox, &j1), "inbox push reports success");
    vpool_inbox_push(&inbox, &j2);
    vpool_inbox_push(&inbox, &j3);
    CHECK(vpool_inbox_depth(&inbox) == 3, "inbox depth counts queued jobs");
    CHECK(vpool_inbox_pop_ready(&inbox) == NULL, "inbox head blocks while in flight");
    {
        validation_job_t stranger;
        memset(&stranger, 0, sizeof(stranger));
        CHECK(!vpool_inbox_mark_done(&inbox, &stranger),
              "mark_done reports unknown job (drain frees it)");
    }
    /* Complete out of order: 3, 1, 2. Ready pops must still be 1, 2, 3. */
    vpool_inbox_mark_done(&inbox, &j3);
    CHECK(vpool_inbox_pop_ready(&inbox) == NULL, "later completion does not jump the queue");
    vpool_inbox_mark_done(&inbox, &j1);
    ready = vpool_inbox_pop_ready(&inbox);
    CHECK(ready == &j1, "head pops once done");
    CHECK(vpool_inbox_pop_ready(&inbox) == NULL, "middle still blocks");
    vpool_inbox_mark_done(&inbox, &j2);
    CHECK(vpool_inbox_pop_ready(&inbox) == &j2, "second pops in order");
    CHECK(vpool_inbox_pop_ready(&inbox) == &j3, "third pops in order");
    CHECK(vpool_inbox_empty(&inbox), "inbox drains fully");
    vpool_inbox_clear(&inbox);
}

#ifdef _WIN32
static void sleep_ms(unsigned ms) { Sleep(ms); }
#else
#include <unistd.h>
static void sleep_ms(unsigned ms) { usleep((useconds_t)ms * 1000); }
#endif

static void test_pool_roundtrip(void) {
    static const uint8_t seckey[32] = {
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1,
    };
    validation_pool_t *pool = validation_pool_create(2, NULL, NULL);
    const int njobs = 20;
    int got = 0, valid = 0;
    int i;
    CHECK(pool != NULL, "pool creates 2 workers");
    if (!pool) return;
    for (i = 0; i < njobs; i++) {
        event_t *ev = event_alloc();
        validation_job_t *job = (validation_job_t *)calloc(1, sizeof(*job));
        char content[32];
        snprintf(content, sizeof(content), "job %d", i);
        fill_event(ev, G_XONLY, time(NULL), 1, "[]", content);
        if (i % 2 == 0) {
            stamp_valid(ev, seckey);
        } /* odd jobs keep the placeholder id/sig -> invalid */
        job->event = ev;
        job->conn_id = (connection_id_t)(100 + (i % 3));
        job->ws_seq = (uint64_t)i;
        job->max_content_length = 65536;
        job->max_event_tags = 100;
        job->created_at_lower_limit = 0;
        job->created_at_upper_limit = 0;
        CHECK(validation_pool_submit(pool, job), "pool accepts job");
    }
    for (i = 0; i < 5000 && got < njobs; i++) {
        validation_job_t *done = validation_pool_try_pop(pool);
        if (!done) {
            sleep_ms(1);
            continue;
        }
        got++;
        if (done->valid) valid++;
        else CHECK(done->reason[0] != '\0', "invalid job carries a reason");
        CHECK(done->validate_us > 0, "job reports worker timing");
        event_free(done->event);
        free(done);
    }
    CHECK(got == njobs, "pool drains every submitted job");
    CHECK(valid == njobs / 2, "pool verdicts match sync expectations");
    validation_pool_destroy(pool);
    CHECK(validation_pool_create(0, NULL, NULL) == NULL, "poolcreate(0) means sync path");
}

/* --- Fanout collect --- */

static filter_t *make_kinds_filter(int kind) {
    filter_t *f = (filter_t *)calloc(1, sizeof(*f));
    if (!f) return NULL;
    f->kinds = (int *)malloc(sizeof(int));
    if (!f->kinds) {
        free(f);
        return NULL;
    }
    f->kinds[0] = kind;
    f->kinds_count = 1;
    return f;
}

static filter_t *make_authors_filter(const char *author) {
    filter_t *f = (filter_t *)calloc(1, sizeof(*f));
    if (!f) return NULL;
    f->authors = (char **)malloc(sizeof(char *));
    if (!f->authors) {
        free(f);
        return NULL;
    }
    f->authors[0] = strdup(author);
    if (!f->authors[0]) {
        free(f->authors);
        free(f);
        return NULL;
    }
    f->authors_count = 1;
    return f;
}

static void make_test_event(event_t *ev, const char *pubkey, int kind) {
    memset(ev, 0, sizeof(*ev));
    snprintf(ev->id, sizeof(ev->id), "%s",
             "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
    snprintf(ev->pubkey, sizeof(ev->pubkey), "%s", pubkey);
    ev->created_at = 1700000000;
    ev->kind = kind;
    ev->tags_json = strdup("[]");
    ev->tags_json_len = 2;
    ev->content = strdup("hello");
    ev->content_len = 5;
    snprintf(ev->sig, sizeof(ev->sig), "%s", "sig");
}

static bool collect_has(sub_delivery_t *ds, size_t n, connection_id_t conn,
                        const char *sub) {
    size_t i;
    for (i = 0; i < n; i++) {
        if (ds[i].connection_id == conn && strcmp(ds[i].sub_id, sub) == 0) return true;
    }
    return false;
}

static size_t send_count = 0;
static connection_id_t send_conns[16];
static char send_subs[16][64];

static void collect_send(connection_id_t conn, const char *sub, const char *json) {
    (void)json;
    if (send_count < 16 && sub) {
        send_conns[send_count] = conn;
        snprintf(send_subs[send_count], sizeof(send_subs[0]), "%s", sub);
        send_count++;
    }
}

static void test_fanout_collect(void) {
    static struct mg_connection fake_a, fake_b;
    subscription_manager_t *manager;
    event_t ev;
    sub_delivery_t *ds = NULL;
    size_t n = 0;
    bool deliver_ok;

    memset(&fake_a, 0, sizeof(fake_a));
    memset(&fake_b, 0, sizeof(fake_b));
    connection_session_create(9001, &fake_a);
    connection_session_create(9002, &fake_b);

    manager = subscription_manager_create(10, 5, 64);
    CHECK(manager != NULL, "collect manager creates");
    make_test_event(&ev, G_XONLY, 1);

    CHECK(subscription_manager_create_subscription(manager, 9001, "sA", make_kinds_filter(1), 1),
          "collect sub sA kind=1");
    CHECK(subscription_manager_create_subscription(manager, 9002, "sB", make_kinds_filter(2), 1),
          "collect sub sB kind=2");
    CHECK(subscription_manager_create_subscription(manager, 9001, "sC", make_authors_filter(G_XONLY), 1),
          "collect sub sC author");
    CHECK(subscription_manager_create_subscription(manager, 9002, "sD", calloc(1, sizeof(filter_t)), 1),
          "collect sub sD wildcard");

    subscription_manager_match_collect(manager, &ev, &ds, &n);
    CHECK(n == 3, "collect finds kind+author+wildcard");
    CHECK(collect_has(ds, n, 9001, "sA") && collect_has(ds, n, 9001, "sC") &&
          collect_has(ds, n, 9002, "sD"),
          "collect set is exactly sA/sC/sD");
    CHECK(ds[0].frame_json && strstr(ds[0].frame_json, "\"EVENT\"") != NULL,
          "collect frames carry EVENT envelopes");
    subscription_manager_free_deliveries(ds, n);
    ds = NULL;
    n = 0;

    /* Sync deliver with live sessions must produce the same set. */
    send_count = 0;
    subscription_manager_match_and_deliver(manager, &ev, NULL, NULL, collect_send);
    CHECK(send_count == 3, "sync deliver matches collect set");
    deliver_ok = send_count == 3;
    if (deliver_ok) {
        size_t i, matched = 0;
        subscription_manager_match_collect(manager, &ev, &ds, &n);
        for (i = 0; i < send_count; i++) {
            if (collect_has(ds, n, send_conns[i], send_subs[i])) matched++;
        }
        CHECK(matched == send_count, "every delivery has a collect twin");
        subscription_manager_free_deliveries(ds, n);
    }

    /* Replace sA with a kind=2 filter: stale index entries must not linger
     * (regression: replaced subs used to leave dangling index hits). */
    CHECK(subscription_manager_create_subscription(manager, 9001, "sA", make_kinds_filter(2), 1),
          "collect sub sA replaced");
    subscription_manager_match_collect(manager, &ev, &ds, &n);
    CHECK(n == 2 && collect_has(ds, n, 9001, "sC") && collect_has(ds, n, 9002, "sD"),
          "replaced sub drops out of collect");
    subscription_manager_free_deliveries(ds, n);

    /* Close sC; wildcard + nothing-for-kind-1 remain. */
    subscription_manager_close_subscription(manager, 9001, "sC");
    subscription_manager_match_collect(manager, &ev, &ds, &n);
    CHECK(n == 1 && collect_has(ds, n, 9002, "sD"), "closed sub drops out of collect");
    subscription_manager_free_deliveries(ds, n);

    event_release(&ev);
    subscription_manager_destroy(manager);
    connection_session_cleanup_all();
}

static void test_fanout_worker(void) {
    static struct mg_connection fake;
    subscription_manager_t *manager;
    fanout_worker_t *worker;
    event_t ev;
    event_t *copy;
    fanout_done_t *done = NULL;
    int i;
    memset(&fake, 0, sizeof(fake));
    connection_session_create(9001, &fake);
    manager = subscription_manager_create(10, 5, 64);
    make_test_event(&ev, G_XONLY, 1);
    subscription_manager_create_subscription(manager, 9001, "sA", make_kinds_filter(1), 1);

    worker = fanout_worker_create(manager, NULL, NULL);
    CHECK(worker != NULL, "fanout worker creates");
    if (!worker) {
        subscription_manager_destroy(manager);
        event_release(&ev);
        return;
    }
    copy = event_dup(&ev);
    CHECK(copy && fanout_worker_submit(worker, copy), "fanout worker accepts event");
    for (i = 0; i < 5000 && !done; i++) {
        done = fanout_worker_try_pop(worker);
        if (!done) sleep_ms(1);
    }
    CHECK(done != NULL, "fanout worker completes broadcast");
    if (done) {
        CHECK(done->delivery_count == 1 &&
              done->deliveries[0].connection_id == 9001 &&
              strcmp(done->deliveries[0].sub_id, "sA") == 0,
              "fanout completion carries sA delivery");
        fanout_done_free(done);
    }
    fanout_worker_destroy(worker);
    subscription_manager_destroy(manager);
    event_release(&ev);
    connection_session_cleanup_all();
}

/* Hammer collect from threads while the loop side churns subs. Guards the
 * manager lock (would crash/corrupt without it). */
typedef struct {
    subscription_manager_t *manager;
    event_t *event;
    volatile int stop;
    volatile int iters;
} churn_ctx_t;

static void *churn_collect(void *arg) {
    churn_ctx_t *ctx = (churn_ctx_t *)arg;
    while (!ctx->stop) {
        sub_delivery_t *ds = NULL;
        size_t n = 0;
        subscription_manager_match_collect(ctx->manager, ctx->event, &ds, &n);
        subscription_manager_free_deliveries(ds, n);
        ctx->iters++;
    }
    return NULL;
}

static void test_concurrent_collect(void) {
    subscription_manager_t *manager = subscription_manager_create(50, 5, 64);
    event_t ev;
    churn_ctx_t ctx;
    pthread_t threads[4];
    char subname[16];
    int i, t;
    make_test_event(&ev, G_XONLY, 1);
    ctx.manager = manager;
    ctx.event = &ev;
    ctx.stop = 0;
    ctx.iters = 0;
    for (t = 0; t < 4; t++) {
        pthread_create(&threads[t], NULL, churn_collect, &ctx);
    }
    for (i = 0; i < 200; i++) {
        filter_t *f;
        snprintf(subname, sizeof(subname), "churn%d", i % 8);
        f = (i % 2) ? make_kinds_filter(1) : make_authors_filter(G_XONLY);
        subscription_manager_create_subscription(manager, (connection_id_t)(9100 + (i % 4)),
                                                 subname, f, 1);
        if (i % 3 == 0) {
            subscription_manager_close_subscription(manager, (connection_id_t)(9100 + (i % 4)), subname);
        }
    }
    ctx.stop = 1;
    for (t = 0; t < 4; t++) pthread_join(threads[t], NULL);
    CHECK(ctx.iters > 0, "concurrent collect completes iterations");
    CHECK(subscription_manager_count_for_connection(manager, 9100) <= 50,
          "manager consistent after churn");
    event_release(&ev);
    subscription_manager_destroy(manager);
}

static void test_peek(void) {
    CHECK(vpool_peek_is_event("[\"EVENT\",{}]", 12), "peek plain EVENT");
    CHECK(vpool_peek_is_event("  [ \"EVENT\" ,{}]", 16), "peek whitespace EVENT");
    CHECK(vpool_peek_is_event("[\"EVENT\"]", 9), "peek bare EVENT");
    CHECK(!vpool_peek_is_event("[\"REQ\",\"s\",{}]", 15), "peek rejects REQ");
    CHECK(!vpool_peek_is_event("[\"EVENTX\",{}]", 13), "peek rejects EVENTX");
    CHECK(!vpool_peek_is_event("[\"EVEN\",{}]", 12), "peek rejects prefix");
    CHECK(!vpool_peek_is_event("[\"EVENT\"", 8), "peek rejects truncation");
    CHECK(!vpool_peek_is_event("garbage", 7), "peek rejects garbage");
    CHECK(!vpool_peek_is_event("", 0), "peek rejects empty");
    CHECK(!vpool_peek_is_event(NULL, 0), "peek NULL-safe");
    CHECK(!vpool_peek_is_event("[\"EVENT\"x{}]", 12), "peek rejects bad delimiter");
}

static validation_job_t *make_bytes_job(const char *frame, relay_config_t *cfg) {
    validation_job_t *job = (validation_job_t *)calloc(1, sizeof(*job));
    size_t len;
    if (!job) return NULL;
    len = strlen(frame);
    job->msg = (char *)malloc(len);
    if (!job->msg) {
        free(job);
        return NULL;
    }
    memcpy(job->msg, frame, len);
    job->msg_len = len;
    job->config = cfg;
    job->conn_id = 42;
    job->max_content_length = 65536;
    job->max_event_tags = 100;
    job->created_at_lower_limit = 0;
    job->created_at_upper_limit = 0;
    return job;
}

static validation_job_t *pool_drain_one(validation_pool_t *pool) {
    int i;
    for (i = 0; i < 5000; i++) {
        validation_job_t *done = validation_pool_try_pop(pool);
        if (done) return done;
        sleep_ms(1);
    }
    return NULL;
}

static void test_pool_bytes(void) {
    static const uint8_t seckey[32] = {
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1,
    };
    relay_config_t cfg;
    validation_pool_t *pool;
    memset(&cfg, 0, sizeof(cfg));
    cfg.max_ws_message_length = 5 * 1024 * 1024;
    cfg.max_subscription_id_length = 100;
    cfg.max_filters_per_subscription = 10;

    pool = validation_pool_create(2, NULL, NULL);
    CHECK(pool != NULL, "bytes pool creates");
    if (!pool) return;

    /* Valid signed EVENT bytes: parsed + validated on the worker. */
    {
        event_t ev;
        char *frame;
        validation_job_t *job, *done;
        fill_event(&ev, G_XONLY, time(NULL), 1, "[]", "hello");
        stamp_valid(&ev, seckey);
        frame = event_to_frame(&ev);
        job = make_bytes_job(frame, &cfg);
        free(frame);
        CHECK(job && validation_pool_submit(pool, job), "bytes job submits");
        done = pool_drain_one(pool);
        CHECK(done && !done->parse_error && done->parsed_ok && !done->maybe_dup && done->valid,
              "bytes job parses and validates");
        if (done) {
            CHECK(done->parse_us > 0 && done->validate_us >= done->parse_us,
                  "bytes job reports parse+validate spans");
            CHECK(strcmp(done->event->id, ev.id) == 0, "bytes job event matches");
            free(done->msg);
            event_free(done->event);
            free(done);
        }
        event_release(&ev);
    }
    /* Tampered content: parses, fails validation. */
    {
        event_t ev;
        char *frame;
        validation_job_t *job, *done;
        fill_event(&ev, G_XONLY, time(NULL), 1, "[]", "hello");
        stamp_valid(&ev, seckey);
        ev.content[0] = 'X';
        frame = event_to_frame(&ev);
        job = make_bytes_job(frame, &cfg);
        free(frame);
        validation_pool_submit(pool, job);
        done = pool_drain_one(pool);
        CHECK(done && !done->parse_error && done->parsed_ok && !done->valid,
              "tampered bytes fail validation, not parse");
        if (done) {
            free(done->msg);
            event_free(done->event);
            free(done);
        }
        event_release(&ev);
    }
    /* Garbage bytes: parse error with reason. */
    {
        validation_job_t *job = make_bytes_job("[\"EV", &cfg);
        validation_job_t *done;
        validation_pool_submit(pool, job);
        done = pool_drain_one(pool);
        CHECK(done && done->parse_error && done->reason[0],
              "garbage bytes report parse error");
        if (done) {
            free(done->msg);
            event_free(done->event);
            free(done);
        }
    }
    /* Non-EVENT frame: parse_error (peek misroute paranoia). */
    {
        validation_job_t *job = make_bytes_job("[\"REQ\",\"s\",{}]", &cfg);
        validation_job_t *done;
        validation_pool_submit(pool, job);
        done = pool_drain_one(pool);
        CHECK(done && done->parse_error, "non-EVENT bytes report parse error");
        if (done) {
            free(done->msg);
            event_free(done->event);
            free(done);
        }
    }
    validation_pool_destroy(pool);
}

static bool test_probe(void *ctx, const char *id) {
    return event_cache_bloom_probe((event_cache_t *)ctx, id);
}

static void test_pool_maybe_dup(void) {    static const uint8_t seckey[32] = {
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1,
    };
    relay_config_t cfg;
    event_cache_config_t ccfg;
    event_cache_t *cache;
    validation_pool_t *pool;
    memset(&cfg, 0, sizeof(cfg));
    cfg.max_ws_message_length = 5 * 1024 * 1024;
    cfg.max_subscription_id_length = 100;
    cfg.max_filters_per_subscription = 10;
    memset(&ccfg, 0, sizeof(ccfg));
    ccfg.capacity = 64;
    cache = event_cache_create(&ccfg);
    pool = validation_pool_create(2, NULL, NULL);
    CHECK(cache && pool, "maybe_dup fixtures create");
    if (!cache || !pool) {
        event_cache_destroy(cache);
        validation_pool_destroy(pool);
        return;
    }
    /* Seed the cache with a valid event (append = accepted path). */
    {
        event_t ev;
        fill_event(&ev, G_XONLY, time(NULL), 1, "[]", "seed");
        stamp_valid(&ev, seckey);
        CHECK(event_cache_append(cache, &ev) != 0, "maybe_dup seed appends");
        /* Resend the same bytes: bloom hit, validation skipped. */
        {
            char *frame = event_to_frame(&ev);
            validation_job_t *job = make_bytes_job(frame, &cfg);
            validation_job_t *done;
            free(frame);
            job->bloom_probe = test_probe;
            job->bloom_ctx = cache;
            validation_pool_submit(pool, job);
            done = pool_drain_one(pool);
            CHECK(done && !done->parse_error && done->parsed_ok && done->maybe_dup && !done->valid,
                  "known ID returns unvalidated maybe_dup");
            if (done) {
                free(done->msg);
                event_free(done->event);
                free(done);
            }
        }
        /* Unknown ID: bloom miss, full validation. */
        {
            event_t ev2;
            char *frame;
            validation_job_t *job, *done;
            fill_event(&ev2, G_XONLY, time(NULL), 1, "[]", "fresh");
            stamp_valid(&ev2, seckey);
            frame = event_to_frame(&ev2);
            job = make_bytes_job(frame, &cfg);
            free(frame);
            job->bloom_probe = test_probe;
            job->bloom_ctx = cache;
            validation_pool_submit(pool, job);
            done = pool_drain_one(pool);
            CHECK(done && !done->maybe_dup && done->valid,
                  "unknown ID validates fully");
            if (done) {
                free(done->msg);
                event_free(done->event);
                free(done);
            }
            event_release(&ev2);
        }
        event_release(&ev);
    }
    event_cache_destroy(cache);
    validation_pool_destroy(pool);
}

static void test_writer_thread(void) {
    static storage_context_t storage;
    event_cache_config_t ccfg;
    event_cache_t *cache = NULL;
    writer_t *writer = NULL;
    const char *dbpath = "./test_writer_unit.sqlite";
    remove(dbpath);
    memset(&ccfg, 0, sizeof(ccfg));
    ccfg.capacity = 64;
    ccfg.flush_batch = 500;

    storage_context_init_sqlite3(&storage);
    CHECK(storage.init && storage.init(dbpath), "writer storage init");
    cache = event_cache_create(&ccfg);
    CHECK(cache != NULL, "writer cache creates");
    writer = writer_create(&storage, NULL, NULL, NULL, NULL);
    CHECK(writer != NULL, "writer creates");
    if (!cache || !writer || !storage.init) goto cleanup;

    /* Append 10 events, flush via the writer, apply the completion. */
    {
        int i;
        for (i = 0; i < 10; i++) {
            event_t ev;
            make_indexed_event(&ev, (unsigned)(5000 + i));
            CHECK(event_cache_append(cache, &ev) == (uint64_t)(i + 1), "writer appends");
            event_release(&ev);
        }
        CHECK(event_cache_pending_count(cache) == 10, "writer pending counts");
        {
            event_cache_batch_t batch = {0};
            writer_done_t *done = NULL;
            int spins;
            CHECK(event_cache_snapshot_batch(cache, 500, &batch), "writer snapshot");
            CHECK(batch.count == 10, "writer snapshot covers all pending");
            CHECK(writer_submit(writer, &batch), "writer submits");
            for (spins = 0; spins < 5000 && !done; spins++) {
                done = writer_try_pop(writer);
                if (!done) sleep_ms(1);
            }
            CHECK(done && done->committed && done->flushed == 10, "writer commits batch");
            if (done) {
                event_cache_apply_flushed(cache, done->flushed, done->frontier);
                writer_done_free(done);
            }
            event_cache_batch_free(&batch);
        }
        CHECK(event_cache_persisted_seq(cache) == 10, "writer mirror advances");
        CHECK(event_cache_pending_count(cache) == 0, "writer pending drains");
    }
    /* Rows are visible on the read connection (cross-thread check). */
    {
        size_t count = 0;
        storage_event_scope_t scope;
        memset(&scope, 0, sizeof(scope));
        scope.limit = 100;
        CHECK(storage.count_events(&scope, &count) && count == 10,
              "writer rows visible to readers");
    }
    /* Second batch chains cleanly; duplicates collapse via constraint. */
    {
        event_t ev;
        event_cache_batch_t batch = {0};
        writer_done_t *done = NULL;
        int spins;
        make_indexed_event(&ev, 5000); /* republish of a flushed ID */
        CHECK(event_cache_append(cache, &ev) != 0, "writer republish appends");
        event_release(&ev);
        CHECK(event_cache_snapshot_batch(cache, 500, &batch), "writer snapshot 2");
        CHECK(writer_submit(writer, &batch), "writer submits 2");
        for (spins = 0; spins < 5000 && !done; spins++) {
            done = writer_try_pop(writer);
            if (!done) sleep_ms(1);
        }
        CHECK(done && done->committed && done->flushed == 1, "writer absorbs duplicate via constraint");
        if (done) {
            event_cache_apply_flushed(cache, done->flushed, done->frontier);
            writer_done_free(done);
        }
        event_cache_batch_free(&batch);
        CHECK(event_cache_persisted_seq(cache) == 11, "writer mirror advances past duplicate");
    }
cleanup:
    /* Single cleanup path: reached from every exit branch; removes the
     * DB file and its sidecars on success and on failure. */
    writer_destroy(writer);
    event_cache_destroy(cache);
    if (storage.deinit) storage.deinit();
    remove(dbpath);
    remove("./test_writer_unit.sqlite-shm");
    remove("./test_writer_unit.sqlite-wal");
    remove("./test_writer_unit.sqlite-journal");
}

int main(void) {
#if !HEAPCHECK_AVAILABLE
    printf("SKIP: heap sensor unavailable: %s\n", HEAPCHECK_SKIP_REASON);
    return HEAPCHECK_SKIP_EXIT_CODE;
#endif
    sign_ctx = secp256k1_context_create(SECP256K1_CONTEXT_SIGN);
    if (!sign_ctx) {
        printf("FAIL: sign context create\n");
        return 1;
    }
    if (!crypto_init()) {
        printf("FAIL: crypto_init\n");
        return 1;
    }
    test_event_dup();
    test_validate_crypto();
#if HEAPCHECK_AVAILABLE
    test_characterise_protocol_message_free();
    test_protocol_message_free_preserves_owned_state();
#endif
    test_duplicate_screen();
    test_append_owned();
    test_inbox_order();
    test_pool_roundtrip();
    test_fanout_collect();
    test_fanout_worker();
    test_concurrent_collect();
    test_peek();
    test_pool_bytes();
    test_pool_maybe_dup();
    test_writer_thread();
    crypto_deinit();
    secp256k1_context_destroy(sign_ctx);
    printf("runtime: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail != 0;
}
