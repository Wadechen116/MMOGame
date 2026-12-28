// Shared engine of the party authority stores (owner: Claude lane). Mirrors Server/Core/PartyAuthorityCore.cpp
// rule by rule and in the same order; the differential test (tests/persistence/party_authority_store_cases.h)
// compares every result and the observable state against PartyAuthorityCore.
#include "PartyAuthorityStoreCommon.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#else
#include <sys/random.h>
#endif
#include <limits>
#include <optional>

namespace mmo::store::detail {

using namespace mmo::core::partyauth;

#define PA_TRY(x) do { if (!(x)) return std::nullopt; } while (0)

std::string EncodeDropped(const std::vector<uint64_t>& v)
{
    std::string s;
    for (std::size_t i = 0; i < v.size(); i++) {
        if (i) s += ',';
        s += std::to_string(v[i]);
    }
    return s;
}

bool DecodeDropped(const std::string& s, std::vector<uint64_t>& out)
{
    out.clear();
    std::size_t i = 0;
    while (i < s.size()) {
        std::size_t j = s.find(',', i);
        if (j == std::string::npos) j = s.size();
        if (j == i || j - i > 20) return false;
        uint64_t v = 0;
        for (std::size_t k = i; k < j; k++) {
            if (s[k] < '0' || s[k] > '9') return false;
            const uint64_t d = uint64_t(s[k] - '0');
            if (v > (std::numeric_limits<uint64_t>::max() - d) / 10) return false;
            v = v * 10 + d;
        }
        out.push_back(v);
        i = j + 1;
        if (j < s.size() && i == s.size()) return false;  // trailing comma
    }
    return true;
}

namespace {
Outcome R(Result r)
{
    Outcome o;
    o.result = r;
    return o;
}
constexpr uint64_t kU64Max = std::numeric_limits<uint64_t>::max();
}  // namespace

// One operation inside one open transaction. Every helper returns false (or nullopt) on a statement error.
class PartyAuthorityStoreBase::Engine {
public:
    Engine(PartyTx& t, const Config& cfg, const std::function<int64_t()>& clock) : t_(t), cfg_(cfg), clock_(clock) {}

    PartyTx& t_;
    const Config& cfg_;
    const std::function<int64_t()>& clock_;
    PaCounters c_;
    PaCounters loaded_;
    // v15 mode (R5.1 s5.1 M9): every op uses the decision clock now_d (no further clock read), the leader-only ops
    // and Accept refuse a pending_election party with LeaderPending, Delegate requires an eligible target.
    bool v15_ = false;
    int64_t nowD_ = 0;
    std::function<bool(CharId)> targetEligible_;
    CharId delegateTarget_ = 0;

    bool Now(int64_t& now)
    {
        if (v15_) { now = nowD_; return true; }
        if (clock_) { now = clock_(); return true; }
        return t_.NowMs(now);
    }
    bool Pending(PartyId p, bool& pending) { pending = false; return !v15_ || p == 0 || t_.LoadPending(p, pending); }

    bool Party_(PartyId p, bool& found, Party& x) { found = false; x = Party{}; return p == 0 || t_.LoadParty(p, found, x); }
    bool Generation(PartyId p, uint64_t& g)
    {
        bool f; Party x;
        if (!Party_(p, f, x)) return false;
        g = f ? x.generation : 0;
        return true;
    }
    bool Leader(PartyId p, CharId& l)
    {
        bool f; Party x;
        if (!Party_(p, f, x)) return false;
        l = f ? x.members.front().id : 0;
        return true;
    }

    bool Done(PartyId p, Outcome& o)
    {
        o.party = p;
        return Generation(p, o.generation);
    }

    bool DropBroken(PartyId p, CharId joined, std::vector<uint64_t>& dropped)
    {
        std::vector<PendingInvite> v;
        if (!t_.BrokenInvites(p, joined, v)) return false;
        for (const PendingInvite& i : v) {
            if (!t_.DeleteInvite(i.target)) return false;
            dropped.push_back(i.inviteId);
        }
        return true;
    }

    // Caller has checked nextParty != 0, nextEpoch != 0 and the party cap.
    bool NewParty(CharId leader, Outcome& o, PartyId& p)
    {
        p = c_.nextParty;
        c_.nextParty = (c_.nextParty == std::numeric_limits<PartyId>::max()) ? 0 : c_.nextParty + 1;
        const uint64_t e = c_.nextEpoch;
        c_.nextEpoch = (c_.nextEpoch == kU64Max) ? 0 : c_.nextEpoch + 1;
        o.epoch = e;
        return t_.InsertParty(p, Party{ { Member{ leader, e } }, 1 });
    }

    // Caller has checked nextEpoch != 0, the size cap and the generation bound.
    bool AddMember(PartyId p, Party x, CharId who, Outcome& o)
    {
        const uint64_t e = c_.nextEpoch;
        c_.nextEpoch = (c_.nextEpoch == kU64Max) ? 0 : c_.nextEpoch + 1;
        const uint64_t old = x.generation;
        x.members.push_back({ who, e });
        ++x.generation;
        o.epoch = e;
        return t_.UpdateParty(p, old, x);
    }

    bool RemoveMember(PartyId p, Party x, CharId who)
    {
        const uint64_t old = x.generation;
        x.members.erase(std::find_if(x.members.begin(), x.members.end(), [&](const Member& m) { return m.id == who; }));
        if (x.members.empty()) return t_.DeleteParty(p, old);
        ++x.generation;
        return t_.UpdateParty(p, old, x);
    }

    // ---- op bodies (PartyAuthorityCore.cpp, same order) ----

    std::optional<Outcome> Create(CharId a)
    {
        PartyId cur;
        PA_TRY(t_.PartyOf(a, cur));
        if (cur != 0) return R(Result::AlreadyInParty);
        uint64_t n;
        PA_TRY(t_.CountParties(n));
        if (n >= cfg_.maxParties) return R(Result::CapReached);
        if (c_.nextParty == 0 || c_.nextEpoch == 0) return R(Result::IdsExhausted);
        Outcome o;
        PartyId p;
        PA_TRY(NewParty(a, o, p));
        PA_TRY(DropBroken(p, a, o.droppedInvites));  // invites to the actor
        PA_TRY(Done(p, o));
        return o;
    }

    std::optional<Outcome> Invite(CharId inviter, CharId target)
    {
        if (target <= 0) return R(Result::InvalidId);
        int64_t now;
        PA_TRY(Now(now));
        if (now < 0 || now > std::numeric_limits<int64_t>::max() - cfg_.inviteTtlMs) return R(Result::InvalidTime);
        if (inviter == target) return R(Result::SelfTarget);
        PartyId p;
        PA_TRY(t_.PartyOf(inviter, p));
        if (p != 0) {
            bool f; Party x;
            PA_TRY(Party_(p, f, x));
            if (!f || x.members.front().id != inviter) return R(Result::NotLeader);
            bool pend = false;
            PA_TRY(Pending(p, pend));
            if (pend) return R(v15::kLeaderPending);
            if (x.members.size() >= kMaxPartySize) return R(Result::PartyFull);
        }
        PartyId tp;
        PA_TRY(t_.PartyOf(target, tp));
        if (tp != 0) return R(Result::TargetInParty);
        bool has; PendingInvite old;
        PA_TRY(t_.InviteFor(target, has, old));
        if (has && now < old.expiresAtMs) return R(Result::InvitePending);
        uint64_t live;
        PA_TRY(t_.CountLiveInvites(now, live));
        if (live >= cfg_.maxInvites) return R(Result::CapReached);
        if (c_.nextInvite == 0) return R(Result::IdsExhausted);
        if (p == 0) {
            uint64_t n;
            PA_TRY(t_.CountParties(n));
            if (n >= cfg_.maxParties) return R(Result::CapReached);
            if (c_.nextParty == 0 || c_.nextEpoch == 0) return R(Result::IdsExhausted);
        }

        Outcome o;
        if (has) {
            o.droppedInvites.push_back(old.inviteId);
            PA_TRY(t_.DeleteInvite(target));
        }
        uint64_t total;
        PA_TRY(t_.CountInvites(total));
        if (total >= cfg_.maxInvites) {
            std::vector<PendingInvite> ex;
            PA_TRY(t_.ExpiredInvites(now, ex));
            for (const PendingInvite& e : ex) {
                PA_TRY(t_.DeleteInvite(e.target));
                o.droppedInvites.push_back(e.inviteId);
            }
        }
        PartyId party = p;
        if (party == 0) {
            PA_TRY(NewParty(inviter, o, party));
            PA_TRY(DropBroken(party, inviter, o.droppedInvites));
        }
        const uint64_t id = c_.nextInvite;
        c_.nextInvite = (c_.nextInvite == kU64Max) ? 0 : c_.nextInvite + 1;
        PA_TRY(t_.InsertInvite(PendingInvite{ id, inviter, target, party, now + cfg_.inviteTtlMs }));
        o.inviteId = id;
        PA_TRY(Done(party, o));
        return o;
    }

    std::optional<Outcome> Decline(CharId actor, uint64_t inviteId)
    {
        bool has; PendingInvite inv;
        PA_TRY(t_.InviteFor(actor, has, inv));
        if (!has) return R(Result::NoInvite);
        if (inv.inviteId != inviteId) return R(Result::InviteMismatch);
        int64_t now;
        PA_TRY(Now(now));
        const bool expired = now >= inv.expiresAtMs;
        PA_TRY(t_.DeleteInvite(actor));
        return R(expired ? Result::Expired : Result::Ok);
    }

    std::optional<Outcome> Accept(CharId invitee, uint64_t inviteId)
    {
        bool has; PendingInvite inv;
        PA_TRY(t_.InviteFor(invitee, has, inv));
        if (!has) return R(Result::NoInvite);
        if (inv.inviteId != inviteId) return R(Result::InviteMismatch);
        int64_t now;
        PA_TRY(Now(now));
        if (now >= inv.expiresAtMs) { PA_TRY(t_.DeleteInvite(invitee)); return R(Result::Expired); }
        PartyId cur;
        PA_TRY(t_.PartyOf(invitee, cur));
        if (cur != 0) { PA_TRY(t_.DeleteInvite(invitee)); return R(Result::TargetInParty); }
        bool f; Party x;
        PA_TRY(Party_(inv.party, f, x));
        const CharId leader = f ? x.members.front().id : 0;
        if (leader != inv.inviter || inv.inviter == invitee) { PA_TRY(t_.DeleteInvite(invitee)); return R(Result::InviteStale); }
        if (x.members.size() >= kMaxPartySize) { PA_TRY(t_.DeleteInvite(invitee)); return R(Result::PartyFull); }
        bool pend = false;
        PA_TRY(Pending(inv.party, pend));
        if (pend) return R(v15::kLeaderPending);  // invite kept
        if (c_.nextEpoch == 0 || x.generation == kU64Max) return R(Result::IdsExhausted);  // invite kept (as the core)
        PA_TRY(t_.DeleteInvite(invitee));
        Outcome o;
        PA_TRY(AddMember(inv.party, x, invitee, o));
        PA_TRY(DropBroken(inv.party, invitee, o.droppedInvites));
        PA_TRY(Done(inv.party, o));
        return o;
    }

    std::optional<Outcome> Leave(CharId actor)
    {
        PartyId p;
        PA_TRY(t_.PartyOf(actor, p));
        if (p == 0) return R(Result::NotMember);
        bool f; Party x;
        PA_TRY(Party_(p, f, x));
        if (!f) return std::nullopt;  // member row without party row: integrity failure, never a business result
        if (x.generation == kU64Max) return R(Result::IdsExhausted);
        Outcome o;
        PA_TRY(RemoveMember(p, x, actor));
        PA_TRY(DropBroken(p, 0, o.droppedInvites));
        PA_TRY(Done(p, o));
        return o;
    }

    // Kick and Delegate share the leader/target checks.
    std::optional<Outcome> LeaderOp(CharId leader, CharId target, bool kick)
    {
        if (target <= 0) return R(Result::InvalidId);
        PartyId p;
        PA_TRY(t_.PartyOf(leader, p));
        if (p == 0) return R(Result::NotMember);
        bool f; Party x;
        PA_TRY(Party_(p, f, x));
        if (!f) return std::nullopt;
        if (x.members.front().id != leader) return R(Result::NotLeader);
        if (target == leader) return R(Result::SelfTarget);
        PartyId tp;
        PA_TRY(t_.PartyOf(target, tp));
        if (tp != p) return R(Result::NotMember);
        bool pend = false;
        PA_TRY(Pending(p, pend));
        if (pend) return R(v15::kLeaderPending);
        if (x.generation == kU64Max) return R(Result::IdsExhausted);
        if (v15_ && !kick) {
            if (!targetEligible_ || !targetEligible_(target)) return R(v15::kTargetUnbound);  // at now_d: recorded
            delegateTarget_ = target;
        }
        Outcome o;
        if (kick) {
            PA_TRY(RemoveMember(p, x, target));
        } else {
            Party y = x;
            auto t = std::find_if(y.members.begin(), y.members.end(), [&](const Member& m) { return m.id == target; });
            std::rotate(y.members.begin(), t, t + 1);
            ++y.generation;
            PA_TRY(t_.UpdateParty(p, x.generation, y));
        }
        PA_TRY(DropBroken(p, 0, o.droppedInvites));  // kick: none can break; delegate: the old leader's invites
        PA_TRY(Done(p, o));
        return o;
    }
};

#undef PA_TRY

template <class F>
PaResult<Outcome> PartyAuthorityStoreBase::Mutate(RequestIdentity rq, const RequestBody& body, F&& exec)
{
    PaResult<Outcome> out;
    if (rq.actor <= 0 || rq.sessionGeneration == 0 || rq.requestId == 0) {
        out.status = StoreStatus::Ok;
        out.value = R(Result::InvalidId);
        return out;
    }
    std::unique_ptr<PartyTx> t = BeginTx(true);
    if (!t) return NoTx(out);
    Engine e(*t, cfg_, testClock_);
    if (!t->LockCounters(true, e.c_)) return out;  // v14 fixture path: the writer lock (L6) first, then only L7
    e.loaded_ = e.c_;

    // 2. dedupe hit in that (actor, session) table: replay or conflict, nothing changes.
    bool found = false;
    PaDedupeRow row;
    if (!t->FindRequest(rq, found, row)) return out;
    if (found) {
        out.status = StoreStatus::Ok;
        if (!(row.body == body)) { out.value = R(Result::RequestConflict); return out; }
        out.value = row.outcome;
        out.value.replayed = true;
        return out;
    }
    // 3. session fencing: only the current authoritative session may execute a new request.
    bool hasPr = false;
    Presence pr;
    if (!t->LoadPresence(rq.actor, hasPr, pr)) return out;
    if (!hasPr || pr.sessionGeneration != rq.sessionGeneration) {
        out.status = StoreStatus::Ok;
        out.value = R(Result::StaleSession);
        return out;
    }
    // 4. high-water of this session.
    uint64_t hw = 0;
    if (!t->HighWater(rq.actor, rq.sessionGeneration, hw)) return out;
    if (rq.requestId <= hw) {
        out.status = StoreStatus::Ok;
        out.value = R(Result::RequestExpired);
        return out;
    }
    // 5. generation CAS of the actor's current party, 6. the op.
    PartyId ap;
    uint64_t ag;
    if (!t->PartyOf(rq.actor, ap) || !e.Generation(ap, ag)) return out;
    std::optional<Outcome> o;
    if (body.expectedGeneration != ag) o = R(Result::StaleGeneration);
    else o = exec(e);
    if (!o) return out;
    // Record (refusals included) in the same transaction; evict the lowest ids beyond kDedupePerActor.
    if (e.c_.nextParty != e.loaded_.nextParty || e.c_.nextInvite != e.loaded_.nextInvite ||
        e.c_.nextEpoch != e.loaded_.nextEpoch) {
        if (!t->SaveCounters(e.c_)) return out;
    }
    if (!t->SaveRequest(rq, PaDedupeRow{ body, *o })) return out;
    std::vector<uint64_t> ids;
    if (!t->RequestIds(rq.actor, rq.sessionGeneration, ids)) return out;
    if (ids.size() > kDedupePerActor) {
        std::sort(ids.begin(), ids.end());
        for (std::size_t i = 0; i + kDedupePerActor < ids.size(); i++)
            if (!t->DeleteRequest(rq.actor, rq.sessionGeneration, ids[i])) return out;
    }
    if (!t->Commit()) return out;
    out.status = StoreStatus::Ok;
    out.value = *o;
    return out;
}

PaResult<Outcome> PartyAuthorityStoreBase::Create(RequestIdentity rq, uint64_t expectedGeneration)
{
    return Mutate(rq, RequestBody{ Op::Create, 0, 0, expectedGeneration }, [&](Engine& e) { return e.Create(rq.actor); });
}

PaResult<Outcome> PartyAuthorityStoreBase::Invite(RequestIdentity rq, uint64_t expectedGeneration, CharId target)
{
    return Mutate(rq, RequestBody{ Op::Invite, target, 0, expectedGeneration },
                  [&](Engine& e) { return e.Invite(rq.actor, target); });
}

PaResult<Outcome> PartyAuthorityStoreBase::Accept(RequestIdentity rq, uint64_t expectedGeneration, uint64_t inviteId)
{
    return Mutate(rq, RequestBody{ Op::Accept, 0, inviteId, expectedGeneration },
                  [&](Engine& e) { return e.Accept(rq.actor, inviteId); });
}

PaResult<Outcome> PartyAuthorityStoreBase::Decline(RequestIdentity rq, uint64_t expectedGeneration, uint64_t inviteId)
{
    return Mutate(rq, RequestBody{ Op::Decline, 0, inviteId, expectedGeneration },
                  [&](Engine& e) { return e.Decline(rq.actor, inviteId); });
}

PaResult<Outcome> PartyAuthorityStoreBase::Leave(RequestIdentity rq, uint64_t expectedGeneration)
{
    return Mutate(rq, RequestBody{ Op::Leave, 0, 0, expectedGeneration }, [&](Engine& e) { return e.Leave(rq.actor); });
}

PaResult<Outcome> PartyAuthorityStoreBase::Kick(RequestIdentity rq, uint64_t expectedGeneration, CharId target)
{
    return Mutate(rq, RequestBody{ Op::Kick, target, 0, expectedGeneration },
                  [&](Engine& e) { return e.LeaderOp(rq.actor, target, true); });
}

PaResult<Outcome> PartyAuthorityStoreBase::Delegate(RequestIdentity rq, uint64_t expectedGeneration, CharId target)
{
    return Mutate(rq, RequestBody{ Op::Delegate, target, 0, expectedGeneration },
                  [&](Engine& e) { return e.LeaderOp(rq.actor, target, false); });
}

PaResult<Result> PartyAuthorityStoreBase::FinalizePresence(CharId who, uint32_t node, uint64_t boot,
                                                           uint64_t sessionGeneration)
{
    PaResult<Result> out;
    if (who <= 0) { out.status = StoreStatus::Ok; out.value = Result::InvalidId; return out; }
    std::unique_ptr<PartyTx> t = BeginTx(true);
    if (!t) return NoTx(out);
    PaCounters lockOnly;  // PG: takes the writer lock row; SQLite: already locked by BEGIN IMMEDIATE
    if (!t->LockCounters(true, lockOnly)) return out;
    bool has = false;
    Presence cur;
    if (!t->LoadPresence(who, has, cur)) return out;
    const uint64_t curGen = has ? cur.sessionGeneration : 0;
    if (sessionGeneration <= curGen) { out.status = StoreStatus::Ok; out.value = Result::StaleSession; return out; }
    // v15 schema: an online row needs a non-zero binding (fixture-only divergence from the v14 Core, see the header).
    if (node == 0 || boot == 0) { out.status = StoreStatus::Ok; out.value = Result::InvalidId; return out; }
    if (!t->SavePresence(who, Presence{ node, boot, sessionGeneration })) return out;
    // Retention follows presence: keep only the new and the immediately previous session tables.
    if (!t->RetainSessions(who, sessionGeneration, curGen != 0 ? curGen : sessionGeneration)) return out;
    if (!t->Commit()) return out;
    out.status = StoreStatus::Ok;
    out.value = Result::Ok;
    return out;
}

namespace {
bool EpochIn(const Party& x, CharId id, uint64_t& e)
{
    e = 0;
    for (const Member& m : x.members) if (m.id == id) { e = m.epoch; return true; }
    return true;
}
}  // namespace

PaResult<Result> PartyAuthorityStoreBase::AuthorizeDelivery(const Grant& g)
{
    PaResult<Result> out;
    auto done = [&](Result r) { out.status = StoreStatus::Ok; out.value = r; return out; };
    if (g.sender.id <= 0 || g.recipient.id <= 0 || g.party <= 0) return done(Result::InvalidId);
    std::unique_ptr<PartyTx> t = BeginTx(false);
    if (!t) return NoTx(out);
    bool f = false;
    Party x;
    if (!t->LoadParty(g.party, f, x)) return out;
    if (!f) return done(Result::NoSuchParty);
    PartyId sp, rp;
    if (!t->PartyOf(g.sender.id, sp) || !t->PartyOf(g.recipient.id, rp)) return out;
    if (sp != g.party) return done(Result::SenderNotMember);
    if (rp != g.party) return done(Result::RecipientNotMember);
    uint64_t se, re;
    EpochIn(x, g.sender.id, se);
    EpochIn(x, g.recipient.id, re);
    if (g.sender.membershipEpoch != se) return done(Result::SenderEpochMismatch);
    if (g.recipient.membershipEpoch != re) return done(Result::RecipientEpochMismatch);
    if (g.partyGeneration != x.generation) return done(Result::StaleGeneration);
    bool hs = false, hr = false;
    Presence ps, pr;
    if (!t->LoadPresence(g.sender.id, hs, ps) || !t->LoadPresence(g.recipient.id, hr, pr)) return out;
    if (!hs || !hr) return done(Result::NoPresence);
    if (ps.sessionGeneration != g.sender.sessionGeneration) return done(Result::SessionMismatch);
    if (pr.sessionGeneration != g.recipient.sessionGeneration) return done(Result::SessionMismatch);
    return done(Result::Ok);
}

PaResult<Grant> PartyAuthorityStoreBase::CurrentGrant(CharId sender, CharId recipient)
{
    PaResult<Grant> out;
    std::unique_ptr<PartyTx> t = BeginTx(false);
    if (!t) return NoTx(out);
    Grant g;
    if (!t->PartyOf(sender, g.party)) return out;
    bool f = false;
    Party x;
    if (g.party != 0 && !t->LoadParty(g.party, f, x)) return out;
    g.partyGeneration = f ? x.generation : 0;
    auto fill = [&](GrantParty& e, CharId id) -> bool {
        e.id = id;
        PartyId p;
        if (!t->PartyOf(id, p)) return false;
        bool pf = false;
        Party px;
        if (p != 0 && !t->LoadParty(p, pf, px)) return false;
        EpochIn(px, id, e.membershipEpoch);
        bool hp = false;
        Presence pr;
        if (!t->LoadPresence(id, hp, pr)) return false;
        e.sessionGeneration = hp ? pr.sessionGeneration : 0;
        return true;
    };
    if (!fill(g.sender, sender) || !fill(g.recipient, recipient)) return out;
    out.status = StoreStatus::Ok;
    out.value = g;
    return out;
}

PaResult<PartyId> PartyAuthorityStoreBase::PartyOf(CharId id)
{
    PaResult<PartyId> out;
    std::unique_ptr<PartyTx> t = BeginTx(false);
    if (!t) return NoTx(out);
    if (!t->PartyOf(id, out.value)) return out;
    out.status = StoreStatus::Ok;
    return out;
}

PaResult<std::optional<Party>> PartyAuthorityStoreBase::FindParty(PartyId p)
{
    PaResult<std::optional<Party>> out;
    std::unique_ptr<PartyTx> t = BeginTx(false);
    if (!t) return NoTx(out);
    bool f = false;
    Party x;
    if (!t->LoadParty(p, f, x)) return out;
    if (f) out.value = x;
    out.status = StoreStatus::Ok;
    return out;
}

PaResult<std::optional<Presence>> PartyAuthorityStoreBase::PresenceOf(CharId id)
{
    PaResult<std::optional<Presence>> out;
    std::unique_ptr<PartyTx> t = BeginTx(false);
    if (!t) return NoTx(out);
    bool f = false;
    Presence x;
    if (!t->LoadPresence(id, f, x)) return out;
    if (f) out.value = x;
    out.status = StoreStatus::Ok;
    return out;
}

PaResult<std::optional<PendingInvite>> PartyAuthorityStoreBase::InviteFor(CharId target)
{
    PaResult<std::optional<PendingInvite>> out;
    std::unique_ptr<PartyTx> t = BeginTx(false);
    if (!t) return NoTx(out);
    bool f = false;
    PendingInvite x{};
    if (!t->InviteFor(target, f, x)) return out;
    if (f) out.value = x;
    out.status = StoreStatus::Ok;
    return out;
}

PaResult<PartyAuthoritySnapshot> PartyAuthorityStoreBase::Snapshot()
{
    PaResult<PartyAuthoritySnapshot> out;
    std::unique_ptr<PartyTx> t = BeginTx(false);
    if (!t) return NoTx(out);
    PaCounters c;
    PartyAuthoritySnapshot& s = out.value;
    if (!t->LoadCounters(c) || !t->AllParties(s.parties) || !t->AllInvites(s.invites) || !t->AllPresences(s.presences))
        return out;
    s.nextPartyId = c.nextParty;
    s.nextInviteId = c.nextInvite;
    s.nextEpoch = c.nextEpoch;
    out.status = StoreStatus::Ok;
    return out;
}

PaResult<DedupeStats> PartyAuthorityStoreBase::Dedupe(CharId actor)
{
    PaResult<DedupeStats> out;
    std::unique_ptr<PartyTx> t = BeginTx(false);
    if (!t) return NoTx(out);
    if (!t->DedupeCounts(actor, out.value)) return out;
    out.status = StoreStatus::Ok;
    return out;
}

bool PartyAuthorityStoreBase::SetCountersForTest(PartyId nextPartyId, uint64_t nextInviteId, uint64_t nextEpoch)
{
    std::unique_ptr<PartyTx> t = BeginTx(true);
    PaCounters c;
    if (!t || !t->LockCounters(true, c)) return false;
    c.nextParty = nextPartyId;
    c.nextInvite = nextInviteId;
    c.nextEpoch = nextEpoch;
    return t->SaveCounters(c) && t->Commit();
}

bool PartyAuthorityStoreBase::SetGenerationForTest(PartyId p, uint64_t generation)
{
    std::unique_ptr<PartyTx> t = BeginTx(true);
    PaCounters c;
    if (!t || !t->LockCounters(true, c)) return false;
    return t->SetGeneration(p, generation) && t->Commit();
}


// =====================================================================================================================
// v15 peer-authorized engine (R5.1). Mirrors the pure reference model Server/Core/PartyAuthorityV15Model.cpp rule by
// rule and in the same order (including the order of clock reads and entropy draws, so a scripted clock/entropy
// gives identical results); the differential test (tests/persistence/party_authority_v15_cases.h) compares every
// result and the complete stored state against the model. Each attempt is ONE transaction:
//   plan (unlocked reads) -> L1 registry FOR SHARE (ascending node) -> L2 characters FOR SHARE (ascending) ->
//   L3 character_leases (ascending; FOR UPDATE only for a lease the op writes) -> L4 transfer_tickets (ascending
//   character, transfer_id order) -> L6 party_auth_counters -> L7 party rows; plan validation; decision clock
//   now_d; the op on an in-memory working set of the locked rows; every write with an exact affected-row check;
//   FC/FR (re-read of the predicate rows + a fresh clock now_f); COMMIT. No row is locked after L6.
// =====================================================================================================================

}  // namespace mmo::store::detail
namespace mmo::store {
bool OsElectionEntropy::Next64(uint64_t& out)
{
#if defined(_WIN32)
    return BCRYPT_SUCCESS(BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&out), sizeof(out),
                                          BCRYPT_USE_SYSTEM_PREFERRED_RNG));
#else
    unsigned char* p = reinterpret_cast<unsigned char*>(&out);
    std::size_t got = 0;
    while (got < sizeof(out)) {
        const ssize_t n = getrandom(p + got, sizeof(out) - got, 0);
        if (n <= 0) return false;
        got += std::size_t(n);
    }
    return true;
#endif
}
}  // namespace mmo::store
namespace mmo::store::detail {

namespace {
using v15::LeaseRow;
using v15::PresenceRow;
using v15::PresenceState;
using v15::TicketState;
enum class Flow : uint8_t { Commit, Rollback, Restart, Io };
constexpr int64_t kI64Max = std::numeric_limits<int64_t>::max();

void Tombstone(PresenceRow& p)
{
    p.state = PresenceState::Tombstone;
    p.node = p.boot = p.leaseEpoch = 0;
    p.offlineSinceDbMs = 0;
    p.logoutIntent = false;
}
bool BadAuth(const MutationAuth& a)
{
    return a.who.actor <= 0 || a.who.leaseEpoch == 0 || a.who.sessionGeneration == 0 || a.who.presenceSeq == 0 ||
           a.map.node == 0 || a.map.boot == 0;
}
bool Zero16(const TransferId16& v)
{
    for (uint8_t b : v) if (b) return false;
    return true;
}
// DAL-side assertion of the receipt / BoundGrant shape invariants (independent of the model's code).
bool ReceiptShapeOk(const PresenceReceipt& r)
{
    if (r.result != Result::Ok) return r.presenceSeq == 0 && !r.replayed && !r.graceExpiredLeave;
    return r.presenceSeq != 0 && !(r.replayed && r.graceExpiredLeave);
}
bool GrantShapeOk(const BoundGrantDecision& d, CharId s, CharId r)
{
    if (d.result != Result::Ok) return d.grant == BoundGrant{};
    auto side = [](const BoundGrantParty& x, CharId id) {
        return x.id == id && x.id > 0 && x.membershipEpoch && x.node && x.boot && x.leaseEpoch && x.presenceSeq;
    };
    return d.grant.party > 0 && d.grant.partyGeneration != 0 && side(d.grant.sender, s) && side(d.grant.recipient, r);
}
PresenceReceipt CanonicalReceipt(const PresenceReceipt& r)
{
    if (r.result == Result::Ok) return r;
    PresenceReceipt c;
    c.result = r.result;
    return c;
}
}  // namespace

#define V_TRY(x) do { if (!(x)) return Flow::Io; } while (0)

class PartyAuthorityStoreBase::V15 {
public:
    explicit V15(PartyAuthorityStoreBase& b) : b_(b) {}
    PartyAuthorityStoreBase& b_;
    std::unique_ptr<PartyTx> t_;
    // v15 phase 3 C3c: a refused BeginV15 -> StoreStatus::OwnershipLost (for the free RunGrant; NoTx is protected).
    template <typename T> PaResult<T>& NoTx(PaResult<T>& r) const { return b_.NoTx(r); }

    // ---- working set of the locked rows
    std::map<uint64_t, PaNodeRow> nodes;
    std::set<CharId> chars;
    std::map<CharId, LeaseRow> leases;
    std::map<CharId, PresenceRow> pres, pres0;
    std::map<CharId, std::vector<PaTicket>> tix;
    PartyId party = 0;
    bool partyFound = false;
    Party s0, s1;
    bool pend0 = false, pend1 = false, deleted = false, elected = false;
    // ---- FC subjects
    int64_t nowD = 0;
    bool fenceActor = false;
    CharId fcActor = 0;
    PeerIdentity fcOwner;
    uint64_t fcEpoch = 0;
    CharId delegateTarget = 0;
    bool checkFinalizeBy = false;
    TransferId16 fbTicket{};
    std::vector<CharId> winners;
    std::vector<int64_t> graceDeadlines;

    void Clear()
    {
        t_.reset();
        nodes.clear(); chars.clear(); leases.clear(); pres.clear(); pres0.clear(); tix.clear();
        party = 0; partyFound = false; s0 = s1 = Party{}; pend0 = pend1 = deleted = elected = false;
        nowD = 0; fenceActor = false; fcActor = 0; fcOwner = {}; fcEpoch = 0; delegateTarget = 0;
        checkFinalizeBy = false; fbTicket = {}; winners.clear(); graceDeadlines.clear();
    }
    bool Now(int64_t& n)
    {
        if (b_.testClock_) { n = b_.testClock_(); return true; }
        return t_->NowMs(n);
    }
    bool FcNow(int64_t& n)
    {
        if (b_.preFc_) b_.preFc_();
        return Now(n);
    }

    // ---- plan (R5.1 s8.3 step 1): unlocked reads in the open transaction
    struct Plan {
        PartyId party = 0;
        std::vector<CharId> members;
        std::set<uint64_t> nodes;
        std::set<CharId> ps;
    };
    bool MakePlan(CharId actor, uint64_t peerNode, const std::vector<CharId>& extra, Plan& pl)
    {
        pl = Plan{};
        if (peerNode != 0) pl.nodes.insert(peerNode);
        if (actor > 0) pl.ps.insert(actor);
        for (CharId c : extra) if (c > 0) pl.ps.insert(c);
        if (actor > 0) {
            if (!t_->PartyOf(actor, pl.party)) return false;
            if (pl.party != 0) {
                bool f = false;
                Party x;
                if (!t_->LoadParty(pl.party, f, x)) return false;
                if (f) for (const Member& m : x.members) { pl.members.push_back(m.id); pl.ps.insert(m.id); }
            }
        }
        for (CharId c : pl.ps) {
            bool f = false;
            PresenceRow p;
            if (!t_->LoadPresenceV15(c, f, p)) return false;
            if (f && p.node != 0) pl.nodes.insert(p.node);
        }
        return true;
    }
    // s8.3 step 4: the validated plan must be covered by the locked one.
    bool Holds(const Plan& pl, CharId actor, uint64_t peerNode, const std::vector<CharId>& extra, bool& ok)
    {
        Plan now;
        if (!MakePlan(actor, peerNode, extra, now)) return false;
        ok = now.party == pl.party && now.members == pl.members;
        for (CharId c : now.ps) ok = ok && pl.ps.count(c);
        for (uint64_t n : now.nodes) ok = ok && pl.nodes.count(n);
        return true;
    }

    // ---- locks in the global order, then the L7 reads
    struct LockOpts {
        CharId leaseX = 0;                // lease FOR UPDATE (the op writes it)
        bool tickets = false;             // L4 of the planned set
        const TransferId16* ticketX = nullptr;  // FOR UPDATE ticket of `actor`
        bool countersX = true;            // L6 mode
    };
    bool Lock(const Plan& pl, CharId actor, const LockOpts& o)
    {
        for (uint64_t n : pl.nodes) if (!t_->LockNode(n, nodes[n])) return false;
        for (CharId c : pl.ps) {
            bool ex = false;
            if (!t_->LockCharacter(c, ex)) return false;
            if (ex) chars.insert(c);
        }
        for (CharId c : pl.ps) {
            bool f = false;
            LeaseRow l;
            if (!t_->LockLease(c, c == o.leaseX, f, l)) return false;
            if (f) leases[c] = l;
        }
        if (o.tickets)
            for (CharId c : pl.ps) if (!t_->LockTickets(c, c == actor ? o.ticketX : nullptr, tix[c])) return false;
        PaCounters cc;
        if (!t_->LockCounters(o.countersX, cc)) return false;
        for (CharId c : pl.ps) {
            bool f = false;
            PresenceRow p;
            if (!t_->LoadPresenceV15(c, f, p)) return false;
            if (f) { pres[c] = p; pres0[c] = p; }
        }
        if (actor > 0) {
            if (!t_->PartyOf(actor, party)) return false;
            if (party != 0) {
                if (!t_->LoadParty(party, partyFound, s0) || !partyFound) return false;  // member without party: Io
                if (!t_->LoadPending(party, pend0)) return false;
                s1 = s0;
                pend1 = pend0;
            }
        }
        return true;
    }

    // ---- predicates on the locked rows
    bool NodeAllowed(uint64_t node, uint64_t boot, uint8_t role) const
    {
        if (node == 0 || boot == 0) return false;
        auto it = nodes.find(node);
        if (it == nodes.end()) return false;  // never planned/locked: not evidence of anything
        const PaNodeRow& n = it->second;
        return n.reg && n.pol && n.r.activeBoot == boot && n.r.role == role && n.r.registrationEpoch != 0 &&
               n.p.enabled && n.p.role == role;
    }
    bool BindingLive(CharId c, const PresenceRow& p, int64_t now) const
    {
        auto l = leases.find(c);
        return l != leases.end() && l->second.ownerNode == p.node && l->second.ownerBoot == p.boot &&
               l->second.epoch == p.leaseEpoch && l->second.expiresDbMs > now;
    }
    bool Eligible(CharId c, int64_t now) const
    {
        auto p = pres.find(c);
        if (p == pres.end() || p->second.state != PresenceState::Online || p->second.logoutIntent) return false;
        return BindingLive(c, p->second, now) && NodeAllowed(p->second.node, p->second.boot, v15::kRoleMap) &&
               chars.count(c) != 0;
    }
    Result Fence(CharId c, PeerIdentity owner, uint64_t epoch, int64_t now) const
    {
        auto l = leases.find(c);
        if (l == leases.end() || l->second.ownerNode != owner.node || l->second.ownerBoot != owner.boot ||
            l->second.epoch != epoch)
            return v15::kLeaseNotOwner;
        if (l->second.expiresDbMs <= now) return v15::kLeaseExpired;
        return Result::Ok;
    }
    int64_t Deadline(int64_t origin) const
    {
        return origin > kI64Max - b_.graceMs_ ? kI64Max : origin + b_.graceMs_;
    }

    // ---- the actor's party, edited in memory; written once by WriteParty (GEN-1 / GEN-2)
    PartyId PartyOfW(CharId c) const
    {
        if (party == 0 || deleted) return 0;
        for (const Member& m : s1.members) if (m.id == c) return party;
        return 0;
    }
    bool WithinGrace(CharId c, int64_t now, int64_t& d) const
    {
        d = 0;
        auto pi = pres.find(c);
        if (pi == pres.end()) return false;
        const PresenceRow& P = pi->second;
        if (P.state == PresenceState::Online) {
            // model WithinGraceIn (rc5blockers issue 2): an ended binding (expired lease / ended ticket) has the
            // s9.3 derived origin; its grace runs from there. Live / in flight: no deadline yet.
            if (P.logoutIntent) return false;
            const v15::OriginResult o = Origin(c, now);
            if (o.kind != v15::OriginKind::Origin) return true;
            d = Deadline(o.origin);
            return now < d;
        }
        if (P.state != PresenceState::Offline && P.state != PresenceState::Unbound) return false;
        d = Deadline(P.offlineSinceDbMs);
        return now < d;
    }
    // s9.5; false = Io (entropy failure or 16 rejections).
    // graceExpiry (R-39 Phase 0, model Elect): nobody eligible -> the earliest-joined remaining member (smallest
    // membership epoch) leads, without pending_election and without a winner FC entry; invites dropped as on an
    // election.
    bool Elect(CharId departing, int64_t now, bool graceExpiry = false)
    {
        std::vector<CharId> e;
        for (const Member& m : s1.members) if (m.id != departing && Eligible(m.id, now)) e.push_back(m.id);
        if (e.empty() && graceExpiry) {
            // Only members still within their OWN grace (model WithinGraceIn; Codex review 2026-12-28): an expired
            // but not yet swept member is skipped; nobody within grace -> the party is deleted.
            auto t = s1.members.end();
            int64_t td = 0;
            for (auto it = s1.members.begin(); it != s1.members.end(); ++it) {
                if (it->id == departing) continue;
                int64_t d = 0;
                if (!WithinGrace(it->id, now, d)) continue;
                if (t == s1.members.end() || it->epoch < t->epoch) { t = it; td = d; }
            }
            if (t == s1.members.end()) { deleted = true; return true; }
            if (td != 0) graceDeadlines.push_back(td);
            std::rotate(s1.members.begin(), t, t + 1);
            pend1 = false;
            elected = true;
            return true;
        }
        if (e.empty()) { pend1 = true; return true; }
        const uint64_t n = e.size();
        const uint64_t rem = (uint64_t(0) - n) % n;  // 2^64 mod n
        for (int i = 0; i < v15::kMaxDraws; ++i) {
            uint64_t r = 0;
            if (!b_.entropy_->Next64(r)) return false;
            if (r > kU64Max - rem) continue;  // bias region: rejected
            const CharId w = e[std::size_t(r % n)];
            auto it = std::find_if(s1.members.begin(), s1.members.end(), [&](const Member& m) { return m.id == w; });
            std::rotate(s1.members.begin(), it, it + 1);
            pend1 = false;
            elected = true;  // every election drops all invites of the party (reviewer msg 104: independent of gen)
            winners.push_back(w);
            return true;
        }
        return false;
    }
    // R-39 Phase 0: going offline keeps membership AND leadership for the grace period (no election here).
    bool OnOffline(CharId, int64_t) { return true; }
    bool LeaveW(CharId who, int64_t now, PartyId* out, bool graceExpiry = false)
    {
        const PartyId p = PartyOfW(who);
        if (out) *out = p;
        if (p == 0) return true;
        const bool wasLeader = !pend1 && s1.members.front().id == who;
        s1.members.erase(std::find_if(s1.members.begin(), s1.members.end(), [&](const Member& m) { return m.id == who; }));
        if (s1.members.empty()) deleted = true;
        else if (wasLeader) return Elect(who, now, graceExpiry);
        return true;
    }
    bool DropBroken(std::vector<uint64_t>& dropped)
    {
        std::vector<PendingInvite> v;
        if (!t_->BrokenInvites(party, 0, v)) return false;
        for (const PendingInvite& i : v) {
            if (!t_->DeleteInvite(i.target)) return false;
            dropped.push_back(i.inviteId);
        }
        return true;
    }
    // GEN-1: one +1 per changed party (a deletion is a change); GEN-2: at UINT64_MAX nothing commits (exhausted).
    // Invites: an observed leader loss (any election, also a re-election of the same id) drops every invite of the
    // party, then the broken-invite sweep runs, whether or not the generation changed.
    Flow WriteParty(std::vector<uint64_t>* droppedOut, bool& exhausted)
    {
        exhausted = false;
        if (party == 0 || !partyFound) return Flow::Commit;
        const bool changed = deleted || !(s1.members == s0.members) || pend1 != pend0;
        if (changed && s0.generation == kU64Max) { exhausted = true; return Flow::Rollback; }
        if (changed) {
            if (deleted) {
                V_TRY(t_->DeleteParty(party, s0.generation));
            } else {
                Party y = s1;
                y.generation = s0.generation + 1;
                V_TRY(t_->UpdatePartyV15(party, s0.generation, y, pend1));
                s1.generation = y.generation;
            }
        }
        std::vector<uint64_t> d;
        if (elected && !deleted) {
            std::vector<PendingInvite> v;
            V_TRY(t_->DeletePartyInvites(party, v));
            for (const PendingInvite& i : v) d.push_back(i.inviteId);
        }
        if (changed || elected) V_TRY(DropBroken(d));
        if (droppedOut) droppedOut->insert(droppedOut->end(), d.begin(), d.end());
        return Flow::Commit;
    }
    bool GenerationOf(PartyId p, uint64_t& g)
    {
        g = 0;
        if (p == 0) return true;
        bool f = false;
        Party x;
        if (!t_->LoadParty(p, f, x)) return false;
        if (f) g = x.generation;
        return true;
    }
    // I-LEAD (stored state) for one party, on the rows this transaction holds: unless pending_election, the leader
    // Members[0] is a current member within grace (presence not a tombstone).
    bool ILeadOk(PartyId p, bool& ok)
    {
        ok = true;
        if (p == 0) return true;
        bool f = false, pend = false;
        Party x;
        if (!t_->LoadParty(p, f, x)) return false;
        if (!f) return true;
        if (x.members.empty()) { ok = false; return true; }
        if (!t_->LoadPending(p, pend)) return false;
        if (pend) return true;
        bool pf = false;
        PresenceRow pr;
        if (!t_->LoadPresenceV15(x.members.front().id, pf, pr)) return false;
        ok = pf && pr.state != PresenceState::Tombstone;  // R-39 Phase 0: Online or within grace
        return true;
    }
    // Writes every presence of the working set that differs from its locked value.
    bool FlushPresence()
    {
        for (auto& kv : pres) {
            auto o = pres0.find(kv.first);
            if (o != pres0.end() && o->second == kv.second) continue;
            if (!t_->SavePresenceV15(kv.first, kv.second)) return false;
            pres0[kv.first] = kv.second;
        }
        return true;
    }

    // ---- s9.3 origin of an online presence
    v15::OriginResult Origin(CharId c, int64_t now) const
    {
        v15::OriginResult o;
        auto pi = pres.find(c);
        if (pi == pres.end() || pi->second.state != PresenceState::Online) return o;
        const PresenceRow& P = pi->second;
        const v15::TicketRow* t = nullptr;
        auto ti = tix.find(c);
        if (ti != tix.end())
            for (const PaTicket& x : ti->second) {
                if (x.row.sourceNode == P.node && x.row.sourceBoot == P.boot && x.row.sourceEpoch == P.leaseEpoch) {
                    if (t) return o;  // more than one: integrity
                    t = &x.row;
                }
            }
        if (t) {
            const int64_t h = t->finalizeByDbMs != 0 ? t->finalizeByDbMs : t->expiresDbMs;
            if ((t->state == TicketState::Issued || t->state == TicketState::Claimed) && now < h) {
                o.kind = v15::OriginKind::InFlight;
                o.h = h;
                return o;
            }
            o.kind = v15::OriginKind::Origin;
            if (t->state == TicketState::Finalized) o.origin = t->endedDbMs;
            else o.origin = std::min(h, t->endedDbMs == 0 ? kI64Max : t->endedDbMs);
            if (o.origin <= 0) o.kind = v15::OriginKind::Integrity;
            return o;
        }
        auto l = leases.find(c);
        if (l == leases.end() || l->second.partyEpoch != P.leaseEpoch) return o;  // I-PB broken
        const LeaseRow& L = l->second;
        const bool same = L.epoch == P.leaseEpoch && L.ownerNode == P.node && L.ownerBoot == P.boot;
        if (same && L.expiresDbMs > now) { o.kind = v15::OriginKind::Live; return o; }
        if (L.partyEndDbMs != 0) { o.kind = v15::OriginKind::Origin; o.origin = L.partyEndDbMs; return o; }
        if (same && L.expiresDbMs > 0) { o.kind = v15::OriginKind::Origin; o.origin = L.expiresDbMs; return o; }
        return o;  // violates I-PB / I-END4
    }

    // ---- FC / FR: re-read the predicate rows (locked: only time can change them), take now_f, evaluate.
    bool Reread(CharId c, bool& changed)
    {
        changed = false;
        bool f = false;
        LeaseRow l;
        if (!t_->ReadLease(c, f, l)) return false;
        auto it = leases.find(c);
        if (f != (it != leases.end())) { changed = true; return true; }
        if (!f) return true;
        const LeaseRow& o = it->second;
        if (o.ownerNode != l.ownerNode || o.ownerBoot != l.ownerBoot || o.epoch != l.epoch || o.expiresDbMs != l.expiresDbMs)
            changed = true;  // a locked row changed under us: assertion failure -> Io
        it->second = l;
        return true;
    }
    Flow CheckFc(int64_t nowF, Result& refusal)
    {
        if (nowF < nowD) return Flow::Io;  // DB-clock assumption violated: fail closed
        bool ch = false;
        if (fenceActor) {
            V_TRY(Reread(fcActor, ch) && !ch);
            const Result r = Fence(fcActor, fcOwner, fcEpoch, nowF);
            if (r != Result::Ok) { refusal = r; return Flow::Rollback; }
        }
        if (delegateTarget != 0) {
            V_TRY(Reread(delegateTarget, ch) && !ch);
            if (!Eligible(delegateTarget, nowF)) { refusal = v15::kTargetUnbound; return Flow::Rollback; }
        }
        if (checkFinalizeBy) {
            bool f = false;
            PaTicket t;
            V_TRY(t_->ReadTicket(fbTicket, f, t) && f);
            if (!(nowF < t.row.finalizeByDbMs)) { refusal = v15::kTransferDeadline; return Flow::Rollback; }
        }
        for (CharId c : winners) {
            V_TRY(Reread(c, ch) && !ch);
            if (!Eligible(c, nowF)) return Flow::Restart;
        }
        for (int64_t d : graceDeadlines) if (!(nowF < d)) return Flow::Restart;
        return Flow::Commit;
    }
    void SetFence(CharId c, PeerIdentity owner, uint64_t epoch)
    {
        fenceActor = true;
        fcActor = c;
        fcOwner = owner;
        fcEpoch = epoch;
    }

    // ---- the attempt loop (s8.3 step 5: at most 3 attempts, then Io)
    template <class T, class Body>
    PaResult<T> Run(CharId actor, PeerIdentity peer, bool planned, const std::vector<CharId>& extra, const LockOpts& lo,
                    Body&& body)
    {
        PaResult<T> io;  // status Io
        b_.lastAttempts_ = 0;
        for (int a = 0; a < v15::kMaxAttempts; ++a) {
            b_.lastAttempts_ = a + 1;
            Clear();
            t_ = b_.BeginV15();
            if (!t_) return b_.NoTx(io);
            t_->trace = b_.trace_;
            t_->charLockExclusiveForTests = b_.charX_;
            Plan pl;
            if (!MakePlan(actor, peer.node, extra, pl)) return io;
            if (planned && b_.planHook_) b_.planHook_(a);
            if (!Lock(pl, actor, lo)) return io;
            bool ok = true;
            if (!Holds(pl, actor, peer.node, extra, ok)) return io;
            if (!ok) continue;  // rollback (dtor) and re-plan
            T value{};
            const Flow f = body(value);
            switch (f) {
            case Flow::Commit:
                if (!t_->Commit()) return io;
                t_.reset();
                return { StoreStatus::Ok, value };
            case Flow::Rollback: t_.reset(); return { StoreStatus::Ok, value };
            case Flow::Restart: continue;
            case Flow::Io: t_.reset(); return io;
            }
        }
        t_.reset();
        return io;
    }

    // ---- s9.4 steps 1-3
    Flow Reconnect(CharId who, int64_t now, bool& gel, Result& refusal)
    {
        auto it = pres.find(who);
        if (it == pres.end()) return PartyOfW(who) != 0 ? Flow::Io : Flow::Commit;
        const PartyId p = PartyOfW(who);
        if (it->second.state == PresenceState::Online) {
            if (it->second.logoutIntent) {
                if (p != 0) return Flow::Io;  // a logout intent always left the party
                Tombstone(it->second);
                return Flow::Commit;
            }
            const v15::OriginResult o = Origin(who, now);
            if (o.kind == v15::OriginKind::InFlight) { refusal = v15::kBindingMismatch; return Flow::Rollback; }
            if (o.kind != v15::OriginKind::Origin) return Flow::Io;
            if (p == 0) { Tombstone(it->second); return Flow::Commit; }
            if (!OnOffline(who, now)) return Flow::Io;
            PresenceRow& P = pres[who];
            P.state = PresenceState::Offline;
            P.offlineSinceDbMs = o.origin;
        }
        PresenceRow& P = pres[who];
        if (P.state == PresenceState::Offline || P.state == PresenceState::Unbound) {
            if (p == 0) { Tombstone(P); return Flow::Commit; }
            const int64_t d = Deadline(P.offlineSinceDbMs);
            if (d <= now) {
                if (!LeaveW(who, now, nullptr, true)) return Flow::Io;
                Tombstone(pres[who]);
                gel = true;
            } else {
                graceDeadlines.push_back(d);
            }
        }
        return Flow::Commit;
    }

    // s5.2 steps 6-10 / s5.3 step 6-7 (the model's BindNew)
    Flow BindNew(CharId who, PeerIdentity map, uint64_t leaseEpoch, uint64_t sg, bool gel, PresenceReceipt& out,
                 Result& refusal)
    {
        auto pi = pres.find(who);
        const uint64_t oldSeq = pi == pres.end() ? 0 : pi->second.presenceSeq;
        if (oldSeq == kU64Max) { refusal = Result::IdsExhausted; return Flow::Rollback; }
        const uint64_t newSeq = oldSeq + 1;
        PresenceRow& P = pres[who];
        P.state = PresenceState::Online;
        P.node = map.node;
        P.boot = map.boot;
        P.leaseEpoch = leaseEpoch;
        P.sessionGen = sg;
        P.presenceSeq = newSeq;
        P.offlineSinceDbMs = 0;
        P.logoutIntent = false;
        V_TRY(FlushPresence());
        V_TRY(t_->RetainSessions(who, newSeq, oldSeq != 0 ? oldSeq : newSeq));
        auto li = leases.find(who);
        V_TRY(li != leases.end());
        V_TRY(t_->WriteLeaseMarker(who, li->second, leaseEpoch));  // W2
        li->second.partyEpoch = leaseEpoch;
        li->second.partyEndDbMs = 0;
        if (PartyOfW(who) != 0 && pend1 && !Elect(0, nowD)) return Flow::Io;
        bool ex = false;
        const Flow wf = WriteParty(nullptr, ex);
        if (ex) { refusal = Result::IdsExhausted; return Flow::Rollback; }
        if (wf != Flow::Commit) return wf;
        int64_t nowF = 0;
        V_TRY(FcNow(nowF));
        const Flow f = CheckFc(nowF, refusal);
        if (f != Flow::Commit) return f;
        bool lead = true;
        V_TRY(ILeadOk(PartyOfW(who), lead) && lead);
        out = PresenceReceipt{};
        out.presenceSeq = newSeq;
        out.graceExpiredLeave = gel;
        return Flow::Commit;
    }
};

std::unique_ptr<PartyTx> PartyAuthorityStoreBase::BeginV15() { return BeginTx(true); }

// ---------------------------------------------------------------- mutations (s5.1)

template <class F>
static PaResult<Outcome> RunMutation(PartyAuthorityStoreBase::V15& v, PartyAuthorityStoreBase& b, const MutationAuth& a,
                                     const RequestBody& body, F&& exec);

PaResult<Outcome> PartyAuthorityStoreBase::Create(const MutationAuth& a, uint64_t eg)
{
    V15 v(*this);
    return RunMutation(v, *this, a, RequestBody{ Op::Create, 0, 0, eg }, [&](Engine& e) { return e.Create(a.who.actor); });
}
PaResult<Outcome> PartyAuthorityStoreBase::Invite(const MutationAuth& a, uint64_t eg, CharId target)
{
    V15 v(*this);
    return RunMutation(v, *this, a, RequestBody{ Op::Invite, target, 0, eg },
                       [&](Engine& e) { return e.Invite(a.who.actor, target); });
}
PaResult<Outcome> PartyAuthorityStoreBase::Accept(const MutationAuth& a, uint64_t eg, uint64_t inviteId)
{
    V15 v(*this);
    return RunMutation(v, *this, a, RequestBody{ Op::Accept, 0, inviteId, eg },
                       [&](Engine& e) { return e.Accept(a.who.actor, inviteId); });
}
PaResult<Outcome> PartyAuthorityStoreBase::Decline(const MutationAuth& a, uint64_t eg, uint64_t inviteId)
{
    V15 v(*this);
    return RunMutation(v, *this, a, RequestBody{ Op::Decline, 0, inviteId, eg },
                       [&](Engine& e) { return e.Decline(a.who.actor, inviteId); });
}
PaResult<Outcome> PartyAuthorityStoreBase::Kick(const MutationAuth& a, uint64_t eg, CharId target)
{
    V15 v(*this);
    return RunMutation(v, *this, a, RequestBody{ Op::Kick, target, 0, eg },
                       [&](Engine& e) { return e.LeaderOp(a.who.actor, target, true); });
}
PaResult<Outcome> PartyAuthorityStoreBase::Delegate(const MutationAuth& a, uint64_t eg, CharId target)
{
    V15 v(*this);
    return RunMutation(v, *this, a, RequestBody{ Op::Delegate, target, 0, eg },
                       [&](Engine& e) { return e.LeaderOp(a.who.actor, target, false); });
}
PaResult<Outcome> PartyAuthorityStoreBase::Leave(const MutationAuth& a, uint64_t eg)
{
    V15 v(*this);
    // Leave: the leaver's handover is the s9.5 election, inside the same generation transition (GEN-1).
    return RunMutation(v, *this, a, RequestBody{ Op::Leave, 0, 0, eg }, [&](Engine& e) -> std::optional<Outcome> {
        const PartyId p = v.PartyOfW(a.who.actor);
        if (p == 0) return R(Result::NotMember);
        if (v.s0.generation == kU64Max) return R(Result::IdsExhausted);
        Outcome o;
        if (!v.LeaveW(a.who.actor, v.nowD, nullptr)) return std::nullopt;
        bool ex = false;
        if (v.WriteParty(&o.droppedInvites, ex) != Flow::Commit || ex) return std::nullopt;
        o.party = p;
        if (!e.Generation(p, o.generation)) return std::nullopt;
        return o;
    });
}

template <class F>
static PaResult<Outcome> RunMutation(PartyAuthorityStoreBase::V15& v, PartyAuthorityStoreBase& b, const MutationAuth& a,
                                     const RequestBody& body, F&& exec)
{
    const CharId actor = a.who.actor;
    if (actor <= 0 || a.who.leaseEpoch == 0 || a.who.sessionGeneration == 0 || a.who.presenceSeq == 0 ||
        a.requestId == 0 || a.map.node == 0 || a.map.boot == 0)
        return { StoreStatus::Ok, R(Result::InvalidId) };
    const bool leave = body.op == Op::Leave;
    std::vector<CharId> extra;
    if (body.op == Op::Delegate && body.target > 0) extra.push_back(body.target);  // M2: Delegate plans {actor, target}
    PartyAuthorityStoreBase::V15::LockOpts lo;
    lo.tickets = leave;  // M5: L4 for the Leave lock set only
    return v.Run<Outcome>(actor, a.map, leave, extra, lo, [&](Outcome& out) -> Flow {
        if (!v.NodeAllowed(a.map.node, a.map.boot, v15::kRoleMap)) { out = R(v15::kPeerUnauthorized); return Flow::Rollback; }
        if (!v.chars.count(actor)) { out = R(v15::kNoCharacter); return Flow::Rollback; }
        V_TRY(v.Now(v.nowD));
        if (Result r = v.Fence(actor, a.map, a.who.leaseEpoch, v.nowD); r != Result::Ok) { out = R(r); return Flow::Rollback; }
        auto pi = v.pres.find(actor);
        if (pi == v.pres.end() || pi->second.state != PresenceState::Online || pi->second.logoutIntent ||
            pi->second.node != a.map.node || pi->second.boot != a.map.boot || pi->second.leaseEpoch != a.who.leaseEpoch) {
            out = R(v15::kBindingMismatch);
            return Flow::Rollback;
        }
        if (pi->second.presenceSeq != a.who.presenceSeq || pi->second.sessionGen != a.who.sessionGeneration) {
            out = R(Result::StaleSession);
            return Flow::Rollback;
        }
        v.SetFence(actor, a.map, a.who.leaseEpoch);
        Result ref = Result::Ok;
        const RequestIdentity rq{ actor, a.who.presenceSeq, a.requestId };  // dedupe key: presence_seq (s6.1)
        bool found = false;
        PaDedupeRow row;
        V_TRY(v.t_->FindRequest(rq, found, row));
        if (found) {  // M8
            if (!(row.body == body)) { out = R(Result::RequestConflict); return Flow::Rollback; }
            Outcome o = row.outcome;
            o.replayed = true;
            int64_t nowF = 0;
            V_TRY(v.FcNow(nowF));
            const Flow f = v.CheckFc(nowF, ref);
            if (f == Flow::Restart || f == Flow::Io) return f;
            out = f == Flow::Rollback ? R(ref) : o;
            return Flow::Rollback;  // a replay writes nothing
        }
        uint64_t hw = 0;
        V_TRY(v.t_->HighWater(actor, a.who.presenceSeq, hw));
        if (a.requestId <= hw) { out = R(Result::RequestExpired); return Flow::Rollback; }
        PartyAuthorityStoreBase::Engine e(*v.t_, b.GetConfig(), b.testClock_);
        V_TRY(v.t_->LoadCounters(e.c_));
        e.loaded_ = e.c_;
        e.v15_ = true;
        e.nowD_ = v.nowD;
        e.targetEligible_ = [&](CharId c) { return v.Eligible(c, v.nowD); };
        uint64_t ag = 0;
        V_TRY(e.Generation(v.party, ag));
        std::optional<Outcome> o;
        if (body.expectedGeneration != ag) o = R(Result::StaleGeneration);
        else o = exec(e);
        if (!o) return Flow::Io;
        v.delegateTarget = e.delegateTarget_;
        if (!v15::RecordableResult(o->result)) return Flow::Io;
        if (e.c_.nextParty != e.loaded_.nextParty || e.c_.nextInvite != e.loaded_.nextInvite ||
            e.c_.nextEpoch != e.loaded_.nextEpoch)
            V_TRY(v.t_->SaveCounters(e.c_));
        V_TRY(v.t_->SaveRequest(rq, PaDedupeRow{ body, *o }));
        std::vector<uint64_t> ids;
        V_TRY(v.t_->RequestIds(actor, a.who.presenceSeq, ids));
        if (ids.size() > kDedupePerActor) {
            std::sort(ids.begin(), ids.end());
            for (std::size_t i = 0; i + kDedupePerActor < ids.size(); i++)
                V_TRY(v.t_->DeleteRequest(actor, a.who.presenceSeq, ids[i]));
        }
        int64_t nowF = 0;
        V_TRY(v.FcNow(nowF));
        const Flow f = v.CheckFc(nowF, ref);
        if (f == Flow::Restart || f == Flow::Io) return f;
        if (f == Flow::Rollback) { out = R(ref); return Flow::Rollback; }
        PartyId now = 0;
        V_TRY(v.t_->PartyOf(actor, now));
        bool l1 = true, l2 = true;
        V_TRY(v.ILeadOk(now, l1) && v.ILeadOk(o->party, l2) && l1 && l2);
        out = *o;
        return Flow::Commit;
    });
}

// ---------------------------------------------------------------- finalizes (s5.2, s5.3, s9.4)

PaResult<PresenceReceipt> PartyAuthorityStoreBase::FinalizeLoginPresence(const PresenceClaim& c)
{
    PaResult<PresenceReceipt> res;
    res.status = StoreStatus::Ok;
    if (c.who <= 0 || c.leaseEpoch == 0 || c.sessionGeneration == 0 || c.map.node == 0 || c.map.boot == 0) {
        res.value.result = Result::InvalidId;
        return res;
    }
    V15 v(*this);
    V15::LockOpts lo;
    lo.leaseX = c.who;  // the W2 marker write
    lo.tickets = true;
    res = v.Run<PresenceReceipt>(c.who, c.map, true, {}, lo, [&](PresenceReceipt& out) -> Flow {
        if (!v.NodeAllowed(c.map.node, c.map.boot, v15::kRoleMap)) { out.result = v15::kPeerUnauthorized; return Flow::Rollback; }
        if (!v.chars.count(c.who)) { out.result = v15::kNoCharacter; return Flow::Rollback; }
        V_TRY(v.Now(v.nowD));
        if (Result r = v.Fence(c.who, c.map, c.leaseEpoch, v.nowD); r != Result::Ok) { out.result = r; return Flow::Rollback; }
        v.SetFence(c.who, c.map, c.leaseEpoch);
        Result ref = Result::Ok;
        auto pi = v.pres.find(c.who);
        const bool sameBind = pi != v.pres.end() && pi->second.state == PresenceState::Online &&
                              pi->second.node == c.map.node && pi->second.boot == c.map.boot &&
                              pi->second.leaseEpoch == c.leaseEpoch;
        if (sameBind && pi->second.logoutIntent) { out.result = v15::kBindingMismatch; return Flow::Rollback; }
        if (sameBind && pi->second.sessionGen == c.sessionGeneration) {  // identical: replay, no write
            int64_t nowF = 0;
            V_TRY(v.FcNow(nowF));
            const Flow f = v.CheckFc(nowF, ref);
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
            const Flow f = v.Reconnect(c.who, v.nowD, gel, ref);
            if (f == Flow::Io) return f;
            if (f == Flow::Rollback) { out.result = ref; return Flow::Rollback; }
        }
        const Flow f = v.BindNew(c.who, c.map, c.leaseEpoch, c.sessionGeneration, gel, out, ref);
        if (f == Flow::Rollback) out.result = ref;
        return f;
    });
    res.value = CanonicalReceipt(res.value);
    if (res.status == StoreStatus::Ok && !ReceiptShapeOk(res.value)) return PaResult<PresenceReceipt>{};
    return res;
}

PaResult<PresenceReceipt> PartyAuthorityStoreBase::FinalizeTransferWithPresence(PeerIdentity map, const TransferId16& tid,
                                                                                const TransferId16& attempt,
                                                                                const v15::TransferFence& f, uint64_t sg)
{
    PaResult<PresenceReceipt> res;
    res.status = StoreStatus::Ok;
    if (f.character <= 0 || f.epoch == 0 || Zero16(attempt) || Zero16(tid) || sg == 0 || map.node == 0 || map.boot == 0) {
        res.value.result = Result::InvalidId;
        return res;
    }
    if (!(f.owner == map)) { res.value.result = v15::kPeerUnauthorized; return res; }  // before any lock
    const CharId who = f.character;
    V15 v(*this);
    V15::LockOpts lo;
    lo.leaseX = who;
    lo.tickets = true;
    lo.ticketX = &tid;
    res = v.Run<PresenceReceipt>(who, map, true, {}, lo, [&](PresenceReceipt& out) -> Flow {
        if (!v.NodeAllowed(map.node, map.boot, v15::kRoleMap)) { out.result = v15::kPeerUnauthorized; return Flow::Rollback; }
        if (!v.chars.count(who)) { out.result = v15::kNoCharacter; return Flow::Rollback; }
        V_TRY(v.Now(v.nowD));
        if (Result r = v.Fence(who, map, f.epoch, v.nowD); r != Result::Ok) { out.result = r; return Flow::Rollback; }
        v.SetFence(who, map, f.epoch);
        Result ref = Result::Ok;
        PaTicket* T = nullptr;
        for (PaTicket& x : v.tix[who]) if (x.id == tid) T = &x;
        // Every ticket mismatch (GameStore TicketInvalid / TicketConsumed) maps to BindingMismatch (model choice).
        if (!T || T->row.state == TicketState::Issued || T->row.state == TicketState::Invalidated || !T->hasAttempt ||
            T->attempt != attempt || T->row.claimNode != map.node || T->row.claimBoot != map.boot ||
            T->row.claimEpoch != f.epoch) {
            out.result = v15::kBindingMismatch;
            return Flow::Rollback;
        }
        auto pi = v.pres.find(who);
        if (T->row.state == TicketState::Finalized) {  // retry of an applied finalize: exempt from finalize_by
            const bool exact = pi != v.pres.end() && pi->second.state == PresenceState::Online &&
                               pi->second.node == map.node && pi->second.boot == map.boot &&
                               pi->second.leaseEpoch == f.epoch && pi->second.sessionGen == sg;
            if (!exact) { out.result = Result::StaleSession; return Flow::Rollback; }
            if (pi->second.logoutIntent) { out.result = v15::kBindingMismatch; return Flow::Rollback; }
            int64_t nowF = 0;
            V_TRY(v.FcNow(nowF));
            const Flow fl = v.CheckFc(nowF, ref);
            if (fl == Flow::Restart || fl == Flow::Io) return fl;
            if (fl == Flow::Rollback) { out.result = ref; return Flow::Rollback; }
            out.presenceSeq = pi->second.presenceSeq;
            out.replayed = true;
            return Flow::Rollback;
        }
        if (v.nowD >= T->row.finalizeByDbMs) { out.result = v15::kTransferDeadline; return Flow::Rollback; }
        v.checkFinalizeBy = true;
        v.fbTicket = tid;
        const bool sourceBind = pi != v.pres.end() && pi->second.state == PresenceState::Online &&
                                pi->second.node == T->row.sourceNode && pi->second.boot == T->row.sourceBoot &&
                                pi->second.leaseEpoch == T->row.sourceEpoch;
        if (sourceBind && pi->second.logoutIntent) { out.result = v15::kBindingMismatch; return Flow::Rollback; }
        bool gel = false;
        if (!sourceBind) {
            const Flow fl = v.Reconnect(who, v.nowD, gel, ref);
            if (fl == Flow::Io) return fl;
            if (fl == Flow::Rollback) { out.result = ref; return Flow::Rollback; }
        }
        V_TRY(v.t_->FinalizeTicket(tid, v.nowD));
        T->row.state = TicketState::Finalized;
        T->row.endedDbMs = v.nowD;
        const Flow fl = v.BindNew(who, map, f.epoch, sg, gel, out, ref);
        if (fl == Flow::Rollback) out.result = ref;
        return fl;
    });
    res.value = CanonicalReceipt(res.value);
    if (res.status == StoreStatus::Ok && !ReceiptShapeOk(res.value)) return PaResult<PresenceReceipt>{};
    return res;
}

// ---------------------------------------------------------------- logout intent (s9.2.1), release (s9.2)

PaResult<Outcome> PartyAuthorityStoreBase::RecordLogoutIntent(const MutationAuth& a)
{
    if (BadAuth(a)) return { StoreStatus::Ok, R(Result::InvalidId) };
    const CharId actor = a.who.actor;
    V15 v(*this);
    V15::LockOpts lo;
    lo.tickets = true;  // P3 S, L4 S: the intent writes no lease row
    return v.Run<Outcome>(actor, a.map, true, {}, lo, [&](Outcome& out) -> Flow {
        if (!v.NodeAllowed(a.map.node, a.map.boot, v15::kRoleMap)) { out = R(v15::kPeerUnauthorized); return Flow::Rollback; }
        if (!v.chars.count(actor)) { out = R(v15::kNoCharacter); return Flow::Rollback; }
        V_TRY(v.Now(v.nowD));
        if (Result r = v.Fence(actor, a.map, a.who.leaseEpoch, v.nowD); r != Result::Ok) { out = R(r); return Flow::Rollback; }
        v.SetFence(actor, a.map, a.who.leaseEpoch);
        Result ref = Result::Ok;
        auto pi = v.pres.find(actor);
        const bool bound = pi != v.pres.end() && pi->second.state == PresenceState::Online &&
                           pi->second.node == a.map.node && pi->second.boot == a.map.boot &&
                           pi->second.leaseEpoch == a.who.leaseEpoch;
        const bool exact = bound && pi->second.presenceSeq == a.who.presenceSeq &&
                           pi->second.sessionGen == a.who.sessionGeneration;
        if (exact && pi->second.logoutIntent) {  // replay
            int64_t nowF = 0;
            V_TRY(v.FcNow(nowF));
            const Flow f = v.CheckFc(nowF, ref);
            if (f == Flow::Restart || f == Flow::Io) return f;
            out = f == Flow::Rollback ? R(ref) : R(Result::Ok);
            out.replayed = f != Flow::Rollback;
            return Flow::Rollback;
        }
        if (!bound || pi->second.logoutIntent) { out = R(v15::kBindingMismatch); return Flow::Rollback; }
        if (!exact) { out = R(Result::StaleSession); return Flow::Rollback; }
        Outcome o;
        PartyId p = 0;
        if (!v.LeaveW(actor, v.nowD, &p)) return Flow::Io;
        v.pres[actor].logoutIntent = true;
        bool ex = false;
        const Flow wf = v.WriteParty(&o.droppedInvites, ex);
        if (ex) { out = R(Result::IdsExhausted); return Flow::Rollback; }
        if (wf != Flow::Commit) return wf;
        V_TRY(v.FlushPresence());
        int64_t nowF = 0;
        V_TRY(v.FcNow(nowF));
        const Flow f = v.CheckFc(nowF, ref);
        if (f == Flow::Restart || f == Flow::Io) return f;
        if (f == Flow::Rollback) { out = R(ref); return Flow::Rollback; }
        bool lead = true;
        V_TRY(v.ILeadOk(p, lead) && lead);
        o.party = p;
        V_TRY(v.GenerationOf(p, o.generation));
        out = o;
        return Flow::Commit;
    });
}

PaResult<Outcome> PartyAuthorityStoreBase::ReleasePresenceAndLease(const MutationAuth& a, ReleaseMode mode)
{
    if (BadAuth(a)) return { StoreStatus::Ok, R(Result::InvalidId) };
    const CharId actor = a.who.actor;
    V15 v(*this);
    V15::LockOpts lo;
    lo.leaseX = actor;  // the intentional revoke writes the actor's lease (FOR UPDATE since L3, no upgrade)
    lo.tickets = true;
    return v.Run<Outcome>(actor, a.map, true, {}, lo, [&](Outcome& out) -> Flow {
        // 1-2: P1, P2, decision clock, CheckFence before the presence check (a retry of an applied release gets
        // LeaseExpired / LeaseNotOwner), then the exact presence binding.
        if (!v.NodeAllowed(a.map.node, a.map.boot, v15::kRoleMap)) { out = R(v15::kPeerUnauthorized); return Flow::Rollback; }
        if (!v.chars.count(actor)) { out = R(v15::kNoCharacter); return Flow::Rollback; }
        V_TRY(v.Now(v.nowD));
        if (Result r = v.Fence(actor, a.map, a.who.leaseEpoch, v.nowD); r != Result::Ok) { out = R(r); return Flow::Rollback; }
        v.SetFence(actor, a.map, a.who.leaseEpoch);
        auto pi = v.pres.find(actor);
        if (pi == v.pres.end() || pi->second.state != PresenceState::Online || pi->second.node != a.map.node ||
            pi->second.boot != a.map.boot || pi->second.leaseEpoch != a.who.leaseEpoch) {
            out = R(v15::kBindingMismatch);
            return Flow::Rollback;
        }
        if (pi->second.presenceSeq != a.who.presenceSeq || pi->second.sessionGen != a.who.sessionGeneration) {
            out = R(Result::StaleSession);
            return Flow::Rollback;
        }
        // Offline after a committed logout intent is a Leave (model choice: state 2 cannot carry logout_intent 1).
        const bool leave = mode == ReleaseMode::Leave || pi->second.logoutIntent;
        // 3: stage and apply the party work at now_d while the lease is live; the presence stays IN MEMORY
        // (offline_since placeholder) until after FR: a state-2 row is never written with offline_since 0.
        Outcome o;
        PartyId p = v.PartyOfW(actor);
        PresenceRow staged = pi->second;
        if (leave) {
            if (!v.LeaveW(actor, v.nowD, &p)) return Flow::Io;
            Tombstone(staged);
        } else {
            if (!v.OnOffline(actor, v.nowD)) return Flow::Io;
            staged.state = PresenceState::Offline;
        }
        bool ex = false;
        const Flow wf = v.WriteParty(&o.droppedInvites, ex);
        if (ex) { out = R(Result::IdsExhausted); return Flow::Rollback; }
        if (wf != Flow::Commit) return wf;
        // 4: FR at now_f on the still unrevoked row: live actor, winner, time predicates.
        int64_t nowF = 0;
        V_TRY(v.FcNow(nowF));
        Result ref = Result::Ok;
        const Flow f = v.CheckFc(nowF, ref);
        if (f == Flow::Restart || f == Flow::Io) return f;
        if (f == Flow::Rollback) { out = R(ref); return Flow::Rollback; }
        // 5: intentional revoke (W1 with now_f) and the now_f presence fields; no CheckFence afterwards.
        V_TRY(v.t_->RevokeLeaseW1(actor, a.map.node, a.map.boot, a.who.leaseEpoch, nowF));
        if (!leave) staged.offlineSinceDbMs = nowF;
        v.pres[actor] = staged;
        V_TRY(v.FlushPresence());
        // 6: exact postconditions under the locks.
        bool lf = false, pf = false;
        LeaseRow l;
        PresenceRow pr;
        V_TRY(v.t_->ReadLease(actor, lf, l) && v.t_->LoadPresenceV15(actor, pf, pr));
        V_TRY(lf && pf && l.expiresDbMs == 0 && l.partyEndDbMs == nowF && l.partyEpoch == a.who.leaseEpoch &&
              pr == staged && (leave || (pr.offlineSinceDbMs == nowF && nowF > 0)));
        bool lead = true;
        V_TRY(v.ILeadOk(p, lead) && lead);
        o.party = p;
        V_TRY(v.GenerationOf(p, o.generation));
        out = o;
        return Flow::Commit;
    });
}

// ---------------------------------------------------------------- sweep (s9.6)

PaResult<SweepReport> PartyAuthorityStoreBase::SweepExpiredBindings(PeerIdentity map, uint32_t limit)
{
    PaResult<SweepReport> res;
    std::vector<std::pair<CharId, PresenceRow>> cand;
    {
        V15 v(*this);
        v.t_ = BeginV15();
        if (!v.t_) return NoTx(res);
        v.t_->trace = trace_;
        v.t_->charLockExclusiveForTests = charX_;
        if (!v.t_->LockNode(map.node, v.nodes[map.node])) return res;
        res.status = StoreStatus::Ok;
        if (!v.NodeAllowed(map.node, map.boot, v15::kRoleMap)) { res.value.result = v15::kPeerUnauthorized; return res; }
        if (limit > v15::kMaxSweepLimit) limit = v15::kMaxSweepLimit;
        int64_t scan = 0;
        if (!v.Now(scan)) return PaResult<SweepReport>{};
        // origin + grace <= scan  <=>  origin <= scan - grace (no overflow; Deadline() saturates at INT64_MAX)
        const int64_t due = scan < INT64_MIN + graceMs_ ? INT64_MIN : scan - graceMs_;
        // keyset continuation: ids after the cursor first, then wrap to the start (still at most `limit` rows)
        const CharId after = sweepAfter_;
        if (!v.t_->SweepCandidates(scan, due, after, CharId(INT64_MAX), limit, cand)) return PaResult<SweepReport>{};
        if (after != 0 && cand.size() < limit) {
            std::vector<std::pair<CharId, PresenceRow>> wrap;
            if (!v.t_->SweepCandidates(scan, due, 0, after, uint32_t(limit - cand.size()), wrap)) return PaResult<SweepReport>{};
            cand.insert(cand.end(), wrap.begin(), wrap.end());
        }
        sweepWrapped_ = !(limit > 0 && cand.size() >= limit);
        sweepAfter_ = sweepWrapped_ ? 0 : cand.back().first;
    }  // the scan transaction ends here (rolled back; it wrote nothing)
    SweepReport& rep = res.value;
    for (auto& c : cand) {
        ++rep.examined;
        enum class K { Skip, Offline, Left, Tomb, Exhausted } k = K::Skip;
        bool integrity = false;
        V15 v(*this);
        V15::LockOpts lo;
        lo.tickets = true;
        auto r = v.Run<int>(c.first, map, true, {}, lo, [&](int&) -> Flow {
            k = K::Skip;
            if (!v.NodeAllowed(map.node, map.boot, v15::kRoleMap)) return Flow::Rollback;
            auto pi = v.pres.find(c.first);
            if (pi == v.pres.end() || !(pi->second == c.second)) return Flow::Rollback;  // CAS
            V_TRY(v.Now(v.nowD));
            const PartyId p = v.PartyOfW(c.first);
            PresenceRow& P = pi->second;
            if (P.state == PresenceState::Online && P.logoutIntent) {
                if (v.BindingLive(c.first, P, v.nowD)) return Flow::Rollback;
                if (p != 0) { integrity = true; return Flow::Io; }
                Tombstone(P);
                k = K::Tomb;
            } else if (P.state == PresenceState::Online) {
                const v15::OriginResult o = v.Origin(c.first, v.nowD);
                if (o.kind == v15::OriginKind::Live || o.kind == v15::OriginKind::InFlight) return Flow::Rollback;
                if (o.kind == v15::OriginKind::Integrity || o.origin <= 0) { integrity = true; return Flow::Io; }
                if (p == 0) {
                    Tombstone(P);
                    k = K::Tomb;
                } else {
                    if (!v.OnOffline(c.first, v.nowD)) return Flow::Io;
                    PresenceRow& P2 = v.pres[c.first];
                    P2.state = PresenceState::Offline;
                    P2.offlineSinceDbMs = o.origin;  // the durable origin, never now
                    k = K::Offline;
                }
            }
            PresenceRow& P3 = v.pres[c.first];
            if (k != K::Tomb && (P3.state == PresenceState::Offline || P3.state == PresenceState::Unbound)) {
                if (p == 0) {
                    Tombstone(P3);
                    k = K::Tomb;
                } else {
                    const int64_t d = v.Deadline(P3.offlineSinceDbMs);
                    if (d <= v.nowD) {
                        if (!v.LeaveW(c.first, v.nowD, nullptr, true)) return Flow::Io;
                        Tombstone(v.pres[c.first]);
                        k = K::Left;
                    } else if (k == K::Offline) {
                        v.graceDeadlines.push_back(d);
                    } else {
                        return Flow::Rollback;  // nothing to do yet
                    }
                }
            }
            if (k == K::Skip) return Flow::Rollback;
            bool ex = false;
            const Flow wf = v.WriteParty(nullptr, ex);
            if (ex) { k = K::Exhausted; return Flow::Rollback; }
            if (wf != Flow::Commit) return wf;
            V_TRY(v.FlushPresence());
            int64_t nowF = 0;
            V_TRY(v.FcNow(nowF));
            Result ref = Result::Ok;
            const Flow f = v.CheckFc(nowF, ref);
            if (f != Flow::Commit) return f;
            bool lead = true;
            V_TRY(v.ILeadOk(p, lead));
            if (!lead) { integrity = true; return Flow::Io; }
            return Flow::Commit;
        });
        if (r.status == StoreStatus::Io) { if (integrity) ++rep.integrity; else ++rep.skipped; continue; }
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

// ---------------------------------------------------------------- grant / delivery (s5.4)

namespace {
uint64_t EpochOfMember(const Party& x, CharId c)
{
    for (const Member& m : x.members) if (m.id == c) return m.epoch;
    return 0;
}
}  // namespace

// G1 unlocked plan -> G2 L1 (social + presence nodes, ascending) -> G3 L2 S -> G4 L3 S -> G5 L6 S -> G6 re-read the
// presences (a node outside the locked set: retry, at most 3 attempts, then Io) -> the model's checks.
template <class T, class Body>
static PaResult<T> RunGrant(PartyAuthorityStoreBase::V15& v, PeerIdentity social, CharId a, CharId b, Body&& body)
{
    PaResult<T> io;
    for (int attempt = 0; attempt < v15::kMaxAttempts; ++attempt) {
        v.Clear();
        v.t_ = v.b_.BeginV15();
        if (!v.t_) return v.NoTx(io);
        v.t_->trace = v.b_.trace_;
        v.t_->charLockExclusiveForTests = v.b_.charX_;
        std::set<CharId> ids{ a, b };
        std::set<uint64_t> nodes{ social.node };
        for (CharId c : ids) {
            bool f = false;
            PresenceRow p;
            if (!v.t_->LoadPresenceV15(c, f, p)) return io;
            if (f && p.node != 0) nodes.insert(p.node);
        }
        for (uint64_t n : nodes) if (n != 0 && !v.t_->LockNode(n, v.nodes[n])) return io;
        for (CharId c : ids) {
            bool ex = false;
            if (!v.t_->LockCharacter(c, ex)) return io;
            if (ex) v.chars.insert(c);
        }
        for (CharId c : ids) {
            bool f = false;
            LeaseRow l;
            if (!v.t_->LockLease(c, false, f, l)) return io;
            if (f) v.leases[c] = l;
        }
        PaCounters cc;
        if (!v.t_->LockCounters(false, cc)) return io;
        bool covered = true;
        for (CharId c : ids) {
            bool f = false;
            PresenceRow p;
            if (!v.t_->LoadPresenceV15(c, f, p)) return io;
            if (f) v.pres[c] = p;
            if (f && p.node != 0 && !nodes.count(p.node)) covered = false;
        }
        if (!covered) continue;
        T value{};
        const Flow fl = body(value);
        v.t_.reset();  // read-only: always rolled back
        if (fl == Flow::Io) return io;
        if (fl == Flow::Restart) continue;
        return { StoreStatus::Ok, value };
    }
    v.t_.reset();
    return io;
}

PaResult<BoundGrantDecision> PartyAuthorityStoreBase::AuthorizeGrant(PeerIdentity social, CharId s, CharId rc)
{
    PaResult<BoundGrantDecision> res;
    res.status = StoreStatus::Ok;
    if (s <= 0 || rc <= 0) { res.value.result = Result::InvalidId; return res; }
    V15 v(*this);
    res = RunGrant<BoundGrantDecision>(v, social, s, rc, [&](BoundGrantDecision& out) -> Flow {
        if (!v.NodeAllowed(social.node, social.boot, v15::kRoleSocial)) { out.result = v15::kPeerUnauthorized; return Flow::Rollback; }
        const CharId ids[2] = { s, rc };
        const Result unb[2] = { v15::kSenderUnbound, v15::kRecipientUnbound };
        for (int i = 0; i < 2; ++i) {
            auto p = v.pres.find(ids[i]);
            if (p == v.pres.end() || !v.NodeAllowed(p->second.node, p->second.boot, v15::kRoleMap)) { out.result = unb[i]; return Flow::Rollback; }
        }
        for (int i = 0; i < 2; ++i) if (!v.chars.count(ids[i])) { out.result = v15::kNoCharacter; return Flow::Rollback; }
        V_TRY(v.Now(v.nowD));
        for (int i = 0; i < 2; ++i) {
            const PresenceRow& p = v.pres[ids[i]];
            if (p.state != PresenceState::Online || p.logoutIntent || !v.BindingLive(ids[i], p, v.nowD)) { out.result = unb[i]; return Flow::Rollback; }
        }
        PartyId party = 0, rp = 0;
        V_TRY(v.t_->PartyOf(s, party) && v.t_->PartyOf(rc, rp));
        if (party == 0) { out.result = Result::SenderNotMember; return Flow::Rollback; }
        if (rp != party) { out.result = Result::RecipientNotMember; return Flow::Rollback; }
        bool f = false;
        Party x;
        V_TRY(v.t_->LoadParty(party, f, x) && f);
        BoundGrant g;
        g.party = party;
        g.partyGeneration = x.generation;
        BoundGrantParty* sides[2] = { &g.sender, &g.recipient };
        for (int i = 0; i < 2; ++i) {
            const PresenceRow& p = v.pres[ids[i]];
            *sides[i] = BoundGrantParty{ ids[i], EpochOfMember(x, ids[i]), p.node, p.boot, p.leaseEpoch, p.presenceSeq };
        }
        int64_t nowF = 0;
        V_TRY(v.FcNow(nowF));
        if (nowF < v.nowD) return Flow::Io;
        bool ch = false;
        for (int i = 0; i < 2; ++i) {
            V_TRY(v.Reread(ids[i], ch) && !ch);
            if (!v.BindingLive(ids[i], v.pres[ids[i]], nowF)) { out.result = unb[i]; return Flow::Rollback; }
        }
        out.grant = g;
        return Flow::Rollback;
    });
    if (res.value.result != Result::Ok) res.value.grant = BoundGrant{};
    if (res.status == StoreStatus::Ok && !GrantShapeOk(res.value, s, rc)) return PaResult<BoundGrantDecision>{};
    return res;
}

PaResult<Result> PartyAuthorityStoreBase::AuthorizeBoundDelivery(PeerIdentity social, const BoundGrant& g)
{
    if (g.sender.id <= 0 || g.recipient.id <= 0 || g.party <= 0) return { StoreStatus::Ok, Result::InvalidId };
    V15 v(*this);
    return RunGrant<Result>(v, social, g.sender.id, g.recipient.id, [&](Result& out) -> Flow {
        if (!v.NodeAllowed(social.node, social.boot, v15::kRoleSocial)) { out = v15::kPeerUnauthorized; return Flow::Rollback; }
        const BoundGrantParty* sides[2] = { &g.sender, &g.recipient };
        const Result unb[2] = { v15::kSenderUnbound, v15::kRecipientUnbound };
        for (int i = 0; i < 2; ++i) {
            auto p = v.pres.find(sides[i]->id);
            if (p == v.pres.end() || !v.NodeAllowed(p->second.node, p->second.boot, v15::kRoleMap)) { out = unb[i]; return Flow::Rollback; }
        }
        for (int i = 0; i < 2; ++i) if (!v.chars.count(sides[i]->id)) { out = v15::kNoCharacter; return Flow::Rollback; }
        V_TRY(v.Now(v.nowD));
        for (int i = 0; i < 2; ++i) {
            const PresenceRow& p = v.pres[sides[i]->id];
            if (p.state != PresenceState::Online || p.logoutIntent || !v.BindingLive(sides[i]->id, p, v.nowD)) { out = unb[i]; return Flow::Rollback; }
        }
        bool f = false;
        Party x;
        V_TRY(v.t_->LoadParty(g.party, f, x));
        if (!f) { out = Result::NoSuchParty; return Flow::Rollback; }
        PartyId sp = 0, rp = 0;
        V_TRY(v.t_->PartyOf(g.sender.id, sp) && v.t_->PartyOf(g.recipient.id, rp));
        if (sp != g.party) { out = Result::SenderNotMember; return Flow::Rollback; }
        if (rp != g.party) { out = Result::RecipientNotMember; return Flow::Rollback; }
        if (g.sender.membershipEpoch != EpochOfMember(x, g.sender.id)) { out = Result::SenderEpochMismatch; return Flow::Rollback; }
        if (g.recipient.membershipEpoch != EpochOfMember(x, g.recipient.id)) { out = Result::RecipientEpochMismatch; return Flow::Rollback; }
        if (g.partyGeneration != x.generation) { out = Result::StaleGeneration; return Flow::Rollback; }
        for (int i = 0; i < 2; ++i) {
            const PresenceRow& p = v.pres[sides[i]->id];
            if (p.node != sides[i]->node || p.boot != sides[i]->boot || p.leaseEpoch != sides[i]->leaseEpoch ||
                p.presenceSeq != sides[i]->presenceSeq) {
                out = Result::SessionMismatch;
                return Flow::Rollback;
            }
        }
        int64_t nowF = 0;
        V_TRY(v.FcNow(nowF));
        if (nowF < v.nowD) return Flow::Io;
        bool ch = false;
        for (int i = 0; i < 2; ++i) {
            V_TRY(v.Reread(sides[i]->id, ch) && !ch);
            if (!v.BindingLive(sides[i]->id, v.pres[sides[i]->id], nowF)) { out = unb[i]; return Flow::Rollback; }
        }
        out = Result::Ok;
        return Flow::Rollback;
    });
}

bool PartyAuthorityStoreBase::SnapshotV15ForTest(v15::State& out)
{
    std::unique_ptr<PartyTx> t = BeginTx(false);
    return t && t->SnapshotV15(out);
}

#undef V_TRY

}  // namespace mmo::store::detail
