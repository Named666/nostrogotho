#include "json_util.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdint.h>

#include <mongoose.h>

/* ============================================================================
 * JSON Parsing Utilities
 * ============================================================================ */

bool mg_str_contains(struct mg_str haystack, const char *needle) {
    size_t needle_len = needle ? strlen(needle) : 0;
    size_t i;
    if (needle_len == 0 || needle_len > haystack.len) return false;
    for (i = 0; i + needle_len <= haystack.len; i++) {
        if (memcmp(haystack.buf + i, needle, needle_len) == 0) return true;
    }
    return false;
}

/* Skip whitespace in JSON string */
static const char *skip_whitespace(const char *p) {
    while (p && *p && isspace((unsigned char)*p)) p++;
    return p;
}

static bool skip_json_string(const char **p) {
    const char *cursor = *p;
    if (!cursor || *cursor != '"') return false;
    cursor++;

    while (*cursor) {
        if ((unsigned char)*cursor < 0x20) return false;
        if (*cursor == '"') {
            *p = cursor + 1;
            return true;
        }
        if (*cursor == '\\') {
            cursor++;
            if (!*cursor || !strchr("\"\\/bfnrtu", *cursor)) return false;
        }
        cursor++;
    }
    return false;
}

/* Maximum nesting depth for JSON values. Prevents stack exhaustion from
 * malicious inputs like `[[[[...` with millions of open brackets. */
#define JSON_MAX_DEPTH 64

/**
 * \brief           Skip one JSON value with recursion depth limit
 * \param[in,out]   p: Cursor pointer, updated past the value
 * \param[in]       depth: Current nesting depth
 * \return          `1` on success, `0` otherwise
 */
static uint8_t
prv_skip_json_value_depth(const char **p, size_t depth) {
    const char *cursor = NULL;
    if (p == NULL || *p == NULL) {
        return 0;
    }
    if (depth > JSON_MAX_DEPTH) {
        return 0;
    }
    cursor = skip_whitespace(*p);
    if (cursor == NULL || *cursor == '\0') {
        return 0;
    }
    if (*cursor == '"') {
        if (!skip_json_string(&cursor)) {
            return 0;
        }
    } else if (*cursor == '[' || *cursor == '{') {
        char open = *cursor++;
        char close = (open == '[') ? ']' : '}';
        uint8_t needs_value = 0;
        cursor = skip_whitespace(cursor);
        while (*cursor != '\0' && *cursor != close) {
            if (needs_value) {
                if (*cursor != ',') {
                    return 0;
                }
                cursor = skip_whitespace(cursor + 1);
                if (*cursor == close) {
                    return 0;
                }
            }
            if (open == '{') {
                if (*cursor != '"' || !skip_json_string(&cursor)) {
                    return 0;
                }
                cursor = skip_whitespace(cursor);
                if (*cursor != ':') {
                    return 0;
                }
                cursor++;
            }
            if (!prv_skip_json_value_depth(&cursor, depth + 1)) {
                return 0;
            }
            cursor = skip_whitespace(cursor);
            needs_value = 1;
        }
        if (*cursor != close) {
            return 0;
        }
        cursor++;
    } else if (strncmp(cursor, "true", 4) == 0) {
        cursor += 4;
    } else if (strncmp(cursor, "false", 5) == 0) {
        cursor += 5;
    } else if (strncmp(cursor, "null", 4) == 0) {
        cursor += 4;
    } else {
        char *end = NULL;
        (void)strtod(cursor, &end);
        if (end == cursor) {
            return 0;
        }
        cursor = end;
    }
    *p = cursor;
    return 1;
}

/**
 * \brief           Skip one JSON value
 * \param[in,out]   p: Cursor pointer, updated past the value
 * \return          `1` on success, `0` otherwise
 */
static bool
skip_json_value(const char **p) {
    return prv_skip_json_value_depth(p, 0) != 0;
}

static char *copy_json_value(const char *start, const char *end) {
    size_t length = (size_t)(end - start);
    char *copy = (char *)malloc(length + 1);
    if (!copy) return NULL;
    memcpy(copy, start, length);
    copy[length] = '\0';
    return copy;
}

/* Decode a raw JSON string token (including surrounding quotes) with full
 * escape support: short forms, \/ (stripped to /), \uXXXX including
 * surrogate pairs (emitted as UTF-8), raw bytes verbatim.
 *
 * This exists because mongoose's decoder returns NULL for BMP escapes above
 * U+00FF, surrogate pairs, and \/ sequences — all valid JSON that signers
 * (e.g. Python's default json.dumps) emit. Callers use it ONLY as a fallback
 * when mg_json_get_str returns NULL, so inputs that decode today behave
 * byte-identically (zero behavior change there).
 *
 * Returns out_pos+1 on success (nonzero even for empty strings; matches
 * json_escape() convention), or 0 on malformed input / overflow.
 * Decoded output never exceeds the raw token length. */
static int decode_hex4(const char *p, unsigned *out) {
    unsigned v = 0;
    int i;
    for (i = 0; i < 4; i++) {
        char c = p[i];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (unsigned)(c - 'A' + 10);
        else return 0;
    }
    *out = v;
    return 1;
}

static size_t emit_utf8(char *dst, size_t dstsz, size_t pos, unsigned cp) {
    if (cp < 0x80) {
        if (pos + 1 >= dstsz) return 0;
        dst[pos++] = (char)cp;
    } else if (cp < 0x800) {
        if (pos + 2 >= dstsz) return 0;
        dst[pos++] = (char)(0xC0u | (cp >> 6));
        dst[pos++] = (char)(0x80u | (cp & 0x3Fu));
    } else if (cp < 0x10000) {
        if (pos + 3 >= dstsz) return 0;
        dst[pos++] = (char)(0xE0u | (cp >> 12));
        dst[pos++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        dst[pos++] = (char)(0x80u | (cp & 0x3Fu));
    } else if (cp <= 0x10FFFF) {
        if (pos + 4 >= dstsz) return 0;
        dst[pos++] = (char)(0xF0u | (cp >> 18));
        dst[pos++] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
        dst[pos++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        dst[pos++] = (char)(0x80u | (cp & 0x3Fu));
    } else {
        return 0;
    }
    return pos;
}

size_t json_decode_string_token(const char *start, const char *end, char *dst,
                                size_t dstsz) {
    const char *p;
    size_t pos = 0;
    if (!start || !end || !dst || dstsz == 0) return 0;
    if (end - start < 2 || *start != '"' || *(end - 1) != '"') return 0;
    p = start + 1;
    end = end - 1;
    while (p < end) {
        if (*p != '\\') {
            if (pos + 1 >= dstsz) return 0;
            dst[pos++] = *p++;
            continue;
        }
        p++; /* past backslash */
        if (p >= end) return 0;
        switch (*p) {
            case '"': case '\\': case '/':
                if (pos + 1 >= dstsz) return 0;
                dst[pos++] = *p++;
                break;
            case 'b': if (pos + 1 >= dstsz) return 0; dst[pos++] = '\b'; p++; break;
            case 'f': if (pos + 1 >= dstsz) return 0; dst[pos++] = '\f'; p++; break;
            case 'n': if (pos + 1 >= dstsz) return 0; dst[pos++] = '\n'; p++; break;
            case 'r': if (pos + 1 >= dstsz) return 0; dst[pos++] = '\r'; p++; break;
            case 't': if (pos + 1 >= dstsz) return 0; dst[pos++] = '\t'; p++; break;
            case 'u': {
                unsigned cp;
                size_t npos;
                p++;
                if (end - p < 4 || !decode_hex4(p, &cp)) return 0;
                p += 4;
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    unsigned lo;
                    if (end - p < 6 || p[0] != '\\' || p[1] != 'u' ||
                        !decode_hex4(p + 2, &lo) || lo < 0xDC00 ||
                        lo > 0xDFFF) {
                        return 0; /* lone high surrogate */
                    }
                    p += 6;
                    cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
                } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                    return 0; /* lone low surrogate */
                }
                npos = emit_utf8(dst, dstsz, pos, cp);
                if (!npos) return 0;
                pos = npos;
                break;
            }
            default:
                return 0; /* invalid escape */
        }
    }
    if (pos >= dstsz) return 0;
    dst[pos] = '\0';
    return pos + 1;
}

/* Parse a JSON string value (assumes current position is after opening quote) */
static char *parse_json_string(const char **p) {
    const char *start = *p;
    size_t len = 0;
    bool escape = false;
    
    /* Find string end, accounting for escapes */
    while (start[len] && (escape || start[len] != '"')) {
        if (escape) {
            escape = false;
        } else if (start[len] == '\\') {
            escape = true;
        }
        len++;
    }
    
    if (!start[len]) {
        return NULL;  /* Unterminated string */
    }
    
    /* Unescape string */
    char *result = (char *)malloc(len + 1);
    if (!result) return NULL;
    
    size_t out_idx = 0;
    size_t in_idx = 0;
    
    while (in_idx < len) {
        if (start[in_idx] == '\\' && in_idx + 1 < len) {
            in_idx++;
            char c = start[in_idx];
            switch (c) {
                case '"':  result[out_idx++] = '"'; break;
                case '\\': result[out_idx++] = '\\'; break;
                case '/':  result[out_idx++] = '/'; break;
                case 'b':  result[out_idx++] = '\b'; break;
                case 'f':  result[out_idx++] = '\f'; break;
                case 'n':  result[out_idx++] = '\n'; break;
                case 'r':  result[out_idx++] = '\r'; break;
                case 't':  result[out_idx++] = '\t'; break;
                case 'u': {
                    /* Full \uXXXX support (surrogate pairs -> UTF-8), mirroring
                     * json_decode_string_token(). The old code emitted the
                     * letter 'u', silently corrupting every escaped string
                     * (filter ids/authors/tags/search, field names). Fail
                     * closed on malformed escapes. Decoded output only
                     * shrinks vs the raw span, so result stays in bounds. */
                    unsigned cp;
                    size_t npos;
                    if (in_idx + 4 >= len + 1 ||
                        !decode_hex4(start + in_idx + 1, &cp)) {
                        free(result);
                        return NULL;
                    }
                    in_idx += 5;
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        unsigned lo;
                        if (in_idx + 5 >= len + 1 || start[in_idx] != '\\' ||
                            start[in_idx + 1] != 'u' ||
                            !decode_hex4(start + in_idx + 2, &lo) ||
                            lo < 0xDC00 || lo > 0xDFFF) {
                            free(result);
                            return NULL; /* lone high surrogate */
                        }
                        in_idx += 6;
                        cp = 0x10000u + ((cp - 0xD800u) << 10) +
                             (lo - 0xDC00u);
                    } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                        free(result);
                        return NULL; /* lone low surrogate */
                    }
                    npos = emit_utf8(result, len + 1, out_idx, cp);
                    if (!npos) {
                        free(result);
                        return NULL;
                    }
                    out_idx = npos;
                    /* NOTE: no in_idx++ below — already past the escape. */
                    continue;
                }
                default:   result[out_idx++] = c; break;
            }
        } else {
            result[out_idx++] = start[in_idx];
        }
        in_idx++;
    }
    result[out_idx] = '\0';
    
    *p = start + len + 1;  /* Skip closing quote */
    return result;
}

/* Parse a JSON number */
static bool parse_json_number(const char **p, long long *out) {
    char *end;
    *out = strtoll(*p, &end, 10);
    if (end == *p) {
        return false;
    }
    *p = end;
    return true;
}

/* Parse a JSON value from current position */
static json_type_t parse_json_value(const char **p, json_value_t *value) {
    *p = skip_whitespace(*p);
    
    if (!*p || !**p) {
        value->type = JSON_TYPE_NULL;
        return JSON_TYPE_NULL;
    }
    
    char c = **p;
    
    if (c == '"') {
        (*p)++;  /* Skip opening quote */
        value->value.string_val = parse_json_string(p);
        if (!value->value.string_val) {
            value->type = JSON_TYPE_NULL;
            return JSON_TYPE_NULL;
        }
        value->type = JSON_TYPE_STRING;
        return JSON_TYPE_STRING;
    }
    
    if (c == '[' || c == '{') {
        const char *start = *p;
        if (!skip_json_value(p)) {
            value->type = JSON_TYPE_NULL;
            return JSON_TYPE_NULL;
        }
        value->value.string_val = copy_json_value(start, *p);
        if (!value->value.string_val) {
            value->type = JSON_TYPE_NULL;
            return JSON_TYPE_NULL;
        }
        value->type = c == '[' ? JSON_TYPE_ARRAY : JSON_TYPE_OBJECT;
        return value->type;
    }
    
    if (c == 't' && strncmp(*p, "true", 4) == 0) {
        *p += 4;
        value->value.bool_val = true;
        value->type = JSON_TYPE_BOOL;
        return JSON_TYPE_BOOL;
    }
    
    if (c == 'f' && strncmp(*p, "false", 5) == 0) {
        *p += 5;
        value->value.bool_val = false;
        value->type = JSON_TYPE_BOOL;
        return JSON_TYPE_BOOL;
    }
    
    if (c == 'n' && strncmp(*p, "null", 4) == 0) {
        *p += 4;
        value->type = JSON_TYPE_NULL;
        return JSON_TYPE_NULL;
    }
    
    if (isdigit(c) || c == '-') {
        if (parse_json_number(p, &value->value.number_val)) {
            value->type = JSON_TYPE_NUMBER;
            return JSON_TYPE_NUMBER;
        }
    }
    
    value->type = JSON_TYPE_NULL;
    return JSON_TYPE_NULL;
}

/* ============================================================================
 * JSON Array Parser Implementation
 * ============================================================================ */

size_t json_array_parse(const char *json_str, json_value_t *values, size_t max_values) {
    if (!json_str || !values || max_values == 0) {
        return 0;
    }

    const char *p = skip_whitespace(json_str);

    if (!p || *p != '[') {
        return 0;  /* Not an array */
    }

    p++;  /* Skip opening bracket */
    size_t count = 0;

    while (count < max_values) {
        p = skip_whitespace(p);

        if (!p || !*p) {
            json_array_free(values, count);
            return 0;  /* Unterminated array */
        }

        if (*p == ']') {
            p++;
            p = skip_whitespace(p);
            if (p == NULL || *p != '\0') {
                json_array_free(values, count);
                return 0;  /* Trailing garbage after array */
            }
            return count;  /* End of array */
        }

        if (count > 0) {
            /* Expect comma separator */
            if (*p != ',') {
                json_array_free(values, count);
                return 0;  /* Expected comma */
            }
            p++;
        }

        p = skip_whitespace(p);

        if (!p || !*p) {
            json_array_free(values, count);
            return 0;  /* Unterminated array */
        }

        if (*p == ']') {
            /* Trailing comma is invalid JSON */
            json_array_free(values, count);
            return 0;
        }

        /* Remember where this value starts so a JSON null literal can be
         * distinguished from a parse failure. parse_json_value() returns
         * JSON_TYPE_NULL for both, and by the time it returns the cursor
         * has already moved past a legitimate "null", so testing the text
         * after the value is backwards: it rejects real nulls and accepts
         * a broken value (e.g. an unterminated string) whose remaining
         * text happens to start with "null". */
        const char *val_start = p;
        memset(&values[count], 0, sizeof(values[count]));
        if (parse_json_value(&p, &values[count]) == JSON_TYPE_NULL &&
            (strncmp(val_start, "null", 4) != 0 ||
             (val_start[4] != '\0' && val_start[4] != ',' &&
              val_start[4] != ']' &&
              !isspace((unsigned char)val_start[4])))) {
            json_array_free(values, count);
            return 0;
        }
        count++;
    }

    /* max_values elements parsed without seeing ']': the array is either
     * exactly full (next non-ws char must be ']') or oversized. Reject
     * oversized input instead of silently truncating it. */
    p = skip_whitespace(p);
    if (!p || *p != ']') {
        json_array_free(values, count);
        return 0;
    }
    p++;
    p = skip_whitespace(p);
    if (p == NULL || *p != '\0') {
        json_array_free(values, count);
        return 0;  /* Trailing garbage after array */
    }

    return count;
}

void json_array_free(json_value_t *values, size_t count) {
    for (size_t i = 0; i < count; i++) {
           if ((values[i].type == JSON_TYPE_STRING ||
               values[i].type == JSON_TYPE_ARRAY ||
               values[i].type == JSON_TYPE_OBJECT) && values[i].value.string_val) {
            free(values[i].value.string_val);
            values[i].value.string_val = NULL;
        }
    }
}

const char *json_array_get_string(const json_value_t *values, size_t count, size_t index) {
    if (index >= count) {
        return NULL;
    }
    if (values[index].type != JSON_TYPE_STRING) {
        return NULL;
    }
    return values[index].value.string_val;
}

bool json_array_get_number(const json_value_t *values, size_t count, size_t index, long long *out) {
    if (index >= count) {
        return false;
    }
    if (values[index].type != JSON_TYPE_NUMBER) {
        return false;
    }
    *out = values[index].value.number_val;
    return true;
}

/* ============================================================================
 * JSON Builder Implementation
 * ============================================================================ */

void json_builder_start(json_builder_t *builder) {
    memset(builder, 0, sizeof(*builder));
    builder->buffer = (char *) malloc(JSON_BUILDER_BUFFER_SIZE);
    if (!builder->buffer) return; /* OOM: ensure_space appends will refuse */
    builder->cap = JSON_BUILDER_BUFFER_SIZE;
    builder->buffer[0] = '[';
    builder->pos = 1;
}

static bool json_builder_ensure_space(json_builder_t *builder, size_t needed) {
    if (needed > SIZE_MAX - builder->pos - 1) return false;
    if (builder->pos + needed < builder->cap) return true;
    /* Grow (doubling): the builder must render any accepted event in
     * full, including multi-hundred-KiB NIP-02 follow-list tags. */
    size_t want = builder->pos + needed + 1; /* +1: NUL room */
    size_t next = builder->cap ? builder->cap : JSON_BUILDER_BUFFER_SIZE;
    while (next < want) {
        if (next == 0) {
            next = JSON_BUILDER_BUFFER_SIZE;
        } else if (next > SIZE_MAX / 2) {
            next = want;
        } else {
            next *= 2;
        }
    }
    char *grown = (char *) realloc(builder->buffer, next);
    if (!grown) return false;
    builder->buffer = grown;
    builder->cap = next;
    return true;
}

static void json_builder_add_comma(json_builder_t *builder) {
    if (builder->pos > 1 && builder->buffer[builder->pos - 1] != '[' && 
        builder->buffer[builder->pos - 1] != '{' && builder->buffer[builder->pos - 1] != ':') {
        if (json_builder_ensure_space(builder, 1)) {
            builder->buffer[builder->pos++] = ',';
        }
    }
}

void json_builder_append_null(json_builder_t *builder) {
    json_builder_add_comma(builder);
    if (json_builder_ensure_space(builder, 4)) {
        memcpy(&builder->buffer[builder->pos], "null", 4);
        builder->pos += 4;
    }
}

void json_builder_append_bool(json_builder_t *builder, bool value) {
    json_builder_add_comma(builder);
    if (value) {
        if (json_builder_ensure_space(builder, 4)) {
            memcpy(&builder->buffer[builder->pos], "true", 4);
            builder->pos += 4;
        }
    } else {
        if (json_builder_ensure_space(builder, 5)) {
            memcpy(&builder->buffer[builder->pos], "false", 5);
            builder->pos += 5;
        }
    }
}

void json_builder_append_number(json_builder_t *builder, long long value) {
    json_builder_add_comma(builder);
    if (json_builder_ensure_space(builder, 32)) {
        int written = snprintf(&builder->buffer[builder->pos], 32, "%lld", value);
        if (written > 0) {
            builder->pos += written;
        }
    }
}

/* json_builder_escape_string - Append a JSON-escaped string value
 *
 * Writes the escaped contents of `value` (without surrounding quotes) into
 * the builder. Escapes all characters required by the JSON spec: `"`, `\`,
 * `\b`, `\f`, `\n`, `\r`, `\t`, and any other control character as a
 * `\uXXXX` sequence.
 *
 * '/' is deliberately NOT escaped: it requires no escaping per RFC 8259,
 * the canonical NIP-01 serialization (JSON.stringify) leaves it literal,
 * and emitting "\/" breaks delivery because the bundled Mongoose
 * mg_json_get_str() returns NULL for strings containing that escape.
 *
 * This is the single source of truth for string escaping so that every
 * serialized field (including event `content`) is emitted correctly
 * regardless of its contents.
 */
static void json_builder_escape_string(json_builder_t *builder, const char *value) {
    for (size_t i = 0; value && value[i]; i++) {
        unsigned char c = (unsigned char)value[i];

        if (c == '"' || c == '\\') {
            if (!json_builder_ensure_space(builder, 2)) return;
            builder->buffer[builder->pos++] = '\\';
            builder->buffer[builder->pos++] = c;
        } else if (c == '\b') {
            if (!json_builder_ensure_space(builder, 2)) return;
            builder->buffer[builder->pos++] = '\\';
            builder->buffer[builder->pos++] = 'b';
        } else if (c == '\f') {
            if (!json_builder_ensure_space(builder, 2)) return;
            builder->buffer[builder->pos++] = '\\';
            builder->buffer[builder->pos++] = 'f';
        } else if (c == '\n') {
            if (!json_builder_ensure_space(builder, 2)) return;
            builder->buffer[builder->pos++] = '\\';
            builder->buffer[builder->pos++] = 'n';
        } else if (c == '\r') {
            if (!json_builder_ensure_space(builder, 2)) return;
            builder->buffer[builder->pos++] = '\\';
            builder->buffer[builder->pos++] = 'r';
        } else if (c == '\t') {
            if (!json_builder_ensure_space(builder, 2)) return;
            builder->buffer[builder->pos++] = '\\';
            builder->buffer[builder->pos++] = 't';
        } else if (c < 0x20) {
            if (!json_builder_ensure_space(builder, 6)) return;
            snprintf(&builder->buffer[builder->pos], 7, "\\u%04x", c);
            builder->pos += 6;
        } else {
            if (!json_builder_ensure_space(builder, 1)) return;
            builder->buffer[builder->pos++] = c;
        }
    }
}

void json_builder_append_string(json_builder_t *builder, const char *value) {
    json_builder_add_comma(builder);

    if (!json_builder_ensure_space(builder, 2)) return;
    builder->buffer[builder->pos++] = '"';

    json_builder_escape_string(builder, value);

    if (json_builder_ensure_space(builder, 1)) {
        builder->buffer[builder->pos++] = '"';
    }
}

void json_builder_append_raw(json_builder_t *builder, const char *json, size_t len) {
    if (!builder || !json || len == 0) return;
    json_builder_add_comma(builder);
    if (json_builder_ensure_space(builder, len)) {
        memcpy(&builder->buffer[builder->pos], json, len);
        builder->pos += len;
    }
}

void json_builder_start_array(json_builder_t *builder) {
    json_builder_add_comma(builder);
    if (json_builder_ensure_space(builder, 1)) {
        builder->buffer[builder->pos++] = '[';
    }
}

void json_builder_end_array(json_builder_t *builder) {
    if (json_builder_ensure_space(builder, 1)) {
        builder->buffer[builder->pos++] = ']';
    }
}

void json_builder_start_object(json_builder_t *builder) {
    json_builder_add_comma(builder);
    if (json_builder_ensure_space(builder, 1)) {
        builder->buffer[builder->pos++] = '{';
    }
}

void json_builder_object_key_string(json_builder_t *builder, const char *key, const char *value) {
    json_builder_add_comma(builder);
    /* The key write must never run past the allocated buffer: previously
     * the guard only checked 4 bytes while snprintf was handed a fixed
     * 128-byte budget, so keys written near the end of the buffer
     * overflowed into adjacent memory. */
    if (!json_builder_ensure_space(builder, 4)) return;

    builder->buffer[builder->pos++] = '"';
    if (json_builder_ensure_space(builder, 1)) {
        int written = snprintf(&builder->buffer[builder->pos],
                               builder->cap - builder->pos,
                               "%s\":", key);
        if (written > 0) {
            /* snprintf returns the would-be length, which can exceed what
             * was actually written when truncated -- clamp so pos never
             * passes the buffer end. */
            size_t space = builder->cap - builder->pos - 1;
            builder->pos += ((size_t) written > space) ? space : (size_t) written;
        }
    }
    
    /* Append string value with full escaping */
    if (!json_builder_ensure_space(builder, 2)) return;
    builder->buffer[builder->pos++] = '"';
    
    json_builder_escape_string(builder, value);
    
    if (json_builder_ensure_space(builder, 1)) {
        builder->buffer[builder->pos++] = '"';
    }
}

/**
 * \brief           Append `"<key>":<number>` to the builder with truncation guard
 * \param[in,out]   builder: Builder under construction
 * \param[in]       key: Object key, must not be `NULL`
 * \param[in]       value: Number value
 */
void
json_builder_object_key_number(json_builder_t *builder, const char *key, long long value) {
    int32_t written = 0;
    size_t space = 0;
    if (builder == NULL || key == NULL) {
        return;
    }
    json_builder_add_comma(builder);
    if (!json_builder_ensure_space(builder, 128)) {
        return;
    }
    space = builder->cap - builder->pos;
    written = snprintf(&builder->buffer[builder->pos], space, "\"%s\":%lld", key, value);
    if (written > 0) {
        size_t avail = space - 1;
        builder->pos += ((size_t)written > avail) ? avail : (size_t)written;
    }
}

/**
 * \brief           Append `"<key>":<bool>` to the builder with truncation guard
 * \param[in,out]   builder: Builder under construction
 * \param[in]       key: Object key, must not be `NULL`
 * \param[in]       value: Boolean value
 */
void
json_builder_object_key_bool(json_builder_t *builder, const char *key, bool value) {
    int32_t written = 0;
    size_t space = 0;
    if (builder == NULL || key == NULL) {
        return;
    }
    json_builder_add_comma(builder);
    if (!json_builder_ensure_space(builder, 128)) {
        return;
    }
    space = builder->cap - builder->pos;
    written = snprintf(&builder->buffer[builder->pos], space, "\"%s\":%s",
                       key, value ? "true" : "false");
    if (written > 0) {
        size_t avail = space - 1;
        builder->pos += ((size_t)written > avail) ? avail : (size_t)written;
    }
}

/**
 * \brief           Start a nested object value `"<key>":{`
 * \param[in,out]   builder: Builder under construction
 * \param[in]       key: Object key, must not be `NULL`
 */
void
json_builder_object_start_nested(json_builder_t *builder, const char *key) {
    int32_t written = 0;
    size_t space = 0;
    if (builder == NULL || key == NULL) {
        return;
    }
    json_builder_add_comma(builder);
    if (!json_builder_ensure_space(builder, 128)) {
        return;
    }
    space = builder->cap - builder->pos;
    written = snprintf(&builder->buffer[builder->pos], space, "\"%s\":{", key);
    if (written > 0) {
        size_t avail = space - 1;
        builder->pos += ((size_t)written > avail) ? avail : (size_t)written;
    }
}

void json_builder_end_object(json_builder_t *builder) {
    if (json_builder_ensure_space(builder, 1)) {
        builder->buffer[builder->pos++] = '}';
    }
}

const char *json_builder_finish(json_builder_t *builder) {
    if (json_builder_ensure_space(builder, 2)) {
        builder->buffer[builder->pos++] = ']';
        builder->buffer[builder->pos] = '\0';
        return builder->buffer;
    }
    /* Allocation failed even for the closing pair: replace the last
     * content byte with a terminator rather than returning an
     * unterminated string (the old code could return a buffer without
     * a NUL, causing an out-of-bounds strlen). */
    if (builder->pos > 0) {
        builder->buffer[builder->pos - 1] = '\0';
    } else if (builder->cap > 0) {
        builder->buffer[0] = '\0';
    }
    return builder->buffer;
}

/* ============================================================================
 * Filter and Event Parsing
 * ============================================================================ */

static char *json_raw_string(struct mg_str value) {
    char *wrapped;
    json_value_t parsed[1] = {{0}};
    size_t length = value.len;
    char *result = NULL;

    if (!value.buf || length > MAX_JSON_STRING_VALUE) return NULL;
    wrapped = (char *) malloc(length + 3);
    if (!wrapped) return NULL;
    wrapped[0] = '[';
    memcpy(wrapped + 1, value.buf, length);
    wrapped[length + 1] = ']';
    wrapped[length + 2] = '\0';
    if (json_array_parse(wrapped, parsed, 1) == 1 &&
        parsed[0].type == JSON_TYPE_STRING) {
        result = parsed[0].value.string_val;
        parsed[0].value.string_val = NULL;
    }
    json_array_free(parsed, 1);
    free(wrapped);
    return result;
}

/* is_hex_64 - Check that a string is exactly 64 lowercase hex characters
 *
 * NIP-01 requires the values in the `ids`, `authors`, `#e` and `#p` filter
 * lists to be exact 64-character lowercase hex strings. This rejects short
 * prefixes (which would otherwise match via prefix comparison) and any
 * non-hex or uppercase characters.
 */
static bool is_hex_64(const char *s) {
    if (!s) return false;
    for (size_t i = 0; i < 64; i++) {
        char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return s[64] == '\0';
}

/* is_lower_hex - Check that a string is exactly `len` lowercase hex characters
 *
 * Defense-in-depth at the json_parse_event trust boundary: NIP-01 requires
 * `id`/`pubkey` to be 64-char and `sig` to be 128-char lowercase hex. Even
 * though downstream hex_to_bytes/strcmp fail safely on malformed input,
 * validate here so malformed events are rejected at parse time.
 */
static bool is_lower_hex(const char *s, size_t len) {
    if (!s) return false;
    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

/* append_string - Append `value` to a growable array of owned strings.
 *
 * `capacity` is in/out: the caller passes the current allocation size and it
 * is updated here after every growth. The previous version passed it by
 * value and recomputed it from a constant, so the array could never grow
 * beyond 32 slots while callers allowed up to 256 entries — a heap buffer
 * overflow reachable from a single REQ filter with >32 ids/authors.
 */
static bool append_string(char ***items, size_t *count, size_t *capacity, const char *value) {
    if (*count >= *capacity) {
        size_t new_capacity = *capacity == 0 ? 16 : *capacity * 2;
        char **resized = (char **) realloc(*items, new_capacity * sizeof(**items));
        if (!resized) return false;
        *items = resized;
        *capacity = new_capacity;
    }
    (*items)[*count] = malloc(strlen(value) + 1);
    if (!(*items)[*count]) return false;
    strcpy((*items)[*count], value);
    (*count)++;
    return true;
}

static bool parse_string_array(struct mg_str raw, char ***items, size_t *count,
                               size_t max_items, bool require_hex64) {
    struct mg_str key, value;
    size_t offset = 0;
    size_t alloc_size = 16;
    *items = (char **) calloc(alloc_size, sizeof(**items));
    if (!*items) return false;

    while ((offset = mg_json_next(raw, offset, &key, &value)) != 0) {
        char *string;
        if (*count >= max_items || key.buf != NULL) {
            /* Free previously allocated strings on error */
            for (size_t i = 0; i < *count; i++) free((*items)[i]);
            free(*items);
            *items = NULL;
            *count = 0;
            return false;
        }
        string = json_raw_string(value);
        if (!string || (require_hex64 && !is_hex_64(string))) {
            free(string);
            /* Free previously allocated strings on error */
            for (size_t i = 0; i < *count; i++) free((*items)[i]);
            free(*items);
            *items = NULL;
            *count = 0;
            return false;
        }
        if (!append_string(items, count, &alloc_size, string)) {
            free(string);
            /* Free previously allocated strings on error */
            for (size_t i = 0; i < *count; i++) free((*items)[i]);
            free(*items);
            *items = NULL;
            *count = 0;
            return false;
        }
        free(string);
    }
    return true;
}

static bool append_filter_tag(filter_t *filter, const char *name,
                              struct mg_str raw) {
    struct mg_str key, value;
    tag_t *tag;
    tag_t *resized;
    size_t offset = 0;

    if (filter->tags_count >= MAX_TAG_ELEMENTS || name[0] == '\0') return false;
    tag = tag_alloc(MAX_TAG_ELEMENTS);
    if (!tag) return false;
    tag->elements[tag->count++] = malloc(strlen(name) + 1);
    if (!tag->elements[0]) {
        tag_free(tag);
        return false;
    }
    strcpy(tag->elements[0], name);
    /* NIP-01: values in #e and #p filters must be exact 64-char lowercase hex */
    bool require_hex64 = (strcmp(name, "e") == 0 || strcmp(name, "p") == 0);
    while ((offset = mg_json_next(raw, offset, &key, &value)) != 0) {
        char *string;
        if (key.buf != NULL || tag->count >= tag->capacity) {
            tag_free(tag);
            return false;
        }
        string = json_raw_string(value);
        if (!string || (require_hex64 && !is_hex_64(string))) {
            free(string);
            tag_free(tag);
            return false;
        }
        tag->elements[tag->count++] = string;
    }
    if (tag->count < 2) {
        tag_free(tag);
        return false;
    }
    resized = (tag_t *) realloc(filter->tags,
                                 (filter->tags_count + 1) * sizeof(*resized));
    if (!resized) {
        tag_free(tag);
        return false;
    }
    filter->tags = resized;
    filter->tags[filter->tags_count++] = *tag;
    free(tag);
    return true;
}

static bool validate_event_tags(struct mg_str tags) {
    struct mg_str key, tag;
    size_t tag_offset = 0;
    size_t tag_count = 0;
    if (!tags.buf || tags.len < 2 || tags.buf[0] != '[') return false;
    while ((tag_offset = mg_json_next(tags, tag_offset, &key, &tag)) != 0) {
        struct mg_str element_key, element;
        size_t element_offset = 0;
        size_t element_count = 0;
        if (key.buf != NULL || ++tag_count > MAX_EVENT_TAGS_PARSE || tag.len < 2 || tag.buf[0] != '[') return false;
        /* Per-tag element cap must match tag_find() in tag_iter.c: its
         * scanner aborts (returning NULL) beyond MAX_TAG_ELEMENTS elements,
         * which used to silently skip delegation-tag verification while the
         * mongoose-based tag lookups still honored the tag. Keep both
         * parsers in lockstep so anything accepted here is fully scanned. */
        while ((element_offset = mg_json_next(tag, element_offset, &element_key, &element)) != 0) {
            char *string;
            if (element_key.buf != NULL || ++element_count > MAX_TAG_ELEMENTS) return false;
            string = json_raw_string(element);
            if (!string || strlen(string) > MAX_TAG_SIZE) {
                free(string);
                return false;
            }
            free(string);
        }
    }
    return true;
}

bool json_parse_filter(const char *json_str, filter_t *filter) {
    struct mg_str object, key, value;
    size_t offset = 0;
    if (!json_str || !filter) return false;

    *filter = (filter_t) {0};
    filter->limit = 500;
    object = mg_str(json_str);
    if (object.len < 2 || object.buf[0] != '{') return false;

    bool ok = true;
    while (ok && (offset = mg_json_next(object, offset, &key, &value)) != 0) {
        char *field = json_raw_string(key);
        ok = field != NULL;
        if (!ok) break;
        if (strcmp(field, "ids") == 0) {
            ok = parse_string_array(value, &filter->ids, &filter->ids_count, 256, true);
        } else if (strcmp(field, "authors") == 0) {
            ok = parse_string_array(value, &filter->authors, &filter->authors_count, 256, true);
        } else if (strcmp(field, "kinds") == 0) {
            struct mg_str array_key, array_value;
            size_t array_offset = 0;
            while (ok && (array_offset = mg_json_next(value, array_offset,
                                                       &array_key, &array_value)) != 0) {
                char *number_text, *end = NULL;
                long kind;
                int *resized;
                if (array_key.buf != NULL || filter->kinds_count >= 256) { ok = false; break; }
                number_text = copy_json_value(array_value.buf, array_value.buf + array_value.len);
                if (!number_text) { ok = false; break; }
                kind = strtol(number_text, &end, 10);
                if (*end != '\0' || kind < INT_MIN || kind > INT_MAX) { free(number_text); ok = false; break; }
                free(number_text);
                resized = (int *) realloc(filter->kinds,
                                          (filter->kinds_count + 1) * sizeof(*resized));
                if (!resized) { ok = false; break; }
                filter->kinds = resized;
                filter->kinds[filter->kinds_count++] = (int) kind;
            }
        } else if (field[0] == '#' && field[1] != '\0') {
            ok = append_filter_tag(filter, field + 1, value);
        } else if (strcmp(field, "since") == 0 || strcmp(field, "until") == 0 ||
                   strcmp(field, "limit") == 0) {
            char *number_text = copy_json_value(value.buf, value.buf + value.len);
            char *end = NULL;
            long long number;
            if (!number_text) { free(field); break; }
            number = strtoll(number_text, &end, 10);
            ok = *end == '\0';
            if (ok && strcmp(field, "since") == 0) filter->since = (time_t) number;
            if (ok && strcmp(field, "until") == 0) filter->until = (time_t) number;
            if (ok && strcmp(field, "limit") == 0 && number >= 0) filter->limit = number > 500 ? 500 : (int) number;
            else if (strcmp(field, "limit") == 0 && (!ok || number < 0)) ok = false;
            free(number_text);
        } else if (strcmp(field, "search") == 0) {
            filter->search = json_raw_string(value);
            ok = filter->search != NULL;
        }
        free(field);
        if (!ok) break;
    }
    /* The authors are final: build the membership index the matching path
     * uses (one probe per event instead of a scan over every author). */
    if (ok) filter_build_author_index(filter);
    return ok;
}

/* ============================================================================
 * Filter Serialization
 *
 * The exact inverse of json_parse_filter(): the emitted object re-parses
 * into an equivalent filter. Key order matches the parser's expectations
 * (any order parses, but a stable order keeps the output diffable).
 * ============================================================================ */

/* Write `"<prefix><name>":` with the name escaped, then an opening bracket.
 * The name comes from a parsed filter, so it is attacker-controlled and
 * must be escaped like any other string. */
static void json_filter_begin_array(json_builder_t *builder, const char *prefix,
                                    const char *name) {
    json_builder_add_comma(builder);
    if (!json_builder_ensure_space(builder, 128)) return;
    builder->buffer[builder->pos++] = '"';
    if (prefix && prefix[0]) {
        for (size_t i = 0; prefix[i]; i++) {
            if (!json_builder_ensure_space(builder, 1)) return;
            builder->buffer[builder->pos++] = prefix[i];
        }
    }
    json_builder_escape_string(builder, name);
    if (!json_builder_ensure_space(builder, 3)) return;
    builder->buffer[builder->pos++] = '"';
    builder->buffer[builder->pos++] = ':';
    builder->buffer[builder->pos++] = '[';
}

/* Append a JSON array of strings under `key`. */
static void json_filter_append_string_array(json_builder_t *builder, const char *key,
                                            char *const *values, size_t count) {
    json_filter_begin_array(builder, NULL, key);
    for (size_t i = 0; i < count; i++) {
        json_builder_append_string(builder, values[i]);
    }
    if (json_builder_ensure_space(builder, 1)) {
        builder->buffer[builder->pos++] = ']';
    }
}

/* Append a JSON array of integers under `key`. */
static void json_filter_append_int_array(json_builder_t *builder, const char *key,
                                         const int *values, size_t count) {
    json_filter_begin_array(builder, NULL, key);
    for (size_t i = 0; i < count; i++) {
        json_builder_append_number(builder, values[i]);
    }
    if (json_builder_ensure_space(builder, 1)) {
        builder->buffer[builder->pos++] = ']';
    }
}

char *json_serialize_filter(const filter_t *filter) {
    json_builder_t builder;
    char *out;
    size_t body_len;

    if (!filter) return NULL;

    json_builder_start(&builder);
    if (!builder.buffer) return NULL;

    /* The builder emits a JSON array ("[...]"); a filter is an object, so
     * the leading '[' becomes '{' and the body is closed with '}' instead
     * of ']'. The comma logic tolerates both brackets. */
    builder.buffer[0] = '{';

    if (filter->ids_count > 0) {
        json_filter_append_string_array(&builder, "ids", filter->ids, filter->ids_count);
    }
    if (filter->authors_count > 0) {
        json_filter_append_string_array(&builder, "authors", filter->authors,
                                        filter->authors_count);
    }
    if (filter->kinds_count > 0) {
        json_filter_append_int_array(&builder, "kinds", filter->kinds, filter->kinds_count);
    }
    /* Tag filters use the "#<name>" key form the parser reads. */
    for (size_t i = 0; i < filter->tags_count; i++) {
        const tag_t *tag = &filter->tags[i];
        if (!tag->elements || tag->count < 2 || !tag->elements[0]) continue;
        json_filter_begin_array(&builder, "#", tag->elements[0]);
        for (size_t j = 1; j < tag->count; j++) {
            json_builder_append_string(&builder, tag->elements[j]);
        }
        if (json_builder_ensure_space(&builder, 1)) {
            builder.buffer[builder.pos++] = ']';
        }
    }
    /* since/until of 0 mean "no bound" (the parser's default), so they are
     * omitted. limit is always emitted when non-negative: the parser
     * defaults it to 500, but an explicit "limit":0 means "no limit" and
     * would otherwise be lost. */
    if (filter->since != 0) {
        json_builder_object_key_number(&builder, "since", (long long) filter->since);
    }
    if (filter->until != 0) {
        json_builder_object_key_number(&builder, "until", (long long) filter->until);
    }
    if (filter->limit >= 0) {
        json_builder_object_key_number(&builder, "limit", filter->limit);
    }
    if (filter->search) {
        json_builder_object_key_string(&builder, "search", filter->search);
    }

    /* Close the object by hand: json_builder_finish() would append ']'. */
    body_len = builder.pos - 1; /* bytes after the leading bracket */
    out = (char *) malloc(body_len + 3); /* '{' + body + '}' + NUL */
    if (!out) {
        json_builder_free(&builder);
        return NULL;
    }
    out[0] = '{';
    memcpy(out + 1, builder.buffer + 1, body_len);
    out[body_len + 1] = '}';
    out[body_len + 2] = '\0';
    json_builder_free(&builder);
    return out;
}

bool json_parse_event(const char *json_str, event_t *event, char *reason, size_t reason_size) {
    struct mg_str json;
    struct mg_str tags;
    char *id, *pubkey, *content, *sig;
    double created_at, kind;
    if (!json_str || !event) return false;
    memset(event, 0, sizeof(*event));
    json = mg_str(json_str);
    id = mg_json_get_str(json, "$.id");
    pubkey = mg_json_get_str(json, "$.pubkey");
    /* Decode content with our own decoder (not mg_json_get_str): mongoose
     * truncates/NULLs on some valid escapes (BMP \uXXXX above U+00FF,
     * surrogate pairs, \/), which would corrupt or reject the event.
     * Differential-tested byte-identical to mg_json_get_str on all inputs
     * the latter handles. */
    content = NULL;
    {
        struct mg_str raw = mg_json_get_tok(json, "$.content");
        if (raw.buf && raw.len >= 2 && raw.buf[0] == '"') {
            char *dec = (char *)malloc(raw.len + 1);
            if (dec) {
                if (json_decode_string_token(raw.buf, raw.buf + raw.len,
                                             dec, raw.len + 1)) {
                    content = dec;
                } else {
                    free(dec);
                }
            }
        }
    }
    sig = mg_json_get_str(json, "$.sig");
    tags = mg_json_get_tok(json, "$.tags");
    /* Every structural check, in the order the flat condition used, but with
     * the reason attached: a publisher that is refused learns which limit it
     * hit instead of a generic "invalid event". */
    const char *why = NULL;
    if (!id || !pubkey || !content || !sig || !tags.buf) {
        why = "error: invalid event";
    } else if (strlen(id) != MAX_ID_SIZE || !is_lower_hex(id, MAX_ID_SIZE)) {
        why = "error: invalid event id";
    } else if (strlen(pubkey) != MAX_PUBKEY_SIZE || !is_lower_hex(pubkey, MAX_PUBKEY_SIZE)) {
        why = "error: invalid pubkey";
    } else if (strlen(sig) != MAX_SIG_SIZE || !is_lower_hex(sig, MAX_SIG_SIZE)) {
        why = "error: invalid signature";
    } else if (tags.len > MAX_TAGS_SIZE) {
        why = "error: tags too large";
    } else if (strlen(content) > MAX_CONTENT_SIZE) {
        why = "error: content too large";
    } else if (!mg_json_get_num(json, "$.created_at", &created_at) ||
               !mg_json_get_num(json, "$.kind", &kind) ||
               created_at != (double)(time_t)created_at || kind != (int)kind ||
               !validate_event_tags(tags)) {
        why = "error: invalid event";
    }
    if (why) {
        if (reason && reason_size > 0) snprintf(reason, reason_size, "%s", why);
        free(id); free(pubkey); free(content); free(sig);
        return false;
    }
    /* Lengths already validated above (`64/64/128`), use bounded copy so a
     * future caller bypass cannot overflow the fixed buffers. */
    snprintf(event->id, sizeof(event->id), "%s", id);
    snprintf(event->pubkey, sizeof(event->pubkey), "%s", pubkey);
    snprintf(event->sig, sizeof(event->sig), "%s", sig);
    event->created_at = (time_t) created_at;
    event->kind = (int) kind;
    event->content = content;
    event->content_len = strlen(content);
    event->tags_json = copy_json_value(tags.buf, tags.buf + tags.len);
    event->tags_json_len = tags.len;
    free(id); free(pubkey); free(sig);
    if (!event->tags_json) {
        event_release(event);
        return false;
    }
    return true;
}

/* json_extract_event_id - Copy the "id" field of an event payload.
 *
 * Returns true when the payload carried a well-formed id (exactly 64
 * lowercase hex characters) and copies it into out_id.
 *
 * The relay echoes this id in the OK it sends for a refused EVENT: NIP-01
 * requires an OK for every EVENT, so a publisher whose event the relay will
 * not accept (too large, malformed) learns why instead of waiting forever
 * for an OK that never comes.
 */
bool json_extract_event_id(const char *event_json, char *out_id, size_t out_id_size) {
    if (!event_json || !out_id || out_id_size < MAX_ID_SIZE + 1) return false;
    char *id = mg_json_get_str(mg_str(event_json), "$.id");
    if (!id) return false;
    bool usable = strlen(id) == MAX_ID_SIZE && is_lower_hex(id, MAX_ID_SIZE);
    if (usable) {
        memcpy(out_id, id, MAX_ID_SIZE);
        out_id[MAX_ID_SIZE] = '\0';
    }
    free(id);
    return usable;
}

/* escaped_length - Number of bytes json_builder_escape_string writes for s */
static size_t escaped_length(const char *s) {
    size_t n = 0;
    for (; s && *s; s++) {
        unsigned char c = (unsigned char) *s;
        if (c == '"' || c == '\\' || c == '\b' || c == '\f' ||
            c == '\n' || c == '\r' || c == '\t') {
            n += 2;
        } else if (c < 0x20) {
            n += 6;
        } else {
            n += 1;
        }
    }
    return n;
}

size_t json_serialized_event_size(const event_t *event) {
    if (!event) return 0;
    /* Mirror json_serialize_event() segment by segment:
     *   {"id":"<id>","pubkey":"<pubkey>","created_at":N,"kind":N,
     *    "tags":<tags>,"content":"<content>","sig":"<sig>"}
     * Each segment is: comma + '"<key>":' + quotes + value length. */
    char num[32];
    int written;

    size_t n = 1; /* '{' */
    n += 1 + 5 + 2 + escaped_length(event->id);           /* ,"id":"..." */
    n += 1 + 9 + 2 + escaped_length(event->pubkey);       /* ,"pubkey":"..." */
    written = snprintf(num, sizeof(num), "%lld", (long long) event->created_at);
    n += 1 + 13 + (size_t) (written > 0 ? written : 20);  /* "created_at": */
    written = snprintf(num, sizeof(num), "%d", event->kind);
    n += 1 + 7 + (size_t) (written > 0 ? written : 11);   /* "kind": */
    n += 1 + 7 + (event->tags_json ? event->tags_json_len : 4) - 1; /* "tags": or null; no separate comma after previous numeric field */
    n += 1 + 10 + 2 + escaped_length(event->content ? event->content : "");
    n += 1 + 6 + 2 + escaped_length(event->sig);          /* ,"sig":"..." */
    n += 1; /* '}' */
    return n;
}

void json_serialize_event(const event_t *event, json_builder_t *builder) {
    if (!event || !builder) return;
    
    json_builder_start_object(builder);
    json_builder_object_key_string(builder, "id", event->id);
    json_builder_object_key_string(builder, "pubkey", event->pubkey);
    json_builder_object_key_number(builder, "created_at", event->created_at);
    json_builder_object_key_number(builder, "kind", event->kind);
    json_builder_add_comma(builder);
    if (json_builder_ensure_space(builder, 7)) {
        memcpy(&builder->buffer[builder->pos], "\"tags\":", 7);
        builder->pos += 7;
    }
    if (event->tags_json && json_builder_ensure_space(builder, event->tags_json_len)) {
        memcpy(&builder->buffer[builder->pos], event->tags_json, event->tags_json_len);
        builder->pos += event->tags_json_len;
    } else {
        json_builder_append_null(builder);
    }
    json_builder_object_key_string(builder, "content", event->content ? event->content : "");
    json_builder_object_key_string(builder, "sig", event->sig);
    json_builder_end_object(builder);
}


char *json_builder_dup(json_builder_t *builder) {
    const char *tmp = json_builder_finish(builder);
    char *dup = NULL;
    size_t len = tmp ? strlen(tmp) : 0;
    if (tmp) {
        dup = (char *) malloc(len + 1);
        if (dup) memcpy(dup, tmp, len + 1);
    }
    /* Consumes the builder: the internal buffer is released either way,
     * making start/append/.../dup a leak-free lifecycle. */
    json_builder_free(builder);
    return dup;
}

void json_builder_free(json_builder_t *builder) {
    if (!builder) return;
    free(builder->buffer);
    builder->buffer = NULL;
    builder->cap = 0;
    builder->pos = 0;
}
