# TLS and live restart

The relay terminates TLS itself (vendored BearSSL, no new dependency), and
a SIGUSR2 restart hands every open connection, TLS included, to the new
image without closing it. This page is the design: what was asked, what
was cut, the formats, and the measured cost. Operator steps are in
[DEPLOYMENT.md](DEPLOYMENT.md) ("TLS", "Restart without dropping clients").

Code: `src/net/ngws/ngws_tls.c` (server TLS), `src/net/ngws/ngws_handover.c`
(freeze, save, restore), `relay_core_conn_save` / `relay_core_on_restore`
(subscriptions, plugin state), `server_stop_for_restart` and
`server_handover_env` in `src/core/backend_ngws.c`. Tests:
tests/test_tls.py, tests/test_zdr_live.py, tests/test_zdr.py,
tests/test_zdr_services.py (a push mirror and the NIP-05 verifier busy
across two restarts).

## 1. Requirements, questioned

| requirement as given | kept as | why |
|---|---|---|
| "factor out our dependence on nginx" | the relay serves `wss://` and `https://` itself; nginx is optional | BearSSL was already vendored for the acquirer (client side); its server side was unused |
| "full TLS" | TLS 1.2, ECDHE + AEAD only | every Nostr client, browser and library speaks TLS 1.2 with these suites; BearSSL has no TLS 1.3. CBC, static RSA, SHA-1 MACs, renegotiation, resumption: cut (attack surface, state to carry) |
| "migrate live WebSocket state without disconnecting clients" | every portable connection survives `exec` in the same process; no Close frame | the kernel socket survives `execve` by itself; only user-space state has to be written down |
| "seamless restarts" | the pause is the commit plus the exec plus the database open; no connect refused, no OK lost or sent twice | see §5 for the numbers |
| "using nob.h technology" | see §6: read as nob's go-rebuild-yourself pattern (rebuild, then execv yourself with the same argv); no nob.h code is linked into the relay | flagged as an interpretation |

## 2. TLS design

**Same port, first byte.** A connection whose first byte is 0x16 (a TLS
handshake record) is TLS; anything else is plain HTTP/WebSocket. Plain
`ws://` keeps working behind a proxy and for local tools, with no second
listener and no knob.

**µSockets' own TLS is not used.** µSockets (vendored) has an OpenSSL/
WolfSSL/BoringSSL layer compiled in with `LIBUS_USE_OPENSSL`; it has no
BearSSL backend, it owns the SSL object (whose state we could not write
down), and it would be a new dependency. Our TLS sits above µSockets'
plain sockets inside ngws: ciphertext in from `on_data`, ciphertext out
through the same backlog the plain path uses.

**Two phases per connection.**

1. *Handshake.* A BearSSL server engine (`br_ssl_server_context` plus its
   33 KiB bidirectional buffer) runs the full handshake. It is fed one
   record at a time, so it never holds bytes past the Finished record.
2. *Records.* Once the handshake is done the engine is freed. The
   connection keeps `nx_tls_dir_t` per direction: `{seq, aead, key_len,
   key[32], iv[12]}`, derived with the TLS 1.2 PRF from the master secret
   (the key block, RFC 5246 §6.3; both sequence numbers are 1 after
   Finished). Records are sealed and opened with BearSSL's primitives
   (AES-CTR + GHASH, ChaCha20 + Poly1305, the fastest implementation
   the CPU offers: AES-NI, PCLMUL, SSE2). Plus at most one partial input
   record.

The second phase is the point: it is plain data, so it can be written
into the handover buffer and read back by the next image. BearSSL's
engine itself is not serialisable (internal pointers, function tables,
a buffer layout that is not part of its API), so a connection in the
middle of a handshake cannot be handed over; it finishes or is closed
(§4).

Memory: a handshake costs about 33 KiB for its few milliseconds; an
established TLS connection costs about 1.3 KiB more than a plain one
(the AES key schedules of both directions, kept so that no record pays
for a key expansion; realbench `idle_B` 277 → 1534).

**Suites** (server preference order, ECDSA certificate; RSA mirrors it):
ECDHE-ECDSA-AES128-GCM-SHA256, ECDHE-ECDSA-CHACHA20-POLY1305,
ECDHE-ECDSA-AES256-GCM-SHA384. Curves: X25519, P-256, P-384 (BearSSL's
defaults). Certificates: RSA (2048+) or EC (P-256/P-384), PEM chain with
the leaf first.

**Certificates: loading and reload.** `tls_cert_file` / `tls_key_file`.
The pair is checked at startup (chain parses, key decodes, the key's
public part matches the leaf), in the restart preflight, and on every
reload. Reload happens on SIGHUP and when either file changes (stat
checked every second): new handshakes take the new credentials
(reference counted), established connections keep their keys (they no
longer need the certificate). A pair that fails the check is refused and
the running one stays. tests/test_tls.py covers both kinds of reload and
the refusals.

**ACME.** Not built in. certbot or acme.sh write the files and the file
watch picks them up; HTTP-01 works with `--standalone` on port 80 or a
webroot behind anything serving port 80, DNS-01 needs nothing from the
relay. An ACME client in the relay would be a JWS/JSON/HTTP client and
an account-key store to maintain for something certbot does well: cut.

**Shutdown.** SIGTERM sends close_notify before the WebSocket Close;
an incoming close_notify or alert closes the connection.

## 3. Live handover

**Order** (one process, the watcher thread drives it):

```
SIGUSR2 -> watcher: preflight child "exe --check-config <same args>" (fail: log, keep serving)
 plugins  plugin threads stop while clients are still served (the NIP-05 verifier
          finishes a lookup in flight)
 freeze   every loop: stop accepting (listeners stay open), pause reading every socket;
          wait for non-portable sockets (TLS handshake, closing, NIP-86 reply pending)
          up to NG_STOP_GRACE_MS, then close them
 commit   stop segment import, acquire (mirror pushers hand their settled cursors to
          the writer), projector; wait until the workers are idle
          (no queued job, no query in flight); stop the writer (last COMMIT, last OKs);
          stop the workers (last broadcasts into each loop's outbox)
 save     each loop: flush its outbox into the sockets' buffers, write every socket into
          the handover buffer, dup its fd without CLOEXEC, close the µSockets object
 exec     close the database; write the buffer to a memfd; NG_HANDOVER_FD + NG_LISTEN_FDS;
          execv(exe, argv)
 restore  new image: open the database; adopt listeners; each loop adopts its saved
          sockets (us_adopt_accepted_socket) and restores their state before running;
          each connection's subscriptions are re-registered on its worker (J_RESTORE)
```

**Portable connection:** a WebSocket (any state of its framing), or an HTTP
connection that is idle or between requests, TLS or not, with no handshake
in progress and no close begun.

**What crosses the exec, per connection** (format NGHO v1):

```
header   "NGHO" u32 version u32 n_fds u32 fd[n]          (version-independent: an unknown
                                                         version closes the fds and serves)
record   u32 len, then
         u32 fd, u32 loop (restored on loop % n_loops), u8 flags (TLS, PING sent, HTTP),
         u8 message opcode, u32+bytes unparsed input, u32+bytes partial message,
         u32+bytes unsent output (TLS: already sealed records),
         TLS: 2 x {u64 seq, u8 aead, u8 key_len, key[32], iv[12]} + u32+bytes partial record,
         u32+bytes application blob
app blob u8 ip_len, ip[16] (the client address, X-Forwarded-For resolved),
         u16 n_plugins { u8 name_len, name, u16 len, data }   (NIP-42: challenge, pubkeys, limits)
         u32 n_subs { u32 len, the REQ as received }
```

Subscriptions are carried as the REQ text and parsed again: the in-memory
filter structures (interned tags, index pointers) are not portable, the
text is, and the parser is the one already tested against every client.
A restored REQ is **live only**: no stored-events phase and no EOSE (the
client got both before the restart). The REQ rate limit and admission are
skipped; `accept_query` policy and `max_subscriptions` still apply.

**Invariants.**

| invariant | how it holds |
|---|---|
| exactly one SQLite writer | one process: the writer is stopped and the database closed before the exec, the new image opens it after; flock on the database file refuses a second relay |
| OK only after a durable commit | unchanged: the writer's last batch commits (synchronous=FULL) before its OKs go into the output buffers that are handed over and sent by the new image |
| every OK exactly once | an event is either committed and OK'd before the freeze completes, or still unread in the kernel's receive queue (reading was paused) and processed by the new image; no input is dropped and none is processed twice |
| no live event lost | the workers stop only after delivering the writer's last broadcasts; restored subscriptions are registered before the new image's writer accepts its first event on that connection |
| a crash anywhere recovers | SIGKILL during the handover: the sockets die with the process, the next start replays the WAL (test_zdr_live E: four kill points + `--check-db`) |

## 4. Cases at the edges

| case | what happens |
|---|---|
| half a WebSocket frame, a fragmented message | the bytes so far are saved (unparsed input, partial message); the rest arrives at the new image |
| half a TLS record | the partial record is saved; decrypted when complete |
| TLS handshake in progress | the freeze waits up to `NG_STOP_GRACE_MS` for it to finish (then it is handed over); still unfinished after that: closed |
| HTTP request waiting for a NIP-86 reply (`ST_HTTP_WAIT`) | the writer's last commit answers it during the freeze; if not, closed after the grace |
| connection that sent nothing yet | handed over (plain HTTP waiting for its first bytes) |
| slow reader with megabytes unsent | the unsent output (sealed records for TLS) is handed over and sent in order (test_zdr_live B: 12 MB) |
| NIP-77 session | dropped: the next NEG-MSG gets `NEG-ERR "closed: no open sync session with this id"` |
| rate-limit buckets, query cache | start empty |
| new binary without this format | `nx_handover_check` refuses the version and closes the fds; the relay serves |
| SIGTERM during the handover | cancels the exec and shuts down |

## 5. Measurements

Box: 8 cores shared with other agents (load average about 3), relay
pinned to cores 0-3, load generator to 4-7, every run under
`/tmp/ng-bench.lock`. Commit 0a95805.

**realbench** (`tools/bench/realbench.sh`, workload `realwl/w1`, 2000
subscribers; TLS runs with `RB_TLS_CHAIN`/`RB_TLS_KEY`, EC P-256, every
connection wss://), two interleaved runs each:

| metric | plain 1 | plain 2 | TLS 1 | TLS 2 |
|---|---|---|---|---|
| pub (ev/s, durable OK) | 34,008 | 34,866 | 27,260 | 35,824 |
| pub p50 (ms) | 28.6 | 27.5 | 31.7 | 27.0 |
| fan (deliveries/s) | 266,112 | 266,121 | 266,135 | 266,111 |
| live p50 (ms) | 0.69 | 0.65 | 0.75 | 0.84 |
| EOSE p50 (ms) | 289 | 254 | 237 | 220 |
| browse p50 (ms) | 0.40 | 0.36 | 0.43 | 0.42 |
| churn (connects/s, 64 slots) | 144,292 | 135,360 | 4,702 | 3,918 |
| idle_B (bytes per idle connection) | 277 | 254 | 1,534 | 1,624 |

Publishing and fan-out are within run-to-run noise (fan is capped by the
offered rate). The cost of TLS is the handshake and ~1.3 KiB per
connection.

**Handshakes/s** (`tools/ngload -T ... churn`, 64 slots, full handshake +
WebSocket upgrade per connection, relay CPU from /proc):

| certificate | handshakes/s | relay CPU | client CPU | per relay core |
|---|---|---|---|---|
| EC P-256 | 3,717 | 265% | 326% (the client is the limit) | ~1,400/s |
| RSA 2048 | 2,189 | 368% (the relay is the limit) | 123% | ~600/s |
| plain (no TLS) | 109,828 | 237% | 282% | – |

Use an EC certificate (certbot's default since 2.0, `--key-type ecdsa`): about 2.3 times the
handshakes per core of RSA-2048. A relay's connections last minutes to
hours, so even a reconnect storm of 10,000 clients costs ~2 s of four
cores. nginx was not compared: it is not installed on the test box (no
network installs for this work). OpenSSL's P-256 is faster than BearSSL's
portable code, so expect nginx to do more handshakes per core; the
steady-state record cost is the same AES-GCM/ChaCha20 hardware paths.

**Live restart under load** (`tools/bench/restart_pause.sh`: N subscribers
on `kinds:[1]`, 4 publishers, SIGUSR2 5 s into a 12 s run; times from the
signal, from the relay's log):

| clients | events/s | dropped | deliveries | freeze begins | exec | all restored | max publish→delivery (baseline without restart) |
|---|---|---|---|---|---|---|---|
| 1,000 wss | 1,000 | 0 | 11.99 M (12,032 OK'd x 1,000) | +0.11 s | +0.40 s | +0.42 s | 507 ms (94 ms) |
| 1,000 ws | 1,000 | 0 | 11.97 M | +0.10 s | +0.39 s | +0.40 s | 369 ms |
| 5,000 wss | 100 | 0 | 6.06 M (1,212 OK'd x 5,000) | +0.12 s | +0.35 s | +0.37 s | 308 ms (161 ms) |
| 5,000 ws | 100 | 0 | 6.03 M | +0.14 s | +0.38 s | +0.39 s | 328 ms |

No connection dropped; every OK'd event reached every subscriber (the
small shortfall is the same as without a restart: events published in the
last milliseconds of the run). The pause is about 0.3 s, of which ~0.1 s
is the watcher's tick and the preflight child, before any client is
touched. It grows with the database open and memidx load (this database
was small), and with the output the workers still have to deliver when
the relay is overloaded (5,000 subscribers at 1,000 ev/s, 5 M
deliveries/s, past the box's capacity: the freeze took 1.6 s, still no
connection lost).

## 6. "nob.h technology"

nob.h is the single-header build system used for `./nob`. Its signature
feature is `NOB_GO_REBUILD_URSELF`: the build program notices that its
own source changed, rebuilds itself, and `execv`s the new binary with the
same argv, so the user never restarts it by hand. Read as a technique,
that is "a process replaces its own image in place and carries on". The
live restart is that pattern applied to the relay: `./nob` rebuilds
`build/main`, `kill -USR2` makes the running relay `execv` its own path
with its own argv, carrying its listeners and now its live connections.
No nob.h code is linked into the relay (nob.h is a build-time library).

**Flag:** if "nob.h technology" meant something else, likely candidates
are a `./nob upgrade` (or `./nob restart`) subcommand that builds and then
signals the running relay, or nob's single-header style for a new module.
The first is a few lines in `src_build/` and was not built without
confirmation.

## 7. What was cut (5-step: question, delete, simplify, speed up, automate)

| cut | reason |
|---|---|
| µSockets' OpenSSL TLS layer | new dependency; its SSL state cannot be handed over |
| TLS 1.3 | BearSSL has none; adding it means a new library. TLS 1.2 AEAD has no known practical weakness. Keep nginx in front if 1.3 is required |
| session resumption (tickets, IDs) | ticket keys to rotate and share across restarts; Nostr connections live long, so a full handshake per connection is cheap in total |
| renegotiation, CBC/RSA-kex/SHA-1 suites | attack surface |
| serialising BearSSL's engine | not its API; handshakes are short, so waiting for them is simpler |
| ACME in the relay | certbot does it; the file watch is the integration |
| a second process during the restart (Envoy, Facebook, nginx, strfry) | two SQLite writers or a writer handover protocol; exec in place keeps one |
| passing fds over a unix socket (SCM_RIGHTS) | only needed between two processes; `execve` keeps fds without CLOEXEC |
| TCP_REPAIR (CRIU) | for moving a socket to another kernel/host; needs CAP_NET_ADMIN; the same kernel socket survives exec |
| kTLS | would put the record state in the kernel socket (it takes exactly `{key, iv, salt, rec_seq}`); a later speed-up, not needed for correctness |
| replaying stored events for restored REQs | the client already has them; a live-only restore sends no duplicates and no extra EOSE |
| carrying rate-limit buckets and the query cache | memory only; a restart resets them, like a config reload of limits |
| a separate plain/TLS port and a "TLS only" knob | the first byte decides; a firewall does the rest |

## 8. Prior art

| system | what survives a restart | how |
|---|---|---|
| nginx (USR2 binary upgrade) | listeners | new master inherits listening fds via the `NGINX` env var; old workers finish their connections, then exit |
| HAProxy (seamless reload) | listeners | new process gets listening fds over a unix socket (`-x`, `expose-fd listeners`); old one soft-stops |
| Envoy hot restart | listeners, stats | listen sockets over a unix socket (SCM_RIGHTS), stats in shared memory; the old process drains (default 15 min) and established connections are not migrated |
| Facebook Zero Downtime Release (SIGCOMM 2020) | listeners; UDP flows | Socket Takeover passes listening fds with SCM_RIGHTS; the old instance drains TCP; QUIC/UDP packets for old flows are forwarded in user space. The paper discusses taking over accepted sockets too |
| Cloudflare (tableflip, Pingora) | listeners | pass listeners to the new process, drain the old one |
| CRIU | whole processes, TCP connections | TCP_REPAIR restores sequence numbers and queues on a new socket; CAP_NET_ADMIN |
| Linux kTLS | TLS record state in the kernel | `setsockopt(TLS_TX/TLS_RX)` with `{iv, key, salt, rec_seq}`: the same plain-data record state as ours |
| strfry | listeners (SO_REUSEPORT) | a second process on the same port, the old one exits when its connections close |
| **this relay** | listeners **and established connections, TLS included** | one process, `execve` keeps the fds, user-space state in a memfd |

The usual answer is "pass the listeners, drain the old process". It fits
HTTP, where connections are short. A relay's connections last hours and
carry subscriptions, so draining means reconnects and resubscriptions; with
one process and a plain-data TLS record layer, carrying the connection
itself turned out to be simpler than coordinating two processes.

Sources checked 2026-12-06: Envoy hot restart docs, the Facebook ZDR paper,
the Linux kTLS documentation. nginx, HAProxy, Cloudflare and CRIU from
their documentation as surveyed for ARCHITECTURE §5.1 (2026-12-05).

## 9. Open decisions

- TLS 1.2 only (TLS 1.3 needs a proxy or a new library).
- Plain `ws://` on the same port, with no knob to refuse it.
- About 33 KiB per handshake in progress; ~1.3 KiB extra per TLS connection.
- No session resumption.
- Rate limits and the query cache reset on restart; NIP-77 sessions drop.
- `NG_STOP_GRACE_MS` (1 s) bounds how long the freeze waits for
  handshakes and pending NIP-86 replies.
- kTLS as a future speed-up.
