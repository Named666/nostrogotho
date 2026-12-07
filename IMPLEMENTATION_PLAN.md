# Nostrogotho Implementation Plan

**Based on comprehensive codebase audit — 2026-10-02**

---

## Executive Summary

Nostrogotho is a **well-architected C99 Nostr relay** with a capability-based plugin system supporting hot reload. It implements 11 NIPs cleanly but has **significant gaps vs. production relays** (strfry, nostr-rs-relay) in NIP coverage, operational features, and production hardening.

**Goal**: Transform from "excellent architecture demo" → "production-ready relay" while preserving the clean capability model.

---

## Phase 1: Production Hardening (Weeks 1-4)

### 1.1 Rate Limiting & DoS Protection

| Task | File | Effort |
|------|------|--------|
| Add per-connection rate limit counters to `connection_session_t` | `src/relay/connection_session.h/c` | 2 days |
| Implement token bucket for EVENT/REQ/COUNT per pubkey | `src/nips/nip42.c` (new pub policy) | 3 days |
| Add IP-based connection limit + ban list (CIDR support) | `src/relay/relay.c` + new `src/nips/nip_ban.c` | 4 days |
| Config: `max_events_per_minute`, `max_reqs_per_minute`, `ban_duration` | `src/relay/config.h/c` | 1 day |

**Acceptance**: 10k concurrent connections, 100 EVENT/sec/pubkey sustained without OOM.

### 1.2 SQLite Hardening

| Task | File | Effort |
|------|------|--------|
| Enable WAL autocheckpoint (`PRAGMA wal_autocheckpoint=1000`) | `src/storage.c` init | 0.5 day |
| Add connection pool (3-5 read conns, 1 write) | `src/storage.c` + `storage.h` | 5 days |
| Add `storage_backup(path)` for hot backups | `src/storage.h/c` | 2 days |
| Add `PRAGMA busy_timeout=5000` | `src/storage.c` | 0.5 day |
| Schema version table + migration framework | `src/storage.c` + new `src/storage_migrate.c` | 3 days |

**Acceptance**: Zero WAL growth over 24h; backup/restore < 30s for 1M events.

### 1.3 Admin HTTP API

| Endpoint | Purpose | Effort |
|----------|---------|--------|
| `GET /admin/stats` | Connections, events, subs, memory, uptime | 2 days |
| `POST /admin/ban` | Ban pubkey/IP/CIDR with reason + expiry | 3 days |
| `POST /admin/unban` | Remove ban | 1 day |
| `POST /admin/purge` | Delete events by pubkey/kind/time range | 3 days |
| `GET /admin/bans` | List active bans | 1 day |
| `POST /admin/config/reload` | SIGHUP-style config reload | 2 days |
| `GET /health` | Liveness/readiness for k8s | 1 day |

**Auth**: Shared secret via `ADMIN_TOKEN` env var (HMAC on request).

### 1.4 NIP-62 Vanish Tombstone

```c
// In nip62.c - add publication policy to prevent re-broadcast
static bool nip62_pub_policy(connection_id_t id, const event_t *ev, char *reason, size_t reason_size, void *ctx) {
    // Check if event author has vanish tombstone covering ev->created_at
    // Return false with "restricted: pubkey vanished" if so
}
```

| Task | Effort |
|------|--------|
| Add `vanish_tombstone` table (pubkey, vanished_at) | 1 day |
| Publication policy hook in nip62_caps[] | 1 day |
| Query policy to reject REQ from vanished pubkeys | 1 day |

---

## Phase 2: NIP Parity — Core Missing NIPs (Weeks 5-12)

### 2.1 Low-Effort NIPs (1-2 days each)

| NIP | Title | Implementation |
|-----|-------|----------------|
| **10** | Threading | Validate `e` tag marker ∈ {root, reply, mention} in nip01; index marker |
| **12** | Hashtags | Already works via `event_tag_get_all("t")` — add to NIP-11 `supported_nips` |
| **18** | Quote Repost | Add `q` tag to nip01 index (`e`/`p`/`a`/`q`) |
| **20** | Command Results | Extend `protocol_serialize_ok` with error codes: `error:`, `warning:`, `notice:` |
| **25** | Reactions | Index `k` tag; `event_tag_value("k")` → int kind |
| **44/65/66** | Relay Discovery | Extend NIP-11 doc with `relays` array + `NIP-65`/`NIP-66` metadata |

### 2.2 Medium-Effort NIPs (1-2 weeks each)

| NIP | Title | Approach |
|-----|-------|----------|
| **19** | Bech32 (npub/nsec/note/naddr/nevent) | Add `src/crypto/bech32.c` (public domain); helpers in `nip_env.h`: `nip_env_pubkey_to_npub()`, `nip_env_event_id_to_note()`, `nip_env_naddr_from_coord()` |
| **22** | Long-form Content (kind 30023) | Already supported via NIP-33 (addressable); add markdown rendering hints to NIP-11 |
| **28** | Public Chat | Kinds 40-44; add to nip01 kind handler; delivery policy = participants in `p` tags |
| **50** | Search | Add SQLite FTS5 virtual table `event_fts(content, tags)`; map `filter.search` to FTS query; index on insert |
| **51** | Lists | Kind 30000-39999 (addressable); `d` tag = list ID; `a` tags = items; relay stores, clients manage |
| **52** | Calendar Events | Kinds 31922-31923; time-range tags; query by `since`/`until` + kind |
| **64** | WoT (Web of Trust) | Kind 30000+; scoring algorithm; publish `scored` events |

### 2.3 High-Effort NIPs (2-4 weeks each)

| NIP | Title | Dependencies |
|-----|-------|--------------|
| **49** | Private Group Chat | NIP-44 (encryption) + NIP-17 + NIP-59 |
| **57** | Lightning Zaps | NIP-44 + LNURL library + `lnurl` tag handling |
| **60** | Cashu Ecash | NIP-44 + Cashu library |
| **70** | Protected Payloads | NIP-44 encryption layer |
| **73** | External Content | Blobs storage + `url` tag + MIME handling |
| **78** | App Data | Kind 30078 (addressable); per-app `d` tag namespace |

---

## Phase 3: Scaling & Observability (Weeks 13-20)

### 3.1 Metrics & Observability

| Feature | Implementation |
|---------|----------------|
| **Prometheus `/metrics`** | Add `src/nips/nip_metrics.c` with counters: `events_total`, `events_rejected`, `subscriptions_active`, `db_query_duration_seconds`, `ws_connections`, `auth_success`, `auth_failed` |
| **Structured JSON Logging** | Extend `log.h` with `log_json()`; output to stdout for Loki/Fluent Bit |
| **Distributed Tracing** | OpenTelemetry C SDK; trace REQ→storage→delivery |
| **Health Checks** | `/health` (liveness) + `/ready` (readiness: DB responsive, not overloaded) |

### 3.2 Configuration Reload

| Task | File |
|------|------|
| SIGHUP handler → `relay_config_load()` + `nip_composition_run_init()` | `src/main.c` |
| Runtime config changes without restart: limits, PoW, auth | `src/relay/config.c` |
| Ban list persistence across reload | `src/nips/nip_ban.c` |

### 3.3 Benchmark & Load Testing

| Tool | Implementation |
|------|----------------|
| `nob bench` | Build `build/bench` using `wrk`/`wrk2` or custom C client |
| Scenarios | `EVENT` publish throughput, `REQ` latency (p50/p99), `COUNT` accuracy, subscription fanout |
| CI Integration | GitHub Actions: run bench on PR, fail if p99 > 2x baseline |

---

## Phase 4: Advanced Features (Weeks 21-32)

### 4.1 PostgreSQL Backend Option

| Task | Effort |
|------|--------|
| Abstract `storage_context_t` further (already done) | — |
| Implement `storage_context_init_postgres()` | 2 weeks |
| Connection pooling (PgBouncer or native) | 1 week |
| Migration tool: SQLite → PostgreSQL | 1 week |
| Config: `database_url` = `postgresql://...` | 1 day |

### 4.2 Clustering / Replication

| Approach | Effort |
|----------|--------|
| **Leader-follower**: One write node, N read replicas (PostgreSQL streaming replication) | 3 weeks |
| **Event sync protocol**: Custom NIP for relay-to-relay sync (like strfry-relay) | 4 weeks |
| **Shared nothing**: Each relay independent, clients multi-homed | 0 (client-side) |

### 4.3 WASM Plugin SDK

| Component | Effort |
|-----------|--------|
| WASM runtime (wasm3 or wasmtime) embedded in host | 3 weeks |
| Guest SDK: `nostrogotho-plugin-sdk` (C/Rust/Go → WASM) | 2 weeks |
| Capability ABI over WASM (import/export functions) | 2 weeks |
| Hot reload: swap WASM module without process restart | 1 week |
| Sandbox: no host access except `Nhr_Host` services | 1 week |

---

## Phase 5: Developer Experience (Ongoing)

### 5.1 Tooling

| Tool | Command | Effort |
|------|---------|--------|
| Admin CLI | `nob admin stats/ban/purge` | 2 days |
| Benchmark | `nob bench` | 3 days |
| Fuzzing | `nob fuzz` (AFL++ on protocol parser) | 2 days |
| Generate OpenAPI spec | `nob openapi` from `protocol.h` | 2 days |
| VS Code launch.json | Debug host + module | 1 day |

### 5.2 Documentation

| Doc | Status |
|-----|--------|
| NIP Template Guide (which capability to pick) | New |
| Schema Migration Guide | New |
| Admin API Reference | New |
| Plugin Development Tutorial | New |
| Architecture Decision Records (ADRs) | New |

---

## Risk Register

| Risk | Likelihood | Impact | Mitigation |
|------|------------|--------|------------|
| SQLite bottleneck at scale | High | High | Phase 3.1 connection pool; Phase 4.1 PostgreSQL |
| NIP-44 dependency for NIP-17/49/57/60/70 | Medium | High | Add `libnip44` as optional dep; gate behind config |
| Hot reload breaks with schema changes | Medium | Medium | Schema version + migration framework (Phase 1.2) |
| Single-threaded event loop limits throughput | Medium | Medium | Connection pool helps; clustering for horizontal scale |
| Missing NIPs block client adoption | High | Medium | Phase 2 prioritizes client-visible NIPs (10,12,18,19,20,25,50) |

---

## Resource Estimates

| Phase | Engineer-Weeks | Key Dependencies |
|-------|----------------|------------------|
| 1. Production Hardening | 4 | None |
| 2. NIP Parity | 8 | Phase 1 complete |
| 3. Scaling & Observability | 4 | Phase 1 complete |
| 4. Advanced Features | 12 | Phase 3 complete |
| 5. DX / Docs | 4 (ongoing) | Parallel |

**Total: ~32 engineer-weeks** (1 senior + 1 mid for 4 months)

---

## Success Metrics

| Metric | Target |
|--------|--------|
| **NIP Coverage** | 35+ (match strfry/nostr-rs-relay core) |
| **Max Connections** | 50k concurrent (with connection pool) |
| **EVENT Throughput** | 10k/sec sustained |
| **REQ Latency (p99)** | < 100ms for 1M events |
| **Uptime** | 99.9% (graceful reload, no data loss) |
| **Test Coverage** | 80%+ integration + fuzzing |
| **Bench Regression** | CI fails if p99 latency regresses > 20% |

---

## Appendix: NIP Implementation Priority Matrix

```
EFFORT →
      Low (1-2d)    Med (1-2w)    High (2-4w)
┌─────────────────────────────────────────────────┐
│ 10, 12, 18, 20, 25, 44, 65, 66                 │  HIGH IMPACT
│ (client-visible, low effort)                    │
├─────────────────────────────────────────────────┤
│ 19 (bech32), 22, 28, 50, 51, 52, 64            │  MEDIUM IMPACT
│ (needs lib/infra, enables features)             │
├─────────────────────────────────────────────────┤
│ 49, 57, 60, 70, 73, 78                         │  NICHE
│ (needs crypto/payments, smaller audience)       │
└─────────────────────────────────────────────────┘
IMPACT ↑
```

---

## Appendix: File Ownership Map

```
src/
├── main.c                 → Entry, config, signals
├── nostrogotho.h/c        → Core types (event, filter, tag)
├── crypto.h/c             → SHA256, secp256k1, event validation
├── storage.h/c            → SQLite backend + unified scope API
├── log.h/c                → Structured logging
├── relay/
│   ├── relay.h/c          → Runtime, dispatch, composition
│   ├── config.h/c         → Config load/validate
│   ├── config_file.c      → JSON config
│   └── connection_session.h/c → Session + auth state
├── transport/
│   └── server.h/c         → Mongoose loop (pure transport)
├── protocol/
│   ├── protocol.h/c       → Parse/serialize
│   ├── parser.c           → JSON → protocol_message_t
│   ├── filter_builder.h/c → Fluent filter construction
│   ├── event_tags.h/c     → Generic tag API
│   └── tag_iter.h/c       → Low-level tag iteration
├── subscriptions/
│   └── subscription_manager.h/c → Sub lifecycle + matching
├── nips/
│   ├── nip_capability.h/c → Registry + composition
│   ├── nip_env.h/c        → Host services for NIPs
│   ├── nip_template.c     → Scaffold (excluded from build)
│   ├── nip01.c            → Basic protocol + replaceable/addressable
│   ├── nip09.c            → Deletion (kind 5)
│   ├── nip11.c            → Relay info document
│   ├── nip13.c            → PoW
│   ├── nip17.c            → Gift-wrap gating
│   ├── nip26.c            → Delegation
│   ├── nip40.c            → Expiration + GC
│   ├── nip42.c            → Auth (multi-pubkey)
│   ├── nip45.c            → COUNT
│   ├── nip62.c            → Vanish (kind 62)
│   └── nip67.c            → EOSE hints
└── nhr.h/c                → Hot reload ABI + runtime
```

---

## Appendix: Quick Wins (Do This Week)

- [ ] Add `NIP-10`, `NIP-12`, `NIP-18`, `NIP-20`, `NIP-25` to `supported_nips` in `nip11.c`
- [ ] Add `PRAGMA wal_autocheckpoint=1000` in `storage.c` init
- [ ] Add `nob admin stats` command
- [ ] Document `nip_template.c` with capability selection guide
- [ ] Add `ADMIN_TOKEN` env var + `/health` endpoint
- [ ] Fix NIP-62 re-broadcast gap (tombstone publication policy)

---

*Generated from audit 2026-10-02. Update as phases complete.*