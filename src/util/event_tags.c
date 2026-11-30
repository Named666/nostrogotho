#include <strings.h>
#include "json_lite.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "event_tags.h"

/* The tag slice yielded by jl_next is itself a complete JSON array
 * (e.g. ["d","<identifier>"]), so element extraction is a plain $[index]
 * lookup on it. */
char *tag_element(jstr_t tag, size_t index) {
    char path[16];
    snprintf(path, sizeof(path), "$[%llu]", (unsigned long long) index);
    return jl_get_str(tag, path);
}

/* First two element tokens of a tag array, without allocating. */
static bool tag_name_value(jstr_t tag, jstr_t *name, jstr_t *value) {
    jstr_t k; size_t o = 0;
    name->buf = value->buf = NULL; name->len = value->len = 0;
    if ((o = jl_next(tag, o, &k, name)) == 0) return false;
    if ((o = jl_next(tag, o, &k, value)) == 0) value->buf = NULL;
    return true;
}

bool tag_named(jstr_t tag, const char *name, jstr_t *value) {
    jstr_t n;
    return tag_name_value(tag, &n, value) && jl_tok_eq(n, name);
}

bool event_has_tag(const event_t *event, const char *name, const char *value) {
    jstr_t key, tag, tags = jl_str(event->tags_json); size_t offset = 0;
    while ((offset = jl_next(tags, offset, &key, &tag)) != 0) {
        jstr_t n, v;
        if (!tag_name_value(tag, &n, &v) || !jl_tok_eq(n, name)) continue;
        if (!value || (v.buf && jl_tok_eq(v, value))) return true;
    }
    return false;
}

bool event_has_relay_tag(const event_t *event, const char *relay) {
    jstr_t key, tag, tags = jl_str(event->tags_json); size_t offset = 0, relay_length = strlen(relay);
    while (relay_length && relay[relay_length - 1] == '/') relay_length--;
    while ((offset = jl_next(tags, offset, &key, &tag)) != 0) {
        jstr_t n, v;
        if (!tag_name_value(tag, &n, &v) || !v.buf || !jl_tok_eq(n, "relay")) continue;
        char sb[1024];
        char *b = v.len <= sizeof(sb) ? sb : (char *) malloc(v.len);
        if (!b) continue;
        size_t vl;
        bool found = false;
        if (jl_unescape(v, b, &vl)) {
            while (vl && b[vl - 1] == '/') vl--;
            if (relay_length) found = vl == relay_length && strncasecmp(b, relay, relay_length) == 0;
            else found = (vl > 5 && strncasecmp(b, "ws://", 5) == 0) || (vl > 6 && strncasecmp(b, "wss://", 6) == 0);
        }
        if (b != sb) free(b);
        if (found) return true;
    }
    return false;
}

char *event_tag_value(const event_t *event, const char *name) {
    jstr_t key, tag, v, tags = jl_str(event->tags_json ? event->tags_json : "[]");
    size_t offset = 0;
    while ((offset = jl_next(tags, offset, &key, &tag)) != 0)
        if (tag_named(tag, name, &v)) return jl_unquote(v);
    return NULL;
}

static bool parse_expiration(const char *s, size_t n, time_t *out) {
    if (n == 0 || n > 18) return false;
    long long v = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') return false;
        v = v * 10 + (s[i] - '0');
    }
    *out = (time_t) v;
    return true;
}

bool event_expiration(const event_t *event, time_t *at) {
    if (!event || !event->tags_json) return false;
    /* Runs per delivered event: without a backslash the name can only be
     * the literal "expiration", so its absence ends the search (an escaped
     * name such as "\u0065xpiration" has a backslash and gets the walk). */
    size_t tl = event->tags_json_len && event->tags_json[event->tags_json_len] == '\0'
              ? event->tags_json_len : strlen(event->tags_json);
    if (!memchr(event->tags_json, '\\', tl) && !strstr(event->tags_json, "\"expiration\"")) return false;
    jstr_t key, tag, value, tags = jl_str(event->tags_json);
    size_t offset = 0;
    bool any = false;
    /* Runs per delivery candidate and per insert: no allocation (a valid
     * value is at most 18 digits; a longer token is not one). */
    while ((offset = jl_next(tags, offset, &key, &tag)) != 0) {
        if (!tag_named(tag, "expiration", &value) || !value.buf || value.buf[0] != '"') continue;
        char small[40];
        size_t len = 0;
        time_t t;
        if (value.len > sizeof(small) || !jl_unescape(value, small, &len) || !parse_expiration(small, len, &t)) continue;
        if (!any || t < *at) *at = t;
        any = true;
    }
    return any;
}
