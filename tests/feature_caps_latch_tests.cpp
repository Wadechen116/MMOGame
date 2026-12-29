// Pure tests: Server/Net/FeatureCapsLatch.h (central C2S 55 owner + conflict latch) and
// Server/Net/ProbeSendSink.h (S2C 1060 synchronous enqueue-success sink) driving
// RttProbe::LagCompManager arm/cancel. Mutant builds (FEATURE_CAPS_MUTANT_*, PROBE_SINK_MUTANT_*)
// must fail (WILL_FAIL).
#include "FeatureCapsLatch.h"
#include "LagCompWiring.h"
#include "ProbeSendSink.h"

#include <cstdint>
#include <cstdio>
#include <vector>

using namespace FeatureCaps;
namespace CFC = ClientFeatureCapabilities;

static int g_checks = 0, g_fail = 0;
#define CHECK(c) do { ++g_checks; if (!(c)) { ++g_fail; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

static CFC::Body B(std::uint32_t features, std::uint8_t version = CFC::kBodyVersion)
{
    CFC::Body b{};
    b[0] = version;
    for (int i = 0; i < 4; ++i) b[1 + i] = std::uint8_t(features >> (8 * i));
    return b;
}

static std::vector<std::pair<std::uint32_t, ConflictReason>> g_logs;
static void Log(std::uint32_t sid, ConflictReason r) { g_logs.emplace_back(sid, r); }

static void TestLatchTransitions()
{
    // Undeclared -> mask0 committed (explicit, supports nothing) -> duplicate -> changed = conflict
    Latch l;
    CHECK(l.GetState() == State::Undeclared && !l.Allows(CFC::ServerProbeRtt) && !l.Conflicted());
    CHECK(l.OnAdmittedBody(B(0)) == Ingress::Committed);
    CHECK(l.Declared() && !l.Conflicted() && !l.Allows(CFC::ServerProbeRtt) && !l.Allows(CFC::DungeonV1));
    CHECK(l.OnAdmittedBody(B(0)) == Ingress::Duplicate && l.Declared());
    CHECK(l.OnAdmittedBody(B(CFC::ServerProbeRtt)) == Ingress::ConflictNow);
    CHECK(l.Conflicted() && l.Reason() == ConflictReason::Changed && !l.Allows(CFC::ServerProbeRtt));
    // post-conflict repeats: original body, new body, invalid body -- never recover
    CHECK(l.OnAdmittedBody(B(0)) == Ingress::ConflictRepeat);
    CHECK(l.OnAdmittedBody(B(CFC::ServerProbeRtt)) == Ingress::ConflictRepeat);
    CHECK(l.OnAdmittedBody(B(0, 9)) == Ingress::ConflictRepeat);
    CHECK(l.Conflicted() && l.Reason() == ConflictReason::Changed && !l.Allows(CFC::DungeonV1));

    // Full mask committed; identical repeat keeps features; changed version conflicts
    Latch f;
    const std::uint32_t both = CFC::ServerProbeRtt | CFC::DungeonV1;
    CHECK(f.OnAdmittedBody(B(both)) == Ingress::Committed);
    CHECK(f.Allows(CFC::ServerProbeRtt) && f.Allows(CFC::DungeonV1));
    CHECK(!f.Allows(both) && !f.Allows(0) && !f.Allows(1u << 7));  // single defined bit only
    CHECK(f.OnAdmittedBody(B(both)) == Ingress::Duplicate && f.Allows(CFC::DungeonV1));
    CHECK(f.OnAdmittedBody(B(both, 2)) == Ingress::ConflictNow && f.Reason() == ConflictReason::Invalid);
    CHECK(!f.Allows(CFC::ServerProbeRtt) && !f.Allows(CFC::DungeonV1));

    // Changed subset mask (Dungeon dropped) conflicts too: masks are never merged
    Latch c;
    CHECK(c.OnAdmittedBody(B(both)) == Ingress::Committed);
    CHECK(c.OnAdmittedBody(B(CFC::ServerProbeRtt)) == Ingress::ConflictNow && !c.Allows(CFC::ServerProbeRtt));

    // Invalid first body (unknown bit / bad version): conflict straight from Undeclared
    Latch i1, i2;
    CHECK(i1.OnAdmittedBody(B(1u << 5)) == Ingress::ConflictNow && i1.Reason() == ConflictReason::Invalid);
    CHECK(i1.OnAdmittedBody(B(CFC::ServerProbeRtt)) == Ingress::ConflictRepeat && !i1.Allows(CFC::ServerProbeRtt));
    CHECK(i2.OnAdmittedBody(B(CFC::ServerProbeRtt, 0)) == Ingress::ConflictNow && i2.Conflicted());
}

static void TestTable()
{
    g_logs.clear();
    Table t(&Log);
    CHECK(t.StateOf(1, 10) == State::Undeclared && !t.Forbidden(1, 10) && !t.Allows(1, 10, CFC::ServerProbeRtt));
    CHECK(t.OnAdmitted(1, 10, B(CFC::ServerProbeRtt)) == Ingress::Committed);
    CHECK(t.Allows(1, 10, CFC::ServerProbeRtt) && !t.Allows(1, 10, CFC::DungeonV1));
    CHECK(t.OnAdmitted(1, 10, B(CFC::ServerProbeRtt)) == Ingress::Duplicate);
    CHECK(t.OnAdmitted(2, 20, B(0)) == Ingress::Committed && !t.Forbidden(2, 20));
    CHECK(t.OnAdmitted(1, 10, B(CFC::DungeonV1)) == Ingress::ConflictNow);
    CHECK(t.Forbidden(1, 10) && !t.Allows(1, 10, CFC::ServerProbeRtt) && !t.Allows(1, 10, CFC::DungeonV1));
    CHECK(t.OnAdmitted(1, 10, B(CFC::ServerProbeRtt)) == Ingress::ConflictRepeat && t.Forbidden(1, 10));
    CHECK(t.OnAdmitted(1, 10, B(CFC::DungeonV1)) == Ingress::ConflictRepeat);
    // logged exactly once for that session, no payload in the hook signature
    CHECK(g_logs.size() == 1 && g_logs[0].first == 1 && g_logs[0].second == ConflictReason::Changed);
    const Stats& s = t.GetStats();
    CHECK(s.declared == 2 && s.duplicates == 1 && s.conflicts == 1 && s.conflictRepeats == 2 && s.logsEmitted == 1);
    // other session unaffected
    CHECK(!t.Forbidden(2, 20) && t.StateOf(2, 20) == State::Declared);
    // fresh session generation resets the latch (reconnect on a reused session id)
    CHECK(t.StateOf(1, 11) == State::Undeclared && !t.Forbidden(1, 11));
    CHECK(t.OnAdmitted(1, 11, B(CFC::DungeonV1)) == Ingress::Committed && t.Allows(1, 11, CFC::DungeonV1));
    CHECK(!t.Forbidden(1, 10));  // old generation no longer addresses the entry
    // explicit ResetSession (disconnect) also resets
    CHECK(t.OnAdmitted(2, 20, B(CFC::ServerProbeRtt)) == Ingress::ConflictNow && t.Forbidden(2, 20));
    t.ResetSession(2);
    CHECK(!t.Forbidden(2, 20) && t.StateOf(2, 20) == State::Undeclared);
    CHECK(t.OnAdmitted(2, 20, B(0)) == Ingress::Committed);
    // log bound: beyond kMaxConflictLogs sessions, conflicts still counted but no more lines
    g_logs.clear();
    Table b(&Log);
    for (std::uint32_t sid = 100; sid < 100 + Table::kMaxConflictLogs + 5; ++sid)
        CHECK(b.OnAdmitted(sid, 1, B(1u << 9)) == Ingress::ConflictNow && b.Forbidden(sid, 1));
    CHECK(g_logs.size() == Table::kMaxConflictLogs && b.GetStats().logsEmitted == Table::kMaxConflictLogs);
    CHECK(b.GetStats().logsSuppressed == 5 && b.GetStats().conflicts == Table::kMaxConflictLogs + 5);
}

// --- sink -------------------------------------------------------------------------------------
struct TryFake {  // explicit bool result
    bool ok = true; std::vector<std::vector<char>> out;
    bool TryQueueSend(std::vector<char>&& d) { if (!ok || d.empty()) return false; out.push_back(std::move(d)); d.clear(); return true; }
    void QueueSend(const void*, std::size_t) { out.emplace_back(); }  // must never be picked
};
struct MovedFake {  // existing moved-vector contract (Asio/Legacy QueueSend(vector&&))
    bool ok = true; std::vector<std::vector<char>> out;
    void QueueSend(std::vector<char>&& d) { if (ok && !d.empty()) { out.push_back(std::move(d)); d.clear(); } }
    void QueueSend(const void*, std::size_t) {}
};
struct VoidCopyFake {  // generic void copying send: no success signal
    std::vector<std::vector<char>> out;
    void QueueSend(const void* p, std::size_t n) { const char* c = (const char*)p; out.emplace_back(c, c + n); }
};

static std::uint64_t g_now = 1000, g_rng = 0x55;

template <typename S>
static void DriveSink(S& fake, bool expectArmed)
{
    RttProbe::LagCompManager m(RttProbe::LagCompMode::Probe, [] { return g_now; }, [] { return ++g_rng; });
    RttProbe::LagCompManager::PingSink sink = [&fake](std::uint32_t, const ServerProbeWire::Bytes& body) {
        std::vector<char> frame(body.begin(), body.end());
        return ProbeSendSink::TryQueueOwned(fake, frame);
    };
    m.MaybePing(3, 1, sink);
    const RttProbe::RttProbeState* st = m.Find(3);
    CHECK(st != nullptr);
    CHECK(st && st->HasPending() == expectArmed);
    CHECK(m.Counters().pingsSent == (expectArmed ? 1u : 0u));
    CHECK(m.Counters().pingsRefused == (expectArmed ? 0u : 1u));
}

static void TestSink()
{
    { TryFake f; DriveSink(f, true); CHECK(f.out.size() == 1 && f.out[0].size() == ServerProbeWire::kBodySize); }
    { TryFake f; f.ok = false; DriveSink(f, false); CHECK(f.out.empty()); }
    { MovedFake f; DriveSink(f, true); CHECK(f.out.size() == 1); }
    { MovedFake f; f.ok = false; DriveSink(f, false); CHECK(f.out.empty()); }
    { VoidCopyFake f; DriveSink(f, false); CHECK(f.out.empty()); }  // void send is never "success"
    // direct helper contract
    { MovedFake f; std::vector<char> e; CHECK(!ProbeSendSink::TryQueueOwned(f, e)); }
    { TryFake f; std::vector<char> v{ 1, 2 }; CHECK(ProbeSendSink::TryQueueOwned(f, v) && v.empty()); }
    { MovedFake f; f.ok = false; std::vector<char> v{ 1, 2 }; CHECK(!ProbeSendSink::TryQueueOwned(f, v) && v.size() == 2); }
}

int main()
{
    TestLatchTransitions();
    TestTable();
    TestSink();
    std::printf("feature_caps_latch_tests: %d checks, %d failures\n", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}
