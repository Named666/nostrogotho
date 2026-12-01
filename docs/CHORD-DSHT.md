# Nostrogotho Chord-DSHT design specification

**Draft 0.1 · 30 November 2026**

**Code reviewed** · `Named666/nostrogotho`, branch `Chord-DSHT`, commit [`0a9300edb725`][tree].

**Audience** · Relay implementers and operators joining a federation. Sections 2–8 specify the proposed v1 profile. `MUST`, `SHOULD` and `MAY` in those sections apply to this profile. “NIP-666” is the project’s working name for the peer extension.

A gateway should answer two independent questions. **Where does this person publish or read mentions?** Their signed relay list answers that. **Which cooperating peers might also have a copy?** The ring and the provider directory answer that. Alice can change the first answer without moving a shard. A new storage node can change the second without changing Alice’s choices. [NIP-65][65]

A *preferred peer* volunteers to retain or serve a range. Several peers can accept the same signed event, hold overlapping copies and disagree temporarily about placement. Each relay controls its own admission, access and retention. Acknowledgements identify the service that actually accepted the event. This profile replaces the exclusive-primary, fencing and cutover rules in the earlier branch design and join sketch. [Earlier branch design][old]

## 1. Implementation baseline at the reviewed commit

| Area | Observed at the reviewed commit | Design consequence |
|---|---|---|
| Ring and shard math | `ring_successor` finds the first token at or clockwise after a point. `vshard_owner` calls it with the **last key of an entire prefix shard**. The implementation sorts supplied tokens in process. The running relay has no peer membership or distributed lookup service. [Ring implementation][ring] | Build peer discovery around these functions. Choose one placement rule for reads, retention and repair. |
| Signed preferences | `apply_nip65` projects read/write directions into `author_relay`. `ngdb_hinted` opens candidates from signed write evidence for configured interests. `ngdb_interest` mixes write-direction observations, kind-3 hints and signed evidence. An unrecognized marker currently falls through to “both.” The projection takes up to 32 relay entries. [Projection][project] · [Routing query][interest] | Separate the signed winner from other evidence. Preserve known-empty and truncated lists. Ignore malformed directions. |
| Upstream acquisition | `acquire.c` has pooled WS/WSS sessions, bounded fetches, retry/backoff and provenance. `take_fetch` sends an ID/profile miss batch to every eligible open session. Outbound `AUTH` challenges are ignored. [Miss dispatch][fetch] · [Inbound replies][ontext] | Add destination and access context to fetch work before attaching the overlay. Give admitted peer sessions their own authentication scope. |
| Local storage and delivery | The SQLite writer commits batches before normal successful stored-event responses. `relay_core` joins a local history snapshot to live delivery with a local sequence watermark. `storage_read.c` already merges author/kind streams. [Writer][writer] · [History/live boundary][core] · [Local reads][read] | Keep one event-admission path. Worker shards, SQLite row sequences and database filenames have local meaning. |
| Snapshots | `--segment-export`, `--segment-verify` and `--segment-import` work on local files. Export selects `event` rows by author range. Verification checks hashes, signatures, range and counts. Import makes a verification pass before feeding the normal writer. The export SQL has no peer visibility predicate. [Exporter][segment] · [Verifier][verify] · [Importer][import] | Reuse the format and verifier. Gate network export on a public-sharing predicate and a separate check for suppression evidence. |
| Repair | The NIP-77 responder builds a policy-checked snapshot. `r_start` in the acquiring client scans storage directly and reconciles a bounded time window with a configured upstream. It fetches missing IDs in one direction. [Responder][neg] · [Repair client][repair] | Reuse Negentropy for supported filters. Apply egress policy before constructing a peer digest. A healthy repair session alone cannot certify a replica. |

Section 7 of the supplied architecture and section 15 of the implementation notes call for author-key placement, overlapping replicas, conservative retirement and a local SQLite writer. The branch has progressed beyond their baseline. Its `storage_vfs.c` coalesces **local** WAL writes. Its `test_handoff.py` exercises the history/live boundary of a subscription. Cross-node membership, transport of verified pieces and distributed handoff still need implementation. [Implementation notes][upplan] · [Branch progress checklist][phase] · [Local VFS][vfs] · [Handoff test][handoff]

### First implementation on the Chord-DSHT branch

Public on-demand `REQ` misses for profiles, follow lists and relay lists use the latest locally stored NIP-65 winner. The dispatcher matches its write destinations against connected relays, including a connected relay discovered for an author. With no current list, a public miss can use configured discovery relays. A known list with no eligible connected writes yields no outward author request. Bare event-ID lookups use configured relays, and NIP-77 repair fetches IDs from the peer that offered them. Multiple peers may still hold or serve the same signed event. [Acquisition](../src/core/acquire.c) · [Wire tests](../tests/test_fetch.py) · [Repair test](../tests/test_acquire_repair.py)

The remaining routing work includes dialing an eligible disconnected outbox on demand, applying signed preferences to long-lived author subscriptions, and handling recipient inboxes and acting-user restrictions. Peer membership, provider announcements and cross-peer snapshot transfer follow the acceptance gates in section 8.

## 2. Respecting relay choices

The resolver takes an **operation** as well as a key. It keeps the acting client’s permitted destinations, the subject’s signed preferences, and the federation’s peer map as separate inputs. A relay URL alone carries no claim of membership, authorship, or access.

| Operation | Destinations and behavior |
|---|---|
| Fetch Alice’s posts, profile or follow list | Serve eligible local hits. For a remote author query, schedule Alice’s signed **write** relays first. A public provider can supply missing results under the caller’s read policy. |
| Fetch mentions of Bob (`#p`) | Query Bob’s signed **read** relays for the mentions. A peer storing events *authored by* Bob has no special coverage of events *mentioning* Bob. |
| Accept an ordinary client `EVENT` | The client selected this relay. Apply local policy and acknowledge the local outcome even when another peer is preferred for the shard. An ordinary submission carries no instruction to publish on the client’s behalf to other public relays. |
| Publish a public event on behalf of an explicitly opted-in client | For NIP-65 delivery, schedule the author’s **write** relays and the **read** relays of each valid `p`-tagged recipient. Deduplicate canonical URLs. Send the author’s current signed `10002` to the same destinations where permitted. Track acknowledgements by destination. An explicitly restricted destination set bounds the entire operation. |
| Deliver a private message or a protected event | NIP-17 gift wraps use only the recipient’s signed `kind 10050` `relay` entries. An absent or unusable list stops this delivery. For a NIP-70 `["-"]` event, the author authenticates to the destination or the relay refuses it. Exclude both paths from general forwarding, provider records and public snapshots. [NIP-17][17] · [NIP-42][42] · [NIP-70][70] |
| Search, or act for a user with relay blocks | Apply the acting user’s available NIP-51 blocked-relay list (`10006`) before dialing on their behalf. Their search-relay list (`10007`) applies to search. Keep private list contents within that user’s access context. [NIP-51][51] · [NIP-50][50] |

**Preference resolution**

1. Find `kind 10002` by exact author. Start with the local canonical event, then configured metadata/discovery relays or caller-permitted known relays. Revalidate the event ID and signature. For a given author, highest `created_at` wins and lowest event ID breaks a tie. Replace the entire prior list, including removed URLs. If projections lag, read the winning stored event for routing decisions. [NIP-01][01] · [NIP-65][65]
2. Read valid `r` tags. An omitted marker means both directions. `read` and `write` select their named direction. Ignore unknown markers and unusable URLs. Merge duplicate URL directions within the winning event. Normalize scheme, host, default port and empty root path while preserving distinct relay paths. Retain the signed original and its event ID. A deletion, applicable expiry or newer empty list invalidates the cached routes it supersedes. A local cap limits concurrent work. Excess valid entries remain pending or explicitly omitted from coverage.
3. Distinguish **unknown list**, **known list with zero destinations for this operation**, and **named destinations currently unreachable**. Only the first permits ordinary discovery to choose an unannounced default for public reads. For the latter two, an allowed cached public copy may answer a read. Keep the missing preference coverage visible. For outbound delivery, record each refusal, timeout or policy exclusion. A ring peer’s receipt cannot satisfy delivery to a named relay.
4. Treat kind-3 hints, `e`/`p`/`a` relay hints, NIP-19 pointers and prior successful fetches as evidence about a possible copy. NIP-11 `self` identifies a relay key when available. NIP-66 `30166` observations and `10166` monitor announcements can inform reachability. Only the author’s signed list sets that author’s preferences. Re-check its winning ID before outbound dispatch or retry. Cancel obsolete queued work and update subscriptions on a list change. [NIP-02][02] · [NIP-19][19] · [NIP-11][11] · [NIP-66][66]

**Example.** Alice names `wss://a.example` for writes. Bob names `wss://b.example` for reads. Alice publishes a public note tagging Bob. An authorized delivery service targets A and B. A reader seeking Alice’s post looks at A. Bob’s mentions query looks at B. The ring may suggest C, and an independent D may already hold the note. If B is offline, a copy at C helps a permitted public read. Delivery to Bob’s named inbox remains pending. When Alice replaces A with E, new author-directed work targets E after the gateway learns the signed update. D may continue serving its eligible public copy.

## 3. Keys, preferred peers and replicas

A federation chooses a shared 32-byte `database_id` and a fixed author-shard prefix width `B`. A peer generates its own x-only secp256k1 identity. One admitted storage node contributes one token in v1. Directory-capable storage peers form the placement ring. A gateway or cache may participate without a token. An outside relay named in `10002` can be contacted without joining anything.

| Value | Encoding and calculation |
|---|---|
| Node token | `SHA256(ASCII("nip666:node:v1") \|\| database_id[32] \|\| node_pubkey[32])`. Concatenate raw bytes. |
| Author and event keys | Use the raw 32-byte public key for an author and the raw 32-byte ID for an event. They address different namespaces. Decode hex before routing. |
| Tag key | `SHA256(ASCII("nip666:tag:v1") \|\| UTF8(name) \|\| 0x00 \|\| UTF8(value))`. This branch primitive reserves a key space. Only author-shard discovery is specified for v1. |
| Shard | `0 ≤ B ≤ 24`. Let `S` be the top `B` bits of the author key. Its inclusive interval is `[S × 2^(256−B), (S+1) × 2^(256−B)−1]`. `B=0, S=0` covers the whole space. |
| Preferred storage and directory peers | Compare coordinates as unsigned 256-bit big-endian values. Begin at the **successor of the shard’s inclusive last key**, wrapping to the smallest token. Walk clockwise for `R` distinct eligible physical peers, counting the first. Each peer chooses which copies to retain. |

A point lookup uses the first token `≥ key`. A shard lookup uses the same operation on `last(B,S)`. For example, let token prefixes be `52 00…00` and `90 00…00`. An author at `51 00…00` has point successor `52`. With `B=4` the author belongs to shard `5`, which ends at `5f ff…ff` and has preferred peer `90`. **Reads and background placement MUST agree on `90` for that shard.** The branch already exposes both primitives. [Ring implementation][ring] · [Ring vectors][ringtest]

Reject duplicate tokens. An empty ring yields no candidate. A singleton yields one distinct peer. Start a pilot with `B=8` and `R=3` as proposed settings. Prefer distinct configured failure domains within the clockwise walk and record any shortfall. Use the deterministic rule “take the first peer in each unseen domain, then fill from the skipped peers in original order.” Unknown domains share one bucket. Use configured physical host identities to avoid counting two keys on the same host twice. Domain labels come from local admission policy. A timeout triggers another attempt or a partial result. Conflicting views can legitimately produce different candidate sets. A view change alone never triggers deletion. Virtual shards are ranges in a local index. A small storage node can pack many ranges into one SQLite file. A larger implementation may spread them across files, and a gateway can host zero persistent shards.

## 4. Peer discovery and wire profile

**Bootstrap.** Configure the database ID, shard width, admitted public keys and at least one `(node key, peer WSS URL)` seed for a joining node. A founding node can start alone. Start with a sorted table of signed node advertisements from configured seeds. Resolve successors locally and contact them directly. Cost is `O(log N)` local comparisons per lookup and `O(N)` membership state. Measure that cost before adding Chord fingers, neighbor stabilization or Coral locality tiers. The DSHT property used now is that multiple short-lived provider records can coexist, including claims from off-ring holders. [Chord][chord] · [Coral][coral]

**Two records suffice for the pilot.** Use the earlier proposal’s provisional addressable `kind 36666` only on explicitly enabled peer endpoints. Its number is a pilot convention pending allocation review. Standard Nostr `EVENT`, `REQ`, `EOSE`, `CLOSE` and `OK` carry the records. The receiving service authenticates the connecting node with NIP-42, checks federation admission and verifies each original record signature, including relayed records. Verify TLS against the signed or configured endpoint. NIP-42 authenticates the dialing node to the accepting relay. A valid relay certificate and a node-signed endpoint advertisement bind the reverse direction under the pilot trust model. An operator may pin a seed out of band. Keep peer records outside public feeds, search, counts, replication inputs and author-relay projections. [NIP-01][01] · [NIP-42][42] · [Project control-event proposal][control]

| Record | Exactly one signed `d` tag | Required decoded JSON `content` for an active record |
|---|---|---|
| Node | `ng1/<db>/node` | `{"v":1,"type":"node","state":"active","peer":"wss://node.example/peer","relay":"wss://node.example","roles":["directory","storage"],"caps":["req"]}`. `peer` serves control records, `relay` serves ordinary public event queries. Known roles are `directory`, `storage`, `cache` and `gateway`. Only keys admitted for both directory and storage contribute tokens. |
| Provider | `ng1/<db>/author/<B>/<S>` | `{"v":1,"type":"provider","state":"active","scope":"public-v1"}`. The signer claims it can serve some eligible events in that shard from the `relay` in its active node record. A signer retaining only shareable suppression evidence can also advertise that range. Active provider records require an admitted storage or cache role. An optional `manifest` and `evidence` pair enables the snapshot protocol in section 7. |

`<db>` is 64 lowercase hex characters. `<B>` and `<S>` are decimal integers with no leading zeros other than `0`. Require the configured `B` and `0 ≤ S < 2^B`. The public key in the Nostr envelope is the issuer. Multiple signers with the same `d` represent multiple candidates. Field order in the *decoded content* has no meaning. Verify the event against its original content string. Reject ambiguous duplicate fields, unknown major versions, wrong database or range and invalid signatures. Ignore unrecognized optional fields or capabilities. A withdrawal uses the same address with `state:"withdrawn"`, `v` and `type`, and `scope` for a provider. Endpoints and hashes are unnecessary on a withdrawal.

Require one NIP-40 `expiration` tag carrying Unix seconds. For this pilot accept a lifetime of 1–3,600 seconds after `created_at` and at most 60 seconds of future clock skew. Use a validated, unexpired record and renew by half its lifetime. At a given `(kind, signer, d)` keep the NIP-01 winner, including a withdrawal. Retain the winning timestamp and ID at least until every superseded record could have expired (`winner.created_at + 3,600 + 60`). Removing an expired record from the live view must preserve that replay protection. A peer that missed a withdrawal may use an older signed claim until its expiry, so a lookup always verifies availability at the serving endpoint. On restart recover the watermark before processing cached advertisements. [NIP-01][01] · [NIP-40][40]

**Lookup and publication**

1. Exchange current node records with seeds using `REQ` on the node `d`, bounded batches of admitted authors, and a live subscription. Re-query on reconnect or refresh. Recompute tokens and sort eligible peers. A signed role still requires local admission and a usable endpoint. Deduplicate endpoints before dialing and page or batch admitted signers so a relay history limit cannot silently truncate the membership view.
2. A holder with local public data or shareable suppression evidence signs its own provider record. Send it to the shard’s directory candidates. If unavailable, use a bounded clockwise overflow or configured seed and retry the normal destinations later. On joins and view changes, republish live records to the new set while old records expire. Caches can retain verified records up to the signed expiry. Lookups start at the same candidates and may consult overflow/seed caches. An empty answer means “no provider discovered in this attempt.”
3. Ask with `{"kinds":[36666],"#d":["ng1/<db>/author/<B>/<S>"]}` after substituting the actual address. Merge records per signer. Resolve each against a current node advertisement for the same database, then request the original events over the advertised relay endpoint with standard filters. Progress across candidates on failure, under a shared deadline and fan-out cap. The public read planner always applies section 2.
4. Distinguish `OK` for storing a **control record**, `OK` for an **event** at a specific relay, and a verified **snapshot** from a named source. Each attests only to its own operation. Stale links, refused connections and negative lookups expire. Limit request rate, records per signer, concurrent dials and retries. Validate the actual connected address as well as the advertised URL. Reuse the existing verified TLS and private-address policy for learned endpoints. [Hinted-relay tests][hinttest]

**Signed interoperability fixture.** At test time `1796040000`, with the signer admitted and the database configured as shown, this record indexes an active provider for `B=8, S=90`. At `1796041800` it expires. The signature covers the exact `content` string below.

```json
{
  "id": "3e452135e1be594bfe0688a11bed1418d383e4b1ad842a25acb98ae513aecb4b",
  "pubkey": "f9308a019258c31049344f85f89d5229b531c845836f99b08601f113bce036f9",
  "created_at": 1796040000,
  "kind": 36666,
  "tags": [
    ["d", "ng1/1111111111111111111111111111111111111111111111111111111111111111/author/8/90"],
    ["expiration", "1796041800"]
  ],
  "content": "{\"v\":1,\"type\":\"provider\",\"state\":\"active\",\"scope\":\"public-v1\"}",
  "sig": "c5c6294df2db020b3461774ebddb5ce1b0b5f011e3507369b30181cab94e88fc933a122ba74c55bfd417b66e9c537b489385f50a463fa106ffab849ca462aa1d"
}
```

## 5. Client queries and acceptance

A gateway first applies the original client filter and its authorization context to local storage. Attach acquisition only to a miss or a requested refresh. Put the operation, exact filters, permitted destinations, preference-event IDs, access scope and deadline on each job. Two subscriptions can share an upstream request when those constraints match. Apply each client’s original predicates again before delivery. [Storage API][storage] · [Existing acquisition metadata][acqmeta]

| Query shape | Planning rule |
|---|---|
| Exact event ID | Check local storage, caller-supplied event hints and known sources. If the author is independently known, include that author’s write relays and eligible shard providers. An ID by itself cannot identify the author shard. |
| One or many authors | Resolve outboxes per author, group authors by eligible destination, and issue bounded batches. One downstream request can touch many shards. Reuse the same upstream work across compatible readers. |
| Mentions, threads and tags | Use the tagged recipient’s read relays for `#p`. For `#e` or `#t`, use local indexes and bounded relevant sources. Knowing where the root event lives gives one lead for replies. |
| Latest, ranking and search | Use the local time, tag, engagement and search indexes, or a caller-permitted service with declared coverage. A ranking result identifies its policy and time window. Add a global event-ID directory or tag/time index only if traces show which lookups it would save. |

**History and live events.** Register live interests before scanning history. Initially use the branch’s cache-first behavior: return the local snapshot, omit NIP-67 `finish` when remote acquisition is pending, and deliver events arriving later through the open subscription. A gateway that later promises *merged history* MUST wait for each planned leg’s `EOSE`, terminal failure or deadline. Merge by `created_at` descending and event ID ascending, deduplicate overlapping copies by ID, apply per-filter limits, and take the union across filters. Fetch another page when duplicates or access checks exhaust the first page. A timestamp alone cannot page past equal-time ties reliably. Where a source cannot page a tie completely within budget, mark the attempt partial. [NIP-01][01] · [NIP-67][67] · [Local merge][read]

For merged history, send a bounded `NOTICE` naming the subscription and partial outcome on a failed required leg, then one `EOSE` and the buffered qualifying live events. Across providers, retain the winning replaceable/addressable event and apply authorized deletions before filling each history limit. Omit `finish` in that case. `limit:0` requests live events only. Release downstream interests on `CLOSE`, replacement of the connection-local subscription ID or disconnect. Generation-tag callbacks so a late result cannot enter a replacement subscription. Resume with overlap and ID deduplication. If a bounded live buffer overflows, close the affected subscription with a retryable reason. A local SQLite watermark applies only to its originating database.

**Counts.** A local `COUNT` reports its advertised local scope. An exact federated event count requires the union of eligible IDs over the declared sources. Scalar counts from overlapping replicas cannot be added. If a requested scope is unavailable, return NIP-45 `CLOSED` or a specifically agreed narrower result. Reserve `approximate:true` for a real estimate with a defined population. A source timeout does not turn an exact local count into that estimate. [NIP-45][45]

**Writes.** Validate event ID, signature, expiry, authentication and admission once through the existing worker/writer and NIP plugins. Any willing relay may accept. For a stored-event service promising local durability, acknowledge after the local durable commit, or after verifying an already committed copy under that promise. Preserve the author, original signature and event ID when fetching or transferring an event. Preserve the branch’s ephemeral event behavior. A local power-loss durability promise requires `db_sync=full` or a backend with an equivalent guarantee. Report `normal` at its weaker durability level. Pilot `R` is a background retention target. An ordinary external `OK`, duplicate hint, directory write, or cached provider claim cannot prove `R` durable copies. A storage-free gateway can serve reads. It MUST decline a durable write unless it can obtain an authenticated commit acknowledgement from an agreed durable backend for that event. Count distinct durable backends only for an explicitly offered replication commitment. [Writer][writer] · [Durability tests][durability]

## 6. What can enter public replication

`public-v1` is the proposed pilot sharing scope. Enable it explicitly per participating relay. Start with public metadata, notes, follow lists, reposts, reactions, relay lists and long-form posts (kinds `0, 1, 3, 6, 7, 16, 10002, 30023`), plus authorized shareable suppression evidence described below. Additional event classes require a named profile revision. A client or gateway can still fetch other kinds normally under the destination’s Nostr rules.

A payload qualifies only if the source permits anonymous delivery **and** public redistribution, and the receiver’s admission policy accepts it. Exclude expired, ephemeral, protected, private or group-scoped events, wrapped messages, access-dependent results, control records and relay-local moderation data. Check reposts for embedded protected content. Apply the same eligibility decision to outgoing event bytes, IDs, counts, Negentropy inputs, evidence and snapshot pieces. Treat unresolved visibility as ineligible. Learned endpoints receive public data only within the operator’s sharing policy. NIP-65 names normal relay destinations. Operator sharing policy decides whether an eligible public copy participates in this overlay. [NIP-17][17] · [NIP-29][29] · [NIP-40][40] · [NIP-70][70]

Keep four facts independently: the signed event, which relay supplied it, the permitted peer scope, and what a particular acquisition or repair actually covered. Reuse `relay_source`, `event_source` and `author_relay`. Retain the winning preference event even when it produces no usable projection rows. Add only the peer record watermark and per-source peer repair checkpoint the first deployment needs. Scope checkpoints by database, peer, policy and shard. The writer owns durable changes. Network work runs off the writer and gateway event loops. [Acquisition schema][acqmeta] · [Projection code][project]

## 7. Snapshot transfer, repair and churn

**Initial deployment.** Directory lookup and ordinary `REQ` work without network segment transfer. For a known public author set, two participating peers may each initiate a normal NIP-77 reconciliation over exact NIP-01 filters, then use `REQ` to fetch missing events. Apply public visibility before emitting the first sketch. Standard NIP-77 compares selected IDs. It has no standard arbitrary author-interval selector and transfers neither event payloads nor deletion history. Never send a made-up prefix filter to an ordinary relay. [NIP-77][77]

**Keeping copies current.** In snapshot-enabled mode, flag a shard for replication in the transaction that commits an eligible change, or recover the work through a bounded durable rescan. This includes deletions and expiry. Coalesce updates per shard. Publish the changed offer to its preferred peers. Each willing peer that receives the record pulls the new offer and records its verified checkpoint. A new note therefore reaches a running replica even when nobody is reading that author. Compare payload and evidence digests before scheduling further copies. Renewals with identical data require no transfer. An unavailable peer stays in the retry queue with backoff.

**Optional snapshot capability (`segment-v1`).** Once scoped export is implemented, preserve the branch’s v1 author-segment format: one SQLite read snapshot, an inclusive prefix range, canonical row order `(pubkey ASC, kind ASC, created_at DESC, id ASC)`, and newline-delimited events in SHA-256-named pieces of at most 1 MiB. `id_digest` hashes the ordered concatenation of raw 32-byte event IDs. `q0` is the source’s snapshot `MAX(event.seq)`. Different sources with the same event set can have different `q0` values and manifest hashes. Compare event sets by the ordered ID digest within the same scope. [Segment format][format] · [Exporter][segment]

| Transfer step | Proposed contract |
|---|---|
| Offer | An active node with `segment-v1` adds `"segment-v1"` to `caps`. Its signed provider record binds two lowercase SHA-256 digests, `manifest` and `evidence`, to `(database_id, public-v1, B, S)`. Produce both from the same source snapshot. The first manifest selects eligible payloads. The second uses the **same segment format** for eligible signed suppression evidence. Empty evidence uses a valid zero-event segment. |
| Fetch | Derive the HTTPS origin from the signed `peer` WSS URL. Use `GET /.well-known/nostrogotho-dsht/v1/<db>/manifest/<digest>` and `GET /.well-known/nostrogotho-dsht/v1/<db>/piece/<digest>`. Authenticate each request with NIP-98 `kind 27235`, exact absolute URL, `GET`, signature and a 60-second time window. Serve only active, authorized manifest objects and their referenced pieces. Recheck eligibility when policy, deletion or expiry invalidates an offer. Refuse redirects. Use `401/403` for credential/access failures, `404/410` for unavailable objects and `429` for rate limits. [NIP-98][98] |
| Verify | Stage under local byte, item, manifest and concurrency caps. Verify the expected signed manifest hashes, both declared ranges and `q0`, integer fields, SHA-256 of each piece, event counts, ID digests, original IDs/signatures, canonical row order and uniqueness within each segment. Duplicate IDs across the two segments are harmless. Verify scope on every event. Reject an inconsistent or incompletely verified package. Stream hashes and bound disk use during transfer. |
| Apply | Apply authorized suppression evidence first, then ingest surviving payloads through the normal writer and let local indexes rebuild. Persist the source/manifest checkpoint only after the work is durably accounted for. Crash or refusal leaves an incomplete job. Retrying a hash-addressed piece or event is idempotent. Count a peer as synchronized to this particular offer only after all eligible rows and evidence have been accounted for. |
| Catch up | Re-read the current signed offer after installation. If it changed, fetch only missing pieces from the new offer and repeat within budget. Also reconcile known public authors with overlapping windows to pick up late publications. Snapshot refresh covers newly encountered authors. A future range/delta stream needs explicit negotiation and a durable source-scoped change cursor covering inserts **and** removals. `q0`, a timestamp and the social-projection outbox are each insufficient as that cursor. |

**Suppression survives repair.** A payload absent from a remote snapshot might be deleted, withheld, evicted or simply unknown. Only evidence with the required authority changes local suppression. Persist verified kind-5 requests for known public targets, including ID tombstones and authorized address cutoffs. Apply NIP-01 winner ordering to replaceable and addressable events, including `d` when applicable. For suppressions that rely on a winner, retain its permitted signed evidence and local high-water mark even after payload eviction. Re-evaluate NIP-40 expiry at delivery. Share a public signed `kind 62` across peers only when it names `ALL_RELAYS`. Apply a relay-specific request at its named service. Preserve private deletion evidence within its original access scope, including recipient-authorized gift-wrap deletion. [NIP-01][01] · [NIP-09][09] · [NIP-40][40] · [NIP-62][62]

An evidence segment contains the original authorized, shareable kind-5 requests, globally addressed kind-62 requests and any public signed replacement winners needed for this shard. When a deletion arrives before its target, retain its signer-scoped local tombstone. Establish that the target and request may be shared before including either in a public package. Keep sufficient evidence to validate signer, target/address, kind and time bounds. Keep private targets and identifiers out of public evidence. If required evidence has been pruned or cannot be shared under the profile, downgrade coverage, omit the snapshot offer for that scope and keep serving permitted point reads. Receiving a signed list of IDs from a storage node gives it no power to delete another author’s posts. The branch’s offline reconstruction test covers one ordinary deletion and a replacement. [Deletion implementation][delete] · [Segment tests][segtest]

**Join, partition, leave.** A joining node announces its endpoint, computes its preferred shards, contacts their prior holders and any other advertised providers, and pulls in the background. The old and new peers can both ingest throughout. A warming node may advertise partial public availability as soon as it has eligible data. A verified snapshot describes only its source and cut in time. During a partition, each side keeps serving and applying local policy. After reconnection, exchange advertisements and repair compatible scopes in both directions. A draining node withdraws its provider records. A crash lets them expire. Keep previously acknowledged durable data according to the original retention commitment. Disk-pressure eviction starts with expendable caches. Retiring durable copies requires explicit retention policy and verified surviving coverage under the promised durability model.

## 8. Patch sequence and acceptance gates

| Order | Smallest change | Demonstration required to advance |
|---|---|---|
| 1. Correct routing before adding peers | Add an operation-aware resolver over the existing preference store and acquisition queues. Fix unknown-marker promotion, detect empty/truncated winners and narrow `take_fetch` dispatch. | Alice’s write-only relay, Bob’s read-only relay and an unrelated live upstream record different requests. A replacement, removal, equal-time tie or blocked URL changes only the eligible destinations. A cached copy never satisfies a named delivery receipt. |
| 2. Discover providers and serve ordinary reads | Add default-off peer configuration, signed node/provider records, admission, scoped lookup and NIP-42 on peer sessions. Reuse `ring.c` and the Nostr client path. | Three configured peers plus a plain external Nostr relay. A gateway reads a public note via the author’s external outbox and retrieves a permitted copy when that source is offline. Two signers can advertise the same shard. Test wrap, empty/singleton rings, replayed withdrawals, expiry, wrong database, timeouts and conflicting views. |
| 3. Transfer and repair scoped snapshots | Add a public export predicate, evidence retention/export, authenticated piece retrieval, durable progress and retry. Keep the local backup CLI usable. | Reject tampered pieces and wrong scopes. A crash between pieces or after ingestion resumes safely. A concurrent new publication appears in catch-up. Deleted, superseded, expired or restricted content stays out of public reads, counts, sketches and exports after restart. Both peers accept the same public event during a partition and converge by ID after repair. |
| 4. Expand queries where measured | Add bounded multi-source history only for the workload that needs it. Track duplicate rates, history/live buffer size, provider availability, repair bytes, query fan-out, partial outcomes and p95 latency. | Compare the same client trace against local-only and NIP-65-only baselines at equal retention and visibility. Include a many-author feed, tied timestamps, overlapping replicas, `CLOSE`/replacement, stalled peers and ID-deduplicated counts. Show which new lookups succeed and their latency/byte cost. |

**Reproducible baseline.** On Linux, this review built the pinned revision with `cc -o nob nob.c && ./nob` and ran `tools/run_ctests.sh test_ring` and the Python suites listed below. All nine focused suites passed. These results cover the branch mechanisms in section 1. Cross-node gates in the table above remain implementation acceptance criteria.

| Focused suite | Passed checks | Focused suite | Passed checks |
|---|---:|---|---:|
| `test_ring.c` | 29 | `test_segment.py` | 16 |
| `test_acquire_hinted.py` | 16 | `test_acquire_repair.py` | 10 |
| `test_projections.py` | 20 | `test_nip77.py` | 35 |
| `test_handoff.py` | 5 | `test_durability.py` | 6 |
| `test_consistency.py` | 16 | **Total** | **153** |

Two independent key-derivation vectors are available immediately. With 32 bytes of `0x11` for the database and 32 bytes of `0x22` as the hash-input node key, the token is `ab6759c16fc9168d4c9b8e703ddd5a1aa81522c3336241d4b0bf976f162ecb7d`. The tag key for `("t","nostr")` is `a689fdf408287d9e1d61f356b3717ec9f95efd5b65188bff810e39465b649240`. The signed provider fixture in section 4 covers the wire encoding separately. [Branch vectors][ringtest]

**Open decisions before a wider deployment.** Set retention duration, replica failure domains and acceptable degraded coverage with the operators who will provide the copies. Measure the rate of public misses unresolved by NIP-65 before introducing any global event-ID index. Measure membership traffic before adding fingers or locality tiers. Recheck the control kind allocation and publish cross-implementation fixtures before advertising a public extension. The first pilot succeeds when a standard client finds a public event across cooperating stores, the author’s named destinations keep their meaning, and a peer can leave without forcing other relays to stop accepting writes.

[11]: https://github.com/nostr-protocol/nips/blob/bec0fc89e75645e77a06d145598246efca844457/11.md
[17]: https://github.com/nostr-protocol/nips/blob/bec0fc89e75645e77a06d145598246efca844457/17.md
[19]: https://github.com/nostr-protocol/nips/blob/bec0fc89e75645e77a06d145598246efca844457/19.md
[29]: https://github.com/nostr-protocol/nips/blob/bec0fc89e75645e77a06d145598246efca844457/29.md
[40]: https://github.com/nostr-protocol/nips/blob/bec0fc89e75645e77a06d145598246efca844457/40.md
[42]: https://github.com/nostr-protocol/nips/blob/bec0fc89e75645e77a06d145598246efca844457/42.md
[45]: https://github.com/nostr-protocol/nips/blob/bec0fc89e75645e77a06d145598246efca844457/45.md
[50]: https://github.com/nostr-protocol/nips/blob/bec0fc89e75645e77a06d145598246efca844457/50.md
[51]: https://github.com/nostr-protocol/nips/blob/bec0fc89e75645e77a06d145598246efca844457/51.md
[62]: https://github.com/nostr-protocol/nips/blob/bec0fc89e75645e77a06d145598246efca844457/62.md
[65]: https://github.com/nostr-protocol/nips/blob/bec0fc89e75645e77a06d145598246efca844457/65.md
[66]: https://github.com/nostr-protocol/nips/blob/bec0fc89e75645e77a06d145598246efca844457/66.md
[67]: https://github.com/nostr-protocol/nips/blob/bec0fc89e75645e77a06d145598246efca844457/67.md
[70]: https://github.com/nostr-protocol/nips/blob/bec0fc89e75645e77a06d145598246efca844457/70.md
[77]: https://github.com/nostr-protocol/nips/blob/bec0fc89e75645e77a06d145598246efca844457/77.md
[98]: https://github.com/nostr-protocol/nips/blob/bec0fc89e75645e77a06d145598246efca844457/98.md
[tree]: https://github.com/Named666/nostrogotho/tree/0a9300edb725e7b4b0ccaa6a9e23a230931e09b7
[old]: https://github.com/Named666/nostrogotho/blob/0a9300edb725e7b4b0ccaa6a9e23a230931e09b7/docs/ARCHITECTURE-1.md#L462-L545
[ring]: https://github.com/Named666/nostrogotho/blob/0a9300edb725e7b4b0ccaa6a9e23a230931e09b7/src/util/ring.c#L34-L110
[project]: https://github.com/Named666/nostrogotho/blob/0a9300edb725e7b4b0ccaa6a9e23a230931e09b7/src/storage/storage_project.c#L175-L198
[interest]: https://github.com/Named666/nostrogotho/blob/0a9300edb725e7b4b0ccaa6a9e23a230931e09b7/src/storage/storage_project.c#L340-L434
[fetch]: https://github.com/Named666/nostrogotho/blob/0a9300edb725e7b4b0ccaa6a9e23a230931e09b7/src/core/acquire.c#L226-L260
[ontext]: https://github.com/Named666/nostrogotho/blob/0a9300edb725e7b4b0ccaa6a9e23a230931e09b7/src/core/acquire.c#L870-L896
[writer]: https://github.com/Named666/nostrogotho/blob/0a9300edb725e7b4b0ccaa6a9e23a230931e09b7/src/core/ngb_writer.c#L150-L192
[core]: https://github.com/Named666/nostrogotho/blob/0a9300edb725e7b4b0ccaa6a9e23a230931e09b7/src/core/relay_core.c#L385-L414
[read]: https://github.com/Named666/nostrogotho/blob/0a9300edb725e7b4b0ccaa6a9e23a230931e09b7/src/storage/storage_read.c#L492-L595
[segment]: https://github.com/Named666/nostrogotho/blob/0a9300edb725e7b4b0ccaa6a9e23a230931e09b7/src/core/segment.c#L119-L209
[verify]: https://github.com/Named666/nostrogotho/blob/0a9300edb725e7b4b0ccaa6a9e23a230931e09b7/src/core/segment.c#L217-L301
[import]: https://github.com/Named666/nostrogotho/blob/0a9300edb725e7b4b0ccaa6a9e23a230931e09b7/src/core/segment.c#L382-L436
[neg]: https://github.com/Named666/nostrogotho/blob/0a9300edb725e7b4b0ccaa6a9e23a230931e09b7/src/nips/nip77.c#L1-L26
[repair]: https://github.com/Named666/nostrogotho/blob/0a9300edb725e7b4b0ccaa6a9e23a230931e09b7/src/core/acquire.c#L270-L354
[phase]: https://github.com/Named666/nostrogotho/blob/0a9300edb725e7b4b0ccaa6a9e23a230931e09b7/docs/ARCHITECTURE-1.md#L763-L792
[vfs]: https://github.com/Named666/nostrogotho/blob/0a9300edb725e7b4b0ccaa6a9e23a230931e09b7/src/storage/storage_vfs.h#L1-L29
[handoff]: https://github.com/Named666/nostrogotho/blob/0a9300edb725e7b4b0ccaa6a9e23a230931e09b7/tests/test_handoff.py
[ringtest]: https://github.com/Named666/nostrogotho/blob/0a9300edb725e7b4b0ccaa6a9e23a230931e09b7/tests/test_ring.c
[control]: https://github.com/Named666/nostrogotho/blob/0a9300edb725e7b4b0ccaa6a9e23a230931e09b7/docs/ARCHITECTURE-1.md#L405-L455
[hinttest]: https://github.com/Named666/nostrogotho/blob/0a9300edb725e7b4b0ccaa6a9e23a230931e09b7/tests/test_acquire_hinted.py
[storage]: https://github.com/Named666/nostrogotho/blob/0a9300edb725e7b4b0ccaa6a9e23a230931e09b7/src/storage/storage.h#L304-L365
[acqmeta]: https://github.com/Named666/nostrogotho/blob/0a9300edb725e7b4b0ccaa6a9e23a230931e09b7/src/storage/storage_acquire.c#L20-L97
[durability]: https://github.com/Named666/nostrogotho/blob/0a9300edb725e7b4b0ccaa6a9e23a230931e09b7/tests/test_durability.py
[format]: https://github.com/Named666/nostrogotho/blob/0a9300edb725e7b4b0ccaa6a9e23a230931e09b7/src/core/segment.h#L1-L46
[delete]: https://github.com/Named666/nostrogotho/blob/0a9300edb725e7b4b0ccaa6a9e23a230931e09b7/src/nips/nip09.c#L88-L175
[segtest]: https://github.com/Named666/nostrogotho/blob/0a9300edb725e7b4b0ccaa6a9e23a230931e09b7/tests/test_segment.py
[01]: https://github.com/nostr-protocol/nips/blob/bec0fc89e75645e77a06d145598246efca844457/01.md
[02]: https://github.com/nostr-protocol/nips/blob/bec0fc89e75645e77a06d145598246efca844457/02.md
[09]: https://github.com/nostr-protocol/nips/blob/bec0fc89e75645e77a06d145598246efca844457/09.md
[chord]: https://doi.org/10.1145/964723.383071
[coral]: https://www.usenix.org/conference/nsdi-04/democratizing-content-publication-coral
[upplan]: https://github.com/Named666/nostrogotho/blob/0a9300edb725e7b4b0ccaa6a9e23a230931e09b7/docs/IMPLEMENTATION-SPEC.md#L283-L287
