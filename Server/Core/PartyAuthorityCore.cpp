#include "PartyAuthorityCore.h"

#include <algorithm>
#include <limits>

namespace mmo::core::partyauth {

namespace {
Outcome R(Result r)
{
    Outcome o;
    o.result = r;
    return o;
}
}  // namespace

// ---- reads ----

PartyId PartyAuthorityCore::PartyOf(CharId id) const
{
    auto it = memberOf_.find(id);
    return it == memberOf_.end() ? 0 : it->second;
}

const Party* PartyAuthorityCore::FindParty(PartyId p) const
{
    auto it = parties_.find(p);
    return it == parties_.end() ? nullptr : &it->second;
}

uint64_t PartyAuthorityCore::Generation(PartyId p) const
{
    const Party* x = FindParty(p);
    return x ? x->generation : 0;
}

uint64_t PartyAuthorityCore::EpochOf(CharId id) const
{
    const Party* x = FindParty(PartyOf(id));
    if (!x) return 0;
    for (const Member& m : x->members) if (m.id == id) return m.epoch;
    return 0;
}

CharId PartyAuthorityCore::Leader(PartyId p) const
{
    const Party* x = FindParty(p);
    return x ? x->members.front().id : 0;
}

std::vector<CharId> PartyAuthorityCore::Members(PartyId p) const
{
    std::vector<CharId> v;
    if (const Party* x = FindParty(p)) for (const Member& m : x->members) v.push_back(m.id);
    return v;
}

const PendingInvite* PartyAuthorityCore::InviteFor(CharId target) const
{
    auto it = invites_.find(target);
    return it == invites_.end() ? nullptr : &it->second;
}

const Presence* PartyAuthorityCore::PresenceOf(CharId id) const
{
    auto it = presence_.find(id);
    return it == presence_.end() ? nullptr : &it->second;
}

std::size_t PartyAuthorityCore::DedupeSize(CharId actor) const
{
    auto it = dedupe_.find(actor);
    std::size_t n = 0;
    if (it != dedupe_.end()) for (auto& kv : it->second) n += kv.second.entries.size();
    return n;
}

std::size_t PartyAuthorityCore::DedupeSessions(CharId actor) const
{
    auto it = dedupe_.find(actor);
    return it == dedupe_.end() ? 0 : it->second.size();
}

Config PartyAuthorityCore::Sanitize(Config c)
{
    if (c.inviteTtlMs < kMinInviteTtlMs) c.inviteTtlMs = kMinInviteTtlMs;
    if (c.inviteTtlMs > kMaxInviteTtlMs) c.inviteTtlMs = kMaxInviteTtlMs;
    return c;
}

bool PartyAuthorityCore::GenExhausted(PartyId p) const { return Generation(p) == std::numeric_limits<uint64_t>::max(); }

void PartyAuthorityCore::SetGenerationForTest(PartyId p, uint64_t g)
{
    auto it = parties_.find(p);
    if (it != parties_.end()) it->second.generation = g;
}

uint64_t PartyAuthorityCore::ActorGen(CharId actor) const { return Generation(PartyOf(actor)); }

// ---- helpers ----

template <class F> Outcome PartyAuthorityCore::Run(RequestIdentity rq, const RequestBody& body, F&& exec)
{
    if (rq.actor <= 0 || rq.sessionGeneration == 0 || rq.requestId == 0) return R(Result::InvalidId);
    auto at = dedupe_.find(rq.actor);
    if (at != dedupe_.end()) {
        auto st = at->second.find(rq.sessionGeneration);
        if (st != at->second.end()) {
            auto it = st->second.entries.find(rq.requestId);
            if (it != st->second.entries.end()) {
                if (!(it->second.body == body)) return R(Result::RequestConflict);
                Outcome o = it->second.outcome;
                o.replayed = true;
                return o;
            }
        }
    }
    const Presence* pr = PresenceOf(rq.actor);
    if (!pr || pr->sessionGeneration != rq.sessionGeneration) return R(Result::StaleSession);
    ActorDedupe& d = dedupe_[rq.actor][rq.sessionGeneration];
    if (rq.requestId <= d.highWater) return R(Result::RequestExpired);
    Outcome o = (body.expectedGeneration != ActorGen(rq.actor)) ? R(Result::StaleGeneration) : exec();
    d.highWater = rq.requestId;
    d.entries[rq.requestId] = DedupeEntry{ body, o };
    while (d.entries.size() > kDedupePerActor) d.entries.erase(d.entries.begin());
    return o;
}

Outcome PartyAuthorityCore::Done(PartyId p, Outcome o) const
{
    o.party = p;
    o.generation = Generation(p);
    return o;
}

void PartyAuthorityCore::DropBrokenInvites(std::vector<uint64_t>& dropped)
{
    for (auto it = invites_.begin(); it != invites_.end();) {
        const PendingInvite& v = it->second;
        const bool broken = Leader(v.party) != v.inviter || PartyOf(v.target) != 0 || v.target == v.inviter;
        if (broken) { dropped.push_back(v.inviteId); it = invites_.erase(it); } else ++it;
    }
}

// Caller has checked nextPartyId_ != 0, nextEpoch_ != 0 and the party cap.
void PartyAuthorityCore::NewParty(CharId leader, Outcome& o)
{
    const PartyId p = nextPartyId_;
    nextPartyId_ = (nextPartyId_ == std::numeric_limits<PartyId>::max()) ? 0 : nextPartyId_ + 1;
    parties_[p] = Party{ {}, 0 };
    AddMember(p, leader, o);
}

// Caller has checked nextEpoch_ != 0 and the size cap.
void PartyAuthorityCore::AddMember(PartyId p, CharId who, Outcome& o)
{
    const uint64_t e = nextEpoch_;
    nextEpoch_ = (nextEpoch_ == std::numeric_limits<uint64_t>::max()) ? 0 : nextEpoch_ + 1;
    Party& x = parties_[p];
    x.members.push_back({ who, e });
    ++x.generation;
    memberOf_[who] = p;
    o.epoch = e;
}

void PartyAuthorityCore::RemoveMember(PartyId p, CharId who)
{
    Party& x = parties_[p];
    x.members.erase(std::find_if(x.members.begin(), x.members.end(), [&](const Member& m) { return m.id == who; }));
    memberOf_.erase(who);
    if (x.members.empty()) parties_.erase(p);
    else ++x.generation;  // a leader handover is part of the same change
}

// ---- mutations ----

Outcome PartyAuthorityCore::Create(RequestIdentity rq, uint64_t expectedGeneration)
{
    return Run(rq, RequestBody{ Op::Create, 0, 0, expectedGeneration }, [&]() -> Outcome {
        const CharId a = rq.actor;
        if (PartyOf(a) != 0) return R(Result::AlreadyInParty);
        if (parties_.size() >= cfg_.maxParties) return R(Result::CapReached);
        if (nextPartyId_ == 0 || nextEpoch_ == 0) return R(Result::IdsExhausted);
        Outcome o;
        NewParty(a, o);
        DropBrokenInvites(o.droppedInvites);  // invites to the actor
        return Done(PartyOf(a), o);
    });
}

Outcome PartyAuthorityCore::Invite(RequestIdentity rq, uint64_t expectedGeneration, CharId target, int64_t nowMs)
{
    return Run(rq, RequestBody{ Op::Invite, target, 0, expectedGeneration }, [&]() -> Outcome {
        const CharId inviter = rq.actor;
        if (target <= 0) return R(Result::InvalidId);
        if (nowMs < 0 || nowMs > std::numeric_limits<int64_t>::max() - cfg_.inviteTtlMs) return R(Result::InvalidTime);
        if (inviter == target) return R(Result::SelfTarget);
        const PartyId p = PartyOf(inviter);
        if (p != 0) {
            if (Leader(p) != inviter) return R(Result::NotLeader);
            // (an existing party's generation is not bumped by an invite, so no generation guard here)
            if (parties_[p].members.size() >= kMaxPartySize) return R(Result::PartyFull);
        }
        if (PartyOf(target) != 0) return R(Result::TargetInParty);
        auto it = invites_.find(target);
        if (it != invites_.end() && nowMs < it->second.expiresAtMs) return R(Result::InvitePending);
        std::size_t live = 0;
        for (auto& kv : invites_) if (nowMs < kv.second.expiresAtMs) ++live;
        if (live >= cfg_.maxInvites) return R(Result::CapReached);
        if (nextInviteId_ == 0) return R(Result::IdsExhausted);
        if (p == 0) {
            if (parties_.size() >= cfg_.maxParties) return R(Result::CapReached);
            if (nextPartyId_ == 0 || nextEpoch_ == 0) return R(Result::IdsExhausted);
        }

        Outcome o;
        if (it != invites_.end()) { o.droppedInvites.push_back(it->second.inviteId); invites_.erase(it); }
        if (invites_.size() >= cfg_.maxInvites) {
            for (auto e = invites_.begin(); e != invites_.end();) {
                if (nowMs >= e->second.expiresAtMs) { o.droppedInvites.push_back(e->second.inviteId); e = invites_.erase(e); }
                else ++e;
            }
        }
        PartyId party = p;
        if (party == 0) {
            NewParty(inviter, o);
            party = PartyOf(inviter);
            DropBrokenInvites(o.droppedInvites);
        }
        const uint64_t id = nextInviteId_;
        nextInviteId_ = (nextInviteId_ == std::numeric_limits<uint64_t>::max()) ? 0 : nextInviteId_ + 1;
        invites_[target] = PendingInvite{ id, inviter, target, party, nowMs + cfg_.inviteTtlMs };
        o.inviteId = id;
        return Done(party, o);
    });
}

Outcome PartyAuthorityCore::Decline(RequestIdentity rq, uint64_t expectedGeneration, uint64_t inviteId, int64_t nowMs)
{
    return Run(rq, RequestBody{ Op::Decline, 0, inviteId, expectedGeneration }, [&]() -> Outcome {
        auto it = invites_.find(rq.actor);
        if (it == invites_.end()) return R(Result::NoInvite);
        if (it->second.inviteId != inviteId) return R(Result::InviteMismatch);
        const bool expired = nowMs >= it->second.expiresAtMs;
        invites_.erase(it);
        return R(expired ? Result::Expired : Result::Ok);
    });
}

Outcome PartyAuthorityCore::Accept(RequestIdentity rq, uint64_t expectedGeneration, uint64_t inviteId, int64_t nowMs)
{
    return Run(rq, RequestBody{ Op::Accept, 0, inviteId, expectedGeneration }, [&]() -> Outcome {
        const CharId invitee = rq.actor;
        auto it = invites_.find(invitee);
        if (it == invites_.end()) return R(Result::NoInvite);
        if (it->second.inviteId != inviteId) return R(Result::InviteMismatch);
        const PendingInvite inv = it->second;
        if (nowMs >= inv.expiresAtMs) { invites_.erase(it); return R(Result::Expired); }
        if (PartyOf(invitee) != 0) { invites_.erase(it); return R(Result::TargetInParty); }
        if (Leader(inv.party) != inv.inviter || inv.inviter == invitee) { invites_.erase(it); return R(Result::InviteStale); }
        if (parties_[inv.party].members.size() >= kMaxPartySize) { invites_.erase(it); return R(Result::PartyFull); }
        if (nextEpoch_ == 0 || GenExhausted(inv.party)) return R(Result::IdsExhausted);  // invite kept: a later id reset could still honour it
        invites_.erase(it);
        Outcome o;
        AddMember(inv.party, invitee, o);
        DropBrokenInvites(o.droppedInvites);
        return Done(inv.party, o);
    });
}

Outcome PartyAuthorityCore::Leave(RequestIdentity rq, uint64_t expectedGeneration)
{
    return Run(rq, RequestBody{ Op::Leave, 0, 0, expectedGeneration }, [&]() -> Outcome {
        const PartyId p = PartyOf(rq.actor);
        if (p == 0) return R(Result::NotMember);
        if (GenExhausted(p)) return R(Result::IdsExhausted);
        Outcome o;
        RemoveMember(p, rq.actor);
        DropBrokenInvites(o.droppedInvites);
        return Done(p, o);
    });
}

Outcome PartyAuthorityCore::Kick(RequestIdentity rq, uint64_t expectedGeneration, CharId target)
{
    return Run(rq, RequestBody{ Op::Kick, target, 0, expectedGeneration }, [&]() -> Outcome {
        const CharId leader = rq.actor;
        if (target <= 0) return R(Result::InvalidId);
        const PartyId p = PartyOf(leader);
        if (p == 0) return R(Result::NotMember);
        if (Leader(p) != leader) return R(Result::NotLeader);
        if (target == leader) return R(Result::SelfTarget);
        if (PartyOf(target) != p) return R(Result::NotMember);
        if (GenExhausted(p)) return R(Result::IdsExhausted);
        Outcome o;
        RemoveMember(p, target);
        DropBrokenInvites(o.droppedInvites);
        return Done(p, o);
    });
}

Outcome PartyAuthorityCore::Delegate(RequestIdentity rq, uint64_t expectedGeneration, CharId target)
{
    return Run(rq, RequestBody{ Op::Delegate, target, 0, expectedGeneration }, [&]() -> Outcome {
        const CharId leader = rq.actor;
        if (target <= 0) return R(Result::InvalidId);
        const PartyId p = PartyOf(leader);
        if (p == 0) return R(Result::NotMember);
        if (Leader(p) != leader) return R(Result::NotLeader);
        if (target == leader) return R(Result::SelfTarget);
        if (PartyOf(target) != p) return R(Result::NotMember);
        if (GenExhausted(p)) return R(Result::IdsExhausted);
        Party& x = parties_[p];
        auto t = std::find_if(x.members.begin(), x.members.end(), [&](const Member& m) { return m.id == target; });
        std::rotate(x.members.begin(), t, t + 1);
        ++x.generation;
        Outcome o;
        DropBrokenInvites(o.droppedInvites);  // the old leader's invites
        return Done(p, o);
    });
}

// ---- presence and authorization ----

Result PartyAuthorityCore::FinalizePresence(CharId who, uint32_t node, uint64_t boot, uint64_t sessionGeneration)
{
    if (who <= 0) return Result::InvalidId;
    auto it = presence_.find(who);
    const uint64_t cur = it == presence_.end() ? 0 : it->second.sessionGeneration;
    if (sessionGeneration <= cur) return Result::StaleSession;
    presence_[who] = Presence{ node, boot, sessionGeneration };
    auto d = dedupe_.find(who);
    if (d != dedupe_.end()) {  // retention follows presence: keep only the new and the immediately previous session
        for (auto s = d->second.begin(); s != d->second.end();) {
            if (s->first == sessionGeneration || (cur != 0 && s->first == cur)) ++s; else s = d->second.erase(s);
        }
        if (d->second.empty()) dedupe_.erase(d);
    }
    return Result::Ok;
}

Result PartyAuthorityCore::AuthorizeDelivery(const Grant& g) const
{
    if (g.sender.id <= 0 || g.recipient.id <= 0 || g.party <= 0) return Result::InvalidId;
    const Party* x = FindParty(g.party);
    if (!x) return Result::NoSuchParty;
    if (PartyOf(g.sender.id) != g.party) return Result::SenderNotMember;
    if (PartyOf(g.recipient.id) != g.party) return Result::RecipientNotMember;
    if (g.sender.membershipEpoch != EpochOf(g.sender.id)) return Result::SenderEpochMismatch;
    if (g.recipient.membershipEpoch != EpochOf(g.recipient.id)) return Result::RecipientEpochMismatch;
    if (g.partyGeneration != x->generation) return Result::StaleGeneration;
    const Presence* ps = PresenceOf(g.sender.id);
    const Presence* pr = PresenceOf(g.recipient.id);
    if (!ps || !pr) return Result::NoPresence;
    if (ps->sessionGeneration != g.sender.sessionGeneration) return Result::SessionMismatch;
    if (pr->sessionGeneration != g.recipient.sessionGeneration) return Result::SessionMismatch;
    return Result::Ok;
}

Grant PartyAuthorityCore::CurrentGrant(CharId sender, CharId recipient) const
{
    Grant g;
    g.party = PartyOf(sender);
    g.partyGeneration = Generation(g.party);
    auto fill = [&](GrantParty& e, CharId id) {
        e.id = id;
        e.membershipEpoch = EpochOf(id);
        const Presence* p = PresenceOf(id);
        e.sessionGeneration = p ? p->sessionGeneration : 0;
    };
    fill(g.sender, sender);
    fill(g.recipient, recipient);
    return g;
}

}  // namespace mmo::core::partyauth
