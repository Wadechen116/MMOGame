// Shared engine of the party authority stores (owner: Claude lane). Mirrors Server/Core/PartyAuthorityCore.cpp
// rule by rule and in the same order; the differential test (tests/persistence/party_authority_store_cases.h)
// compares every result and the observable state against PartyAuthorityCore.
#include "PartyAuthorityStoreCommon.h"

#include <algorithm>
#include <cstdlib>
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

    bool Now(int64_t& now) { if (clock_) { now = clock_(); return true; } return t_.NowMs(now); }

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
        if (x.generation == kU64Max) return R(Result::IdsExhausted);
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
    if (!t) return out;
    Engine e(*t, cfg_, testClock_);
    if (!t->LoadCounters(e.c_)) return out;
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
    if (!t) return out;
    PaCounters lockOnly;  // PG: takes the writer lock row; SQLite: already locked by BEGIN IMMEDIATE
    if (!t->LoadCounters(lockOnly)) return out;
    bool has = false;
    Presence cur;
    if (!t->LoadPresence(who, has, cur)) return out;
    const uint64_t curGen = has ? cur.sessionGeneration : 0;
    if (sessionGeneration <= curGen) { out.status = StoreStatus::Ok; out.value = Result::StaleSession; return out; }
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
    if (!t) return out;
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
    if (!t) return out;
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
    if (!t || !t->PartyOf(id, out.value)) return out;
    out.status = StoreStatus::Ok;
    return out;
}

PaResult<std::optional<Party>> PartyAuthorityStoreBase::FindParty(PartyId p)
{
    PaResult<std::optional<Party>> out;
    std::unique_ptr<PartyTx> t = BeginTx(false);
    if (!t) return out;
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
    if (!t) return out;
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
    if (!t) return out;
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
    if (!t) return out;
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
    if (!t || !t->DedupeCounts(actor, out.value)) return out;
    out.status = StoreStatus::Ok;
    return out;
}

bool PartyAuthorityStoreBase::SetCountersForTest(PartyId nextPartyId, uint64_t nextInviteId, uint64_t nextEpoch)
{
    std::unique_ptr<PartyTx> t = BeginTx(true);
    PaCounters c;
    if (!t || !t->LoadCounters(c)) return false;
    c.nextParty = nextPartyId;
    c.nextInvite = nextInviteId;
    c.nextEpoch = nextEpoch;
    return t->SaveCounters(c) && t->Commit();
}

bool PartyAuthorityStoreBase::SetGenerationForTest(PartyId p, uint64_t generation)
{
    std::unique_ptr<PartyTx> t = BeginTx(true);
    PaCounters c;
    if (!t || !t->LoadCounters(c)) return false;
    return t->SetGeneration(p, generation) && t->Commit();
}

}  // namespace mmo::store::detail
