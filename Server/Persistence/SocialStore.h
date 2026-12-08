#pragma once
// Durable SocialStore DAL (owner: Claude lane). Design: docs/design/social-store.md, wire: docs/design/social-wire.md.
// Schema v7 (SQLite Persistence.cpp / PostgreSQL PgWorldStore.cpp): social_messages, social_mailboxes, social_outbox,
// social_inbox, social_sender_limits and guild_members.generation; v10 adds social_sender_dedup_floor.
//
// Scope: Whisper and Guild only; Party -> Unsupported. Every operation is ONE top-level transaction (refuses to nest:
// RetryLater) and re-validates authority on every call, including identical retries:
//   - requireRegistration: the store's own Social identity (role Social) and the Map peer (role Map) must be the
//     active registration of an enabled node of that role (registry_nodes FOR SHARE in node id order, then policy).
//   - The Map peer must own the sender/recipient character lease (node, boot, epoch from the payload), judged with
//     the DB clock read after the locks; a final fresh-clock fence recheck runs right before COMMIT.
//   - payload.world must equal the trusted deployment world of this store (characters carry no world column).
// Lock order (extends RegistryStoreCommon.h): registry_nodes -> characters -> character_leases -> guilds ->
//   guild_members -> social_sender_limits -> social_mailboxes ((world, recipient) order) ->
//   social_sender_dedup_floor ((world, sender) order) -> social_messages -> social_outbox / social_inbox. Several
//   rows of one table in key order.
//
// Client IDs (contract agreed for v10): client.hi = the sender's character lease epoch when the message was CREATED,
// client.lo = a strictly increasing positive sequence per (sender, epoch). Publish requires 0 < hi <= the sender's
// current authorized lease epoch (payload senderLeaseEpoch, fenced) and lo > 0, else InvalidInput. A new lease owner
// retrying an old message keeps the original (old) hi; the dedup fingerprint never contains the lease epoch. The ID
// is owned by the Map adapter (never raw player input); the Map keeps its counter for the live epoch and never
// resets it on reconnect. No promise is made for arbitrary client UUIDs: an unseen ID at or below the sender's dedup
// floor (below) is refused, so out-of-order unseen smaller IDs may be rejected once the floor advanced.
//
// Guild membership generation: guild_members.generation is assigned from a monotonic DB counter (SQLite trigger /
// PostgreSQL sequence default) on EVERY insert, so a leave / kick / disband (row deleted, incl. cascades) invalidates
// the old generation and a rejoin always gets a new one, whichever IGameStore path did it. Guild entries remember
// the recipient's generation at publish; PollPending / InboxAccept / CancelExpired cancel entries whose generation
// row no longer exists (generation invalidity is permanent, so lazy cancellation is safe) and InboxAccept checks it
// under the guild row lock (guilds FOR SHARE) inside the accepting transaction.
//
// Status mapping: invalid payload / limits -> InvalidInput; wrong peer role, world, registration or non-member
// sender -> Unauthorized; unknown character / guild / outbox entry -> NotFound; lease owner/epoch mismatch ->
// NotOwner; expired lease -> ExpiredLease; same client ID with other content -> Conflict; rate / fanout / quota /
// sequence exhaustion -> Overloaded (nothing written); dedup tombstone past its retry horizon -> ResyncRequired;
// any DB failure or unknown COMMIT outcome -> RetryLater (retry with the same logical IDs only).
// Character deletion: no IGameStore / SQLite / PG API deletes a character or an account (verified 2026-12-08; only
// raw SQL in tests). So per-character social rows (social_sender_dedup_floor (world, sender), social_mailboxes
// (world, recipient), social_outbox / social_inbox entries to/from the character) are never orphaned by product
// code. Whoever adds a delete-character path MUST, in the SAME transaction: cancel/delete pending outbox/inbox entries
// to and from the character, drop its mailbox row, and KEEP its dedup floor row unless character ids are proven never
// reused (otherwise a reused id could replay old client IDs). Add that as a schema migration + both-engine tests.
// One instance = one connection = one thread (a dedicated DB worker, never the tick / IO thread).
#include "IWorldStore.h"  // NodeIdentity
#include "../Services/SocialSession.h"  // header-only: ISocialBackend + SocialCodec types

#include <cstdint>
#include <vector>

namespace mmo::store::social {

using services::AuthenticatedPeer;
using services::ChatId;
using services::ChatScope;
using services::SocialAck;
using services::SocialAckResult;
using services::SocialDelivery;
using services::SocialPublish;
using services::SocialReceipt;
using services::SocialStatus;

constexpr uint64_t kMaxCounter = 0x7fffffffffffffffULL;  // INT64_MAX: epochs / sequences / counters never wrap
constexpr int64_t kRoleMap = 3, kRoleSocial = 4;            // services::ControlRole as stored

// Deployment limits. All must be > 0; Validate() rejects inconsistent values.
struct SocialLimits {
    uint32_t maxFanout = 512;                        // guild recipients per publish (<= SocialMaxRecipients)
    uint32_t maxPendingPerRecipient = 1000;          // pending outbox entries per mailbox
    uint64_t maxPendingBytesPerRecipient = 256 * 1024;
    uint32_t rateWindowMs = 10000;                   // per-sender DB-clock window
    uint32_t publishesPerWindow = 30;
    uint64_t bytesPerWindow = 8192;
    int64_t retentionMs = 7LL * 24 * 3600 * 1000;    // pending entry lifetime (DB clock)
    int64_t dedupHorizonMs = 30LL * 24 * 3600 * 1000;  // client-ID tombstone retry horizon (>= retention)
    uint32_t maxBatch = 256;                         // PollPending / CancelExpired limit
};

struct SocialConfig {
    NodeIdentity self;      // this Social service's own (node, boot)
    uint64_t world = 0;     // trusted deployment world mapping
    bool requireRegistration = false;  // production: ON (the factory copies StoreOptions::requireRegistration)
    SocialLimits limits;
};

bool Validate(const SocialConfig& c);

enum class InboxOutcome { Accepted, Duplicate, Cancelled };
struct InboxResult { SocialStatus status = SocialStatus::RetryLater; InboxOutcome outcome = InboxOutcome::Cancelled; };
struct PollResult { SocialStatus status = SocialStatus::RetryLater; std::vector<SocialDelivery> deliveries; };
struct CancelResult { SocialStatus status = SocialStatus::RetryLater; uint32_t cancelled = 0, purged = 0; };

class ISocialStore : public services::ISocialBackend {
public:
    // Publish: dedup by (world, sender, client); same canonical content -> the original receipt (no new server ID,
    // no rate charge, no new recipients); other content -> Conflict. All recipients enqueued or none.
    SocialReceipt Publish(const AuthenticatedPeer& map, const services::SocialRequestId&, const SocialPublish&) override = 0;
    // Ack: exact (world, recipient, server ID, sequence) of an entry whose delivery was accepted (InboxAccept).
    // Pending -> Acked; Acked again -> Ok (idempotent); anything else -> NotFound.
    SocialAckResult Ack(const AuthenticatedPeer& map, const services::SocialRequestId&, const SocialAck&) override = 0;
    // Bounded delivery candidates in sequence order (max `limit` entries scanned, text bytes <= byteBudget, budget
    // must be >= SocialMaxTextBytes). Expired / stale-generation entries met on the way are durably cancelled.
    virtual PollResult PollPending(const AuthenticatedPeer& map, uint64_t world, uint64_t recipient,
                                   uint64_t recipientLeaseEpoch, uint32_t limit, uint32_t byteBudget) = 0;
    // Durable delivery authorization point. Duplicate = inbox already holds the same logical delivery (lease epoch
    // may differ); changed content / sequence -> Conflict. Cancelled = entry is (now) terminal.
    virtual InboxResult InboxAccept(const AuthenticatedPeer& map, const SocialDelivery& delivery) = 0;
    // Cancels at most `limit` pending entries whose DB-clock expiry passed; quota reclaimed once per entry. Then, in
    // the same transaction, purges at most `limit` client-ID tombstones (social_messages rows, oldest horizon first)
    // whose dedup horizon passed (DB clock) and that have no Pending outbox entry left; their Acked / Cancelled
    // outbox rows and the inbox rows of those entries go with them (a redelivery / Ack of a purged entry is NotFound;
    // server IDs are never reused). The same transaction raises the sender's dedup floor to the lexicographic max
    // (hi, lo) of its purged client IDs (never lowers it). Publish of a client ID: row exists -> normal dedup (past
    // the horizon: ResyncRequired); no row and ID <= floor -> ResyncRequired (never recreated, no rate charge).
    virtual CancelResult CancelExpired(uint32_t limit) = 0;
};

} // namespace mmo::store::social
