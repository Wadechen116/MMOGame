// R57 S1: PartyAuthority + ProjectContent tests (docs/design/r57-roster-projector.md rev3 §3-§5).
// Built also with PARTYAUTH_MUTANT_* defines; each mutant must make this binary fail (WILL_FAIL in CTest).
#include "PartyAuthority.h"

#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <utility>
#include <vector>

using namespace mmo::server::partyauth;

static int g_fail = 0;
#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); g_fail++; } \
    } while (0)

static constexpr uint64_t W = 7;  // local world
static constexpr int64_t G = 300000;

static const PartyMemberFacts* FactOf(const PartyAuthoritySnapshot& s, int64_t c)
{
    for (int i = 0; i < s.count; i++) if (s.members[(size_t)i].charRef == c) return &s.members[(size_t)i];
    return nullptr;
}
static const RosterRowV2* RowOf(const RosterContentV2& r, int64_t c)
{
    for (int i = 0; i < r.count; i++) if (r.rows[(size_t)i].charRef == c) return &r.rows[(size_t)i];
    return nullptr;
}
static bool ExactEmptyUnavailable(const RosterContentV2& r, int64_t viewer)
{
    RosterContentV2 e;
    e.status = Status::Unavailable;
    e.viewerRef = viewer;
    return ContentEqual(r, e);
}

// ---- first-slice fixture: leader 11 offline in grace, viewer 22 (alias 202) online ----
static void TestFirstSlice()
{
    PartyAuthority a(G);
    const uint64_t pid = a.Create(11, 101, W, "Leader");
    CHECK(pid != 0);
    CHECK(a.Join(pid, 22, 202, W, "Viewer"));
    CHECK(a.Join(pid, 33, 303, W, "Third"));
    const int64_t t0 = 1000;
    const auto before = a.Capture(pid, t0, W);
    CHECK(a.GoOffline(11, t0));
    const auto s = a.Capture(pid, t0 + 5000, W);
    CHECK(s.storedLeaderRef == 11);               // leader badge kept
    CHECK(s.count == 3);
    CHECK(s.members[0].charRef == 11);
    const auto* f11 = FactOf(s, 11);
    CHECK(f11 && f11->locationState == (uint8_t)LocationState::OfflineGrace && f11->localAlias == 0 && f11->eligible == 0);
    CHECK(f11 && f11->storedPresence == (uint8_t)StoredPresence::Offline && f11->nodeRef == W);  // Codex correction 1
    CHECK(f11 && f11->graceRemainingMs == (uint32_t)(G - 5000));
    CHECK(f11 && std::strcmp(f11->name, "Leader") == 0);  // name cache retained offline
    CHECK(f11 && f11->presenceSeq == FactOf(before, 11)->presenceSeq + 1);

    RosterContentV2 r;
    CHECK(ProjectContent(s, {22, 1, W}, r) == ProjectError::None);
    CHECK(r.status == Status::Available);
    CHECK(r.storedLeaderRef == 11);
    CHECK(r.count == 3);                           // full list, offline member included
    CHECK(r.viewerManagement == 0);                // management closed
    CHECK(RowOf(r, 22) && RowOf(r, 22)->localAlias == 202);
    CHECK(RowOf(r, 11) && RowOf(r, 11)->locationState == (uint8_t)LocationState::OfflineGrace);
    CHECK(RowOf(r, 11) && RowOf(r, 11)->nodeRef == W);
    std::array<int64_t, MaxMembers> vb{};
    CHECK(VitalsBatchRows(r, vb) == 2 && vb[0] == 22 && vb[1] == 33);  // Codex correction 2: 11's HP unknown

    // Leader returns with a new binding (new alias): seq+1, same epoch, management only for 11.
    CHECK(a.Return(11, 111, W, "Leader", t0 + 6000));
    const auto s2 = a.Capture(pid, t0 + 6000, W);
    CHECK(FactOf(s2, 11)->localAlias == 111);
    CHECK(FactOf(s2, 11)->presenceSeq == f11->presenceSeq + 1);
    CHECK(FactOf(s2, 11)->memberEpoch == f11->memberEpoch);
    CHECK(s2.generation == s.generation);
    RosterContentV2 r11, r22;
    CHECK(ProjectContent(s2, {11, 2, W}, r11) == ProjectError::None);
    CHECK(ProjectContent(s2, {22, 1, W}, r22) == ProjectError::None);
    CHECK(r11.viewerManagement == MgmtAll);
    CHECK(r22.viewerManagement == 0);
    CHECK(!ContentEqual(r, r22));                  // the change is visible to the viewer
}

static void TestEpochSeqMonotonic()
{
    PartyAuthority a(G);
    const uint64_t pid = a.Create(1, 1, W, "A");
    CHECK(a.Join(pid, 2, 2, W, "B"));
    const auto s0 = a.Capture(pid, 0, W);
    const uint64_t e2 = FactOf(s0, 2)->memberEpoch;
    CHECK(a.GoOffline(2, 10));
    CHECK(a.Return(2, 3, W, "B", 20));
    CHECK(a.Transfer(2, 4, W));
    const auto s1 = a.Capture(pid, 30, W);
    CHECK(FactOf(s1, 2)->presenceSeq == FactOf(s0, 2)->presenceSeq + 3);
    // GEN change (join/kick) must not reset presenceSeq
    const uint64_t seqBefore = FactOf(s1, 2)->presenceSeq;
    CHECK(a.Join(pid, 5, 5, W, "E"));
    CHECK(a.Kick(1, 5));
    const auto s2 = a.Capture(pid, 30, W);
    CHECK(s2.generation == s1.generation + 2);
    CHECK(FactOf(s2, 2)->presenceSeq == seqBefore);
    // rejoin => new epoch, never reused
    CHECK(a.Leave(2));
    CHECK(a.Join(pid, 2, 6, W, "B"));
    const auto s3 = a.Capture(pid, 30, W);
    CHECK(FactOf(s3, 2)->memberEpoch != e2);
    CHECK(FactOf(s3, 2)->memberEpoch > e2);
    CHECK(s3.generation == s2.generation + 2);
}

static void TestNameCache()
{
    PartyAuthority a(1000);
    const uint64_t pid = a.Create(1, 1, W, "Lead");
    CHECK(a.Join(pid, 2, 2, W, "名字"));
    CHECK(a.GoOffline(2, 0));
    CHECK(std::strcmp(FactOf(a.Capture(pid, 999, W), 2)->name, "名字") == 0);  // retained to the end of grace
    CHECK(!a.Rename(2, ""));                       // invalid names rejected
    CHECK(!a.Rename(2, "\xC0\x80"));
    CHECK(a.Rename(2, "New"));
    CHECK(std::strcmp(FactOf(a.Capture(pid, 1, W), 2)->name, "New") == 0);
    CHECK(!a.GraceExpire(2, 999));                 // not yet
    CHECK(!a.Return(2, 9, W, "New", 1000));        // late return refused
    const auto unswept = a.Capture(pid, 1000, W);
    CHECK(FactOf(unswept, 2)->locationState == (uint8_t)LocationState::Unrepresentable);
    RosterContentV2 r;
    CHECK(ProjectContent(unswept, {1, 1, W}, r) == ProjectError::Unrepresentable);
    CHECK(ExactEmptyUnavailable(r, 1));
    CHECK(FactOf(unswept, 2)->storedPresence == (uint8_t)StoredPresence::Unbound && FactOf(unswept, 2)->nodeRef == 0);
    CHECK(a.GraceExpire(2, 1000));
    const auto s = a.Capture(pid, 1000, W);
    CHECK(s.count == 1 && FactOf(s, 2) == nullptr);  // name cache gone with the member
    CHECK(a.PartyOf(2) == 0);
    // rejoin: fresh name, no stale cache
    CHECK(a.Join(pid, 2, 3, W, "Fresh"));
    CHECK(std::strcmp(FactOf(a.Capture(pid, 1000, W), 2)->name, "Fresh") == 0);
}

static void TestUnavailableShape()
{
    PartyAuthority a(G);
    const uint64_t pid = a.Create(1, 1, W, "A");
    CHECK(a.Join(pid, 2, 2, W, "B"));
    CHECK(a.Transfer(2, 9, W + 1));                // online on another world => unrepresentable
    const auto s = a.Capture(pid, 0, W);
    RosterContentV2 r;
    CHECK(ProjectContent(s, {1, 1, W}, r) == ProjectError::Unrepresentable);
    CHECK(r.status == Status::Unavailable && r.viewerRef == 1);
    CHECK(ExactEmptyUnavailable(r, 1));
    CHECK(ProjectContent(s, {77, 1, W}, r) != ProjectError::None);  // not a member
    CHECK(ExactEmptyUnavailable(r, 77));
    std::array<int64_t, MaxMembers> vb{};
    CHECK(VitalsBatchRows(r, vb) == 0);  // Unavailable: no vitals rows
    // a hand-made OfflineGrace row with nodeRef 0 is never valid output (codec2 rejects Offline+nodeRef 0)
    PartyAuthoritySnapshot bad = a.Capture(pid, 0, W);
    bad.members[1].storedPresence = (uint8_t)StoredPresence::Offline;
    bad.members[1].locationState = (uint8_t)LocationState::OfflineGrace;
    bad.members[1].localAlias = 0; bad.members[1].eligible = 0; bad.members[1].nodeRef = 0;
    CHECK(ProjectContent(bad, {1, 1, W}, r) == ProjectError::InvariantFailed && ExactEmptyUnavailable(r, 1));
    // NoParty
    CHECK(ProjectContent(a.Capture(0, 0, W), {5, 1, W}, r) == ProjectError::None);
    CHECK(r.status == Status::NoParty && r.viewerRef == 5 && r.partyRef == 0 && r.count == 0);
    // leader handoff on expiry: first online member
    PartyAuthority b(100);
    const uint64_t q = b.Create(1, 1, W, "A");
    CHECK(b.Join(q, 2, 2, W, "B"));
    CHECK(b.Join(q, 3, 3, W, "C"));
    CHECK(b.GoOffline(2, 0));
    CHECK(b.GoOffline(1, 0));
    CHECK(b.GraceExpire(1, 100));
    CHECK(b.Capture(q, 100, W).storedLeaderRef == 3);
}

// ---- randomized differential / invariant run ----
struct Rng { uint64_t s; uint64_t Next() { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s; } };

// Independent reference projector (straight from §5.2) for differential comparison.
static RosterContentV2 RefProject(const PartyAuthoritySnapshot& s, int64_t viewer)
{
    RosterContentV2 r;
    r.viewerRef = viewer;
    if (s.partyRef == 0) { r.status = Status::NoParty; return r; }
    r.status = Status::Unavailable;
    bool hasViewer = false;
    for (int i = 0; i < s.count; i++)
    {
        const auto& f = s.members[(size_t)i];
        if (f.locationState > 1) return r;
        if (f.locationState == 1 && (f.nodeRef == 0 || f.storedPresence != 1)) return r;
        if (f.charRef == viewer) hasViewer = true;
    }
    if (!hasViewer) return r;
    r.status = Status::Available;
    r.partyRef = s.partyRef; r.generation = s.generation; r.storedLeaderRef = s.storedLeaderRef; r.count = s.count;
    for (int i = 0; i < s.count; i++)
    {
        const auto& f = s.members[(size_t)i];
        auto& w = r.rows[(size_t)i];
        w.charRef = f.charRef; w.memberEpoch = f.memberEpoch; w.presenceSeq = f.presenceSeq;
        w.locationState = f.locationState; w.eligible = f.eligible; w.localAlias = f.localAlias;
        w.graceRemainingMs = f.graceRemainingMs; w.nodeRef = f.nodeRef;
        std::memcpy(w.name, f.name, 32);
        if (f.charRef == viewer && f.charRef == s.storedLeaderRef && f.eligible) r.viewerManagement = MgmtAll;
    }
    return r;
}

static void TestRandomized()
{
    constexpr int kChars = 24, kEvents = 10000;
    PartyAuthority a(500);
    Rng rng{0x9E3779B97F4A7C15ull};
    int64_t now = 1;
    uint32_t nextAlias = 1000;
    std::map<std::pair<int64_t, uint64_t>, uint64_t> lastSeq;  // (char, epoch) -> seq
    std::map<int64_t, uint64_t> lastEpoch;
    std::set<uint64_t> epochsSeen;
    std::map<uint64_t, uint64_t> lastGen;
    std::map<uint64_t, int64_t> lastLeader;
    std::vector<uint64_t> pids;
    for (int ev = 0; ev < kEvents; ev++)
    {
        now += (int64_t)(rng.Next() % 40);
        const int64_t c = 1 + (int64_t)(rng.Next() % kChars);
        const int64_t d = 1 + (int64_t)(rng.Next() % kChars);
        const uint64_t world = (rng.Next() % 8 == 0) ? W + 1 : W;
        bool leaderMayChange = false;
        const uint64_t cpid = a.PartyOf(c);
        switch (rng.Next() % 10)
        {
        case 0: if (uint64_t p = a.Create(c, nextAlias++, world, "N")) pids.push_back(p); break;
        case 1: if (!pids.empty()) a.Join(pids[rng.Next() % pids.size()], c, nextAlias++, world, "J"); break;
        case 2: leaderMayChange = a.Leave(c); break;
        case 3: a.Kick(c, d); break;
        case 4: a.Transfer(c, nextAlias++, world); break;
        case 5: a.GoOffline(c, now); break;
        case 6: a.Return(c, nextAlias++, world, "R", now); break;
        case 7: leaderMayChange = a.GraceExpire(c, now); break;
        case 8: leaderMayChange = a.Delegate(c, d); if (!leaderMayChange) a.Disband(c); break;
        default: a.Rename(c, (rng.Next() & 1) ? "X" : "\xE4\xB8\x80"); break;
        }
        for (const uint64_t pid : pids)
        {
            const auto s = a.Capture(pid, now, W);
            if (s.partyRef == 0) continue;
            CHECK(s.count >= 1 && s.count <= MaxMembers);
            CHECK(s.members[0].charRef == s.storedLeaderRef);
            CHECK(s.generation >= lastGen[pid]);
            if (lastLeader.count(pid) && lastLeader[pid] != s.storedLeaderRef)
                CHECK(leaderMayChange && cpid == pid);
            lastGen[pid] = s.generation;
            lastLeader[pid] = s.storedLeaderRef;
            for (int i = 0; i < s.count; i++)
            {
                const auto& f = s.members[(size_t)i];
                CHECK(f.memberEpoch != 0 && f.presenceSeq != 0);
                auto key = std::make_pair(f.charRef, f.memberEpoch);
                if (!lastSeq.count(key))
                {
                    CHECK(!epochsSeen.count(f.memberEpoch));      // epoch never reused
                    CHECK(f.memberEpoch > lastEpoch[f.charRef]);
                    epochsSeen.insert(f.memberEpoch);
                    lastEpoch[f.charRef] = f.memberEpoch;
                }
                if (f.locationState == (uint8_t)LocationState::OfflineGrace)
                    CHECK(f.storedPresence == (uint8_t)StoredPresence::Offline && f.nodeRef != 0);
                if (f.storedPresence == (uint8_t)StoredPresence::Unbound) CHECK(f.nodeRef == 0);
                CHECK(f.presenceSeq >= lastSeq[key]);             // never goes back, across GEN too
                lastSeq[key] = f.presenceSeq;
            }
            for (int i = 0; i < s.count; i++)
            {
                const int64_t viewer = s.members[(size_t)i].charRef;
                RosterContentV2 got;
                const ProjectError e = ProjectContent(s, {viewer, 1, W}, got);
                CHECK(ContentEqual(got, RefProject(s, viewer)));
                if (e != ProjectError::None) CHECK(ExactEmptyUnavailable(got, viewer));
                std::array<int64_t, MaxMembers> vr{};
                const int nv = VitalsBatchRows(got, vr);
                for (int k = 0; k < nv; k++) { const auto* rw = RowOf(got, vr[(size_t)k]); CHECK(rw && rw->eligible && rw->locationState == 0); }
            }
        }
        if (pids.size() > 64) pids.erase(pids.begin());  // bounded
        if (g_fail > 20) return;
    }
}

int main()
{
    TestFirstSlice();
    TestEpochSeqMonotonic();
    TestNameCache();
    TestUnavailableShape();
    TestRandomized();
    if (g_fail) std::printf("party_authority_tests: %d FAILED\n", g_fail);
    else std::printf("party_authority_tests: all passed\n");
    return g_fail ? 1 : 0;
}
