#include "GuildReconcile.h"

namespace mmo::core {

using persist::Error;
using persist::Reply;

bool IsDefinitiveFailure(Error e)
{
    return e == Error::NameTaken || e == Error::AlreadyInGuild || e == Error::InvalidInput || e == Error::ForeignKey ||
        e == Error::GuildFull || e == Error::NotFound || e == Error::NotInGuild || e == Error::StaleSnapshot ||
        e == Error::NotOwner || e == Error::LeaseExpired || e == Error::LeaseHeld ||  // fence refused: nothing written
        e == Error::NotAuthorized;  // guild admin refused in-tx: nothing written
}

bool NeedsHoldAndReload(const Reply& rep)
{
    if (rep.error != Error::Ok && !IsDefinitiveFailure(rep.error)) return true;  // outcome unknown
    return rep.error == Error::StaleSnapshot || rep.guildError != Error::Ok;   // stale copy / unknown guild
}

GuildReplyPlan PlanGuildReply(const Reply& rep, bool fenced)
{
    GuildReplyPlan p;
    p.holdAndReload = NeedsHoldAndReload(rep);
    if (rep.error != Error::Ok && !IsDefinitiveFailure(rep.error)) {
        p.unknownOutcome = true;
        p.keepFence = rep.kind == Reply::Kind::GuildCreate && fenced;
        return p;
    }
    const bool ok = rep.error == Error::Ok;
    if (rep.kind == Reply::Kind::GuildCreate) {
        p.endFence = true;
        p.committed = ok;
        p.refund = !ok;
    }
    // A failed GuildCreate carries no guild; Join/Leave failures carry the target guild for a cache resync.
    const bool carriesGuild = ok || (rep.kind != Reply::Kind::GuildCreate && rep.guildId != 0);
    p.applyGuild = carriesGuild && rep.guildError == Error::Ok;
    return p;
}

bool ApplyGuildReplyEconomy(const GuildReplyPlan& plan, const Reply& rep, SaveCoordinator& saves, int64_t accountId,
                            uint32_t* gold, std::unordered_set<int64_t>& unknownOutcome)
{
    const int64_t id = rep.character.id;
    if (plan.refund && gold && !saves.IsHeld(id))  // held: the pending reload brings the DB gold
        *gold += (uint32_t)rep.goldDelta;
    if (plan.endFence) saves.EndFence(id, plan.committed, rep.goldDelta);
    if (plan.holdAndReload) {
        if (plan.keepFence) unknownOutcome.insert(id);
        saves.HoldForReload(id, accountId);
    }
    return plan.holdAndReload;
}

SelectGuild PlanSelectGuild(const Reply& rep)
{
    if (rep.guildError != Error::Ok) return SelectGuild::Unknown;
    return rep.guildExists && rep.guildId != 0 ? SelectGuild::Member : SelectGuild::None;
}

bool ReloadApplicable(const Reply& rep)
{
    return rep.error == Error::Ok && rep.guildError == Error::Ok;
}

uint32_t ReloadedGuildId(const Reply& rep)
{
    return rep.guildId != 0 && rep.guildExists ? (uint32_t)rep.guildId : 0;
}

} // namespace mmo::core
