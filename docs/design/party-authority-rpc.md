# PartyAuthority internal RPC foundation

2026-12-10. This layer supplies a bounded codec, synchronous session dispatcher,
and single-owner NodeChannel connection adapter. Tests inject a backend and use
real loopback mutual TLS. There is no production DAL adapter, listener, daemon,
GameServer integration, player protocol change, or cross-map party delivery.

## Schema 1

Messages use ServiceFrame correlation and source node/boot fields. Payloads have
an explicit little-endian u16 schema version (1) and u16 reserved field (0), and
are capped at 1024 bytes. Decoding rejects trailing bytes, unknown enum values,
noncanonical booleans, invalid IDs and nonzero unused operation fields. Failure
leaves the decoded output unchanged.

| Type | Message | Payload bytes |
|---|---|---|
| 200 | Mutation | 69 |
| 201 | MutationResult | 106 when Ok; 71 otherwise |
| 202 | CurrentGrant | 28 |
| 203 | CurrentGrantResult | 94 when Ok; 30 otherwise |
| 204 | AuthorizeDelivery | 76 |
| 205 | AuthorizeDeliveryResult | 79 when Ok; 78 otherwise |

Mutation carries world, actor lease epoch, actor/session generation/request ID,
and the Core operation body. Lease epoch and session generation are independent.
The transport's nonzero 128-bit correlation is independent of the durable request
ID. Responses echo the complete operation, including its lease epoch. Mutation
summaries contain a bounded `invitationsChanged` flag instead of an unbounded
list of dropped invitations.

`PartyRpcStatus::Ok` requires an outcome; Unauthorized and Unavailable forbid an
outcome. Core result values are 0 through 26. A successful CurrentGrant response
contains a candidate snapshot; zero membership/session fields are permitted and
do not authorize delivery. Only an Ok domain result from AuthorizeDelivery means
that its current check passed. Neither grants nor prior successful replies are
cached as authority.

## Session and connection

Deployment and authenticated transport supply the peer identity and Map/Social
role. NodeHello must match that role. ACLs default to false: only Map may mutate,
and only Social may query grants or authorize delivery. The configured world must
match. Every operation, including repeated correlation and durable request IDs,
calls the backend again. Reply shape and exact request echo are checked before
encoding; exceptions, unusable local health, missing providers and invalid replies
yield Unavailable.

Identity violations, unexpected opcodes and recursive dispatch close the session.
A malformed payload receives one InvalidInput ControlError, then the connection
closes. Character-level refusals do not close a healthy connection. The adapter
binds the TLS-derived node and pinned boot to every frame, accepts an optional
prefetched Hello, counts 1 through 4096 requests including Hello, and closes the
channel on every exit. NodeChannel deadlines bound I/O; stop and health checks
between operations do not interrupt a receive before its deadline. The same
channel must have one owner; cross-thread concurrent use is unsupported.

## Backend contract and production gate

The injected interface is not an implementation of durable authorization. A Map
backend must validate the current peer registration/policy and character lease,
presence and request binding in the **same transaction before dedupe**, including
replays. A separate PresenceOf query followed by a Mutate transaction cannot meet
this contract. Social authorization checks the trusted Social principal and the
current Map-owned sender/recipient state; the Social node is not their Map owner.
Success paths need a fresh DB-clock fence check after all lock waits. Local
health callbacks cannot replace these checks.

Schema 1 lacks the durable per-character presence sequence and bound-grant
metadata required by the proposed peer-authorized DAL. It is a fixture foundation
and must not be exposed as the production authority interface. Schema 2 and its
capability negotiation are separate work: preserve schema-1 bytes and meanings,
use new type IDs, and refuse schema-1 authority operations without fallback.
The capability and bound message syntax below also have a separate session
dispatcher and connection adapter with an injected backend. A production backend
and listener remain separate work.

## Schema 2 capability syntax

`PartyAuthorityCapabilities.h` provides an independent codec and pure version
chooser. It does not change the schema-1 codec or session dispatcher. Both
messages start with u16 version 2 and u16 reserved 0, use explicit little-endian
fields, reject trailing data and preserve decoded output on failure.

| Type | Fields following the header | Payload bytes |
|---|---|---|
| 206 | world u64, minSchema u16, maxSchema u16 | 16 |
| 207 | exact request echo, status u16, selectedSchema u16 | 20 |

World must be positive and fit signed i64. The requested minimum is nonzero and
the maximum is at least the minimum. Ok requires selected schema 2 within that
range; Unauthorized and Unavailable require selected schema 0. A chooser rejects
an invalid request or invalid configured world, returns Unauthorized for a world
mismatch or a range excluding 2, then Unavailable if local usability is false,
otherwise Ok with schema 2. Version agreement grants no peer or character
authority. A future authenticated session must bind the exact request/reply to
its transport identity and enforce the gate after NodeHello; this batch enables
no listener or production dispatch. Schema 1 does not accept these messages, and
the capability decoder does not accept schema-1 operations.

## Schema 2 bound message syntax

`PartyAuthorityBoundCodec.h` defines separate `partybound` DTOs for types
208 through 215. The fixed header is schema 2 and reserved 0. Results echo the
complete request fields before the u16 status, with exactly one common header.
Status Ok carries a typed domain reply; it can still contain a domain refusal.
Unauthorized and Unavailable carry no domain body. Domain results accept 0
through 36 here; the schema-1 result range remains 0 through 26.

| Type | Message | Payload bytes |
|---|---|---|
| 208 | Mutation | 77 |
| 209 | MutationResult | 79 for non-Ok status; 114 for Ok status |
| 210 | GrantRequest | 28 |
| 211 | GrantResult | 30 for non-Ok status; 31 for domain refusal; 143 for domain Ok |
| 212 | AuthorizeRequest | 124 |
| 213 | AuthorizeResult | 126 for non-Ok status; 127 for Ok status |
| 214 | PresenceClaim | 36 |
| 215 | PresenceResult | 38 for non-Ok status; 49 for Ok status |

Mutation carries four independent nonzero u64 values: lease epoch, boot-local
session generation, durable presence sequence and request ID. Actor is a
positive permanent i64 character ID. The authenticated Map/Social principal is
never a payload field. World remains positive and fits i64; operation-specific
unused fields are canonical zero. Echo equality includes all fields.

BoundGrant is 112 bytes: party and generation, then sender and recipient with
character, membership epoch, Map node/boot, lease epoch and presence sequence.
Its party and character IDs are positive and all counters/binding fields are
nonzero. A grant reply has this body only for domain Ok, with character IDs
matching the echoed query in order. These syntax requirements do not establish
freshness or authority: delivery must recheck current state through the DAL.

PresenceClaim covers the login composite only and carries no presence sequence;
the DAL issues it. A non-Ok domain receipt has sequence 0 and both flags false.
Domain Ok requires a nonzero sequence. `graceExpiredLeave` means that this
transaction performed the expiry Leave. It must be false when `replayed` is
true, including after the first reply was lost; the flag is not a durable
historical receipt. Transfer finalize, logout intent, release and maintenance
are not wired by these message definitions.

The new codec does not accept schema-1 or capability opcodes. Existing codecs
do not gain bound operation support. Defining these payloads enables no listener,
provider adapter or player behavior.

## Bound session and connection foundation

`PartyAuthorityBoundSession` is a separate injected-backend dispatcher. It
requires the unchanged NodeHello role to match the trusted deployment identity,
then a successful capability response selecting schema 2. Valid bound requests
before either step receive Unauthorized without a provider call. Repeated
capability requests are allowed: Ok selects 2; any refusal clears selection to
0. Selection records a format agreement and carries no authority.

Four ACLs default to false. Map may mutate and finalize login presence through
`allowLifecycle`; Social may query grants and authorize delivery. Reserved
216 through 219 remain unrecognized, regardless of the lifecycle ACL. Every
permitted operation checks health, calls its provider anew, then checks health,
response shape and exact echo. Reused transport correlations and durable request
IDs do not suppress provider calls. Missing, throwing or invalid providers return
Unavailable with the original request echo. The provider must implement the
approved current-binding transaction contract before dedupe, including replays.

Legacy requests 200, 202 and 204 receive their typed schema-1 Unauthorized
responses and never call a provider. Response opcodes, unknown types, duplicate
Hello, identity violations and recursive dispatch close the session. A malformed
known request returns one InvalidInput ControlError and closes. A closed session
reports no accepted Hello or selected schema.

`RunPartyAuthorityBoundConnection` binds the dispatcher to a single-owner
NodeChannel, checks peer node/boot and reply identity/type/echo, bounds requests
to 1 through 4096 including Hello, capabilities and refusals, and closes on every
exit. An optional prefetched frame must be Hello. Stop/health checks occur between
bounded I/O operations; they do not preempt a pending receive before its deadline.
The same-thread recursion guard covers bound runners. Mixing legacy and bound
runners or concurrent threads on one channel is outside the owner contract.

The lifecycle provider in this foundation is injected. There is no production
DAL adapter, automatic schema migration, listener, GameServer admission or
cross-map gameplay acceptance.

## Connected-channel client foundation

`PartyAuthorityBoundClient` exclusively uses a caller-supplied, already TLS
connected NodeChannel. The channel outlives the client; Close and destruction
close it. It creates no connections, listener, worker or automatic retry.
Negotiate sends Hello once and then the capability request; subsequent
negotiations send only capabilities. Each reply must match the trusted peer
node/boot, exact 128-bit correlation, expected type, payload shape and full echo.

The four calls check input, world, own role and format selection before sending.
Each attempted frame consumes the 1 through 4096 request budget and a nonzero
128-bit correlation. The last valid frame completes normally. A subsequent
attempt at an exhausted budget or correlation closes without sending; the
correlation never wraps to zero. Transport IDs never replace or change durable
request IDs, lease epochs or presence sequences. Health is checked around I/O;
same-client recursive calls close the client. Cross-thread or mixed-owner use
of the channel is unsupported.

`clientError=None` means that a valid wire reply was received, not domain
success. For Mutation and FinalizePresence, an attempted send followed by an
I/O, identity, protocol or health failure sets `unconfirmedWrite=true` and
returns no fabricated domain result. A valid Unavailable reply also sets it.
Invalid input, wrong world/role, missing negotiation and budget failures before
sending are known not sent. Grant and delivery queries set no write flag.
This flag concerns the current invocation; a later reply or a different
successful request does not erase an earlier unknown intent. Callers must not
automatically reissue that intent under another binding or a new request ID.

Client tests use actual loopback mutual TLS against a fake backend, including
dropped replies, altered echoes/correlations and request exhaustion. They do not
prove durable database dedupe or a production adapter.

## Test-only model-backed RPC bridge

`party_authority_model_rpc_tests` maps the accepted immutable v15 reference
model (`ed039936`) into the injected backend and runs actual TLS client/session/
connection exchanges. Model, clock, entropy and scripted context changes belong
to the server worker; the caller reads model evidence only after joining it.

The test verifies a genuine model replay still reauthorizes the current binding,
policy revocation refuses an old receipt despite successful format selection,
and an explicit new binding uses a new presence sequence. Social node identity
is separate from both Map-owned character bindings. Forged and stale grants are
refused. Presence final-clock expiry returns a canonical refusal without a
partial model transition; model Io maps to Unavailable and the client's
unconfirmed-write result. Only the fixture can inspect its private model
rollback; the wire reply does not prove rollback to a consumer.

The wire cases exercise Create and Leave, grant/delivery and login presence.
Other party operations are used in model setup where needed. The summary hint
in this test mapping is specifically `!droppedInvites.empty()`; it does not
claim to describe every invitation change. No production Store adapter,
database persistence, SQL concurrency or cross-map gameplay is established by
this test.

The proposed five-minute disconnect grace, immediate logout Leave and random
leader reassignment are also separate DAL/Core/player-protocol work. This layer
does not implement offline status or change the existing client behavior.

## Validation

Codec tests cover golden bytes, boundary values, all message variants, truncation,
trailing data and invalid shapes. Session tests cover role/ACL/world isolation,
provider reauthorization and reply validation. Connection tests create a private
temporary CA and node certificates and exercise actual loopback mutual TLS,
identity binding, health loss, stop, deadlines, request bounds and reentrancy.
These tests use injected providers and do not establish production DB authority
or cross-map gameplay acceptance. Batch results and source hashes are recorded
in `build-reports/partyrpc-20261210-*`.
