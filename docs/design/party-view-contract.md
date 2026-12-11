# Party view v1 — accepted foundation contract

Status: R4 freeze candidate accepted by owner review. Canonical body codecs and
connection-local presentation state are implemented in Shared/PartyViewRules.h
and ClientCore/PartyViewState.h. No production opcode, release-2 profile, DAL
read, worker publisher or Qt widget is wired. Release1/build1 stays unchanged.
R1-R4 snapshots remain unchanged under build-reports for review provenance.

## R3 review disposition

| Finding | R4 decision |
| --- | --- |
| PV3-01 | A completed superseded read may publish as a push with its original reserved serial, under the same FIFO/lifecycle/serial fences. It never clears another query. Sync admission is rate limited separately. |
| PV3-02 | Any fencing Unavailable that cancels a retained query carries that current query id, even if the refusal originated from a push. The query is completed unavailable, never silently suppressed. |
| PV3-03 | Name the actual login and transfer DAL entry points and capture their distinct accepted inputs plus successful receipt. |
| PV3-04 | Runtime requires distinct running read and latest query slot; QuerySlot proves only id supersession. |
| PV3-05 | Update last-sent comparison only on successful transport write, not serialization/queueing; acceptance requires failed-write control. |

## R2 review disposition

| Finding | R3 decision |
| --- | --- |
| PV2-01 | A newer query supersedes the old outstanding id without disconnect; obsolete queued work is canceled and an in-flight query reply suppressed (R4 permits its data as a push). QuerySlot prototype tests timeout -> Refresh and late reply handling. |
| PV2-02 | Non-pending first member must be stored Online; eligible=false still permits leader0. DTO and byte decode refuse Offline/Unbound without pending. |
| PV2-03 | Requester authorization uses the existing NodeAllowed predicate, not an invented expected registration epoch. |
| PV2-04 | Phase3 must store the accepted login/transfer inputs plus PresenceReceipt on the Map entity; until then alias0/follow disabled. |
| PV2-05 | Trailing dirty read required after rate limit; suppression compares last actually sent content/status; refusal includes query id and serial fence. |
| PV2-06 | Vitals serial is explicitly scoped to one viewSerial, resetting with each new view; exact view correlation fences old packets. |
| PV2-07 | Receiver ApplyBytes routes decode failures; tests cover late old reply while newer query pending, non-pending first Offline/Unbound, and server supersession policy. |

## R1 review disposition

| Finding | R2 decision |
| --- | --- |
| PV-01 | A new DAL `ReadPartyView(trustedCurrentBinding)` is the sole source; one anchored read transaction and one clock. Owner implements it in Phase 3. |
| PV-02 | Names read in that transaction; invalid/overlong names cause Unavailable, no truncation. Alias is explicitly a later Map-thread hint joined by full binding. `storedPresence` is not liveness. |
| PV-03 | Malformed/wrong-viewer data fails the connection, clears pending queries and invalidates usable state. Sync has a five-second monotonic deadline checked at receipt and on a timer. |
| PV-04 | One per-recipient FIFO on the Map DB worker; all pushes and replies share it. Local dirty triggers plus bounded periodic reads cover remote changes; no unimplemented remote notification claim. |
| PV-05 | Query ids never wrap/reuse; reconnect before another query after MAX. Server ignores already accepted ids without new work. |
| PV-06 | Exact Hello excludes mixed release fleets. Release-2 view mode rejects legacy Party capabilities and suppresses 1044/1046/1047. Legacy Unavailable-18 applies only to release-1/test profiles. |
| PV-07 | Full-width ViewVitals correlation is defined and prototyped. `presenceSeq` added to each member. Legacy loot3 remains off; future loot configuration has a separate capability/revision contract. |
| PV-08 | A complete roster can remain Available with effectiveLeader=0 while its stored first member is ineligible, without inventing pendingElection. No sweep-latency guarantee is needed to display the roster. |
| PV-09 | Added malformed matching-query, receipt-time timeout, stored Online/ineligible, golden member, duplicate-alias wire, pending eligible-nonleader, control replies, and HP rebind tests. |
| PV-10 | Grace is an approximate countdown for display only; queue/network age is not authority. |
| PV-11 | Concrete candidate ids/sizes below; no main allocation before coordinated review/freeze. |

## Release and negotiation

The future coordinated release-2 profile pins party-view=1 and ViewVitals=1,
alongside Motion=1, Portal=1 and Social-player=1. It does not negotiate legacy
Party 1/2/3 on a view-mode connection. The current release-1 server/client pair
is unchanged. A release-1 client connecting to a release-2 server is refused at
Hello before Party Sync; there is no mixed-fleet fallback. The exact latest
build gate remains in force.

Candidate allocation for the eventual single coordinated change:

| Message | Candidate id | Body |
| --- | --- | --- |
| C2S ViewCapabilities | 45 | u16 viewVersion=1 |
| C2S ViewSync | 46 | u32 nonzero requestId |
| S2C ViewReady | 1049 | u16 viewVersion=1 |
| S2C View | 1050 | 49..567 bytes, exact count/name lengths |
| S2C ViewVitals | 1051 | 35..322 bytes, exact count |

These values are not yet reserved in Protocol.h or PacketValidation. Allocation,
validation, PacketStream ceiling and the release manifest change together after
review. View is sent only after ViewReady, in the active world after presence
finalization. Transfer-frozen/source and destination-admission-pending sessions
receive no party views/vitals. The new Map connection negotiates afresh.

The server sends no legacy PartySnapshot1044, MemberVitals1046 or LootMode1047
to a view-mode connection; the client rejects unexpected legacy roster data.
View is its sole roster source. Release-1's 266-byte empty snapshot still means
confirmed no membership. Release-1/test-profile Sync that cannot represent a
view returns existing `PartyResult Sync/Unavailable=18`, not an empty snapshot
or invented leader. That is a separate legacy UI adaptation, not a mixed-release
deployment strategy.

Release 2 is not publishable from this read-only contract alone: full-width
bound mutation/result, invitation and party-chat contracts plus their feature
parity acceptance must also exist. This prototype does not enable V15 writes
through legacy u32 action packets.

## Sole DAL read and field sources

`ReadPartyView(trustedCurrentBinding)` is new, Persistence-only, and does not
change the accepted model header. Inputs come from the authenticated Map/session
context: character, Map node/boot, lease epoch, session generation, presenceSeq.
Player ViewSync supplies only its query id. Existing independent FindParty and
PresenceOf calls must not be assembled into this read.

1. Begin one read-only transaction: SQLite deferred BEGIN in WAL; PG REPEATABLE
   READ READ ONLY. No FOR SHARE/UPDATE and no write lock-order expansion.
2. Anchor the snapshot on actual DB rows, checking the requesting Map's registry
   node/policy inside this transaction. Combine that first row read with the DB
   clock, or anchor first and read the clock once immediately after. A SQLite
   time-function SELECT alone must not be assumed to anchor a table snapshot.
   PG uses one clock_timestamp() reading, not transaction-start now().
3. Verify the viewer's current binding, live lease, positive character identity,
   Online state and logoutIntent=0 against that one clock. Apply the existing
   NodeAllowed(peer.node, peer.boot, Map): active boot, Map role, nonzero
   registration epoch and enabled policy. It does not compare an expected
   registration epoch absent from PeerIdentity. No pre-tx
   authorization cache is substituted. Auth failure returns no roster data and
   closes/invalidates the active session; it is not a fresh Available view.
4. Read membership, generation and the stored pending flag; each member's v15
   presence, lease, registry/policy and characters.name in the same snapshot.
   Missing/corrupt required rows or names cause an explicit unavailable/integrity
   decision, not invented values. NoParty is returned only after authorization
   succeeded and the viewer is known not to be a member.
5. Share a pure eligibility predicate with the write implementation: stored
   Online, no logout intent, character exists, exact live binding and NodeAllowed.
   This refactor must retain write-path semantics/locks and receive regression
   tests; it is not implemented by this prototype.
6. Derive grace from the single clock and clamped policy: checked/saturating
   origin+grace, then max(0, deadline-now), capped at300000 before narrowing.
   Invalid/nonpositive DB time is an unavailable read. Online uses zero grace.
   Unbound projection explicitly emits node=0; Offline keeps its recorded node.
7. Commit/close the read, then hand a DTO to the Map thread. Completion must
   still match the full actor key plus connection instance and active-world
   lifecycle. Otherwise discard its UI effect. A view is an as-of snapshot;
   it is never current transaction authorization at the client's receive time.

`clock_timestamp()` is wall time, not MVCC snapshot time. Clock/snapshot skew is
at most this transaction's duration; queue and network age add more staleness.
No hard freshness/latency bound is claimed without measurement.

Names must be nonempty, strict UTF-8 without the existing C0/C1/NUL/DEL/overlong/
surrogate violations, and <=31 bytes. Overlong/invalid names cause Unavailable;
never truncate or synthesize a name. Render as plain text.

Alias is not a DAL field. After the read, the receiving Map may add localAlias
only from its own world entity table with exact character/node/boot/lease epoch/
session generation/presenceSeq agreement with the captured binding. Any mismatch,
ineligible member or other Map yields alias0. This join is presentation metadata
as of serialization, not part of the DB snapshot or an authorization token.
Phase3 captures bindings from the actual distinct DAL entry points:
- Login: FinalizeLoginPresence(PresenceClaim), retaining accepted claim.who as ActorBinding.actor, peer,
  leaseEpoch, sessionGeneration plus successful receipt.presenceSeq.
- Transfer: FinalizeTransferWithPresence(map, ticket, attempt, TransferFence,
  sessionGeneration), retaining map identity, fence.character/fence.epoch and the
  supplied sessionGeneration plus successful receipt.presenceSeq.
PresenceReceipt itself holds result, presenceSeq and replay/grace flags, not the
other binding fields. Use the existing v15::ActorBinding with the trusted Map
peer; do not invent an API called FinalizeArrival. Capture only a successful,
current lifecycle completion; late/replayed receipts must still match that actor
instance. These captured fields are not stored on main Map entities today.
Until that wiring is accepted, emit alias0 and disable follow.
Do not enable follow without a current world identity mapping.

## View wire body and state

Integers are explicit LE. Header49: version:u16, status:u8, requestId:u32,
serial:u64, viewerCharacter:u64, partyId:u64, generation:u64,
pendingElection:u8, effectiveLeader:u64, memberCount:u8.

Member prefix43: character:u64, membershipEpoch:u64, **presenceSeq:u64**,
storedPresence:u8, eligible:u8, node:u64, localAlias:u32,
graceRemainingMs:u32, nameBytes:u8, followed by1..31 name bytes.
Maximum49+7*(43+31)=567. The R1 maximum511 was never released and is superseded.
Character ids are1..INT64_MAX; party/generation/epoch/node/presenceSeq preserve
all u64 bits. No count padding, noncanonical bool or trailing bytes are allowed.

Available contains1..7 ordered members, exactly one viewer, unique characters
and unique nonzero aliases, nonzero party/generation/member epoch/presenceSeq.
Stored presence is Online1, Offline2 or Unbound3; Tombstone0 is not a member.
When pendingElection=false, the stored first member MUST be Online (DAL ILead);
otherwise the DAL emits integrity/Unavailable and the codec rejects the frame.
This does not require the stored Online first member to be currently eligible.
Offline/Unbound cannot be eligible or carry aliases. Online requires node!=0
and grace0; Offline node!=0; Unbound node0. Display “online” only when eligible,
not merely from storedPresence=Online.

Effective leader is derived exactly as follows: if pendingElection is true OR
the stored first member is ineligible, emit0; otherwise emit that first member.
Never replace it with another local member and never change the stored pending
flag in a read. This preserves an Available complete roster during the crash/
pre-sweep window, with a “leader unavailable” indication and no role authority.
When election commits, a later read shows the new stored order/generation.

NoParty0 and Unavailable2 carry no members and zero party/generation/leader/
pending, but still name the authenticated viewer and serial. NoParty clears
cache. Unavailable retains it visibly stale and disables actions. Receiver's
role indicator is display-only; all operations still require their separately
accepted bound command path. Grace may be counted down locally for display;
zero never triggers client-side membership removal, election or permission.

## Ordered publishing, remote changes and queries

All reads for one recipient, including push and query, use one FIFO on the Map's
single DB worker/connection. Reserve a connection-local nonzero serial at job
admission; never renumber a late completion at send time. Queue refusal consumes
its serial and emits Unavailable, carrying the exact requestId if a query was
refused. A refusal may overtake older queued jobs: publish a serial fence and
suppress their later emissions (never send decreasing serials). If this fence
would suppress a retained, not-superseded query, the fencing Unavailable MUST
carry that query's id, even when the refused job was a push. Complete that query
as unavailable and cancel its queued work / suppress its running query reply;
never silently fence it while leaving the client waiting. At most one current
query exists. Obsolete completion cannot restore usability; repair follows the
next successful read or query. This explicitly permits up to the next poll for recovery.
Coalescing may skip serials, never reuse them.
Every completion checks the full actor/connection/lifecycle key before emitting.

Triggers: local mutation completion (including uncertain outcome), finalize,
exit intent/lease lifecycle and local sweep completion mark local subscribed
viewers dirty. Until a targeted affected-party notification exists, marking all
local subscribers is permitted and bounded by maxSessions. Each subscriber has
at most one pending read plus one dirty flag; repeated triggers coalesce.
If dirtied during an outstanding read, schedule a trailing read after completion.
If the 250ms rate limit blocks it, keep the dirty flag and arm one timer for the
end of that window. Timer expiry must admit the trailing read; repeated triggers
must not postpone the timer. Queue failure keeps dirty and retries on the bounded
repair schedule, with observable unavailable/age rather than unbounded queueing.

Remote changes use a server-initiated periodic read/push every proposed5000ms
for each active subscriber, through that same FIFO. This is the initial repair
mechanism; no unimplemented remote notification service is claimed. A remote
leave/election/transfer becomes visible at the next successfully scheduled read
without manual Sync. Local dirty reads may be rate-limited (proposed250ms).
View/query jobs get a nonzero weighted share alongside game/lifecycle/sweep
jobs; admission is bounded. Under errors or overload there is no hard5s bound:
emit Unavailable when a read fails and record queue age/unavailable duration.
Test polling repair after a lost dirty event and fairness under a busy queue.

Unchanged periodic data may be suppressed only against the last frame actually
successfully written to this recipient, including status and every projected data
field (exclude serial and requestId). Names, eligibility, pending, membership, aliases, grace,
party/generation and presenceSeq changes count. NoParty/Unavailable are distinct.
Record last-sent only after the transport confirms the complete frame write,
not at serialization, queue admission or a failed write; test the failed-write
case before accepting suppression. A client that locally timed out remains stale
if subsequent periodic content is suppressed; Refresh requests a new reply even when data is unchanged. Queries
always reply with their exact current id unless superseded or the connection ends.

Only one Sync is pending on the client. Request ids strictly increase; the server
ignores ids <= its accepted high-water without another DB job/serial. A newer id
SUPERSEDES an outstanding query and is never itself a protocol violation. Cancel
obsolete queued query work; if its DB read is running, let it finish. Suppress
its query reply, but publish a valid successful completion as a push (requestId0)
with its ORIGINAL reserved serial if it passes lifecycle/FIFO/serial fences.
Do not assign a new serial to make an old read look new. If already fenced,
failed or unauthorized, discard it instead. This lets slow reads still refresh
the roster under repeated Refresh; it does not complete the latest pending query.
Keep at most one running read plus one latest pending query slot,
replacing that pending slot for further newer ids; no unbounded per-id queue.
Reserve serials on admission; canceled jobs leave gaps. Preserve FIFO for retained
jobs, and never retag an old read with a newer query id. The current query gets a
fresh read; if refused, emit Unavailable with its own id as specified above.
A reply already emitted for an obsolete id can arrive after Refresh; the client
ignores it without advancing its view serial or clearing the newer pending query.
The real scheduler has two distinct records: the currently running read and the
latest pending query. QuerySlot is only an id supersession policy prototype,
not that scheduler and not proof of actual worker/FIFO integration.
ViewSync admits at most one DB query per connection per proposed1000ms (burst1,
monotonic clock). A newer id still supersedes the prior id if rate limited;
reply Unavailable with the new id without DB work, applying the same fence/query
completion rules. UI cooldown is proposed1250ms to allow scheduling/network jitter. A normal5s timeout-then-Refresh is
permitted. Periodic/dirty repair uses its own bounded/coalesced scheduling, so
ViewSync spam cannot allocate an unbounded DB queue or starve repair. Test limits,
clock boundaries and pending-query completion before runtime freeze. No hard
completion bound is claimed under overload.
After UINT32_MAX, reconnect before another Sync; never wrap. Serial exhaustion also
requires a new connection. New connection resets both counters and cache.

A five-second monotonic query deadline is checked on receipt and on a timer;
equality expires. Timeout clears pending, marks the cache unavailable and allows
a new-id Refresh. A late/canceled reply cannot clear another query. A matching
older reply completes its query without reverting a newer push. Malformed DTO,
wrong viewer, unexpected capability/data order or decode failure invalidates
the connection and clears pending; caller closes the socket. This avoids a
permanently blocked Refresh. The first valid view may bind an unknown viewer id
on a new login; transfer reuses the known id as an expectation.

## ViewVitals and loot correlation

ViewVitals1 preserves local party HP/shield display using full-width keys. It is
a separate **full sample**: missing entries mean unknown, never HP0 or maxHP100.
Header35: version:u16, party:u64, generation:u64, viewSerial:u64,
vitalsSerial:u64, count:u8. Each41-byte entry: character:u64, membershipEpoch:u64,
presenceSeq:u64, hp:i32, maxHp:i32, shield:i32, maxShield:i32,
shieldAvailable:u8. Max35+7*41=322. HP is0..maxHp with maxHp>0; unavailable shield
has both values0. Samples contain only eligible Online members of that view.

Client accepts only the current connection/viewSerial/party/generation and exact
character+membershipEpoch+presenceSeq. It drops older vitalsSerial or mismatched
binding samples. vitalsSerial is monotonic within (connection, viewSerial), not
across different views. Its high-water resets only on a new view/connection;
serial1 is allowed for a new view after serial2 on the old view. Old viewSerial
never matches even if its vitalsSerial is larger. Exhaustion within one view
requires a new view or reconnect, never wrapping within the same scope.
Every new roster invalidates known vitals until a matching full
sample; NoParty/Unavailable/reconnect do not preserve usable HP. Empty full sample
explicitly clears known health. Vitals cannot make an unavailable roster usable.

Local HP comes from the authoritative Map world state, not `characters.hp`
checkpoint data. A remote live-HP bridge needs authenticated node identity,
current bound grant/delivery checks, exact binding sequence and source revision;
drop old source revisions before assigning recipient vitalsSerial. Until that
bridge is implemented/accepted, remote stats are explicitly unknown. Preserve
the existing local HP feature; do not pretend a saved DB checkpoint is live HP.
Initial/full-on-change samples are bounded/coalesced (proposed250ms); publication
cadence and freshness age require measurement. No shield value is fabricated.

Loot3 is currently production-disabled in release1. View mode neither negotiates
it nor accepts1047. Future persisted ViewLootConfig1 requires its own capability
and packet carrying full party/generation/viewSerial plus a monotonic persisted
lootConfigRevision and mode0..2. Never infer Basic from missing configuration.
It cannot ship until actual allocation/persistence/bound mutation acceptance;
no current enabled loot feature is being silently removed by this proposal.

## Integration gates, not claims from this prototype

Required before runtime acceptance: coherent ReadPartyView on both backends;
requesting-peer/binding refusal without data leakage; concurrent writer snapshot
test; one clock and checked grace arithmetic; Map alias disagreement; full-key
stale completion drop; FIFO push/reply ordering; remote polling repair/coalescing/
fairness; serial/query exhaustion; local HP parity and remote-source fencing;
Qt refresh/reconnect/transfer UI; exact release rollout and no legacy frames;
separate full-width command/invite/chat contracts; deployment cap/lock gates.

The main tests prove canonical codecs and client-state filtering; the isolated
R4 prototype additionally checks a pure query supersession policy. Neither does
not implement the DAL API, real publisher, remote HP transport, runtime opcodes,
Qt widgets, server scheduling, V15 commands or actual loot allocation.
