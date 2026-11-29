#ifndef SERVER_H_
#define SERVER_H_

#include <stdbool.h>

#include "ng_config.h"
#include "storage.h"

/* Relay server entry points (backend_ngws.c).
 * Threading: server_run blocks the main thread until the relay stops; its
 * startup-only settings come from the running config (ng_cfg()) at that
 * point. server_stop is safe from any thread or a signal-handling thread. */

/* Run the relay listener until it is stopped or its event loop exits. */
bool server_run(int port);

/* Request that a running relay event loop exits. */
void server_stop(void);

#endif /* SERVER_H_ */