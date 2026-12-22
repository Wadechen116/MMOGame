#pragma once
// GuildReconcile: network-free decisions for persistence replies that carry economy or guild state (owner: Claude).
//
// Rules (agreed with Codex):
//   - An Io / unknown persistence result is never turned into a definitive state: no refund, no "not in guild".
//     The character is held (SaveCoordinator::HoldForReload) and reloaded from the DB, which is authoritative.
//   - Reply::guildError != Ok means the guild part of a reply could not be read: guildExists=false is then UNKNOWN.
//     The guild cache and player.guildId are left untouched and the character is held + reloaded.
//   - StaleSnapshot is definitively "not written" (a GuildCreate is refunded and its fence released), but the
//     in-memory character is stale, so it is held and reloaded right afterwards as well.
// The hold ends only after the reload is applied (GameServer::OnReloadReply -> FinishReconcile).
#include "PersistenceService.h"
#include "SaveCoordinator.h"

#include <cstdint>
#include <unordered_set>

namespace mmo::core {

// The write certainly did not happen (no lost-COMMIT ambiguity).
bool IsDefinitiveFailure(persist::Error e);

// True if the reply leaves the character's DB state unknown or the in-memory copy stale: hold + reload.
bool NeedsHoldAndReload(const persist::Reply& rep);

struct GuildReplyPlan {
    bool unknownOutcome = false;  // non-definitive error: never refund, never touch the guild cache
    bool keepFence = false;       // unknown GuildCreate: the fence stays until the reload is applied
    bool endFence = false;        // GuildCreate answered definitively: EndFence(committed, goldDelta)
    bool committed = false;
    bool refund = false;          // definitively not charged: refund the in-memory gold (unless already held)
    bool applyGuild = false;      // guildId/guildExists/guild are definitive: the cache may be synced
    bool holdAndReload = false;   // put on hold and reload (after refund/EndFence)
};

// For GuildCreate / GuildJoin / GuildLeave / GuildSetRank / GuildTransferLeader / GuildKick replies. fenced: SaveCoordinator::IsFenced(character).
GuildReplyPlan PlanGuildReply(const persist::Reply& rep, bool fenced);

// Executes the save/fence/hold part of a plan in the required order: refund, EndFence, then HoldForReload.
// gold: the online character's in-memory gold, or nullptr when offline. accountId: 0 when offline.
// unknownOutcome: GameServer's set of characters whose fence is released only by the applied reload.
// Returns plan.holdAndReload.
bool ApplyGuildReplyEconomy(const GuildReplyPlan& plan, const persist::Reply& rep, SaveCoordinator& saves,
                            int64_t accountId, uint32_t* gold, std::unordered_set<int64_t>& unknownOutcome);

// Guild state of a successful SelectOrCreate reply.
enum class SelectGuild { None, Member, Unknown };
SelectGuild PlanSelectGuild(const persist::Reply& rep);

// Reload replies: applicable only if both the character row and the guild part were read.
bool ReloadApplicable(const persist::Reply& rep);
// The authoritative guild of an applicable reload (0 = none).
uint32_t ReloadedGuildId(const persist::Reply& rep);

} // namespace mmo::core
