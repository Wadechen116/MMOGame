// PartyCore implementation. See PartyCore.h for every rule.
#include "PartyCore.h"

#include <algorithm>

namespace mmo::core::party {

namespace {
Outcome R(Result r) { Outcome o; o.result = r; return o; }
}  // namespace

PartyId PartyCore::PartyOf(CharId id) const
{
    auto it = memberOf_.find(id);
    return it == memberOf_.end() ? 0 : it->second;
}

std::vector<CharId> PartyCore::Members(PartyId p) const
{
    auto it = parties_.find(p);
    return it == parties_.end() ? std::vector<CharId>{} : it->second;
}

CharId PartyCore::Leader(PartyId p) const
{
    auto it = parties_.find(p);
    return it == parties_.end() || it->second.empty() ? 0 : it->second.front();
}

bool PartyCore::IsMember(PartyId p, CharId id) const { return p != 0 && PartyOf(id) == p; }

const PendingInvite* PartyCore::InviteFor(CharId target) const
{
    auto it = invites_.find(target);
    return it == invites_.end() ? nullptr : &it->second;
}

std::size_t PartyCore::PurgeExpired(int64_t nowMs)
{
    std::size_t n = 0;
    for (auto it = invites_.begin(); it != invites_.end();) {
        if (nowMs >= it->second.expiresAtMs) { it = invites_.erase(it); ++n; } else ++it;
    }
    return n;
}

void PartyCore::DropBrokenInvites(std::vector<uint32_t>& dropped)
{
    for (auto it = invites_.begin(); it != invites_.end();) {
        const PendingInvite& v = it->second;
        const bool broken = v.party == 0 || Leader(v.party) != v.inviter || PartyOf(v.target) != 0 || v.target == v.inviter;
        if (broken) { dropped.push_back(v.inviteId); it = invites_.erase(it); } else ++it;
    }
}

PartyId PartyCore::NewParty(CharId leader, std::vector<Event>& ev)
{
    const PartyId p = nextId_;
    nextId_ = (nextId_ == UINT32_MAX) ? 0 : nextId_ + 1;
    parties_[p] = { leader };
    memberOf_[leader] = p;
    ev.push_back({ EventKind::Joined, p, leader });
    ev.push_back({ EventKind::LeaderChanged, p, leader });
    return p;
}

Outcome PartyCore::Create(CharId actor)
{
    if (actor <= 0) return R(Result::InvalidId);
    if (PartyOf(actor) != 0) return R(Result::AlreadyInParty);
    if (parties_.size() >= cfg_.maxParties) return R(Result::CapReached);
    if (nextId_ == 0) return R(Result::IdsExhausted);
    Outcome o;
    NewParty(actor, o.events);
    DropBrokenInvites(o.droppedInvites);  // invites to the actor (now in a party)
    return o;
}

Outcome PartyCore::Invite(CharId inviter, CharId target, int64_t nowMs)
{
    // a. Every check that can refuse, before any mutation.
    if (inviter <= 0 || target <= 0) return R(Result::InvalidId);
    if (inviter == target) return R(Result::SelfTarget);
    const PartyId p = PartyOf(inviter);
    if (p != 0) {
        if (Leader(p) != inviter) return R(Result::NotLeader);
        if (parties_[p].size() >= kMaxPartySize) return R(Result::PartyFull);
    }
    if (PartyOf(target) != 0) return R(Result::TargetInParty);
    auto it = invites_.find(target);
    if (it != invites_.end() && nowMs < it->second.expiresAtMs) return R(Result::InvitePending);
    std::size_t live = 0;
    for (auto& [t, v] : invites_) if (nowMs < v.expiresAtMs) ++live;
    if (live >= cfg_.maxInvites) return R(Result::CapReached);
    if (nextInviteId_ == 0) return R(Result::IdsExhausted);
    if (p == 0) {
        if (parties_.size() >= cfg_.maxParties) return R(Result::CapReached);
        if (nextId_ == 0) return R(Result::IdsExhausted);
    }

    Outcome o;
    if (it != invites_.end()) { o.droppedInvites.push_back(it->second.inviteId); invites_.erase(it); }  // expired
    if (invites_.size() >= cfg_.maxInvites) {
        for (auto e = invites_.begin(); e != invites_.end();) {
            if (nowMs >= e->second.expiresAtMs) { o.droppedInvites.push_back(e->second.inviteId); e = invites_.erase(e); } else ++e;
        }
    }
    // b. Auto-create the inviter's party.
    PartyId party = p;
    if (party == 0) {
        party = NewParty(inviter, o.events);
        DropBrokenInvites(o.droppedInvites);  // invites to the inviter (now in a party)
    }
    // c. Record the invite.
    const uint32_t id = nextInviteId_;
    nextInviteId_ = (nextInviteId_ == UINT32_MAX) ? 0 : nextInviteId_ + 1;
    invites_[target] = PendingInvite{ id, inviter, target, party, nowMs + cfg_.inviteTtlMs };
    o.inviteId = id;
    return o;
}

Outcome PartyCore::Decline(CharId invitee, uint32_t inviteId, int64_t nowMs)
{
    if (invitee <= 0) return R(Result::InvalidId);
    auto it = invites_.find(invitee);
    if (it == invites_.end()) return R(Result::NoInvite);
    if (it->second.inviteId != inviteId) return R(Result::InviteMismatch);
    bool expired = nowMs >= it->second.expiresAtMs;
    invites_.erase(it);
    return R(expired ? Result::Expired : Result::Ok);
}

Outcome PartyCore::Accept(CharId invitee, uint32_t inviteId, int64_t nowMs)
{
    if (invitee <= 0) return R(Result::InvalidId);
    auto it = invites_.find(invitee);
    if (it == invites_.end()) return R(Result::NoInvite);
    if (it->second.inviteId != inviteId) return R(Result::InviteMismatch);
    const PendingInvite inv = it->second;
    if (nowMs >= inv.expiresAtMs) { invites_.erase(it); return R(Result::Expired); }
    // Defensive re-checks (such invites are dropped eagerly, so these should not trigger).
    if (PartyOf(invitee) != 0) { invites_.erase(it); return R(Result::TargetInParty); }
    if (inv.party == 0 || Leader(inv.party) != inv.inviter || inv.inviter == invitee) {
        invites_.erase(it);
        return R(Result::InviteStale);
    }
    auto& m = parties_[inv.party];
    if (m.size() >= kMaxPartySize) { invites_.erase(it); return R(Result::PartyFull); }
    invites_.erase(it);
    Outcome o;
    m.push_back(invitee);
    memberOf_[invitee] = inv.party;
    o.events.push_back({ EventKind::Joined, inv.party, invitee });
    DropBrokenInvites(o.droppedInvites);
    return o;
}

void PartyCore::RemoveMember(PartyId p, CharId who, EventKind why, std::vector<Event>& ev)
{
    auto& m = parties_[p];
    const bool wasLeader = m.front() == who;
    m.erase(std::find(m.begin(), m.end(), who));
    memberOf_.erase(who);
    ev.push_back({ why, p, who });
    if (m.empty()) {
        parties_.erase(p);
        ev.push_back({ EventKind::Disbanded, p, 0 });
    } else if (wasLeader) {
        ev.push_back({ EventKind::LeaderChanged, p, m.front() });
    }
}

Outcome PartyCore::Leave(CharId who)
{
    if (who <= 0) return R(Result::InvalidId);
    PartyId p = PartyOf(who);
    if (p == 0) return R(Result::NotMember);
    Outcome o;
    RemoveMember(p, who, EventKind::Left, o.events);
    DropBrokenInvites(o.droppedInvites);
    return o;
}

Outcome PartyCore::Kick(CharId leader, CharId target)
{
    if (leader <= 0 || target <= 0) return R(Result::InvalidId);
    PartyId p = PartyOf(leader);
    if (p == 0) return R(Result::NotMember);
    if (Leader(p) != leader) return R(Result::NotLeader);
    if (target == leader) return R(Result::SelfTarget);
    if (PartyOf(target) != p) return R(Result::NotMember);
    Outcome o;
    RemoveMember(p, target, EventKind::Kicked, o.events);
    DropBrokenInvites(o.droppedInvites);
    return o;
}

Outcome PartyCore::Delegate(CharId leader, CharId target)
{
    if (leader <= 0 || target <= 0) return R(Result::InvalidId);
    PartyId p = PartyOf(leader);
    if (p == 0) return R(Result::NotMember);
    if (Leader(p) != leader) return R(Result::NotLeader);
    if (target == leader) return R(Result::SelfTarget);
    if (PartyOf(target) != p) return R(Result::NotMember);
    Outcome o;
    auto& m = parties_[p];
    const auto t = std::find(m.begin(), m.end(), target);
    std::rotate(m.begin(), t, t + 1);  // target to the front, everyone else keeps relative order
    o.events.push_back({ EventKind::LeaderChanged, p, target });
    DropBrokenInvites(o.droppedInvites);  // the old leader's invites
    return o;
}

Outcome PartyCore::OnCharacterOffline(CharId who, int64_t /*nowMs*/)
{
    if (who <= 0) return R(Result::InvalidId);
    Outcome o;
    PartyId p = PartyOf(who);
    if (p != 0) RemoveMember(p, who, EventKind::Left, o.events);
    for (auto it = invites_.begin(); it != invites_.end();) {
        if (it->second.inviter == who || it->second.target == who) {
            o.droppedInvites.push_back(it->second.inviteId);
            it = invites_.erase(it);
        } else ++it;
    }
    DropBrokenInvites(o.droppedInvites);
    return o;
}

}  // namespace mmo::core::party
