# Explore: production contracts (REQ/filter/storage, NIP-42, NIP-13, subs, hot-reload, NIP-50)

Baseline: working tree at commit `fda3c00` with many uncommitted modifications (refactor in progress). All paths relative to repo root. Read-only exploration; nothing built or run.

---

## 1. NIP "documents" — where they actually live

- `src/nips/` is **C implementations, not markdown docs**. One `.c` per NIP, self-registered via `NIP_REGISTER` constructor macro (`src/nips/nip_capability.h:312`). Adding/deleting the file adds/removes the feature.
  - Files present: `nip01.c`, `nip05.c`, `nip09.c`, `nip10.c`, `nip11.c`, `nip12.c`, `nip13.c`, `nip17.c`, `nip18.c`, `nip20.c`, `nip25.c`, `nip26.c/.h`, `nip32.c`, `nip38.c`, `nip40.c`, `nip42.c/.h`, `nip45.c`, `nip51.c`, `nip62.c`, `nip67.c`, `nip70.c`, `nip88.c`, plus infra `nip_capability.c/.h`, `nip_env.c/.h`, `ip_template.c` (typo for `nip_template.c`). No `nip50.c` exists.
  - Registered NIP numbers (from `NIP_REGISTER(nipXX, ...)` lines): 01, 05, 09, 10, 11, 12, 13, 17, 18, 20, 25, 26, 32, 38, 40, 42, 45, 51, 62, 67, 70, 88.
- The **markdown NIP documents** the question names are in `thirdparty/nips/` (git submodule of nostr-protocol/nips): `01.md`–`99.md` plus `5A.md`, `7D.md`, `A0.md`, `A3.md`, `A4.md`, `AC.md`, `B0.md`, `B7.md`, `BE.md`, `C0.md`, `C7.md`, `CC.md`, `EE.md`, `F4.md`, `README.md` (101 docs). Purpose: vendored spec reference only; not compiled.

## 2. REQ filter → storage path

Chain: `handle_req` → `query_events` → `subscription_manager_query` → `query_with_new_api` → `filter_to_scope` → `storage->find_events`.

- **Parse**: `json_parse_filter` — `src/json_util.c:1043`. Handles `ids`, `authors` (each item must be exact 64-char lowercase hex, ≤256 items, `is_hex_64` `json_util.c:876`), `kinds` (≤256), `#x` tags (`#e`/`#p` values also must be 64-hex, `append_filter_tag` `json_util.c:966`), `since`, `until`, `limit` (default 500, silently clamped to 500), `search`. Unknown keys are silently ignored. No `offset` field exists in `filter_t` (`src/nostrogotho.h:114-132`).
- **REQ entry**: `handle_req` — `src/relay/relay.c:1330`. Invalid sub-id/0 filters → `CLOSED ["error: invalid filter"]`; REQ-only limit clamp to `config.max_query_limit` (default 500) at `relay.c:1355-1363`; >max subscriptions → `CLOSED ["error: too many subscriptions"]`; query-policy reject → `CLOSED [auth-required:/restricted: …]` (auth challenge refreshed first), `relay.c:1365-1387`.
- **Filter→scope**: `filter_to_scope` — `src/subscriptions/subscription_manager.c:32`. Maps: ids→`scope.ids`, authors→`scope.pubkeys`, kinds→`scope.kinds`, tags→flat `tag_names`/`tag_values` (one pair per value; storage groups by name → OR within a name, AND across names), since→`created_at_at_or_after`, until→`created_at_at_or_before`, limit→`scope.limit`, search→`scope.search`. Nothing in `filter_t` is dropped; there is no other field.
- **Scope→SQL**: `build_where_clause` — `src/storage.c:115`. `scope.search` **does reach SQL**: `content LIKE ?` with `%<raw filter->search>%` (`storage.c:344-359`, case-insensitive ASCII LIKE by default). The raw string is NOT escaped (`escape_like` exists at `storage.c:477` but has no production caller), and it is the *whole* search string including NIP-50 `key:value` tokens (see §8/§9).
- **Stub**: `filter_to_json` — `src/protocol/filter_builder.c:248-269` always returns the literal `"{}"` (placeholder comment, no builder use). No callers anywhere in `src/`. Related: `filter_builder_new` defaults `limit = 500` (`filter_builder.c:20`), `filter_builder_limit` clamps to 500 (`filter_builder.c:209`).
- Multiple filters: OR, deduplicated by event id. One shared limit per query taken from `filters[0]` (`subscription_manager.c:239-240`), not per filter; storage fetch uses `limit+1` to compute `has_more`.

## 3. Storage layer

`src/storage.c` / `src/storage.h`; interface `storage_context_t` filled by `storage_context_init_sqlite3` (`storage.c:1875`).

- **Insert**: `storage_insert_record` → static `insert_record` (`storage.c:604`), columns `id, pubkey, created_at, kind, tags, content, sig`, UNIQUE(id), generic tag index rows inserted after success; `STORAGE_DUPLICATE` on constraint. Replaceable/addressable upserts: `storage_upsert_replaceable` (`storage.c:1304`), `storage_upsert_addressable` (`storage.c:1389`). Publish path: relay appends to cache (`event_cache_append`/`_owned`, `relay.c:1693/1696`), durable/fast-path kinds go straight to `relay->storage->insert_record` (`relay.c:1738`); write-behind writer commits via `event_cache_write_batch` (`src/event_cache.c:732`).
- **Query**: `storage_find_events` (`storage.c:866`), `storage_find_events_tx` (`storage.c:1126`); ORDER BY `created_at DESC, id DESC`; LIMIT/OFFSET appended only if set; `limit == 0` = unlimited; ownership transferred to caller. `get_event_by_id` (`storage.c:526`).
- **Delete**: `storage_delete_events` (`storage.c:979`) — refuses empty scope (no full-table delete), honors `scope.limit`; `storage_delete_events_tx` (`storage.c:1187`); NIP-09 helpers `delete_record_by_id_and_pubkey` (`storage.c:652`), `delete_record_by_kind_and_pubkey` (`storage.c:702`); tag-index cleanup `free_event_tag_indexes` (`storage.c:690`).
- **COUNT (NIP-45)**: `storage_count_events` (`storage.c:930`, ignores limit/offset) exists but is used **only by tests and the NHR shim** — the wire `COUNT` path does not call it. `handle_req(do_count=true)` → `query_with_new_api` count branch (`subscription_manager.c:146-233`) which materializes rows with `find_events`, re-verifies with `matches_filter`, applies `can_deliver`, dedupes across filters, then scans the event cache too. Consequence: each filter's `scope.limit` (default 500) caps the counted rows; COUNT is capped at 500 per filter unless the client sends a smaller limit.
- **Expiration cleanup**: `nip40_garbage_collect` (`src/nips/nip40.c:62`) pages via `find_events` (limit 256, offset adjusted for deletions), tests `nip40_event_is_expired_at` (inclusive `expiration <= now`), deletes by id via `delete_events`; registered as a maintenance capability at 60 000 ms (`nip40.c:147`); the relay arms one timer at the smallest registered interval (`relay_schedule_maintenance`, `relay.c:253-269`) and runs all handlers (`plugin_timer_fn`, `relay.c:2035`). Publish rejects expired (`nip40_publication_policy_fn`), delivery suppresses expired (`nip40_delivery_policy_fn`) — tests can assert both without waiting for GC.
- **Known gaps**: COUNT not using `storage_count_events` (500 cap, in-memory dedupe); search LIKE unescaped; `escape_like` dead in production.

## 4. NIP-42 AUTH

All in `src/nips/nip42.c`; public API `src/nips/nip42.h`; session state in host-owned `connection_session_t` (`src/relay/connection_session.c`) via `nip_env` shims (`src/nips/nip_env.c`).

- **Challenge generation**: `nip42_make_challenge` (`nip42.c:88`) → 8 random bytes hex (16 chars); `nip42_open_by_id` / `nip42_open_challenge_by_id` (`nip42.c:102/110`) store it in the session; `nip42_send_auth_challenge` (`nip42.c:132`) sends `["AUTH", challenge]` (`protocol_serialize_auth`, `src/protocol/protocol.c:263`). Sent automatically on connect (`nip42_connection_on_connect`, `nip42.c:489`) and refreshed before `CLOSED` on auth-required (`relay.c:1377`, `1424`) and via `nip42_send_auth_challenge_fn` cap.
- **Validation**: `nip42_authenticate_by_id` (`nip42.c:304`), invoked from `nip42_message_intercept_fn` (`nip42.c:506`) when `PROTOCOL_CMD_AUTH` carries an event; replies `OK` true/false (`protocol_serialize_ok`); returns false when no signed event so malformed AUTH falls through to `NOTICE ["error: invalid auth"]` (`relay.c:1931-1944`).
- **Checks that exist**: `event->kind == 22242`; `nip_env_accepts_event(event)` → `check_event()` (event-id hash + Schnorr sig + NIP-26 delegation, `src/crypto.c:425/442`); freshness `llabs(now - created_at) > 600` rejected (10-minute window, past AND future); `challenge` tag must equal the session challenge (`event_tag_has_value`, case-sensitive strcmp); `relay` tag **required** (empty/missing rejected) and, when `service_url` is configured, value compared after `nip42_normalize_relay_url` (scheme+host lowercased, default ports dropped, path stripped, IPv6-safe; `nip42.c:157`); success → `nip_env_session_add_auth` (multi-pubkey auth, dedupe in `connection_session_add_auth_pubkey` `connection_session.c:135`).
- **Replay-protection state**: none beyond the per-connection challenge string and the dedupe list — no used-challenge tracking, no challenge TTL, no single-use invalidation. A replayed (still-fresh) AUTH event on the same connection passes again but is idempotent (pubkey dedupe); cross-connection replay fails the challenge-tag comparison because challenges are per-session. `nip42_close_by_id` clears challenge+pubkeys at disconnect.
- **Additional guards**: kind 22242 in the EVENT path rejected (`nip42_kind_process`, `nip42.c:464`); write gate requires ≥1 authenticated pubkey ("auth-required: authentication required for event writes", `nip42.c:547-553`); NIP-70 `-` tag events must match an authenticated author; kind-4 DM visibility per-event via `nip42_delivery_policy_can_deliver` (`nip42.c:674`); REQ/COUNT early reject `nip42_query_authorize_fn` (`nip42.c:696`) — every DM-targeting filter must be authorized.

## 5. NIP-13 PoW

`src/nips/ip13.c` (`nip13.c`).

- Gate: `nip13_publication_policy_accept_publish` (`nip13.c:99`); if `config->min_pow_difficulty <= 0` everything is accepted unconditionally (`nip13_lifecycle_init`, `nip13.c:89`); default is 0 (`DEFAULT_MIN_POW`, `src/relay/config.c`); env `MIN_POW_DIFFICULTY`, CLI `--min-pow`.
- Required = max(committed target, min_difficulty). Committed target parsed by `nip13_committed_target` (`nip13.c:58`): scans tags, **first tag named `nonce` wins** (`return target` inside the loop — later `nonce` tags are ignored), reads element index **2** (the difficulty; element 1 is the nonce string), accepts only integer `1..256`; missing/invalid → 0.
- Actual difficulty: `nip_env_count_leading_zero_bits(event->id)` → `count_leading_zero_bits` (`src/crypto.c:897`), exact bit count with the nibble table; returns 0 for non-hex.
- Non-kind-1 events are **not exempt** — the policy is kind-agnostic and applies whenever `min_pow_difficulty > 0` (test 5/8 in `tests/test_nip13.js` assert this). Rejection reason is `"pow: difficulty %d is less than required %d"`.
- Caveats: `nip13_committed_target(event)` is called before the `event == NULL` check (`nip13.c:109-111`). `tests/test_nip13.js` test 7 assumes first-nonce-wins and can be flaky because it never ensures the event is actually below the committed target.

## 6. Subscription handling

- **Literal 50**: `#define DEFAULT_MAX_SUBSCRIPTIONS 50` — `src/relay/config.c:10`, applied in `relay_config_init` (`config.c:73`). Also used by the generated default config JSON (`src/relay/config_file.c:471`) and `tests/config.json:7`; `tests/test_integration.js:169` uses `maxSubs = 50` default. Enforced twice: `handle_req` (`relay.c:1389`, `count >= max` → `CLOSED ["error: too many subscriptions"]`) and `subscription_manager_create_subscription` (`subscription_manager.c:613`). Note `subscription_manager_create` has a built-in fallback of **20** if passed 0 (`subscription_manager.c:552-557`) — tests that construct it directly see 20, the relay path passes 50.
- **Filters per subscription**: max 10 (`tests/config.json`, `DEFAULT_MAX_FILTERS` in `config.c`); enforced at parse — exceeding it fails `protocol_collect_filters` and the client gets `NOTICE ["error: invalid filter"]` (`src/protocol/parser.c:47-50`, `relay.c:1879-1889`).
- **Lifecycle** (what functional tests can assert):
  - REQ: creates/replaces subscription (`subscription_manager_create_subscription`, same id on same connection is replaced), then events (`["EVENT", sub, {...}]`) then EOSE. Duplicate subscription id in one REQ replaces the old one, no CLOSED.
  - EOSE: `protocol_serialize_eose` (`src/protocol/protocol.c:191`) always emits a third element: `["EOSE", sub, ["finish"|"more"]]`, with `"auth"` prepended when a NIP (NIP-17 gift-wrap) requests the auth hint. `has_more` is a hint only — no pagination is served.
  - CLOSE: removes the subscription silently (no response frame); `CLOSED` is only sent as a reject. Disconnect removes all subscriptions for the connection (`relay.c:1001-1022`, `remove_subscriptions` `relay.c:1073`).
  - EVENT (live): `subscription_manager_match_and_deliver` (`subscription_manager.c:1148`) → `sub_collect_locked` (pubkey/kind index narrowing + `matches_filter`), then `can_deliver` veto per connection, then send.
  - COUNT: `["COUNT", sub, {"count": N}]` (`src/nips/nip45.c:19`, fallback `protocol_serialize_count` `protocol.c:214`); no subscription is created; no EOSE.
- **Max connections**: none. No `max_connections` in `relay_config_t` (`src/relay/config.h`) or the transport (`src/transport/server.c` only calls `mg_http_listen`); connection ids grow monotonically (`relay.c:989`). Only per-connection subscription/filter/id-length limits exist.

## 7. Hot-reload signalling

- **Mechanism**: file watcher, not IPC/pipe/signal. `relay_arm_hot_watch` (`relay.c:951`) adds a repeating 1000 ms Mongoose timer (`nhr_check_candidate_timer`, `relay.c:1988`) that fingerprints the module file (mtime + size + FNV-1a hash, `module_file_fingerprint` `relay.c:1965`), builds a candidate (deferred publish: two identical fingerprints required), swaps synchronously on the loop thread, and logs `"RELOAD: loaded new module generation"` (`relay.c:2029`). No completion event is emitted anywhere else. Signals in the codebase are only `SIGINT` shutdown (`main.c:325`) and crash handling (`crash.c`).
- **Completion observable**: every load copies the module to a unique image `build/nhr_<pid>_<generation>.dll|.so` (`nhr_runtime_load_generation`, `src/nhr.c:364-377`).
- **What JS tests rely on**: they poll that directory — `tests/test_hotreload_ws.js:52-62` (`loadedGenerations`) and `tests/test_hotreload_integration.js:36-58` (same, plus a `/proc/<pid>/maps` fallback); `tests/hotreload_live_smoke.js` is manual with a fixed 20 s sleep. The audit (`AUDIT_FILTERS_SUBSCRIPTIONS_SEARCH.md` §7/P2-3) explicitly records "replace polling with host IPC notification" as outstanding work, i.e. the IPC does not exist yet.

## 8. Live cache vs storage merge (REQ/COUNT)

`query_with_new_api` (`src/subscriptions/subscription_manager.c:114`):

- REQ branch (per filter): **cache first** (`event_cache_scan_matches`, newest-first, `src/event_cache.c:512` → `event_matches_filter` = same `matches_filter`), then **storage** (`find_events` with `filter_to_scope`, page size `limit+1`), dedupe across cache/storage/filters by event id; holes that can't match filter/limit set `has_more`; only then EOSE. Order is per-filter cache-then-storage, so combined output is not globally `created_at` ordered.
- COUNT branch: same two sources per filter with dedupe; `can_deliver` applied to both.
- **Search applies to both**: cache via `matches_filter`; storage via `scope->search` SQL LIKE prefilter and again via `matches_filter` re-verification. But the two sources disagree for multi-token/extension searches (below), and the cache is scanned before flush, so a search term can return an event live that the same REQ will not return after the 50 ms flush/restart — a merge inconsistency tests can pin only by controlling flush timing.

## 9. NIP-50 search

- **No `nip50.c`** and no capability name containing "nip50": `supported_nips` is derived from capability names (`nip_registry_get_supported_nips`, `src/nips/nip_capability.c:352`), so NIP-11 does **not** advertise 50 even though search works.
- **Matcher**: `matches_filter` search block `src/subscriptions/subscription_manager.c:774-980`. Tokenizes `filter->search` with `strtok_r(" ")` into `search_copy[256]`; a token containing `:` is an extension; every non-extension token **overwrites** `base_term[128]`, so only the **last** plain token is matched (the audit's "both terms matched" claim is stale). Base-term match is a case-sensitive byte substring: `mg_str_contains(content, term)` (`src/json_util.c:13`, plain `memcmp` scan). ⚠️ Current call site passes `mg_str(base_term)` (`subscription_manager.c:843`) while `json_util.h:80` declares `bool mg_str_contains(struct mg_str haystack, const char *needle)` — the `mg_str()` macro (`thirdparty/mongoose/mongoose.h:1597`) makes the second arg a `struct mg_str`, a likely compile error in the current working tree; verify by building.
- **Extensions** (`subscription_manager.c:797-980`): `include:spam` → no-op; `nsfw:true/false` (prevents `#nsfw` tag check; default true, explicit false + no tag → reject); `domain:` compares an event `domain` tag (not nip05), reject when a `domain` tag exists but differs, pass when none; `language:` requires an event `language` tag equal to the 2–3 char code, missing tag → reject; `sentiment:` same shape; unknown keys ignored.
- **Storage prefilter**: `build_where_clause` `content LIKE '%<entire raw search string>%'` (`src/storage.c:344-359`), unescaped. Consequences: (a) `"hello world"` requires the literal 2-word string in stored content while cache matching only checks `"world"`; (b) any `key:value` token makes the LIKE pattern match the literal token text, so extension-only queries return nothing from storage; (c) LIKE is ASCII case-insensitive while `mg_str_contains` is case-sensitive, so `%`-wildcards and case variants are re-normalized only by the in-memory re-check (never gaining rows, but the raw LIKE can exclude rows early).
- **Tests today**: `tests/test_storage.c:477-525` exercises `scope.search` LIKE directly; `tests/tasks.md:31` still lists "Implement search in storage scope" (stale); no end-to-end search test exists in `tests/test_integration.js`.

---

### Cross-cutting risks for the upcoming test work

1. Working tree is mid-refactor (many `M` files vs `fda3c00`); confirm a clean build before trusting any behavioral assertion, especially the `mg_str_contains` call shape at `subscription_manager.c:843`.
2. Search semantics differ by source (whole-string LIKE in storage vs last-token/extension matcher in cache), so "search finds the event" tests must control cache-vs-store placement.
3. COUNT is in-memory and capped by per-filter default limit 500, despite `storage_count_events` existing.
4. Hot-reload completion has no IPC; tests can only observe `build/nhr_<pid>_<gen>` images (or logs at higher verbosity).
5. No max-connections cap exists; only subscription/filter limits (50/10/100) are configurable and enforceable.

### Existing test entry points (context)

- `nob -test` runs C suites then Node suites (`tests/README.md`); suites: `tests/test_storage.c`, `tests/test_json_util.c`, `tests/test_json_fuzz.c`, `tests/test_nip_composition.c`, `tests/test_hotreload.c`, `tests/test_crypto.c`, `tests/test_integration.js`, `tests/test_auth.js`, `tests/test_nip13.js`, `tests/test_nips_10_12_18_20_25.js`, `tests/test_ws.js`, `tests/test_ws2.js`, `tests/test_hotreload_ws.js`, `tests/test_hotreload_integration.js`.
