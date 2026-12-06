# Web of trust (WoT): specification (2026-12-05, America/Chicago)

Status: **proposal, nothing is built.** This page is the spec the code will be
written against. It was requested by the owner (t74u, 2026-12-05): "Before
building a web-of-trust mode, create a very thorough description of the goals,
compatibility / feature set list, and put it in a specification document."
It changes no relay code. Everything marked *proposed* (keys, metrics, tools)
does not exist yet.

Labels, as in docs/STRATEGY.md: **[F]** read from a source named here (with a
commit SHA, see Appendix A) or measured; **[E]** an estimate, with how it was
made; **[S]** judgement or speculation. Requirement words (MUST, SHOULD, MAY)
are used only in the design sections (6 and 7) and mean what RFC 2119 says.

Related pages: docs/STRATEGY.md (why WoT is now in scope), docs/ARCHITECTURE.md
(the code this plugs into), NOSTR_COMPATABILITY.md "NIP-86" (the precedence
this extends), docs/FAIRNESS.md (the CPU rules the builder obeys),
docs/CHORD-DSHT.html (how WoT relates to the federation).

## Contents

1. Summary
2. Problem, operators, goals, success criteria
3. Requirements, questioned from first principles
4. Prior art: what the others do, read from their source
5. Compatibility matrix and migration
6. Design
   - 6.1 Shape  - 6.2 Terms  - 6.3 Trust sources  - 6.4 The computation
   - 6.5 Admission policy  - 6.6 Graph acquisition  - 6.7 Data model and bounds
   - 6.8 Applying a snapshot without touching the writer
   - 6.9 Interactions  - 6.10 Configuration  - 6.11 Observability
7. Security and abuse analysis
8. Test plan and acceptance gates
9. Staged rollout
10. Decisions for the owner
11. Honest unknowns
- Appendix A: sources and SHAs. Appendix B: reference model and worked example.

## 1. Summary

**What.** An optional admission policy that answers one question in O(1) per
event: *is this author inside the circle of people the operator vouches for?*
The circle is computed from public, signed data the relay already stores
(follow lists, kind 3; mute lists, kind 10000) starting from operator-chosen
roots, then applied to writes (and, optionally, to who may read). It sits next
to NIP-86 bans, NIP-43 membership and the rate limiter, and loses to the first
and combines with the other two.

**Why now.** [F] Four WoT-flavoured families run on 336 of the 1,676 relays in
the 2026-11-30 NIP-66 snapshot (20.0%): haven 215, fiatjaf/pyramid 89,
wot-relay 26, chronicle 6 (§2.5). [F] On 2026-12-05 the GitHub API reports both
barrydeen/haven and barrydeen/wot-relay as **archived**; haven's README says it
is feature complete and gets bug fixes only, and the NixOS wiki says it "will
likely be replaced by MOAR" (same author), a young Rust project (9 stars by the
GitHub API). [S] That is the first time since this
project started that a large group of operators runs unmaintained WoT software.

**Key design decisions** (each is argued in the section named):

| # | decision | section |
|---|---|---|
| 1 | The trust set is a **pure function of events already in our database** (roots' and vouchers' kind 3, deny lists, config). The builder never talks to the network; a separate acquisition job fills the database. haven, wot-relay and chronicle fetch from relays *inside* the trust computation and keep the result only in memory. | 6.1, 6.4, 6.6 |
| 2 | Integer rules only: hops, "followed by at least k distinct vouchers", caps, allow, deny. **No scores, no PageRank, no probabilistic filters.** Every decision can be explained by a list of at most k names. | 3, 6.4 |
| 3 | The set is an **immutable snapshot** (flat 32-byte keys + tier byte + a u32 index table, about 41 B per member [E]) built on its own thread from a read connection, swapped by one pointer. The single writer is not involved: no new writer job, no new fsync, OK still follows the durable commit. | 6.7, 6.8 |
| 4 | Fixed, documented **precedence** with NIP-86: ban > derived deny > (explicit allow, admin, operator) > allow sources (NIP-86 allow, NIP-43 members, **WoT**). Allow sources are a union. | 6.5 |
| 5 | Three modes: `off` (default), `observe` (accept everything, count what would be rejected), `enforce`. Before the first build finishes, `enforce` is **fail-closed** with a retryable `error:`; a failed or suspiciously small refresh **keeps the previous snapshot**. | 6.6, 6.11 |
| 6 | Reject reasons use the NIP-01 prefixes (`restricted:`, `blocked:`, `auth-required:`, `rate-limited:`), never leak who vouched, and `nostrogotho --wot-explain <pubkey>` answers "why" for the operator. | 6.11 |
| 7 | The WoT check stays **after** signature verification. Moving it earlier would save CPU under spam but would turn the relay into a membership oracle for arbitrary pubkeys (§7, T9). | 7 |

**Stage plan** (§9): S1 core (trustset, builder from the local DB, policy
`author`, observe/enforce, metrics, explain, NIP-11/NIP-86 integration),
S2 acquisition + refresh safety + inbox policy + gift-wrap identity, S3 deny
lists / read gating / prune tool, S4 optional rules (NIP-85 import, thread
membership). Effort [E]: S1 3-4 days, S2 3-4 days, S3 2-3 days.

**What I need from the owner:** the decisions in §10, each with options and a
recommendation. The three that change defaults are D1 (depth and minimum
followers), D3 (what `enforce` does before the first build) and D4 (default
state: `off`, versus on whenever a root resolves, as for NIP-86).

## 2. Problem, operators, goals, success criteria

### 2.1 The problem

- **Spam.** A Nostr identity is a keypair: free, unlimited, and verifiable
  without any registry. Anything a relay can key a limit on (pubkey, and
  almost as cheaply IP) can be regenerated faster than the relay can learn it.
  Per-key rate limits (we have them) bound one key, not a campaign.
- **Sybil.** The attacker's lever is *numbers of identities*; the operator's
  scarce resource is *attention to vet them*. The only widely deployed way to
  turn "who do I already trust" into "who can I accept" without per-key
  vetting is to borrow trust from the public follow graph: each follow is a
  signed statement by someone who is accountable for it.
- **What a relay can and cannot do.** It can gate *writes* (cheap, exact,
  per event) and *who may query*. It cannot make clients' feeds personal (a
  relay serves everyone the same REQ answer; a per-viewer lens would break
  NIP-01 filter semantics and our query cache). WoT on a relay is therefore an
  **admission** tool, not a ranking tool.
- **Gift wraps are different.** [F] NIP-59 says wrapped events use random
  one-time keys, so "relays cannot rely on pubkey-based anti-spam or
  anti-sybil measures (e.g. reputation, trust scores, rate limits by key)";
  its answer is a NIP-42 AUTH requirement so the *recipient-facing*
  identity can be checked (nips@7b2b463, 59.md "Spam Protection"). Section
  6.5 uses the authenticated identity for these kinds and nowhere else by
  default.

### 2.2 Who runs this, and what each needs [S]

| operator | example | roots | wants | typical set |
|---|---|---|---|---|
| **personal** | one person's outbox/inbox/DM relay (haven, chronicle users) | their own key | only their circle can write; strangers may reach them only through an inbox rule; DMs safe from spam | 10^3 - 10^5 members |
| **community** | a club, a company, a group with an admin team (pyramid, zooid, NIP-43 relays) | the admins, plus members | members' circles can write; admins can ban and allow; clear join story | 10^4 - 10^6 |
| **public** | an open relay that wants spam to cost something (strfry + plugin operators; nostr-rs-relay operators with whitelists) | several curators | anyone can read; strangers write at a low rate class; the trusted set writes at full rate; nothing is lost silently | 10^5 - 10^6, plus an open "unknown" class |

### 2.3 Goals

1. **Cut spam by admission, exactly and cheaply**: an event from outside the
   configured circle is refused before the writer queue, with a machine-
   readable reason.
2. **Explainable, deterministic, reproducible**: the same events and config
   give the same set on any machine (so two replicas, a test and a bug report
   agree), and any pubkey's status can be explained in one command.
3. **No new moving parts on the durable path**: single SQLite writer, FULL
   sync, OK only after commit: unchanged.
4. **Cheap enough to leave on**: O(1) check, bounded memory per member,
   builder invisible to latency (FAIRNESS.md rules).
5. **Drop-in for the people who run the others**: every haven, wot-relay and
   chronicle knob and behaviour either maps, is a superset, differs for a
   documented reason, or is declined with a reason (§5).
6. **Safe to try**: `observe` mode, fail-closed bootstrap, stale-while-error.

### 2.4 Non-goals

- **Scoring and ranking** (PageRank, GrapeRank, Vertex-style personalized
  ranks) as the admission rule. Optional import of someone else's
  assertions (NIP-85) is specified as S4, not core.
- **A per-viewer read lens** (hiding non-WoT events from query results).
- **Fetching the whole network's graph.** Depth is capped at 3 hops, set size
  at 10^6 by default.
- **Blossom, four-endpoints-in-one-process, cloud backups, funding locks,
  web admin consoles** (haven, wot-relay, chronicle extras). §5.4 maps what
  can be done with several instances instead.
- **Strfry-style external write-policy plugins.** Deferred by the owner
  (2026-12-05). Nothing here depends on them; if they come, the WoT is one
  more built-in rule they sit beside.
- **NIP-05 verification as a trust source** (needs outbound HTTP per
  event or per key; nostr-rs-relay's `verified_users` does this; not WoT).
- **Making NIP-86 carry WoT methods in v1.** NIP-86 stays exactly the spec.

### 2.5 Market: how many relays run which WoT software [F]

Source: the NIP-66 snapshot of 2026-11-30 (docs/STRATEGY.md §1), re-read with
`/workspace/bench/strategy/nip66_wot.py` on 2026-12-05 (same canonicalization:
newest kind-30166 per lower-cased URL without trailing slash = 1,676 relays).
Software comes from the NIP-11 `software` field. Read-only; no relay was
contacted for this page.

| software | relays | share | status of the project (GitHub API, 2026-12-05) |
|---|---|---|---|
| haven | 215 | 12.8% | **archived**; last push 2026-11-14; README: feature complete, bug fixes only; NixOS wiki: "will likely be replaced by MOAR" (same author) |
| fiatjaf/pyramid (+ forks named in `software`) | 89 (84 + 3 khatru-pyramid + 2 other) | 5.3% | active (last push 2026-11-27) |
| wot-relay | 26 | 1.6% | **archived**; last push 2026-11-14; latest release v0.2.1 (2026-04-22) |
| chronicle | 6 | 0.4% | active (v0.7.0, 2026-10-16) |
| zooid | 12 | 0.7% | active; NIP-29/43/86 group relay (has its own access model) |
| grain | 3 | 0.2% | active; pubkey whitelist and mute-list import today; "WoT permission groups" (whitelist, WoT membership, score, AUTH state, each group with its own access, retention and rate-limit policy) are planned for v0.9.4 (grain ROADMAP.md) |
| MOAR | 0 | 0.0% | active, 9 stars, created 2026-02-17, last push 2026-11-12 |
| **WoT-flavoured subtotal** (haven + pyramid + wot-relay + chronicle) | **336** | **20.0%** | |

More facts from the same file:

- 56 relays mention WoT, "web of trust", "extended network" or "social graph"
  in their NIP-11 name, description or tags: wot-relay 23, pyramid 20,
  strfry 5, other 5, haven 1, nostream 1, chronicle 1. A strfry relay running
  a WoT plugin cannot be detected from NIP-11; [S] the real count is higher.
- Of the 215 haven relays, **1** advertises `restricted_writes`; of 26
  wot-relay, **1** (STRATEGY §1 table). Operators gate writes and do not say so;
  [S] clients cannot tell, which is a small reason to advertise it correctly
  (6.9, NIP-11).
- STRATEGY.md lists pyramid as 2 relays in the khatru-family row. The 89
  above come from the `software` field read directly; [E] they are most
  likely inside the "khatru 192" row (97 relays name khatru plainly; 97 + 89 +
  6 = 192) but the classification script of 2026-11-30 was not saved, so this
  is not verified.
- [F] 108 of 263 nostr-rs-relay relays restrict writes (pubkey whitelists).
  A whitelist is a degenerate WoT (`wot_depth = 0` plus `wot_allow`, §5.1);
  this is the upgrade path for that segment, on top of the importer wedge.

[S] Judgement: wot-relay (26) is the cleanest replacement target, because it
is a single-purpose "archive my circle" relay with nothing but WoT and an
archive loop, and it is archived. haven (215) is the largest prize but a
**partial** replacement: our relay covers its WoT, whitelist/blacklist,
NIP-86 management, JSONL backup/restore and (when built) push mirroring, and
does not cover Blossom or the four-relays-in-one layout (§5.4).

### 2.6 Success criteria (measurable)

| # | criterion | target | how measured | stage |
|---|---|---|---|---|
| G1 | **Exactness**: the built set equals the reference model (Appendix B) | 0 differences on 10,000 random graphs and on every compat fixture | `test_wot_graph` (fuzz vs model), shuffled input order gives identical bytes | S1 |
| G2 | **Spam stopped**: events from non-members rejected under `enforce` | 100% of a 10,000-event synthetic non-member set; 0 of a 10,000-event member set | `tests/test_wot.py` | S1 |
| G3 | **Hot path cost** | membership check <= 200 ns p99 at 1M members [E, to be confirmed]; publish throughput with `wot=enforce` within 1% of `wot=off` on tools/loop.sh (5 interleaved reps, the method of docs/FAIRNESS.md §5.1) | microbench + loop.sh | S1 |
| G4 | **Memory** | <= 50 B per member resident (set) and <= 64 B per candidate during a build [E] | RSS delta at 1M members | S1 |
| G5 | **Builder never hurts latency** | query p50/p99 and publish p99 unchanged within noise while a 1M-member rebuild runs | tools/bench/fairbench.sh + pub bench with a forced rebuild loop | S1 |
| G6 | **Freshness** | a change to a root's follow list is visible to admission <= 90 s after its commit (debounce 60 s + build) | integration test with timestamps | S2 |
| G7 | **Durability untouched** | no OK before durable commit (test_durability unchanged); WoT code adds no writer job | existing durability tests + code review | S1 |
| G8 | **Compat** | for each fixture graph, our set equals haven's algorithm (WOT_DEPTH 2 and 3, minimum 0..5) and differs from wot-relay and chronicle only in the documented ways (§5.2) | Python re-implementations of their Refresh (kept in tests/) | S1 |
| G9 | **Operator safety** | `observe` produces would-reject counts by reason; `--wot-explain` names the rule for any pubkey; failed refresh keeps the old set; a refresh that would shrink the set below the guard is refused | tests | S1-S2 |
| G10 | **Full gate** | TSan + ASan tiers, Windows build compiles, relay-tester 39/39 with `wot=off` | tools full gate | every stage |

Targets marked [E] are hypotheses; the first S1 measurement may move them,
and the doc will be corrected with the measured value (as BENCHMARKS.md does).

## 3. Requirements, questioned from first principles

The order is the owner's algorithm: question, delete, simplify, accelerate,
automate. This section is the first three; §6.7-6.8 are "accelerate" and
§6.6 / 6.11 are "automate".

### 3.1 Question: what is essential, what is convention

| requirement as the others have it | essential? | verdict | why |
|---|---|---|---|
| Fetch follow lists from relays **inside** the trust computation (haven, wot-relay, chronicle, MOAR) | No: convention from tools that have no database of their own | **Deleted.** Trust is computed from stored events; acquisition is a separate job | A relay already stores kind 3 and already has `acquire`. Splitting them makes the computation deterministic, offline-testable, restart-safe, and lets it run every few minutes instead of once a day (a crawl costs minutes; a local scan costs seconds [E]) |
| A refresh every 3-24 h by timer | No | **Changed:** event-driven (debounced) rebuild plus a periodic rebuild | An operator who follows someone new expects the circle to grow in minutes, not at the next daily crawl |
| Numeric "levels" 0-3 (haven) | No: an enum with off-by-one meaning (level 3 = two hops) | **Changed:** `wot_depth` = hops, `wot = off` is the off switch | The level numbers invite the mistake "level 3 = three hops"; the matrix maps them (§5.1) |
| Minimum common followers at hop 2 | **Yes**, the only Sybil lever the graph gives | **Kept**, counted as *distinct vouchers*, each list once, newest list only | wot-relay's counting reads as double-counting across refreshes (§4.2) |
| Direct follows of the root trusted unconditionally | Yes: a follow *is* the vouch | **Kept** (haven does this; wot-relay and chronicle effectively require the minimum even at hop 1) | A root should not need three friends to vouch for a person it follows |
| Probabilistic set (pyramid's Xor8: 8-bit fingerprints, about 1 false positive in 256) | No | **Deleted:** exact membership | A false positive admits a stranger; 41 B per member exact is cheap enough (§6.7) |
| Scores, PageRank, trust distance as a number | No for admission; yes for ranking, which we do not do | **Deleted** from v1; NIP-85 import is S4 | A score cannot be explained in one line, depends on parameters nobody can verify, and the relay has no per-viewer view to apply it to |
| A network call per event to a scoring service (strfry-wot) | No | **Deleted from the hot path** | It fails open by design ("Fails open on API errors, timeouts, or L402 payment required") and puts a third party on every publish |
| Reads filtered through the WoT (result lens) | No | **Deleted** | Breaks NIP-01 filter semantics, defeats the query cache, and a relay has no viewer. *Who may query* (AUTH + member) is kept as an option |
| Inbox rule: "events that tag a trusted pubkey" (haven inbox, pyramid inbox, strfry blog) | **Yes** for personal operators: it is how strangers reach you | **Kept** as policies `author-or-inbox` / `author-and-inbox`, with a p-tag cap | haven AND-s it with "author in WoT"; the strfry blog OR-s; we offer both (§6.5) |
| Hellthread cap on p-tags (pyramid, default 10) | Yes, mass-tagging is the main inbox abuse | **Kept** as `wot_max_p_tags` | Nobody else besides pyramid has it; cheap |
| Per-relay named WoT sets reused by write/read/sync/search (MOAR) | Only if one process hosts many relays | **Deleted** (one relay, one circle) | §5.4: several circles = several instances |
| PoW as a bypass (chronicle `POW_WHITELIST`) | Marginal | **Declined** in v1; we already have `min_pow_difficulty` for everyone | A PoW bypass that is off by default (999) in the code is a feature almost nobody uses |
| Thread membership (chronicle: only threads the owner took part in) | Specific to the "pure signal" personal archive | **Deferred (S4 rule `thread`)** | It needs `event_ref` + a decaying monitor; a different feature |
| Archive loop that subscribes to everything and keeps only trusted authors (wot-relay) | The goal ("archive my circle") is essential; the mechanism is convention | **Kept as a combination** of existing `acquire` + admission (§6.6) | `acquire` already feeds events through the admission path; WoT makes admission selective. No new loop |

### 3.2 Delete

Removed from the problem before any design: network fetching in the builder;
probabilistic structures; scores; viewer lenses; named multi-sets; a PoW bypass;
four-endpoints-in-one-process; Blossom/backups/funding; per-event remote calls;
custom NIP-86 methods; automatic pruning of stored events.

### 3.3 Simplify

- **One data structure** (a sorted-at-build, immutable key table with a tier
  byte) for every kind of status: root, hop 1..3, allow, deny.
- **One rule for graph growth:** a pubkey enters hop *h* if it is followed by
  at least *k* distinct members of hops < *h* (k = 1 for hop 1). Everything
  else (caps, ignore lists, deny) only *removes* a voucher or a candidate.
- **One precedence list** shared with NIP-86 rather than a second one.
- **One admission hook** (`accept_publish`) and one query hook
  (`accept_query`); the writer's `commit_check` only re-checks hard denies.

### 3.4 Accelerate and automate (pointers)

- Accelerate: no lock on the hot path beyond one pointer load and a refcount
  (6.7-6.8); no SQL on the hot path; no allocation per event; the builder
  runs at `nice 10` on its own thread and reads through a reader connection.
- Automate: rebuild when a relevant list changes; fetch missing lists
  automatically within budgets; refuse bad refreshes automatically; report
  coverage ("how many vouchers have a stored list") so the operator does not
  have to guess whether the set is complete.

## 4. Prior art: what the others do, read from their source

All of this is [F] unless labelled; SHAs and URLs are in Appendix A. "Reads
as" means I read the code and did not run it.

### 4.1 haven (barrydeen/haven @ 59ded4d, archived)

- **Scope.** WoT gates only the **inbox** and **chat** relays (init.go: the
  chat relay's `RejectFilter` is `MustAuth, MustBeInWotToQuery`; both relays
  have `MustBeInWotToPost` in `RejectEvent`). The outbox and private relays
  are owner/whitelist only. WoT is not applied to Blossom.
- **Depth** (`WOT_DEPTH`, default 3; docs/wot.md): 0 disabled (everyone),
  1 owner and whitelisted only, 2 plus their direct follows, 3 plus follows of
  follows who have at least `WOT_MINIMUM_FOLLOWERS` common followers
  (pkg/wot/simple_in_memory.go). Multiple whitelisted npubs are merged: "trust
  is shared between all pubkeys".
- **Counting.** Direct follows of the seeds are added unconditionally; a hop-2
  candidate needs `>= minimum` followers among the hop-1 members' lists (the
  newest list per author, `latestEventByKindAndPubkey`).
- **Refresh.** `Initialize` builds synchronously at boot; `PeriodicRefresh`
  every `WOT_REFRESH_INTERVAL` (default 24 h). The graph is fetched from the
  **import seed relays** (`IMPORT_SEED_RELAYS_FILE`) in batches of 100
  authors, each with `WOT_FETCH_TIMEOUT_SECONDS` (30).
- **Failure behaviour (reads as).** A batch that times out is logged ("moving
  to the next batch") and the refresh continues, then `wt.pubkeys.Store(&newWot)`
  replaces the old set unconditionally (lines 99, 129, 235). A failed or
  partial fetch can therefore **shrink** the trusted set until the next
  refresh a day later. There is no staleness or size guard.
- **Doc/code mismatch.** `docs/wot.md` and `.env.example` say
  `WOT_MINIMUM_FOLLOWERS` defaults to 3; `config.go:123` defaults it to **0**,
  which keeps every follow of every hop-1 member (all counts are >= 1). Anyone
  who runs haven without setting it has an effectively unfiltered depth-3 graph.
- **Inbox rule.** `MustTagWhitelistedPubKey`: the event must `p`-tag at least
  one whitelisted pubkey (the owner is always whitelisted). Order in the inbox
  chain: banned, banned event, allowed kind, no base64 media, IP rate limit,
  only-gift-wrapped DMs, blacklist, WoT, must-tag, not-deleted.
- **Identity fallback.** If the event's author is not in the WoT, the
  **NIP-42-authenticated** pubkey is checked instead (policies.go:50-63);
  without AUTH the answer is `auth-required:`. This lets an authenticated
  trusted user deposit events authored by anyone, which is how gift wraps get
  in and also how a trusted account can launder arbitrary authors.
- **Reasons.** Write: `"you must be in the web of trust to post to this
  relay"` (**no NIP-01 prefix**, which NIP-01 requires for a false OK);
  read: `"restricted: you must be in the web of trust to query this relay"`.
- **Import.** WoT-untrusted events are skipped when importing from seed
  relays (except gift wraps); JSONL restore ignores blacklisting (access-
  control.md).
- **Ban list, kind 10084.** The owner publishes a replaceable list with `p`
  tags to the outbox; haven caches it and applies it on **every** relay;
  precedence: "A ban wins over whitelisting. The owner is always skipped".
  Only the owner's list counts; encrypted entries are unsupported. The
  management API (NIP-86) keeps its own list; the two are unioned and the API
  "cannot lift a ban that came from your kind 10084 list". [F] Kind 10084 is
  **not** in NIP-51's kind table (nips@7b2b463, 51.md); it is haven's own
  "NIP-51 style" list.
- **Blacklist vs WoT.** The blacklist rejects the author but does **not** stop
  that author's follow list from vouching for others (the graph is built from
  whitelisted seeds only; the blacklist is checked at admission).

### 4.2 wot-relay (barrydeen/wot-relay @ 8d86e3e, archived; v0.2.1)

- **Scope.** One relay, writes only (`OnEvent`); reads get only the generic
  limits. For trusted authors, kind-4 DMs are refused ("only gift wrapped DMs
  are allowed") but gift wraps from random keys fail the author check, so it is
  a notes relay, not a DM relay.
- **Graph.** The owner's follows (hop 1) plus, for each hop-1 member, their
  follow list; `pubkeyFollowerCount[p]++` per `p` tag; trusted =
  `count >= MINIMUM_FOLLOWERS` over **all** counted pubkeys, hop 1 included
  (so with the README's value of 3 a direct follow needs two more follows
  from other hop-1 members). Caps: `MAX_ONE_HOP_NETWORK` 50,000 and
  `MAX_TRUST_NETWORK` 40,000.
- **Counting quirk (reads as).** `refreshTrustNetwork` starts each run with a
  **copy of the previous counts** (`newPubkeyFollowerCount[k] = v`, line 571)
  and increments again; counts are only reset by the periodic cleanup. Unless I
  misread the flow, counts grow with every refresh, so the minimum loosens over
  time. Lists are also not deduplicated per author (no newest-list step as in
  haven), so duplicates across seed relays can count twice.
- **`IGNORE_FOLLOWS_LIST`.** The README says it lists "pubkeys who follow too
  many bots and ruin the WoT". In the code (main.go:597) it skips those pubkeys
  **as followed targets in the owner's own list**; it does **not** ignore
  their follow lists in the second stage. The documented use case is not what
  the code does.
- **Bootstrap: fail-open.** While the trust map is empty the relay accepts
  everything (main.go:199-210: "accept everything"). Refresh swaps maps under a
  write lock, so there is no empty window after the first build.
- **Archive loop.** `ARCHIVAL_SYNC` subscribes to the seed relays for
  `ARCHIVE_KINDS` (default: 30023, 5, 3, 4, 10000, 10002, 6, 9734, 9735, 1;
  reactions optional) since "now" and stores events whose author is trusted.
  `ARCHIVAL_SYNC` is `TRUE` in the code's default but `FALSE` in the README.
- **Other defaults, docs vs code:** `REFRESH_INTERVAL_HOURS` 24 in the README,
  3 in code; `MINIMUM_FOLLOWERS` 3 vs 1. Rate limit: 5 events/min/IP, burst 30.
  Optional monthly funding goal that locks the relay when unmet (funding.go,
  1,227 lines): out of scope here.
- **Process.** Seeds are 14 hard-coded public relays unless `SEED_RELAYS` is set;
  pprof moved to localhost in the last commit.

### 4.3 chronicle (dtonon/chronicle @ b7130f8, v0.7.0, active)

- **Rule.** An event is stored if (a) the owner signed it, or (b) it is a gift
  wrap tagging the owner by a WoT member or with PoW above `POW_DM_WHITELIST`,
  or (c) it belongs to a **thread the owner took part in** (root note list,
  reactions/zaps to the owner's notes, `FETCH_ALL_INTERACTIONS`) **and** its
  author is in the WoT (2nd degree) or has PoW above `POW_WHITELIST`, or the
  owner explicitly tagged it (`isWhitelistedForThread`).
- **Graph.** Same shape as wot-relay: `MIN_FOLLOWERS` over all counted pubkeys.
  Membership test is a **linear scan** of the `trustNetwork` slice
  (wot.go:13), O(n) per event. Defaults in code: `REFRESH_INTERVAL` 3 h
  (README 24), `MIN_FOLLOWERS` 1 (README 3), `POW_WHITELIST` 999 (off).
- **Notes.** Blossom with media backup, negentropy with owner-only AUTH,
  deletion-skipping option. Its "Zero (0) disables WoT" remark follows from
  `Difficulty >= 0` being always true.

### 4.4 pyramid (fiatjaf/pyramid @ 8d359ee, active, 86 stars)

Not a graph relay first: a hierarchical **invite tree** (members invite up to a
configured number, descendants are the inviter's responsibility, drops cascade,
`kind 28934/28935` claims). Its **inbox**, **network** and **moderated** relays
use WoT:

- Aggregated set: members' follow lists (hop 1), then the follow lists of those
  followed pubkeys **only if followed by at least `MinFollowedBy` members**
  (default absolute 2; may be a percent of members) (wot/filter.go
  `ComputeAggregated`): the threshold gates *expansion*, not inclusion.
- Stored as an **Xor8 filter** keyed on 8 bytes of the pubkey, rebuilt every
  48 h; swapped through an `atomic.Pointer`.
- `SpecificallyBlocked` pubkeys are removed from the graph (they neither
  count nor expand).
- Bootstrap: **fail-closed**, "blocked: wot still being computed, wait some
  minutes". Reason prefixes are NIP-01 conformant.
- Inbox rule: must `p`-tag a member who has not flagged the author; hellthread
  limit (default 10); DMs filtered by WoT and optionally `AUTH`; a member can
  ban the author through a kind-1984 report (checked with a bloom filter, then
  confirmed against the stored report).

### 4.5 MOAR (barrydeen/moar @ 77789ef, Rust, active)

Named WoT sets (`[wots.<id>]`: `seed`, `depth` clamped to 1-4, default 1 in code
and 2 in the example, `update_interval_hours` 24), each used by name in a relay's
`policy.write.wot`, `policy.read.wot`, search `wot_only`, and sync/crawl
`authors_from_wot`. Persists the set and a pubkey -> depth map to disk and reloads
it if fresher than the interval; status machine `Pending / Building / Ready /
Error`. No minimum-followers rule. [F] No documentation of how it is meant to
replace haven beyond the NixOS wiki sentence.

### 4.6 Smaller and related

| project | what it shows |
|---|---|
| strfry write-policy plugins (hoytech/strfry @ 4cd3cf6, docs/plugins.md) | One JSON line in per event (`event`, `receivedAt`, `sourceType` IP4/IP6/Import/Stream/Sync/Stored, `sourceInfo`, `authed`), one verdict out (`accept` / `reject` / `shadowReject`), strictly one request at a time. WoT in strfry is a script a human writes. The `sourceType` field is how operators exempt imports and sync. |
| strfry-wot (joelklabo @ f85ab60) | Plugin that asks a scoring HTTP API per event (PageRank, 5 sybil signals, 51K nodes / 622K edges as the README states), accepts unknown pubkeys by default (`WOT_ALLOW_UNKNOWN=true`) and fails open on errors and on L402 payment required. |
| a strfry operator's blog (https://blog.dpinkerton.com/posts/building-a-web-of-trust-nostr-relay/, 2026-01-29) | The three-rule policy many people reach for: accept if the author is in the WoT, **or** the event tags someone in the WoT, **or** kind is 0/3/10002. The author's numbers: 78,561 events / 274 MB before, 5,034 / 20 MB after the policy **and a prune of the old junk**. The set there is hop 1 only (the owner and their follows), which suggests `wot_depth = 1` is enough for many personal relays. |
| grain (0ceanSlim/grain @ 93d3560) | Mute-list import: kind-10000 lists of named "mute list authors" become blacklists, refreshed every 30 min. WoT permission groups are on its roadmap (v0.9.4). |
| nostr-social-graph (mmalmi @ bcf6675) | Client-side library: follow *distance* (0 = you, 1 = follow, 2 = follow of follow) and mutes, binary snapshots, optional PageRank. Its `shouldShow` is `distance <= 2 && !isMuting(root, pubkey)`: exactly our hop rule plus the mute lists. |
| NIP-85 Trusted Assertions (nips@7b2b463) | Providers publish kind 30382 (`d` = subject pubkey, tags such as `rank` 0-100, `followers`); users declare providers in kind 10040. Providers must use one key per algorithm and per user viewpoint. A relay can *consume* them as stored events. |
| Vertex (vertexlab.io), nostrbtc.com GrapeRank | WoT as a paid or hosted service, personalized per source; Vertex's own post argues NIP-85 is too limiting for real-time personalized rank. A third-party service on the publish path is what we decided against. |
| NIP-56 reports, NIP-51 mute lists | Kind 1984 with a report type as the third element of the `p`/`e` tag (`spam`, `impersonation`, `illegal`, ...). Kind 10000 mute lists: public `p` tags plus an encrypted part the relay cannot read. |

### 4.7 Defaults: documentation versus code [F]

| knob | haven docs | haven code | wot-relay README | wot-relay code | chronicle README | chronicle code |
|---|---|---|---|---|---|---|
| minimum followers | 3 | **0** | 3 | **1** | 3 | **1** |
| refresh interval | 24 h | 24 h | 24 h | **3 h** | 24 h | **3 h** |
| archival sync | n/a | n/a | FALSE | **TRUE** | n/a | n/a |

Migration consequence: an operator who "uses the defaults" is running the
**code** default, not the documented one. The migration table in §5.3 gives
both, and the translator (a future tool) must ask rather than assume.

## 5. Compatibility matrix and migration

Verdict vocabulary, as the owner asked: **match** (same behaviour),
**superset** (same behaviour plus more), **differs** (intentionally different;
the reason is given), **no** (not supported; the reason is given). "Stage" says
when it lands (§9). Keys named `wot_*` are *proposed*; existing keys (rate,
NIP-86, acquire) are real and listed in nostrogotho.conf.

### 5.1 Trust computation

| behaviour | haven | wot-relay | chronicle | pyramid | ours | verdict / why |
|---|---|---|---|---|---|---|
| root(s) | owner + whitelisted npubs (merged) | one `RELAY_PUBKEY` | owner | members of the invite tree | `wot_roots` (list); empty = `relay_pubkey` + `nip86_admins` | **superset** (S1) |
| hop 1 = the roots' follows | trusted unconditionally | counted; needs `MINIMUM_FOLLOWERS` too | counted; needs `MIN_FOLLOWERS` too | trusted | trusted unconditionally | **match haven**; differs from the other two (they make a direct follow need k vouches; see §3.1) (S1) |
| hop 2 | needs `>= min` followers among hop-1 members | counted | counted | needs `MinFollowedBy` (default 2) to **expand** | `>= wot_min_followers` distinct hop-1 vouchers | **match haven** (S1). pyramid gates expansion, we gate inclusion: differs, see below |
| hop 3 | not offered (haven's maximum is hop 2) | not offered (two stages only) | not offered | not offered | `wot_depth = 3` adds a third hop with the same rule | **superset** (S1) |
| depth numbers | 0 off, 1 roots only, 2 + follows, 3 + follows of follows | fixed 2 | fixed 2 | fixed 2 | `wot_depth = 0` roots only; 1 + follows; 2 + follows-of-follows; 3 + one more | **differs**: our number is hops, haven's number is hops + 1 (migration: `wot_depth = WOT_DEPTH - 1`) (S1) |
| minimum counting | per member, newest list | counts increment per `p` tag and appear to accumulate across refreshes (§4.2) | same as wot-relay | per member | per distinct member, newest list, `p` tag once per list | **differs** (correct counting) |
| the minimum covers hop 1? | no | yes | yes | n/a | no | as above |
| follow-list cap | none | `MAX_ONE_HOP_NETWORK` 50,000 follows; `MAX_TRUST_NETWORK` 40,000 members | none | none | `wot_max_follow_list` (default 5,000 [S]) per voucher beyond hop 1; `wot_max_members` global | **superset** (S1/S2) |
| ignore "follow-everyone" accounts | `IGNORE_FOLLOWS_LIST` (README) / owner-list targets only (code) | same | none | none | `wot_ignore_lists`: these pubkeys' lists never vouch (they stay in the set if otherwise eligible) | **differs** (does what wot-relay's README says, not its code) (S1) |
| mutes remove people | no | no | no | `SpecificallyBlocked` | roots' kind-10000 mute lists and `wot_deny_lists` (S3): removed from the set and never vouch | **superset** (S3) |
| exclusion of banned from vouching | blacklist does not stop vouching | n/a | n/a | yes | NIP-86 bans and derived denies never vouch and are never members | **match pyramid** (S1) |
| data structure | `map` | map + slice | **slice scanned linearly** | **Xor8** (probabilistic) | exact flat table | **differs**: exact, O(log n) or O(1) (S1) |
| persistence of the set | none | none | none | none | rebuilt from the database at boot (seconds [E]) | **superset**: nothing to persist or to lose (S1) |

*Note (depth):* [F] haven's level 1 is the owner and whitelisted npubs only,
level 2 adds their direct follows, level 3 adds the follows of those follows
who have `WOT_MINIMUM_FOLLOWERS` common followers among hop-1 members
(pkg/wot/simple_in_memory.go, docs/wot.md). So haven's level N is our
`wot_depth = N - 1`, and haven's 0 is `wot = off`. Our depth 3 adds a third hop
and is available because the data is local; the default is 2 (D1).

### 5.2 Admission rules

| behaviour | haven | wot-relay | chronicle | pyramid | ours | verdict / why |
|---|---|---|---|---|---|---|
| author in set -> accept | yes | yes | yes (+ other conditions) | yes | policy `author` | **match** (S1) |
| author not in set but **NIP-42 identity** in set | accepted (laundering risk) | no | no | n/a | accepted **only** for kinds in `wot_inbox_kinds` (default 1059 gift wraps) | **differs**: narrower on purpose (S2) |
| event tags a trusted pubkey | **AND** with author-in-WoT on the inbox relay | n/a | n/a | inbox: tags a member, hellthread cap | policy `author-or-inbox` (OR) or `author-and-inbox` (AND) | **superset** (S2) |
| p-tag cap | no | no | no | 10 | `wot_max_p_tags` (default 10 for inbox rule) | **match pyramid** (S2) |
| gift wraps | allowed through `OnlyGiftWrapped` + WoT identity | rejected (random author) | accepted when tagging owner and signed by WoT member or PoW | n/a | `wot_inbox_kinds` + AUTH identity + recipient in set | **superset** (S2) |
| kind 4 (legacy DMs) | `OnlyGiftWrapped` rejects them | rejected for everyone | n/a | n/a | not touched by WoT (NIP-17 module and `min_pow` apply) | **no** (not WoT's concern) |
| always-open kinds (profile, relay lists, follows) | no | no | n/a | n/a | `wot_open_kinds` (default empty; the strfry blog uses 0, 3, 10002) | **superset**, off by default |
| PoW bypass | no | no | `POW_WHITELIST`, `POW_DM_WHITELIST` | no | no (`min_pow_difficulty` is global) | **no** (D12) |
| rate limit for non-members | IP limiter per relay | 5/min/IP, burst 30 for all | no | optional | `wot_untrusted_rate_ip` / `wot_untrusted_rate_pubkey` (S2): when set, a non-member is admitted at this lower rate instead of being rejected | **superset** (S2) |
| bootstrap (graph empty) | blocking build at boot | **accept everything** | reads as reject-all until the first build (the slice is empty; not run) | **reject**, retryable | `enforce` rejects retryably until built (D3 recommends fail-closed); `observe` accepts | **differs from wot-relay** (fail-closed is the safe default) (S1) |
| reject strings | no prefix on write | `not in web of trust` (no prefix) | n/a | NIP-01 prefixes | NIP-01 prefixes | **differs**: NIP-01 requires `prefix: ` (S1) |
| enforcement point | after signature | after signature | after signature | after signature | after signature | **match** (§7 T9) |

### 5.3 Read side, lists, operations

| behaviour | haven | wot-relay | chronicle | pyramid | ours | verdict / why |
|---|---|---|---|---|---|---|
| gate who may query | chat relay: AUTH + in WoT | no | no (owner-only AUTH for negentropy) | DMs filtered by WoT, optional AUTH | `wot_read = off / member`: AUTH required, identity in set (`auth-required:` then `restricted:`) | **superset** (S3) |
| hide non-WoT events from results | no | no | no | no | no | **no** (non-goal, §2.4) |
| whitelist (always allowed) | `WHITELISTED_NPUBS_FILE` | none | whitelisted npubs for thread rule | members | `wot_allow` + NIP-86 `allowpubkey` | **superset** (S1) |
| blacklist | `BLACKLISTED_NPUBS_FILE` + owner's kind 10084 | none | none | block list | NIP-86 `banpubkey` + `ban_file` + `wot_deny` | **superset** (S1); kind 10084: see below |
| haven's kind-10084 ban list | owner publishes, applied on all relays | no | no | no | `wot_deny_lists = 10084` (S3, optional): the owner's list is read from the database | **match** by option; **no** by default (non-standard kind) |
| NIP-86 management | yes (own state file) | no | no | yes | yes (durable, in the database) | **match** |
| NIP-43 membership | no | no | no | invite tree (28934/28935) | existing `nip43` unchanged; members are an allow source | **superset** (S1) |
| NIP-11 advertisement | no | no | no | partly | `restricted_writes` set whenever `enforce` can reject; `auth_required` when read gated | **superset** (S1) |
| retention (delete old) | no | `MAX_AGE_DAYS` | no | per-relay rules | none; retention is a separate feature | **no** (D13; not WoT) |
| archive subscribed network | import of owner and tagged notes by date | `ARCHIVAL_SYNC` loop | thread archive | sync jobs | `acquire` + admission (§6.6) | **superset** (S2) |
| push mirroring (blastr; strfry stream/router) | `BLASTR_RELAYS_FILE`: re-publishes **the owner's** events, timeout 5 s | no | no | no | **required by the owner (2026-12-05); separate spec, not WoT**. WoT integrates by being the filter for what is mirrored (§6.9) | **no** until the mirror spec lands |
| JSONL backup/restore | yes | no | migration mode | no | `--export`/`--import` exist (docs/ARCHITECTURE.md); import passes through admission | **match** |
| Blossom | yes | no | yes | yes | no | **no**: separate service, out of scope (§5.4) |
| dashboard / analytics | yes | counters page | no | stats | `/metrics` only | **no**: Prometheus text instead |

### 5.4 haven's four relays, and how to map them

[F] haven is one process serving four relays on one port: **private**
(owner only), **chat** (WoT-gated DMs), **outbox** (the owner's public notes,
Blossom), **inbox** (events tagging the owner, WoT-gated, plus a periodic
pull from seed relays). We run one relay per process, and each is a plain
config file:

| haven relay | the equivalent here | config |
|---|---|---|
| private | a relay that only the owner can read and write | `members_only = 1`, `relay_pubkey = <owner>`, `nip42 = 1`; `wot = off` (a `wot` stays off) |
| outbox | public read, owner-only write | `members_only = 1` (or `wot = enforce`, `wot_depth = 0`) behind its own hostname |
| inbox | strangers may write if they tag the owner and are in the WoT | `wot = enforce`, `wot_policy = author-and-inbox` (haven's AND) or `author-or-inbox` (strfry-blog OR); `wot_max_p_tags = 10` |
| chat | gift wraps from anyone who is authenticated as a member | `wot = enforce`, `wot_inbox_kinds = 1059`, `wot_authed_identity = 1`, `wot_read = member` |

nginx routes the four hostnames (the owner's existing deployment shape) or four
paths to four systemd units; each has its own database file. [S] This is more
files and no more risk; a four-in-one process is a convenience that Go's
shared runtime makes cheap and our single-writer model does not.

### 5.5 Environment variable migration

**haven** (`.env`, defaults are the code's; see §4.7):

| haven | ours | notes |
|---|---|---|
| `OWNER_NPUB` | `relay_pubkey` (hex; `nostrogotho --npub-to-hex` is *proposed*) | npub to hex is a one-liner for the operator; haven takes npub |
| `WOT_DEPTH` (3) | `wot_depth = WOT_DEPTH - 1` (so 3 -> 2); 0 off -> `wot = off`; 1 -> `wot_depth = 0` | see §5.1 note |
| `WOT_MINIMUM_FOLLOWERS` (code 0, docs 3) | `wot_min_followers` | **ask**: with 0 or 1 haven is not filtering hop 2. We default to 3 [S] (D1) |
| `WOT_REFRESH_INTERVAL` (24h) | `wot_refresh_secs` (default 3600) | ours is local and cheap; also event-driven |
| `WOT_FETCH_TIMEOUT_SECONDS` (30) | `wot_fetch_secs` (S2) | per fetch batch |
| `IMPORT_SEED_RELAYS_FILE`, `IMPORT_START_DATE`, `IMPORT_*_TIMEOUT_*`, `INBOX_PULL_INTERVAL_SECONDS` | `acquire_relays`, `acquire_filter` with `since`, `acquire_interest` | the same job, one subsystem |
| `WHITELISTED_NPUBS_FILE` | `wot_allow` (a file or list of hex keys) | npubs must be converted |
| `BLACKLISTED_NPUBS_FILE` | `ban_file` (existing) | |
| `BLASTR_RELAYS_FILE`, `BLASTR_TIMEOUT_SECONDS` | the mirroring spec (separate) | required by the owner |
| `<RELAY>_EVENT_IP_LIMITER_*`, `<RELAY>_CONNECTION_RATE_LIMITER_*` | `rate_events_per_min_ip`, `rate_events_burst_ip`, `rate_reqs_*` | token buckets map; haven's per-relay values become per-process |
| `<RELAY>_ALLOW_EMPTY_FILTERS`, `ALLOW_COMPLEX_FILTERS` | `max_filters`, `max_req_authors`, `max_filter_items` | different knobs, same intent |
| `MANAGEMENT_API_ENABLED` | `nip86 = auto/off` | |
| `BACKUP_*`, `S3_*`, `BLOSSOM_*`, `ANALYTICS_*`, `DB_ENGINE`, `BADGER_*`, `LMDB_*`, `HAVEN_LOG_LEVEL` | none | out of scope or replaced (SQLite, `/metrics`, `stats_log_secs`) |

**wot-relay:**

| wot-relay | ours | notes |
|---|---|---|
| `RELAY_PUBKEY` | `relay_pubkey` + implicit `wot_roots` | |
| `MINIMUM_FOLLOWERS` (README 3, code 1) | `wot_min_followers` | counted differently (§5.1): same number admits slightly different sets; fixture test reports the difference |
| `REFRESH_INTERVAL_HOURS` (README 24, code 3) | `wot_refresh_secs` | |
| `MAX_ONE_HOP_NETWORK`, `MAX_TRUST_NETWORK` | `wot_max_follow_list`, `wot_max_members` | |
| `IGNORE_FOLLOWS_LIST` | `wot_ignore_lists` | see §5.1 |
| `SEED_RELAYS`, `MAX_RELAYS` | `acquire_relays`, `acquire_max_connections` | |
| `ARCHIVAL_SYNC`, `ARCHIVE_KINDS`, `ARCHIVE_REACTIONS` | `acquire = 1` + `acquire_filter` (`{"kinds":[...]}`) | |
| `MAX_AGE_DAYS` | none | retention is not WoT (D13) |
| `RELAY_NAME`, `RELAY_DESCRIPTION`, `RELAY_ICON`, `RELAY_CONTACT`, `RELAY_URL` | `relay_name`, `relay_description`, `relay_icon`, `relay_contact`, `relay_url` | |
| `DB_PATH`, `PORT` | `--db`, `--port` (existing flags); `INDEX_PATH`, `STATIC_PATH`: none | |
| funding-goal lock | none | out of scope |

**chronicle:** `MIN_FOLLOWERS`, `REFRESH_INTERVAL` as above;
`POW_WHITELIST` / `POW_DM_WHITELIST` -> none (D12); `NEGENTROPY` ->
`sync_enabled = 1`, `NEGENTROPY_AUTH` -> none (we require no AUTH for NIP-77 by
default; D14); `BLOSSOM_*` -> none; `SKIP_DELETIONS` -> none (NIP-09 is
always honoured here); `FETCH_ALL_INTERACTIONS` and the thread rule -> S4 rule
`thread` (deferred); `MIGRATION_MODE` -> `--import`.

**pyramid:** `Wot.MinFollowedBy` -> `wot_min_followers` (percentages unsupported;
use an integer); hellthread limit -> `wot_max_p_tags`; invite tree -> NIP-43 +
`wot_roots` with the admin team (we do not replicate the cascade of
responsibility, which is pyramid's own model).

**strfry (plugin users):** a plugin that accepts a set of pubkeys -> `wot_allow`;
one that accepts "author in WoT or tags someone in WoT or kind in {0,3,10002}"
-> `wot_policy = author-or-inbox`, `wot_open_kinds = 0,3,10002`.
`sourceType` exemptions (Import/Sync/Stream bypass) -> §6.9 (imports pass
through the same admission by default; a flag exempts them).

**nostr-rs-relay (whitelists):** `pubkey_whitelist` -> `wot_allow` with
`wot_depth = 0` and `wot = enforce`.

## 6. Design

### 6.1 Shape

```
                    network side (S2)                         local side (S1)
  acquire (existing) ---- admission ----> SQLite (single writer, FULL sync)
     ^   targeted REQ for missing                |
     |   kind 3 / 10000 / 10002                  | reader connection (WAL snapshot)
     |                                           v
  wot "wanted lists" <-------------- wot builder thread (nice 10, one at a time)
   (authors with no stored list)       roots + lists + deny + allow  ->  snapshot N
                                                 |  validate (guards), then ONE pointer swap
                                                 v
  worker threads: accept_publish / accept_query ---> lookup in snapshot N (O(1), no SQL)
```

- The builder is a **pure function** `build(roots, lists, config) -> snapshot`.
  It reads stored events and nothing else: no sockets, no clock beyond
  timestamps for logging. Any machine with the same database and config
  computes the same bytes (G1).
- The network side is the *existing* acquirer, given one extra job: keep the
  newest kind-3 / kind-10000 / kind-10002 of the people who vouch. It
  exists in S2; S1 works with whatever is stored (the operator's own events,
  their imports, and what `acquire_interest` already collects).
- The writer thread, `synchronous=FULL`, the batch transaction, and "OK after
  durable commit" are not touched. The builder owns one **read-only**
  connection (the projector already does the same, src/core/projector.c) and
  never holds a write lock. [F] WAL readers do not block the writer; they only
  delay checkpoints while a read transaction is open, so each build uses
  short read transactions (a chunk of authors at a time, then commit).

### 6.2 Terms

| term | meaning |
|---|---|
| **root** | a pubkey the operator names as the source of trust (`wot_roots`) |
| **voucher** | a set member whose newest kind-3 list is used to vouch for others |
| **hop** (tier) | 0 = root; h = entered the set at expansion step h |
| **depth** | the number of expansion steps (`wot_depth`), 0..3 |
| **k** | `wot_min_followers`: distinct vouchers needed at hop >= 2 |
| **allow set** | `wot_allow`, NIP-86 allowed pubkeys, NIP-43 members, admins, operator: admitted regardless of the graph |
| **deny set** | NIP-86 bans, `ban_file`, `banned_pubkeys`, `wot_deny`, derived denies (mute/ban lists, S3): never admitted, never vouch |
| **snapshot** | the immutable result: keys, tiers, counts, generation |
| **generation** | a counter incremented on each applied snapshot; 0 means "no build yet" |

### 6.3 Trust sources

| source | kind / origin | what it gives | stage |
|---|---|---|---|
| roots' and vouchers' **follow lists** | kind 3 (NIP-02) `p` tags | edges, hop and voucher counts | S1 |
| operator config | `wot_roots`, `wot_allow`, `wot_deny`, `wot_ignore_lists` | roots, exceptions | S1 |
| **NIP-86 state** | the `mgmt` table | bans (deny), allowed pubkeys (allow), admins | S1 |
| **NIP-43** | members (kind 13534 / `members_only`) | allow | S1 |
| roots' and moderators' **mute lists** | kind 10000 (NIP-51), public `p` tags only | derived deny | S3 |
| roots' and moderators' **reports** | kind 1984 (NIP-56) with type `spam`/`impersonation`/`illegal` `p` tags | derived deny, optional, off by default | S3 |
| haven-style ban list | kind 10084 from `wot_roots` | derived deny, off by default (non-standard) | S3 |
| **NIP-65 relay lists** | kind 10002 | where to fetch someone's lists (acquisition only) | S2 |
| **NIP-85** trusted assertions | kind 30382 `rank`/`followers` from a declared provider (kind 10040) | an extra allow source: "provider rank >= X" | S4, optional |
| thread participation | chronicle's rule | allow | deferred |

Encrypted entries in mute lists (NIP-44 in `content`) are unreadable by the
relay and are ignored; a deny list is therefore a lower bound. [F] NIP-51 says
mute lists hold public `p` tags and may hold private ones in `content`
(nips@7b2b463, 51.md).

### 6.4 The computation

Input: `roots`, the newest stored kind-3 list of each author (`lists`),
`k`, `depth`, `cap`, `ignore`, `deny`. All sets are sets of 32-byte keys.

```
tier[r] = 0 for r in roots
for h in 1 .. depth:
    count = {}                                 # candidate -> distinct vouchers
    for v in members with tier < h:            # roots and earlier hops
        if v in ignore or v has no list: continue
        if |list(v)| > cap and tier[v] != 0: continue      # stuffed list: skip, never truncate
        for p in set(list(v)):                 # a p tag counts once per list
            count[p] += 1
    need = 1 if h == 1 else k
    new  = { p : count[p] >= need, p not in tier, p not in deny }
    tier[p] = h for p in new
members = tier  U allow          # allow entries have tier "allow" if not otherwise in the set
```

Rules that follow from it:

1. **One list per author:** only the newest kind 3 counts (replaceable-event
   rules: higher `created_at`, ties by lower id, as NIP-01 says). Old lists
   never contribute.
2. **A direct follow of a root is a vouch** (k = 1 at hop 1). At hop >= 2 a
   candidate needs *k distinct vouchers*; a voucher counts once however many
   times it lists the candidate.
3. **Vouchers are all members of earlier hops**, not only the previous hop
   (a root's own vote still counts at hop 2).
4. **Roots are never removed**, and a root is not subject to `cap`; a root in
   `deny` is a configuration error reported at start (the root wins).
5. **Deny wins and silences:** a denied pubkey is neither a member nor a
   voucher. Removing a voucher can shrink the set transitively; the build
   handles this because denied keys never enter `tier`.
6. **`wot_ignore_lists`** names pubkeys whose lists never vouch (the
   "follows 5,000 bots" accounts). They may still be members. A root cannot
   be ignored.
7. **Determinism:** members enter in a fixed order (hop, then key bytes);
   caps (`wot_max_members`) truncate in that order, and the build records
   that it truncated (metric and log line).
8. **Ordering independence:** the result does not depend on input order
   (tested by shuffling, G1).

Complexity: one pass per hop over the lists of the vouchers of that hop;
total work is the sum of vouchers' list sizes: at most
`|vouchers| x cap` entries. Memory during a build: a hash table of
candidates, about 64 B per distinct candidate [E: 32 B key, 4 B count, 1 B
tier, open addressing at 50% load]. Typical sizes [E, from the 2026 graph
shapes the others report, not measured here]: a personal root following 500
people, each following about 500: hop 1 = 500 members, hop 2 candidates =
about 150,000 distinct pubkeys, set about 5,000-30,000 at k = 3; build time
well under a second. A root following 5,000 people at depth 3 can see 10^6
candidates and 64 MB transient memory.

**Worked example** (also the first test fixture; Appendix B has the program):

```
R follows A B C        A follows D E F        B follows D E        C follows D G
depth 2, k 2  ->  R:0  A,B,C:1  D:2 (A,B,C)  E:2 (A,B)       F, G not members (1 voucher each)
ignore B      ->  D:2 (A,C)  E dropped (only A)
deny D        ->  E:2, D out
depth 1       ->  R, A, B, C
k 3           ->  D:2 only (3 vouchers), E out
```

### 6.5 Admission policy

#### Modes

| `wot` | effect | use |
|---|---|---|
| `off` (default) | module idle; no builder thread, no memory, no behavioural change; the check is skipped | everyone today |
| `observe` | builds the set, decides, **accepts everything**, counts what `enforce` would reject by reason, logs a rate-limited sample | the first week on a real relay; tuning `k` and `depth` |
| `enforce` | rejects as below | production |

Changing the mode, roots or any `wot_*` key applies on a config reload
(`config_reload`, existing); a changed set-defining key triggers a rebuild.

#### Order of checks (extends NOSTR_COMPATABILITY.md "Write policy: precedence")

| # | check | result |
|---|---|---|
| 1 | blocked IP (existing) | connection refused |
| 2 | banned pubkey (existing) | `blocked:` |
| 3 | banned event id (existing) | `blocked:` |
| 4 | disallowed kind (existing) | `blocked:` |
| 5 | **derived deny** (new): `wot_deny` and deny lists | `blocked: this pubkey is on this relay's deny list`; treated exactly like a ban; never reaches the writer |
| 6 | an allowed event id, a NIP-86 admin, the operator, a `wot_allow` pubkey or a root | skips 7, 8 and 9 |
| 7 | kind allow list (existing) | `blocked:` |
| 8 | **write allow list** (existing step 7), with one more allowed class: it is *active* when the NIP-86 pubkey allow list is not empty **or** NIP-43 `members_only = 1` **or** `wot = enforce`. Writers allowed = the **union** of NIP-86-allowed pubkeys, NIP-43 members, admins, the operator and the WoT set (D5). A relay that does not use WoT sees no change | `restricted:` |
| 9 | **WoT policy** (below), for an author not already allowed in 8 | per the reasons table |
| 10 | rate limits (existing; an optional lower class for non-members, S2) | `rate-limited:` |

(Step 8 and step 9 are one decision in code: the WoT set is one more member
of the union, and `wot_policy` only matters for an author outside it.)

Signature and id verification happen **before** all of these (§7 T9). The
writer re-checks the hard bans only (existing `commit_check`, O(1)); a
WoT-derived change after admission does not recall an event already queued.

#### `wot_policy` (what "trusted" means for an event)

| value | accept when | for |
|---|---|---|
| `author` (default) | the event's author is in the set | notes relays, communities |
| `author-or-inbox` | the author is in the set, **or** the event `p`-tags a recipient (`wot_recipients`) and has at most `wot_max_p_tags` p-tags | personal inbox, the strfry-blog rule |
| `author-and-inbox` | the author is in the set **and** the event tags a recipient | haven's inbox relay |

- `wot_recipients = roots` (default; haven's owner + whitelist, pyramid's
  members) or `members` (anyone in the set).
- `wot_open_kinds` (default empty) are accepted from anyone, within rate
  limits: the strfry-blog setting is `0,3,10002`. [S] Leaving kind 3 open is
  convenient for newcomers and gives strangers a way to put 5,000-p-tag lists
  in the database, so it is off. Non-member lists are stored but never read by
  the builder.
- **Gift wraps and other random-key kinds** (`wot_inbox_kinds`, default `1059`;
  S2): the author is ignored; the event is accepted when (a) it has 1..`wot_max_p_tags`
  p tags, **and** (b) the connection is NIP-42-authenticated, **and** (c) the
  **authenticated** pubkey is in the set, **and** (d) a recipient is a
  member. Without AUTH: `auth-required:`. The authenticated identity is never
  consulted for other kinds (haven consults it for all; §4.1, T6).
- `wot_max_p_tags` also limits the number of p tags that count: an event with 200
  p tags is rejected `restricted: too many p-tags (max 10)` for inbox purposes,
  and is *not* made welcome by tagging a member.

#### Reads

`wot_read = off` (default) changes nothing. `wot_read = member` (S3) makes
`accept_query` answer `CLOSED auth-required:` until the connection
authenticates, then `CLOSED restricted: you must be in the web of trust to
query this relay` when the authenticated pubkey is neither a member nor in the
allow set. Roots, admins and the operator always pass. Queries are never
filtered *by* the set (§2.4).

#### Reasons (exact text; all carry the NIP-01 prefix)

| situation | reason |
|---|---|
| not in set | `restricted: this relay only accepts events from its web of trust` |
| inbox policy, no member tagged | `restricted: events here must be addressed to a member of this relay's web of trust` |
| too many p tags | `restricted: too many p-tags (max N)` |
| derived deny | `blocked: this pubkey is on this relay's deny list` |
| first build not finished (`enforce`) | `error: web of trust is being built, retry in a minute` |
| wrap without AUTH | `auth-required: authenticate to send this kind` |
| read, no AUTH / not member | `auth-required: authenticate to query this relay` / `restricted: you must be in the web of trust to query this relay` |

None names a voucher, a hop or a count (T9).

### 6.6 Graph acquisition

**Where the lists come from.** From the database. Three ways they get in:

1. the operator publishes or imports their own kind 3 (roots are always
   admitted, so this works from an empty database);
2. the existing **acquirer** (`acquire = 1`): `acquire_interest` already keeps
   "these roots and whom they follow" (their kind 3 via the projections) and
   asks the relays named in NIP-65 lists and kind-3 hints (config:
   acquire_interest, acquire_hinted_relays);
3. clients publishing to the relay (a member's new follow list is admitted
   because the author is a member).

The first two cover a personal relay. For depth >= 2 the vouchers are hop-1
members, whose lists the relay may never have seen. **S2 adds a "wanted
lists" feed** to the acquirer:

- After each build the builder computes the vouchers (members with tier <
  depth, sorted by tier then key) that have **no stored kind 3** or whose list is older than
  `wot_refetch_secs` (default 14 days), up to `wot_fetch_batch` (default 2,000)
  per cycle; the acquirer asks for `kinds [3, 10000, 10002]`,
  `authors` (<= `acquire_authors_per_req` = 200 per REQ), no `since`, `limit` =
  3 x authors, using the same rate/byte budgets and relay selection as
  everything else it does (`acquire_max_bytes_per_sec`,
  `acquire_max_subs_per_relay`, hinted relays, backoff).
- Arriving events go through the **normal admission path** (they are members'
  events, so they pass `author`), are committed by the single writer with a
  FULL sync, and mark the builder dirty. The next build sees them. A cold start
  converges in about `depth` build cycles: at most `depth x (debounce + fetch)`
  minutes [E: 3-10].
- **No fetch happens inside the build.** A failed or empty fetch cannot
  shrink or poison the set, and the metric "vouchers without a list" (6.11)
  tells the operator how complete the answer is. This is the structural fix for
  haven's and wot-relay's refresh-replaces-the-set behaviour (§4.1, §4.2).
- `wot_fetch_relays` (optional) names relays used *only* for these wanted-list
  REQs; by default the acquirer's relays are used.
- Everything the acquirer already refuses stays refused: private addresses,
  TLS verification, per-relay byte limits. WoT adds no new outbound path.

**Limits.** [E] A relay with a 5,000-member hop 1 has 5,000 vouchers; the
first fill is 25 REQs of 200 authors each, about 1-3 MB per relay at the
sizes seen in practice (a follow list is usually 5-50 KB; kind 3 lists of
10^4 follows are about 700 KB), at 4 MB/s per upstream: seconds to minutes.

### 6.7 Data model and bounds

**Snapshot (immutable once published):**

```c
typedef struct wot_snapshot {
    uint32_t gen;                 /* 0 never published */
    uint32_t n;                   /* members */
    uint32_t mask;                /* table size - 1, power of two >= 2n */
    uint8_t  hop_max;             /* depth built */
    uint8_t  truncated;           /* wot_max_members reached */
    uint8_t  (*key)[32];          /* n keys, sorted bytewise: explain, tests, diffs */
    uint8_t  *tier;               /* n bytes: 0 root, 1..3 hop, 255 allow-only */
    uint32_t *table;              /* open addressing: 1 + index into key[], 0 empty */
    uint32_t refs;                /* readers inside; freed at 0 after retire */
    ...                           /* counts per tier, build time, input digest */
} wot_snapshot_t;
```

- **Lookup:** hash the first 8 bytes of the key (pubkeys are already uniform;
  no hash function needed), probe `table`, compare 32 bytes. One or two
  cache lines; no allocation, no SQL, no lock beyond 6.8.
- **Exact:** a hit is a member; there are no false positives and no false
  negatives. (pyramid's Xor8 has a false-positive rate near 1/256 [F: 8-bit
  fingerprints; the exact rate is the data structure's, not measured here].)
- **Size:** 32 B key + 1 B tier + 8 B table (4 B per slot, load <= 0.5) =
  **41 B per member** [E]. 10^5 members = 4.1 MB; 10^6 = 41 MB; the
  default cap `wot_max_members = 1,000,000` bounds the snapshot at about 41 MB
  (+ the same again for a moment during a swap, 6.8).
- **Build memory:** candidates at about 64 B each (6.4), bounded by
  `wot_max_candidates` (default 4,000,000 = about 256 MB peak). Exceeding
  it **fails the build** (the old set stays, metric and log), because truncating
  candidates would make the result depend on traversal order.
- **No `follow_edge` table, no projection table** needed: the newest kind 3
  per author is one index lookup in the existing author index, and the builder
  reads each voucher's tags once. [E: needs confirming in storage_project.c /
  the author index when S1 starts; if a per-author newest-kind lookup is
  slow, a per-build `kind=3` scan is the fallback; both are reader-only.]
- **Persistence:** none. The snapshot is rebuilt at boot from the database
  (seconds [E]). There is nothing to corrupt and nothing to migrate. (MOAR
  persists its set; haven, wot-relay, chronicle rebuild from the network.)
- **Allow-only entries** (`wot_allow`) are in the table with tier 255 so
  `--wot-explain` and metrics can tell them apart; the policy treats them the
  same as members.
- **Denies** are *not* in the snapshot; they live in the existing NIP-86 hash
  sets (bans) and in a second small immutable table `wot_deny` (derived denies,
  same shape, S3).

**Bounds summary:**

| bound | default | what happens at the limit |
|---|---|---|
| `wot_max_members` | 1,000,000 | truncate deterministically (hop, then key); flag `truncated`; warn |
| `wot_max_candidates` | 4,000,000 | build fails; old set stays |
| `wot_max_follow_list` | 5,000 | a non-root voucher with a longer list is skipped (not truncated) |
| `wot_depth` | 2 | 3 allowed |
| build threads | 1 | a build in progress coalesces further dirty marks |
| read transaction | one chunk (1,000 authors) | commit and reopen between chunks |
| fetch batch | 2,000 authors per cycle | next cycle continues |

### 6.8 Applying a snapshot without touching the writer

1. The builder finishes a candidate snapshot privately (no one else can see it).
2. **Guards** (6.11, T2, T8): `wot_change_guard`. If the new set is more than
   50% smaller than the current one, or more than twice as large, the
   candidate is **held**, not applied; it is applied once three consecutive
   builds (at least `wot_debounce_secs` apart) produce the same input digest,
   which is how a real, persistent change gets through and a one-off glitch
   does not. Generation 0 is exempt (nothing to protect). A held snapshot sets
   a gauge and logs a line naming both sizes.
3. **Swap:** `cur = candidate` under a mutex that also guards the refcount
   (below), generation incremented, the previous snapshot retired.
4. **Reclaim:** the retired snapshot is freed when its `refs` reaches 0.

**Reader protocol (S1).** A worker's `lookup` does: lock mutex, `s = cur`,
`s->refs++`, unlock; probe; lock, `s->refs--` and free if retired and 0, unlock.
Two short critical sections per decision (tens of ns uncontended [E]). It is the
same pattern as the NIP-86 hash sets (one rwlock per list, src/nips/nip86.c).
`refs++` happens inside the same lock that guards `cur`, so a reader can never
take a reference on a snapshot that is being freed. **Fallback if G3 shows the
lock in a profile:** each worker caches `(gen, snapshot*)` in its
`relay_conn` shard slot, compares one relaxed atomic generation per event, and
re-takes the lock only when the generation changed; a timer hook on each shard
drops stale references so an idle worker never pins an old snapshot. Both are
plain mutexes and atomics, no hazard pointers or epochs.

**Why the writer is unaffected:**

- no write transaction, no `INSERT`, no `mgmt` row: nothing for the single
  writer to schedule or fsync;
- the builder reads through its own connection; a WAL read does not block the
  writer, and each short read transaction ends before the next chunk;
- the writer thread only sets one atomic "dirty" flag (a kind-3 / 10000
  event for a voucher, a ban change) at most once per event: O(1), no lock;
- `commit_check` is untouched: it keeps checking the hard bans only, O(1).

**Fairness (docs/FAIRNESS.md).** The builder runs at `nice 10`, processes in
chunks (1,000 authors), and yields between chunks; it never runs while another
build is pending. Its measured effect on query and publish latency is the G5 gate.

### 6.9 Interactions

| with | rule |
|---|---|
| **NIP-86** | bans always win; the roots default to `relay_pubkey` + `nip86_admins` (D6). NIP-86 `allowpubkey` adds an allow entry (S1, with the union rule in 6.5). A ban or unban bumps the builder's dirty flag (a ban silences a voucher). NIP-86 itself gains **no** WoT methods (§2.4); an operator inspects the set with `--wot-explain` and `/metrics`. NIP-86 stays auto-enabled when its admin and URL resolve (the owner's preference); **WoT does not auto-enable** (D4) because it rejects writes. |
| **NIP-43** | members are an allow source (union). A relay may run `members_only = 1` and `wot = enforce` together: members and the circle can write. |
| **NIP-42** | `wot_read = member` and gift-wrap identity use the existing AUTH state; no new challenge logic. `restricted_writes` / `auth_required` are advertised. |
| **NIP-11** | `limitation.restricted_writes = true` when `enforce` can reject anyone; `limitation.auth_required = true` only with `wot_read = member`. Nothing else is added (no set size: it would help scrapers). The `supported_nips` list is unchanged (WoT is not a NIP). |
| **NIP-17 / 59** | see `wot_inbox_kinds` (6.5). The existing NIP-17 module (hides wraps from non-recipients) is independent and unchanged. |
| **Rate limits** | existing per-IP / per-pubkey limits apply to everyone. S2 adds an optional **lower class for non-members**: `wot_untrusted_rate_ip`, `wot_untrusted_rate_pubkey`; when set (> 0) a non-member that would be rejected under `author` is admitted at that rate instead (the "public relay" operator). |
| **Fairness** | the builder at `nice 10`, bounded chunks and memory (6.7-6.8). |
| **acquire** | wanted-lists feed (6.6). Acquired events pass admission; `acquire_interest` roots default to `wot_roots` when unset (S2). |
| **Mirroring (push; required by the owner 2026-12-05)** | separate spec. WoT's part: the **same snapshot decides what is mirrored out** (`mirror_filter = wot` mirrors only events by members, like haven's blastr mirrors only the owner's). The mirror reads the snapshot through the same lookup; no second set. Mirrored-in events (a peer's stream) pass the normal admission path like any other. |
| **Sync (NIP-77)** | negentropy reads the database; events a sync delivers pass admission and so are WoT-filtered on the way in. `sync_enabled` is unchanged. |
| **`--import` / `--segment-import` / restore** | **bypass WoT** by default (the operator ran it on their own file; with `enforce` and an empty database, an import would otherwise reject almost everything: the set is empty until the lists arrive). Bans still apply. A flag `--import-wot` runs the imported events through admission. haven's JSONL restore also ignores blacklisting (§4.1). |
| **Query cache** | WoT never filters query results, so cached replies stay valid. With `wot_read = member` every successful reply is to a member; `accept_query` runs before the cache is consulted [E, to be confirmed in code: the qcache check order]. |
| **Chord / federation (Phase E, docs/CHORD-DSHT.html)** | WoT stays a **local policy**: each node computes its own set. Nothing in WoT gossips membership; a future federation may *read* a peer's published NIP-85 assertions (S4). |
| **Strfry-style plugins (deferred)** | none. If they return they sit after step 6 and can only reject, never override a ban. |

### 6.10 Configuration reference

All keys are **proposed (not implemented)**. Defaults are for the stage that
introduces the key. Names follow the existing style (`snake_case`, flat,
repeatable list keys like `acquire_interest`). Stage 1 exposes **12** keys on
purpose; the rest are added only when their feature lands.

| key | default | meaning | stage |
|---|---|---|---|
| `wot` | `off` | `off` / `observe` / `enforce` | S1 |
| `wot_roots` | `relay_pubkey` + `nip86_admins` | 64-hex pubkeys, repeatable | S1 |
| `wot_depth` | `2` | hops, 0..3 | S1 |
| `wot_min_followers` | `3` | distinct vouchers required at hop >= 2, 1..64 | S1 |
| `wot_max_follow_list` | `5000` | per-voucher list cap (non-roots) | S1 |
| `wot_ignore_lists` | empty | pubkeys whose lists never vouch | S1 |
| `wot_allow` | empty | pubkeys always allowed (file or list) | S1 |
| `wot_deny` | empty | pubkeys always denied (superset of `banned_pubkeys` semantic, set in the same file) | S1 |
| `wot_max_members` | `1000000` | cap on the snapshot | S1 |
| `wot_refresh_secs` | `3600` | periodic rebuild | S1 |
| `wot_debounce_secs` | `60` | wait after the last relevant change before a rebuild | S1 |
| `wot_policy` | `author` | `author` / `author-or-inbox` / `author-and-inbox` | S1 (inbox values S2) |
| `wot_max_candidates` | `4000000` | build memory bound | S2 |
| `wot_change_guard` | `50` | percent shrink (or 2x growth) held for three stable builds; 0 = off | S2 |
| `wot_recipients` | `roots` | `roots` / `members` | S2 |
| `wot_open_kinds` | empty | kinds accepted from anyone | S2 |
| `wot_max_p_tags` | `10` | p-tag cap for inbox purposes | S2 |
| `wot_inbox_kinds` | `1059` | kinds judged by authenticated identity | S2 |
| `wot_authed_identity` | `1` | allow that rule | S2 |
| `wot_fetch_batch`, `wot_refetch_secs`, `wot_fetch_relays` | 2000, 14 d, empty | wanted-lists feed | S2 |
| `wot_untrusted_rate_ip`, `wot_untrusted_rate_pubkey` | 0 | admit non-members at this events/min instead of rejecting | S2 |
| `wot_read` | `off` | `off` / `member` | S3 |
| `wot_deny_lists` | empty | kinds read as deny lists: `10000`, `10084`, `1984` | S3 |
| `wot_moderators` | empty | extra pubkeys whose deny lists count | S3 |
| `wot_nip85_provider` | empty | declared provider for the S4 allow source | S4 |

Flags (proposed): `--wot-explain <hex|npub> [--db PATH]` (S1),
`--wot-dump [--db PATH]` (S1; writes the sorted member list, one hex key per
line, for diffs and tests), `--wot-prune --dry-run` (S3), `--import-wot`
(S2), `--npub-to-hex` (S1, a one-line helper because every competitor takes npubs).

Reload behaviour: keys marked "set-defining" (`wot_roots`, `wot_depth`,
`wot_min_followers`, `wot_max_follow_list`, `wot_ignore_lists`, `wot_allow`,
`wot_deny`, `wot_max_members`) trigger a rebuild on `config_reload`; the rest
take effect at the next decision.

### 6.11 Observability

**Metrics** (`/metrics`, existing; prefix `nostrogotho_`; proposed):

| metric | type | meaning |
|---|---|---|
| `nostrogotho_wot_members{tier="root\|1\|2\|3\|allow"}` | gauge | set size by tier |
| `nostrogotho_wot_generation` | gauge | applied generation (0 = none yet) |
| `nostrogotho_wot_built_timestamp_seconds` | gauge | when the applied snapshot was built |
| `nostrogotho_wot_build_seconds` | gauge | duration of the last build |
| `nostrogotho_wot_build_failures_total` | counter | builds that failed (db error, candidate cap) |
| `nostrogotho_wot_swap_held_total` | counter | candidates held by the change guard |
| `nostrogotho_wot_swap_held` | gauge | 1 while a candidate is held |
| `nostrogotho_wot_truncated` | gauge | 1 if `wot_max_members` cut the set |
| `nostrogotho_wot_vouchers_without_list` | gauge | vouchers with no stored kind 3: the **coverage** number |
| `nostrogotho_wot_vouchers_total` | gauge | vouchers considered |
| `nostrogotho_wot_stale_seconds` | gauge | now - built timestamp (alert when > 2 x `wot_refresh_secs`) |
| `nostrogotho_wot_admit_total{result="accept_trusted\|accept_allow\|accept_inbox\|accept_open\|accept_authed\|reject_untrusted\|reject_inbox\|reject_denied\|reject_ptags\|reject_building\|observe_would_reject"}` | counter | every decision |

Alert suggestions (documentation, not code): `swap_held == 1`,
`vouchers_without_list / vouchers_total > 0.2` for an hour, `stale_seconds >
7200`, `build_failures_total` rising.

**Logs** (existing `stats_log_secs` style, one line per event, no per-event spam):
`wot: gen 17 members 41,203 (root 2, hop1 1,022, hop2 40,179) built in 1.4 s
vouchers 1,024 without-list 11`; `wot: build held: 41,203 -> 9,880 (-76%);
waiting for 3 stable builds`; and in `observe`, one sample line per
`stats_log_secs` of the top would-reject reasons.

**Explain.** `nostrogotho --wot-explain <pubkey> --db PATH` prints, from the
database (so it works while the relay runs, using a read connection):

```
pubkey 3bf0...  IN SET  tier 2 (follow of follows)  vouched by 4 of 3 required:
  1. 82c1...  (hop 1)  list 2026-11-30  1,022 follows
  2. ...
config: wot_depth 2 wot_min_followers 3 ; allow no ; deny no ; NIP-86: not banned
```

or `NOT IN SET: 2 of 3 vouchers (…); hop 1 follows: no`. It lists at most 20
vouchers. [S] That one command is worth more to operators than any dashboard,
because "why was my friend rejected?" is the first question after turning this on.

**OK prefixes.** As in 6.5; every false OK or CLOSED carries a NIP-01 prefix;
the reason strings are constants, so tests and clients can match on them.

## 7. Security and abuse analysis

Attacker goals: (a) get spam stored or delivered, (b) get the relay to refuse
legitimate people, (c) burn the relay's CPU, memory or disk, (d) learn
something the operator did not publish. Assets: the set, the writer queue, the
database.

| # | threat | how it works | mitigation here | residual risk |
|---|---|---|---|---|
| T1 | **Sybil farm** | the attacker mints 10^6 keys that follow each other | nobody inside vouches for them; with k >= 2 at hop 2 the farm needs k real members to follow its keys | none from the farm alone |
| T2 | **Colluding or compromised vouchers** | k hop-1 accounts (bought, phished, or friends turned) follow a batch of attacker keys, who then become hop-2 members | k >= 3 default; `wot_max_follow_list` stops a voucher that follows 50,000; `wot_ignore_lists`; the **change guard** holds a build that doubles the set; `--wot-explain` names the k vouchers; an NIP-86 ban of a voucher removes it and its votes at the next build | the attacker gets exactly what k real people sign. [S] Raising k and lowering depth is the dial; there is no free lunch |
| T3 | **Follow-list stuffing** | one voucher lists 100,000 pubkeys to blow up memory or counts | skip lists above the cap (non-roots), candidate table cap (`wot_max_candidates`) fails the build, not the process; a build in progress is bounded in time per chunk | a root that really follows 100,000 (a bot) must raise the cap knowingly |
| T4 | **Builder resource exhaustion** | many vouchers x large lists | candidate cap (256 MB default), `nice 10`, one build at a time, chunked read transactions, debounce 60 s so a flood of kind 3 does not cause a flood of builds | a flood of valid kind-3 events from members still costs writer time (that is existing admission cost, rate-limited) |
| T5 | **Gift-wrap spam** (NIP-59 random keys) | wraps pass any author check or fail it for everyone | judged by NIP-42 identity, recipient member, p-tag cap, AUTH required | an authenticated member can still send wraps to a member; that is trust working as designed |
| T6 | **Identity laundering** | a trusted account authenticates and deposits events authored by anyone (haven behaviour) | the authenticated identity is consulted only for `wot_inbox_kinds`; other kinds are judged by author | a member can still wrap and forward; they are accountable (ban them) |
| T7 | **Bootstrap window** | while the set is empty, an open relay (wot-relay) accepts everything, or a fail-closed one rejects everyone | `enforce` is fail-closed with a retryable `error:`; roots and admins are exempt so the operator can always publish their kind 3; `observe` is the safe first step | a fresh relay cannot take strangers' events for the first minute: intended |
| T8 | **Poisoned or partial refresh** | a fetch fails or returns a truncated list and the set shrinks (haven, wot-relay) | no fetch inside the build; the **change guard** holds a big shrink until three stable builds; the previous snapshot always stays in force on any error; `stale_seconds` is exported | a real mass-unfollow is applied after three builds (about 3 minutes with a short debounce, longer with the default): intended |
| T9 | **Membership oracle** | if WoT were checked *before* signature verification, anyone could publish junk claiming pubkey X and learn whether X is a member from the answer | the check is **after** signature verification, so an answer to "is X a member?" needs a valid signature by X; all rejects use the same text; no vouchers are named in any response; `wot_read` is the only read-side surface and it answers about the asker only | the set is derived from public lists, so a determined person can recompute it with the same config. The relay does not make that easier |
| T10 | **Operator lockout** | wrong root, empty roots, a typo in a key | `enforce` refuses to start with zero resolvable roots (error line, relay stays in `observe`); roots, admins and the operator are always exempt; NIP-86 keeps working; `--wot-explain` on the operator's own key | a wrong root that *is* a real stranger's key is a trust decision, not a bug |
| T11 | **Old-list replay** | republishing an older kind 3 to change the graph | replaceable-event rules (newest `created_at`) apply at storage; the builder reads the newest only | none new |
| T12 | **Spam CPU** | rejects still cost a signature check | the reject happens after verification; the existing per-IP rate limiter runs earlier, and `wot_untrusted_rate_*` can lower the budget for non-members | [S] a pre-verification filter would save CPU but creates T9; not done |
| T13 | **Privacy of the graph** | the set reveals who the operator trusts | everything in it is public (kind 3 is public); the relay exposes no member list, and `wot_read = member` never reveals membership of anyone but the asker | the metrics expose sizes only |
| T14 | **Misreporting** | `restricted_writes` unadvertised or wrong | NIP-11 reflects the live mode | clients may ignore it |
| T15 | **Time-of-check races** | an event admitted just before a ban or an unfollow | the writer re-checks hard bans (existing); a derived-deny or set change after admission does not recall an event already queued | at most the events in flight (milliseconds to seconds) |
| T16 | **Eclipse of acquisition** | the attacker runs the only relay that serves a voucher's list and serves an old or empty one | lists are signed; an older list is never newer than what is stored; a missing list only *lacks* a vouch; the coverage metric exposes the gap | a voucher with no stored list vouches for no one |
| T17 | **Stale vouchers** | long-dead accounts whose old lists still vouch | v1 does not age vouchers out; `wot_ignore_lists` and bans are the tools; a `wot_voucher_max_age_secs` rule is in §11 as unknown, not designed | accounts that sold or lost their key keep vouching |

Notes on what this design does **not** do: it is not a reputation system; it
cannot tell a good follow from a careless one; it does not defend a relay
against a determined attacker who becomes a real member of the circle.

## 8. Test plan and acceptance gates

Every test runs without the network and without live relays (house rule); the
integration tests use local relays on ephemeral ports like the existing
suites.

### 8.1 Unit

| test | what it proves |
|---|---|
| `tests/test_wot_graph.c` | builder vs the reference model (Appendix B): the worked example; 10,000 random graphs (random roots, caps, ignore, deny, depth 0..3, k 1..5); shuffled input order gives identical bytes; hop and voucher rules; determinism of truncation at `wot_max_members` |
| `tests/test_wot_snapshot.c` | lookup correctness (hit, miss, collisions at load 0.5, all-zero and all-ff keys); refcount and retire rules; **TSan**: 8 reader threads hammering `lookup` while the builder swaps 1,000 snapshots (no leak, no use-after-free, no torn read); ASan clean |
| `tests/test_wot_guard.c` | change guard: shrink by 76% is held; three stable builds apply it; growth 2x held; generation 0 exempt; error leaves the old set |
| `tests/test_wot_policy.c` | the decision table of 6.5 for every `wot_policy`, every kind class, AUTH and no-AUTH, p-tag cap, recipients roots/members, deny beats allow, root beats everything but deny, union with NIP-86 allow and NIP-43 members, `observe` accepts and counts |
| existing `tests/test_keyset.c` | unchanged (the NIP-86 sets) |

### 8.2 Integration (`tests/test_wot.py`)

1. Start a relay with `wot = enforce`, roots R. Publish R's kind 3 (R, always
   admitted). Wait for gen 1. A follows -> publish by A accepted, by stranger
   S rejected with the exact `restricted:` text.
2. **Bootstrap**: with an empty database and `enforce`, a stranger gets
   `error:` until gen >= 1; the root can publish immediately.
3. **Observe**: all accepted; `admit_total{result="observe_would_reject"}`
   equals the number a stranger sent.
4. **Hop 2 and k**: fixtures from 6.4 at depth 2, k 2 and 3: membership equals the model;
   `--wot-dump` equals the model's output.
5. **Ban / allow / deny / precedence**: a banned member is rejected `blocked:`;
   banning a voucher removes its votes at the next build; `allowpubkey` admits a
   stranger; deny beats allow; union with `members_only`.
6. **Inbox**: `author-or-inbox`, `author-and-inbox`, p-tag cap 10 vs 11, recipients roots vs members.
7. **Gift wraps**: wrap without AUTH -> `auth-required:`; authenticated member +
   member recipient -> accepted; authenticated stranger -> rejected; authenticated member
   sending a kind-1 authored by a stranger -> rejected (T6).
8. **Reads** (`wot_read = member`, S3): unauthenticated REQ closed `auth-required:`;
   authenticated stranger `restricted:`; member passes; COUNT too.
9. **Durability** (G7): publish under `enforce`, SIGKILL after the OK, restart,
   the event is present and the set is rebuilt to the same digest. The existing
   `test_durability` suite passes unchanged.
10. **Guards** (T8): replace R's kind 3 by an empty one: the set is held for
    three builds, then applied; a corrupted-database fixture leaves the old set.
11. **Acquisition** (S2): a local fixture upstream serves lists for the
    hop-1 members; the relay fetches only `kinds [3,10000,10002]`; the set grows to hop 2;
    `vouchers_without_list` falls to 0; a down upstream leaves the set unchanged.
12. **NIP-11**: `restricted_writes` true under `enforce`, false under `observe`/`off`;
    `auth_required` only with `wot_read`.
13. **Metrics**: every series in 6.11 present, increasing as expected.
14. **Import**: `--import` into an empty database under `enforce` stores everything;
    with `--import-wot` stores only roots and what passes.
15. **Reload**: changing `wot_depth` and `wot_min_followers` on a reload rebuilds; changing `wot` to `off`
    stops the builder thread and frees the snapshot.
16. **Relay tester**: 39/39 with `wot = off`; and with `wot = enforce` for events by a root.

### 8.3 Compatibility fixtures

Python re-implementations (kept in `tests/wot_compat/`) of: haven's `Refresh`
at levels 1, 2, 3 and minimum 0..5; wot-relay's two-stage counting with and
without the accumulate quirk; chronicle's; pyramid's expansion rule. Fixed
graphs of 50-5,000 nodes. Gates: our set equals haven's for the same
inputs (G8); the *documented* differences from wot-relay and chronicle are the
only ones (hop 1 without the minimum; per-list counting); the translation table
of 5.5 is exercised by a test that maps each env var to a key and runs both.

### 8.4 Performance and soak

- **Hot path (G3):** microbench the lookup at 10^4, 10^5, 10^6 members; the
  publish bench (`tools/loop.sh`, 5 interleaved repetitions, same method as
  docs/FAIRNESS.md §5.1; results recorded in BENCHMARKS.md) with `wot = off` versus `enforce` with a
  1M-member set: within 1%.
- **Builder (G4, G5):** build at 10^5 and 10^6 candidates: time and peak RSS; run the
  fairness bench (tools/bench/fairbench.sh) and the publish bench while a forced
  rebuild runs every 10 s: p50 and p99 within noise.
- **Soak:** 24 h with a changing graph (a script publishing follow-list
  changes), with TSan and ASan builds for an hour each: no growth in RSS, no
  failed OK, `generation` monotonic.
- **Real data (read-only):** one `--wot-dump` run from the owner's real kind-3 data
  (fetched once through the existing acquire path against public relays, with the
  owner's say-so), to confirm the size and time estimates in 6.4 and 6.7.

### 8.5 Gates

Every stage must pass, before it is committed:

1. the full tier gate (TSan + ASan tiers, the Windows `nob_win.c` build
   compiles, `-Wall -Wextra` clean, no new dependency, `nob.c` and `nob_win.c`
   both updated for new files);
2. the unit and integration tests for the stage (8.1, 8.2);
3. the G-criteria of 2.6 listed for that stage;
4. relay-tester 39/39 and the existing durability tests unchanged;
5. `wot = off` leaves the binary's behaviour bit-for-bit unchanged (the
   existing suites run with it).

Nothing is pushed until the gate passes and the owner asks.

## 9. Staged rollout

| stage | content | exit criteria | effort [E] |
|---|---|---|---|
| **S0** | this spec reviewed; the open decisions in section 10 answered | owner decisions recorded in this file | owner time |
| **S1 core** | snapshot + builder thread from the local DB; `wot` off/observe/enforce; policy `author`; roots, depth, k, caps, ignore, allow, deny; NIP-86/NIP-43 union; reasons; bootstrap fail-closed; NIP-11 `restricted_writes`; metrics; `--wot-explain`, `--wot-dump`, `--npub-to-hex`; unit + integration tests 1-5, 9, 12-13, 15-16; compat fixtures for haven | G1, G2, G3, G4, G5, G7, G8, G9 (explain, observe), G10 | 3-4 days |
| **S2 network + inbox** | wanted-lists feed in the acquirer; refresh safety (change guard, candidate cap, stale metrics); policies `author-or-inbox`, `author-and-inbox`; recipients, open kinds, p-tag cap; gift-wrap identity; non-member rate class; `--import-wot` | G6; tests 6, 7, 10, 11, 14; the real-data run (8.4) | 3-4 days |
| **S3 lists and reads** | `wot_read`; deny lists (10000, 1984, optionally 10084) and moderators; `--wot-prune --dry-run`; per-tier counts in explain | test 8; explain shows deny sources | 2-3 days |
| **S4 optional** | NIP-85 allow source; thread rule; mirror filter integration (when the mirroring spec lands) | decided after S3 | not estimated |
| **Dogfood** | after S1: the owner's own relay in `observe` for 7 days, then `enforce` with `wot_depth = 1` or 2; read the would-reject counts; compare with haven or wot-relay if they run side by side | zero legitimate rejections in 7 days; or a tuning change recorded here | 1 week elapsed |

Order against the other owner priorities of 2026-12-05 [S]: mirroring is a
requirement and **independent** of WoT (it does not need the set; WoT only
filters what is mirrored later), so the two can proceed in either order.
WoT S1 is the smaller piece. The strfry plugin protocol and the nostream
migration are deferred and nothing here depends on them.

## 10. Decisions for the owner

Each has options and a recommendation. If a decision is not answered, the
recommendation is what S1 will implement.

| # | decision | options | recommendation | why |
|---|---|---|---|---|
| D1 | default depth and minimum followers | (a) depth 2, k 3 (the documented defaults of haven, wot-relay and chronicle); (b) depth 2, k 1 (what the wot-relay and chronicle **code** runs); (c) depth 1 | **(a)** | the docs say 3 and the code says 0 or 1, so operators effectively run unfiltered hop 2 today; 3 is a real Sybil lever; depth 1 is a single `wot_depth` change |
| D2 | does a direct follow need k vouchers? | (a) no: a follow of a root is a vouch (haven, pyramid); (b) yes (wot-relay, chronicle) | **(a)** | otherwise your own follows can be rejected |
| D3 | before the first build, `enforce` | (a) fail-closed, retryable `error:`; (b) accept everything (wot-relay) | **(a)** | an open window defeats the purpose; roots are exempt so the operator is never locked out |
| D4 | default state | (a) `off`; (b) auto-on whenever a root resolves, like NIP-86 | **(a)** | NIP-86 auto-enable was your preference for NIP-86 only; WoT rejects writes, so surprise is expensive. `observe` is one line |
| D5 | combining allow sources | (a) union (NIP-86 allow, NIP-43 members, WoT, `wot_allow`); (b) intersection | **(a)** | the existing write allow list is already a union of lists; an intersection would make `wot_depth = 0` plus members_only an empty set |
| D6 | default roots | (a) `relay_pubkey` + `nip86_admins`; (b) explicit only | **(a)** | zero-config for the personal relay; shown in the startup line so it is never a surprise |
| D7 | gift-wrap identity | (a) AUTH identity for kind 1059 only; (b) off (reject wraps from strangers); (c) all kinds (haven) | **(a)** | NIP-59's own advice; (c) launders authorship |
| D8 | inbox policy defaults | `wot_policy = author`; recipients `roots`; p-tag cap 10 | as stated | matches haven's owner/whitelist and pyramid's cap; the OR vs AND choice is one key |
| D9 | gate reads in v1? | (a) S3; (b) never; (c) S1 | **(a)** | few operators need it; haven's chat relay does; it needs AUTH and cache care |
| D10 | maximum depth | (a) 3 (default 2); (b) 2 only | **(a)** | local data makes hop 3 cheap; the guards bound it; if you want fewer knobs, (b) |
| D11 | kind 10084 (haven's ban list) | (a) optional deny list (S3, off); (b) not supported | **(a)** | it is a non-standard kind but it lets haven users keep their published bans |
| D12 | PoW bypass (chronicle) | (a) decline; (b) add `wot_pow_bypass` | **(a)** | it is off by default in chronicle's code (999) and `min_pow_difficulty` exists |
| D13 | retention (wot-relay `MAX_AGE_DAYS`) | (a) separate feature, not WoT; (b) include | **(a)** | retention is useful for any relay; do it once, not inside WoT |
| D14 | NIP-77 AUTH (chronicle `NEGENTROPY_AUTH`) | (a) not WoT; (b) `sync_auth` later | **(a)** | different problem (who may sync) |
| D15 | non-member rate class for public relays | (a) S2; (b) later; (c) never | **(a)** | it is the difference between a closed relay and a relay that is merely harder on strangers |
| D16 | NIP-85 allow source | (a) S4 optional; (b) never | **(a)** | cheap to read; but it hands trust to a third party and its key policy is the provider's |
| D17 | pruning events already stored | (a) `--wot-prune --dry-run` only (S3); (b) never; (c) automatic | **(a)** | stored data is the operator's; `enforce` does not delete; dry run shows the savings (the strfry blog author pruned by hand) |
| D18 | import under `enforce` | (a) bypass by default, `--import-wot` to filter; (b) always filter | **(a)** | an empty database cannot admit its own restore; haven's restore ignores the blacklist |
| D19 | change guard defaults | (a) hold shrink > 50% or growth > 2x until 3 stable builds; (b) off | **(a)** | cheap insurance (T2, T8); the operator can set 0 |
| D20 | the mirror filter | `mirror_filter = wot` in the mirroring spec | decide in that spec | WoT only exposes the lookup |

## 11. Honest unknowns

Things I did not verify; each is an S1 first-week item.

- **U1 Author index lookup cost.** I read src/storage/storage_project.c and the
  rank code and believe the newest kind 3 per author is one indexed lookup;
  not measured. Fallback: one `kind = 3` scan per build (reader only).
- **U2 Who calls `on_event` and when.** The header says kind listeners and
  `timer` run on the writer thread; I did not confirm whether `on_event` runs
  before or after the batch commit, nor whether a listener on kinds 3 / 10000
  would alter the dispatcher's "first accepting listener wins" rule. Fallback: the builder
  polls a cheap "newest kind-3 `created_at` / rowid" every few seconds.
  A debounce of at least 5 s covers the commit gap either way.
- **U3 qcache check order** relative to `accept_query` (6.9).
- **U4 The timer hook's threads.** The thread-local snapshot cache fallback needs a
  per-shard periodic hook; the header says `timer` runs on the writer thread only.
  The primary design (mutex + refcount) does not need it.
- **U5 Estimates.** 41 B per member, 64 B per candidate, build seconds, 200 ns
  lookup: derived, not measured. G3 to G5 are the measurements.
- **U6 Real-graph shape.** The 150,000-candidate figure for a 500 x 500 root
  is an order-of-magnitude guess; the real-data run (8.4) replaces it.
- **U7 Competitor behaviour was read, not run.** The accumulating counts in
  wot-relay, haven's min-followers default of 0, and chronicle's empty-list
  rejection are code readings at the SHAs in Appendix A; a runtime
  reproduction was not done.
- **U8 NIP-66 bias.** The market numbers count relays that announce
  themselves in NIP-66 monitors and report `software` in NIP-11; private relays
  and relays that hide their software are invisible, so haven's real share
  could be larger or smaller. strfry plugin users are undetectable.
- **U9 pyramid count.** STRATEGY.md's table lists pyramid as 2; the NIP-66
  `software` field gives 89 including forks (§2.5); I did not locate the original
  classification.
- **U10 Stale vouchers (T17)** have no age rule; whether one is needed is
  unknown until a real graph is inspected.
- **U11 Windows.** The builder thread uses the same pthread shim as the
  projector; I did not check how `nob_win.c` maps `nice`, so on Windows the
  builder simply runs at normal priority until that is checked.
- **U12 Name of keys and flags** may change when code is written; this file
  is updated first, then the code (house rule).

## Appendix A: sources and SHAs

All read on 2026-12-05 from shallow clones in `/workspace/wt-wot-research/`
(public code only, no authenticated or live-relay access).

| project | URL | commit read | commit date |
|---|---|---|---|
| haven | https://github.com/barrydeen/haven | 59ded4d8c962cd5b83052f031a5a8fae6add2348 | 2026-11-14 |
| wot-relay | https://github.com/barrydeen/wot-relay | 8d86e3edf687626db4b55942bcbb45aac1915fc0 | 2026-11-14 |
| chronicle | https://github.com/dtonon/chronicle | b7130f84d1c400aeef172fe65357069b0acfab9c | 2026-10-16 |
| pyramid | https://github.com/fiatjaf/pyramid | 8d359ee7977411d65d32b5ea96849cd7af9cb15a | 2026-11-27 |
| MOAR | https://github.com/barrydeen/moar | 77789efaaed072d280a55a84291e747954b7efa9 | 2026-07-16 |
| grain | https://github.com/0ceanSlim/grain | 93d3560224de8c34d13d0a980d26680732ceaec3 | 2026-12-02 |
| strfry | https://github.com/hoytech/strfry | 4cd3cf64850caf47dda46c2a2abbbf3525a64d10 | 2026-09-04 |
| strfry-wot | https://github.com/joelklabo/strfry-wot | f85ab608ac20987e5562190cdacd0491eeae8313 | 2026-02-09 |
| nostr-social-graph | https://github.com/mmalmi/nostr-social-graph | bcf6675098434a65cd782f0ad4d4d733edeea3a5 | 2026-12-06 (UTC) |
| nips | https://github.com/nostr-protocol/nips | 7b2b4633a305db26e8356bb5454a6c190ad6083e | 2026-12-02 |

Specific files and lines used: haven `config.go:122-125`, `pkg/wot/simple_in_memory.go`
(lines 60-235), `policies.go:20-65`, `docs/wot.md`, `docs/access-control.md`;
wot-relay `main.go` (lines 199-225 bootstrap, 309-364 defaults, 556-600
refresh), `.env.example`; chronicle `wot.go:12-30`, `checks.go:9-30`, `config.go:37-52`;
pyramid `wot/filter.go` (lines 35-120), `wot/wot.go:62`, `global/settings.go`
(401, 423), `inbox/core.go:175-185`; MOAR `src/wot.rs:398-427`; strfry
`docs/plugins.md`; strfry-wot `README.md`; grain `ROADMAP.md` (v0.9.4).

Other sources: NIP-01, 02, 11, 17, 42, 43, 51, 56, 59, 65, 85, 86, 98 at
nips@7b2b463 (86 and 43 also pinned at 62d5fed in NOSTR_COMPATABILITY.md);
https://blog.dpinkerton.com/posts/building-a-web-of-trust-nostr-relay/
(2026-01-29); GitHub API repository metadata on 2026-12-05 (archived flags,
stars, push dates); the NIP-66 snapshot `/workspace/bench/strategy/nip66_raw.json`
(2026-11-30) and `persoft.txt`, re-counted by `/workspace/bench/strategy/nip66_wot.py`;
the NixOS wiki sentence about haven and MOAR as recorded in the research notes
(not re-fetched for this page).

Repo files this plugs into: src/nips/nip_plugin.h (hooks and threading
contract), src/nips/nip86.c (hash sets behind one rwlock), src/nips/nip43.c,
src/nips/nip11.c, src/core/projector.c (reader-connection thread), src/core/acquire.c
(targeted REQs, `acquire_interest`), src/storage/storage_project.c, nostrogotho.conf.

## Appendix B: reference model and worked example

The model is a 20-line Python function; the C builder must produce the same
`tier` map for every input (G1). It is also kept at
`/workspace/wt-wot-research/wot_ref.py` and will move to `tests/wot_ref.py` in S1.

```python
def build(roots, lists, depth=2, k=3, cap=3000, ignore=(), deny=(), allow=()):
    deny = set(deny) - set(roots)
    ignore = set(ignore) - set(roots)
    tier = {r: 0 for r in roots}
    for h in range(1, depth + 1):
        count = {}
        for v, t in tier.items():
            if v in ignore or v not in lists:
                continue
            fl = set(lists[v])
            if len(fl) > cap and t != 0:
                continue
            for p in fl:
                count[p] = count.get(p, 0) + 1
        need = 1 if h == 1 else k
        new = {p for p, c in count.items()
               if c >= need and p not in tier and p not in deny}
        for p in new:
            tier[p] = h
    return tier          # allow entries are added by the caller with tier 255
```

Note that within one hop `tier` is not modified until the loop over the
vouchers has finished, so the order of iteration cannot change the result
(rule 8 in 6.4).

Worked example, run on 2026-12-05 against the model:

```
lists = {R:[A,B,C], A:[D,E,F], B:[D,E], C:[D,G]}
build([R], lists, depth 2, k 2)            -> R0 A1 B1 C1 D2 E2
build([R], lists, depth 2, k 2, ignore B)  -> R0 A1 B1 C1 D2
build([R], lists, depth 2, k 2, deny D)    -> R0 A1 B1 C1 E2
build([R], lists, depth 1, k 2)            -> R0 A1 B1 C1
build([R], lists, depth 2, k 3)            -> R0 A1 B1 C1 D2
```
