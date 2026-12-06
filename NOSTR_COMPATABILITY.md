# NOSTR Compatibility & Feature Completeness

> **Status:** Living document — one section per implemented NIP.
>
> **Paths (2026-11-29):** sections written before the relayout name
> `server.c` / `storage.c`. That code now lives in `src/core/relay_core.c`
> (dispatch, `query_events`, `query_sender`, EOSE), `src/core/backend_ngws.c`
> (threads, HTTP / NIP-11 serving) and `src/storage/` (`storage_sqlite.c`,
> `storage_write.c`, `storage_read.c`, `storage_query.c`). The current
> as-built map is [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).
> Each NIP is audited by comparing `src/nips/nip<X>.c` against the reference
> specification in `thirdparty/nips/<X>.md`.
>
> **2026-09-03 audit:** NIP-16 and NIP-33 were consolidated into `nip01.c`
> (both specs are `final mandatory` "Moved to NIP-01"); NIP-40 and NIP-45 were
> wired into the request path; NIP-62 relay-tag enforcement, NIP-13 nonce
> target validation, NIP-26 delegated-author queries and delegator deletion (NIP-26 was later removed),
> NIP-42 `restricted` prefix, and NIP-67 `auth` hint were implemented. NIP-11
> now derives `supported_nips` and `limitation` from real runtime values.
>
> **Status legend**
>
> | Status | Meaning |
> | ------ | ------- |
> | ✅ **Complete** | Spec requirements covered, wired into the server, exercised |
> | 🟡 **Partial** | Core behaviour present, but spec details missing and/or not fully integrated |
> | ⏳ **Infrastructure only** | Helper function exists but is not wired into the request path |
> | 🔌 **Supported-by-other-NIP** | Spec moved/absorbed into another NIP (matches the reference `.md`) |

---

## Summary Table

| NIP | Title | Status | Kind(s) registered | Wired into server |
| --- | ----- | ------ | ------------------ | ----------------- |
| [01](thirdparty/nips/01.md) | Basic Protocol Flow | ✅ Complete | dispatcher core + NIP-16/33 | ✅ |
| [09](thirdparty/nips/09.md) | Event Deletion Request | ✅ Complete | `5` | ✅ |
| [11](thirdparty/nips/11.md) | Relay Information Document | ✅ Complete | HTTP document | ✅ |
| [13](thirdparty/nips/13.md) | Proof of Work | ✅ Complete | (via NIP-01) | ✅ |
| [16](thirdparty/nips/16.md) | Event Treatment | ✅ Complete (→ NIP-01) | `0, 3, 10000-19999` | ✅ |
| [17](thirdparty/nips/17.md) | Private Direct Messages | ✅ Complete | gating only + `auth` hint | ✅ |
| [26](thirdparty/nips/26.md) | Delegated Event Signing | ❌ Removed (deprecated NIP) | — | — |
| [33](thirdparty/nips/33.md) | Parameterized Replaceable Events | ✅ Complete (→ NIP-01) | `30000-39999` | ✅ |
| [40](thirdparty/nips/40.md) | Expiration Timestamp | ✅ Complete | — | ✅ |
| [42](thirdparty/nips/42.md) | Client Authentication | ✅ Complete | `22242` (auth) | ✅ |
| [45](thirdparty/nips/45.md) | Event Counts | ✅ Complete | — | ✅ |
| [62](thirdparty/nips/62.md) | Request to Vanish | ✅ Complete | `62` | ✅ |
| [67](thirdparty/nips/67.md) | EOSE Completeness Hint | ❌ Removed (EOSE is exactly `["EOSE",sub]`) | — | — |
| [86](https://github.com/nostr-protocol/nips/blob/62d5feddb1a12f4d454af3890af5253e7292f1d2/86.md) | Relay Management API | ✅ Complete (all 32 methods; claims and roles with NIP-43) | HTTP JSON-RPC (NIP-98 auth) | ✅ |


---

## NIP-11 — Relay Information Document

**Reference:** `thirdparty/nips/11.md` · **Implementation:** `src/nips/nip11.c`

### What is implemented ✅

- **`name`** — `"nostrogotho"`.
- **`supported_nips` advertisement** — `[1, 9, 11, 13, 16, 17, 26, 33, 40, 42, 45, 62]`,
  matching the NIPs actually wired into the server.
- **`limitation` block** — built from the real runtime constants passed in via
  `nip11_configure()` during `server_configure()`: `max_message_length` (5242880),
  `max_subscriptions` (20), `max_filters` (10), `max_subid_length` (100),
  `max_event_tags` (100), `max_content_length` (16384), `max_limit` (500),
  `default_limit` (500), `created_at_lower_limit` / `created_at_upper_limit`
  (emitted only when non-zero), `auth_required`.
- **HTTP delivery** — `nostr_event_handler` in `server.c` serves the document
  for HTTP requests with `Accept: application/nostr+json`, including the
  `Access-Control-Allow-Origin: *` CORS header.

### Planned features

- [ ] Populate optional metadata (`description`, `software`, `version`,
      `contact`, admin `pubkey`) from configuration.

---

## NIP-17 — Private Direct Messages

**Reference:** `thirdparty/nips/17.md` · **Implementation:** `src/nips/nip17.c`

### What is implemented ✅

- **Gift-wrap gating** — `nip17_can_deliver()` refuses to serve `kind 1059` and
  `kind 21059` events unless the connection is authenticated (NIP-42) as a
  pubkey `p`-tagged on the event.
- **Enforced in both delivery paths** — used in `broadcast_event()` and
  `query_sender()` in `server.c`, so gift-wrap metadata is only served to
  participants.
- **`kind 10050` inbox list** — stored as a replaceable event via the
  consolidated NIP-01 listener (10000–19999 range), which is all a relay needs.
- **`auth` hint support** — unauthenticated `REQ`s targeting gift-wrap kinds
  receive an `AUTH` challenge followed by `["EOSE", sub, ["auth", ...]]`
  (NIP-67 integration).

### Notes

- **No encryption / decryption** — NIP-44 and NIP-59 are referenced; relays do
  not decrypt. This is expected: relays should only gate, not decrypt.
- **No `subject` tag semantics** — relays do not track chat-room topics
  (primarily a client concern).
- **Disappearing messages** — the `expiration` tag path is now enforced via
  NIP-40 (expired gift-wraps are dropped on publication and never served).

---

## NIP-45 — Event Counts

**Reference:** `thirdparty/nips/45.md` · **Implementation:** `src/nips/nip45.c`

### What is implemented ✅

- **`nip45_build_count_response(sub_id, count)`** — builds a `["COUNT", qid,
  {"count": N}]` JSON array with the JSON builder.
- **Wired end-to-end** — `send_records()` in `storage_read.c` now reports the
  aggregated count via its `out_count` out-parameter instead of formatting the
  response itself; `query_events()` in `server.c` builds and sends the response
  through `nip45_build_count_response()`. The storage layer stays free of
  protocol formatting.
- **Multiple filters are OR'd and aggregated** into a single count, per spec.

### Planned features

- [ ] Optional `approximate` probabilistic counting.
- [ ] Optional HyperLogLog `hll` support with the deterministic `offset`.
- [ ] `CLOSED` + `auth-required` / `restricted` gating for `COUNT` of protected
  kinds.

---

## NIP-62 — Request to Vanish

**Reference:** `thirdparty/nips/62.md` · **Implementation:** `src/nips/nip62.c`

### What is implemented ✅

- **Kind `62` handler** registered for `62..62`.
- **`nip62_should_vanish()`** — returns `true` when a `relay` tag equals
  `ALL_RELAYS` (global vanish) or matches the relay's service URL (trailing-slash
  normalized via `nip_event_has_relay_tag`).
- **On vanish** — `delete_all_events_by_pubkey(pubkey, created_at)` removes all
  events authored by the pubkey **up to the event's `created_at`**, matching the
  spec's "delete everything ... until its `.created_at`".
- **Stores the request itself for bookkeeping** (`insert_record`), per the spec's
  "MAY store the signed request for bookkeeping".
- **Broadcasts** the request once accepted.
- **`relay` tag enforcement** — kind-62 events without at least one `relay`
  tag are rejected with
  `"invalid: kind 62 requires at least one relay tag"` (spec: the tag list
  MUST include at least one `relay` value).

### What is missing / partial 🟡

- **NIP-59 gift-wrap cleanup** — the spec says relays SHOULD delete gift-wraps
  that `p`-tagged the pubkey (deleting DMs received by the pubkey). Not
  implemented: `delete_all_events_by_pubkey` only removes events **authored by**
  the pubkey, not gift-wraps **received by** them.

### Planned features

- [ ] Gift-wrap (`1059` / `21059`) cleanup for `p`-tagged recipients on vanish.

---

## NIP-67 — EOSE Completeness Hint

**Reference:** `thirdparty/nips/67.md` · **Implementation:** `src/core/relay_core.c` (EOSE), `src/storage/storage_read.c` (the `more` probe)

### What is implemented ✅

- **EOSE hints** — `["EOSE", sub, [hints]]`: `more` when a filter hit its
  effective limit (storage reads `LIMIT n+1`) or the reply byte budget dropped
  rows; `finish` when neither, unless a filter asked for `limit: 0`; `auth`
  when a plugin withheld rows behind an AUTH challenge.
- **`auth` hint** — when an unauthenticated client REQs gift-wrap kinds
  (1059/21059), the relay sends a fresh `["AUTH", challenge]` (via
  `nip42_open_challenge`) followed by `EOSE` with the `auth` hint, meeting the
  spec's ordering requirement.
- **Advertised** — `67` is present in the NIP-11 `supported_nips`.

### What is missing / partial 🟡

- **`created_at` tie advancement** — the guidance to keep all boundary-timestamp
  events in one response is left to the storage layer (best-effort).

### Planned features

- [ ] Keep all events sharing the boundary `created_at` in one response.

---

## NIP-86 — Relay Management API

**Reference (pinned):** [86.md and 43.md @ `62d5feddb1a12f4d454af3890af5253e7292f1d2`](https://github.com/nostr-protocol/nips/blob/62d5feddb1a12f4d454af3890af5253e7292f1d2/86.md)
(2026-09-24, "Add claim management to nip 86"), [98.md @ `ae0fd96907d0767f07fb54ca1de9f197c600cb27`](https://github.com/nostr-protocol/nips/blob/ae0fd96907d0767f07fb54ca1de9f197c600cb27/98.md)
(2023-12-08). Both were still the latest commits touching these files on 2026-12-05.
**Implementation:** `src/nips/nip86.c` (methods, auth, policy), `src/nips/nip43.c` (claims, roles on the wire),
`src/core/backend_ngws.c` (routing), `src/net/ngws/ngws_handshake.c` (request body, deferred reply),
`src/core/ngb_writer.c` (`ngb_writer_job`), `src/storage/storage_write.c` (`mgmt` table). **Test:** `tests/test_nip86.py`
(suite `nip86`), `tests/test_keyset.c`. Operator how-to: [docs/NIP-86.md](docs/NIP-86.md).

### Enabling it

| key | default | meaning |
| --- | --- | --- |
| `nip86` | `auto` | `auto` enables the HTTP API when an admin and a URL both resolve; `off` disables it even then |
| `nip86_admins` | `relay_pubkey` | hex pubkeys allowed to call the API (comma/space separated) |
| `nip86_url` | `relay_url` | the public URL the NIP-98 `u` tag must name (`https://...` behind nginx) |

The default is `auto`. The API is on when `nip86` is not `off`, an admin resolves
(`nip86_admins`, else `relay_pubkey`), and a public URL resolves (`nip86_url`, else
`relay_url`). NIP-11 then lists `86` in `supported_nips`. A relay that sets
`relay_pubkey` and `relay_url` (and leaves `nip86` at `auto`) therefore serves the API
with the operator key as the only admin. If `auto` cannot resolve an admin or a URL,
the API stays off, NIP-11 does not list 86, a management POST is not routed (405, like
any other non-GET), and one startup line says why: `NIP-86 unavailable: no
admin/relay_pubkey` or `NIP-86 unavailable: no relay_url` (both reasons on one line
if both are missing). The relay still starts. `nip86 = off` disables the API even when
an admin and a URL are set; there is no "unavailable" line in that case. All three
keys take effect on a config reload.

Durable management state (bans, allow lists, kind lists, IP blocks, NIP-11 name /
description / icon overrides, claims, roles) lives in the `mgmt` table and is loaded
at start whether or not the API is on. Setting `nip86 = off` (or leaving the API
unavailable) does not lift a ban: the write-policy checks still run, with the same
O(1) empty-list fast path as a relay that never used the API.

### Protocol checklist

| Requirement | Status |
| --- | --- |
| Same URI as the WebSocket, routed by `Content-Type: application/nostr+json+rpc` | ✅ While the API is on, any POST is routed (a missing Content-Type is accepted: Norma omits it). A present Content-Type must be `application/nostr+json+rpc`, else 415. A GET with that type gets 405. The path must equal the configured URL's (a trailing slash is ignored), else 404. While it is off, the route is not claimed (a POST gets 405) |
| Request `{"method", "params"}` | ✅ The body must be strict JSON (RFC 8259) and an object with a string `method`, else 400. `params` may be missing or `null` (read as `[]`). Any other non-array value gives an error |
| Response `{"result", "error"}` | ✅ Success: `{"result": X}`. Failure: `{"result": null, "error": "..."}` with HTTP 200. The reply's Content-Type is `application/nostr+json+rpc` |
| Unknown method | ✅ 200, `error: "method not supported: <name>"` |
| NIP-98 `Authorization: Nostr <base64>` | ✅ Standard base64 alphabet, padded or not, at most 16 KiB decoded |
| kind 27235, valid id and signature | ✅ else 401 |
| `created_at` within the window | ✅ ±60 s (NIP-98's suggestion), else 401 |
| `u` = the request URL | ✅ See "Ambiguities". The configured URL and its same-security twin are accepted (`wss://` = `https://`, `ws://` = `http://`). Scheme and host compare case-insensitively, default ports are dropped, and a trailing slash on the path is ignored. Anything else gives 401 |
| `method` tag = POST | ✅ else 401 |
| `payload` = sha256 hex of the body (required by NIP-86) | ✅ A missing or wrong payload gives 401 |
| Missing or invalid auth gives 401 | ✅ Sent with `WWW-Authenticate: Nostr` |
| Replay protection | ✅ A cache of 4096 ids, each kept until `created_at + 61 s`, stores the body sha256 and the HTTP response. The same id with the same body, still in the window, is a retry: the cached response is resent and the method is not run again (Norma retries share an id; WatchTower adds a nonce so each click is a new id). The same id with a different body is a replay (401). A full cache gives 429 and never evicts a live id |
| Failed-auth rate limit | ✅ 10 failures a minute per client address (the rate limiter's address: X-Forwarded-For per `trusted_proxies`). After that the address gets 429 `Retry-After: 60`, even for a valid request |
| Body cap | ✅ 64 KiB (`Content-Length`). A larger body gives 413 before it is read. Chunked bodies give 411 |
| Valid event by a non-admin | ✅ 403 |
| Wrong HTTP method / Content-Type | ✅ 405 (`Allow: POST, OPTIONS`) / 415 when a Content-Type is present and is not `application/nostr+json+rpc`. CORS: `OPTIONS` gives 204 with `Access-Control-Allow-Headers: Authorization, *` |

### Methods

Each method below is implemented and covered by `tests/test_nip86.py`. A mutating method returns
`true` only after its change has been committed with `synchronous=FULL`.

| Method | Params | Result | Effect here |
| --- | --- | --- | --- |
| `supportedmethods` | `[]` | names | Exactly the methods served right now: 32, or 24 while NIP-43 is off |
| `banpubkey` | `[pk, reason?]` | `true` | Admission refuses the author (`blocked:`), also on the writer for events already queued. Removes the pubkey from the allow list. The operator and NIP-86 admins cannot be banned this way. A pubkey already banned still returns `true` |
| `unbanpubkey` | `[pk]` | `true` | Not added to the allow list. A ban from `nostrogotho.conf` or from kind 10084 gives an error (edit the file, or publish an updated list). A pubkey that was not API-banned still returns `true` unless one of those applies |
| `listbannedpubkeys` | `[]` | `[{pubkey, reason, source}]` | NIP-86 bans (`source`=`api`), config bans (`source`=`config`, reason `nostrogotho.conf`), and kind 10084 bans (`source`=`list`). A key in more than one is reported once, preferring `config`, then `list`, then `api`. `source` is an extra field; clients that only read `pubkey` and `reason` ignore it |
| `allowpubkey` | `[pk, reason?]` | `true` | While the allow list is not empty, only allow-listed authors, NIP-43 members, admins and the operator may publish. Removes the pubkey from the ban list. A config-banned pubkey gives an error |
| `unallowpubkey` | `[pk]` | `true` | Not added to the ban list |
| `listallowedpubkeys` | `[]` | `[{pubkey, reason, source}]` | `source` is `api` |
| `createrole` | `[id, label, description, color, order]` | `true` | Publishes a relay-signed 33534 (`-`, `d`, `label`, `description`, `color`, `order`). id: 1-64 bytes. label: ≤ 256 bytes. description: ≤ 2048 bytes. color: a hue from 0 to 360 (NIP-43). order: a 32-bit integer. An existing id returns `true` and does not replace the role (use `editrole`) |
| `editrole` | same | `true` | Replaces the 33534. An unknown id gives an error |
| `deleterole` | `[id]` | `true` | Deletes the stored 33534, publishes a kind 5 for its address, drops the role's assignments and publishes a new 13534. An unknown id returns `true` |
| `assignrole` | `[pk, role]` | `true` | The role rides on the member's 13534 tag (`["member", pk, role...]`). An unknown role gives an error |
| `unassignrole` | `[pk, role]` | `true` | Publishes a new 13534 |
| `listclaims` | `[]` | `[claim]` | `invite_codes` plus the codes made with `createclaim`. A string array, as the spec requires (no `source` field). Configured codes cannot be removed with `deleteclaim` |
| `createclaim` | `[claim]` | `true` | A NIP-43 kind 28934 with this code now joins. 1-128 bytes, no spaces, commas or control characters |
| `deleteclaim` | `[claim]` | `true` | The code stops admitting. A code from `invite_codes` gives an error (remove it there) |
| `listeventsneedingmoderation` | `[]` | `[{id, reason}]` | The moderation queue: see below |
| `allowevent` | `[id, reason?]` | `true` | The event passes the kind and pubkey allow lists. Removes it from the ban list |
| `unallowevent` | `[id]` | `true` | |
| `banevent` | `[id, reason?]` | `true` | Deletes the stored copy (the NIP-29 moderation delete path) and refuses it from then on. Removes it from the allow list |
| `unbanevent` | `[id]` | `true` | The event may be published again. It is not restored |
| `listbannedevents` / `listallowedevents` | `[]` | `[{id, reason, source}]` | `source` is `api` |
| `changerelayname` | `[name]` | `true` | Shown by NIP-11 at once (< 128 bytes). `""` restores the config value |
| `changerelaydescription` | `[text]` | `true` | Same, < 2048 bytes (newlines allowed) |
| `changerelayicon` | `[url]` | `true` | Same, < 512 bytes, `http(s)://` only |
| `allowkind` | `[kind]` | `true` | While the kind allow list is not empty, other kinds are refused. Join and leave requests (28934 / 28936), admins and the operator are exempt. Removes the kind from the disallow list |
| `disallowkind` | `[kind]` | `true` | If the kind is on the allow list, it is removed from the allow list only (not added to the deny list). Removing the last allowed kind returns to "all kinds" except explicit denials. If it is not on the allow list, it is refused (`blocked:`) and added to the deny list |
| `listallowedkinds` / `listdisallowedkinds` | `[]` | `[kind]` | Ascending |
| `blockip` | `[ip, reason?]` | `true` | One exact address (no CIDR). Connections from it are refused at open, and the open ones are closed with code 1008 right after the commit. NIP-11 answers it 403. The API still serves it, so an admin behind it can unblock |
| `unblockip` | `[ip]` | `true` | A ban from `nostrogotho.conf` gives an error |
| `listblockedips` | `[]` | `[{ip, reason, source}]` | Canonical text (`inet_ntop`; `::ffff:a.b.c.d` becomes IPv4) plus the config bans (`source`=`config`, reason `nostrogotho.conf`). API blocks have `source`=`api` |

Kinds are 0-65535, given as a JSON integer or a string of digits. Pubkeys and ids are 64 hex
characters, case-insensitive and stored lowercase. A reason is at most 1024 bytes. Extra params
are ignored.

**Moderation queue.** The spec defines no queue, so this relay uses NIP-56 reports. The queue
holds the `e` targets of the newest 1000 stored kind 1984 reports that name an event stored
here. It skips events already on the ban or allow list, puts the newest report first, and
returns at most 500 entries. `reason` is `reported: <report type>` (the third element of the
`e` tag). Banning or allowing an event removes it from the queue.

### Write policy: precedence

1. **Blocked IP** (`banned_ips` / `ban_file` / `blockip`): the WebSocket is refused, and closed by the sweep.
2. **Banned pubkey** (`banned_pubkeys` / `ban_file` / `banpubkey`, or a public `p` tag on the latest kind 10084 of the operator or a NIP-86 admin): `blocked:`. Kind 10084 is a haven-compatible convention, not a NIP; see [docs/NIP-86.md](docs/NIP-86.md).
3. **Banned event id** (`banevent`): `blocked:`.
4. **Disallowed kind** (`disallowkind`): `blocked:`.
5. An **allowed event id**, a **NIP-86 admin** or the **operator** (`relay_pubkey`) skips 6 and 7.
6. **Kind allow list**, when it is not empty: the kind must be on it (`blocked:`).
7. **Write allow list**: active when the NIP-86 pubkey allow list is not empty, or when NIP-43
   `members_only = 1`. Writers allowed: NIP-86-allowed pubkeys, NIP-43 members, admins and the
   operator. Join and leave requests are exempt. The error is `restricted:`.

Steps 2 and 3 run again on the writer just before an event is stored. This closes the race with
an event that was admitted but still queued when the ban committed. Every check is an O(1) hash
lookup, and none takes a lock while its list is empty.

### Durability and consistency

- **State.** The `mgmt` table (list, key, value) holds the state. The one writer changes it
  inside its batch transaction, in a SAVEPOINT together with any deletion and NIP-43 events. An
  in-memory mirror (hash sets behind one rwlock) is updated in the same step.
- **Reply.** The reply is sent from the job's completion, after the batch COMMIT
  (`synchronous=FULL`). If the job or the COMMIT fails, the client gets an error (500) and memory
  is reloaded from the database. The state survives a SIGKILL right after the reply (tested).
- **banevent** reuses `delete_by_id`, the NIP-29 moderation delete. The REQ index, the tag index
  (memidx) and the FTS index (its delete trigger) drop the row. The response cache follows its
  generation bump, and COUNT, HLL and negentropy read the database. The id is forgotten by the
  dedupe set, so only the ban refuses a copy.
- **Not recallable.** A live delivery that already happened cannot be recalled. Copies on other
  relays are out of reach.

### Ambiguities in the spec, and how they were resolved

- **`u`.** NIP-86 says "the relay URL" (a `ws(s)://` URL), while NIP-98 says "exactly the
  absolute request URL". Behind nginx the relay sees neither the scheme nor the public host.
  Resolution: `nip86_url` (default `relay_url`) is the URL, and its same-security HTTP twin is
  accepted. `http`/`https` are never mixed, so a signature made for TLS is not accepted in
  plaintext.
- **HTTP status of errors.** The spec fixes only 401. Following haven, this relay answers 403 for
  a valid non-admin, 413 / 405 / 415 / 429 for transport problems, 400 for a body that is not a
  request, and 200 with `error` for a method-level failure. khatru answers 200 for everything.
- **Replays.** NIP-98 has no nonce. Two byte-identical requests in the same second produce the
  same event. The second is treated as a retry: if the body hash matches and the event is still
  in the window, the cached response is resent and the method is not run again. WatchTower adds
  a `nonce` tag so two clicks are two events even when the body is the same; those are made
  idempotent on the method side where it is safe (`banpubkey` of an already-banned key, and
  `createrole` of an existing id, return `true`).
- **`createclaim`.** "Users can request a claim using the NIP 86 createclaim method" (NIP-43).
  Here it is admin-only like every method: NIP-86 has no per-method permissions, and
  43.md @ 62d5fed removed the 28935 invite request (only a stale mention is left). An admin
  creates a code and hands it to the user.
- **Roles** have no list method. The 33534 events are their public listing. A role assigned to a
  pubkey that is not a member is stored, and shows on the member tag once the pubkey joins.
- **`unbanevent`** lets the event be published again. It cannot restore the deleted copy.
- **Kind lists.** The spec has no method that says "allow all kinds". `disallowkind` of a kind
  that is on the allow list removes it from the allow list only (it is not moved to the deny
  list). Removing the last allowed kind empties the allow list and every kind is accepted again
  except explicit denials. `disallowkind` of a kind that is not on the allow list still adds it
  to the deny list.
- **Config bans and codes** (`banned_pubkeys`, `banned_ips`, `ban_file`, `invite_codes`) are
  listed, but a method cannot remove them. The error names the file, because a restart would
  bring them back. List objects include a `source` field (`api`, `config`, or `list`) so a
  panel can tell them apart; `listclaims` stays a string array.
- **Kind 10084** (haven-compatible convention, not a NIP). The latest kind 10084 published by
  `relay_pubkey` or a NIP-86 admin is a NIP-51-style list: each public `p` tag is a write ban,
  applied through the writer. Encrypted entries are skipped. The operator and admins cannot
  ban themselves. `unbanpubkey` cannot lift a 10084 ban; publish an updated list. Documented
  in [docs/NIP-86.md](docs/NIP-86.md).
- **Reads after a ban.** A banned pubkey may still read. `banpubkey` does not delete its stored
  events; use `banevent` for that.

### Interop

These follow chorus `MANAGEMENT.md`, khatru `nip86.go` and haven `nip86.go`:

- The method names and result shapes are the spec's.
- A list result is always an array (never `null`).
- Booleans are `true`.
- Clients that send no `payload` tag (allowed by plain NIP-98) are refused, because NIP-86
  requires the tag.

---

## Cross-cutting notes

### Consolidation record (2026-09-03)

- **NIP-16 / NIP-33** — both specs are `final mandatory` "Moved to NIP-01";
  their listeners were folded into `nip01.c` (`nip01_replaceable_listener`,
  `nip01_addressable_listener`, registered as a built-in plugin via
  `nip_plugin_register()` from `nip01.c`).
  `nip16.c/h` and `nip33.c/h` were deleted and the build list updated.
- **NIP-40** — fully wired (accept + query paths); advertisement is honest.
- **NIP-45** — `nip45_build_count_response` is the single COUNT formatter;
  storage returns the raw count via `out_count`.
- **NIP-11** — document generated from `nip11_configure()` with real limits.

### Target `supported_nips`

Implemented (as advertised by `nip11.c`):

```
[1, 9, 11, 13, 16, 17, 26, 33, 40, 42, 45, 62]
```

### Shared theme: JSON escaping

`crypto.c` escapes the content when computing the event hash; response
serialization uses `json_builder_escape_string()` in `json_util.c` (single
source of truth for escaping) so all string fields are emitted correctly.

---

## References

- Implementation headers: `src/nips/nip<X>.h`
- Reference specs: `thirdparty/nips/<X>.md`
- Storage: `src/storage/storage.h` (interface), `src/storage/storage_sqlite.c` (schema/lifecycle), `src/storage/storage_write.c`, `src/storage/storage_query.c` (filter -> SQL), `src/storage/storage_read.c`
- Crypto (ID / signature / delegation / PoW): `src/util/crypto.c`, `src/util/crypto.h`
- Server wiring: `src/server.c`, `src/core/main.c`