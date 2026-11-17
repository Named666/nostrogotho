/* ============================================================================
 * CONFIG_FILE.C - config.json loader / defaults writer
 *
 * Targeted key scanner for the known schema (see CONFIG_PLAN.md), NOT a
 * general JSON parser: every value key is looked up by name, so key order
 * and whitespace don't matter. Nesting (limits.*, hot_reload.*, nip42.*)
 * is handled by scoping the two ambiguous "enabled" keys to their parent
 * object's brace span; all other keys are unique file-wide.
 *
 * Absent keys keep compiled defaults. Wrong-type values are hard errors
 * naming the field. Unknown keys are reported by relay_config_warn_unknown
 * (kept separate from load: the loader runs before log verbosity is known,
 * so warnings emitted there would be swallowed — main() calls warn after
 * log_set_verbosity()).
 * ============================================================================ */

#include "relay/config.h"
#include "log.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <sys/stat.h>

/* ---- file helpers ------------------------------------------------------ */

static bool file_exists(const char *path) {
    struct stat st;
    return path && stat(path, &st) == 0;
}

static char *read_entire_file(const char *path, size_t *out_len) {
    FILE *f;
    long size;
    char *buf;
    size_t got;
    if (!path || !out_len) return NULL;
    f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    size = ftell(f);
    if (size < 0 || size > (long)(8 * 1024 * 1024)) {
        fclose(f);
        return NULL; /* empty or absurdly large: refuse */
    }
    rewind(f);
    buf = (char *)malloc((size_t)size + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    got = fread(buf, 1, (size_t)size, f);
    fclose(f);
    if (got != (size_t)size) {
        free(buf);
        return NULL;
    }
    buf[size] = '\0';
    *out_len = (size_t)size;
    return buf;
}

/* ---- scanner ----------------------------------------------------------- */

static void skip_ws(const char **p, const char *end) {
    while (*p < end && (**p == ' ' || **p == '\t' || **p == '\n' ||
                        **p == '\r')) {
        (*p)++;
    }
}

/* Find `"key"` followed by optional ws and ':'.
 * Returns pointer just past ':' or NULL. */
static const char *find_key(const char *begin, const char *end,
                            const char *key) {
    size_t keylen = strlen(key);
    const char *p = begin;
    while (p < end) {
        if (*p != '"') {
            p++;
            continue;
        }
        p++; /* past opening quote */
        if ((size_t)(end - p) >= keylen + 1 && memcmp(p, key, keylen) == 0 &&
            p[keylen] == '"') {
            const char *q = p + keylen + 1;
            skip_ws(&q, end);
            if (q < end && *q == ':') return q + 1;
        }
    }
    return NULL;
}

/* Find `"key"` whose value is an object; return its inner span
 * [*inner_begin, *inner_end) (between the braces). */
static bool find_object_span(const char *begin, const char *end,
                             const char *key, const char **inner_begin,
                             const char **inner_end) {
    const char *p = find_key(begin, end, key);
    int depth;
    if (!p) return false;
    skip_ws(&p, end);
    if (p >= end || *p != '{') return false;
    p++;
    *inner_begin = p;
    depth = 1;
    while (p < end && depth > 0) {
        if (*p == '"') {
            /* Skip strings so braces inside them don't count. */
            p++;
            while (p < end && *p != '"') {
                if (*p == '\\' && p + 1 < end) p++;
                p++;
            }
            if (p < end) p++;
        } else if (*p == '{') {
            depth++;
            p++;
        } else if (*p == '}') {
            depth--;
            p++;
        } else {
            p++;
        }
    }
    if (depth != 0) return false;
    *inner_end = p - 1;
    return true;
}

/* Parse a JSON string value at *p (past any ws). Writes to dst (NUL
 * terminated, truncated safely to dstsz). Returns false on type mismatch. */
static bool parse_string(const char **p, const char *end, char *dst,
                         size_t dstsz) {
    size_t out = 0;
    skip_ws(p, end);
    if (*p >= end || **p != '"' || dstsz == 0) return false;
    (*p)++;
    while (*p < end && **p != '"') {
        char c = **p;
        if (c == '\\' && *p + 1 < end) {
            (*p)++;
            switch (**p) {
                case '"': c = '"'; break;
                case '\\': c = '\\'; break;
                case '/': c = '/'; break;
                case 'n': c = '\n'; break;
                case 't': c = '\t'; break;
                case 'r': c = '\r'; break;
                default: c = **p; break; /* pass through unknown escapes */
            }
        }
        if (out + 1 < dstsz) dst[out++] = c;
        (*p)++;
    }
    if (*p >= end) return false; /* unterminated */
    (*p)++;                      /* past closing quote */
    dst[out] = '\0';
    return true;
}

static bool parse_int(const char **p, const char *end, int *out) {
    long v;
    char *stop;
    const char *s;
    skip_ws(p, end);
    if (*p >= end) return false;
    /* Reject non-numeric values (strtol would skip ws and parse prefixes). */
    s = *p;
    if (*s == '-' || *s == '+') s++;
    if (s >= end || *s < '0' || *s > '9') return false;
    v = strtol(*p, &stop, 10);
    if (stop == *p || v < INT_MIN || v > INT_MAX) return false;
    *p = stop;
    *out = (int)v;
    return true;
}

static bool parse_bool(const char **p, const char *end, bool *out) {
    const char *after;
    skip_ws(p, end);
    if (end - *p >= 4 && memcmp(*p, "true", 4) == 0) {
        after = *p + 4;
        skip_ws(&after, end);
        if (after < end && *after != ',' && *after != '}' && *after != ']')
            return false;
        *p = *p + 4;
        *out = true;
        return true;
    }
    if (end - *p >= 5 && memcmp(*p, "false", 5) == 0) {
        after = *p + 5;
        skip_ws(&after, end);
        if (after < end && *after != ',' && *after != '}' && *after != ']')
            return false;
        *p = *p + 5;
        *out = false;
        return true;
    }
    return false;
}

/* ---- field application (absent key keeps default) ----------------------- */

#define FAIL(field, what)                                     \
    do {                                                      \
        snprintf(err, errsz, "%s: expected %s", field, what); \
        return false;                                         \
    } while (0)

static bool apply_string(const char *doc, const char *end, const char *key,
                         char *dst, size_t dstsz, char *err, size_t errsz) {
    const char *p = find_key(doc, end, key);
    const char *val;
    if (!p) return true; /* absent: keep default */
    val = p;
    if (!parse_string(&val, end, dst, dstsz)) FAIL(key, "string");
    return true;
}

static bool apply_int(const char *doc, const char *end, const char *key,
                      int *dst, char *err, size_t errsz) {
    const char *p = find_key(doc, end, key);
    const char *val;
    if (!p) return true;
    val = p;
    if (!parse_int(&val, end, dst)) FAIL(key, "integer");
    return true;
}

static bool apply_bool_named(const char *doc, const char *end,
                             const char *key, const char *error_field,
                             bool *dst, char *err, size_t errsz) {
    const char *p = find_key(doc, end, key);
    const char *val;
    if (!p) return true;
    val = p;
    if (!parse_bool(&val, end, dst)) FAIL(error_field, "true/false");
    return true;
}

static bool apply_bool(const char *doc, const char *end, const char *key,
                       bool *dst, char *err, size_t errsz) {
    if (!apply_bool_named(doc, end, key, key, dst, err, errsz)) return false;
    return true;
}

/* ---- unknown-key reporting ---------------------------------------------- */

static const char *known_keys[] = {
    "database", "port", "service_url", "verbosity",
    "max_subscriptions_per_connection", "max_filters_per_subscription",
    "max_subscription_id_length", "max_query_limit",
    "max_event_content_length", "max_event_tags", "max_ws_message_length",
    "min_pow_difficulty", "created_at_lower_limit", "created_at_upper_limit",
    "limits", "hot_reload", "nip42", "enabled",
    "module_path", "cache", "capacity", "flush_ms", "flush_batch",
    "ok_batch_size", "ok_batch_timeout_us", "durable_writes",
    "threads", "validation_workers", "fanout_workers",
};

static bool is_known_key(const char *key, size_t len) {
    size_t i;
    for (i = 0; i < sizeof(known_keys) / sizeof(known_keys[0]); i++) {
        if (strlen(known_keys[i]) == len &&
            memcmp(known_keys[i], key, len) == 0) {
            return true;
        }
    }
    return false;
}

void relay_config_warn_unknown(const char *path) {
    char *doc = NULL;
    size_t len = 0;
    const char *end, *p;
    if (!path) return;
    doc = read_entire_file(path, &len);
    if (!doc) return;
    end = doc + len;
    p = doc;
    while (p < end) {
        const char *start, *q;
        size_t klen, copylen;
        char keybuf[128];
        if (*p != '"') {
            p++;
            continue;
        }
        start = p + 1;
        q = start;
        while (q < end && *q != '"') {
            if (*q == '\\' && q + 1 < end) q++;
            q++;
        }
        if (q >= end) break;
        klen = (size_t)(q - start);
        p = q + 1;
        skip_ws(&p, end);
        if (p >= end || *p != ':') continue; /* a value, not a key */
        p++;
        if (is_known_key(start, klen)) continue;
        copylen = klen < sizeof(keybuf) - 1 ? klen : sizeof(keybuf) - 1;
        memcpy(keybuf, start, copylen);
        keybuf[copylen] = '\0';
        log_warn("MAIN", "CONFIG", "unknown config key ignored: %s", keybuf);
    }
    free(doc);
}

/* ---- public API ---------------------------------------------------------- */

bool relay_config_load(const char *path, relay_config_t *config, char *err,
                       size_t errsz) {
    char *doc = NULL;
    size_t len = 0;
    const char *end;
    const char *limits_b, *limits_e, *hr_b, *hr_e, *nip42_b, *nip42_e;
    bool has_limits, has_hr, has_nip42;
    int tmp;
    bool lower_present, upper_present;
    if (!path || !config || !err || errsz == 0) return false;

    doc = read_entire_file(path, &len);
    if (!doc) {
        snprintf(err, errsz, "cannot read %s", path);
        return false;
    }
    end = doc + len;

    /* Reject non-object documents outright: otherwise a corrupt file would
     * silently yield compiled defaults. */
    {
        const char *first = doc, *last = end;
        skip_ws(&first, end);
        while (last > first) {
            char c = *(last - 1);
            if (c != ' ' && c != '\t' && c != '\n' && c != '\r') break;
            last--;
        }
        if (first >= end || *first != '{' || last <= first ||
            *(last - 1) != '}') {
            snprintf(err, errsz, "not a JSON object");
            free(doc);
            return false;
        }
    }

    /* Top-level scalars (unique file-wide). Absent keys keep defaults. */
    if (!apply_string(doc, end, "database", config->database_path,
                      sizeof(config->database_path), err, errsz)) goto fail;
    if (!apply_int(doc, end, "port", &config->port, err, errsz)) goto fail;
    if (!apply_string(doc, end, "service_url", config->service_url,
                      sizeof(config->service_url), err, errsz)) goto fail;
    if (!apply_int(doc, end, "verbosity", &config->verbosity, err,
                   errsz)) goto fail;

    has_nip42 = find_object_span(doc, end, "nip42", &nip42_b, &nip42_e);
    if (!has_nip42 && find_key(doc, end, "nip42")) {
        snprintf(err, errsz, "nip42: expected object");
        free(doc);
        return false;
    }
    if (has_nip42 &&
        !apply_bool_named(nip42_b, nip42_e, "enabled", "nip42.enabled",
                          &config->nip42_enabled, err, errsz)) goto fail;

    has_limits = find_object_span(doc, end, "limits", &limits_b, &limits_e);
    if (!has_limits && find_key(doc, end, "limits")) {
        snprintf(err, errsz, "limits: expected object");
        free(doc);
        return false;
    }
    if (has_limits) {
        if (!apply_int(limits_b, limits_e, "max_subscriptions_per_connection",
                       &config->max_subscriptions_per_connection, err,
                       errsz)) goto fail;
        if (!apply_int(limits_b, limits_e, "max_filters_per_subscription",
                       &config->max_filters_per_subscription, err,
                       errsz)) goto fail;
        if (!apply_int(limits_b, limits_e, "max_subscription_id_length",
                       &config->max_subscription_id_length, err,
                       errsz)) goto fail;
        if (!apply_int(limits_b, limits_e, "max_query_limit",
                       &config->max_query_limit, err, errsz)) goto fail;
        if (!apply_int(limits_b, limits_e, "max_event_content_length",
                       &config->max_event_content_length, err,
                       errsz)) goto fail;
        if (!apply_int(limits_b, limits_e, "max_event_tags",
                       &config->max_event_tags, err, errsz)) goto fail;
        if (!apply_int(limits_b, limits_e, "max_ws_message_length",
                       &config->max_ws_message_length, err, errsz)) goto fail;
        if (!apply_int(limits_b, limits_e, "min_pow_difficulty",
                       &config->min_pow_difficulty, err, errsz)) goto fail;
        lower_present =
            find_key(limits_b, limits_e, "created_at_lower_limit") != NULL;
        if (lower_present) {
            if (!apply_int(limits_b, limits_e, "created_at_lower_limit",
                           &tmp, err, errsz)) goto fail;
            config->created_at_lower_limit = (time_t)tmp;
        }
        upper_present =
            find_key(limits_b, limits_e, "created_at_upper_limit") != NULL;
        if (upper_present) {
            if (!apply_int(limits_b, limits_e, "created_at_upper_limit",
                           &tmp, err, errsz)) goto fail;
            config->created_at_upper_limit = (time_t)tmp;
        }
    }

    /* hot_reload.* scope. */
    has_hr = find_object_span(doc, end, "hot_reload", &hr_b, &hr_e);
    if (!has_hr && find_key(doc, end, "hot_reload")) {
        snprintf(err, errsz, "hot_reload: expected object");
        free(doc);
        return false;
    }
    if (has_hr) {
        if (!apply_bool(hr_b, hr_e, "enabled", &config->hot_reload_enabled,
                        err, errsz)) goto fail;
        if (!apply_string(hr_b, hr_e, "module_path",
                          config->hot_reload_module_path,
                          sizeof(config->hot_reload_module_path), err,
                          errsz)) goto fail;
    }

    /* cache.* scope (absent keeps compiled defaults; 0 is clamped to
     * defaults by event_cache_create). */
    {
        const char *cache_b, *cache_e;
        bool has_cache = find_object_span(doc, end, "cache", &cache_b, &cache_e);
        if (!has_cache && find_key(doc, end, "cache")) {
            snprintf(err, errsz, "cache: expected object");
            free(doc);
            return false;
        }
        if (has_cache) {
            if (!apply_int(cache_b, cache_e, "capacity",
                           &config->cache_capacity, err, errsz)) goto fail;
            if (!apply_int(cache_b, cache_e, "flush_ms",
                           &config->cache_flush_ms, err, errsz)) goto fail;
            if (!apply_int(cache_b, cache_e, "flush_batch",
                           &config->cache_flush_batch, err, errsz)) goto fail;
            if (!apply_int(cache_b, cache_e, "ok_batch_size",
                           &config->ok_batch_size, err, errsz)) goto fail;
            if (!apply_int(cache_b, cache_e, "ok_batch_timeout_us",
                           &config->ok_batch_timeout_us, err, errsz)) goto fail;
            if (!apply_bool(cache_b, cache_e, "durable_writes",
                           &config->durable_writes, err, errsz)) goto fail;
        }
    }

    /* threads.* scope (absent keeps compiled defaults: 0 = disabled,
     * single-threaded loop path). */
    {
        const char *threads_b, *threads_e;
        bool has_threads = find_object_span(doc, end, "threads", &threads_b, &threads_e);
        if (!has_threads && find_key(doc, end, "threads")) {
            snprintf(err, errsz, "threads: expected object");
            free(doc);
            return false;
        }
        if (has_threads) {
            if (!apply_int(threads_b, threads_e, "validation_workers",
                           &config->threads_validation_workers, err,
                           errsz)) goto fail;
            if (!apply_int(threads_b, threads_e, "fanout_workers",
                           &config->threads_fanout_workers, err,
                           errsz)) goto fail;
        }
    }

    free(doc);
    return true;

fail:
    free(doc);
    return false;
}

bool relay_config_write_defaults(const char *path) {
    FILE *f;
    relay_config_t defaults;
    if (!path) return false;
    if (file_exists(path)) return false; /* never overwrite */
    f = fopen(path, "w");
    if (!f) return false;
    /* Emit the compiled defaults instead of a second, hand-maintained copy
     * of every literal: relay_config_init() is the single source of truth,
     * so a default change can no longer drift between the runtime config
     * and the generated file. The layout (key order, section nesting) and
     * every value stay exactly as before. */
    relay_config_init(&defaults);
    fprintf(f,
            "{\n"
            "  \"database\": \"%s\",\n"
            "  \"port\": %d,\n"
            "  \"service_url\": \"%s\",\n"
            "  \"verbosity\": %d,\n"
            "  \"nip42\": {\n"
            "    \"enabled\": %s\n"
            "  },\n"
            "  \"limits\": {\n"
            "    \"max_subscriptions_per_connection\": %d,\n"
            "    \"max_filters_per_subscription\": %d,\n"
            "    \"max_subscription_id_length\": %d,\n"
            "    \"max_query_limit\": %d,\n"
            "    \"max_event_content_length\": %d,\n"
            "    \"max_event_tags\": %d,\n"
            "    \"max_ws_message_length\": %d,\n"
            "    \"min_pow_difficulty\": %d,\n"
            "    \"created_at_lower_limit\": %lld,\n"
            "    \"created_at_upper_limit\": %lld\n"
            "  },\n"
            "  \"cache\": {\n"
            "    \"capacity\": %d,\n"
            "    \"flush_ms\": %d,\n"
            "    \"flush_batch\": %d,\n"
            "    \"ok_batch_size\": %d,\n"
            "    \"ok_batch_timeout_us\": %d,\n"
            "    \"durable_writes\": %s\n"
            "  },\n"
            "  \"threads\": {\n"
            "    \"validation_workers\": %d,\n"
            "    \"fanout_workers\": %d\n"
            "  },\n"
            "  \"hot_reload\": {\n"
            "    \"enabled\": %s,\n"
            "    \"module_path\": \"%s\"\n"
            "  }\n"
            "}\n",
            defaults.database_path,
            defaults.port,
            defaults.service_url,
            defaults.verbosity,
            defaults.nip42_enabled ? "true" : "false",
            defaults.max_subscriptions_per_connection,
            defaults.max_filters_per_subscription,
            defaults.max_subscription_id_length,
            defaults.max_query_limit,
            defaults.max_event_content_length,
            defaults.max_event_tags,
            defaults.max_ws_message_length,
            defaults.min_pow_difficulty,
            (long long)defaults.created_at_lower_limit,
            (long long)defaults.created_at_upper_limit,
            defaults.cache_capacity,
            defaults.cache_flush_ms,
            defaults.cache_flush_batch,
            defaults.ok_batch_size,
            defaults.ok_batch_timeout_us,
            defaults.durable_writes ? "true" : "false",
            defaults.threads_validation_workers,
            defaults.threads_fanout_workers,
            defaults.hot_reload_enabled ? "true" : "false",
            defaults.hot_reload_module_path);
    if (fclose(f) != 0) return false;
    return file_exists(path);
}
