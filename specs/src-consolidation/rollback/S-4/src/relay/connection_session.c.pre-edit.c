#include "connection_session.h"
#include "runtime/validation_pool.h"
#include "json_util.h"
#include <mongoose.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * CONNECTION_SESSION.C - Connection/Session Implementation
 * ============================================================================ */

struct connection_session {
    uintptr_t connection_id;
    struct mg_connection *mg_connection;
    auth_state_t auth_state;
    char **auth_pubkeys;
    size_t auth_pubkeys_count;
    char *challenge;
    void *protocol_state;
    struct connection_session *next;
    /* OK coalescing batch */
    char *ok_batch_ids[64];
    bool ok_batch_accepted[64];
    char *ok_batch_msgs[64];
    size_t ok_batch_count;
    uint64_t ok_batch_deadline_us;
    /* Durable-at-ack pending OKs, in monotonic seq order */
    char **durable_ok_ids;
    uint64_t *durable_ok_seqs;
    size_t durable_ok_count;
    size_t durable_ok_cap;
    /* wait_for_seq barrier: armed target, or disarmed */
    bool seq_waiter_armed;
    uint64_t seq_waiter_target;
    /* Async validation inbox: submitted jobs in ws_seq order (loop-thread
     * only). Completions re-serialize here so per-connection OK order is
     * preserved when the validation pool is on. */
    vpool_inbox_t validation_inbox;
};

static connection_session_t *sessions = NULL;

connection_id_t connection_session_create(uintptr_t connection_id,
                                          struct mg_connection *connection) {
    connection_session_t *session = calloc(1, sizeof(*session));
    if (!session) return 0;
    
    session->connection_id = connection_id;
    session->mg_connection = connection;
    session->auth_state = AUTH_STATE_NONE;
    session->auth_pubkeys = NULL;
    session->auth_pubkeys_count = 0;
    session->challenge = NULL;
    session->protocol_state = NULL;
    session->next = sessions;
    sessions = session;
    vpool_inbox_init(&session->validation_inbox);

    return connection_id;
}

void connection_session_destroy(connection_session_t *session) {
    if (!session) return;

    /* Drop async-validation ordering state. Jobs already submitted stay
     * owned by the pool; their completions find no session and are freed
     * by the drain path. Loop-thread only. */
    vpool_inbox_clear(&session->validation_inbox);

    /* Remove from list */
    connection_session_t **link = &sessions;
    while (*link) {
        if (*link == session) {
            *link = session->next;
            break;
        }
        link = &(*link)->next;
    }
    
    for (size_t i = 0; i < session->auth_pubkeys_count; i++) {
        free(session->auth_pubkeys[i]);
    }
    free(session->auth_pubkeys);
    free(session->challenge);
    for (size_t i = 0; i < session->durable_ok_count; i++) {
        free(session->durable_ok_ids[i]);
    }
    free(session->durable_ok_ids);
    free(session->durable_ok_seqs);
    free(session);
}

connection_session_t *connection_session_get(uintptr_t connection_id) {
    for (connection_session_t *s = sessions; s; s = s->next) {
        if (s->connection_id == connection_id) return s;
    }
    return NULL;
}

connection_session_t *connection_session_get_by_mg_connection(struct mg_connection *connection) {
    for (connection_session_t *s = sessions; s; s = s->next) {
        if (s->mg_connection == connection) return s;
    }
    return NULL;
}

bool connection_session_set_auth(connection_session_t *session, const char *pubkey) {
    char *copy = NULL;
    char **pubkeys = NULL;
    if (!session) return false;
    if (pubkey) {
        copy = strdup(pubkey);
        if (!copy) return false;
        pubkeys = malloc(sizeof(*pubkeys));
        if (!pubkeys) {
            free(copy);
            return false;
        }
        pubkeys[0] = copy;
    }
    
    /* Clear existing pubkeys */
    for (size_t i = 0; i < session->auth_pubkeys_count; i++) {
        free(session->auth_pubkeys[i]);
    }
    free(session->auth_pubkeys);
    session->auth_pubkeys = pubkeys;
    session->auth_pubkeys_count = pubkey ? 1 : 0;
    
    if (pubkey) {
        session->auth_state = AUTH_STATE_AUTHENTICATED;
    } else {
        session->auth_state = AUTH_STATE_NONE;
    }
    return true;
}

const char *connection_session_get_auth_pubkey(connection_session_t *session) {
    return (session && session->auth_pubkeys_count > 0) ? session->auth_pubkeys[0] : NULL;
}

/* Add an authenticated pubkey (supports multiple per NIP-42) */
bool connection_session_add_auth_pubkey(connection_session_t *session, const char *pubkey) {
    char *copy;
    if (!session || !pubkey) return false;
    
    /* Dedupe: repeated AUTH from the same pubkey must not grow the list
     * unbounded (resource exhaustion via AUTH replay). */
    for (size_t i = 0; i < session->auth_pubkeys_count; i++) {
        if (session->auth_pubkeys[i] && strcmp(session->auth_pubkeys[i], pubkey) == 0) {
            session->auth_state = AUTH_STATE_AUTHENTICATED;
            return true;
        }
    }

    char **new_pubkeys = realloc(session->auth_pubkeys,
                                  (session->auth_pubkeys_count + 1) * sizeof(char *));
    if (!new_pubkeys) return false;
    
    session->auth_pubkeys = new_pubkeys;
    copy = strdup(pubkey);
    if (!copy) return false;
    session->auth_pubkeys[session->auth_pubkeys_count] = copy;
    session->auth_pubkeys_count++;
    session->auth_state = AUTH_STATE_AUTHENTICATED;
    return true;
}

/* Check if a pubkey is authenticated for this session */
bool connection_session_has_auth_pubkey(connection_session_t *session, const char *pubkey) {
    if (!session || !pubkey) return false;
    
    for (size_t i = 0; i < session->auth_pubkeys_count; i++) {
        if (session->auth_pubkeys[i] && strcmp(session->auth_pubkeys[i], pubkey) == 0) {
            return true;
        }
    }
    return false;
}

/* Get number of authenticated pubkeys */
size_t connection_session_get_auth_pubkey_count(connection_session_t *session) {
    return session ? session->auth_pubkeys_count : 0;
}

/* Get authenticated pubkey by index */
const char *connection_session_get_auth_pubkey_at(connection_session_t *session, size_t index) {
    if (!session || index >= session->auth_pubkeys_count) return NULL;
    return session->auth_pubkeys[index];
}

bool connection_session_set_challenge(connection_session_t *session, const char *challenge) {
    char *copy = challenge ? strdup(challenge) : NULL;
    if (!session) {
        free(copy);
        return false;
    }
    if (challenge && !copy) return false;
    free(session->challenge);
    session->challenge = copy;
    if (session->auth_pubkeys_count == 0) {
        session->auth_state = copy && copy[0]
            ? AUTH_STATE_CHALLENGED : AUTH_STATE_NONE;
    }
    return true;
}

const char *connection_session_get_challenge(connection_session_t *session) {
    return session ? session->challenge : NULL;
}

void connection_session_set_auth_state(connection_session_t *session, auth_state_t state) {
    if (session) session->auth_state = state;
}

auth_state_t connection_session_get_auth_state(connection_session_t *session) {
    return session ? session->auth_state : AUTH_STATE_NONE;
}

void connection_session_set_protocol_state(connection_session_t *session, void *state) {
    if (session) session->protocol_state = state;
}

void *connection_session_get_protocol_state(connection_session_t *session) {
    return session ? session->protocol_state : NULL;
}

uintptr_t connection_session_get_id(connection_session_t *session) {
    return session ? session->connection_id : 0;
}

vpool_inbox_t *connection_session_validation_inbox(connection_session_t *session) {
    return session ? &session->validation_inbox : NULL;
}

struct mg_connection *connection_session_get_mg_connection(connection_session_t *session) {
    return session ? session->mg_connection : NULL;
}

void connection_session_iterate(connection_session_iter_fn fn, void *userdata) {
    if (!fn) return;
    for (connection_session_t *s = sessions; s; s = s->next) {
        fn(s, userdata);
    }
}

void connection_session_cleanup_all(void) {
    while (sessions) {
        connection_session_t *next = sessions->next;
        for (size_t i = 0; i < sessions->auth_pubkeys_count; i++) {
            free(sessions->auth_pubkeys[i]);
        }
        free(sessions->auth_pubkeys);
        free(sessions->challenge);
        for (size_t i = 0; i < sessions->durable_ok_count; i++) {
            free(sessions->durable_ok_ids[i]);
        }
        free(sessions->durable_ok_ids);
        free(sessions->durable_ok_seqs);
        free(sessions);
        sessions = next;
    }
}

size_t connection_session_snapshot(connection_snapshot_t *connections, size_t capacity) {
    size_t count = 0;
    for (connection_session_t *s = sessions; s && count < capacity; s = s->next) {
        connections[count].id = s->connection_id;
        connections[count].connection = s->mg_connection;
        count++;
    }
    return count;
}

bool connection_session_restore(const connection_snapshot_t *connections, size_t count) {
    for (size_t i = 0; i < count; i++) {
        struct mg_connection *conn = (struct mg_connection *)connections[i].connection;
        connection_session_t *existing = connection_session_get_by_mg_connection(conn);
        if (!existing) {
            connection_id_t id = connection_session_create(connections[i].id, conn);
            if (!id) return false;
        }
    }
    return true;
}

/* ============================================================================
 * OK Coalescing
 * ============================================================================ */

#include "log.h"
#include <time.h>

static uint64_t now_us(void) {
#ifdef _WIN32
    static LARGE_INTEGER freq = {0};
    LARGE_INTEGER c;
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&c);
    return (uint64_t)((c.QuadPart * 1000000ULL) / (uint64_t)freq.QuadPart);
#else
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000000ULL + (uint64_t)tv.tv_usec;
#endif
}

/* Enqueue an OK response for batch sending */
void connection_session_enqueue_ok(connection_session_t *session,
                                    const char *event_id,
                                    bool accepted,
                                    const char *message) {
    if (!session || !event_id) return;
    
    if (session->ok_batch_count >= 64) {
        /* Batch full - flush immediately */
        connection_session_flush_ok_batch(session);
    }
    
    char *id_copy = strdup(event_id);
    char *msg_copy = message ? strdup(message) : strdup("");
    if (!id_copy || !msg_copy) {
        free(id_copy);
        free(msg_copy);
        return;
    }
    
    session->ok_batch_ids[session->ok_batch_count] = id_copy;
    session->ok_batch_accepted[session->ok_batch_count] = accepted;
    session->ok_batch_msgs[session->ok_batch_count] = msg_copy;
    session->ok_batch_count++;
    session->ok_batch_deadline_us = now_us() + 1000;  /* 1ms deadline */
}

/* Flush pending OK batch as a single WS frame */
void connection_session_flush_ok_batch(connection_session_t *session) {
    if (!session || session->ok_batch_count == 0) return;
    
    json_builder_t builder;
    json_builder_start(&builder);
    json_builder_append_string(&builder, "OK");
    json_builder_start_array(&builder);
    for (size_t i = 0; i < session->ok_batch_count; i++) {
        json_builder_append_string(&builder, session->ok_batch_ids[i] ? session->ok_batch_ids[i] : "");
        json_builder_append_bool(&builder, session->ok_batch_accepted[i]);
        json_builder_append_string(&builder, session->ok_batch_msgs[i] ? session->ok_batch_msgs[i] : "");
        free(session->ok_batch_ids[i]);
        session->ok_batch_ids[i] = NULL;
        free(session->ok_batch_msgs[i]);
        session->ok_batch_msgs[i] = NULL;
    }
    json_builder_end_array(&builder);
    const char *json = json_builder_finish(&builder);
    if (json && session->mg_connection) {
        mg_ws_send(session->mg_connection, json, strlen(json), WEBSOCKET_OP_TEXT);
    }
    json_builder_free(&builder);
    session->ok_batch_count = 0;
    session->ok_batch_deadline_us = 0;
}

/* Check and flush OK batches that have hit their deadline */
void connection_session_flush_expired_ok_batches(void *arg) {
    (void)arg;  /* relay_t * not needed, we use global sessions list */
    uint64_t now = now_us();
    for (connection_session_t *s = sessions; s; s = s->next) {
        if (s->ok_batch_count > 0 && now >= s->ok_batch_deadline_us) {
            connection_session_flush_ok_batch(s);
        }
    }
}

/* ============================================================================
 * Durable-at-ack OKs
 * ============================================================================ */

/* Enqueue an OK that waits until the flush containing seq commits */
void connection_session_enqueue_durable_ok(connection_session_t *session,
                                           const char *event_id,
                                           uint64_t seq) {
    char *id_copy;
    char **grown_ids;
    uint64_t *grown_seqs;
    size_t grown_cap;
    if (!session || !event_id || seq == 0) return;
    if (session->durable_ok_count >= session->durable_ok_cap) {
        grown_cap = session->durable_ok_cap ? session->durable_ok_cap * 2 : 16;
        grown_ids = realloc(session->durable_ok_ids, grown_cap * sizeof(*grown_ids));
        grown_seqs = realloc(session->durable_ok_seqs, grown_cap * sizeof(*grown_seqs));
        if (!grown_ids || !grown_seqs) {
            /* Out of memory: drop this OK. The event is still cached and a
             * client retry replays to an immediate duplicate OK. */
            free(grown_ids);
            free(grown_seqs);
            return;
        }
        session->durable_ok_ids = grown_ids;
        session->durable_ok_seqs = grown_seqs;
        session->durable_ok_cap = grown_cap;
    }
    id_copy = strdup(event_id);
    if (!id_copy) return;
    session->durable_ok_ids[session->durable_ok_count] = id_copy;
    session->durable_ok_seqs[session->durable_ok_count] = seq;
    session->durable_ok_count++;
}

/* Send every pending durable OK with seq <= persisted_seq, in order */
void connection_session_flush_durable_oks(uint64_t persisted_seq,
                                          connection_session_ok_fn send_ok) {
    connection_session_t *s;
    if (!send_ok) return;
    for (s = sessions; s; s = s->next) {
        size_t ready = 0;
        size_t i;
        while (ready < s->durable_ok_count && s->durable_ok_seqs[ready] <= persisted_seq) {
            ready++;
        }
        for (i = 0; i < ready; i++) {
            send_ok(s->connection_id, s->durable_ok_ids[i], true, "");
            free(s->durable_ok_ids[i]);
        }
        if (ready > 0) {
            s->durable_ok_count -= ready;
            memmove(s->durable_ok_ids, s->durable_ok_ids + ready,
                    s->durable_ok_count * sizeof(*s->durable_ok_ids));
            memmove(s->durable_ok_seqs, s->durable_ok_seqs + ready,
                    s->durable_ok_count * sizeof(*s->durable_ok_seqs));
        }
    }
}

/* Pending durable OK count (introspection for tests/backpressure) */
size_t connection_session_durable_pending_count(connection_session_t *session) {
    return session ? session->durable_ok_count : 0;
}

/* Arm the wait_for_seq barrier, overwriting any pending one */
void connection_session_arm_seq_waiter(connection_session_t *session,
                                      uint64_t target_seq) {
    if (!session) return;
    session->seq_waiter_armed = true;
    session->seq_waiter_target = target_seq;
}

/* Reply to every armed waiter with target <= persisted_seq, then disarm */
void connection_session_release_seq_waiters(uint64_t persisted_seq,
                                           connection_session_seq_fn send_synced) {
    connection_session_t *s;
    if (!send_synced) return;
    for (s = sessions; s; s = s->next) {
        if (s->seq_waiter_armed && s->seq_waiter_target <= persisted_seq) {
            s->seq_waiter_armed = false;
            send_synced(s->connection_id, s->seq_waiter_target);
        }
    }
}