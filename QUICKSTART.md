# Quick Start

## Requirements

Linux (x86-64 or AArch64) with GCC or Clang. Everything else is vendored in
`thirdparty/` (SQLite, secp256k1, uSockets, BearSSL). A native Windows build
of the relay is not supported; use WSL2. The tests use Python 3 with
`coincurve` (`/workspace/ngvenv` on the dev box).

## Build

```sh
cc -o nob nob.c && ./nob            # build/main, build/ngload, build/ngws_bench_server
NG_SAN=address,undefined ./nob      # build/main_address,undefined (or NG_SAN=thread)
```

## Start Locally

```sh
./build/main --port 7447 --db ./relay.sqlite --config ./nostrogotho.conf
curl -H "Accept: application/nostr+json" http://localhost:7447/   # NIP-11
```

`--port 0` binds any free port and prints it in the startup line
(`listening on :N`). Every runtime setting is a key in `nostrogotho.conf`
(the shipped file lists them with their defaults).

## Public Deployment

Terminate TLS in nginx (or another proxy) and set `relay_url` to the public
`wss://` URL (NIP-42 and NIP-62 check it). Keep the database on persistent
storage and back it up online with `./build/main --db … --backup file`. The
full guide (systemd, nginx, health, reload, upgrades, export/import) is
[docs/DEPLOYMENT.md](docs/DEPLOYMENT.md).

## Validate A Change

```sh
tools/test_fast.sh      # build (0 warnings), strict check, C tests, parallel suite (~2 min)
tools/test_full.sh      # + clang strict, cppcheck, ASan/UBSan and TSan tiers (~8 min)
tools/loop.sh -n        # build + only the tests mapped to the changed files
tools/loop.sh           # ... + interleaved realistic benchmark vs tools/loop.baseline
```

See [README.md](README.md) for NIP support and
[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) for how the relay is built.
