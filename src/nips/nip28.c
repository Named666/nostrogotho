/* ============================================================================
 * NIP-28: Public Chat Channels — kinds 40 (channel create), 41 (channel
 * metadata), 42 (channel message), 43 (hide message), 44 (mute user).
 *
 * Single-file NIP: kind claims + capability table + self-registration.
 * Compiling this file enables the NIP; deleting it removes it. No header,
 * no registration list, no build edits (spec:
 * specs/nip28-public-chats/spec.md, New module steady state).
 *
 * All five kinds are REGULAR kinds (< 20000): the NIP-16 replaceability and
 * NIP-33 addressable machinery does not apply and relay_kind_needs_sync is
 * untouched, so accepted events flow through the relay's default write-behind
 * append path. process_event is therefore VOTE-ONLY — it must never touch
 * storage itself, or events end up "validated, OK'd, broadcast — and silently
 * invisible".
 *
 * Validation policies (one rule per kind):
 *   channel create (kind 40): content must parse as exactly one JSON
 *        object — empty content, non-object JSON, trailing garbage, and
 *        concatenated objects are rejected on publish with the exact
 *        negative message and the full reject vector. A create whose
 *        content parses is not answered in its island: it falls through
 *        to the fallback vote, which fills the accept vector. The
 *        content rule is evaluated with mongoose's JSON parser, the
 *        same parser json_util.c's event/filter path uses.
 *   channel metadata (kind 41): the event must point at a channel through
 *        at least one e tag with a non-empty value; a missing e tag, a
 *        name-only ["e"] tag, and an empty ["e", ""] value all count as
 *        absent and are rejected on publish. A kind 41 that carries a
 *        value is not answered in its island either: it falls through to
 *        the fallback vote, which fills the accept vector. Marker names
 *        and relay URLs are not validated.
 *   channel message (kind 42): must also point at its channel — at least
 *        one e tag with a non-empty value; a missing, name-only, or
 *        empty-valued e tag is rejected on publish with the exact
 *        negative message. A message that does carry a value is not
 *        answered in its island: it falls through to the fallback vote,
 *        which fills the accept vector. Presence is marker-agnostic:
 *        marker names and relay URLs are not validated.
 *   hide message (kind 43): must point at the message it hides — at
 *        least one e tag with a non-empty value; a missing, name-only,
 *        or empty-valued e tag is rejected on publish with the exact
 *        negative message. Only tag shape is validated: the relay
 *        cannot know whether the referenced id is a kind-42 event, so a
 *        hide that carries a value falls through to the fallback vote
 *        instead of answering inside its island.
 *   mute user (kind 44): must point at the user it mutes — at least
 *        one p tag with a non-empty value; a missing, name-only, or
 *        empty-valued p tag is rejected on publish with the exact
 *        negative message. A mute that does carry a value exits its
 *        island without a vote and falls through to the fallback accept
 *        vote below.
 * ============================================================================ */

#include "nip_capability.h"
#include "protocol/event_tags.h" /* event_tag_get_all, event_tag_free_all */
#include <mongoose.h>
#include <limits.h>
#include <stdio.h>

/* ============================================================================
 * Kind-40 content rule (spec, decision matrix + In scope): `content` must
 * parse as exactly one JSON object.
 * ============================================================================ */

/* True when buf[off..len) is whitespace only — the legal tail after one
 * complete JSON token (RFC 8259 allows surrounding whitespace around the
 * single value, eg. " {} "). */
static bool json_tail_is_blank(const char *buf, size_t off, size_t len) {
    size_t i;
    for (i = off; i < len; i++) {
        if (buf[i] != ' ' && buf[i] != '\t' && buf[i] != '\n' && buf[i] != '\r')
            return false;
    }
    return true;
}

/* Kind-40 content predicate: true iff content is exactly one JSON object.
 *
 * mongoose's mg_json_get() with the "$" root path returns the byte offset
 * and full extent of the first JSON token and MG_JSON_* errors on anything
 * it cannot scan — so a trailing-garbage "{} extra", two concatenated
 * objects, or an amputated "{x}" never yields a full-extent '{'-token and
 * fails here; a full-extent token that is also not '{' (42, []) fails the
 * object check. Empty content is a reject ("empty content is a reject",
 * spec's kind-40 row). Whitespace around the single object is legal. */
static bool nip28_kind40_content_is_object(const char *content, size_t content_len) {
    struct mg_str text;
    size_t token_end;
    int toklen = 0;
    int obj;

    if (content == NULL || content_len == 0) return false;
    /* Defensive bound: mongoose casts the scanned length to int internally,
     * so content past INT_MAX could wrap its scanner arithmetic to negative.
     * The wire path caps listener content_len at 65536 today; this closes
     * the gap before the S-3 reject treats the content as invalid. */
    if (content_len > (size_t)INT_MAX) return false;
    text = mg_str_n(content, content_len);
    obj = mg_json_get(text, "$", &toklen);
    if (obj < 0 || toklen <= 0 || (size_t)obj >= text.len ||
        (size_t)toklen > text.len - (size_t)obj)
        return false;
    if (text.buf[obj] != '{') return false;
    token_end = (size_t)obj + (size_t)toklen;
    return json_tail_is_blank(text.buf, token_end, text.len);
}

/* ============================================================================
 * Tag-value presence: true when at least one tag named `name` carries a
 * value — that is, its first value (tag[1]) exists and is a non-empty
 * string. Presence is marker-agnostic: marker names, relay URLs, and
 * further values are not inspected.
 *
 * Defined shapes that must not crash:
 *   - a name-only tag such as ["e"] has no value element, so the tag API
 *     yields no values array for it at all — it counts as absent and no
 *     values array is ever dereferenced;
 *   - a tag with an empty value such as ["e", ""] yields values[0] == ""
 *     and counts as absent too. Both take the same path as a missing tag.
 * ============================================================================ */
static bool nip28_has_tag_value(const event_t *event, const char *name) {
    size_t count = 0;
    char ***all;
    bool present = false;
    size_t i;

    /* out_count is left untouched by event_tag_get_all when the event
     * carries no tags JSON at all, so `count` starts at zero here. */
    if (!event) return false;
    all = event_tag_get_all(event, name, &count);
    for (i = 0; i < count; i++) {
        if (all[i] != NULL && all[i][0] != NULL && all[i][0][0] != '\0') {
            present = true;
            break;
        }
    }
    if (all != NULL)
        event_tag_free_all(all, count);
    return present;
}

/* ============================================================================
 * Vote answers: every kind island ends in one of two vectors over the same
 * four result fields, so each answer gets its own name.
 * ============================================================================ */

/* Fill the result with the accept vector (store, broadcast, empty response
 * message). */
static void nip28_accept(nip01_process_result_t *r) {
    r->accepted = true;
    r->should_store = true;
    r->should_broadcast = true;
    r->response_msg[0] = '\0';
}

/* Fill the result with the reject vector (nothing stored, nothing
 * broadcast, event refused) and copy msg into the response message
 * verbatim — the wire OK frame carries it unchanged
 * (protocol_serialize_ok adds no prefix). */
static void nip28_reject(nip01_process_result_t *r, const char *msg) {
    r->accepted = false;
    r->should_store = false;
    r->should_broadcast = false;
    snprintf(r->response_msg, sizeof(r->response_msg), "%s", msg);
}

/* Tag-presence rules shared by the four tag-pointing kinds. Channel
 * metadata (kind 41), channel message (kind 42), and hide message
 * (kind 43) point at their referent through an e tag; mute user
 * (kind 44) points at the muted user through a p tag. The rules differ
 * only in the kind number, the tag name, and the reject message, so
 * they are one table that nip28_process_event walks with one loop.
 * Which tag shapes count as a value (and which count as absent) is
 * defined by nip28_has_tag_value above. The table rows are ordered
 * kinds 41, 42, 43, 44 — the same order a publish walks them.
 * ============================================================================ */
static const struct {
    int kind;
    const char *tag;         /* tag name the kind points through */
    const char *reject_msg;  /* exact publish-reject message for that kind */
} nip28_tag_rules[] = {
    {41, "e", "error: NIP-28 kind 41 requires an e tag identifying the channel"},
    {42, "e", "error: NIP-28 kind 42 requires an e tag identifying the channel"},
    {43, "e", "error: NIP-28 kind 43 requires an e tag with the hidden message id"},
    {44, "p", "error: NIP-28 kind 44 requires a p tag with the muted user pubkey"},
};

/* ============================================================================
 * Capability hooks
 * ============================================================================ */

/* Kind handler: claim exactly the NIP-28 reserved kinds. */
static bool nip28_handles_kind(int kind, void *ctx) {
    (void)ctx;
    return kind == 40 || kind == 41 || kind == 42 || kind == 43 || kind == 44;
}

static nip01_process_result_t nip28_process_event(connection_id_t id, const event_t *event,
                                                  storage_context_t *storage,
                                                  const char *relay_url, void *ctx) {
    nip01_process_result_t r = {0};
    size_t i;
    (void)id; (void)storage; (void)relay_url; (void)ctx;

    /* Refuse a call that carries no event before the first dereference.
     * `storage` is deliberately left unchecked — the vote-only rule never
     * dereferences it, and the composition tests process with NULL
     * storage. */
    if (!event) {
        nip28_reject(&r, "error: invalid event");
        return r;
    }

    /* Channel create (kind 40): content must be exactly one JSON object —
     * empty content, non-object JSON, trailing garbage after the object,
     * and two concatenated objects are rejected on publish: nothing
     * stored, nothing broadcast, and the OK frame carries the exact
     * negative message verbatim (protocol_serialize_ok adds no prefix).
     * A create whose content parses is not answered here — like the
     * passing shape of every kind, it falls through to the fallback
     * accept vote below. Kinds 41-44 never enter this branch. */
    if (event->kind == 40) {
        if (!nip28_kind40_content_is_object(event->content, event->content_len)) {
            nip28_reject(&r, "error: NIP-28 kind 40 content must be a JSON object");
            return r;
        }
    }

    /* Tag-presence walk (kinds 41-44): the event must point at its
     * referent through at least one tag with a non-empty value — the
     * channel e tag for metadata, message, and hide; the muted user's
     * p tag for mute. A missing tag, a name-only tag, and an empty
     * value all count as absent: nothing stored, nothing broadcast,
     * and the OK frame carries the exact negative message verbatim
     * (protocol_serialize_ok adds no prefix). A publish whose tag does
     * carry a value passes unvoted and falls through to the fallback
     * accept vote below. Referents are never looked up — only tag
     * value presence is checked, so marker names, relay URLs, and
     * secondary tag categories are not validated either. */
    for (i = 0; i < sizeof(nip28_tag_rules) / sizeof(nip28_tag_rules[0]); i++) {
        if (event->kind == nip28_tag_rules[i].kind &&
            !nip28_has_tag_value(event, nip28_tag_rules[i].tag)) {
            nip28_reject(&r, nip28_tag_rules[i].reject_msg);
            return r;
        }
    }

    /* Fallback accept vote: the passing shape of every kind whose island
     * rule held — kinds 40-44. Accept and let the default store/broadcast
     * path do its work. */
    nip28_accept(&r);
    return r;
}

/* ============================================================================
 * Capability descriptors — exactly one entry (nip01.c:31-44 pattern): the
 * hooks need no per-NIP state, so .ctx is NULL. No publication/delivery/
 * query/lifecycle/timer/metadata capabilities are populated.
 * ============================================================================ */

static nip_capability_t nip28_caps[] = {
    {
        .name = "nip28-kind-handler",   /* "nip" 28 "-" ... -> NIP-11 lists 28 */
        .type = NIP_CAP_KIND_HANDLER,
        .ctx = NULL,
        .caps.kind_handler = {
            .handles_kind = nip28_handles_kind,
            .process_event = nip28_process_event,
        },
        .next = NULL,
    },
};

/* The ONLY registration call a NIP needs (nip_template.c). */
NIP_REGISTER(nip28, nip28_caps)
