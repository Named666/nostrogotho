# NIP-77 against live relays (read-only), 2026-11-28

Tool: tools/nip77_live.py (our C negentropy initiator, build/neg_harness).
Never publishes. Per relay: one NIP-11 GET; if `supported_nips` has 77, ONE
websocket connection, a plain REQ of a small filter as truth set T (9 well
known authors, kind 1, 14-day window ending 15 minutes ago, limit 500), then
negentropy sessions on the same filter with 6-8 s between every step:
A local set empty (need must equal T); B T minus 2 plus 2 bogus ids (need =
the 2 removed, have = the 2 bogus); C every other event of T (need = the other
half). Any NOTICE / CLOSED / NEG-ERR / error stops that relay (no retry).
Total traffic: ~4 short runs on the largest relay, 1-2 on the others.

## Which relays advertise 77 in NIP-11 (one GET each)

Advertise: offchain.pub, nostr.bitcoiner.social, nostr.data.haus,
relay.angor.io, freelay.sovbit.host, nostr21.com (all strfry), relay.ditto.pub
and relay.mostr.pub (ditto-relay 2.5.2), purplepag.es.
Do NOT advertise it although they run strfry: relay.damus.io, nos.lol,
relay.primal.net, nostr.mom, relay.nostrplebs.com, relay.nos.social,
nostr-01.yakihonne.com (not tested: the check was limited to relays that
advertise 77). No: memlay (relay.snort.social), nostr.wine, nostr-rs-relay.
Unreachable at NIP-11: relay.nostr.band, relay.nostr.bg, relay.0xchat.com
(TLS EOF), nostr.oxtr.dev (502).

## Results

| relay | software | events in T | A (empty) | B (-2 +2) | C (half) | bytes A / B / C | rounds | verdict |
|---|---|---|---|---|---|---|---|---|
| offchain.pub | strfry 1.1.3 | 223-226 | ok | ok | ok | 15.0k / 4.0k / 15.3k | 1 | correct |
| nostr.bitcoiner.social | strfry 1.1.3 | 59-62 | ok | ok | ok | 4.5k / 2.1k / 6.4k | 1 | correct |
| relay.ditto.pub | ditto-relay 2.5.2 | 236-239 | ok | ok | ok | 15.8k / 4.2k / 16.6k | 1 | correct |
| nostr.data.haus | strfry 1.1.3 | 7 | ok | ok | - | 1.1k / 1.6k | 1 | correct (small set) |
| freelay.sovbit.host | strfry | 6 | ok | ok | - | 1.1k / 1.4k | 1 | correct (small set) |
| relay.angor.io | strfry 1.1.3 | 2 | ok | ok | - | 0.8k / 0.9k | 1 | correct (tiny set) |
| relay.mostr.pub | ditto-relay | - | - | - | - | - | - | redirects to relay.ditto.pub (websocket URI of the redirect is https://, our client refuses): not tested |
| nostr21.com | strfry v315 | - | - | - | - | - | - | "did not receive a valid HTTP response" on the websocket upgrade, twice: not tested |
| purplepag.es | purplepag.es 0.2.0 | 16 (kinds 0, 10002) | NOTICE "failed to parse envelope: unknown envelope label" | | | | | advertises 77 but does not implement NEG-OPEN |

Bytes are the whole session both ways. Replaying the same events would cost
about 172 KB (offchain.pub), 44 KB (bitcoiner.social), 182 KB (ditto): a
set-up from empty costs ~9% of replay (ids + timestamps only), a 2-event
difference costs 2-4 KB. Reconcile finished in one round trip each time at
these sizes (the initiator's frame limit was not binding; 4096 was tried on
offchain.pub with the same result). No errors, rate limits or CLOSED were seen
on the relays that work; no NOTICE except purplepag.es.

Correctness: every completed session matched the plain REQ of the same
filter exactly (need/have sets equal to the expected ids, both for the whole
set, a 2-event difference and a half set), which also cross-checks our
negentropy implementation against strfry 1.1.x and ditto-relay on live data.
Findings for the operator: NIP-11 `supported_nips` is not a reliable signal
(see the section below: some strfry operators turn the feature off or override
the NIP list; purplepag.es lists 77 without implementing it). Caveats of the
earlier sessions: the sets are at most ~240 events, one round; multi-round
behaviour with large sets is covered by tests/interop_strfry.py (local strfry)
and tests/test_nip77.py, not by live relays.

## Compatible list (`bootstrap_relays`)

These seven were verified working with our NIP-77 initiator (read-only; do
not re-probe them just to refresh this list). They are the default of the
`bootstrap_relays` config key (comma- or space-separated `wss://` URLs).
The list is the acquire / NIP-77 repair seed when `acquire_relays` is empty;
`sync_enabled` and `acquire_repair_secs` stay off by default, so the default
list opens no connections on its own. An explicit `acquire_relays` list
replaces it (not merged).

| URL | evidence |
|---|---|
| `wss://offchain.pub` | strfry 1.1.3, sessions A/B/C correct (223–226 events) |
| `wss://nostr.bitcoiner.social` | strfry 1.1.3, A/B/C correct (59–62) |
| `wss://relay.ditto.pub` | ditto-relay 2.5.2, A/B/C correct (236–239) |
| `wss://nostr.data.haus` | strfry 1.1.3, A/B correct (7 events; C skipped, small set) |
| `wss://freelay.sovbit.host` | strfry, A/B correct (6 events) |
| `wss://relay.angor.io` | strfry 1.1.3, A/B correct (2 events) |
| `wss://relay.nos.social` | strfry 1.0.3; one NEG-OPEN got `NEG-MSG 6100000200` in 0.25 s (feature on; 77 hidden by a custom nips list). Not a full A/B/C session. |

Not included: purplepag.es (lists 77, no NEG-OPEN implementation), nostr21.com
(WebSocket upgrade failed), relay.mostr.pub (redirects to ditto with an
`https://` URI), damus / nos.lol / primal / nostr.mom (feature off or WS 503),
or 0.9.6 relays (obsolete 5-element dialect).

## Why the big strfry relays do not list 77 (2026-11-28, America/Chicago)

Research is against hoytech/strfry 4cd3cf6 (1.1.2-148; tags 0.9.6, 1.0.0,
1.1.0, 1.1.3) plus one NIP-11 GET per relay (the earlier scan had not saved
the `negentropy` field or the full `supported_nips` list) and one read-only
NEG-OPEN per relay (`tools/nip77_probe.py`: our C initiator, protocol byte
`0x61`, NIP-77 4-element `["NEG-OPEN", sub, filter, hex]`, one author, kind 1,
6-hour window ending 15 minutes ago, 12 s between relays, stop on the first
NOTICE/CLOSED/error or a 20 s silence, then NEG-CLOSE, never publishes).

### How strfry treats NIP-77

- `relay.negentropy.enabled` defaults to **true** (added in 0.9.6, 2023-09-22).
  When false, the ingester throws and the client gets
  `["NOTICE","ERROR: bad msg: negentropy disabled"]` (the `ERROR: ` prefix is
  `sendNoticeError`).
- Since 1.0.0 (2024-09-13) the default NIP-11 list includes 77 when the
  feature is on. 1.1.0 (2026-03-17, commit 41ed761 a few weeks earlier)
  omits 45 and 77 from that default when the corresponding feature is off.
- Operators can replace the whole list with `relay.info.nips` (added in 1.0.2).
  A custom list that does not contain 77 does **not** turn the feature off.
- Independent of that list, since 1.0.0 every NIP-11 document also has
  `"negentropy": 1`, which is `PROTOCOL_VERSION - 0x60`. The field is emitted
  even when the feature is disabled: it only means "this binary speaks
  negentropy protocol v1 (0x61)". It is absent on 0.9.x.
- Protocol: 0.9.x used negentropy v0 (0x60) and a **5-element** pre-NIP-77
  `NEG-OPEN` (`sub, filter, idSize, hex`). 1.0.0 upgraded to protocol v1
  (0x61) and the 4-element NIP-77 shape (idSize dropped; IDs are 32 bytes).
  Our initiator correctly sends the 4-element v1 form (empty-set payload
  `6100000200`), which offchain.pub 1.1.3 and nos.social 1.0.3 both accepted.
- The `software` string is hardcoded to `git+https://github.com/hoytech/strfry.git`
  even on forks, so it is not evidence of upstream vs a fork.

Default 1.1.x nips with COUNT and negentropy on, auth off:
`[1,2,4,9,11,28,40,45,70,77]`. offchain.pub matches this exactly.

### Probe results (one NEG-OPEN each)

| relay | software / version | NIP-11 77 | NIP-11 `negentropy` | first response | root cause | ours? |
|---|---|---|---|---|---|---|
| nos.lol | strfry 1.1.3-3-g337829d | no (default minus 77) | 1 | `NOTICE "ERROR: bad msg: negentropy disabled"` | operator set `relay.negentropy.enabled = false` (and so 77 is omitted from the default list) | no |
| relay.primal.net | strfry 1.1.3 | no (default minus 77) | 1 | same NOTICE | same: official 1.1.3, feature off in config | no |
| nostr.mom | strfry 1.1.3-6-g2eb44e2 | no (default minus 77) | 1 | same NOTICE | same | no |
| relay.nos.social | strfry 1.0.3 | no (custom list: 12,16,20,22,33,40,62, …) | 1 | `NEG-MSG "p1" "6100000200"` (empty-set reconcile, 0.25 s) | feature **on**; `relay.info.nips` override dropped 77. Reachable by probing. | no (works) |
| relay.nostrplebs.com | strfry 0.9.6-39-g32a3677 | no | absent (pre-1.0.0) | `NOTICE "ERROR: negentropy error: negentropy query missing elements"` | feature on, but 0.9.6 wants the old 5-element `NEG-OPEN` (with `idSize`) and protocol 0x60. NIP-77 v1 is 4 elements / 0x61. | no (obsolete pre-NIP-77 dialect) |
| nostr-01.yakihonne.com | strfry 0.9.6-8-g013d611 | no | absent | same "missing elements" NOTICE | same as nostrplebs | no |
| purplepag.es | pablof7z/purplepag.es 0.2.0 (khatru / go-nostr) | **yes** (static config) | absent | `NOTICE "failed to parse envelope: unknown envelope label"` | the envelope parser never heard of `NEG-OPEN`; 77 is listed in config, not implemented. Not a version-byte or hex-vs-binary mismatch (it never looks at the payload). | no |
| relay.damus.io | reports hoytech/strfry 1.1.0-158-gb705403ddf49 | no (custom list includes 59, not 77) | 1 | WebSocket upgrade **HTTP 503** (NIP-11 GET over HTTPS succeeded) | cannot tell enabled vs disabled today. Landing page and NIP-11 show a custom nips list. `b705403` is not in public hoytech/strfry (upstream HEAD is 155 commits after 1.1.0); damus-io/strfry is a public fork last pushed 2025-10-28, *before* 1.1.0, so they are running a newer private/unpushed tree. A July 2026 third-party probe saw a silent ignore of NEG-OPEN (no NOTICE); we did not retry the 503. | no (connect failed; not a framing bug) |

### How to reach them

- Relays that list 77 and actually implement it (strfry 1.0+ with the feature on, ditto-relay): just connect, as in the sessions above.
- Relays that do not list 77 but run strfry ≥ 1.0.0 (`"negentropy": 1`): the feature may still be on (nos.social). A single tiny NEG-OPEN tells you: `NEG-MSG` / `NEG-ERR` means it works; `NOTICE "… negentropy disabled"` means the operator turned it off (nos.lol, primal, nostr.mom). Do not trust the `negentropy` field alone.
- strfry 0.9.x: speaks a different, pre-NIP-77 dialect. We should not emit that 5-element / 0x60 form; those operators would need to upgrade to 1.0+ to interoperate with NIP-77 clients.
- purplepag.es: ignore the 77 advertisement; use ordinary REQ.
- damus: retry later when the WebSocket is not 503; if it still does not list 77, one tiny NEG-OPEN (as above) will distinguish "custom nips, feature on" from "feature off" or a proxy that swallows unknown commands.

Nothing on our side was changed: the initiator already sends the current NIP-77 v1 shape, which official 1.0.3 / 1.1.3 servers accept when the operator has left the feature on.
