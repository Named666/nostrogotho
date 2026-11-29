#ifndef RELAY_CONN_INTERNAL_H_
#define RELAY_CONN_INTERNAL_H_

#include "platform/ng_atomic.h"
#include "relay_conn.h"

/* Backend operations. One backend is linked per binary. */
typedef struct {
    const char *name;                      /* peer label for connections without an address */
    void (*send)(relay_conn_t *conn, const char *json, size_t len);
    void (*close)(relay_conn_t *conn);
    void (*destroy)(relay_conn_t *conn);   /* last reference dropped */
    /* optional: zero-copy event delivery; NULL = build string and send() */
    void (*send_event)(relay_conn_t *conn, const char *sub_json, size_t sub_len, relay_body_t *body);
} relay_backend_ops_t;

/* Kept small: one per open connection (docs/PERF-REFACTOR.md). The peer is
 * stored parsed (formatted only for logs); the relay core's per-connection
 * state is inline (no second allocation). */
struct relay_conn {
    const relay_backend_ops_t *ops;
    void *subs;               /* relay core: this connection's subscriptions */
    void **slots;             /* plugin state, RELAY_CONN_MAX_SLOTS entries; allocated on first use */
    ng_atomic_int refs;       /* backend ref + in-flight jobs */
    uint16_t shard;           /* worker / loop index owning protocol state */
    ng_atomic_bool closed;
    uint8_t core_open;        /* relay core state set up (on_open ran, on_close not yet) */
    uint8_t ip_len;           /* 0 unknown, 4 IPv4, 16 IPv6 */
    uint8_t lidx;             /* backend: index of the owning I/O loop */
    ng_atomic_bool bfailed;   /* backend: output could not be queued, closing */
    unsigned char ip[16];     /* peer address (client address behind a trusted proxy) */
};

void relay_conn_retain(relay_conn_t *conn);
/* Drop a reference; calls ops->destroy on the last one. */
void relay_conn_unref(relay_conn_t *conn);

#endif
