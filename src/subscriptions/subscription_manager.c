#include "subscription_manager.h"
#include "runtime/threadsync.h"
#include "nostrogotho.h"
#include "storage.h"
#include "event_cache.h"
#include "json_util.h"
#include "protocol/tag_iter.h"
#include "protocol/event_tags.h"
#include "nips/nip_capability.h"
#include "protocol/protocol.h"
#include "log.h"
#include <mongoose.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* mg_str_contains() is shared from json_util.h. */

/* ============================================================================
 * Single stored-query path using the unified storage API
 * (NOSTR_EVENT_STORAGE_SPEC.md). All REQ/COUNT history queries go through
 * query_with_new_api below via filter_to_scope. There is no legacy SQL
 * LIKE filter path: the old query_context/query_sender frame-reparse
 * pipeline was deleted. Live broadcasts use matches_filter (same OR/AND
 * tag semantics as build_where_clause) in match_and_deliver.
 * ============================================================================ */

/* Convert filter_t to storage_event_scope_t.
 * Single translation for the unified query path. Tag values for one name
 * are stored flat; build_where_clause groups them by name (OR within a
 * name, AND across names) to match matches_filter semantics. */
static void filter_to_scope(const filter_t *filter, storage_event_scope_t *scope) {
    memset(scope, 0, sizeof(*scope));
    
    if (filter->ids_count > 0) {
        scope->ids = (const char **)filter->ids;
        scope->ids_count = filter->ids_count;
    }
    if (filter->authors_count > 0) {
        scope->pubkeys = (const char **)filter->authors;
        scope->pubkeys_count = filter->authors_count;
    }
    if (filter->kinds_count > 0) {
        scope->kinds = filter->kinds;
        scope->kinds_count = filter->kinds_count;
    }
    
    /* Tag filters: convert #e, #p, #a tags to tag_names/tag_values arrays */
    if (filter->tags_count > 0) {
        /* Count total tag values across all tags */
        size_t total_values = 0;
        for (size_t i = 0; i < filter->tags_count; i++) {
            total_values += filter->tags[i].count - 1;  /* -1 for tag name */
        }
        
        if (total_values > 0) {
            scope->tag_names = (const char **)malloc(total_values * sizeof(char *));
            scope->tag_values = (const char **)malloc(total_values * sizeof(char *));
            if (scope->tag_names && scope->tag_values) {
                size_t idx = 0;
                for (size_t i = 0; i < filter->tags_count; i++) {
                    const tag_t *tag = &filter->tags[i];
                    for (size_t v = 1; v < tag->count; v++) {
                        scope->tag_names[idx] = tag->elements[0];
                        scope->tag_values[idx] = tag->elements[v];
                        idx++;
                    }
                }
                scope->tag_count = total_values;
            }
        }
    }
    
    if (filter->since > 0) {
        scope->has_created_at_at_or_after = true;
        scope->created_at_at_or_after = filter->since;
    }
    if (filter->until > 0) {
        scope->has_created_at_at_or_before = true;
        scope->created_at_at_or_before = filter->until;
    }
    
    if (filter->limit > 0) {
        scope->limit = filter->limit;
    }

    /* NIP-50 search term: match against event content */
    if (filter->search && filter->search[0]) {
        scope->search = filter->search;
    }
}

static void free_scope_tags(storage_event_scope_t *scope) {
    if (scope->tag_names) {
        free((void *)scope->tag_names);
        scope->tag_names = NULL;
    }
    if (scope->tag_values) {
        free((void *)scope->tag_values);
        scope->tag_values = NULL;
    }
    scope->tag_count = 0;
}

/* Query context removed: legacy frame-reparse pipeline deleted. */

/* ============================================================================
 * Event id set (query deduplication)
 * ============================================================================
 *
 * The cache and the storage can hold the same event, so a query has to
 * deduplicate its results. Comparing every candidate against every id
 * already seen is O(n^2): a 500-event page spent milliseconds in strcmp
 * alone, which is a large share of the latency of a follow feed. The ids
 * are 64-char hex, so their leading bytes hash them.
 */
typedef struct {
    char **slots;  /* NULL = empty, else an owned id */
    size_t mask;   /* capacity - 1 */
    size_t count;
} id_set_t;

static void id_set_init(id_set_t *set, size_t capacity_hint) {
    size_t slots = 64;
    while (slots < capacity_hint * 2) slots *= 2;
    set->slots = (char **)calloc(slots, sizeof(char *));
    set->mask = set->slots ? slots - 1 : 0;
    set->count = 0;
}

static uint64_t id_hash(const char *id) {
    uint64_t low, high;
    memcpy(&low, id, 8);
    memcpy(&high, id + 8, 8);
    uint64_t h = low ^ (high * 0x9E3779B97F4A7C15ULL);
    h ^= h >> 29;
    h *= 0xBF58476D1CE4E5B9ULL;
    h ^= h >> 32;
    return h;
}

/* id_set_grow - Double the table and rehash. */
static void id_set_grow(id_set_t *set) {
    size_t new_slots = (set->mask + 1) * 2;
    char **slots = (char **)calloc(new_slots, sizeof(char *));
    if (!slots) return; /* OOM: keep the current table */
    for (size_t i = 0; i <= set->mask; i++) {
        if (!set->slots[i]) continue;
        size_t slot = (size_t)id_hash(set->slots[i]) & (new_slots - 1);
        while (slots[slot]) slot = (slot + 1) & (new_slots - 1);
        slots[slot] = set->slots[i];
    }
    free(set->slots);
    set->slots = slots;
    set->mask = new_slots - 1;
}

/* id_set_contains - Is this id already in the set? */
static bool id_set_contains(const id_set_t *set, const char *id) {
    if (!set->slots || !id) return false;
    size_t slot = (size_t)id_hash(id) & set->mask;
    /* Bounded probe: the table is kept under half full, so this always
     * finds a free slot; the bound only matters if a growth failed. */
    for (size_t probed = 0; probed <= set->mask; probed++) {
        if (!set->slots[slot]) return false;
        if (strcmp(set->slots[slot], id) == 0) return true;
        slot = (slot + 1) & set->mask;
    }
    return false;
}

/* id_set_add - Record an id. Ownership of the copy stays with the set. */
static void id_set_add(id_set_t *set, const char *id) {
    if (!set->slots || !id) return;
    /* Keep the table at most half full: a full table would make the probe
     * loop spin forever. */
    if ((set->count + 1) * 2 > set->mask + 1) id_set_grow(set);
    if (!set->slots) return;
    size_t slot = (size_t)id_hash(id) & set->mask;
    for (size_t probed = 0; probed <= set->mask; probed++) {
        if (!set->slots[slot]) {
            set->slots[slot] = strdup(id);
            if (set->slots[slot]) set->count++;
            return;
        }
        if (strcmp(set->slots[slot], id) == 0) return;
        slot = (slot + 1) & set->mask;
    }
}

static void id_set_free(id_set_t *set) {
    if (!set->slots) return;
    for (size_t i = 0; i <= set->mask; i++) free(set->slots[i]);
    free(set->slots);
    set->slots = NULL;
    set->mask = 0;
    set->count = 0;
}

/* Single in-memory matcher shared by live delivery and stored-query
 * verification. OR within each field (ids/authors/kinds/tag values for one
 * name), AND across fields and across distinct tag names. */
static bool matches_filter(const filter_t *filter, const event_t *event);

/* Query using new unified storage API */
/* BORROWS filters - does NOT take ownership. Filters owned by caller (subscription_manager or protocol_message). */
static bool query_with_new_api(subscription_manager_t *manager,
                               storage_context_t *storage,
                               event_cache_t *event_cache,
                               connection_id_t connection_id,
                               const char *sub,
                               filter_t *filters,  /* BORROWED */
                               size_t filters_count,
                               bool do_count,
                               void (*send_json)(connection_id_t connection_id, const char *),
                               bool (*can_deliver)(const event_t *, connection_id_t, void *),
                               void *can_deliver_ctx,
                               char *(*build_eose)(const char *sub, bool has_more, bool auth_hint, void *ctx),
                               char *(*build_count)(const char *sub, unsigned long count, void *ctx),
                               bool (*needs_auth_hint)(const filter_t *filters,
                                                       size_t filters_count,
                                                       connection_id_t connection_id,
                                                       void *ctx),
                               void (*send_auth_challenge)(connection_id_t connection_id,
                                                           void *ctx),
                               void *protocol_response_ctx) {
    if (!manager || !storage || !connection_id || !sub || !filters || filters_count == 0 || !send_json) return false;

    log_debug("SUBSCRIPTION", "QUERY", "ENTRY sub=%s filters=%zu do_count=%d filters_ptr=%p (BORROWED)", 
              sub, filters_count, do_count, (void*)filters);

    /* connection_id is already resolved by caller */
    connection_id_t conn_id = connection_id;

    bool success = true;
    size_t total_count = 0;
    bool has_more = false;

    if (do_count) {
        /* COUNT: union count across filters (OR semantics). Storage scopes
         * cannot express cross-filter OR, so materialize IDs per filter and
         * deduplicate. Sums would double-count events matching 2+ filters. */
        id_set_t seen;
        id_set_init(&seen, 64);
        for (size_t f = 0; f < filters_count; f++) {
            storage_event_scope_t scope = {0};
            filter_to_scope(&filters[f], &scope);

            event_t **events = NULL;
            size_t count = 0;
            /* COUNT via find + in-memory verify so search/tag semantics
             * match REQ exactly (single matcher: matches_filter). */
            if (storage->find_events(&scope, &events, &count)) {
                for (size_t i = 0; i < count; i++) {
                    bool ok_filter = matches_filter(&filters[f], events[i]);
                    bool allowed = true;
                    if (ok_filter && can_deliver) {
                        allowed = can_deliver(events[i], conn_id, can_deliver_ctx);
                    }
                    if (ok_filter && allowed && !id_set_contains(&seen, events[i]->id)) {
                        id_set_add(&seen, events[i]->id);
                    }
                    event_free(events[i]);
                }
                free(events);
            }
            
            /* Also scan event cache for matching events. A COUNT has no
             * page limit of its own, so the whole cache counts here: the
             * storage half is capped by the filter's limit (500), and the
             * cache is what lifts the count past that. The REQ path
             * scans only the unflushed tail (the storage query covers
             * the rest) because a REQ is a page, not a total. */
            if (event_cache) {
                event_t **cache_events = event_cache_scan_matches(
                    event_cache, &filters[f], 0, &count);
                if (cache_events) {
                    for (size_t i = 0; i < count; i++) {
                        bool ok_filter = matches_filter(&filters[f], cache_events[i]);
                        bool allowed = true;
                        if (ok_filter && can_deliver) {
                            allowed = can_deliver(cache_events[i], conn_id, can_deliver_ctx);
                        }
                        if (ok_filter && allowed && !id_set_contains(&seen, cache_events[i]->id)) {
                            id_set_add(&seen, cache_events[i]->id);
                        }
                        event_free(cache_events[i]);
                    }
                    free(cache_events);
                }
            }
            
            free_scope_tags(&scope);
        }
        total_count = seen.count;
        id_set_free(&seen);
    } else {
        /* REQ: find events for each filter (OR semantics), deduplicated.
         * Storage is the single query path; matches_filter re-verifies each
         * row so `search` (not in scope) and any scope gap use the same
         * semantics as live delivery. */
        int limit = 500;
        if (filters[0].limit > 0 && filters[0].limit < limit) limit = filters[0].limit;

        int sent_count = 0;
        id_set_t seen;
        id_set_init(&seen, (size_t)limit + 1);

        for (size_t f = 0; f < filters_count && !has_more; f++) {
            storage_event_scope_t scope = {0};
            filter_to_scope(&filters[f], &scope);

            /* Fetch limit+1 to detect has_more */
            scope.limit = (size_t)limit + 1;

            /* First, scan event cache (newest-first): only the events the
             * storage does not have yet, the storage query covers the rest. */
            if (event_cache) {
                size_t cache_count = 0;
                event_t **cache_events = event_cache_scan_matches(
                    event_cache, &filters[f], event_cache_persisted_seq(event_cache), &cache_count);
                if (cache_events) {
                    log_debug("SUBSCRIPTION", "QUERY", "filter[%zu] cache found %zu events", f, cache_count);
                    for (size_t i = 0; i < cache_count && !has_more; i++) {
                        event_t *ev = cache_events[i];
                        if (id_set_contains(&seen, ev->id)) { event_free(ev); continue; }
                        if (!matches_filter(&filters[f], ev)) { event_free(ev); continue; }
                        if (sent_count >= limit) {
                            has_more = true;
                            event_free(ev);
                            break;
                        }

                        /* Check delivery policy */
                        bool allowed = true;
                        if (can_deliver) {
                            allowed = can_deliver(ev, conn_id, can_deliver_ctx);
                        }

                        if (allowed) {
                            id_set_add(&seen, ev->id);
                            /* Build JSON event and send */
                            json_builder_t builder;
                            json_builder_start(&builder);
                            json_builder_append_string(&builder, "EVENT");
                            json_builder_append_string(&builder, sub);
                            json_serialize_event(ev, &builder);
                            send_json(conn_id, json_builder_finish(&builder));
                            json_builder_free(&builder);
                            sent_count++;
                        }
                        event_free(ev);
                    }
                    free(cache_events);
                }
            }

            /* Then scan storage */
            event_t **events = NULL;
            size_t count = 0;
            if (storage->find_events(&scope, &events, &count)) {
                log_debug("SUBSCRIPTION", "QUERY", "filter[%zu] storage found %zu events", f, count);
                for (size_t i = 0; i < count && !has_more; i++) {
                    event_t *ev = events[i];
                    if (id_set_contains(&seen, ev->id)) { event_free(ev); continue; }
                    if (!matches_filter(&filters[f], ev)) { event_free(ev); continue; }
                    if (sent_count >= limit) {
                        has_more = true;
                        event_free(ev);
                        break;
                    }

                    /* Check delivery policy */
                    bool allowed = true;
                    if (can_deliver) {
                        allowed = can_deliver(ev, conn_id, can_deliver_ctx);
                    }

                    if (allowed) {
                        id_set_add(&seen, ev->id);
                        /* Build JSON event and send */
                        json_builder_t builder;
                        json_builder_start(&builder);
                        json_builder_append_string(&builder, "EVENT");
                        json_builder_append_string(&builder, sub);
                        json_serialize_event(ev, &builder);
                        send_json(conn_id, json_builder_finish(&builder));
                        json_builder_free(&builder);
                        sent_count++;
                    }
                    /* event_free() - storage_find_events TRANSFERS ownership of returned events to caller */
                    event_free(ev);
                }
                free(events);
            }
            free_scope_tags(&scope);
        }
        id_set_free(&seen);
        has_more = has_more;
        total_count = (size_t)sent_count;
    }

    if (!success) {
        log_debug("SUBSCRIPTION", "QUERY", "FAILED");
        return false;
    }

    /* Send EOSE for REQ or COUNT response for COUNT */
    if (!do_count) {
        bool auth_hint = false;
        if (needs_auth_hint) {
            auth_hint = needs_auth_hint(filters, filters_count,
                                        conn_id,
                                        protocol_response_ctx);
            if (auth_hint && send_auth_challenge) {
                send_auth_challenge(conn_id,
                                    protocol_response_ctx);
            }
        }
        if (build_eose) {
            char *eose = build_eose(sub, has_more, auth_hint, protocol_response_ctx);
            if (eose) {
                send_json(conn_id, eose);
                free(eose);
            }
        } else {
            char *eose = protocol_serialize_eose(sub, has_more, auth_hint);
            if (eose) {
                send_json(conn_id, eose);
                free(eose);
            }
        }
    } else {
        if (build_count) {
            char *count_resp = build_count(sub, (unsigned long)total_count, protocol_response_ctx);
            if (count_resp) {
                send_json(conn_id, count_resp);
                free(count_resp);
            }
        } else {
            char *count_resp = protocol_serialize_count(sub, (unsigned long)total_count);
            if (count_resp) {
                send_json(conn_id, count_resp);
                free(count_resp);
            }
        }
    }

    log_debug("SUBSCRIPTION", "QUERY", "END sub=%s sent=%zu has_more=%d", sub, total_count, has_more);

    return true;
}

/* ============================================================================
 * SUBSCRIPTION_MANAGER.C - Subscription Lifecycle Implementation
 * ============================================================================ */

typedef struct subscription {
    connection_id_t connection_id;
    char *id;
    filter_t *filters;
    size_t filters_count;
    struct subscription *next;
    /* Cached filter metadata for fast rejection */
    bool has_authors_filter;
    bool has_kinds_filter;
    bool has_since_filter;
    bool has_until_filter;
    /* Delivery generation that last marked this subscription as an index
     * candidate (see match_and_deliver). Zero means never marked. */
    unsigned visit_mark;
} subscription_t;

/* Subscription index entry for fast pubkey/kind lookup.
 * pubkey borrows the filter string (owned by sub); entry lifetime is
 * bounded by the subscription's, removed in close/remove_connection. */
typedef struct sub_index_entry {
    const char *pubkey;
    int kind;
    bool is_pubkey_entry;
    subscription_t *sub;
    struct sub_index_entry *next;
} sub_index_entry_t;

struct subscription_manager {
    /* Lock guards subscriptions + pubkey/kind indexes + deliver_gen/
     * visit_mark against the fanout worker's match_collect. Mutations
     * (create/close/remove) and match walks take it; stored queries never
     * touch these lists and stay lock-free. Single fanout worker + loop
     * means no contention in practice. */
    rmutex_t lock;
    subscription_t *subscriptions;
    /* Index: pubkey -> list of subscriptions */
    sub_index_entry_t *pubkey_index;
    /* Index: kind -> list of subscriptions */
    sub_index_entry_t *kind_index;
    /* Delivery generation for index candidate marking (see
     * match_and_deliver). Bumped per broadcast; subscriptions stamped with
     * the current generation are index candidates for this event. */
    unsigned deliver_gen;
    size_t max_subscriptions_per_connection;
    size_t max_filters_per_subscription;
    size_t max_subscription_id_length;
};

/* Cache per-subscription filter metadata for the fast-reject path. */
static void cache_filter_metadata(subscription_t *sub) {
    size_t i;
    if (!sub) return;
    sub->has_authors_filter = false;
    sub->has_kinds_filter = false;
    sub->has_since_filter = false;
    sub->has_until_filter = false;
    for (i = 0; i < sub->filters_count; i++) {
        if (sub->filters[i].authors_count > 0) sub->has_authors_filter = true;
        if (sub->filters[i].kinds_count > 0) sub->has_kinds_filter = true;
        if (sub->filters[i].since != 0) sub->has_since_filter = true;
        if (sub->filters[i].until != 0) sub->has_until_filter = true;
    }
}

/* Index a subscription by author prefix and kind. Entries borrow filter
 * strings; they are removed when the subscription closes. */
static void sub_index_add(subscription_manager_t *manager, subscription_t *sub) {
    size_t f, a, k;
    if (!manager || !sub) return;
    for (f = 0; f < sub->filters_count; f++) {
        for (a = 0; a < sub->filters[f].authors_count; a++) {
            sub_index_entry_t *e = (sub_index_entry_t *)calloc(1, sizeof(*e));
            if (!e) return;
            e->pubkey = sub->filters[f].authors[a];
            e->kind = 0;
            e->is_pubkey_entry = true;
            e->sub = sub;
            e->next = manager->pubkey_index;
            manager->pubkey_index = e;
        }
        for (k = 0; k < sub->filters[f].kinds_count; k++) {
            sub_index_entry_t *e = (sub_index_entry_t *)calloc(1, sizeof(*e));
            if (!e) return;
            e->pubkey = NULL;
            e->kind = sub->filters[f].kinds[k];
            e->is_pubkey_entry = false;
            e->sub = sub;
            e->next = manager->kind_index;
            manager->kind_index = e;
        }
    }
}

/* Remove every index entry pointing at sub. */
static void sub_index_remove(subscription_manager_t *manager, subscription_t *sub) {
    sub_index_entry_t **link;
    if (!manager || !sub) return;
    link = &manager->pubkey_index;
    while (*link) {
        if ((*link)->sub == sub) {
            sub_index_entry_t *dead = *link;
            *link = dead->next;
            free(dead);
        } else {
            link = &(*link)->next;
        }
    }
    link = &manager->kind_index;
    while (*link) {
        if ((*link)->sub == sub) {
            sub_index_entry_t *dead = *link;
            *link = dead->next;
            free(dead);
        } else {
            link = &(*link)->next;
        }
    }
}

subscription_manager_t *subscription_manager_create(size_t max_subscriptions_per_connection,
                                                    size_t max_filters_per_subscription,
                                                    size_t max_subscription_id_length) {
    subscription_manager_t *manager = calloc(1, sizeof(*manager));
    if (!manager) return NULL;

    manager->subscriptions = NULL;
    manager->pubkey_index = NULL;
    manager->kind_index = NULL;
    rmutex_init(&manager->lock);
    manager->max_subscriptions_per_connection =
        max_subscriptions_per_connection ? max_subscriptions_per_connection : 20;
    manager->max_filters_per_subscription =
        max_filters_per_subscription ? max_filters_per_subscription : 10;
    manager->max_subscription_id_length =
        max_subscription_id_length ? max_subscription_id_length : 100;

    return manager;
}

void subscription_manager_destroy(subscription_manager_t *manager) {
    if (!manager) return;
    
    subscription_t *sub = manager->subscriptions;
    while (sub) {
        subscription_t *next = sub->next;
        for (size_t i = 0; i < sub->filters_count; i++) filter_release(&sub->filters[i]);
        free(sub->filters);
        free(sub->id);
        free(sub);
        sub = next;
    }
    
    /* Free index entries */
    sub_index_entry_t *idx = manager->pubkey_index;
    while (idx) {
        sub_index_entry_t *next = idx->next;
        free(idx);
        idx = next;
    }
    idx = manager->kind_index;
    while (idx) {
        sub_index_entry_t *next = idx->next;
        free(idx);
        idx = next;
    }

    rmutex_destroy(&manager->lock);
    free(manager);
}

bool subscription_manager_create_subscription(subscription_manager_t *manager,
                                              connection_id_t connection_id,
                                              const char *id,
                                              filter_t *filters,  /* TAKES OWNERSHIP on success */
                                              size_t filters_count) {
    if (!manager || !connection_id || !id || !filters || filters_count == 0) return false;
    if (strlen(id) > manager->max_subscription_id_length) return false;
    if (filters_count > manager->max_filters_per_subscription) return false;
    
    log_debug("SUBSCRIPTION", "CREATE_SUBSCRIPTION", "ENTRY conn_id=%u sub=%s filters=%zu filters_ptr=%p (caller owns)",
            (unsigned)connection_id, id, filters_count, (void*)filters);

    /* Count existing subscriptions for this connection */
    size_t count = 0;
    rmutex_lock(&manager->lock);
    for (subscription_t *s = manager->subscriptions; s; s = s->next) {
        if (s->connection_id == connection_id) count++;
    }
    log_debug("SUBSCRIPTION", "CREATE_SUBSCRIPTION", "existing subscriptions for conn_id=%u: %zu",
            (unsigned)connection_id, count);
    if (count >= manager->max_subscriptions_per_connection) {
        log_debug("SUBSCRIPTION", "CREATE_SUBSCRIPTION", "EXIT early (too many), caller retains ownership of filters");
        rmutex_unlock(&manager->lock);
        return false;
    }
    
    /* Remove any existing subscription with same ID for this connection */
    subscription_t **link = &manager->subscriptions;
    while (*link) {
        subscription_t *sub = *link;
        if (sub->connection_id == connection_id && strcmp(sub->id, id) == 0) {
            log_debug("SUBSCRIPTION", "CREATE_SUBSCRIPTION", "removing existing sub=%s for conn_id=%u",
                    id, (unsigned)connection_id);
            *link = sub->next;
            /* Purge its index entries too: stale entries would dangle at
             * the freed subscription and corrupt the next broadcast walk. */
            sub_index_remove(manager, sub);
            for (size_t i = 0; i < sub->filters_count; i++) filter_release(&sub->filters[i]);
            free(sub->filters);
            free(sub->id);
            free(sub);
            break;
        } else {
            link = &sub->next;
        }
    }
    
    subscription_t *subscription = calloc(1, sizeof(*subscription));
    if (!subscription) {
        log_debug("SUBSCRIPTION", "CREATE_SUBSCRIPTION", "EXIT (OOM), caller retains ownership of filters");
        rmutex_unlock(&manager->lock);
        return false;
    }

    subscription->id = strdup(id);
    if (!subscription->id) {
        free(subscription);
        log_debug("SUBSCRIPTION", "CREATE_SUBSCRIPTION", "EXIT (strdup failed), caller retains ownership of filters");
        rmutex_unlock(&manager->lock);
        return false;
    }
    
    /* TRANSFER OWNERSHIP: subscription now owns filters */
    subscription->connection_id = connection_id;
    subscription->filters = filters;
    subscription->filters_count = filters_count;
    subscription->next = manager->subscriptions;
    manager->subscriptions = subscription;
    
    /* Cache filter metadata and add to indexes */
    cache_filter_metadata(subscription);
    sub_index_add(manager, subscription);
    
    log_debug("SUBSCRIPTION", "CREATE_SUBSCRIPTION", "SUCCESS - ownership TRANSFERRED to subscription_manager, filters_ptr=%p", (void*)filters);
    log_debug("SUBSCRIPTION", "CREATE_SUBSCRIPTION", "created sub=%s for conn_id=%u (total now %zu)",
            id, (unsigned)connection_id, count + 1);
    rmutex_unlock(&manager->lock);

    return true;
}

void subscription_manager_close_subscription(subscription_manager_t *manager,
                                             connection_id_t connection_id,
                                             const char *id) {
    if (!manager || !connection_id || !id) return;

    log_sub_debug(connection_id, id, "CLOSE_SUBSCRIPTION", "ENTRY");

    rmutex_lock(&manager->lock);
    subscription_t **link = &manager->subscriptions;
    while (*link) {
        subscription_t *sub = *link;
        if (sub->connection_id == connection_id && strcmp(sub->id, id) == 0) {
            *link = sub->next;
            log_sub_debug(connection_id, id, "CLOSE_SUBSCRIPTION", "FREEING filters (subscription_manager owned them)");
            sub_index_remove(manager, sub);
            for (size_t i = 0; i < sub->filters_count; i++) filter_release(&sub->filters[i]);
            free(sub->filters);
            free(sub->id);
            free(sub);
            log_sub_debug(connection_id, id, "CLOSE_SUBSCRIPTION", "removed sub=%s", id);
            break;
        } else {
            link = &sub->next;
        }
    }
    rmutex_unlock(&manager->lock);
}

void subscription_manager_remove_connection(subscription_manager_t *manager,
                                            connection_id_t connection_id) {
    if (!manager || !connection_id) return;
    
    log_debug("SUBSCRIPTION", "REMOVE_CONNECTION", "ENTRY conn_id=%u", (unsigned)connection_id);

    rmutex_lock(&manager->lock);
    subscription_t **link = &manager->subscriptions;
    size_t removed = 0;
    while (*link) {
        subscription_t *sub = *link;
        if (sub->connection_id == connection_id) {
            *link = sub->next;
            log_sub_debug(connection_id, sub->id, "REMOVE_CONNECTION", "FREEING filters (subscription_manager owned them)");
            sub_index_remove(manager, sub);
            for (size_t i = 0; i < sub->filters_count; i++) filter_release(&sub->filters[i]);
            free(sub->filters);
            free(sub->id);
            free(sub);
            removed++;
        } else {
            link = &sub->next;
        }
    }
    rmutex_unlock(&manager->lock);

    log_debug("SUBSCRIPTION", "REMOVE_CONNECTION", "removed %zu subscriptions for conn_id=%u", removed, (unsigned)connection_id);
}

static bool matches_filter(const filter_t *filter, const event_t *event) {
    if (filter->until && event->created_at > filter->until) return false;
    if (filter->ids_count) {
        bool matched = false;
        for (size_t i = 0; i < filter->ids_count; i++) {
            if (strncmp(event->id, filter->ids[i], strlen(filter->ids[i])) == 0) {
                matched = true;
                break;
            }
        }
        if (!matched) return false;
    }
    if (filter->authors_count) {
        if (!filter_has_author(filter, event->pubkey)) return false;
    }
    if (filter->kinds_count) {
        bool matched = false;
        for (size_t i = 0; i < filter->kinds_count; i++) {
            if (event->kind == filter->kinds[i]) {
                matched = true;
                break;
            }
        }
        if (!matched) return false;
    }
    for (size_t i = 0; i < filter->tags_count; i++) {
        bool matched = false;
        tag_t *tag = &filter->tags[i];
        for (size_t j = 1; j < tag->count; j++) {
            if (event_tag_has_value(event, tag->elements[0], tag->elements[j])) {
                matched = true;
                break;
            }
        }
        if (!matched) return false;
    }
    if (filter->search && *filter->search) {
        /* Parse NIP-50 search extensions (key:value pairs).
         * A query string may contain key:value pairs (two words separated by colon),
         * these are extensions, relays SHOULD ignore extensions they don't support.
         * Relays SHOULD perform matching against content event field. */

        char search_copy[256];
        snprintf(search_copy, sizeof(search_copy), "%s", filter->search);

        /* Separate extensions from base search term.
         * Tokens with 'key:value' format are extensions; others are search terms. */
        char *save = NULL;
        char *token = strtok_r(search_copy, " ", &save);

        bool has_base_term = false;
        char base_term[128] = {0};
        /* Extension values */
        bool nsfw_explicit = false;
        bool nsfw_value = true; /* default: true per NIP-50 */
        char domain_filter[128] = {0};
        char language_filter[8] = {0};
        char sentiment_filter[16] = {0};

        while (token) {
            char *colon = strchr(token, ':');
            if (colon) {
                /* This is a key:value extension - split at colon */
                *colon = '\0';
                char *key = token;
                char *value = colon + 1;

                /* Handle known extensions per NIP-50 */
                if (strcmp(key, "include") == 0 && strcmp(value, "spam") == 0) {
                    /* include:spam - turn off default spam filtering */
                    /* No-op: relay has no default spam filter to turn off */
                } else if (strcmp(key, "domain") == 0) {
                    strncpy(domain_filter, value, sizeof(domain_filter) - 1);
                    domain_filter[sizeof(domain_filter) - 1] = '\0';
                } else if (strcmp(key, "language") == 0 &&
                           strlen(value) >= 2 && strlen(value) <= 3) {
                    /* Two-letter ISO 639-1 language code */
                    strncpy(language_filter, value, sizeof(language_filter) - 1);
                    language_filter[sizeof(language_filter) - 1] = '\0';
                } else if (strcmp(key, "sentiment") == 0) {
                    /* sentiment:negative/neutral/positive */
                    strncpy(sentiment_filter, value, sizeof(sentiment_filter) - 1);
                    sentiment_filter[sizeof(sentiment_filter) - 1] = '\0';
                } else if (strcmp(key, "nsfw") == 0) {
                    nsfw_explicit = true;
                    if (strcmp(value, "true") == 0) {
                        nsfw_value = true;
                    } else if (strcmp(value, "false") == 0) {
                        nsfw_value = false;
                    }
                }
                /* Ignore unknown extensions per NIP-50 - relays SHOULD ignore them */
            } else {
                /* This is a base search term - match against event content */
                has_base_term = true;
                strncpy(base_term, token, sizeof(base_term) - 1);
                base_term[sizeof(base_term) - 1] = '\0';
            }
            token = strtok_r(NULL, " ", &save);
        }

        /* Match base search term against event content per NIP-50.
         * Relays SHOULD perform matching against content event field. */
        if (has_base_term) {
            const char *content = event->content ? event->content : "";
            if (!mg_str_contains(mg_str(content), base_term)) {
                return false;
            }
        }

        /* Apply NIP-50 extension-based filtering */

        /* nsfw filtering: include or exclude nsfw events (default: true) */
        if (nsfw_explicit) {
            size_t tag_count = 0;
            char ***all_tags = event_tag_get_all(event, "nsfw", &tag_count);
            if (all_tags && tag_count > 0) {
                bool event_nsfw = false;
                for (size_t t = 0; t < tag_count; t++) {
                    if (strcmp(all_tags[t][0], "nsfw") == 0) {
                        /* Tag value indicates nsfw status */
                        if (strcmp(all_tags[t][1], "true") == 0 ||
                            strcmp(all_tags[t][1], "1") == 0) {
                            event_nsfw = true;
                        }
                        break;
                    }
                }
                if (event_nsfw != nsfw_value) {
                    event_tag_free_all(all_tags, tag_count);
                    return false;
                }
                event_tag_free_all(all_tags, tag_count);
            } else {
                /* No nsfw tag found - if nsfw was explicitly set to false,
                 * exclude events without nsfw tag (they might be sfw) */
                if (!nsfw_value) {
                    return false;
                }
                /* If nsfw default (true) and no tag, pass through */
            }
        }

        /* domain extension: include only events from users with matching nip05 domain.
         * Per NIP-50: domain:<domain> - include only events from users whose
         * valid nip05 domain matches the domain. */
        if (domain_filter[0] != '\0') {
            /* Check tags for domain tag as a proxy for nip05 domain match.
             * Full implementation would lookup the pubkey's nip05 records. */
            if (event->tags_json && event->tags_json_len > 0) {
                size_t tag_count = 0;
                char ***all_tags = event_tag_get_all(event, "domain", &tag_count);
                if (all_tags && tag_count > 0) {
                    bool found = false;
                    for (size_t t = 0; t < tag_count; t++) {
                        if (strcmp(all_tags[t][0], "domain") == 0 &&
                            strcmp(all_tags[t][1], domain_filter) == 0) {
                            found = true;
                            break;
                        }
                    }
                    if (found) {
                        /* Match found - event comes from specified domain */
                        event_tag_free_all(all_tags, tag_count);
                    } else {
                        /* No matching domain tag */
                        event_tag_free_all(all_tags, tag_count);
                        return false;
                    }
                } else {
                    /* No domain tags - could not verify domain match.
                     * In a full implementation, would check nip05 records.
                     * For now, allow pass-through since we can't verify. */
                    if (all_tags) event_tag_free_all(all_tags, tag_count);
                }
            } else {
                /* No tags - cannot verify domain, allow pass-through
                 * for relay that doesn't have nip05 integration. */
            }
        }

        /* language extension: include only events of a specified language.
         * Per NIP-50: language:<two letter ISO 639-1 language code> */
        if (language_filter[0] != '\0') {
            if (event->tags_json && event->tags_json_len > 0) {
                size_t tag_count = 0;
                char ***all_tags = event_tag_get_all(event, "language", &tag_count);
                if (all_tags && tag_count > 0) {
                    bool found = false;
                    for (size_t t = 0; t < tag_count; t++) {
                        if (strcmp(all_tags[t][0], "language") == 0 &&
                            strcmp(all_tags[t][1], language_filter) == 0) {
                            found = true;
                            break;
                        }
                    }
                    if (!found) {
                        event_tag_free_all(all_tags, tag_count);
                        return false;
                    }
                    event_tag_free_all(all_tags, tag_count);
                } else {
                    /* No language tags found - fail the filter */
                    if (all_tags) event_tag_free_all(all_tags, tag_count);
                    return false;
                }
            } else {
                /* No tags at all - fail if language specified */
                return false;
            }
        }

        /* sentiment extension: include only events of a specific sentiment.
         * Per NIP-50: sentiment:<negative/neutral/positive> */
        if (sentiment_filter[0] != '\0') {
            if (event->tags_json && event->tags_json_len > 0) {
                size_t tag_count = 0;
                char ***all_tags = event_tag_get_all(event, "sentiment", &tag_count);
                if (all_tags && tag_count > 0) {
                    bool found = false;
                    for (size_t t = 0; t < tag_count; t++) {
                        if (strcmp(all_tags[t][0], "sentiment") == 0 &&
                            strcmp(all_tags[t][1], sentiment_filter) == 0) {
                            found = true;
                            break;
                        }
                    }
                    if (!found) {
                        event_tag_free_all(all_tags, tag_count);
                        return false;
                    }
                    event_tag_free_all(all_tags, tag_count);
                } else {
                    /* No sentiment tags found - fail the filter */
                    if (all_tags) event_tag_free_all(all_tags, tag_count);
                    return false;
                }
            } else {
                /* No tags at all - fail if sentiment was specified */
                return false;
            }
        }
    }
    return true;
}

/* Public wrapper for cache scan filter matching (see subscription_manager.h). */
bool event_matches_filter(const filter_t *filter, const event_t *event) {
    return matches_filter(filter, event);
}

/* Fast check if subscription metadata allows this event (before full filter match) */
static bool sub_can_match_event(const subscription_t *sub, const event_t *event) {
    if (!sub) return false;
    if (sub->has_since_filter && event->created_at < 0) return false;  /* simplified */
    if (sub->has_authors_filter) {
        bool found = false;
        for (size_t i = 0; i < sub->filters_count; i++) {
            filter_t *f = &sub->filters[i];
            if (filter_has_author(f, event->pubkey)) {
                found = true;
                break;
            }
        }
        if (!found) return false;
    }
    if (sub->has_kinds_filter) {
        bool found = false;
        for (size_t i = 0; i < sub->filters_count; i++) {
            filter_t *f = &sub->filters[i];
            for (size_t k = 0; k < f->kinds_count; k++) {
                if (event->kind == f->kinds[k]) {
                    found = true;
                    break;
                }
            }
            if (found) break;
        }
        if (!found) return false;
    }
    return true;
}

/* Walk the subscription list and build one ["EVENT", sub-id, {...}] frame
 * per matched subscription. Lock must be held by the caller (public entry
 * points take manager->lock). Pure w.r.t. sessions/sockets: veto and send
 * happen outside, on the loop. Delivery order is oldest-first, same as the
 * legacy inline path. */
static void sub_collect_locked(subscription_manager_t *manager,
                               const event_t *event,
                               sub_delivery_t **out, size_t *out_count) {
    json_builder_t body;
    const char *event_body;
    size_t event_body_len;
    sub_index_entry_t *entry;
    subscription_t *sub;
    size_t count = 0, cap = 0;
    sub_delivery_t *deliveries = NULL;

    *out = NULL;
    *out_count = 0;

    /* Narrow candidates through the pubkey/kind indexes before any full
     * filter evaluation. A subscription is a candidate when the event hits
     * at least one of its indexed author/kind values, or when it constrains
     * neither (wildcard). The full matcher below still decides delivery, so
     * this step can only skip work, never a delivery. */
    if (++manager->deliver_gen == 0) {
        for (sub = manager->subscriptions; sub; sub = sub->next) sub->visit_mark = 0;
        manager->deliver_gen = 1;
    }
    for (entry = manager->pubkey_index; entry; entry = entry->next) {
        if (entry->pubkey && entry->sub &&
            strncmp(event->pubkey, entry->pubkey, strlen(entry->pubkey)) == 0) {
            entry->sub->visit_mark = manager->deliver_gen;
        }
    }
    for (entry = manager->kind_index; entry; entry = entry->next) {
        if (entry->sub && entry->kind == event->kind) {
            entry->sub->visit_mark = manager->deliver_gen;
        }
    }

    /* Serialize the event object once. body.buffer holds "[{...}" here (the
     * array wrapper opened by start is never finished); the object itself is
     * buffer[1..pos). Every delivery below reuses these bytes and only the
     * ["EVENT", sub-id, ...] envelope is built per subscriber. */
    json_builder_start(&body);
    json_serialize_event(event, &body);
    event_body = body.buffer + 1;
    event_body_len = body.pos > 1 ? body.pos - 1 : 0;

    for (sub = manager->subscriptions; sub; sub = sub->next) {
        bool matched = false;
        size_t i;
        json_builder_t frame;
        const char *frame_json;
        if ((sub->has_authors_filter || sub->has_kinds_filter) &&
            sub->visit_mark != manager->deliver_gen) continue;
        if (!sub_can_match_event(sub, event)) continue;

        for (i = 0; i < sub->filters_count; i++) {
            if (matches_filter(&sub->filters[i], event)) {
                matched = true;
                break;
            }
        }
        if (!matched) continue;

        json_builder_start(&frame);
        json_builder_append_string(&frame, "EVENT");
        json_builder_append_string(&frame, sub->id);
        json_builder_append_raw(&frame, event_body, event_body_len);
        frame_json = json_builder_finish(&frame);
        if (!frame_json) {
            json_builder_free(&frame);
            continue;
        }
        if (count >= cap) {
            size_t ncap = cap ? cap * 2 : 16;
            sub_delivery_t *grown = (sub_delivery_t *)realloc(deliveries, ncap * sizeof(*grown));
            if (!grown) {
                for (size_t d = 0; d < count; d++) {
                    free(deliveries[d].sub_id);
                    free(deliveries[d].frame_json);
                }
                free(deliveries);
                return;
            }
            deliveries = grown;
            cap = ncap;
        }
        deliveries[count].connection_id = sub->connection_id;
        deliveries[count].sub_id = strdup(sub->id);
        deliveries[count].frame_json = strdup(frame_json);
        json_builder_free(&frame);
        if (!deliveries[count].sub_id || !deliveries[count].frame_json) {
            free(deliveries[count].sub_id);
            free(deliveries[count].frame_json);
            continue;
        }
        count++;
    }

    *out = deliveries;
    *out_count = count;
}

void subscription_manager_match_collect(subscription_manager_t *manager,
                                        const event_t *event,
                                        sub_delivery_t **out,
                                        size_t *out_count) {
    if (out) *out = NULL;
    if (out_count) *out_count = 0;
    if (!manager || !event || !out || !out_count) return;
    rmutex_lock(&manager->lock);
    sub_collect_locked(manager, event, out, out_count);
    rmutex_unlock(&manager->lock);
}

void subscription_manager_free_deliveries(sub_delivery_t *deliveries,
                                          size_t count) {
    size_t i;
    if (!deliveries) return;
    for (i = 0; i < count; i++) {
        free(deliveries[i].sub_id);
        free(deliveries[i].frame_json);
    }
    free(deliveries);
}

void subscription_manager_match_and_deliver(subscription_manager_t *manager,
                                            const event_t *event,
                                            bool (*can_deliver)(const event_t *, connection_id_t, void *),
                                            void *can_deliver_ctx,
                                            void (*send_event_json)(connection_id_t connection_id, const char *, const char *json)) {
    sub_delivery_t *deliveries = NULL;
    size_t count = 0;
    size_t delivered = 0;
    if (!manager || !event || !send_event_json) return;

    log_event_debug(0, event->id, event->kind, "MATCH_AND_DELIVER", "event kind=%d id=%.16s...",
            event->kind, event->id);

    /* Collect under the manager lock, then veto+send without it: callbacks
     * (can_deliver, transport) must never run under the lock. Outcomes are
     * identical to the legacy inline walk (same order, same veto, same
     * session-liveness check before send). */
    rmutex_lock(&manager->lock);
    sub_collect_locked(manager, event, &deliveries, &count);
    rmutex_unlock(&manager->lock);

    for (size_t d = 0; d < count; d++) {
        bool allowed = true;
        connection_session_t *session;
        if (can_deliver) {
            allowed = can_deliver(event, deliveries[d].connection_id, can_deliver_ctx);
        }
        if (!allowed) continue;
        session = connection_session_get(deliveries[d].connection_id);
        if (!session) continue;
        send_event_json(deliveries[d].connection_id, deliveries[d].sub_id,
                        deliveries[d].frame_json);
        delivered++;
    }
    subscription_manager_free_deliveries(deliveries, count);

    log_debug("SUBSCRIPTION", "MATCH_AND_DELIVER", "delivered to %zu connections", delivered);
}

/* Send batch OK responses for multiple events */
void subscription_manager_batch_ok(subscription_manager_t *manager,
                                    connection_id_t connection_id,
                                    const char *const *event_ids,
                                    size_t count,
                                    bool accepted,
                                    const char *message,
                                    void (*send_json)(connection_id_t, const char *)) {
    if (!manager || !event_ids || count == 0 || !send_json) return;
    
    json_builder_t builder;
    json_builder_start(&builder);
    json_builder_append_string(&builder, "OK");
    json_builder_start_array(&builder);
    for (size_t i = 0; i < count; i++) {
        json_builder_append_string(&builder, event_ids[i]);
        json_builder_append_bool(&builder, accepted);
        json_builder_append_string(&builder, message ? message : "");
    }
    json_builder_end_array(&builder);
    const char *json = json_builder_finish(&builder);
    if (json) {
        send_json(connection_id, json);
    }
    json_builder_free(&builder);
}

/* NOTE: legacy query_sender/query_frame_passes_delivery pipeline deleted.
 * Stored results are materialized by query_with_new_api and verified with
 * matches_filter (same matcher as live delivery), not by re-parsing
 * ["EVENT", ...] frames. */

bool subscription_manager_query(subscription_manager_t *manager,
                                storage_context_t *storage,
                                 event_cache_t *event_cache,
                                connection_id_t connection_id,
                                const char *sub,
                                filter_t *filters,  /* BORROWED - caller retains ownership */
                                size_t filters_count,
                                bool do_count,
                                void (*send_json)(connection_id_t connection_id, const char *),
                                bool (*can_deliver)(const event_t *, connection_id_t, void *),
                                void *can_deliver_ctx,
                                char *(*build_eose)(const char *sub, bool has_more, bool auth_hint, void *ctx),
                                char *(*build_count)(const char *sub, unsigned long count, void *ctx),
                                bool (*needs_auth_hint)(const filter_t *filters,
                                                        size_t filters_count,
                                                        connection_id_t connection_id,
                                                        void *ctx),
                                void (*send_auth_challenge)(connection_id_t connection_id,
                                                            void *ctx),
                                bool (*authorize_query)(connection_id_t connection_id, filter_t *filters,
                                                        size_t filters_count, char *reason, size_t reason_size,
                                                        void *ctx),
                                void *authorize_query_ctx,
                                void *protocol_response_ctx,
                                char *out_reason, size_t out_reason_size) {
    log_debug("SUBSCRIPTION", "QUERY", "ENTRY sub=%s filters=%zu do_count=%d filters_ptr=%p (BORROWED)", 
              sub, filters_count, do_count, (void*)filters);
    
    /* Check query authorization before execution. Reason is propagated to
     * the caller so it can send CLOSED with the specific NIP-42 prefix
     * (auth-required: vs restricted:) instead of a generic message. */
    char reject_reason[256] = {0};
    if (authorize_query && !authorize_query(connection_id, filters, filters_count,
                                            reject_reason, sizeof(reject_reason),
                                            authorize_query_ctx)) {
        log_debug("SUBSCRIPTION", "QUERY", "REJECTED: %s", reject_reason);
        if (out_reason && out_reason_size > 0) {
            snprintf(out_reason, out_reason_size, "%s", reject_reason);
        }
        return false; /* Caller should send CLOSED with reject_reason */
    }
    
    return query_with_new_api(manager, storage, event_cache, connection_id, sub, filters, filters_count,
                              do_count, send_json, can_deliver, can_deliver_ctx,
                              build_eose, build_count, needs_auth_hint,
                              send_auth_challenge, protocol_response_ctx);
}

size_t subscription_manager_count_for_connection(subscription_manager_t *manager,
                                                 connection_id_t connection_id) {
    if (!manager || !connection_id) return 0;

    size_t count = 0;
    rmutex_lock(&manager->lock);
    for (subscription_t *s = manager->subscriptions; s; s = s->next) {
        if (s->connection_id == connection_id) count++;
    }
    rmutex_unlock(&manager->lock);
    return count;
}

size_t subscription_manager_count_total(subscription_manager_t *manager) {
    size_t count = 0;
    subscription_t *s;
    if (!manager) return 0;
    rmutex_lock(&manager->lock);
    for (s = manager->subscriptions; s; s = s->next) count++;
    rmutex_unlock(&manager->lock);
    return count;
}
