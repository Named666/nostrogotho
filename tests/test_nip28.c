/* NIP-28 channel-kind dispatch and relay validation policy.
 * Reference: thirdparty/nips/28.md, kinds 40-44.
 *
 * NIP-28 defines client-side metadata, threading and moderation conventions;
 * it imposes no additional requirements on relays. JSON-object and tag-value
 * rejections below are this relay's policy, not universal NIP requirements.
 * These unsigned fixtures exercise the real registered handler. The JS suite
 * covers signed events, persistence and live delivery. A successful vote here
 * requests storage/broadcast; it does not prove either operation occurred.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nip_capability.h"

static int g_pass;
static int g_fail;
#define CHECK(cond, label) do { \
    if (cond) { g_pass++; printf("PASS: %s\n", label); } \
    else { g_fail++; printf("FAIL: %s\n", label); } \
} while (0)

#define CHANNEL_ID "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc"
#define MESSAGE_ID "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd"
#define USER_KEY "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee"
#define ROOT_TAG "[\"e\",\"" CHANNEL_ID "\",\"wss://relay.example\",\"root\"]"

typedef struct {
    const char *name;
    int kind;
    const char *content;
    const char *tags;
    bool accepted;
} case_t;

static void check_case(nip_registry_t *reg, const case_t *test) {
    event_t ev = {0};
    nip_kind_composition_result_t result;
    ev.kind = test->kind;
    ev.content = strdup(test->content);
    ev.tags_json = strdup(test->tags);
    if (!ev.content || !ev.tags_json) {
        CHECK(false, "fixture allocation");
        free(ev.content);
        free(ev.tags_json);
        return;
    }
    ev.content_len = strlen(ev.content);
    ev.tags_json_len = strlen(ev.tags_json);

    /* No storage: the handler must leave persistence to the normal pipeline.
     * In particular, hide/mute votes must not look up or remove referents. */
    result = nip_composition_process_kind(reg, 1, &ev, NULL, "wss://relay.example");
    bool verdict_ok = result.any_handler_matched &&
        result.result.accepted == test->accepted &&
        result.result.should_store == test->accepted &&
        result.result.should_broadcast == test->accepted;
    bool reason_ok = test->accepted ||
        strncmp(result.result.response_msg, "error:", 6) == 0;
    CHECK(verdict_ok && reason_ok, test->name);
    if (!verdict_ok || !reason_ok) {
        printf("  kind=%d matched=%d accepted=%d store=%d broadcast=%d reason=%s\n",
               test->kind, result.any_handler_matched, result.result.accepted,
               result.result.should_store, result.result.should_broadcast,
               result.result.response_msg);
    }
    free(ev.content);
    free(ev.tags_json);
}

int main(void) {
    static const case_t cases[] = {
        {"kind 40: channel metadata", 40, "{\"name\":\"Demo\",\"about\":\"Chat\",\"relays\":[]}", "[]", true},
        {"kind 40: JSON whitespace", 40, "\t {\"name\":\"Demo\"} \r\n", "[]", true},
        {"policy kind 40: empty content rejected", 40, "", "[]", false},
        {"policy kind 40: plain text rejected", 40, "not json", "[]", false},
        {"policy kind 40: scalar rejected", 40, "42", "[]", false},
        {"policy kind 40: array rejected", 40, "[]", "[]", false},
        {"policy kind 40: malformed object rejected", 40, "{x}", "[]", false},
        {"policy kind 40: trailing text rejected", 40, "{} extra", "[]", false},
        {"policy kind 40: multiple objects rejected", 40, "{},{}", "[]", false},
        {"kind 41: channel reference and category", 41, "{\"name\":\"Renamed\"}", "[" ROOT_TAG ",[\"t\",\"chat\"]]", true},
        {"policy kind 41: missing reference rejected", 41, "{}", "[]", false},
        {"policy kind 41: unrelated tag rejected", 41, "{}", "[[\"t\",\"chat\"]]", false},
        {"policy kind 41: name-only tag rejected safely", 41, "{}", "[[\"e\"]]", false},
        {"policy kind 41: empty value rejected", 41, "{}", "[[\"e\",\"\"]]", false},
        {"kind 42: root message", 42, "hello", "[" ROOT_TAG "]", true},
        {"kind 42: reply with root and participant", 42, "reply", "[" ROOT_TAG ",[\"e\",\"" MESSAGE_ID "\",\"wss://relay.example\",\"reply\"],[\"p\",\"" USER_KEY "\"]]", true},
        {"policy kind 42: missing reference rejected", 42, "hello", "[]", false},
        {"policy kind 42: unrelated tag rejected", 42, "hello", "[[\"p\",\"" USER_KEY "\"]]", false},
        {"policy kind 42: name-only tag rejected safely", 42, "hello", "[[\"e\"]]", false},
        {"policy kind 42: empty value rejected", 42, "hello", "[[\"e\",\"\"]]", false},
        {"kind 43: hide request without referent lookup", 43, "{\"reason\":\"off topic\"}", "[[\"e\",\"" MESSAGE_ID "\"]]", true},
        {"policy kind 43: missing reference rejected", 43, "", "[]", false},
        {"policy kind 43: name-only tag rejected safely", 43, "", "[[\"e\"]]", false},
        {"policy kind 43: empty value rejected", 43, "", "[[\"e\",\"\"]]", false},
        {"kind 44: mute request", 44, "{\"reason\":\"spam\"}", "[[\"p\",\"" USER_KEY "\"]]", true},
        {"policy kind 44: missing user rejected", 44, "", "[]", false},
        {"policy kind 44: channel tag does not name a user", 44, "", "[" ROOT_TAG "]", false},
        {"policy kind 44: name-only tag rejected safely", 44, "", "[[\"p\"]]", false},
        {"policy kind 44: empty value rejected", 44, "", "[[\"p\",\"\"]]", false},
    };
    static const int foreign_kinds[] = {0, 1, 5, 7, 39, 45, 62, 1301, 20001, 22242, 30000};
    nip_registry_t *reg = nip_registry_create();
    CHECK(reg != NULL, "registry creates");
    if (!reg) return 1;
    nip_registry_register_providers(reg);
    nip_capability_t *handler = nip_registry_get_by_type(reg, NIP_CAP_KIND_HANDLER);
    CHECK(handler && handler->caps.kind_handler.handles_kind &&
          handler->caps.kind_handler.process_event, "channel handler registered");
    if (!handler || !handler->caps.kind_handler.handles_kind ||
        !handler->caps.kind_handler.process_event) {
        nip_registry_destroy(reg);
        return 1;
    }
    for (int kind = 40; kind <= 44; kind++) {
        char label[64];
        snprintf(label, sizeof(label), "handler claims channel kind %d", kind);
        CHECK(handler->caps.kind_handler.handles_kind(kind, handler->ctx), label);
    }
    for (size_t i = 0; i < sizeof(foreign_kinds) / sizeof(foreign_kinds[0]); i++) {
        event_t ev = {0};
        char label[64];
        ev.kind = foreign_kinds[i];
        nip_kind_composition_result_t result =
            nip_composition_process_kind(reg, 1, &ev, NULL, "wss://relay.example");
        snprintf(label, sizeof(label), "handler leaves foreign kind %d alone", ev.kind);
        CHECK(!handler->caps.kind_handler.handles_kind(ev.kind, handler->ctx) &&
              !result.any_handler_matched, label);
    }
    nip01_process_result_t guard = handler->caps.kind_handler.process_event(
        1, NULL, NULL, "wss://relay.example", handler->ctx);
    CHECK(!guard.accepted && !guard.should_store && !guard.should_broadcast,
          "internal API: NULL event rejected safely");
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
        check_case(reg, &cases[i]);
    nip_registry_destroy(reg);
    printf("nip28: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
