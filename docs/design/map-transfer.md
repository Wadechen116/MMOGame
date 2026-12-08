# Multi-map transfer and reconnect — implementation and admission design

Status: updated on 2026-12-08. Shared player IDs C2S30..34 / S2C1036..1039, Core portal admission, v12 ticket DAL, Gateway frontend TLS/multi-region selection and Qt automatic Claim/Finalize are implemented. The real PostgreSQL two-Map + TLS Gateway + Windows Qt case passed in 10.78s, with 273 source SHA256 values unchanged before/after. This is a single-host, offscreen tested case, not WAN/HA or a full server regression. Detailed evidence and the earlier scoped stages are below.

## Existing constraints

- Fixed mode keeps its operator default region. Optional TLS-preface mode uses `Lookup(region,now)` and a bounded per-region cache; each bridge's `Current()` validates its own `attempted.region`. One player's selection cannot change another player's authority.
- `--frontend-cert` / `--frontend-key` make the existing Gateway `--port` TLS-only (TLS 1.2+), with upstream mTLS/RouteOpen required. Omitting frontend flags retains the legacy plaintext player hop. Bearer handoff must require attested frontend TLS; a routing preface never authenticates an account, even when its destination is allowlisted.
- Qt clears the password after login. Reconnect therefore authenticates with the one-time handoff ticket, not a cached password. The secret stays in memory, is never written to settings/logs, and is cleared on claim/failure/completion. The trusted Gateway host/port/CA/verification name remain the same; only the allowlisted logical destination changes.
- The former transfer Io recovery compared durable map and coordinate bits. The DAL owner has since replaced that inference with exact `LookupAppliedOp` ID/fingerprint recovery: missing receipts with a full ring remain unknown because eviction is possible. Schema v12 additionally stores its own transfer receipt for ticket issuance; neither recovery path may infer success from the character's location.
- Normal `AcquireCharacterLease` can Keep some same-owner leases, but the Claude156 hardening excludes a live unfinalized Claimed lease inside its30-second recovery window: even the same node/boot gets LeaseHeld. Ticket redemption remains exclusive and cannot create a second actor.

## Credential-free route selection

The implemented `Shared/RoutePrefaceCodec.h` is shared by Gateway and Qt. Enable `--route-preface` only with frontend TLS and upstream mTLS, retaining fixed-region mode otherwise. Fields are little endian, with literal ASCII magic bytes:

| Direction | Fixed fields | Bytes |
| --- | --- | --- |
| C2G route request | magic `MMRG`[4], version:u16=1, reserved:u16=0, world:u64, map:u32, region:u64, reserved:u32=0 | 32 |
| G2C route result | magic `MMRR`[4], version:u16=1, status:u16, retryAfterMs:u32 | 12 |

No password, ticket, hostname or endpoint belongs in this preface. World/map/region are untrusted claims constrained by an operator allowlist, with world/region 1..INT64_MAX and map 1..65535. Registry route, endpoint policy and mTLS/RouteOpen must pass before Ok. Decode exactly 32 bytes and retain a coalesced player login. Gateway frontend TLS, selection and upstream admission share the original `--connect-timeout-ms` budget (default 1000 ms); a cache miss returns RetryLater with 1000 ms and closes, without waiting for a control RPC. Qt's original five-second network setup budget covers TCP/TLS/selection and does not reset after encryption; synchronous CA loading precedes it.

Selections count against existing client/connecting quotas (default maxConnecting 32). Cache/refresh has per-region single-flight/backoff, total pending 32 and bounded jobs/results 32. `--allow-region W:M:R` accepts at most 64 explicit entries; default region is added if absent. The resulting total must fit `--max-regions` (default 64; 1..1024), and inactive fences are never evicted. `stats.controlReady` reflects global registration/heartbeat for preface startup; `stats.ready` remains default-route availability for fixed startup. A missing default owner cannot terminate other healthy regions. The Registry client stays on one owner worker; player input cannot choose arbitrary upstream addresses.

Qt enables selection with all three `--gateway-world W --gateway-map M --gateway-region R`, together with `--tls --tls-ca FILE --tls-peer-name NAME`. The trusted host/port/CA/name profile survives reconnect; selected logical IDs are not certificate names or endpoints.

`Server/Data/portals_two_maps.txt` uses one region1 per Map, matching `RegionOf(mapId)`: logical destinations are `1:1:1` and `1:2:1`. Map remains part of the authority key. Portal101 moves map1's east gate to map2 at120,504; portal201 returns to map1 at880,504. There is no Map `--region-id` override in this sample.

## Reserved player protocol

These reviewed IDs are now in `Shared/Protocol.h`; `PortalRules.h`, request framing and the client stream recognize them. Reservation and syntax validation do not establish Core protocol-state or ticket authority.

| Reserved ID | Payload | Bytes |
| --- | --- | --- |
| C2S30 UsePortal | portalId:u32 | 4 |
| C2S31 ClaimTransfer | ticket[32], attemptId[16] | 48 |
| C2S32 PortalCapabilities | version:u16 | 2 |
| C2S33 FinalizeTransfer | transferId[16], attemptId[16] | 32 |
| C2S34 Respawn | empty body; no empty C++ struct is serialized | 0 |
| S2C1036 MapTransfer | version:u16, transferId[16], world:u64, map:u32, region:u64, ticket[32], remainingMs:u32 | 74 |
| S2C1037 WrongMapHint | world:u64, map:u32, region:u64 | 20 |
| S2C1038 TransferResult | status:u16, transferId[16], attemptId[16], sessionId:u32, retryAfterMs:u32 | 42 |
| S2C1039 PlayerRespawn | playerId:u32, x:f32, y:f32, hp:i32, maxHp:i32, mp:i32, maxMp:i32 | 28 |

`TransferStatus` values are Claimed=0, Complete=1, RetryLater=2, Invalid=3, Expired=4, Consumed=5, Refused=6. All results require a nonzero attempt ID; Claimed/Complete also require transfer ID and session ID with zero retry delay. RetryLater has no session ID and a delay of 1..60000 ms; permanent failures have neither session ID nor retry delay. Ticket/attempt/transfer IDs are binary arrays, never log text. MapTransfer remaining lifetime is 1..600000 ms. Respawn is accepted only in Core's authorized dead/in-game state; duplicate or premature requests are ignored per the agreed Core contract.

Core admits capabilities with explicit authenticated/session checks. WrongMapHint is only for an authenticated account that owns the selected character and has negotiated the feature. Claim/Finalize use explicit pre-world states. Qt automatically reconnects through the same Gateway, reuses one in-memory attempt on the same target socket, waits for Claimed, sends Finalize, then requires **Complete FIRST, followed by CharacterCreated/world packets** before enabling gameplay. Results use bounded status codes, not endpoint strings or raw backend errors. Duplicate same-socket Claim returns the same receipt/session; another socket cannot attach to that admission.

## Durable handoff requirements

1. **Source commit.** Generate a random128-bit transfer ID and32-byte ticket once before the first DB attempt. The current PersistenceService draws them in its worker and retains them through that request's bounded same-op retries. In the same fenced transaction as the full character save, destination change, exact operation record and source lease release, store a transfer row with account/character, source owner/epoch/op identity, complete fingerprint, logical destination, resulting data version, ticket hash, DB-clock expiry and state. Unknown results must not be treated as permission to enqueue a new issuance with fresh credentials or compensate the transfer.
2. **Exact recovery.** After losing the source lease, query the exact transfer ID/fingerprint receipt without performing another transfer. Map/position matching and the bounded character operation ring are not sufficient ticket receipts. Receipt/tombstone retention must cover the documented retry horizon, with bounded cleanup that never resurrects an old transfer.
3. **Target claim.** In one transaction, lock character, character lease and transfer row in the established order; check the ticket hash, account/character/destination, first-claim DB expiry, data version and target registration. Region authority must also be current at Core/ingress admission and again before world entry; the current DAL does not verify a region lease in this transaction. Bind the first redemption to a stable client attempt ID and acquire an exclusive lease. The v12 DAL can return `alreadyClaimed` for the same attempt while its original lease is still live. That is an idempotent SQL receipt, not permission for a second actor; the required Core binding is specified below.
4. **Finalize.** Before entering AOI or allowing gameplay, require Finalize from the claimed session and recheck the exact claim/fence transactionally. Successful normal lease acquisition invalidates outstanding Issued/Claimed credentials for that character, subject to the Claimed-lease exclusion below. Successful finalize sends Complete first, then CharacterCreated/world state and fresh Social/Motion negotiation.

Ticket binding uses the logical region, not a particular target boot. An unclaimed ticket may therefore be claimed by the current legitimate target, but a previously claimed ticket cannot automatically move to that target under the v12 contract below. The target's actual boot must independently hold current authority. A hash-only database cannot recover the raw ticket after a source crash before the client received it: normal account re-authentication is the safe recovery path.

## Current v12 expiry and recovery contract

These are the implemented DAL semantics including Claude156 hardening. See `GameStore.h`, both store implementations and the separate runtime evidence below; individual DAL rules alone do not prove a complete portal flow.

- **60 seconds applies to the first claim.** PersistenceService issues tickets with `kTransferTicketTtlMs = 60000`; the store API accepts an issuance TTL from1 through600000ms. An `Issued` ticket is rejected with `TicketExpired` when the DB clock reaches its original expiry. A retry does not extend that expiry.
- **A live claimed receipt has different rules.** For `Claimed`, the same attempt gets `alreadyClaimed` only if the exact original lease still exists, is unexpired and belongs to the same claiming node/boot/epoch. This branch returns before the first-claim expiry check and neither obtains another lease nor extends the existing lease. Another attempt, a released/expired lease or a different owner/boot returns `TicketConsumed`; there is no transition back to `Issued` or automatic reclaim.
- **Finalize has no ticket-expiry or30-second hard deadline in the DAL.** It requires the matching attempt, exact claimed fence and a still-valid character lease; an already finalized call under that same attempt/fence is idempotent. The60-second issuance TTL must not be presented as a deadline automatically enforced on every later admission operation.
- **30 seconds is a normal-login recovery rule.** `kTransferFinalizeWindowMs = 30000` allows normal Acquire to take over a still-live unfinalized claim once its DB claim age reaches the window. Before that window, both a different owner and the same node/boot receive LeaseHeld; same-owner Keep must not reuse the claim's epoch. After the window, takeover obtains a higher epoch and invalidates the old ticket transactionally. This is not a Finalize hard deadline or mandatory wait after an already expired/released lease. Every successful normal Acquire invalidates outstanding Issued/Claimed tickets.
- **Lost admission recovers through normal authentication.** A broken target claim stream, failed/unknown actual Finalize I/O, target crash or replaced claim lease conservatively returns Qt to sign-in at the committed destination. It does not replay a claim on a new socket, retry issuance on the source, restore source location or interpret TicketConsumed as admission. Safe bounded RetryLater handling on the same live attempt/socket and credential-free Gateway RetryLater during connection setup do not authorize replay after those failures.

Future automatic reclaim would require an explicit DAL contract that checks an unfinalized, unexpired ticket and the same attempt, verifies the old claim lease is no longer usable, atomically acquires a higher epoch and records the new claim owner. Old fences must then fail Finalize. This is a future feature, not an alternative interpretation of v12's `alreadyClaimed` result.

## Implemented Core single-flight admission

Core owns the socket admission binding in addition to the DAL's write fence. Claude156 delivered the live-claim account/character reservation and epoch-fenced orphan release; the real process case verifies the successful path and wire replay isolation, while fault cases have separate component/unit scope.

1. Before posting claim work, Core reserves a bounded slot keyed by ticket hash and bound to one attempt, exact NetworkSession and non-reused session generation. After a successful claim identifies account/character, a live held claim reserves both identities against normal login/select on this node until the slot ends; per-session busy state alone is insufficient.
2. A duplicate on the same owning session may wait for the in-flight result or receive its cached receipt. It must not post another claim RPC or create another actor. Another socket gets Refused while the original admission is live, per the agreed Core wire mapping. A bare `alreadyClaimed` reply without a matching live local slot is not sufficient to import the lease into a new session; use the normal-authentication fallback in the first phase.
3. Revalidate slot, session generation, transport assurance, registration/world authority and local lease cutoff when an asynchronous reply is consumed and before world entry. A successful Finalize may trigger AOI entry / CharacterCreated only once; idempotent SQL Finalize does not permit repeated EnterWorld.
4. An orphaned successful claim has one owner-controlled `PostReleaseFenced` using the exact claimed character/epoch. It cannot release a replacement lease at a newer epoch. If bounded posting fails, the lease expires by TTL; no unfenced release or compensation is invented. Refusing a duplicate alreadyClaimed receipt must not release the primary live admission's fence.
5. Normal login/select is excluded while Core holds the live claim reservation. DAL's same-owner Claimed exclusion and higher-epoch stale takeover protect the interval around cleanup; late PostReleaseFenced cannot release the takeover's epoch. Once the original claim lease is gone, v12 returns TicketConsumed, so recovery uses normal authentication rather than a new socket attached to the old claim.

Core may impose its own bounded pre-world deadline and stop/release an unfinalized admission when it elapses. Such a deadline must start at the original attempt and must not reset on RPC replay; it cannot be inferred from the DAL's30-second normal-login override rule.

## Failure states

| Failure | Required behavior |
| --- | --- |
| Before source commit | Character, ticket and lease changes all roll back |
| Unknown source commit | Freeze source actor; consult exact transfer receipt; no new operation or compensation |
| Target unavailable before claim | Character remains durably on destination; bounded credential-free Gateway RetryLater may reconnect with the same in-memory ticket/attempt; otherwise re-authenticate |
| Source crashes before delivering ticket | Re-authenticate and use durable destination hint; do not reconstruct secret from position |
| Target claim response lost | Only the same live Core-owned admission may replay its result; another socket cannot use `alreadyClaimed` to create a second actor |
| Claim stream breaks or actual Finalize I/O is failed/unknown | Conservative normal re-authentication at the committed destination; no automatic claim replay on another socket |
| Target crashes or is replaced before claim | An unclaimed, unexpired Issued ticket can be claimed by the current authority |
| Target crashes or its lease changes after claim | Current v12 returns TicketConsumed; use normal re-authentication at the durable destination after legitimate release/expiry/revocation or the normal stale-unfinalized recovery rule. Automatic re-claim of a Claimed ticket is not implemented |
| Different attempt replays claimed ticket | Refuse |
| Disconnect after finalize | Ticket is no longer a general login credential; normal re-authentication applies |
| Issued ticket expires before first claim | Reject with TicketExpired; destination state remains committed, normal re-authentication is the fallback |
| Issuance expiry passes after claim | The existing claim/fence rules apply; v12 does not treat issuance expiry as a Finalize hard deadline |

Qt implements connecting/claiming/finalizing/await-world phases with one absolute transfer budget. It freezes old input/presentation and clears old entities, prediction, map and source counters while preserving same-character chat history/dedup. The trusted Gateway profile/CA/verification name cannot be overwritten by a source packet. Complete alone does not enable gameplay; the following correlated CharacterCreated enters the target world and restarts Social/Motion negotiation. Secret/frame copies owned by these client layers are erased; this does not claim control over TLS/OS buffer lifetimes.

The current two-Map path is implemented and verified below. It does not establish cross-PC deployment, database HA, every portal/failure configuration or a full server regression.

## Frontend TLS assurance at the Map boundary

RouteOpen v2 and the immutable session property are implemented. The appended request fields default to `version = RouteOpenVersion` (v1) and `frontendTls = false`, preserving existing aggregate callsites and v1 bytes. V2 carries the assurance flag in request byte 8 and reply byte 10; version and flag participate in exact reply correlation. Unknown versions/flag bits and a true flag on v1 are rejected.

`frontendTls = true` means the authenticated Gateway completed TLS 1.2+ on this exact routed player connection. Gateway-to-Map mTLS authenticates the Gateway node; it does not independently prove player-facing TLS. The attestation is neither client-certificate/account authentication nor permission to enter the world. Gateway sets v2/true only after its configured frontend TLS handshake; plaintext frontend retains v1/false.

`mmo::net::IngressSecurity` has `Unknown`, `Plaintext` and `FrontendTlsAttested` values. Asio SessionData starts Unknown; Admit writes it once before publishing the session. Raw, v1 and v2-false admission become Plaintext; only successfully verified mTLS/RouteOpen v2-true admission becomes FrontendTlsAttested. `GetIngressSecurity() const` exposes no public setter; account authentication, player packets, authority changes and disconnect do not mutate it. The legacy adapter always returns Plaintext. Core ticket handlers explicitly require FrontendTlsAttested; upstream mTLS or account authentication alone does not satisfy it.

The Gateway derives this property from its own completed TLS stream, not from the route preface or player bytes. Frontend certificate/key configuration remains separate from internal node certificates. Qt now passes the 32-case TLS/preface suite: readiness/login/heartbeat follow `QSslSocket::encrypted()` and, when configured, a valid route Ok; setup has one original five-second network budget and output bounds include pending plaintext plus encrypted output. Synchronous CA-file loading precedes the network budget. There is no certificate-error bypass or plaintext downgrade.

The Windows packaging implementation now includes the matching Schannel plugin. Deployment and clean-PATH runtime verification must still be assessed separately from codec/Network tests; SDK/plugin availability is not runtime evidence. Schannel uses Windows system trust as well as the supplied CA material, so that CA file is not an exclusive certificate pin.

The earlier RouteOpen/Network stage passed Windows **4/4 in 10.69s**, Linux ingress **255 checks in 1.56s** and transport in 0.50s; codec had **23,770 strict ASan/UBSan checks PASS**. Those remain historical scoped results. The subsequent formal frontend/multi-region/Shared integration passed Windows selected **9/9 in 35.63s**, Linux selected **8/8 in 20.42s**, and Windows Qt **4/4 in 34.83s**. TLS/preface JUnit records **32 cases, zero failures/errors/skips, 14.217s**; 51 owned source SHA256 values matched before/after. Evidence is in `build-reports/gateway-parallel-{windows,linux}-*.log`, `gateway-qt-windows-*.log` and `gateway-qt-tls-results.xml`. Neither stage is a complete two-Map portal E2E or PG frontend process validation. See `../VERIFICATION.md` for the separate schema-v12 full-suite baseline.

## Verified two-Map PostgreSQL/Gateway/Qt case

The later real `pg_portal_qt_process` passed in **10.78s** with **273 source SHA256 values unchanged before/after**. The fixture owns its schema, CA, dynamic ports and child processes: Registry1, Gateway3, source Map node2/map1/region1 and target node4/map2/region1. It does not start/stop PostgreSQL itself. Windows Qt runs offscreen through the same TLS Gateway, automatically claims/finalizes after the source portal, then receives fresh target Motion snapshots/acknowledgements and heartbeat/chat before normal logout. A Map2 screenshot artifact is retained.

The same real case checks source ticket delivery/lease release, one same-socket claim receipt replay, another socket's Refused response with no actor, Complete before unique CharacterCreated, a finalized PG row and matching target node/boot/epoch, replayed Finalize without another actor, authorized WrongMap421/hint and no destination hint for another account. Qt is released only after the controller verifies the finalized target fence; passwords stay in a private inherited environment and tickets stay in memory, without raw payload/connection/child-log output.

`data_version` is the external-grant/stale-snapshot version, not a save/transfer counter. Ordinary save, transfer, Claim and Finalize need not increment it. The corrected oracle checks `character.data_version >= seedVersion`, `ticket.result_data_version >= seedVersion` and `character.data_version >= ticket.result_data_version`, alongside unchanged state/map/node/boot/lease/epoch/timestamp predicates. The original strict `> seedVersion` assumption was unsupported. The first two failed harness runs are retained as diagnostic history, not evidence of Core handoff failure; the successful run uses the corrected contract and bounded owned heartbeat while waiting.

Evidence: `build-reports/portal-process-windows-tests.log`, `portal-process-windows-details.log`, `portal-process-source-{before,after}.json`, `portal-final-qt-{tls,portal,portal-ui,client}-results.xml` and `qt-portal-two-maps.png`. Prior failures remain in `portal-process-{first,second}-failure.log`. This single-host/offscreen/current-case result does not prove WAN behavior, PG HA, every crash/interleaving path or a full server regression; component fault tests retain their separate scope.
