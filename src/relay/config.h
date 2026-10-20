#ifndef RELAY_CONFIG_H_
#define RELAY_CONFIG_H_

#include <stdbool.h>
#include <stddef.h>
#include <time.h>
#include "storage.h"
#include "log.h"

/* ============================================================================
 * RELAY_CONFIG.H - Single Authoritative Relay Configuration
 *
 * This structure contains all relay configuration options. It is the single
 * source of truth for configuration across the entire codebase.
 *
 * OWNERSHIP: string fields are fixed-size buffers OWNED by the struct
 * (snprintf copies, never borrowed argv/env pointers), so configs survive
 * reload and outlive their source. `storage` is runtime state, never loaded
 * from file. NIPs read config read-only in lifecycle init.
 * ============================================================================ */

/* Single authoritative configuration. Field names are canonical; NIP-11
 * renders them under its own wire-key names (see nip11_lifecycle_init).
 * No legacy aliases: every limit is set in relay_config_init and enforced
 * from this struct. File keys nest (limits.*, hot_reload.*) and
 * are flattened into this struct by relay_config_load() — see CONFIG_PLAN.md.
 *
 * Authentication (NIP-42) is always on: unauthenticated EVENT writes are
 * rejected and DM queries require an authenticated participant. There are
 * no nip42.* toggles — an open relay is not a supported configuration. */
typedef struct {
    char database_path[1024];
    int port;
    char service_url[256];
    int verbosity; /* log_verbosity_t 0-3; replaces lossy bool debug_logging */
    int min_pow_difficulty;
    time_t created_at_lower_limit;
    time_t created_at_upper_limit;
    int max_ws_message_length;
    int max_event_content_length;
    int max_event_tags;
    int max_subscriptions_per_connection;
    int max_filters_per_subscription;
    int max_subscription_id_length;
    int max_query_limit;
    bool hot_reload_enabled;
    char hot_reload_module_path[1024];
    /* Write-behind event cache bounds (0 = compiled default). */
    int cache_capacity;
    int cache_flush_ms;
    int cache_flush_batch;
    /* OK coalescing (0 = compiled default). */
    int ok_batch_size;
    int ok_batch_timeout_us;
    /* Durability (default: true): false = ack after cache-append (50ms
     * loss window), true = ack after flush commits (adds up to 50ms
     * latency). */
    bool durable_writes;
    /* Worker threads (0 = disabled, single-threaded loop path).
     * validation_workers: crypto-only EVENT validation pool (bounds +
     *   id + Schnorr). Suggested: CPU count - 1. 0 keeps the loop path.
     * fanout_workers: live-broadcast match+serialize worker (0/1).
     *   1 hands frames back to the loop for veto+send. */
    int threads_validation_workers;
    int threads_fanout_workers;
    storage_context_t *storage;
} relay_config_t;

/* Initialize relay configuration with defaults */
void relay_config_init(relay_config_t *config);

/* Validate a fully-assembled config. Returns true when valid; on failure
 * writes a human-readable reason (e.g. "port: must be 1-65535"). */
bool relay_config_validate(const relay_config_t *config, char *err, size_t errsz);

/* Default validation pool size (CPUs - 1, min 1). Used by init and by
 * write_defaults so fresh configs record this machine's default. */
int relay_config_default_validation_workers(void);

/* Load config.json over defaults. Unknown keys are ignored (warns);
 * wrong-type values are hard errors. Precedence handled by caller:
 * defaults < file < env < CLI. */
bool relay_config_load(const char *path, relay_config_t *config, char *err, size_t errsz);

/* Write a default config.json. Never overwrites: fails if path exists. */
bool relay_config_write_defaults(const char *path);

/* Report unknown keys in path (warn level). Called by main() after log
 * verbosity is set; kept out of relay_config_load() so early warnings
 * aren't swallowed by the default-quiet logger. */
void relay_config_warn_unknown(const char *path);

#endif /* RELAY_CONFIG_H_ */