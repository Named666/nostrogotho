#ifndef JSON_UTIL_H_
#define JSON_UTIL_H_

#include <stddef.h>
#include <stdbool.h>
#include "nostrogotho.h"

/* ============================================================================
 * JSON Utilities for Nostr Protocol
 * 
 * Simple JSON parsing and generation for Nostr protocol messages.
 * Supports:
 *   - Parsing incoming JSON arrays (REQ, EVENT, etc.)
 *   - Generating outgoing JSON arrays (EVENT, OK, CLOSED, etc.)
 *   - Proper escaping of strings in JSON context
 * 
 * Not a general-purpose JSON library; designed specifically for Nostr.
 * ============================================================================ */

/* Maximum number of elements in a top-level JSON array */
#define MAX_JSON_ARRAY_ELEMENTS 128

/* Maximum length for a single JSON string value */
#define MAX_JSON_STRING_VALUE 65536

/* Initial capacity of json_builder_t's heap-backed buffer. Small on
 * purpose: the delivery path builds one builder per event, and a 64 KiB
 * first allocation cost 64 KiB of fresh pages per event -- the dominant
 * cost of serving a feed. The builder grows on demand (doubling), so any
 * accepted event is still rendered in full: NIP-02 follow lists with
 * thousands of entries (hundreds of KiB of tags) serialize without
 * degrading to "tags":null. */
#define JSON_BUILDER_BUFFER_SIZE 4096

/* ============================================================================
 * JSON Value Types
 * ============================================================================ */

typedef enum {
    JSON_TYPE_NULL,
    JSON_TYPE_BOOL,
    JSON_TYPE_NUMBER,
    JSON_TYPE_STRING,
    JSON_TYPE_ARRAY,
    JSON_TYPE_OBJECT,
} json_type_t;

/* Represents a single JSON value in an array */
typedef struct {
    json_type_t type;
    union {
        bool bool_val;
        long long number_val;
        /* For strings, arrays and objects this is malloc'd JSON text. */
        char *string_val;
    } value;
} json_value_t;

/* ============================================================================
 * JSON Array Parser
 * 
 * Parse incoming Nostr protocol messages which are always JSON arrays.
 * Example: ["REQ", "sub-123", {"kinds": [1, 2, 3]}]
 * ============================================================================ */

/* Parse a JSON array from a string
 * 
 * Args:
 *   json_str - Input JSON string
 *   values - Output array for parsed values (caller allocated)
 *   max_values - Size of values array
 * 
 * Returns: Number of values parsed (0-max_values), or 0 on error
 * 
 * Note: Caller must call json_array_free() to clean up string values
 */
size_t json_array_parse(const char *json_str, json_value_t *values, size_t max_values);

/* Bounded substring search on a Mongoose string view (which is not
 * NUL-terminated, so strstr does not apply). Forward-declared to keep this
 * header free of the Mongoose include; callers pass views obtained from
 * Mongoose or json_util parsing. */
struct mg_str;
bool mg_str_contains(struct mg_str haystack, const char *needle);

/* Free all string values in a parsed JSON array
 * 
 * Args:
 *   values - Array of parsed JSON values
 *   count - Number of values in array
 */
void json_array_free(json_value_t *values, size_t count);

/* Get string value from parsed JSON array
 * 
 * Args:
 *   values - Array of parsed JSON values
 *   count - Number of values in array
 *   index - Index to access
 * 
 * Returns: String value or NULL if index out of range or not a string
 */
const char *json_array_get_string(const json_value_t *values, size_t count, size_t index);

/* Get number value from parsed JSON array
 * 
 * Args:
 *   values - Array of parsed JSON values
 *   count - Number of values in array
 *   index - Index to access
 *   out - Output pointer for value
 * 
 * Returns: true if value exists and is a number, false otherwise
 */
bool json_array_get_number(const json_value_t *values, size_t count, size_t index, long long *out);

/* ============================================================================
 * JSON Array Builder
 * 
 * Build outgoing Nostr protocol messages as JSON arrays.
 * Example: ["EVENT", "sub-123", {"id": "...", "pubkey": "...", ...}]
 * ============================================================================ */

/* An in-progress JSON array being built. The buffer is heap-backed and
 * grows as needed; it is owned by the builder -- json_builder_dup()
 * consumes (frees) it after copying the result, json_builder_free()
 * releases it when a build is abandoned. */
typedef struct {
    char *buffer;
    size_t cap;   /* allocated bytes */
    size_t pos;   /* used bytes */
} json_builder_t;

/* Start building a new JSON array
 * 
 * Args: builder - Uninitialized builder structure
 */
void json_builder_start(json_builder_t *builder);

/* Append a null value
 * 
 * Args: builder - Builder being constructed
 */
void json_builder_append_null(json_builder_t *builder);

/* Append a boolean value
 * 
 * Args:
 *   builder - Builder being constructed
 *   value - Boolean value to append
 */
void json_builder_append_bool(json_builder_t *builder, bool value);

/* Append a number value
 * 
 * Args:
 *   builder - Builder being constructed
 *   value - Number to append
 */
void json_builder_append_number(json_builder_t *builder, long long value);

/* Append a string value (properly escaped for JSON)
 * 
 * Args:
 *   builder - Builder being constructed
 *   value - String to append (must not be NULL)
 * 
 * Escapes: ", \, /, \b, \f, \n, \r, \t, and control characters
 */
void json_builder_append_string(json_builder_t *builder, const char *value);

/* Append pre-serialized JSON text without quoting or escaping.
 *
 * Args:
 *   builder - Builder being constructed
 *   json - Already-valid JSON text (borrowed, must not be NULL)
 *   len - Bytes to copy from json
 *
 * The broadcast path serializes an event object once and reuses the bytes
 * for every subscriber; only the ["EVENT", sub-id, ...] envelope differs.
 */
void json_builder_append_raw(json_builder_t *builder, const char *json, size_t len);

/* Start a nested array
 * 
 * Args: builder - Builder being constructed
 */
void json_builder_start_array(json_builder_t *builder);

/* End a nested array
 * 
 * Args: builder - Builder being constructed
 */
void json_builder_end_array(json_builder_t *builder);

/* Start a nested object
 * 
 * Args: builder - Builder being constructed
 */
void json_builder_start_object(json_builder_t *builder);

/* Add an object key-value pair (key must be ASCII identifier)
 * 
 * Args:
 *   builder - Builder being constructed
 *   key - Object key (must be valid identifier)
 *   value - Value to set (properly escaped)
 */
void json_builder_object_key_string(json_builder_t *builder, const char *key, const char *value);

/* Add an object key-number pair
 * 
 * Args:
 *   builder - Builder being constructed
 *   key - Object key
 *   value - Number value
 */
void json_builder_object_key_number(json_builder_t *builder, const char *key, long long value);

/* Add an object key-boolean pair
 * 
 * Args:
 *   builder - Builder being constructed
 *   key - Object key
 *   value - Boolean value
 */
void json_builder_object_key_bool(json_builder_t *builder, const char *key, bool value);

/* Start a nested object as a value (for key-object pairs)
 * 
 * Args:
 *   builder - Builder being constructed
 *   key - Object key
 */
void json_builder_object_start_nested(json_builder_t *builder, const char *key);

/* End nested object
 * 
 * Args: builder - Builder being constructed
 */
void json_builder_end_object(json_builder_t *builder);

/* Finish building and get the result
 * 
 * Args: builder - Completed builder
 * 
 * Returns: Pointer to built JSON string (valid until next builder operation)
 */
const char *json_builder_finish(json_builder_t *builder);

/* Duplicate finished builder output onto the heap (caller frees the copy).
 * Shared by NIP-45/NIP-67/protocol to avoid triplicated malloc+strcpy.
 *
 * CONSUMES the builder: the internal heap buffer is released either way,
 * so a builder handed to dup() needs no further cleanup. */
char *json_builder_dup(json_builder_t *builder);

/* Release the internal heap buffer without producing output. Use when a
 * build is abandoned mid-way instead of json_builder_dup(). */
void json_builder_free(json_builder_t *builder);

/* ============================================================================
 * Filter Parsing
 * 
 * Parse filter objects from incoming REQ/COUNT messages.
 * A filter is a JSON object with constraints on events.
 * ============================================================================ */

/* Parse a single filter object from JSON
 *
 * Args:
 *   json_str - JSON object string (e.g., from array element)
 *   filter - Output filter structure to populate
 *
 * Returns: true on success, false on parse error or memory allocation failure
 *
 * Note: This populates the filter structure; caller is responsible for
 *       releasing the owned fields via filter_release()
 */
bool json_parse_filter(const char *json_str, filter_t *filter);

/* Serialize a filter back to a JSON object string.
 *
 * The exact inverse of json_parse_filter(): the output re-parses into an
 * equivalent filter (same ids/authors/kinds/#tags/since/until/limit/search).
 * Absent criteria are omitted; `limit` is always emitted because 0 means
 * "no limit" and dropping it would silently restore the parser's default
 * of 500.
 *
 * Args:
 *   filter - filter to serialize (NULL-safe)
 *
 * Returns: malloc'd JSON object string (caller frees), or NULL on failure
 */
char *json_serialize_filter(const filter_t *filter);

/* Decode a raw JSON string token (including surrounding quotes) with full
 * escape support (short forms, \/, \uXXXX incl. surrogate pairs as UTF-8).
 * Fallback for inputs mongoose's decoder rejects; see json_util.c.
 * Returns nonzero on success (out_pos+1, so empty strings succeed), 0 on
 * malformed input / overflow. */
size_t json_decode_string_token(const char *start, const char *end, char *dst,
                                size_t dstsz);

/* Parse event object from JSON
 *
 * Args:
 *   json_str - JSON object string
 *   event - Output event structure to populate
 *   reason - Optional buffer for the refusal reason (may be NULL)
 *   reason_size - Size of the reason buffer
 *
 * Returns: true on success, false on parse error
 *
 * On failure the reason buffer holds why the event was refused ("error:
 * tags too large", "error: invalid event id", ...), so the relay can tell
 * the publisher which limit it hit.
 *
 * Note: This populates the event structure; caller is responsible for
 *       freeing via event_free()
 */
bool json_parse_event(const char *json_str, event_t *event, char *reason, size_t reason_size);

/* Copy the "id" field of an event payload into out_id.
 *
 * Returns true when the payload carried a well-formed id (exactly 64
 * lowercase hex characters). The relay echoes that id in the OK it sends
 * for a refused EVENT, so a publisher whose event the relay rejects (too
 * large, malformed) gets an answer instead of silence.
 */
bool json_extract_event_id(const char *event_json, char *out_id, size_t out_id_size);

/* ============================================================================
 * Event Serialization
 * 
 * Convert event_t structures to JSON for transmission.
 * ============================================================================ */

/* Serialize an event to JSON
 *
 * Args:
 *   event - Event to serialize
 *   builder - JSON builder to append to
 */
void json_serialize_event(const event_t *event, json_builder_t *builder);

/* Exact size in bytes json_serialize_event() writes for this event
 * (excluding the enclosing ["EVENT", sub, ...] wrapper).
 *
 * Callers can use this to reserve an exact output buffer, or in tests to
 * prove the serializer never writes beyond what it advertises. Since the
 * builder grows on demand, serialization can no longer fail a size
 * budget; validation caps (MAX_EVENT_SERIALIZED_SIZE) bound input size.
 */
size_t json_serialized_event_size(const event_t *event);

#endif /* JSON_UTIL_H_ */
