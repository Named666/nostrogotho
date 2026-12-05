#ifndef JSON_LITE_H_
#define JSON_LITE_H_

/* ============================================================================
 * json_lite - tiny, dependency-free JSON token scanner (MIT, in-tree).
 *
 * Small allocation-free JSON scanner used across the relay, so the relay
 * core no longer depends on GPL code. Semantics intentionally mirror the
 * previous helpers:
 *   - jl_next(obj, ofs, &key, &val): iterate an object or array. Start with
 *     ofs = 0; returns the next offset or 0 when done/invalid. For arrays
 *     key = {NULL,0}; for objects key is the raw (quoted) key token.
 *   - jl_get(json, path, &len): locate the token at "$", "$.name" or
 *     "$[N]" (one level, top-level only). Returns offset or -1.
 *   - jl_get_tok / jl_get_str / jl_get_num: typed accessors. jl_get_str
 *     returns a malloc'd, unescaped UTF-8 string (handles \uXXXX and
 *     surrogate pairs) or NULL if the token is not a string.
 *
 * Contract: pure; no globals, thread-safe. jstr_t values borrow the
 * caller's buffer (no NUL needed) and stay valid as long as it does. Only
 * jl_get_str allocates (caller frees). Malformed input yields 0 / -1 /
 * NULL, never reads past len.
 * ============================================================================ */

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    const char *buf;
    size_t len;
} jstr_t;

jstr_t jl_str(const char *s);
jstr_t jl_str_n(const char *s, size_t n);

/* Length of the JSON value starting at s[0] (skips nothing); 0 if invalid. */
size_t jl_value_len(const char *s, size_t n);

/* Strict RFC 8259 check of a whole document: exactly one value (any
 * type), optional surrounding whitespace, nesting at most 64 deep. The
 * scanner functions below are lenient; call this first on untrusted input
 * that must be rejected when malformed. */
bool jl_valid(const char *s, size_t n);

size_t jl_next(jstr_t obj, size_t ofs, jstr_t *key, jstr_t *val);
int jl_get(jstr_t json, const char *path, int *toklen);
jstr_t jl_get_tok(jstr_t json, const char *path);
char *jl_get_str(jstr_t json, const char *path);
bool jl_get_num(jstr_t json, const char *path, double *v);

/* Unescape a quoted JSON string token into a malloc'd C string. */
char *jl_unquote(jstr_t tok);
/* Decode quoted string token into out (>= tok.len bytes). false = not a
 * valid string token (*out_len untouched). */
bool jl_unescape(jstr_t tok, char *out, size_t *out_len);
/* Compare a quoted string token with s without allocating (common case). */
bool jl_tok_eq(jstr_t tok, const char *s);

#endif /* JSON_LITE_H_ */
