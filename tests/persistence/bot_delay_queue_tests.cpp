// Tests for tests/persistence/BotDelayQueue.h (bot-side latency injection, design X1). Exit code 0 = pass.
#include "BotDelayQueue.h"

#include <cstdio>
#include <string>
#include <vector>

using mmo::bench::DelayProfile;
using mmo::bench::DelayQueue;

namespace {
int g_checks = 0, g_failures = 0;
#define CHECK(c)                                                          \
    do {                                                                  \
        ++g_checks;                                                       \
        if (!(c)) {                                                       \
            ++g_failures;                                                 \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);      \
        }                                                                 \
    } while (0)

DelayProfile P(std::int64_t d, std::int64_t j, std::size_t cap = 4096) {
    DelayProfile p;
    p.delayUs = d;
    p.jitterUs = j;
    p.maxItems = cap;
    return p;
}

void TestOrderingPreserved() {
    // Large jitter relative to the send spacing: release times must still be non-decreasing and FIFO.
    DelayQueue<int> q(P(50000, 40000), 7);
    std::vector<int> got;
    std::vector<std::int64_t> at;
    auto sink = [&](int v) { got.push_back(v); };
    std::int64_t prev = 0;
    bool mono = true;
    for (int i = 0; i < 1000; ++i) {
        const std::int64_t now = i * 1000;  // 1 ms apart
        q.Push(now, i, sink);
        if (q.FrontAt() < prev) mono = false;
        q.PopDue(now, sink);
        prev = q.FrontAt() == INT64_MAX ? prev : q.FrontAt();
    }
    q.PopDue(INT64_MAX, sink);
    CHECK(mono);
    CHECK(got.size() == 1000);
    bool inOrder = true;
    for (int i = 0; i < static_cast<int>(got.size()); ++i) inOrder = inOrder && got[static_cast<std::size_t>(i)] == i;
    CHECK(inOrder);
    // Fixed delay without jitter: nothing is released before now + delay, everything at exactly now + delay.
    DelayQueue<int> f(P(50000, 0), 1);
    std::vector<int> g2;
    auto s2 = [&](int v) { g2.push_back(v); };
    f.Push(0, 1, s2);
    f.Push(10, 2, s2);
    CHECK(f.PopDue(49999, s2) == 0);
    CHECK(f.PopDue(50000, s2) == 1);
    CHECK(f.PopDue(50010, s2) == 1);
    CHECK((g2 == std::vector<int>{1, 2}));
    // Release never precedes now even with jitter > delay.
    DelayQueue<int> n(P(1000, 50000), 3);
    bool neverEarly = true;
    for (int i = 0; i < 500; ++i) neverEarly = neverEarly && n.NextRelease(i * 100000) >= i * 100000;
    CHECK(neverEarly);
}

std::vector<std::int64_t> Seq(std::uint64_t seed) {
    DelayQueue<int> q(P(150000, 20000), seed);
    std::vector<std::int64_t> v;
    for (int i = 0; i < 2000; ++i) v.push_back(q.NextRelease(static_cast<std::int64_t>(i) * 1000000) - i * 1000000);
    return v;
}

void TestJitterDeterministic() {
    const auto a = Seq(12345), b = Seq(12345), c = Seq(12346);
    CHECK(a == b);
    CHECK(a != c);
    CHECK(a[0] == 160421 && a[1] == 132042 && a[2] == 154114);  // golden (MSVC run 2026-12-28)
    // Golden: first values are fixed forever for seed 12345 (splitmix64, integer modulo; platform independent).
    std::int64_t mn = a[0], mx = a[0];
    long double sum = 0;
    for (auto x : a) {
        mn = x < mn ? x : mn;
        mx = x > mx ? x : mx;
        sum += x;
    }
    CHECK(mn >= 130000 && mx <= 170000);
    CHECK(mn < 132000 && mx > 168000);  // the whole +-20 ms range is used
    const double mean = static_cast<double>(sum / a.size());
    CHECK(mean > 149000 && mean < 151000);
    std::printf("jitter seed=12345 first=%lld,%lld,%lld mean=%.0f\n", static_cast<long long>(a[0]),
                static_cast<long long>(a[1]), static_cast<long long>(a[2]), mean);
}

void TestZeroDelayIdentity() {
    const DelayProfile z = P(0, 0);
    CHECK(!z.On());
    DelayQueue<std::string> q(z, 99);
    std::vector<std::string> got;
    auto sink = [&](std::string s) { got.push_back(std::move(s)); };
    std::vector<std::string> sent;
    for (int i = 0; i < 300; ++i) {
        const std::string s = "frame" + std::to_string(i);
        sent.push_back(s);
        q.Push(i * 7, s, sink);
        CHECK(q.PopDue(i * 7, sink) == 1);  // released at the same instant it was pushed
    }
    CHECK(got == sent);
    CHECK(q.Empty());
    CHECK(q.Forced() == 0);
}

void TestBoundedMemory() {
    DelayQueue<int> q(P(10000000, 0, 64), 5);  // 10 s delay, cap 64
    std::vector<int> got;
    auto sink = [&](int v) { got.push_back(v); };
    for (int i = 0; i < 10000; ++i) {
        q.Push(i, i, sink);
        if (q.Size() > 64) break;
    }
    CHECK(q.Size() == 64);
    CHECK(q.Peak() == 64);
    CHECK(q.Forced() == 10000 - 64);
    q.PopDue(INT64_MAX, sink);
    CHECK(got.size() == 10000);
    bool inOrder = true;
    for (int i = 0; i < 10000; ++i) inOrder = inOrder && got[static_cast<std::size_t>(i)] == i;
    CHECK(inOrder);  // forced releases keep FIFO order
    DelayQueue<int> one(P(1000, 0, 0), 5);  // cap 0 is treated as 1
    one.Push(0, 1, sink);
    one.Push(0, 2, sink);
    CHECK(one.Size() == 1);
}
}  // namespace

int main() {
    TestOrderingPreserved();
    TestJitterDeterministic();
    TestZeroDelayIdentity();
    TestBoundedMemory();
    std::printf("bot_delay_queue_tests: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
