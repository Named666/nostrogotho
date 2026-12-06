# Deploying nostrogotho (Linux)

Operator notes for one relay process on Linux (Windows: use WSL2). Every
command here was run on the branch Chord-DSHT; the container recipe at the
end is not built by the test gate.

## Build and check

```sh
cc -o nob nob.c && ./nob linux      # build/main (+ ngload, ngws_bench_server, neg_harness)
tools/test_fast.sh                  # build, strict warnings, C tests, functional suite (~2 min)
tools/test_full.sh                  # + clang, cppcheck, ASan/UBSan and TSan runs
```

All dependencies are vendored (thirdparty/, see thirdparty/VENDOR.md);
nothing but libc and pthread is linked from the system.

## Run

```sh
./build/main --config /etc/nostrogotho.conf -database /var/lib/nostrogotho/relay.sqlite -port 7447
```

Start from `nostrogotho.conf` in the repository: every key is listed there,
commented out at its default. For a public relay set at least:

| key | why |
|---|---|
| `relay_url = wss://relay.example.com` | the public URL; NIP-42 AUTH and NIP-62 vanish compare against it (the relay warns at startup when unset) |
| `trusted_proxies = 127.0.0.1,::1` | take the client address from the proxy's X-Forwarded-For (rate limits, bans, logs) |
| `db_max_mb` | optional cap on the database; when reached, publishes get `OK false "error: storage full"` and reads keep working |
| `rate_*`, `banned_*`, `min_pow_difficulty` | abuse controls (off / permissive by default) |

Defaults that matter: `db_sync = full` (a publish is OK'd only after its
commit is durable), `nip42 = 1` (lazy AUTH: challenged when a request needs
it, as strfry / khatru do), `sync_enabled = 0` (NIP-77 off), `acquire = 0`
and `acquire_repair_secs = 0` (no upstream connections), `projections = 0`.
`bootstrap_relays` lists seven NIP-77-compatible `wss://` relays verified in
docs/NIP77-LIVE.md (offchain.pub, nostr.bitcoiner.social, relay.ditto.pub,
nostr.data.haus, freelay.sovbit.host, relay.angor.io, relay.nos.social).
It is only the seed used when `acquire = 1` or `acquire_repair_secs > 0`
and `acquire_relays` is empty; it does not turn either of those on.
An explicit `acquire_relays` list replaces it (the two are not merged).

## TLS and reverse proxy

The relay speaks plain `ws://`; terminate TLS in a reverse proxy and pass
the WebSocket upgrade through. The matching nginx site (proxy timeouts,
`proxy_buffering off`, forwarded headers) is in `nostrogotho.conf` under
`trusted_proxies`. Make sure clients cannot reach the relay port directly
from an address listed in `trusted_proxies`. Large deployments: see
SCALING.md (file descriptor and proxy-tuple limits).

### NIP-86 management API behind nginx

The operator how-to (config, nginx, WatchTower, Norma, kind lists, kind 10084)
is [NIP-86.md](NIP-86.md). The management API (NOSTR_COMPATABILITY.md "NIP-86") is served on the same
URL as the WebSocket and NIP-11: an HTTP `POST` with
`Content-Type: application/nostr+json+rpc`. The `location /` block above
already carries it. Check four things:

- **Body and headers.** nginx forwards the request body and the
  `Authorization` header by default. Do not add `proxy_request_buffering off`:
  a chunked request body would then reach the relay chunked, and the relay
  refuses it (411; it needs `Content-Length`). Requests are at most 64 KiB
  (413 above that).
- **Client address.** `X-Forwarded-For` must be set as in the snippet, and
  nginx must be in `trusted_proxies`. `blockip`, the failed-auth limit (10 a
  minute per address) and the per-IP limits all use that address. Without it,
  every admin request comes from nginx, and one bad client locks the API for
  everyone for a minute.
- **The signed URL.** Set `nip86_url` to the URL clients see, e.g.
  `nip86_url = https://relay.example.com/`. The relay sees plain HTTP from
  nginx, so it checks the NIP-98 `u` tag against this setting, not against
  the request. The `wss://` form of the same URL is accepted. The request
  path must equal the path of `nip86_url`, so serve the relay at the root,
  or include the prefix in `nip86_url`.
- **Default `auto`.** The API is on when an admin and a public URL both
  resolve. Set `nip86 = off` to disable it even then: NIP-11 does not list
  86, and a management POST is not routed (405, like any other non-GET).
- **Admins and URL.** With no `nip86_admins`, `relay_pubkey` is the admin.
  With `auto` but no admin and no `relay_pubkey`, or with neither
  `nip86_url` nor `relay_url`, the API stays off, one startup line says
  `NIP-86 unavailable: ...`, and NIP-11 does not list 86. Setting
  `nip86 = off` later does not lift durable bans stored in the database.

Smoke test, without credentials: the reply must be a 401 with
`WWW-Authenticate: Nostr`, not a 404 or 405.

```sh
curl -si -X POST -H 'Content-Type: application/nostr+json+rpc' \
  -d '{"method":"supportedmethods","params":[]}' https://relay.example.com/ | head -1
```

Management state (bans, allow lists, NIP-11 overrides, claims) lives in
the database's `mgmt` table, so the backups below cover it.

## Health and readiness

`GET /` with `Accept: application/nostr+json` returns the NIP-11 document
once the relay accepts connections; use it as the readiness probe:

```sh
curl -fsS -H 'Accept: application/nostr+json' http://127.0.0.1:7447/ >/dev/null
```

`stats_log_secs = N` prints counters (queues, sheds, cache, acquisition,
NIP-77) to stderr every N seconds.

## Config reload

The relay re-reads its config file when it changes (checked every second;
`config_reload = 0` turns the watch off) and on SIGHUP
(`ExecReload=/bin/kill -HUP $MAINPID`). Connections and subscriptions stay
open. Limits, relay identity and policy, PoW, NIP-42 mode and rate limits /
bans (ban_file re-read) apply at once; storage, thread, budget and index
settings wait for a restart, and the log says so. An invalid file is
rejected whole and the running config stays (tests/test_reload.py).

## Mirroring (push to / pull from other relays)

Replaces strfry `stream` / `router` and haven's blastr. One `mirror` line
per upstream in nostrogotho.conf (at most 16; a change needs a restart):

```ini
# everything stored from now on, to a public relay
mirror = wss://relay.example.com push
# upload the whole history once, then keep up; only some kinds
mirror = wss://archive.example.org push from=start {"kinds":[0,1,3,10002]}
# a team relay that requires NIP-42 AUTH: push and pull one topic
relay_secret_key_file = /etc/nostrogotho/relay.key
mirror = wss://team.example.net both auth {"#t":["nostrogotho"]}
metrics = 1
```

- Delivery is at least once per upstream. The relay keeps a durable cursor
  per push upstream; a restart, crash or outage resumes from it, so nothing
  stored is lost and at most a window of 256 events is sent twice (the
  upstream answers `duplicate:`).
- Watch it in `/metrics`: `nostrogotho_mirror_lag{url="…"}` (events stored
  here that upstream has not acknowledged; it grows while the upstream is
  down or refusing), `_rejected_total` (refused for good: blocked, invalid,
  pow …; skipped), `_retried_total` (rate-limited, error, auth-required),
  `_reconnects_total`, `_connected`. The shutdown log prints one
  `mirror: <url> cursor=… sent=… ok=…` line per upstream.
- A lag that grows while connected usually means `auth-required:` (add `auth`
  and a `relay_secret_key_file`; the log says so once) or a rate limit at the
  upstream (retries back off up to `acquire_reconnect_max_ms`).
- Two relays mirroring each other (`push` both ways) converge; each event is
  echoed back once and answered `duplicate:`. With `both` on both sides, what
  one pulled from the other is not pushed back.
- Not mirrored: ephemeral events (never stored) and NIP-70 protected events.
- Outbound TLS is the relay's own BearSSL client, verified against
  `acquire_tls_ca_file` (default: the system bundle); nginx stays in front for
  inbound TLS only. `wss://` needs a host name, not an IP address.
- Reconnect and per-connection budgets are the acquire ones
  (`acquire_reconnect_*`, `acquire_queue_max`, `acquire_max_bytes_per_sec`);
  `acquire = 1` is not needed.

## Shutdown and restart

SIGTERM or SIGINT stops intake and closes sessions (a Close frame, 1001, so
clients see a clean close); events already OK'd are
committed (db_sync = full), so a restart loses nothing that was
acknowledged (tests/test_durability.py also covers SIGKILL). To restart
without refusing connections, see the next section. Example
systemd unit:

```ini
[Service]
ExecStart=/opt/nostrogotho/build/main --config /etc/nostrogotho.conf -database /var/lib/nostrogotho/relay.sqlite -port 7447
KillSignal=SIGTERM
TimeoutStopSec=30
Restart=on-failure
LimitNOFILE=1048576
User=nostrogotho
WorkingDirectory=/var/lib/nostrogotho
```

## Restart without dropping clients

SIGUSR2 restarts the relay in place (Linux, like the relay itself), for a new binary or for settings that
are read once at startup (storage, threads, budgets), without a refused
connection and without losing an acknowledged event:

```sh
install -m 755 new-main /opt/nostrogotho/build/main.new && mv /opt/nostrogotho/build/main.new /opt/nostrogotho/build/main
kill -USR2 $(pidof main)            # or: systemctl kill -s USR2 nostrogotho / docker kill -s USR2 <container>
```

(Replace the file with `mv` or `install`, not `cp` over the running binary,
which the kernel refuses.) What happens, in order, in the one process:

1. **Check.** The relay runs the binary now at its path with your arguments
   and `--check-config` (a child process: the config parses, the settings
   validate). If that fails the log says `restart: refused ...` and the
   relay keeps serving; nothing changed.
2. **Stop intake.** It stops accepting but keeps the listening sockets open:
   the kernel keeps completing connections and queues them (the listen
   backlog, `net.core.somaxconn`, 4096 by default), so a connect during the restart is not refused, it waits.
3. **Close clients.** Every WebSocket gets a Close frame (1001, "going
   away") and up to `NG_STOP_GRACE_MS` (default 1000) to answer; whoever has
   not answered is cut. Clients reconnect, through nginx as usual, and
   resubscribe.
4. **Commit and close.** Plugin stop hooks run first (the NIP-05 verifier
   joins and prints its counters). The acquire/mirror thread stops and
   hands each settled push cursor to the writer as a job. The writer
   commits those cursors and whatever else it has queued, the workers
   drain and the database connection is closed (SQLite folds the WAL into
   the file when the last connection closes). Nothing is acknowledged after this point.
5. **Exec.** The same pid executes the binary, passing the listening sockets
   in `NG_LISTEN_FDS`. The new image opens the database (migrating the
   schema if needed), adopts the sockets, and serves the queued
   connections. The log shows `restart: exec ...`, then `adopted N inherited
   listening socket(s)` and the usual `listening on :PORT` line.

The gap clients see is steps 3 to 5. Measured on an idle relay with an
empty database: 0.36 s from the signal to the new `listening on` line, and
the first 0.1 to 0.2 s of that (the watcher's 100 ms tick and the check)
happen before any client is touched. It grows with the database open and
memidx snapshot load, and by up to the grace period if a client does not
answer the Close. There is never more than
one process, so never more than one SQLite writer: the new image takes the
database only after the old one closed it (and a second relay started by
hand on the same file is refused: `database ... is in use by another
process`, an flock on the database file).

nginx needs nothing special: `proxy_connect_timeout` and
`proxy_read_timeout` (the usual 60 s) are longer than the gap. A WebSocket
client sees a clean close (1001) and reconnects.

**What is not hitless**

- Events a client sent but the relay had not yet acknowledged when the Close
  went out get no OK; the client resends after reconnecting (the duplicate
  check makes that safe, an OK'd event is never lost or stored twice).
  tests/test_zdr.py publishes through three restarts and checks this.
- Subscriptions, rate-limit buckets, the query cache and the NIP-86 replay
  window are in memory and start empty (expected: a retry of the same
  NIP-98 event is processed again, not served from the cache). Clients
  resubscribe themselves. tests/test_nip86.py.
- A NIP-86 request whose reply was still pending is cut; a client retries.
- The NIP-05 verifier thread is stopped and started again; verification
  records are durable. tests/test_nip05.py.
- Changing `--port` (or the bind address) is not handed over: the new
  image binds the port itself and the log says so.
- If the new binary passes the check but fails after the exec (a database
  it refuses, for instance), the process exits non-zero: that is an
  ordinary restart from here, and systemd's `Restart=on-failure` brings it
  back. Take a `--backup` before an upgrade, as always. A SIGKILL at any
  point of the handover is the crash case: the next start recovers from the
  WAL (tests/test_zdr.py kills at seven points).
- SIGTERM or SIGINT during a restart cancels the exec and shuts down.

**systemd socket activation** also works, and makes even a crash restart
hitless for new connections, because systemd, not the relay, owns the
socket (the relay adopts `LISTEN_FDS` when `LISTEN_PID` is its pid):

```ini
# nostrogotho.socket
[Socket]
ListenStream=127.0.0.1:7447
[Install]
WantedBy=sockets.target
```

```ini
# nostrogotho.service (add to the unit above): same pid before and after SIGUSR2
ExecReload=/bin/kill -HUP $MAINPID
```

`systemctl reload` stays the live config reload; use `systemctl kill -s
USR2 nostrogotho` for the restart. Without the socket unit, the relay binds
its own socket at first start and hands it to its successors.

## Backup and restore

```sh
./build/main -database relay.sqlite --backup /backups/relay-$(date +%F).sqlite   # online, while serving
./build/main -database /backups/relay-2026-11-28.sqlite --check-db               # integrity + event count
```

`--backup` takes a consistent copy (SQLite VACUUM INTO) while the relay
keeps serving, integrity-checks it and refuses to overwrite an existing
file. To restore, stop the relay, replace the database file with the
backup (remove stale `-wal`/`-shm` files next to the old one) and start.

## Upgrades

Schema changes are applied at startup, each step in one transaction: an
interrupted upgrade leaves the previous layout and the next start redoes
it (tests/test_migration.py). A database written by a newer build is
refused at startup and left unchanged. Take a `--backup` before upgrading.

## Profiles (configuration presets)

| profile | keys |
|---|---|
| personal | `members_only = 1` or `rate_*` tight, `nip42 = 1` |
| public | defaults + `relay_url`, `trusted_proxies`, `rate_*`, `min_pow_difficulty` as needed |
| proxy / cache | `acquire = 1` (seeds from `bootstrap_relays` unless `acquire_relays` is set), `acquire_fetch_misses = 1` |
| archive / sync peer | `sync_enabled = 1` (NIP-77), optionally `acquire = 1` and `acquire_repair_secs` (repair uses the same seed) |
| search | `search = 1` (default), `query_cache_mb` |

NIP-50 search is eventually consistent (the index is fed after OK). The
`search` comments in nostrogotho.conf and docs/PERF-REFACTOR.md §8 describe
the lag cap and the drain-when-queries-are-quiet rule.

## Container

The repository root has a two-stage `Dockerfile` (Debian bookworm-slim,
gcc build stage; runtime image ~91 MB, non-root uid 10001, `/data`
volume, port 7447, `STOPSIGNAL SIGTERM`). Verified with podman 5.4
(2026-11-28): build, NIP-11, publish + REQ, clean SIGTERM stop (exit 0,
<0.5 s), data kept across restart, `--export` / `--check-db` via exec.

```sh
podman build -t nostrogotho .           # or docker build
podman run -d --name relay -p 7447:7447 -v ngdata:/data nostrogotho
podman exec relay nostrogotho --db /data/relay.sqlite --export > dump.jsonl
podman exec relay nostrogotho --db /data/relay.sqlite --backup /data/copy.sqlite
```

The image is built with `-march=x86-64-v2` so it runs on any recent
x86-64 host; for a host-tuned binary pass
`--build-arg NG_OPT="-O3 -march=native -flto=auto"`. Mount your own
config over `/etc/nostrogotho.conf` (set `relay_url`). Not built by the
gate.

## Export / import (JSONL)

`--export` writes every stored event as one JSON object per line, oldest
first, from one read snapshot (safe while a relay serves the database);
the format is strfry's `export`/`import` format (verified both ways with
50k events). `--import file` (`-` = stdin) ingests such a file while
serving, through the normal admission path (signatures, policy,
replaceable and deletion rules), and logs
`import: imported FILE: sent=.. imported=.. duplicate=.. rejected=..`.
