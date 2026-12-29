// Tests for Server/World/DungeonInstance (pure, unwired). Built normally and as must-fail mutants
// (DUNGEON_MUTANT_SEQ_REUSE, DUNGEON_MUTANT_REPLAY_READMITS, DUNGEON_MUTANT_IGNORE_GRACE, DUNGEON_MUTANT_PRE_REJECT_WRITE,
// DUNGEON_MUTANT_BOSS_PARTIAL_WRITE, DUNGEON_MUTANT_BOSS_PREFLIGHT_NO_RESERVE) registered WILL_FAIL.
#include "DungeonInstance.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <set>
#include <vector>

using namespace mmo::world::dungeon;


// Q4: field-by-field byte snapshot of every piece of model state (no struct padding involved).
namespace mmo::world::dungeon {
struct InstanceManagerTestPeer {
    using Bytes = std::vector<unsigned char>;
    template <class T> static void Put(Bytes& b, const T& v) {
        unsigned char raw[sizeof(T)]; std::memcpy(raw, &v, sizeof(T)); b.insert(b.end(), raw, raw + sizeof(T));
    }
    static Bytes Snapshot(const InstanceManager& m) {
        Bytes b;
        Put(b, m.nextSeq_); Put(b, m.createLogCount_);
        for (const auto& l : m.createLog_) { Put(b, l.accountId); Put(b, l.at); }
        for (const auto& l : m.lockouts_) {
            Put(b, l.characterId); Put(b, l.templateMap); Put(b, l.difficulty); Put(b, l.periodStart);
            Put(b, l.entries); Put(b, l.boundSeq); Put(b, l.used);
        }
        for (std::size_t i = 0; i < m.slots_.size(); ++i) {
            Put(b, m.used_[i]);
            const DungeonInstance& d = m.slots_[i];
            Put(b, d.seq); Put(b, d.templateMap); Put(b, d.difficulty); Put(b, d.creatorId); Put(b, d.partyId);
            Put(b, d.partyGeneration); Put(b, d.assignmentGen); Put(b, d.state); Put(b, d.closeReason);
            Put(b, d.createdAt); Put(b, d.allocDeadline); Put(b, d.openedAt); Put(b, d.clearedAt);
            Put(b, d.lastOccupiedAt); Put(b, d.emptySince);
            Put(b, d.memberCount); Put(b, d.ticketCount); Put(b, d.ledgerCount);
            for (const auto& x : d.members) {
                Put(b, x.characterId); Put(b, x.online); Put(b, x.offlineSince); Put(b, x.returning); Put(b, x.evictAt);
            }
            for (const auto& x : d.tickets) { Put(b, x.ticketId); Put(b, x.characterId); Put(b, x.expiresAt); }
            for (const auto& x : d.ledger) { Put(b, x.ticketId); Put(b, x.attempt); Put(b, x.characterId); Put(b, x.result); }
        }
        return b;
    }
    static int Rows(const InstanceManager& m, std::uint64_t c) {
        int n = 0;
        for (const auto& l : m.lockouts_) n += (l.used && l.characterId == c) ? 1 : 0;
        return n;
    }
    static int SlotOf(const InstanceManager& m, std::uint64_t c) {
        for (int k = 0; k < Limits::kMaxLockouts; ++k)
            if (m.lockouts_[static_cast<std::size_t>(k)].used && m.lockouts_[static_cast<std::size_t>(k)].characterId == c)
                return k;
        return -1;
    }
    static int Reclaimable(const InstanceManager& m, Ms ps) {  // free or stale-unbound slots
        int n = 0;
        for (const auto& l : m.lockouts_) n += (!l.used || (l.periodStart < ps && l.boundSeq == 0)) ? 1 : 0;
        return n;
    }
    static Ms RowPeriod(const InstanceManager& m, std::uint64_t c) {
        for (const auto& l : m.lockouts_) if (l.used && l.characterId == c) return l.periodStart;
        return -1;
    }
};
}  // namespace mmo::world::dungeon
using Peer = mmo::world::dungeon::InstanceManagerTestPeer;

static int g_checks = 0, g_fail = 0;
#define CHECK(c) do { ++g_checks; if (!(c)) { ++g_fail; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

struct Party : IPartyView {
    std::uint64_t id = 0, gen = 0, leader = 0;
    std::set<std::uint64_t> members;
    bool IsMember(std::uint64_t p, std::uint64_t g, std::uint64_t c) const override {
        return p == id && g == gen && members.count(c) != 0;
    }
    bool IsLeader(std::uint64_t p, std::uint64_t g, std::uint64_t c) const override {
        return p == id && g == gen && c == leader;
    }
};

constexpr Ms kDay = 24LL * 60 * 60 * 1000;
constexpr Ms kT0 = 10 * kDay + 1000;

struct Env {
    Ms now = kT0;
    Party party;
    Env() { party.id = 77; party.gen = 3; party.leader = 1; party.members = {1, 2, 3, 4, 5, 6, 7, 8}; }
    InstanceManager Make(Config c = {}, std::uint32_t next = 1) {
        return InstanceManager([this] { return now; }, party, c, next);
    }
};

static CreateRequest PartyReq(std::uint64_t acct = 100) {
    CreateRequest r; r.accountId = acct; r.leaderCharacterId = 1; r.partyId = 77; r.partyGeneration = 3;
    r.templateMap = 1066; r.assignmentGen = 9; return r;
}
static CreateRequest SoloReq(std::uint64_t c, std::uint64_t acct) {
    CreateRequest r; r.accountId = acct; r.leaderCharacterId = c; r.templateMap = 1066; r.assignmentGen = 1; return r;
}
static std::uint32_t OpenParty(Env&, InstanceManager& m) {
    auto r = m.Create(PartyReq());
    CHECK(r.status == Status::Ok);
    CHECK(m.MarkReady(r.instanceSeq, 9) == Status::Ok);
    return r.instanceSeq;
}
static Status Admit(InstanceManager& m, std::uint32_t seq, std::uint64_t c, std::uint64_t ticket) {
    Status s = m.IssueTicket(seq, c, ticket);
    if (s != Status::Ok) return s;
    return m.Enter(seq, ticket, 1, c);
}

static void TestIdsAndCreate() {
    Env e; auto m = e.Make({}, 41);
    auto a = m.Create(PartyReq());
    CHECK(a.status == Status::Ok && a.instanceSeq == 41);
    CHECK(m.Create(PartyReq()).status == Status::PartyHasInstance);  // §3.2 3d
    CHECK(m.NextSeq() == 42);  // failed create does not consume a seq
    auto b = m.Create(SoloReq(50, 200));
    CHECK(b.status == Status::Ok && b.instanceSeq == 42);
    CreateRequest nl = PartyReq(); nl.leaderCharacterId = 2;
    e.party.gen = 4;  // new generation: key differs, but 2 is not leader
    CHECK(m.Create(nl).status == Status::NotLeader);
    CreateRequest hard = SoloReq(51, 201); hard.difficulty = Difficulty::Hard;
    CHECK(m.Create(hard).status == Status::DifficultyDisabled);  // Q7 Normal only
    // Exhaustion at 2^31-1 (§2.1): last seq is handed out, the next is refused, never wraps.
    Env e2; auto m2 = e2.Make({}, Limits::kMaxSeq);
    auto last = m2.Create(SoloReq(60, 300));
    CHECK(last.status == Status::Ok && last.instanceSeq == Limits::kMaxSeq);
    CHECK(m2.Create(SoloReq(61, 301)).status == Status::InstanceExhausted);
    // Destroyed seq never comes back.
    Env e3; auto m3 = e3.Make();
    auto s1 = m3.Create(SoloReq(70, 400)); m3.MarkReady(s1.instanceSeq, 1);
    e3.now += 6 * 60'000; m3.Tick();  // idle -> Closing
    CHECK(m3.MarkClosed(s1.instanceSeq, 1) == Status::Ok);
    auto s2 = m3.Create(SoloReq(70, 400));
    CHECK(s2.status == Status::Ok && s2.instanceSeq == s1.instanceSeq + 1);
    CHECK(m3.CheckInvariants());
}

static void TestAllocDeadline() {
    for (Ms d : {-1, 0, 1}) {
        Env e; auto m = e.Make();
        auto r = m.Create(PartyReq());
        e.now += 10'000 + d;
        CHECK(m.MarkReady(r.instanceSeq, 8) == (d < 0 ? Status::StaleAssignment : Status::StaleAssignment));
        Status s = m.MarkReady(r.instanceSeq, 9);
        CHECK(s == (d < 0 ? Status::Ok : Status::DeadlinePassed));
        m.Tick();
        const DungeonInstance* in = m.Find(r.instanceSeq);
        if (d < 0) CHECK(in && in->state == State::Open);
        else CHECK(in == nullptr);  // Failed, slot + party key released
        if (d >= 0) CHECK(m.Create(PartyReq()).status == Status::Ok);
    }
}

static void TestAdmission() {
    Env e; auto m = e.Make();
    auto r = m.Create(PartyReq());
    CHECK(m.IssueTicket(r.instanceSeq, 1, 500) == Status::WrongState);  // no ticket before Open
    m.MarkReady(r.instanceSeq, 9);
    const std::uint32_t s = r.instanceSeq;
    CHECK(m.Enter(s, 999, 1, 1) == Status::WrongDestination);  // no ticket
    CHECK(m.IssueTicket(s, 1, 500) == Status::Ok);
    CHECK(m.Enter(s, 500, 1, 2) == Status::WrongDestination);  // ticket of someone else
    CHECK(m.Enter(s, 500, 1, 1) == Status::Ok);
    CHECK(m.Enter(s, 500, 1, 1) == Status::Ok);  // replay -> same result
    CHECK(m.Find(s)->memberCount == 1);         // ... without extra occupancy
    // Replay after leaving must not re-admit.
    CHECK(m.Leave(s, 1) == Status::Ok);
    CHECK(m.ReturnCompleted(s, 1) == Status::Ok);
    CHECK(m.Enter(s, 500, 1, 1) == Status::Ok);
    CHECK(m.Find(s)->memberCount == 0);
    // Non-member refused; expired ticket refused at TTL boundary.
    CHECK(Admit(m, s, 99, 501) == Status::NotMember);
    CHECK(m.IssueTicket(s, 2, 502) == Status::Ok);
    e.now += 30'000 - 1;
    CHECK(m.Enter(s, 502, 1, 2) == Status::Ok);
    CHECK(m.IssueTicket(s, 3, 503) == Status::Ok);
    e.now += 30'000;
    CHECK(m.Enter(s, 503, 1, 3) == Status::WrongDestination);
    // Solo instance admits only its creator.
    auto so = m.Create(SoloReq(50, 200)); m.MarkReady(so.instanceSeq, 1);
    CHECK(Admit(m, so.instanceSeq, 51, 600) == Status::NotMember);
    CHECK(Admit(m, so.instanceSeq, 50, 601) == Status::Ok);
    CHECK(m.CheckInvariants());
}

static void TestCapacity() {
    Env e; auto m = e.Make();
    const std::uint32_t s = OpenParty(e, m);
    for (std::uint64_t c = 1; c <= 7; ++c) CHECK(Admit(m, s, c, 1000 + c) == Status::Ok);
    CHECK(Admit(m, s, 8, 1008) == Status::Full);  // §4.2 step 6 <= 7
    CHECK(m.Leave(s, 3) == Status::Ok && m.ReturnCompleted(s, 3) == Status::Ok);
    CHECK(Admit(m, s, 8, 1009) == Status::Ok);
    // Pool cap.
    Config c; c.poolCap = 2;
    Env e2; auto m2 = e2.Make(c);
    CHECK(m2.Create(SoloReq(1, 1)).status == Status::Ok);
    CHECK(m2.Create(SoloReq(2, 2)).status == Status::Ok);
    CHECK(m2.Create(SoloReq(3, 3)).status == Status::InstanceBusy);
    // Per-account 5 per 10 min, boundary.
    Env e3; auto m3 = e3.Make();
    std::vector<std::uint32_t> seqs;
    for (int i = 0; i < 5; ++i) {
        auto r = m3.Create(SoloReq(10 + i, 555));
        CHECK(r.status == Status::Ok);
    }
    CHECK(m3.Create(SoloReq(20, 555)).status == Status::RateLimited);
    CHECK(m3.Create(SoloReq(21, 556)).status == Status::Ok);
    e3.now += 10 * 60'000 - 1;
    CHECK(m3.Create(SoloReq(22, 555)).status == Status::RateLimited);
    e3.now += 1;
    CHECK(m3.Create(SoloReq(23, 555)).status == Status::Ok);
}

// Idle close at D-1 / D / D+1 (D = 5 min after the instance became empty).
static void TestIdleBoundaries() {
    const Ms D = 5 * 60'000;
    for (Ms d : {-1, 0, 1}) {
        Env e; auto m = e.Make();
        const std::uint32_t s = OpenParty(e, m);
        CHECK(Admit(m, s, 1, 1) == Status::Ok);
        e.now += 1234;
        m.Leave(s, 1); m.ReturnCompleted(s, 1);
        const Ms emptyAt = e.now;
        e.now = emptyAt + D + d; m.Tick();
        CHECK(m.Find(s)->state == (d < 0 ? State::Open : State::Closing));
        if (d >= 0) CHECK(m.Find(s)->closeReason == CloseReason::Idle);
    }
    // Empty since Open (nobody ever entered).
    for (Ms d : {-1, 0, 1}) {
        Env e; auto m = e.Make();
        const std::uint32_t s = OpenParty(e, m);
        e.now += D + d; m.Tick();
        CHECK(m.Find(s)->state == (d < 0 ? State::Open : State::Closing));
    }
    // Offline member inside grace keeps it non-empty: empty starts at offlineSince + 5 min grace.
    for (Ms d : {-1, 0, 1}) {
        Env e; auto m = e.Make();
        const std::uint32_t s = OpenParty(e, m);
        CHECK(Admit(m, s, 2, 1) == Status::Ok);
        CHECK(m.Disconnect(s, 2) == Status::Ok);
        const Ms off = e.now;
        e.now = off + 5 * 60'000 - 1; m.Tick();
        CHECK(m.Find(s)->state == State::Open);
        CHECK(m.Find(s)->emptySince == -1);
        e.now = off + 5 * 60'000 + D + d; m.Tick();  // single late tick: timing must still be exact
        CHECK(m.Find(s)->state == (d < 0 ? State::Open : State::Closing));
    }
    // A pending ticket is a pending admission: empty starts at ticket expiry.
    for (Ms d : {-1, 0, 1}) {
        Env e; auto m = e.Make();
        const std::uint32_t s = OpenParty(e, m);
        e.now += 1000;
        CHECK(m.IssueTicket(s, 3, 9) == Status::Ok);
        const Ms exp = e.now + 30'000;
        e.now = exp + D + d; m.Tick();
        CHECK(m.Find(s)->state == (d < 0 ? State::Open : State::Closing));
    }
    // Reconnect within grace cancels emptiness.
    {
        Env e; auto m = e.Make();
        const std::uint32_t s = OpenParty(e, m);
        Admit(m, s, 2, 1); m.Disconnect(s, 2);
        e.now += 4 * 60'000; m.Tick();
        CHECK(m.Reconnect(s, 2) == Status::Ok);
        e.now += 60 * 60'000; m.Tick();
        CHECK(m.Find(s)->state == State::Open);
    }
}

static void TestLifetime() {
    const Ms L = 2LL * 60 * 60'000;
    for (Ms d : {-1, 0, 1}) {
        Env e; auto m = e.Make();
        const std::uint32_t s = OpenParty(e, m);
        Admit(m, s, 1, 1);
        e.now += L + d; m.Tick();
        const DungeonInstance* in = m.Find(s);
        CHECK(in->state == (d < 0 ? State::Open : State::Closing));
        if (d >= 0) {
            CHECK(in->closeReason == CloseReason::Lifetime);
            CHECK(in->members[0].returning);                        // §4.3 step 3 return
            CHECK(m.MarkClosed(s, 9) == Status::NotEmpty);          // nobody may remain
            CHECK(Admit(m, s, 2, 2) == Status::WrongState);         // fence
            CHECK(m.ReturnCompleted(s, 1) == Status::Ok);
            CHECK(m.MarkClosed(s, 8) == Status::StaleAssignment);
            CHECK(m.MarkClosed(s, 9) == Status::Ok);
            CHECK(m.Find(s) == nullptr);
        }
    }
}

static void TestResetAndPartyRules() {
    Env e; auto m = e.Make();
    const std::uint32_t s = OpenParty(e, m);
    Admit(m, s, 2, 1);
    CHECK(m.Reset(s, 2) == Status::NotLeader);
    CHECK(m.Reset(s, 1) == Status::NotEmpty);
    // §5 left party while inside -> return after 60 s (D-1 / D).
    CHECK(m.PartyMemberLeft(s, 2) == Status::Ok);
    e.party.members.erase(2);
    const Ms left = e.now;
    e.now = left + 60'000 - 1; m.Tick();
    CHECK(!m.Find(s)->members[0].returning);
    e.party.members.insert(2);  // rejoin does not cancel the scheduled return
    e.now = left + 60'000; m.Tick();
    CHECK(m.Find(s)->members[0].returning);
    CHECK(m.ReturnCompleted(s, 2) == Status::Ok);
    // Rejoined member may re-enter with a new ticket; a non-member may not.
    CHECK(Admit(m, s, 2, 2) == Status::Ok);
    m.Leave(s, 2); m.ReturnCompleted(s, 2);
    e.party.members.erase(2);
    CHECK(Admit(m, s, 2, 3) == Status::NotMember);
    // The refused attempt's ticket is still a pending admission until it expires (§4.3 "empty").
    e.now += 30'000 - 1;
    CHECK(m.Reset(s, 1) == Status::NotEmpty);
    e.now += 1;
    // Reset: leader + empty.
    CHECK(m.Reset(s, 1) == Status::Ok);
    CHECK(m.Find(s)->state == State::Closing && m.Find(s)->closeReason == CloseReason::Reset);
    CHECK(m.MarkClosed(s, 9) == Status::Ok);
    // Party key released -> leader may create again.
    CHECK(m.Create(PartyReq()).status == Status::Ok);
    // Reset refused while an offline member is inside its grace.
    Env e2; auto m2 = e2.Make();
    const std::uint32_t s2 = OpenParty(e2, m2);
    Admit(m2, s2, 4, 1); m2.Disconnect(s2, 4);
    e2.now += 5 * 60'000 - 1;
    CHECK(m2.Reset(s2, 1) == Status::NotEmpty);
    e2.now += 1;
    CHECK(m2.Reset(s2, 1) == Status::Ok);
}

static void TestLockout() {
    Config c; c.enabledDifficultyMask = 0x0F;
    Env e; auto m = e.Make(c);
    // Hard: 3 per day; charged once per (character, instance).
    auto mk = [&](std::uint64_t acct) {
        CreateRequest r = SoloReq(50, acct); r.difficulty = Difficulty::Hard;
        auto x = m.Create(r); m.MarkReady(x.instanceSeq, 1); return x.instanceSeq;
    };
    std::uint64_t tk = 1;
    auto runOnce = [&](std::uint32_t s) {
        Status st = Admit(m, s, 50, tk++);
        if (st == Status::Ok) { m.Leave(s, 50); m.ReturnCompleted(s, 50); m.Reset(s, 50); m.MarkClosed(s, 1); }
        return st;
    };
    CHECK(m.EntriesLeft(50, 1066, Difficulty::Hard) == 3);
    std::uint32_t s1 = mk(1);
    CHECK(Admit(m, s1, 50, tk++) == Status::Ok);
    m.Leave(s1, 50); m.ReturnCompleted(s1, 50);
    CHECK(Admit(m, s1, 50, tk++) == Status::Ok);  // re-entry same instance: no extra charge
    CHECK(m.EntriesLeft(50, 1066, Difficulty::Hard) == 2);
    // Boss kill binds to s1 until Destroyed.
    CHECK(m.BossKilled(s1) == Status::Ok);
    CHECK(m.BoundInstance(50, 1066, Difficulty::Hard) == s1);
    std::uint32_t s2 = mk(2);
    CHECK(Admit(m, s2, 50, tk++) == Status::LockedToOtherInstance);
    m.Leave(s1, 50); m.ReturnCompleted(s1, 50); m.Reset(s1, 50);
    CHECK(m.MarkClosed(s1, 1) == Status::Ok);
    CHECK(m.BoundInstance(50, 1066, Difficulty::Hard) == 0);
    CHECK(runOnce(s2) == Status::Ok);
    CHECK(runOnce(mk(3)) == Status::Ok);
    CHECK(m.EntriesLeft(50, 1066, Difficulty::Hard) == 0);
    std::uint32_t s4 = mk(4);
    CHECK(Admit(m, s4, 50, tk++) == Status::DailyLimit);
    // Day boundary: period_start = now - now % day.
    const Ms nextDay = (e.now / kDay + 1) * kDay;
    e.now = nextDay - 1;
    CHECK(Admit(m, s4, 50, tk++) == Status::DailyLimit);
    e.now = nextDay;
    CHECK(Admit(m, s4, 50, tk++) == Status::Ok);
    CHECK(m.EntriesLeft(50, 1066, Difficulty::Hard) == 2);
    // Normal is unlimited.
    CHECK(m.EntriesLeft(50, 1066, Difficulty::Normal) == 255);
    CHECK(m.CheckInvariants());
}

// Randomized sequence against invariants + a shadow model of seq monotonicity and occupancy.
static void TestRandomized() {
    for (std::uint32_t seed = 1; seed <= 40; ++seed) {
        std::mt19937 rng(seed);
        Env e; Config c; c.enabledDifficultyMask = 0x0F; c.poolCap = 8;
        auto m = e.Make(c);
        std::vector<std::uint32_t> seqs;
        std::uint32_t lastSeq = 0;
        std::uint64_t tk = 1;
        for (int step = 0; step < 3000; ++step) {
            const int op = static_cast<int>(rng() % 12);
            const std::uint64_t ch = 1 + rng() % 10;
            const std::uint32_t s = seqs.empty() ? 0 : seqs[rng() % seqs.size()];
            switch (op) {
            case 0: {
                CreateRequest r = (rng() % 2) ? PartyReq(rng() % 4) : SoloReq(ch, rng() % 4);
                r.difficulty = static_cast<Difficulty>(rng() % 4);
                e.party.gen = 3 + rng() % 3;
                auto x = m.Create(r);
                if (x.status == Status::Ok) {
                    CHECK(x.instanceSeq > lastSeq);  // §2.1 strictly monotonic, never reused
                    lastSeq = x.instanceSeq;
                    seqs.push_back(x.instanceSeq);
                }
                break;
            }
            case 1: m.MarkReady(s, rng() % 2 ? 9 : 1); break;
            case 2: { std::uint64_t t = tk++; if (m.IssueTicket(s, ch, t) == Status::Ok && rng() % 4) m.Enter(s, t, 1, ch); break; }
            case 3: m.Enter(s, tk > 1 ? 1 + rng() % (tk - 1) : 0, 1, ch); break;  // replays / bogus
            case 4: m.Leave(s, ch); break;
            case 5: m.ReturnCompleted(s, ch); break;
            case 6: m.Disconnect(s, ch); break;
            case 7: m.Reconnect(s, ch); break;
            case 8: m.PartyMemberLeft(s, ch); break;
            case 9: m.BossKilled(s); break;
            case 10: m.Reset(s, ch); m.MarkClosed(s, rng() % 2 ? 9 : 1); break;
            default: e.now += static_cast<Ms>(rng() % 120'000); m.Tick(); break;
            }
            if (rng() % 7 == 0) e.party.members.erase(ch); else e.party.members.insert(ch);
            const DungeonInstance* in = s ? m.Find(s) : nullptr;
            if (in) {
                CHECK(in->memberCount <= Limits::kMaxMembers);
                if (in->state == State::Open && in->openedAt != 0) CHECK(e.now - in->openedAt <= c.lifetimeMs + 120'000);
            }
            if (!m.CheckInvariants()) { CHECK(false); break; }
            CHECK(m.ActiveCount() <= c.poolCap);
        }
    }
}

// Q4: a rejected Enter writes nothing. Snapshot before/after each rejection code must be byte-identical.
static void ExpectRejectNoWrite(InstanceManager& m, std::uint32_t seq, std::uint64_t tk, std::uint32_t att,
                                std::uint64_t c, Status want) {
    const auto before = Peer::Snapshot(m);
    const Status got = m.Enter(seq, tk, att, c);
    CHECK(got == want);
    if (got != want) std::printf("  got %d want %d\n", static_cast<int>(got), static_cast<int>(want));
    CHECK(Peer::Snapshot(m) == before);
}

static void TestRejectAfterDayChangeWritesNothing() {
    Config c; c.enabledDifficultyMask = 0x0F;
    Env e; auto m = e.Make(c);
    CreateRequest r = PartyReq(); r.difficulty = Difficulty::Hard;
    auto x = m.Create(r); CHECK(m.MarkReady(x.instanceSeq, 9) == Status::Ok);
    const std::uint32_t s = x.instanceSeq;
    CHECK(Admit(m, s, 2, 10) == Status::Ok);  // day 1: char 2 has a row, 1 entry used
    const Ms day1 = Peer::RowPeriod(m, 2);
    CHECK(day1 >= 0);
    e.now = (e.now / kDay + 1) * kDay + 5;   // day 2
    // char 3 (no row) and a fresh char-2-like case: both rejected NotMember after the period changed.
    CHECK(m.IssueTicket(s, 3, 11) == Status::Ok);
    e.party.members.erase(3);
    ExpectRejectNoWrite(m, s, 11, 1, 3, Status::NotMember);
    CHECK(Peer::Rows(m, 3) == 0);             // no lockout row inserted
    CHECK(m.Leave(s, 2) == Status::Ok && m.ReturnCompleted(s, 2) == Status::Ok);
    // char 2 must be a non-member for a new instance to reach a rejection with its old-day row present.
    ++e.party.gen;  // one instance per party generation (PartyHasInstance)
    auto z = m.Create([&] { CreateRequest q = PartyReq(102); q.difficulty = Difficulty::Hard;
                            q.partyGeneration = e.party.gen; return q; }());
    CHECK(m.MarkReady(z.instanceSeq, 9) == Status::Ok);
    CHECK(m.IssueTicket(z.instanceSeq, 2, 12) == Status::Ok);
    e.party.members.erase(2);
    ExpectRejectNoWrite(m, z.instanceSeq, 12, 1, 2, Status::NotMember);
    CHECK(Peer::RowPeriod(m, 2) == day1);     // old-day row not reset
    e.party.members.insert(2);
    // Accepted path unchanged: first accepted entry of the new day rolls the period over (3 -> 2 left).
    CHECK(m.Enter(z.instanceSeq, 12, 2, 2) == Status::Ok);
    CHECK(Peer::RowPeriod(m, 2) == (e.now / kDay) * kDay);
    CHECK(m.EntriesLeft(2, 1066, Difficulty::Hard) == 2);
    CHECK(m.CheckInvariants());
}

static void TestEveryRejectCodeWritesNothing() {
    Config c; c.enabledDifficultyMask = 0x0F;
    Env e; auto m = e.Make(c);
    auto hard = [&](std::uint64_t acct) {
        ++e.party.gen;  // one instance per party generation; older instances' members turn NotMember
        CreateRequest r = PartyReq(acct); r.difficulty = Difficulty::Hard; r.partyGeneration = e.party.gen;
        auto x = m.Create(r); CHECK(x.status == Status::Ok); CHECK(m.MarkReady(x.instanceSeq, 9) == Status::Ok);
        return x.instanceSeq;
    };
    const std::uint32_t s = hard(1);
    ExpectRejectNoWrite(m, 0xFFFFFF, 1, 1, 1, Status::NoSuchInstance);
    ExpectRejectNoWrite(m, s, 999, 1, 1, Status::WrongDestination);       // no ticket
    CHECK(m.IssueTicket(s, 1, 20) == Status::Ok);
    ExpectRejectNoWrite(m, s, 20, 1, 2, Status::WrongDestination);        // someone else's ticket
    CHECK(m.Enter(s, 20, 1, 1) == Status::Ok);
    ExpectRejectNoWrite(m, s, 20, 1, 2, Status::WrongDestination);        // ledger replay, other character
    CHECK(m.IssueTicket(s, 1, 21) == Status::Ok);
    ExpectRejectNoWrite(m, s, 21, 1, 1, Status::AlreadyInside);
    e.party.members.insert(99);
    CHECK(m.IssueTicket(s, 99, 22) == Status::Ok);
    e.party.members.erase(99);
    ExpectRejectNoWrite(m, s, 22, 1, 99, Status::NotMember);
    for (std::uint64_t ch = 2; ch <= 7; ++ch) CHECK(Admit(m, s, ch, 30 + ch) == Status::Ok);
    CHECK(m.IssueTicket(s, 8, 40) == Status::Ok);
    ExpectRejectNoWrite(m, s, 40, 1, 8, Status::Full);
    // DailyLimit: char 8 spends 3 Hard entries on 3 instances, the 4th is refused.
    std::uint64_t tk = 100;
    for (int i = 0; i < 3; ++i) {
        const std::uint32_t si = hard(10 + i);
        CHECK(Admit(m, si, 8, tk++) == Status::Ok);
        CHECK(m.Leave(si, 8) == Status::Ok && m.ReturnCompleted(si, 8) == Status::Ok);
    }
    const std::uint32_t s4 = hard(20);
    CHECK(m.IssueTicket(s4, 8, tk) == Status::Ok);
    ExpectRejectNoWrite(m, s4, tk++, 1, 8, Status::DailyLimit);
    // LockedToOtherInstance: s is cleared -> its members are bound to s.
    CHECK(m.BossKilled(s) == Status::Ok);
    CHECK(m.Leave(s, 1) == Status::Ok && m.ReturnCompleted(s, 1) == Status::Ok);
    CHECK(m.IssueTicket(s4, 1, tk) == Status::Ok);
    ExpectRejectNoWrite(m, s4, tk++, 1, 1, Status::LockedToOtherInstance);
    // WrongState is not reachable through Enter: tickets are only issued while Open and BeginClosing drops them,
    // so a Closing instance answers WrongDestination first. Check that path writes nothing too.
    CHECK(m.IssueTicket(s4, 2, tk) == Status::Ok);
    e.now += 30'000;
    CHECK(m.Reset(s4, 1) == Status::Ok);
    ExpectRejectNoWrite(m, s4, tk++, 1, 2, Status::WrongDestination);
    // TableFull (ledger) and TableFull (lockout table): fill the 256-row lockout table with fresh characters.
    int rows = 0;
    for (const auto& id : {1, 2, 3, 4, 5, 6, 7, 8}) rows += Peer::Rows(m, static_cast<std::uint64_t>(id));
    std::uint64_t ch = 1000;
    std::uint32_t last = 0;
    for (std::uint64_t acct = 300; rows < Limits::kMaxLockouts && acct < 310; ++acct) {  // bounded for mutants
        last = hard(acct);
        for (int k = 0; k < Limits::kMaxLedger && rows < Limits::kMaxLockouts; ++k, ++ch) {
            e.party.members.insert(ch);
            CHECK(Admit(m, last, ch, tk++) == Status::Ok);
            CHECK(m.Leave(last, ch) == Status::Ok && m.ReturnCompleted(last, ch) == Status::Ok);
            ++rows;
        }
    }
    e.party.members.insert(ch);
    CHECK(m.IssueTicket(last, ch, tk) == Status::Ok);
    ExpectRejectNoWrite(m, last, tk++, 1, ch, Status::TableFull);         // lockout table full
    CHECK(Peer::Rows(m, ch) == 0);
    // Ledger full: top up `last` with characters that already own a lockout row (no new row needed).
    for (std::uint64_t k = 1000; k < 1000 + Limits::kMaxLedger && m.Find(last) &&
                                 m.Find(last)->ledgerCount < Limits::kMaxLedger; ++k) {  // bounded for mutants
        CHECK(Admit(m, last, k, tk++) == Status::Ok);
        CHECK(m.Leave(last, k) == Status::Ok && m.ReturnCompleted(last, k) == Status::Ok);
    }
    CHECK(m.Find(last) && m.Find(last)->ledgerCount == Limits::kMaxLedger);
    CHECK(m.IssueTicket(last, 1, tk) == Status::Ok);
    ExpectRejectNoWrite(m, last, tk++, 1, 1, Status::TableFull);           // ledger full
    CHECK(m.CheckInvariants());
}

// Fill the lockout table to `target` used rows with Hard admissions of fresh characters (bounded loops).
static void FillLockouts(Env& e, InstanceManager& m, int target, std::uint64_t& ch, std::uint64_t& tk) {
    int used = 0;
    for (std::uint64_t c = 1; c < 100; ++c) used += Peer::Rows(m, c);
    for (std::uint64_t acct = 500; used < target && acct < 520; ++acct) {
        ++e.party.gen;
        CreateRequest r = PartyReq(acct); r.difficulty = Difficulty::Hard; r.partyGeneration = e.party.gen;
        auto x = m.Create(r); CHECK(x.status == Status::Ok); CHECK(m.MarkReady(x.instanceSeq, 9) == Status::Ok);
        for (int k = 0; k < Limits::kMaxLedger && used < target; ++k, ++ch) {
            e.party.members.insert(ch);
            CHECK(Admit(m, x.instanceSeq, ch, tk++) == Status::Ok);
            CHECK(m.Leave(x.instanceSeq, ch) == Status::Ok && m.ReturnCompleted(x.instanceSeq, ch) == Status::Ok);
            ++used;
        }
    }
    CHECK(used == target);
}

// Q5: BossKilled with a nearly full lockout table. The old pass 1 inserted 2 of 4 rows and set clearedAt,
// then returned TableFull. Now the rejected call must leave every byte unchanged.
static void TestBossKilledTableFullWritesNothing() {
    Config c; c.enabledDifficultyMask = 0x0F;
    Env e; auto m = e.Make(c);
    std::uint64_t ch = 2000, tk = 1;
    // Normal is unlimited: admission writes no lockout row, so members 1..4 have none.
    const std::uint32_t s = OpenParty(e, m);
    for (std::uint64_t id = 1; id <= 4; ++id) CHECK(Admit(m, s, id, 900 + id) == Status::Ok);
    for (std::uint64_t id = 1; id <= 4; ++id) CHECK(Peer::Rows(m, id) == 0);
    FillLockouts(e, m, Limits::kMaxLockouts - 2, ch, tk);  // 2 free slots, 4 rows needed
    const auto before = Peer::Snapshot(m);
    CHECK(m.BossKilled(s) == Status::TableFull);
    CHECK(Peer::Snapshot(m) == before);
    CHECK(m.Find(s) && m.Find(s)->clearedAt == 0);
    for (std::uint64_t id = 1; id <= 4; ++id) CHECK(Peer::Rows(m, id) == 0);
    // Exactly enough room: 3 of the 4 leave, the remaining 1 member needs 1 of 2 free slots -> accepted.
    for (std::uint64_t id = 2; id <= 4; ++id)
        CHECK(m.Leave(s, id) == Status::Ok && m.ReturnCompleted(s, id) == Status::Ok);
    CHECK(m.BossKilled(s) == Status::Ok);
    CHECK(m.BoundInstance(1, 1066, Difficulty::Normal) == s);
    CHECK(m.Find(s) && m.Find(s)->clearedAt == e.now);
    CHECK(m.CheckInvariants());
}

// Positive multi-member clear: rows for some members exist, others are new; all get bound, clearedAt set once.
static void TestBossKilledMultiMember() {
    Config c; c.enabledDifficultyMask = 0x0F;
    Env e; auto m = e.Make(c);
    CreateRequest r = PartyReq(); r.difficulty = Difficulty::Hard;
    auto x = m.Create(r); CHECK(m.MarkReady(x.instanceSeq, 9) == Status::Ok);
    const std::uint32_t s = x.instanceSeq;
    for (std::uint64_t id = 1; id <= 7; ++id) CHECK(Admit(m, s, id, 50 + id) == Status::Ok);  // Hard: rows exist
    Env e2; auto n = e2.Make(c);
    const std::uint32_t sn = OpenParty(e2, n);
    for (std::uint64_t id = 1; id <= 7; ++id) CHECK(Admit(n, sn, id, 60 + id) == Status::Ok);  // Normal: no rows
    const Ms t1 = e.now;
    CHECK(m.BossKilled(s) == Status::Ok);
    CHECK(n.BossKilled(sn) == Status::Ok);
    for (std::uint64_t id = 1; id <= 7; ++id) {
        CHECK(m.BoundInstance(id, 1066, Difficulty::Hard) == s);
        CHECK(n.BoundInstance(id, 1066, Difficulty::Normal) == sn);
        CHECK(Peer::Rows(m, id) == 1 && Peer::Rows(n, id) == 1);
        CHECK(m.EntriesLeft(id, 1066, Difficulty::Hard) == 2);  // binding does not charge an entry
    }
    e.now += 1000;
    CHECK(m.BossKilled(s) == Status::Ok);  // second kill: idempotent, clearedAt kept
    CHECK(m.Find(s) && m.Find(s)->clearedAt == t1);
    CHECK(m.CheckInvariants() && n.CheckInvariants());
}

// dq6: admit `n` fresh characters (Hard, charged -> one lockout row each) through public API; bounded loops.
static void AdmitFresh(Env& e, InstanceManager& m, int n, std::uint64_t& ch, std::uint64_t& tk, std::uint64_t acct) {
    int done = 0;
    for (std::uint64_t a = acct; done < n && a < acct + 20; ++a) {
        ++e.party.gen;
        CreateRequest r = PartyReq(a); r.difficulty = Difficulty::Hard; r.partyGeneration = e.party.gen;
        auto x = m.Create(r); CHECK(x.status == Status::Ok); CHECK(m.MarkReady(x.instanceSeq, 9) == Status::Ok);
        for (int k = 0; k < Limits::kMaxLedger && done < n; ++k, ++ch, ++done) {
            e.party.members.insert(ch);
            CHECK(Admit(m, x.instanceSeq, ch, tk++) == Status::Ok);
            CHECK(m.Leave(x.instanceSeq, ch) == Status::Ok && m.ReturnCompleted(x.instanceSeq, ch) == Status::Ok);
        }
    }
    CHECK(done == n);
}

// dq6 (Codex dq5-review-0720): cross-period Hard. Reachable pre-state, all via public API:
//   day D 23:00  B (id 2) solo Hard admission -> row slot 0; 254 fillers -> slots 1..254; A (id 1) solo Hard -> slot 255.
//   day D 23:30  party instance X (Hard) opened; A and B admitted in `order` (existing rows, entry charged).
//   day D+1 00:05 (X still Open, lifetime 2 h) `d1Fill` fresh admissions reclaim stale rows lowest-first:
//                 B's slot 0 first, then fillers; A's slot 255 is stale+unbound and last.
// Input: BossKilled(X). Expected: same outcome for [A,B] and [B,A]; Ok binds both, TableFull writes nothing.
struct CrossResult { Status st; bool aBound, bBound; int aSlot, bSlot; };
static CrossResult RunCrossPeriod(bool aFirst, int d1Fill, bool bLeaves = false) {
    Config c; c.enabledDifficultyMask = 0x0F;
    Env e; auto m = e.Make(c);
    const Ms dayD = 10 * kDay;
    e.now = dayD + kDay - 60 * 60'000;  // D 23:00
    std::uint64_t ch = 2000, tk = 1;
    const std::uint64_t A = 1, B = 2;
    auto soloRow = [&](std::uint64_t who, std::uint64_t acct) {
        CreateRequest r = SoloReq(who, acct); r.difficulty = Difficulty::Hard;
        auto y = m.Create(r); CHECK(y.status == Status::Ok); CHECK(m.MarkReady(y.instanceSeq, 1) == Status::Ok);
        CHECK(Admit(m, y.instanceSeq, who, tk++) == Status::Ok);
        CHECK(m.Leave(y.instanceSeq, who) == Status::Ok && m.ReturnCompleted(y.instanceSeq, who) == Status::Ok);
    };
    soloRow(B, 900);
    AdmitFresh(e, m, Limits::kMaxLockouts - 2, ch, tk, 500);
    soloRow(A, 901);
    CHECK(Peer::SlotOf(m, B) == 0 && Peer::SlotOf(m, A) == Limits::kMaxLockouts - 1);
    e.now = dayD + kDay - 30 * 60'000;  // D 23:30
    ++e.party.gen;  // fresh party generation (the fill instances hold the earlier ones)
    CreateRequest r = PartyReq(100); r.difficulty = Difficulty::Hard; r.partyGeneration = e.party.gen;
    auto x = m.Create(r);
    CHECK(x.status == Status::Ok); CHECK(m.MarkReady(x.instanceSeq, 9) == Status::Ok);
    const std::uint32_t X = x.instanceSeq;
    const std::uint64_t first = aFirst ? A : B, second = aFirst ? B : A;
    CHECK(Admit(m, X, first, tk++) == Status::Ok);
    CHECK(Admit(m, X, second, tk++) == Status::Ok);
    if (!m.Find(X)) { CHECK(false); return CrossResult{Status::NoSuchInstance, false, false, -1, -1}; }
    CHECK(m.Find(X)->memberCount == 2 && m.Find(X)->members[0].characterId == first);
    if (bLeaves) CHECK(m.Leave(X, B) == Status::Ok && m.ReturnCompleted(X, B) == Status::Ok);
    e.now = dayD + kDay + 5 * 60'000;  // D+1 00:05
    AdmitFresh(e, m, d1Fill, ch, tk, 600);
    CHECK(m.Find(X) && m.Find(X)->state == State::Open);
    CHECK(Peer::SlotOf(m, A) == Limits::kMaxLockouts - 1);  // A's old row kept (stale, unbound)
    if (d1Fill >= 1) CHECK(Peer::Rows(m, B) == 0);          // B's old row reclaimed
    const auto before = Peer::Snapshot(m);
    CrossResult out{};
    out.st = m.BossKilled(X);
    if (out.st == Status::TableFull) {
        CHECK(Peer::Snapshot(m) == before);
        CHECK(m.Find(X)->clearedAt == 0);
    }
    out.aBound = m.BoundInstance(A, 1066, Difficulty::Hard) == X;
    out.bBound = m.BoundInstance(B, 1066, Difficulty::Hard) == X;
    out.aSlot = Peer::SlotOf(m, A); out.bSlot = Peer::SlotOf(m, B);
    if (out.st == Status::Ok) {
        CHECK(out.aBound);
        CHECK(bLeaves || out.bBound);  // all-or-nothing: no member silently skipped
        CHECK(m.Find(X)->clearedAt == e.now);
    } else {
        CHECK(!out.aBound && !out.bBound);
    }
    CHECK(m.CheckInvariants());
    return out;
}

static void TestBossKilledCrossPeriodReservation() {
    // Full table: only reclaimable slot is A's own stale row. B has no row -> TableFull in both orders.
    for (int ord = 0; ord < 2; ++ord) {
        CrossResult r = RunCrossPeriod(ord == 0, Limits::kMaxLockouts - 1);
        CHECK(r.st == Status::TableFull);
    }
    // One reclaimable slot besides A's row (mixed existing A + new B), both orders -> Ok, same slots.
    CrossResult ab = RunCrossPeriod(true, Limits::kMaxLockouts - 2);
    CrossResult ba = RunCrossPeriod(false, Limits::kMaxLockouts - 2);
    CHECK(ab.st == Status::Ok && ba.st == Status::Ok);
    CHECK(ab.aBound && ab.bBound && ba.aBound && ba.bBound);
    CHECK(ab.aSlot == Limits::kMaxLockouts - 1 && ba.aSlot == Limits::kMaxLockouts - 1);
    CHECK(ab.bSlot == ba.bSlot && ab.bSlot >= 0);
    // Table completely full, every member has an existing row (B left before the kill): kill succeeds.
    for (int ord = 0; ord < 2; ++ord) {
        CrossResult r = RunCrossPeriod(ord == 0, Limits::kMaxLockouts - 1, true);
        CHECK(r.st == Status::Ok && r.aBound && r.aSlot == Limits::kMaxLockouts - 1);
    }
}

// dq6: same-period full table, all 7 members hold existing rows -> Ok; and mixed new/existing in reversed order.
static void TestBossKilledFullTableExistingAndMixed() {
    Config c; c.enabledDifficultyMask = 0x0F;
    for (int ord = 0; ord < 2; ++ord) {
        Env e; auto m = e.Make(c);
        CreateRequest r = PartyReq(); r.difficulty = Difficulty::Hard;
        auto x = m.Create(r); CHECK(m.MarkReady(x.instanceSeq, 9) == Status::Ok);
        const std::uint32_t s = x.instanceSeq;
        for (int i = 0; i < 7; ++i) {
            const std::uint64_t id = ord == 0 ? static_cast<std::uint64_t>(1 + i) : static_cast<std::uint64_t>(7 - i);
            CHECK(Admit(m, s, id, 50 + id) == Status::Ok);
        }
        std::uint64_t ch = 2000, tk = 1000;
        AdmitFresh(e, m, Limits::kMaxLockouts - 7, ch, tk, 500);
        CHECK(Peer::Reclaimable(m, 0) == 0);
        CHECK(m.BossKilled(s) == Status::Ok);
        for (std::uint64_t id = 1; id <= 7; ++id) CHECK(m.BoundInstance(id, 1066, Difficulty::Hard) == s);
        CHECK(m.CheckInvariants());
    }
    // Mixed (Normal: no admission rows). Members 1,2 got bound Normal rows in an earlier destroyed instance
    // (unbound now, same period); members 3,4 have none. Exactly 2 free slots. Both orders -> Ok.
    for (int ord = 0; ord < 2; ++ord) {
        Env e; auto m = e.Make(c);
        const std::uint32_t s0 = OpenParty(e, m);
        for (std::uint64_t id = 1; id <= 2; ++id) CHECK(Admit(m, s0, id, 10 + id) == Status::Ok);
        CHECK(m.BossKilled(s0) == Status::Ok);
        for (std::uint64_t id = 1; id <= 2; ++id)
            CHECK(m.Leave(s0, id) == Status::Ok && m.ReturnCompleted(s0, id) == Status::Ok);
        CHECK(m.Reset(s0, 1) == Status::Ok && m.MarkClosed(s0, 9) == Status::Ok);
        const std::uint32_t s = OpenParty(e, m);
        const std::uint64_t order[2][4] = {{1, 3, 2, 4}, {4, 2, 3, 1}};
        for (int i = 0; i < 4; ++i) CHECK(Admit(m, s, order[ord][i], 20 + order[ord][i]) == Status::Ok);
        std::uint64_t ch = 2000, tk = 1000;
        AdmitFresh(e, m, Limits::kMaxLockouts - 4, ch, tk, 500);  // 2 rows (1,2) + 252 + 2 free
        CHECK(Peer::Reclaimable(m, 0) == 2);
        CHECK(m.BossKilled(s) == Status::Ok);
        for (std::uint64_t id = 1; id <= 4; ++id) {
            CHECK(m.BoundInstance(id, 1066, Difficulty::Normal) == s);
            CHECK(Peer::Rows(m, id) >= 1);
        }
        CHECK(m.CheckInvariants());
        // One free slot fewer -> TableFull, nothing written, both orders.
        Env e2; auto n = e2.Make(c);
        const std::uint32_t t0 = OpenParty(e2, n);
        for (std::uint64_t id = 1; id <= 2; ++id) CHECK(Admit(n, t0, id, 10 + id) == Status::Ok);
        CHECK(n.BossKilled(t0) == Status::Ok);
        for (std::uint64_t id = 1; id <= 2; ++id)
            CHECK(n.Leave(t0, id) == Status::Ok && n.ReturnCompleted(t0, id) == Status::Ok);
        CHECK(n.Reset(t0, 1) == Status::Ok && n.MarkClosed(t0, 9) == Status::Ok);
        const std::uint32_t t = OpenParty(e2, n);
        for (int i = 0; i < 4; ++i) CHECK(Admit(n, t, order[ord][i], 20 + order[ord][i]) == Status::Ok);
        std::uint64_t ch2 = 2000, tk2 = 1000;
        AdmitFresh(e2, n, Limits::kMaxLockouts - 3, ch2, tk2, 500);
        const auto before = Peer::Snapshot(n);
        CHECK(n.BossKilled(t) == Status::TableFull);
        CHECK(Peer::Snapshot(n) == before);
    }
}

int main() {
    TestIdsAndCreate();
    TestAllocDeadline();
    TestAdmission();
    TestCapacity();
    TestIdleBoundaries();
    TestLifetime();
    TestResetAndPartyRules();
    TestLockout();
    TestRejectAfterDayChangeWritesNothing();
    TestEveryRejectCodeWritesNothing();
    TestBossKilledTableFullWritesNothing();
    TestBossKilledMultiMember();
    TestBossKilledCrossPeriodReservation();
    TestBossKilledFullTableExistingAndMixed();
    TestRandomized();
    std::printf("dungeon_instance_tests: %d checks, %d failures\n", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}
