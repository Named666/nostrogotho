#ifndef SERVER_H_
#define SERVER_H_

#include <mongoose.h>
#include "relay/relay.h"

/* Transport layer: runs the Mongoose event loop and delegates to relay_t.
 * This is the sole owner of WebSocket/HTTP frame sending; upper layers call
 * transport_send_json() and never touch Mongoose transport directly. */

/* Run the event loop. `hot` enables the module-reload watcher; when hot is
 * true, `published_module_path` must be a non-NULL path that fits in
 * relay->watched_module_path. */
bool server_run_impl(int port, relay_t *relay, bool hot,
                     const char *published_module_path);

/* Send a complete JSON frame over a WebSocket connection. No-op on NULLs. */
void transport_send_json(struct mg_connection *connection, const char *json);

#endif /* SERVER_H_ */