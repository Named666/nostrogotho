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
(strfry-based damus / nos.lol / primal do not list 77; purplepag.es lists it
without supporting it). Caveats: the sets are at most ~240 events, one round;
multi-round behaviour with large sets is covered by tests/interop_strfry.py
(local strfry) and tests/test_nip77.py, not by live relays.
