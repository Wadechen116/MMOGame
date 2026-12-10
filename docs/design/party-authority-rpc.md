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
No schema-2 message or negotiation is implemented here.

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
