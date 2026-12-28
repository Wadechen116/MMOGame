// Tests for Server/Net/RttProbeState (pure, unwired). Built three times:
// normal, and as must-fail mutants (RTT_PROBE_MUTANT_NO_CAP,
// RTT_PROBE_MUTANT_ACCEPT_STALE_GENERATION) registered WILL_FAIL.
#include "RttProbeState.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <random>

using namespace RttProbe;
using ServerProbeWire::Ping;
using ServerProbeWire::Pong;

static int g_checks = 0, g_fail = 0;
#define CHECK(c) do { ++g_checks; if (!(c)) { ++g_fail; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)
static bool Near(double a, double b, double e = 1e-6) { return std::fabs(a - b) <= e; }

struct Env {
    std::uint64_t now = 1000;
    std::deque<std::uint64_t> rngQueue;
    std::uint64_t rngFallback = 0x1234;
    RttProbeState Make(std::uint64_t s = 7, std::uint32_t g = 1, Config c = {}) {
        return RttProbeState(s, g, [this] { return now; },
                             [this] { if (rngQueue.empty()) return ++rngFallback;
                                      auto v = rngQueue.front(); rngQueue.pop_front(); return v; }, c);
    }
};
static Pong P(const Ping& p) { return Pong{p.nonce, p.seq}; }

static void TestMatching() {
    Env e; auto st = e.Make();
    Ping p; CHECK(st.TryIssuePing(p)); CHECK(p.nonce != 0); CHECK(st.HasPending());
    Ping q; CHECK(!st.TryIssuePing(q)); CHECK(q.nonce == 0); // at most one pending
    e.now += 80;
    CHECK(st.OnPong(7, 1, P(p)) == PongResult::Accepted);
    CHECK(st.HasSample() && Near(st.RttCompMs(), 80));
    CHECK(st.OnPong(7, 1, P(p)) == PongResult::NoPending); // once only
    // pong without any ping
    Env e2; auto s2 = e2.Make();
    CHECK(s2.OnPong(7, 1, Pong{5, 0}) == PongResult::NoPending);
}

static void TestMismatch() {
    Env e; auto st = e.Make();
    Ping p; CHECK(st.TryIssuePing(p)); e.now += 50;
    CHECK(st.OnPong(8, 1, P(p)) == PongResult::WrongSession);
    CHECK(st.OnPong(7, 2, P(p)) == PongResult::WrongGeneration);
    CHECK(st.OnPong(7, 1, Pong{p.nonce ^ 1, p.seq}) == PongResult::NonceMismatch);
    CHECK(st.OnPong(7, 1, Pong{0, p.seq}) == PongResult::NonceMismatch);
    CHECK(st.OnPong(7, 1, Pong{p.nonce, p.seq + 1}) == PongResult::SeqMismatch);
    CHECK(!st.HasSample() && st.HasPending()); // mismatches do not consume
    CHECK(st.OnPong(7, 1, P(p)) == PongResult::Accepted);
}

static void TestExpiry() {
    Env e; auto st = e.Make();
    Ping p; CHECK(st.TryIssuePing(p));
    e.now += 4999; Ping q; CHECK(!st.TryIssuePing(q));
    e.now += 1; // exactly timeout
    CHECK(st.OnPong(7, 1, P(p)) == PongResult::Expired);
    CHECK(!st.HasSample() && !st.HasPending() && st.ExpiredCount() == 1);
    // expired pending dropped by the next issue; its late pong is not sampled
    CHECK(st.TryIssuePing(p)); e.now += 6000;
    Ping p2; CHECK(st.TryIssuePing(p2)); CHECK(st.ExpiredCount() == 2);
    CHECK(st.OnPong(7, 1, P(p)) != PongResult::Accepted);
    e.now += 40; CHECK(st.OnPong(7, 1, P(p2)) == PongResult::Accepted);
    CHECK(Near(st.RttCompMs(), 40));
    // interval: no new ping before 2 s since last issue
    Ping p3; CHECK(!st.TryIssuePing(p3)); e.now += 1960; CHECK(st.TryIssuePing(p3));
}

static void TestWrap() {
    Env e; Config c; c.firstSeq = 0xFFFFFFFEu; auto st = e.Make(7, 1, c);
    std::uint32_t seqs[3];
    for (auto& s : seqs) { Ping p; CHECK(st.TryIssuePing(p)); s = p.seq; e.now += 10;
        CHECK(st.OnPong(7, 1, P(p)) == PongResult::Accepted); e.now += 2000; }
    CHECK(seqs[0] == 0xFFFFFFFEu && seqs[1] == 0xFFFFFFFFu && seqs[2] == 0u);
    // codec round trip of seq 0
    ServerProbeWire::Bytes b; CHECK(ServerProbeWire::EncodePing(Ping{9, 0}, b));
    Pong d; CHECK(ServerProbeWire::DecodePong(b.data(), b.size(), d) && d.seq == 0 && d.nonce == 9);
}

static void TestZeroNonce() {
    Env e; e.rngQueue = {0, 0, 0, 42}; auto st = e.Make();
    Ping p; CHECK(st.TryIssuePing(p)); CHECK(p.nonce == 42);
    Env e2; auto bad = RttProbeState(7, 1, [&] { return e2.now; }, [] { return std::uint64_t{0}; });
    Ping q; CHECK(!bad.TryIssuePing(q)); CHECK(!bad.HasPending() && q.nonce == 0);
}

static void TestGenerationReset() {
    Env e; auto st = e.Make();
    Ping p; CHECK(st.TryIssuePing(p)); e.now += 100; CHECK(st.OnPong(7, 1, P(p)) == PongResult::Accepted);
    e.now += 2000; CHECK(st.TryIssuePing(p));
    st.ResetGeneration(2);
    CHECK(!st.HasSample() && !st.HasPending());
    CHECK(st.CompensationTiles(AttackKind::Skill, 3.0, 4, 100) == 0.0);
    e.now += 50;
    CHECK(st.OnPong(7, 1, P(p)) == PongResult::WrongGeneration); // stale generation
    CHECK(st.OnPong(7, 2, P(p)) == PongResult::NoPending);       // old pending gone
    CHECK(!st.HasSample());
}

static RttProbeState WithSamples(Env& e, std::initializer_list<std::uint64_t> rtts) {
    auto st = e.Make();
    for (auto r : rtts) { Ping p; st.TryIssuePing(p); e.now += r; st.OnPong(7, 1, P(p)); e.now += 2000; }
    return st;
}

static void TestCapMath() {
    { Env e; auto st = e.Make(); CHECK(st.CompensationTiles(AttackKind::Skill, 3, 4, 100) == 0.0); }
    Env e; auto st = WithSamples(e, {100});
    // design §1.1 example: RTT 100, N=2, I=100 -> 233.3 ms, v=3 -> 0.6999
    CHECK(Near(st.CompensationTiles(AttackKind::Skill, 3.0, 2, 100), 3.0 * 233.3 / 1000));
    CHECK(Near(st.CompensationTiles(AttackKind::BasicAttack, 3.0, 2, 100), 0.5));
    CHECK(Near(st.CompensationTiles(AttackKind::BasicAttack, 1.0, 1, 0), 0.1));
    CHECK(st.CompensationTiles(AttackKind::MonsterToPlayer, 3.0, 4, 100) == 0.0);
    CHECK(st.CompensationTiles(AttackKind::Pickup, 3.0, 4, 100) == 0.0);
    CHECK(st.CompensationTiles(AttackKind::Skill, 0.0, 4, 100) == 0.0);
    CHECK(st.CompensationTiles(AttackKind::Skill, -1.0, 4, 100) == 0.0);
    CHECK(st.CompensationTiles(AttackKind::Skill, NAN, 4, 100) == 0.0);
    // RTT above 300 is clamped: 4000 ms rtt, v=0.1, N=1, I=0 -> 0.1*300/1000 = 0.03
    Env e2; auto hi = WithSamples(e2, {4000});
    CHECK(Near(hi.RttCompMs(), 4000));
    CHECK(Near(hi.CompensationTiles(AttackKind::Skill, 0.1, 1, 0), 0.03));
    CHECK(Near(hi.CompensationTiles(AttackKind::Skill, 1e9, 4, 100), 0.75));
    CHECK(Near(hi.CompensationTiles(AttackKind::BasicAttack, 1e9, 4, 100), 0.5));
}

static void TestPongDelayCounterexample() {
    // Codex L1-a: first sample 30 ms, then every pong delayed to 300 ms x10.
    Env e; auto st = WithSamples(e, {30, 300, 300, 300, 300, 300, 300, 300, 300, 300, 300});
    const double expect = 300.0 - 270.0 * std::pow(7.0 / 8.0, 10);
    CHECK(Near(st.EwmaMs(), expect, 1e-9));
    CHECK(Near(st.EwmaMs(), 228.97, 0.01));
    CHECK(Near(st.WindowMinMs(), 300.0));
    CHECK(Near(st.RttCompMs(), expect, 1e-9));
    // keep delaying far beyond the cap for a long time: gain stays bounded
    for (int i = 0; i < 200; ++i) {
        Ping p; CHECK(st.TryIssuePing(p)); e.now += 4900; CHECK(st.OnPong(7, 1, P(p)) == PongResult::Accepted); e.now += 2000;
        for (double v : {0.5, 3.0, 50.0}) for (std::uint32_t n = 1; n <= 4; ++n) {
            CHECK(st.CompensationTiles(AttackKind::Skill, v, n, 100) <= 0.75 + 1e-12);
            CHECK(st.CompensationTiles(AttackKind::BasicAttack, v, n, 100) <= 0.5 + 1e-12);
        }
        // with tiny v the RTT term itself is clamped to 300
        CHECK(st.CompensationTiles(AttackKind::Skill, 0.1, 1, 0) <= 0.1 * 0.3 + 1e-12);
    }
}

static void TestFuzz() {
    std::mt19937_64 r(0xC0FFEEull);
    for (int run = 0; run < 200; ++run) {
        Env e; e.rngFallback = r(); std::uint32_t gen = 1;
        Config c; c.firstSeq = static_cast<std::uint32_t>(r()); auto st = e.Make(7, gen, c);
        Ping last{}; bool have = false;
        for (int step = 0; step < 500; ++step) {
            e.now += r() % 3000;
            switch (r() % 7) {
            case 0: case 1: { Ping p; if (st.TryIssuePing(p)) { CHECK(p.nonce != 0); last = p; have = true; } break; }
            case 2: if (have) { auto res = st.OnPong(7, gen, P(last));
                    CHECK(res == PongResult::Accepted || res == PongResult::NoPending || res == PongResult::Expired); } break;
            case 3: { Pong f{r() | 1, static_cast<std::uint32_t>(r())}; auto before = st.RttCompMs();
                      auto res = st.OnPong(r() % 2 ? 7 : 8, r() % 2 ? gen : gen + 1, f);
                      if (res != PongResult::Accepted) { CHECK(st.RttCompMs() == before); }
                      break; }
            case 4: if (have) { auto before = st.HasSample() ? st.RttCompMs() : -1;
                    CHECK(st.OnPong(7, gen + 1, P(last)) == PongResult::WrongGeneration);
                    CHECK((st.HasSample() ? st.RttCompMs() : -1) == before); } break;
            case 5: if (r() % 10 == 0) { st.ResetGeneration(++gen); CHECK(!st.HasSample()); } break;
            default: break;
            }
            CHECK(st.RttCompMs() >= 0 && st.RttCompMs() < 5000);
            const double v = static_cast<double>(r() % 1000) / 10.0;
            const auto n = static_cast<std::uint32_t>(r() % 6);
            CHECK(st.CompensationTiles(AttackKind::Skill, v, n, 100) <= 0.75);
            CHECK(st.CompensationTiles(AttackKind::BasicAttack, v, n, 100) <= 0.5);
            CHECK(st.CompensationTiles(AttackKind::MonsterToPlayer, v, n, 100) == 0.0);
            CHECK(st.CompensationTiles(AttackKind::Pickup, v, n, 100) == 0.0);
        }
    }
}

int main() {
    TestMatching(); TestMismatch(); TestExpiry(); TestWrap(); TestZeroNonce();
    TestGenerationReset(); TestCapMath(); TestPongDelayCounterexample(); TestFuzz();
    std::printf("rtt_probe_state_tests: %d checks, %d failures\n", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}
