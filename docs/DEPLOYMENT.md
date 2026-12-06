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

## Shutdown and restart

SIGTERM or SIGINT stops intake and closes sessions; events already OK'd are
committed (db_sync = full), so a restart loses nothing that was
acknowledged (tests/test_durability.py also covers SIGKILL). Example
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
