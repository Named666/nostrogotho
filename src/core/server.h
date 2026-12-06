#ifndef SERVER_H_
#define SERVER_H_

#include <stdbool.h>
#include "ng_config.h"

/* Relay server entry points (backend_ngws.c).
 * Threading: server_run blocks the main thread until the relay stops; its
 * startup-only settings come from the running config (ng_cfg()) at that
 * point. server_stop is safe from any thread or a signal-handling thread. */

/* Run the relay listener until it is stopped or its event loop exits. */
bool server_run(int port);

/* Request that a running relay event loop exits. */
void server_stop(void);

/* Zero-downtime restart (docs/DEPLOYMENT.md, docs/TLS.md "Live handover").
 * server_stop_for_restart (the restart watcher's thread; blocks for the
 * drain, a few ms to stop_grace_ms) freezes the connections, stops the
 * threads in order (the writer's last commits and OKs included) and has
 * the loops save every WebSocket and exit, keeping the listening sockets
 * and the connections open (false: already stopping or not running).
 * After server_run returned from it, server_handover_env puts both in the
 * environment (NG_LISTEN_PID / NG_LISTEN_FDS, NG_HANDOVER_FD) for the next
 * image; the caller then execs. server_run adopts such sockets (or
 * systemd's LISTEN_FDS) instead of binding, and restores the connections. */
bool server_stop_for_restart(void);
bool server_handover_env(void);

/* TLS (docs/TLS.md): the credentials of c (tls_cert_file / tls_key_file).
 * server_tls_check loads and drops them (startup and the restart
 * preflight; false and a log line on any error, true when TLS is not
 * configured). server_tls_reload re-reads them for new handshakes of the
 * running server; on error the running credentials stay. */
bool server_tls_check(const ng_config_t *c);
void server_tls_reload(const ng_config_t *c);

#endif /* SERVER_H_ */