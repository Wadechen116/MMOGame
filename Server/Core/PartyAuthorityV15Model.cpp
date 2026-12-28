#include "PartyAuthorityV15Model.h"

#include <algorithm>
#include <limits>

namespace mmo::core::partyauth::v15 {

namespace {
constexpr uint64_t kU64Max = std::numeric_limits<uint64_t>::max();
constexpr int64_t kI64Max = std::numeric_limits<int64_t>::max();

// Checked fixture deadline: now + d without signed overflow (d >= 1 at every call site). False = would overflow.
bool AddDeadline(int64_t now, int64_t d, int64_t& out)
{
    if (d < 0 || now > kI64Max - d) return false;
    out = now + d;
    return true;
}

Outcome R(Result r)
{
    Outcome o;
    o.result = r;
    return o;
}

void Tombstone(PresenceRow& p)
{
    p.state = PresenceState::Tombstone;
    p.node = p.boot = p.leaseEpoch = 0;
    p.offlineSinceDbMs = 0;
    p.logoutIntent = false;  // presenceSeq and sessionGen are kept (inert)
}

bool BindingLive(const State& w, const PresenceRow& p, CharId c, int64_t now)
{
    auto l = w.leases.find(c);
    return l != w.leases.end() && l->second.ownerNode == p.node && l->second.ownerBoot == p.boot &&
           l->second.epoch == p.leaseEpoch && l->second.expiresDbMs > now;
}

uint64_t EpochIn(const State& w, PartyId p, CharId c)
{
    auto it = w.parties.find(p);
    if (it == w.parties.end()) return 0;
    for (const Member& m : it->second.party.members) if (m.id == c) return m.epoch;
    return 0;
}

PresenceReceipt Canonical(const PresenceReceipt& r)
{
    if (r.result == Result::Ok) return r;
    PresenceReceipt c;
    c.result = r.result;
    return c;
}
}  // namespace

int64_t ClampGraceMs(int64_t ms) { return ms < kMinGraceMs ? kMinGraceMs : (ms > kMaxGraceMs ? kMaxGraceMs : ms); }

bool ValidReceipt(const PresenceReceipt& r)
{
    if (r.result != Result::Ok) return r.presenceSeq == 0 && !r.replayed && !r.graceExpiredLeave;
    return r.presenceSeq > 0 && !(r.replayed && r.graceExpiredLeave);
}

bool ValidGrantDecision(const BoundGrantDecision& d, CharId sender, CharId recipient)
{
    if (d.result != Result::Ok) return d.grant == BoundGrant{};
    const BoundGrant& g = d.grant;
    auto side = [](const BoundGrantParty& s) {
        return s.id > 0 && s.membershipEpoch != 0 && s.node != 0 && s.boot != 0 && s.leaseEpoch != 0 && s.presenceSeq != 0;
    };
    return g.party > 0 && g.partyGeneration > 0 && side(g.sender) && side(g.recipient) && g.sender.id == sender &&
           g.recipient.id == recipient;
}

// ---- transaction scaffolding ----

struct PartyAuthorityV15Model::Fc {
    int64_t nowD = 0;
    bool fenceActor = false;
    CharId actor = 0;
    PeerIdentity owner;
    uint64_t epoch = 0;
    CharId delegateTarget = 0;
    bool checkFinalizeBy = false;
    int64_t finalizeBy = 0;
    std::vector<CharId> winners;
    std::vector<int64_t> graceDeadlines;
};

struct PartyAuthorityV15Model::Plan {
    PartyId party = 0;
    std::vector<CharId> members;
    std::set<uint64_t> nodes;  // locked L1 set
    std::set<CharId> ps;       // locked L2/L3/L4 set
};

PartyAuthorityV15Model::PartyAuthorityV15Model(IDbClock& clock, IElectionEntropy& entropy, ModelConfig cfg)
    : clock_(clock), entropy_(entropy), cfg_(cfg)
{
    cfg_.party = PartyAuthorityCore(cfg.party).GetConfig();  // the Core's own clamp of inviteTtlMs
    cfg_.graceMs = ClampGraceMs(cfg.graceMs);
    if (cfg_.leaseTtlMs < 1) cfg_.leaseTtlMs = 1;
}

PartyAuthorityV15Model::Plan PartyAuthorityV15Model::MakePlan(CharId actor, PeerIdentity peer) const
{
    Plan pl;
    pl.party = PartyOfIn(st_, actor);
    pl.nodes.insert(peer.node);
    pl.ps.insert(actor);
    if (auto it = st_.parties.find(pl.party); it != st_.parties.end())
        for (const Member& m : it->second.party.members) { pl.members.push_back(m.id); pl.ps.insert(m.id); }
    for (CharId c : pl.ps)
        if (auto p = st_.presence.find(c); p != st_.presence.end() && p->second.node != 0) pl.nodes.insert(p->second.node);
    return pl;
}

bool PartyAuthorityV15Model::PlanHolds(const Plan& pl, const State& w, CharId actor) const
{
    const PartyId p = PartyOfIn(w, actor);
    if (p != pl.party) return false;
    std::vector<CharId> members;
    std::set<CharId> ps{ actor };
    if (auto it = w.parties.find(p); it != w.parties.end())
        for (const Member& m : it->second.party.members) { members.push_back(m.id); ps.insert(m.id); }
    if (members != pl.members) return false;
    for (CharId c : ps) {
        if (!pl.ps.count(c)) return false;
        auto pr = w.presence.find(c);
        if (pr != w.presence.end() && pr->second.node != 0 && !pl.nodes.count(pr->second.node)) return false;
    }
    return true;
}

template <class T, class Body>
PaResult<T> PartyAuthorityV15Model::RunTx(CharId actor, PeerIdentity peer, bool plan, Body&& body)
{
    lastAttempts_ = 0;
    for (int a = 0; a < kMaxAttempts; ++a) {
        lastAttempts_ = a + 1;
        Plan pl;
        if (plan) {
            pl = MakePlan(actor, peer);
            if (planHook_) planHook_(a);
        }
        State w = st_;  // all locks taken; every write goes to this private copy
        if (plan && !PlanHolds(pl, w, actor)) continue;
        T value{};
        const Flow f = body(w, value);
        switch (f) {
        case Flow::Commit: st_ = std::move(w); return { Status::Ok, value };
        case Flow::Rollback: return { Status::Ok, value };
        case Flow::Restart: continue;
        case Flow::Io: return { Status::Io, T{} };
        }
    }
    return { Status::Io, T{} };
}

// ---- pure helpers on a working state ----

PartyId PartyAuthorityV15Model::PartyOfIn(const State& w, CharId c)
{
    auto it = w.memberOf.find(c);
    return it == w.memberOf.end() ? 0 : it->second;
}

bool PartyAuthorityV15Model::NodeAllowed(const State& w, uint64_t node, uint64_t boot, uint8_t role)
{
    if (node == 0 || boot == 0) return false;
    auto r = w.registry.find(node);
    auto p = w.policy.find(node);
    return r != w.registry.end() && p != w.policy.end() && r->second.activeBoot == boot && r->second.role == role &&
           r->second.registrationEpoch != 0 && p->second.enabled && p->second.role == role;
}

Result PartyAuthorityV15Model::CheckFence(const State& w, CharId c, PeerIdentity owner, uint64_t epoch, int64_t now)
{
    auto l = w.leases.find(c);
    if (l == w.leases.end() || l->second.ownerNode != owner.node || l->second.ownerBoot != owner.boot ||
        l->second.epoch != epoch)
        return kLeaseNotOwner;
    if (l->second.expiresDbMs <= now) return kLeaseExpired;
    return Result::Ok;
}

bool PartyAuthorityV15Model::EligibleIn(const State& w, CharId c, int64_t now)
{
    auto p = w.presence.find(c);
    if (p == w.presence.end() || p->second.state != PresenceState::Online || p->second.logoutIntent) return false;
    return BindingLive(w, p->second, c, now) && NodeAllowed(w, p->second.node, p->second.boot, kRoleMap) &&
           w.characters.count(c) != 0;
}

void PartyAuthorityV15Model::W1(LeaseRow& l, int64_t now)
{
    if (l.partyEpoch != 0 && l.epoch == l.partyEpoch && l.partyEndDbMs == 0 && l.expiresDbMs > 0)
        l.partyEndDbMs = std::min(l.expiresDbMs, now);
}

// I-LEAD (R-39 Phase 0): a non-pending leader is a current member within grace (presence not a tombstone).
bool PartyAuthorityV15Model::ILead(const State& w, PartyId p, bool requireOnline)
{
    auto it = w.parties.find(p);
    if (it == w.parties.end()) return true;
    const PartyRow& r = it->second;
    if (r.party.members.empty()) return false;
    if (r.pendingElection) return true;
    const CharId l = r.party.members.front().id;
    auto m = w.memberOf.find(l);
    if (m == w.memberOf.end() || m->second != p) return false;
    auto pr = w.presence.find(l);
    if (pr == w.presence.end() || pr->second.state == PresenceState::Tombstone) return false;
    return !requireOnline || pr->second.state == PresenceState::Online;
}

bool PartyAuthorityV15Model::ILeadAll(const State& w) const
{
    const bool online = cfg_.mutantForTest == LeaderGraceMutant::ILeadRequiresOnline;
    for (auto& kv : w.parties) if (!ILead(w, kv.first, online)) return false;
    return true;
}

// GEN-1 / GEN-2: one +1 per changed party; a deletion counts as a change; at UINT64_MAX the op must not commit.
bool PartyAuthorityV15Model::ApplyGen(State& w, const std::map<PartyId, PartyRow>& s0)
{
    for (auto& kv : s0) {
        auto it = w.parties.find(kv.first);
        const bool changed = it == w.parties.end() || !(it->second.party.members == kv.second.party.members) ||
                             it->second.pendingElection != kv.second.pendingElection;
        if (!changed) continue;
        if (kv.second.party.generation == kU64Max) return false;
        if (it != w.parties.end()) it->second.party.generation = kv.second.party.generation + 1;
    }
    return true;
}

void PartyAuthorityV15Model::DropBrokenInvites(State& w, std::vector<uint64_t>& dropped)
{
    for (auto it = w.invites.begin(); it != w.invites.end();) {
        const PendingInvite& v = it->second;
        auto p = w.parties.find(v.party);
        const CharId leader = p == w.parties.end() ? 0 : p->second.party.members.front().id;
        const bool broken = leader != v.inviter || PartyOfIn(w, v.target) != 0 || v.target == v.inviter;
        if (broken) { dropped.push_back(v.inviteId); it = w.invites.erase(it); } else ++it;
    }
}

void PartyAuthorityV15Model::Retain(State& w, CharId c, uint64_t newSeq, uint64_t oldSeq)
{
    auto d = w.dedupe.find(c);
    if (d == w.dedupe.end()) return;
    for (auto s = d->second.begin(); s != d->second.end();) {
        if (s->first == newSeq || (oldSeq != 0 && s->first == oldSeq)) ++s; else s = d->second.erase(s);
    }
    if (d->second.empty()) w.dedupe.erase(d);
}

int64_t PartyAuthorityV15Model::Deadline(int64_t origin) const
{
    return origin > kI64Max - cfg_.graceMs ? kI64Max : origin + cfg_.graceMs;
}

// §9.3 for an online presence (binding B).
OriginResult PartyAuthorityV15Model::OriginIn(const State& w, CharId c, int64_t now)
{
    OriginResult o;
    auto pi = w.presence.find(c);
    if (pi == w.presence.end() || pi->second.state != PresenceState::Online) return o;
    const PresenceRow& P = pi->second;
    const TicketRow* t = nullptr;
    for (auto& kv : w.tickets) {
        const TicketRow& x = kv.second;
        if (x.character == c && x.sourceNode == P.node && x.sourceBoot == P.boot && x.sourceEpoch == P.leaseEpoch) {
            if (t) return o;  // more than one: integrity
            t = &x;
        }
    }
    if (t) {
        const int64_t h = t->finalizeByDbMs != 0 ? t->finalizeByDbMs : t->expiresDbMs;
        if ((t->state == TicketState::Issued || t->state == TicketState::Claimed) && now < h) {
            o.kind = OriginKind::InFlight;
            o.h = h;
            return o;
        }
        o.kind = OriginKind::Origin;
        if (t->state == TicketState::Finalized) o.origin = t->endedDbMs;
        else o.origin = std::min(h, t->endedDbMs == 0 ? kI64Max : t->endedDbMs);
        if (o.origin <= 0) o.kind = OriginKind::Integrity;
        return o;
    }
    auto l = w.leases.find(c);
    if (l == w.leases.end() || l->second.partyEpoch != P.leaseEpoch) return o;  // I-PB broken
    const LeaseRow& L = l->second;
    const bool same = L.epoch == P.leaseEpoch && L.ownerNode == P.node && L.ownerBoot == P.boot;
    if (same && L.expiresDbMs > now) { o.kind = OriginKind::Live; return o; }
    if (L.partyEndDbMs != 0) { o.kind = OriginKind::Origin; o.origin = L.partyEndDbMs; return o; }
    if (same && L.expiresDbMs > 0) { o.kind = OriginKind::Origin; o.origin = L.expiresDbMs; return o; }
    return o;  // violates I-PB / I-END4
}

// §9.5 election; false = Io (entropy failure or 16 rejections).
namespace {
void DropPartyInvites(State& w, PartyId p, std::vector<uint64_t>& dropped)
{
    for (auto it = w.invites.begin(); it != w.invites.end();) {
        if (it->second.party == p) { dropped.push_back(it->second.inviteId); it = w.invites.erase(it); } else ++it;
    }
}
}  // namespace

// R-39 Phase 0 heir filter. Online (not a logout intent): a live binding (or a transfer in flight) is within grace
// with no deadline yet (d = 0); a binding that already ended (lease expired = crash, or a ticket ended) has the
// §9.3 derived origin, so its grace runs from there: within while origin + grace > now (d = that deadline; rc5blockers
// issue 2, user rule "a crash gets the 5 min grace from the lease loss"). Offline/Unbound: within grace while
// offlineSince + grace > now (d = that deadline). Tombstone / no row: not.
bool PartyAuthorityV15Model::WithinGraceIn(const State& w, CharId c, int64_t now, int64_t& d) const
{
    d = 0;
    auto pi = w.presence.find(c);
    if (pi == w.presence.end()) return false;
    const PresenceRow& P = pi->second;
    if (P.state == PresenceState::Online) {
        if (P.logoutIntent) return false;
        if (cfg_.mutantForTest == LeaderGraceMutant::StaleOnlineNoOrigin) return true;
        const OriginResult o = OriginIn(w, c, now);
        if (o.kind != OriginKind::Origin) return true;  // Live / InFlight (Integrity: unchanged, never a deadline)
        d = Deadline(o.origin);
        return now < d;
    }
    if (P.state != PresenceState::Offline && P.state != PresenceState::Unbound) return false;
    d = Deadline(P.offlineSinceDbMs);
    return now < d;
}

bool PartyAuthorityV15Model::Elect(State& w, PartyId p, CharId departing, int64_t now, Fc& fc,
                                   std::vector<uint64_t>& dropped, bool graceExpiry)
{
    PartyRow& pr = w.parties[p];
    std::vector<CharId> e;
    for (const Member& m : pr.party.members) if (m.id != departing && EligibleIn(w, m.id, now)) e.push_back(m.id);
    if (e.empty() && graceExpiry) {
        // R-39 Phase 0: nobody online -> the earliest-joined remaining member (smallest membership epoch) STILL
        // WITHIN ITS OWN GRACE leads (Online presence, or Offline/Unbound with origin + grace > now; a member whose
        // grace already expired but is not swept yet is skipped, Codex review 2026-12-28). Its deadline joins the
        // FC grace checks. Nobody within grace -> the party is deleted (the expired members are gone). It is not a
        // §9.5 winner: it need not be eligible at now_f (no fc.winners entry).
        const bool filter = cfg_.mutantForTest != LeaderGraceMutant::NoGraceFilterAtExpiry;
        auto t = pr.party.members.end();
        int64_t td = 0;
        for (auto it = pr.party.members.begin(); it != pr.party.members.end(); ++it) {
            if (it->id == departing) continue;
            int64_t d = 0;
            if (filter && !WithinGraceIn(w, it->id, now, d)) continue;
            if (t == pr.party.members.end() || it->epoch < t->epoch) { t = it; td = d; }
        }
        if (t == pr.party.members.end()) {
            for (const Member& m : pr.party.members) w.memberOf.erase(m.id);
            w.parties.erase(p);  // every remaining member's grace has expired: disband (invites: DropBrokenInvites)
            return true;
        }
        if (td != 0) fc.graceDeadlines.push_back(td);
        std::rotate(pr.party.members.begin(), t, t + 1);
        pr.pendingElection = false;
        DropPartyInvites(w, p, dropped);
        DropBrokenInvites(w, dropped);
        return true;
    }
    if (e.empty()) { pr.pendingElection = true; return true; }
    const uint64_t n = e.size();
    const uint64_t rem = (uint64_t(0) - n) % n;  // 2^64 mod n
    for (int i = 0; i < kMaxDraws; ++i) {
        uint64_t r = 0;
        if (!entropy_.Next64(r)) return false;
        if (r > kU64Max - rem) continue;  // rejected (bias region)
        const CharId winner = e[static_cast<std::size_t>(r % n)];
        auto t = std::find_if(pr.party.members.begin(), pr.party.members.end(), [&](const Member& m) { return m.id == winner; });
        std::rotate(pr.party.members.begin(), t, t + 1);
        pr.pendingElection = false;
        // Choice: an election ends the previous leadership term; every invite of this party is dropped, even when
        // the winner is the same structural Members[0] (pending re-elect).
        DropPartyInvites(w, p, dropped);
        DropBrokenInvites(w, dropped);
        fc.winners.push_back(winner);
        return true;
    }
    return false;
}

// A member goes offline (R-39 Phase 0): membership and leadership are kept for the grace period. Only the
// HandoffOnOffline test mutant restores the old "elect a successor when the leader goes offline".
bool PartyAuthorityV15Model::OnOffline(State& w, CharId who, int64_t now, Fc& fc, std::vector<uint64_t>& dropped)
{
    if (cfg_.mutantForTest != LeaderGraceMutant::HandoffOnOffline) return true;
    const PartyId p = PartyOfIn(w, who);
    if (p == 0) return true;
    const PartyRow& pr = w.parties[p];
    if (pr.pendingElection || pr.party.members.front().id != who) return true;
    return Elect(w, p, who, now, fc, dropped);
}

bool PartyAuthorityV15Model::LeaveParty(State& w, CharId who, int64_t now, Fc& fc, std::vector<uint64_t>& dropped,
                                        PartyId* partyOut, bool graceExpiry)
{
    const PartyId p = PartyOfIn(w, who);
    if (partyOut) *partyOut = p;
    if (p == 0) return true;
    PartyRow& pr = w.parties[p];
    const bool wasLeader = !pr.pendingElection && pr.party.members.front().id == who;
    pr.party.members.erase(std::find_if(pr.party.members.begin(), pr.party.members.end(),
                                        [&](const Member& m) { return m.id == who; }));
    w.memberOf.erase(who);
    if (pr.party.members.empty()) {
        w.parties.erase(p);
    } else if (wasLeader && !(graceExpiry && cfg_.mutantForTest == LeaderGraceMutant::NoExpiryHandoff)) {
        if (!Elect(w, p, who, now, fc, dropped, graceExpiry)) return false;
    }
    DropBrokenInvites(w, dropped);
    return true;
}

// §9.4 steps 1-3 for a finalize whose stored presence is not the claimed live binding.
PartyAuthorityV15Model::Flow PartyAuthorityV15Model::Reconnect(State& w, CharId who, int64_t now, Fc& fc,
                                                               bool& graceExpiredLeave, Result& refusal)
{
    auto it = w.presence.find(who);
    if (it == w.presence.end()) return PartyOfIn(w, who) != 0 ? Flow::Io : Flow::Commit;
    const PartyId p = PartyOfIn(w, who);
    std::vector<uint64_t> dropped;
    if (it->second.state == PresenceState::Online) {
        if (it->second.logoutIntent) {
            if (p != 0) return Flow::Io;  // a logout intent always left the party
            Tombstone(it->second);
            return Flow::Commit;
        }
        const OriginResult o = OriginIn(w, who, now);
        if (o.kind == OriginKind::InFlight) { refusal = kBindingMismatch; return Flow::Rollback; }  // choice
        if (o.kind != OriginKind::Origin) return Flow::Io;  // Live cannot pass P3 on another binding; Integrity
        if (p == 0) { Tombstone(it->second); return Flow::Commit; }
        if (!OnOffline(w, who, now, fc, dropped)) return Flow::Io;
        PresenceRow& P = w.presence[who];
        P.state = PresenceState::Offline;
        P.offlineSinceDbMs = o.origin;
    }
    PresenceRow& P = w.presence[who];
    if (P.state == PresenceState::Offline || P.state == PresenceState::Unbound) {
        if (p == 0) { Tombstone(P); return Flow::Commit; }
        const int64_t d = Deadline(P.offlineSinceDbMs);
        if (d <= now) {
            if (!LeaveParty(w, who, now, fc, dropped, nullptr, true)) return Flow::Io;
            Tombstone(w.presence[who]);
            graceExpiredLeave = true;
        } else {
            fc.graceDeadlines.push_back(d);
        }
    }
    return Flow::Commit;
}

PartyAuthorityV15Model::Flow PartyAuthorityV15Model::CheckFc(const State& w, const Fc& fc, int64_t nowF,
                                                             Result& refusal) const
{
    if (nowF < fc.nowD) return Flow::Io;  // DB-clock assumption violated: fail closed
    if (fc.fenceActor) {
        const Result r = CheckFence(w, fc.actor, fc.owner, fc.epoch, nowF);
        if (r != Result::Ok) { refusal = r; return Flow::Rollback; }
    }
    if (fc.delegateTarget != 0 && !EligibleIn(w, fc.delegateTarget, nowF)) { refusal = kTargetUnbound; return Flow::Rollback; }
    if (fc.checkFinalizeBy && !(nowF < fc.finalizeBy)) { refusal = kTransferDeadline; return Flow::Rollback; }
    for (CharId c : fc.winners) if (!EligibleIn(w, c, nowF)) return Flow::Restart;
    for (int64_t d : fc.graceDeadlines) if (!(nowF < d)) return Flow::Restart;
    return Flow::Commit;
}

// ---- reads ----

PartyId PartyAuthorityV15Model::PartyOf(CharId c) const { return PartyOfIn(st_, c); }
const PartyRow* PartyAuthorityV15Model::FindParty(PartyId p) const
{
    auto it = st_.parties.find(p);
    return it == st_.parties.end() ? nullptr : &it->second;
}
uint64_t PartyAuthorityV15Model::Generation(PartyId p) const
{
    const PartyRow* r = FindParty(p);
    return r ? r->party.generation : 0;
}
bool PartyAuthorityV15Model::PendingElection(PartyId p) const
{
    const PartyRow* r = FindParty(p);
    return r && r->pendingElection;
}
CharId PartyAuthorityV15Model::Leader(PartyId p) const
{
    const PartyRow* r = FindParty(p);
    return r ? r->party.members.front().id : 0;
}
const PresenceRow* PartyAuthorityV15Model::PresenceOf(CharId c) const
{
    auto it = st_.presence.find(c);
    return it == st_.presence.end() ? nullptr : &it->second;
}
const LeaseRow* PartyAuthorityV15Model::LeaseOf(CharId c) const
{
    auto it = st_.leases.find(c);
    return it == st_.leases.end() ? nullptr : &it->second;
}
const TicketRow* PartyAuthorityV15Model::Ticket(uint64_t id) const
{
    auto it = st_.tickets.find(id);
    return it == st_.tickets.end() ? nullptr : &it->second;
}
const PendingInvite* PartyAuthorityV15Model::InviteFor(CharId t) const
{
    auto it = st_.invites.find(t);
    return it == st_.invites.end() ? nullptr : &it->second;
}
std::size_t PartyAuthorityV15Model::DedupeSize(CharId a) const
{
    std::size_t n = 0;
    if (auto it = st_.dedupe.find(a); it != st_.dedupe.end()) for (auto& kv : it->second) n += kv.second.entries.size();
    return n;
}
std::size_t PartyAuthorityV15Model::DedupeSessions(CharId a) const
{
    auto it = st_.dedupe.find(a);
    return it == st_.dedupe.end() ? 0 : it->second.size();
}
OriginResult PartyAuthorityV15Model::ComputeOrigin(CharId c, int64_t now) const { return OriginIn(st_, c, now); }
bool PartyAuthorityV15Model::Eligible(CharId c, int64_t now) const { return EligibleIn(st_, c, now); }
void PartyAuthorityV15Model::SetGenerationForTest(PartyId p, uint64_t g)
{
    if (auto it = st_.parties.find(p); it != st_.parties.end()) it->second.party.generation = g;
}

// ---- context fixtures (legacy lease writers with the W1 marker) ----

void PartyAuthorityV15Model::RegisterNode(uint64_t node, uint64_t boot, uint8_t role)
{
    RegistryRow& r = st_.registry[node];
    if (r.activeBoot != 0 && r.activeBoot != boot) RevokeBoot({ node, r.activeBoot });
    r.activeBoot = boot;
    r.role = role;
    ++r.registrationEpoch;
    st_.policy[node] = PolicyRow{ true, role };
}

void PartyAuthorityV15Model::SetPolicy(uint64_t node, bool enabled, uint8_t role)
{
    PolicyRow& p = st_.policy[node];
    const bool revoke = !enabled || p.role != role;
    p = PolicyRow{ enabled, role };
    if (revoke) if (auto r = st_.registry.find(node); r != st_.registry.end()) RevokeBoot({ node, r->second.activeBoot });
}

void PartyAuthorityV15Model::RevokeBoot(PeerIdentity b)
{
    const int64_t now = Now();
    for (auto& kv : st_.leases) {
        LeaseRow& l = kv.second;
        if (l.ownerNode == b.node && l.ownerBoot == b.boot) { W1(l, now); l.expiresDbMs = 0; }
    }
}

EnvResult PartyAuthorityV15Model::AcquireLease(CharId c, PeerIdentity o, uint64_t* epochOut)
{
    if (c <= 0 || o.node == 0 || o.boot == 0) return EnvResult::InvalidInput;
    if (!st_.characters.count(c)) return EnvResult::NotFound;
    const int64_t now = Now();
    int64_t until = 0;
    if (!AddDeadline(now, cfg_.leaseTtlMs, until)) return EnvResult::Overflow;  // before any mutation
    auto it = st_.leases.find(c);
    if (it == st_.leases.end()) {
        st_.leases[c] = LeaseRow{ o.node, o.boot, 1, until, 0, 0 };
    } else {
        LeaseRow& l = it->second;
        const bool live = l.expiresDbMs > now;
        const bool same = l.ownerNode == o.node && l.ownerBoot == o.boot;
        bool liveClaim = false, staleClaim = false;
        for (auto& kv : st_.tickets) {
            const TicketRow& t = kv.second;
            if (t.character != c || t.state != TicketState::Claimed || t.claimEpoch != l.epoch ||
                t.claimNode != l.ownerNode || t.claimBoot != l.ownerBoot)
                continue;
            int64_t fb = 0;  // checked: an injected claimedDbMs near INT64_MAX counts as a live claim
            if (AddDeadline(t.claimedDbMs, kTransferFinalizeWindowMs, fb) && fb <= now) staleClaim = true; else liveClaim = true;
        }
        if (live && same && liveClaim) return EnvResult::Held;
        if (live && same) {
            l.expiresDbMs = until;  // Keep
        } else {
            if (live && !staleClaim) return EnvResult::Held;
            if (l.epoch >= kMaxLeaseEpoch) return EnvResult::Overflow;
            W1(l, now);  // Takeover
            l.ownerNode = o.node;
            l.ownerBoot = o.boot;
            ++l.epoch;
            l.expiresDbMs = until;
        }
    }
    for (auto& kv : st_.tickets) {  // InvalidateTicketsIn: ended = DB now, even past the ticket's own boundary
        TicketRow& t = kv.second;
        if (t.character == c && (t.state == TicketState::Issued || t.state == TicketState::Claimed)) {
            t.state = TicketState::Invalidated;
            t.endedDbMs = now;
        }
    }
    if (epochOut) *epochOut = st_.leases[c].epoch;
    return EnvResult::Ok;
}

EnvResult PartyAuthorityV15Model::RenewLease(CharId c, PeerIdentity o, uint64_t epoch)
{
    const int64_t now = Now();
    const Result r = CheckFence(st_, c, o, epoch, now);
    if (r == kLeaseNotOwner) return EnvResult::NotOwner;
    if (r == kLeaseExpired) return EnvResult::Expired;
    int64_t until = 0;
    if (!AddDeadline(now, cfg_.leaseTtlMs, until)) return EnvResult::Overflow;
    st_.leases[c].expiresDbMs = until;
    return EnvResult::Ok;
}

EnvResult PartyAuthorityV15Model::ReleaseLease(CharId c, PeerIdentity o, uint64_t epoch)
{
    const int64_t now = Now();
    if (CheckFence(st_, c, o, epoch, kI64Max - 1) == kLeaseNotOwner) return EnvResult::NotOwner;  // ownership only
    LeaseRow& l = st_.leases[c];
    W1(l, now);
    l.expiresDbMs = 0;
    return EnvResult::Ok;
}

EnvResult PartyAuthorityV15Model::TransferIn(CharId c, PeerIdentity o, uint64_t epoch, int64_t ttlMs, uint64_t* ticketOut)
{
    if (ttlMs < 1 || ttlMs > kMaxTransferTicketTtlMs) return EnvResult::InvalidInput;
    const int64_t now = Now();
    const Result r = CheckFence(st_, c, o, epoch, now);
    if (r == kLeaseNotOwner) return EnvResult::NotOwner;
    if (r == kLeaseExpired) return EnvResult::Expired;
    // PgGameStore.cpp:512 refuses f.epoch >= kMaxEpoch: the release cannot bump the epoch. Refuse before any write.
    if (st_.leases[c].epoch >= kMaxLeaseEpoch) return EnvResult::Overflow;
    int64_t ticketUntil = 0;
    if (!AddDeadline(now, ttlMs, ticketUntil)) return EnvResult::Overflow;
    TicketRow t;
    t.character = c;
    t.sourceNode = o.node;
    t.sourceBoot = o.boot;
    t.sourceEpoch = epoch;
    t.issuedDbMs = now;
    t.expiresDbMs = ticketUntil;
    const uint64_t id = st_.nextTicketId++;
    st_.tickets[id] = t;
    LeaseRow& l = st_.leases[c];
    W1(l, now);
    l.ownerNode = l.ownerBoot = 0;
    ++l.epoch;
    l.expiresDbMs = 0;
    if (ticketOut) *ticketOut = id;
    return EnvResult::Ok;
}

EnvResult PartyAuthorityV15Model::ClaimTicket(uint64_t id, uint64_t attempt, PeerIdentity o, uint64_t* epochOut)
{
    if (attempt == 0 || o.node == 0 || o.boot == 0) return EnvResult::InvalidInput;
    auto it = st_.tickets.find(id);
    if (it == st_.tickets.end()) return EnvResult::NotFound;
    TicketRow& t = it->second;
    const int64_t now = Now();
    if (t.state == TicketState::Invalidated) return EnvResult::TicketInvalid;
    if (t.state == TicketState::Finalized) return EnvResult::TicketConsumed;
    auto li = st_.leases.find(t.character);
    if (t.state == TicketState::Claimed) {
        if (t.claimAttempt == attempt && li != st_.leases.end() && li->second.ownerNode == t.claimNode &&
            li->second.ownerBoot == t.claimBoot && li->second.epoch == t.claimEpoch && li->second.expiresDbMs > now &&
            o.node == t.claimNode && o.boot == t.claimBoot) {
            if (epochOut) *epochOut = t.claimEpoch;
            return EnvResult::AlreadyClaimed;
        }
        return EnvResult::TicketConsumed;
    }
    if (now >= t.expiresDbMs) return EnvResult::TicketExpired;
    if (li != st_.leases.end() && li->second.expiresDbMs > now) return EnvResult::Held;
    if (li != st_.leases.end() && li->second.epoch >= kMaxLeaseEpoch) return EnvResult::Overflow;
    int64_t until = 0, finalizeBy = 0;
    if (!AddDeadline(now, cfg_.leaseTtlMs, until) || !AddDeadline(now, kTransferFinalizeWindowMs, finalizeBy))
        return EnvResult::Overflow;  // before any mutation
    LeaseRow& l = st_.leases[t.character];
    W1(l, now);
    l.ownerNode = o.node;
    l.ownerBoot = o.boot;
    ++l.epoch;
    l.expiresDbMs = until;
    t.state = TicketState::Claimed;
    t.claimAttempt = attempt;
    t.claimNode = o.node;
    t.claimBoot = o.boot;
    t.claimEpoch = l.epoch;
    t.claimedDbMs = now;
    t.finalizeByDbMs = finalizeBy;  // set once, never rewritten
    if (epochOut) *epochOut = l.epoch;
    return EnvResult::Ok;
}

void PartyAuthorityV15Model::MigrateFromV14ForTest()
{
    const int64_t m = Now();
    for (auto& kv : st_.presence) {
        PresenceRow& p = kv.second;
        const bool member = st_.memberOf.count(kv.first) != 0;
        Tombstone(p);
        if (member) { p.state = PresenceState::Unbound; p.offlineSinceDbMs = m; }
    }
    for (auto& kv : st_.memberOf) {
        if (st_.presence.count(kv.first)) continue;
        PresenceRow p;
        p.state = PresenceState::Unbound;
        p.presenceSeq = 1;
        p.sessionGen = 1;
        p.offlineSinceDbMs = m;
        st_.presence[kv.first] = p;
    }
    for (auto& kv : st_.parties) kv.second.pendingElection = true;
    st_.dedupe.clear();
    for (auto& kv : st_.leases) kv.second.partyEpoch = 0, kv.second.partyEndDbMs = 0;
    for (auto& kv : st_.tickets) {
        TicketRow& t = kv.second;
        t.finalizeByDbMs = (t.state == TicketState::Claimed || t.claimedDbMs != 0) ? (t.claimedDbMs > kI64Max - kTransferFinalizeWindowMs ? kI64Max : t.claimedDbMs + kTransferFinalizeWindowMs) : 0;
    }
}

// ---- mutations (§5.1) ----

PaResult<Outcome> PartyAuthorityV15Model::Mutate(const MutationAuth& a, const RequestBody& body,
                                                 const std::function<Outcome(State&, int64_t, Fc&, bool&)>& exec)
{
    const CharId actor = a.who.actor;
    if (actor <= 0 || a.who.leaseEpoch == 0 || a.who.sessionGeneration == 0 || a.who.presenceSeq == 0 ||
        a.requestId == 0 || a.map.node == 0 || a.map.boot == 0)
        return { Status::Ok, R(Result::InvalidId) };
    return RunTx<Outcome>(actor, a.map, body.op == Op::Leave, [&](State& w, Outcome& out) -> Flow {
        const auto s0 = w.parties;
        if (!NodeAllowed(w, a.map.node, a.map.boot, kRoleMap)) { out = R(kPeerUnauthorized); return Flow::Rollback; }
        if (!w.characters.count(actor)) { out = R(kNoCharacter); return Flow::Rollback; }
        const int64_t nowD = Now();
        if (Result r = CheckFence(w, actor, a.map, a.who.leaseEpoch, nowD); r != Result::Ok) { out = R(r); return Flow::Rollback; }
        auto pi = w.presence.find(actor);
        if (pi == w.presence.end() || pi->second.state != PresenceState::Online || pi->second.logoutIntent ||
            pi->second.node != a.map.node || pi->second.boot != a.map.boot || pi->second.leaseEpoch != a.who.leaseEpoch) {
            out = R(kBindingMismatch);
            return Flow::Rollback;
        }
        if (pi->second.presenceSeq != a.who.presenceSeq || pi->second.sessionGen != a.who.sessionGeneration) {
            out = R(Result::StaleSession);
            return Flow::Rollback;
        }
        Fc fc;
        fc.nowD = nowD;
        fc.fenceActor = true;
        fc.actor = actor;
        fc.owner = a.map;
        fc.epoch = a.who.leaseEpoch;
        Result ref = Result::Ok;
        DedupeTable& t = w.dedupe[actor][a.who.presenceSeq];
        if (auto e = t.entries.find(a.requestId); e != t.entries.end()) {  // M8
            if (!(e->second.body == body)) { out = R(Result::RequestConflict); return Flow::Rollback; }
            Outcome o = e->second.outcome;
            o.replayed = true;
            const Flow f = CheckFc(w, fc, Now(), ref);
            if (f == Flow::Restart || f == Flow::Io) return f;
            out = f == Flow::Rollback ? R(ref) : o;
            return Flow::Rollback;  // a replay writes nothing
        }
        if (a.requestId <= t.highWater) { out = R(Result::RequestExpired); return Flow::Rollback; }
        bool io = false;
        Outcome o = body.expectedGeneration != Generation(PartyOfIn(w, actor)) ? R(Result::StaleGeneration)
                                                                               : exec(w, nowD, fc, io);
        if (io) return Flow::Io;
        if (!ApplyGen(w, s0)) return Flow::Io;  // unreachable: every op pre-checks IdsExhausted as the Core does
        if (o.party != 0) {
            auto pit = w.parties.find(o.party);
            o.generation = pit == w.parties.end() ? 0 : pit->second.party.generation;
        }
        if (!RecordableResult(o.result)) return Flow::Io;
        DedupeTable& t2 = w.dedupe[actor][a.who.presenceSeq];
        t2.highWater = a.requestId;
        t2.entries[a.requestId] = DedupeEntry{ body, o };
        while (t2.entries.size() > kDedupePerActor) t2.entries.erase(t2.entries.begin());
        const Flow f = CheckFc(w, fc, Now(), ref);
        if (f == Flow::Restart || f == Flow::Io) return f;
        if (f == Flow::Rollback) { out = R(ref); return Flow::Rollback; }
        if (!ILeadAll(w)) return Flow::Io;
        out = o;
        return Flow::Commit;
    });
}

namespace {
void NewParty(State& w, CharId leader, Outcome& o)
{
    const PartyId p = w.nextPartyId;
    w.nextPartyId = w.nextPartyId == std::numeric_limits<PartyId>::max() ? 0 : w.nextPartyId + 1;
    const uint64_t e = w.nextEpoch;
    w.nextEpoch = w.nextEpoch == kU64Max ? 0 : w.nextEpoch + 1;
    PartyRow r;
    r.party.members.push_back({ leader, e });
    r.party.generation = 1;
    w.parties[p] = r;
    w.memberOf[leader] = p;
    o.epoch = e;
    o.party = p;
}
void AddMember(State& w, PartyId p, CharId who, Outcome& o)
{
    const uint64_t e = w.nextEpoch;
    w.nextEpoch = w.nextEpoch == kU64Max ? 0 : w.nextEpoch + 1;
    w.parties[p].party.members.push_back({ who, e });
    w.memberOf[who] = p;
    o.epoch = e;
    o.party = p;
}
bool GenMax(const State& w, PartyId p)
{
    auto it = w.parties.find(p);
    return it != w.parties.end() && it->second.party.generation == kU64Max;
}
}  // namespace

PaResult<Outcome> PartyAuthorityV15Model::Create(const MutationAuth& a, uint64_t eg)
{
    return Mutate(a, RequestBody{ Op::Create, 0, 0, eg }, [&](State& w, int64_t, Fc&, bool&) -> Outcome {
        const CharId c = a.who.actor;
        if (PartyOfIn(w, c) != 0) return R(Result::AlreadyInParty);
        if (w.parties.size() >= cfg_.party.maxParties) return R(Result::CapReached);
        if (w.nextPartyId == 0 || w.nextEpoch == 0) return R(Result::IdsExhausted);
        Outcome o;
        NewParty(w, c, o);
        DropBrokenInvites(w, o.droppedInvites);
        return o;
    });
}

PaResult<Outcome> PartyAuthorityV15Model::Invite(const MutationAuth& a, uint64_t eg, CharId target)
{
    return Mutate(a, RequestBody{ Op::Invite, target, 0, eg }, [&](State& w, int64_t now, Fc&, bool&) -> Outcome {
        const CharId inviter = a.who.actor;
        const int64_t ttl = cfg_.party.inviteTtlMs;
        if (target <= 0) return R(Result::InvalidId);
        if (now < 0 || now > kI64Max - ttl) return R(Result::InvalidTime);
        if (inviter == target) return R(Result::SelfTarget);
        const PartyId p = PartyOfIn(w, inviter);
        if (p != 0) {
            if (w.parties[p].party.members.front().id != inviter) return R(Result::NotLeader);
            if (w.parties[p].pendingElection) return R(kLeaderPending);
            if (w.parties[p].party.members.size() >= kMaxPartySize) return R(Result::PartyFull);
        }
        if (PartyOfIn(w, target) != 0) return R(Result::TargetInParty);
        auto it = w.invites.find(target);
        if (it != w.invites.end() && now < it->second.expiresAtMs) return R(Result::InvitePending);
        std::size_t live = 0;
        for (auto& kv : w.invites) if (now < kv.second.expiresAtMs) ++live;
        if (live >= cfg_.party.maxInvites) return R(Result::CapReached);
        if (w.nextInviteId == 0) return R(Result::IdsExhausted);
        if (p == 0) {
            if (w.parties.size() >= cfg_.party.maxParties) return R(Result::CapReached);
            if (w.nextPartyId == 0 || w.nextEpoch == 0) return R(Result::IdsExhausted);
        }
        Outcome o;
        if (it != w.invites.end()) { o.droppedInvites.push_back(it->second.inviteId); w.invites.erase(it); }
        if (w.invites.size() >= cfg_.party.maxInvites) {
            for (auto e = w.invites.begin(); e != w.invites.end();) {
                if (now >= e->second.expiresAtMs) { o.droppedInvites.push_back(e->second.inviteId); e = w.invites.erase(e); }
                else ++e;
            }
        }
        PartyId party = p;
        if (party == 0) {
            NewParty(w, inviter, o);
            party = o.party;
            DropBrokenInvites(w, o.droppedInvites);
        }
        const uint64_t id = w.nextInviteId;
        w.nextInviteId = w.nextInviteId == kU64Max ? 0 : w.nextInviteId + 1;
        w.invites[target] = PendingInvite{ id, inviter, target, party, now + ttl };
        o.inviteId = id;
        o.party = party;
        return o;
    });
}

PaResult<Outcome> PartyAuthorityV15Model::Decline(const MutationAuth& a, uint64_t eg, uint64_t inviteId)
{
    return Mutate(a, RequestBody{ Op::Decline, 0, inviteId, eg }, [&](State& w, int64_t now, Fc&, bool&) -> Outcome {
        auto it = w.invites.find(a.who.actor);
        if (it == w.invites.end()) return R(Result::NoInvite);
        if (it->second.inviteId != inviteId) return R(Result::InviteMismatch);
        const bool expired = now >= it->second.expiresAtMs;
        w.invites.erase(it);
        return R(expired ? Result::Expired : Result::Ok);
    });
}

PaResult<Outcome> PartyAuthorityV15Model::Accept(const MutationAuth& a, uint64_t eg, uint64_t inviteId)
{
    return Mutate(a, RequestBody{ Op::Accept, 0, inviteId, eg }, [&](State& w, int64_t now, Fc&, bool&) -> Outcome {
        const CharId invitee = a.who.actor;
        auto it = w.invites.find(invitee);
        if (it == w.invites.end()) return R(Result::NoInvite);
        if (it->second.inviteId != inviteId) return R(Result::InviteMismatch);
        const PendingInvite inv = it->second;
        if (now >= inv.expiresAtMs) { w.invites.erase(it); return R(Result::Expired); }
        if (PartyOfIn(w, invitee) != 0) { w.invites.erase(it); return R(Result::TargetInParty); }
        auto pit = w.parties.find(inv.party);
        if (pit == w.parties.end() || pit->second.party.members.front().id != inv.inviter || inv.inviter == invitee) {
            w.invites.erase(it);
            return R(Result::InviteStale);
        }
        if (pit->second.party.members.size() >= kMaxPartySize) { w.invites.erase(it); return R(Result::PartyFull); }
        if (pit->second.pendingElection) return R(kLeaderPending);  // invite kept
        if (w.nextEpoch == 0 || GenMax(w, inv.party)) return R(Result::IdsExhausted);
        w.invites.erase(it);
        Outcome o;
        AddMember(w, inv.party, invitee, o);
        DropBrokenInvites(w, o.droppedInvites);
        return o;
    });
}

PaResult<Outcome> PartyAuthorityV15Model::Leave(const MutationAuth& a, uint64_t eg)
{
    return Mutate(a, RequestBody{ Op::Leave, 0, 0, eg }, [&](State& w, int64_t now, Fc& fc, bool& io) -> Outcome {
        const PartyId p = PartyOfIn(w, a.who.actor);
        if (p == 0) return R(Result::NotMember);
        if (GenMax(w, p)) return R(Result::IdsExhausted);
        Outcome o;
        if (!LeaveParty(w, a.who.actor, now, fc, o.droppedInvites, nullptr)) { io = true; return o; }
        o.party = p;
        return o;
    });
}

PaResult<Outcome> PartyAuthorityV15Model::Kick(const MutationAuth& a, uint64_t eg, CharId target)
{
    return Mutate(a, RequestBody{ Op::Kick, target, 0, eg }, [&](State& w, int64_t, Fc&, bool&) -> Outcome {
        const CharId leader = a.who.actor;
        if (target <= 0) return R(Result::InvalidId);
        const PartyId p = PartyOfIn(w, leader);
        if (p == 0) return R(Result::NotMember);
        if (w.parties[p].party.members.front().id != leader) return R(Result::NotLeader);
        if (target == leader) return R(Result::SelfTarget);
        if (PartyOfIn(w, target) != p) return R(Result::NotMember);
        if (w.parties[p].pendingElection) return R(kLeaderPending);
        if (GenMax(w, p)) return R(Result::IdsExhausted);
        auto& m = w.parties[p].party.members;
        m.erase(std::find_if(m.begin(), m.end(), [&](const Member& x) { return x.id == target; }));
        w.memberOf.erase(target);
        Outcome o;
        DropBrokenInvites(w, o.droppedInvites);
        o.party = p;
        return o;
    });
}

PaResult<Outcome> PartyAuthorityV15Model::Delegate(const MutationAuth& a, uint64_t eg, CharId target)
{
    return Mutate(a, RequestBody{ Op::Delegate, target, 0, eg }, [&](State& w, int64_t now, Fc& fc, bool&) -> Outcome {
        const CharId leader = a.who.actor;
        if (target <= 0) return R(Result::InvalidId);
        const PartyId p = PartyOfIn(w, leader);
        if (p == 0) return R(Result::NotMember);
        if (w.parties[p].party.members.front().id != leader) return R(Result::NotLeader);
        if (target == leader) return R(Result::SelfTarget);
        if (PartyOfIn(w, target) != p) return R(Result::NotMember);
        if (w.parties[p].pendingElection) return R(kLeaderPending);
        if (GenMax(w, p)) return R(Result::IdsExhausted);
        if (!EligibleIn(w, target, now)) return R(kTargetUnbound);  // decided at now_d: recorded
        auto& m = w.parties[p].party.members;
        auto t = std::find_if(m.begin(), m.end(), [&](const Member& x) { return x.id == target; });
        std::rotate(m.begin(), t, t + 1);
        Outcome o;
        DropBrokenInvites(w, o.droppedInvites);
        fc.delegateTarget = target;  // must still be live at now_f
        o.party = p;
        return o;
    });
}

// ---- finalizes (§5.2, §5.3, §9.4) ----

PaResult<PresenceReceipt> PartyAuthorityV15Model::BindNew(State& w, CharId who, PeerIdentity map, uint64_t leaseEpoch,
                                                          uint64_t sg, const std::map<PartyId, PartyRow>& s0, Fc& fc,
                                                          bool gel, Flow& flow, Result& refusal)
{
    auto pi = w.presence.find(who);
    const uint64_t oldSeq = pi == w.presence.end() ? 0 : pi->second.presenceSeq;
    if (oldSeq == kU64Max) { refusal = Result::IdsExhausted; flow = Flow::Rollback; return {}; }
    const uint64_t newSeq = oldSeq + 1;
    PresenceRow& P = w.presence[who];
    P.state = PresenceState::Online;
    P.node = map.node;
    P.boot = map.boot;
    P.leaseEpoch = leaseEpoch;
    P.sessionGen = sg;
    P.presenceSeq = newSeq;
    P.offlineSinceDbMs = 0;
    P.logoutIntent = false;
    Retain(w, who, newSeq, oldSeq);
    LeaseRow& l = w.leases[who];  // W2
    l.partyEpoch = leaseEpoch;
    l.partyEndDbMs = 0;
    std::vector<uint64_t> dropped;
    const PartyId p = PartyOfIn(w, who);
    if (p != 0 && w.parties[p].pendingElection && !Elect(w, p, 0, fc.nowD, fc, dropped)) { flow = Flow::Io; return {}; }
    if (!ApplyGen(w, s0)) { refusal = Result::IdsExhausted; flow = Flow::Rollback; return {}; }
    flow = CheckFc(w, fc, Now(), refusal);
    if (flow != Flow::Commit) return {};
    if (!ILeadAll(w)) { flow = Flow::Io; return {}; }
    PresenceReceipt r;
    r.presenceSeq = newSeq;
    r.graceExpiredLeave = gel;
    return { Status::Ok, r };
}

PaResult<PresenceReceipt> PartyAuthorityV15Model::FinalizeLoginPresence(const PresenceClaim& c)
{
    PaResult<PresenceReceipt> res;
    if (c.who <= 0 || c.leaseEpoch == 0 || c.sessionGeneration == 0 || c.map.node == 0 || c.map.boot == 0) {
        res.value.result = Result::InvalidId;
        return res;
    }
    res = RunTx<PresenceReceipt>(c.who, c.map, true, [&](State& w, PresenceReceipt& out) -> Flow {
        const auto s0 = w.parties;
        if (!NodeAllowed(w, c.map.node, c.map.boot, kRoleMap)) { out.result = kPeerUnauthorized; return Flow::Rollback; }
        if (!w.characters.count(c.who)) { out.result = kNoCharacter; return Flow::Rollback; }
        Fc fc;
        fc.nowD = Now();
        if (Result r = CheckFence(w, c.who, c.map, c.leaseEpoch, fc.nowD); r != Result::Ok) { out.result = r; return Flow::Rollback; }
        fc.fenceActor = true;
        fc.actor = c.who;
        fc.owner = c.map;
        fc.epoch = c.leaseEpoch;
        Result ref = Result::Ok;
        auto pi = w.presence.find(c.who);
        const bool sameBind = pi != w.presence.end() && pi->second.state == PresenceState::Online &&
                              pi->second.node == c.map.node && pi->second.boot == c.map.boot &&
                              pi->second.leaseEpoch == c.leaseEpoch;
        if (sameBind && pi->second.logoutIntent) { out.result = kBindingMismatch; return Flow::Rollback; }
        if (sameBind && pi->second.sessionGen == c.sessionGeneration) {  // identical: replay, no write
            const Flow f = CheckFc(w, fc, Now(), ref);
            if (f == Flow::Restart || f == Flow::Io) return f;
            if (f == Flow::Rollback) { out.result = ref; return Flow::Rollback; }
            out.presenceSeq = pi->second.presenceSeq;
            out.replayed = true;
            return Flow::Rollback;
        }
        bool gel = false;
        if (sameBind) {
            if (c.sessionGeneration <= pi->second.sessionGen) { out.result = Result::StaleSession; return Flow::Rollback; }
        } else {
            const Flow f = Reconnect(w, c.who, fc.nowD, fc, gel, ref);
            if (f == Flow::Io) return f;
            if (f == Flow::Rollback) { out.result = ref; return Flow::Rollback; }
        }
        Flow flow = Flow::Commit;
        auto r = BindNew(w, c.who, c.map, c.leaseEpoch, c.sessionGeneration, s0, fc, gel, flow, ref);
        if (flow == Flow::Rollback) out.result = ref; else out = r.value;
        return flow;
    });
    res.value = Canonical(res.value);
    if (res.status == Status::Ok && !ValidReceipt(res.value)) return { Status::Io, {} };
    return res;
}

PaResult<PresenceReceipt> PartyAuthorityV15Model::FinalizeTransferWithPresence(PeerIdentity map, uint64_t ticket,
                                                                               uint64_t attempt, const TransferFence& f,
                                                                               uint64_t sg)
{
    PaResult<PresenceReceipt> res;
    if (f.character <= 0 || f.epoch == 0 || attempt == 0 || ticket == 0 || sg == 0 || map.node == 0 || map.boot == 0) {
        res.value.result = Result::InvalidId;
        return res;
    }
    if (!(f.owner == map)) { res.value.result = kPeerUnauthorized; return res; }
    const CharId who = f.character;
    res = RunTx<PresenceReceipt>(who, map, true, [&](State& w, PresenceReceipt& out) -> Flow {
        const auto s0 = w.parties;
        if (!NodeAllowed(w, map.node, map.boot, kRoleMap)) { out.result = kPeerUnauthorized; return Flow::Rollback; }
        if (!w.characters.count(who)) { out.result = kNoCharacter; return Flow::Rollback; }
        Fc fc;
        fc.nowD = Now();
        if (Result r = CheckFence(w, who, map, f.epoch, fc.nowD); r != Result::Ok) { out.result = r; return Flow::Rollback; }
        fc.fenceActor = true;
        fc.actor = who;
        fc.owner = map;
        fc.epoch = f.epoch;
        Result ref = Result::Ok;
        auto ti = w.tickets.find(ticket);
        // Choice: every ticket mismatch (TicketInvalid / TicketConsumed in GameStore) maps to BindingMismatch.
        if (ti == w.tickets.end() || ti->second.character != who || ti->second.state == TicketState::Issued ||
            ti->second.state == TicketState::Invalidated || ti->second.claimAttempt != attempt ||
            ti->second.claimNode != map.node || ti->second.claimBoot != map.boot || ti->second.claimEpoch != f.epoch) {
            out.result = kBindingMismatch;
            return Flow::Rollback;
        }
        TicketRow& T = ti->second;
        auto pi = w.presence.find(who);
        if (T.state == TicketState::Finalized) {  // retry of an applied finalize: exempt from finalize_by
            const bool exact = pi != w.presence.end() && pi->second.state == PresenceState::Online &&
                               pi->second.node == map.node && pi->second.boot == map.boot &&
                               pi->second.leaseEpoch == f.epoch && pi->second.sessionGen == sg;
            if (!exact) { out.result = Result::StaleSession; return Flow::Rollback; }
            if (pi->second.logoutIntent) { out.result = kBindingMismatch; return Flow::Rollback; }
            const Flow fl = CheckFc(w, fc, Now(), ref);
            if (fl == Flow::Restart || fl == Flow::Io) return fl;
            if (fl == Flow::Rollback) { out.result = ref; return Flow::Rollback; }
            out.presenceSeq = pi->second.presenceSeq;
            out.replayed = true;
            return Flow::Rollback;
        }
        if (fc.nowD >= T.finalizeByDbMs) { out.result = kTransferDeadline; return Flow::Rollback; }
        fc.checkFinalizeBy = true;
        fc.finalizeBy = T.finalizeByDbMs;
        const bool sourceBind = pi != w.presence.end() && pi->second.state == PresenceState::Online &&
                                pi->second.node == T.sourceNode && pi->second.boot == T.sourceBoot &&
                                pi->second.leaseEpoch == T.sourceEpoch;
        if (sourceBind && pi->second.logoutIntent) { out.result = kBindingMismatch; return Flow::Rollback; }  // choice
        bool gel = false;
        if (!sourceBind) {
            const Flow fl = Reconnect(w, who, fc.nowD, fc, gel, ref);
            if (fl == Flow::Io) return fl;
            if (fl == Flow::Rollback) { out.result = ref; return Flow::Rollback; }
        }
        TicketRow& T2 = w.tickets[ticket];
        T2.state = TicketState::Finalized;
        T2.endedDbMs = fc.nowD;
        Flow flow = Flow::Commit;
        auto r = BindNew(w, who, map, f.epoch, sg, s0, fc, gel, flow, ref);
        if (flow == Flow::Rollback) out.result = ref; else out = r.value;
        return flow;
    });
    res.value = Canonical(res.value);
    if (res.status == Status::Ok && !ValidReceipt(res.value)) return { Status::Io, {} };
    return res;
}

// ---- logout intent (§9.2.1) and release (§9.2, R5.1) ----

namespace {
bool BadAuth(const MutationAuth& a)
{
    return a.who.actor <= 0 || a.who.leaseEpoch == 0 || a.who.sessionGeneration == 0 || a.who.presenceSeq == 0 ||
           a.map.node == 0 || a.map.boot == 0;
}
}  // namespace

PaResult<Outcome> PartyAuthorityV15Model::RecordLogoutIntent(const MutationAuth& a)
{
    if (BadAuth(a)) return { Status::Ok, R(Result::InvalidId) };
    const CharId actor = a.who.actor;
    return RunTx<Outcome>(actor, a.map, true, [&](State& w, Outcome& out) -> Flow {
        const auto s0 = w.parties;
        if (!NodeAllowed(w, a.map.node, a.map.boot, kRoleMap)) { out = R(kPeerUnauthorized); return Flow::Rollback; }
        if (!w.characters.count(actor)) { out = R(kNoCharacter); return Flow::Rollback; }
        Fc fc;
        fc.nowD = Now();
        if (Result r = CheckFence(w, actor, a.map, a.who.leaseEpoch, fc.nowD); r != Result::Ok) { out = R(r); return Flow::Rollback; }
        fc.fenceActor = true;
        fc.actor = actor;
        fc.owner = a.map;
        fc.epoch = a.who.leaseEpoch;
        Result ref = Result::Ok;
        auto pi = w.presence.find(actor);
        const bool bound = pi != w.presence.end() && pi->second.state == PresenceState::Online &&
                           pi->second.node == a.map.node && pi->second.boot == a.map.boot &&
                           pi->second.leaseEpoch == a.who.leaseEpoch;
        const bool exact = bound && pi->second.presenceSeq == a.who.presenceSeq &&
                           pi->second.sessionGen == a.who.sessionGeneration;
        if (exact && pi->second.logoutIntent) {  // replay
            const Flow f = CheckFc(w, fc, Now(), ref);
            if (f == Flow::Restart || f == Flow::Io) return f;
            out = f == Flow::Rollback ? R(ref) : R(Result::Ok);
            out.replayed = f != Flow::Rollback;
            return Flow::Rollback;
        }
        if (!bound || pi->second.logoutIntent) { out = R(kBindingMismatch); return Flow::Rollback; }
        if (!exact) { out = R(Result::StaleSession); return Flow::Rollback; }
        Outcome o;
        PartyId p = 0;
        if (!LeaveParty(w, actor, fc.nowD, fc, o.droppedInvites, &p)) return Flow::Io;
        w.presence[actor].logoutIntent = true;
        if (!ApplyGen(w, s0)) { out = R(Result::IdsExhausted); return Flow::Rollback; }
        const Flow f = CheckFc(w, fc, Now(), ref);
        if (f == Flow::Restart || f == Flow::Io) return f;
        if (f == Flow::Rollback) { out = R(ref); return Flow::Rollback; }
        if (!ILeadAll(w)) return Flow::Io;
        o.party = p;
        if (auto it = w.parties.find(p); it != w.parties.end()) o.generation = it->second.party.generation;
        out = o;
        return Flow::Commit;
    });
}

PaResult<Outcome> PartyAuthorityV15Model::ReleasePresenceAndLease(const MutationAuth& a, ReleaseMode mode)
{
    if (BadAuth(a)) return { Status::Ok, R(Result::InvalidId) };
    const CharId actor = a.who.actor;
    return RunTx<Outcome>(actor, a.map, true, [&](State& w, Outcome& out) -> Flow {
        const auto s0 = w.parties;
        // 1-2: P1, P2, decision clock, CheckFence (before the presence check: a retry of an applied release gets
        // LeaseExpired / LeaseNotOwner, as R5.1 "Retry semantics" requires), then the exact presence binding.
        if (!NodeAllowed(w, a.map.node, a.map.boot, kRoleMap)) { out = R(kPeerUnauthorized); return Flow::Rollback; }
        if (!w.characters.count(actor)) { out = R(kNoCharacter); return Flow::Rollback; }
        Fc fc;
        fc.nowD = Now();
        if (Result r = CheckFence(w, actor, a.map, a.who.leaseEpoch, fc.nowD); r != Result::Ok) { out = R(r); return Flow::Rollback; }
        fc.fenceActor = true;
        fc.actor = actor;
        fc.owner = a.map;
        fc.epoch = a.who.leaseEpoch;
        auto pi = w.presence.find(actor);
        if (pi == w.presence.end() || pi->second.state != PresenceState::Online || pi->second.node != a.map.node ||
            pi->second.boot != a.map.boot || pi->second.leaseEpoch != a.who.leaseEpoch) {
            out = R(kBindingMismatch);
            return Flow::Rollback;
        }
        if (pi->second.presenceSeq != a.who.presenceSeq || pi->second.sessionGen != a.who.sessionGeneration) {
            out = R(Result::StaleSession);
            return Flow::Rollback;
        }
        // Choice: Offline after a committed logout intent is a Leave (the membership is already gone; state 2
        // cannot carry logout_intent = 1).
        const bool leave = mode == ReleaseMode::Leave || pi->second.logoutIntent;
        // 3: stage the party work at now_d with the lease still live. The presence row stays IN MEMORY (`staged`)
        // until after FR; an offline row is never stored with offline_since = 0.
        Outcome o;
        PartyId p = PartyOfIn(w, actor);
        PresenceRow staged = pi->second;
        if (leave) {
            if (!LeaveParty(w, actor, fc.nowD, fc, o.droppedInvites, &p)) return Flow::Io;
            Tombstone(staged);
        } else {
            if (!OnOffline(w, actor, fc.nowD, fc, o.droppedInvites)) return Flow::Io;
            staged.state = PresenceState::Offline;  // offline_since filled with now_f below
        }
        if (!ApplyGen(w, s0)) { out = R(Result::IdsExhausted); return Flow::Rollback; }
        // 4: FR at now_f: live actor, winner, time predicates; on the unrevoked row.
        const int64_t nowF = Now();
        Result ref = Result::Ok;
        const Flow f = CheckFc(w, fc, nowF, ref);
        if (f == Flow::Restart || f == Flow::Io) return f;
        if (f == Flow::Rollback) { out = R(ref); return Flow::Rollback; }
        // 5: intentional revoke + the now_f fields, atomically; no CheckFence on the revoked row afterwards.
        LeaseRow& l = w.leases[actor];
        W1(l, nowF);
        l.expiresDbMs = 0;
        if (!leave) staged.offlineSinceDbMs = nowF;
        w.presence[actor] = staged;
        // 6: exact postconditions.
        const bool ok = l.expiresDbMs == 0 && l.partyEndDbMs == nowF && l.partyEpoch == a.who.leaseEpoch &&
                        (leave || (staged.offlineSinceDbMs == nowF && nowF > 0)) && ILeadAll(w);
        if (!ok) return Flow::Io;
        o.party = p;
        if (auto it = w.parties.find(p); it != w.parties.end()) o.generation = it->second.party.generation;
        out = o;
        return Flow::Commit;
    });
}

// ---- sweep (§9.6) ----

PaResult<SweepReport> PartyAuthorityV15Model::SweepExpiredBindings(PeerIdentity map, uint32_t limit)
{
    PaResult<SweepReport> res;
    if (!NodeAllowed(st_, map.node, map.boot, kRoleMap)) { res.value.result = kPeerUnauthorized; return res; }
    if (limit > kMaxSweepLimit) limit = kMaxSweepLimit;
    const int64_t scan = Now();
    std::vector<std::pair<CharId, PresenceRow>> cand;
    for (auto& kv : st_.presence) {
        if (cand.size() >= limit) break;
        const PresenceRow& p = kv.second;
        const bool pick = p.state == PresenceState::Offline || p.state == PresenceState::Unbound ||
                          (p.state == PresenceState::Online && (p.logoutIntent || !BindingLive(st_, p, kv.first, scan)));
        if (pick) cand.push_back(kv);
    }
    SweepReport& rep = res.value;
    for (auto& c : cand) {
        ++rep.examined;
        enum class K { Skip, Offline, Left, Tomb, Exhausted } k = K::Skip;
        bool integrity = false;
        auto r = RunTx<int>(c.first, map, true, [&](State& w, int&) -> Flow {
            k = K::Skip;
            const auto s0 = w.parties;
            if (!NodeAllowed(w, map.node, map.boot, kRoleMap)) return Flow::Rollback;
            auto pi = w.presence.find(c.first);
            if (pi == w.presence.end() || !(pi->second == c.second)) return Flow::Rollback;  // CAS
            Fc fc;
            fc.nowD = Now();
            const PartyId p = PartyOfIn(w, c.first);
            std::vector<uint64_t> dropped;
            PresenceRow& P = pi->second;
            if (P.state == PresenceState::Online && P.logoutIntent) {
                if (BindingLive(w, P, c.first, fc.nowD)) return Flow::Rollback;
                if (p != 0) { integrity = true; return Flow::Io; }
                Tombstone(P);
                k = K::Tomb;
            } else if (P.state == PresenceState::Online) {
                const OriginResult o = OriginIn(w, c.first, fc.nowD);
                if (o.kind == OriginKind::Live || o.kind == OriginKind::InFlight) return Flow::Rollback;
                if (o.kind == OriginKind::Integrity || o.origin <= 0) { integrity = true; return Flow::Io; }
                if (p == 0) {
                    Tombstone(P);
                    k = K::Tomb;
                } else {
                    if (!OnOffline(w, c.first, fc.nowD, fc, dropped)) return Flow::Io;
                    PresenceRow& P2 = w.presence[c.first];
                    P2.state = PresenceState::Offline;
                    P2.offlineSinceDbMs = o.origin;  // the durable origin, never now
                    k = K::Offline;
                }
            }
            PresenceRow& P3 = w.presence[c.first];
            if (k != K::Tomb && (P3.state == PresenceState::Offline || P3.state == PresenceState::Unbound)) {
                if (p == 0) {
                    Tombstone(P3);  // choice: no membership to keep
                    k = K::Tomb;
                } else {
                    const int64_t d = Deadline(P3.offlineSinceDbMs);
                    if (d <= fc.nowD) {
                        if (!LeaveParty(w, c.first, fc.nowD, fc, dropped, nullptr, true)) return Flow::Io;
                        Tombstone(w.presence[c.first]);
                        k = K::Left;
                    } else if (k == K::Offline) {
                        fc.graceDeadlines.push_back(d);
                    } else {
                        return Flow::Rollback;  // nothing to do yet
                    }
                }
            }
            if (k == K::Skip) return Flow::Rollback;
            if (!ApplyGen(w, s0)) { k = K::Exhausted; return Flow::Rollback; }
            Result ref = Result::Ok;
            const Flow f = CheckFc(w, fc, Now(), ref);
            if (f != Flow::Commit) return f;
            if (!ILeadAll(w)) { integrity = true; return Flow::Io; }
            return Flow::Commit;
        });
        if (r.status == Status::Io) { if (integrity) ++rep.integrity; else ++rep.skipped; continue; }
        switch (k) {
        case K::Skip: ++rep.skipped; break;
        case K::Offline: ++rep.markedOffline; break;
        case K::Left: ++rep.left; break;
        case K::Tomb: ++rep.tombstoned; break;
        case K::Exhausted: ++rep.exhausted; break;
        }
    }
    return res;
}

// ---- grant / delivery (§5.4) ----

PaResult<BoundGrantDecision> PartyAuthorityV15Model::AuthorizeGrant(PeerIdentity social, CharId s, CharId rc)
{
    PaResult<BoundGrantDecision> res;
    if (s <= 0 || rc <= 0) { res.value.result = Result::InvalidId; return res; }
    res = RunTx<BoundGrantDecision>(0, social, false, [&](State& w, BoundGrantDecision& out) -> Flow {
        if (!NodeAllowed(w, social.node, social.boot, kRoleSocial)) { out.result = kPeerUnauthorized; return Flow::Rollback; }
        const CharId ids[2] = { s, rc };
        const Result unb[2] = { kSenderUnbound, kRecipientUnbound };
        for (int i = 0; i < 2; ++i) {
            auto p = w.presence.find(ids[i]);
            if (p == w.presence.end() || !NodeAllowed(w, p->second.node, p->second.boot, kRoleMap)) { out.result = unb[i]; return Flow::Rollback; }
        }
        for (int i = 0; i < 2; ++i) if (!w.characters.count(ids[i])) { out.result = kNoCharacter; return Flow::Rollback; }
        const int64_t nowD = Now();
        for (int i = 0; i < 2; ++i) {
            const PresenceRow& p = w.presence[ids[i]];
            if (p.state != PresenceState::Online || p.logoutIntent || !BindingLive(w, p, ids[i], nowD)) { out.result = unb[i]; return Flow::Rollback; }
        }
        const PartyId party = PartyOfIn(w, s);
        if (party == 0) { out.result = Result::SenderNotMember; return Flow::Rollback; }
        if (PartyOfIn(w, rc) != party) { out.result = Result::RecipientNotMember; return Flow::Rollback; }
        BoundGrant g;
        g.party = party;
        g.partyGeneration = w.parties[party].party.generation;
        BoundGrantParty* sides[2] = { &g.sender, &g.recipient };
        for (int i = 0; i < 2; ++i) {
            const PresenceRow& p = w.presence[ids[i]];
            *sides[i] = BoundGrantParty{ ids[i], EpochIn(w, party, ids[i]), p.node, p.boot, p.leaseEpoch, p.presenceSeq };
        }
        const int64_t nowF = Now();
        if (nowF < nowD) return Flow::Io;
        for (int i = 0; i < 2; ++i)
            if (!BindingLive(w, w.presence[ids[i]], ids[i], nowF)) { out.result = unb[i]; return Flow::Rollback; }
        out.grant = g;
        return Flow::Rollback;  // read-only
    });
    if (res.value.result != Result::Ok) res.value.grant = BoundGrant{};
    if (res.status == Status::Ok && !ValidGrantDecision(res.value, s, rc)) return { Status::Io, {} };
    return res;
}

PaResult<Result> PartyAuthorityV15Model::AuthorizeBoundDelivery(PeerIdentity social, const BoundGrant& g)
{
    if (g.sender.id <= 0 || g.recipient.id <= 0 || g.party <= 0) return { Status::Ok, Result::InvalidId };
    return RunTx<Result>(0, social, false, [&](State& w, Result& out) -> Flow {
        if (!NodeAllowed(w, social.node, social.boot, kRoleSocial)) { out = kPeerUnauthorized; return Flow::Rollback; }
        const BoundGrantParty* sides[2] = { &g.sender, &g.recipient };
        const Result unb[2] = { kSenderUnbound, kRecipientUnbound };
        for (int i = 0; i < 2; ++i) {
            auto p = w.presence.find(sides[i]->id);
            if (p == w.presence.end() || !NodeAllowed(w, p->second.node, p->second.boot, kRoleMap)) { out = unb[i]; return Flow::Rollback; }
        }
        for (int i = 0; i < 2; ++i) if (!w.characters.count(sides[i]->id)) { out = kNoCharacter; return Flow::Rollback; }
        const int64_t nowD = Now();
        for (int i = 0; i < 2; ++i) {
            const PresenceRow& p = w.presence[sides[i]->id];
            if (p.state != PresenceState::Online || p.logoutIntent || !BindingLive(w, p, sides[i]->id, nowD)) { out = unb[i]; return Flow::Rollback; }
        }
        auto pit = w.parties.find(g.party);
        if (pit == w.parties.end()) { out = Result::NoSuchParty; return Flow::Rollback; }
        if (PartyOfIn(w, g.sender.id) != g.party) { out = Result::SenderNotMember; return Flow::Rollback; }
        if (PartyOfIn(w, g.recipient.id) != g.party) { out = Result::RecipientNotMember; return Flow::Rollback; }
        if (g.sender.membershipEpoch != EpochIn(w, g.party, g.sender.id)) { out = Result::SenderEpochMismatch; return Flow::Rollback; }
        if (g.recipient.membershipEpoch != EpochIn(w, g.party, g.recipient.id)) { out = Result::RecipientEpochMismatch; return Flow::Rollback; }
        if (g.partyGeneration != pit->second.party.generation) { out = Result::StaleGeneration; return Flow::Rollback; }
        for (int i = 0; i < 2; ++i) {
            const PresenceRow& p = w.presence[sides[i]->id];
            if (p.node != sides[i]->node || p.boot != sides[i]->boot || p.leaseEpoch != sides[i]->leaseEpoch ||
                p.presenceSeq != sides[i]->presenceSeq) {
                out = Result::SessionMismatch;
                return Flow::Rollback;
            }
        }
        const int64_t nowF = Now();
        if (nowF < nowD) return Flow::Io;
        for (int i = 0; i < 2; ++i)
            if (!BindingLive(w, w.presence[sides[i]->id], sides[i]->id, nowF)) { out = unb[i]; return Flow::Rollback; }
        out = Result::Ok;
        return Flow::Rollback;
    });
}

// ---- invariants ----

bool PartyAuthorityV15Model::CheckInvariants(std::string* why) const
{
    auto fail = [&](const std::string& m) { if (why) *why = m; return false; };
    const State& s = st_;
    for (auto& kv : s.presence) {
        const PresenceRow& p = kv.second;
        if (p.presenceSeq == 0) return fail("presence_seq 0");
        const bool bound = p.node != 0 && p.boot != 0 && p.leaseEpoch != 0;
        const bool zero = p.node == 0 && p.boot == 0 && p.leaseEpoch == 0;
        switch (p.state) {
        case PresenceState::Tombstone:
            if (!zero || p.offlineSinceDbMs != 0 || p.logoutIntent) return fail("state 0 fields");
            break;
        case PresenceState::Online:
            if (!bound || p.offlineSinceDbMs != 0) return fail("state 1 fields");
            break;
        case PresenceState::Offline:
            if (!bound || p.offlineSinceDbMs <= 0 || p.logoutIntent) return fail("state 2 fields");
            break;
        case PresenceState::Unbound:
            if (!zero || p.offlineSinceDbMs <= 0 || p.logoutIntent) return fail("state 3 fields");
            break;
        }
        if (p.state == PresenceState::Online || p.state == PresenceState::Offline) {  // I-PB
            auto l = s.leases.find(kv.first);
            if (l == s.leases.end() || l->second.partyEpoch != p.leaseEpoch) return fail("I-PB");
        }
    }
    for (auto& kv : s.leases) {
        const LeaseRow& l = kv.second;
        if (l.epoch == 0 || l.epoch > kMaxLeaseEpoch) return fail("lease epoch bounds");
        if (l.partyEndDbMs < 0 || (l.partyEndDbMs != 0 && l.partyEpoch == 0)) return fail("marker CHECK");
        if (l.partyEpoch != 0 && l.epoch == l.partyEpoch && l.expiresDbMs == 0 && l.partyEndDbMs == 0) return fail("I-END4");
    }
    for (auto& kv : s.tickets)
        if (kv.second.state == TicketState::Claimed && kv.second.finalizeByDbMs == 0) return fail("finalize_by");
    std::size_t members = 0;
    for (auto& kv : s.parties) {
        const auto& m = kv.second.party.members;
        if (m.empty() || m.size() > kMaxPartySize) return fail("party size");
        if (kv.second.party.generation == 0) return fail("generation 0");
        for (const Member& x : m) {
            ++members;
            auto it = s.memberOf.find(x.id);
            if (it == s.memberOf.end() || it->second != kv.first) return fail("memberOf");
            auto p = s.presence.find(x.id);
            if (p == s.presence.end() || p->second.state == PresenceState::Tombstone) return fail("I-TOMB");
            if (p->second.state == PresenceState::Online && p->second.logoutIntent) return fail("intent member");
        }
        if (!ILead(s, kv.first, cfg_.mutantForTest == LeaderGraceMutant::ILeadRequiresOnline)) return fail("I-LEAD");
    }
    if (members != s.memberOf.size()) return fail("memberOf size");
    for (auto& kv : s.invites) {
        const PendingInvite& v = kv.second;
        auto p = s.parties.find(v.party);
        if (p == s.parties.end() || p->second.party.members.front().id != v.inviter || PartyOfIn(s, v.target) != 0 ||
            v.target == v.inviter || kv.first != v.target)
            return fail("invite");
    }
    for (auto& a : s.dedupe) {
        if (a.second.size() > kDedupeSessionsKept) return fail("dedupe sessions");
        for (auto& t : a.second) {
            if (t.second.entries.size() > kDedupePerActor) return fail("dedupe entries");
            for (auto& e : t.second.entries) if (!RecordableResult(e.second.outcome.result)) return fail("dedupe result");
        }
    }
    return true;
}

}  // namespace mmo::core::partyauth::v15
