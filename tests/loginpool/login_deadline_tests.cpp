// Lane loginpool (R-66): the login deadline pauses while the server's own KDF queue holds a session (SetAuthWait),
// and a hard cap still closes any unauthenticated session (slowloris). Pure LoginDeadline::Check plus the real Asio
// transport timer on loopback sockets. Built twice: the LOGINPOOL_MUTANT_TIMER_COUNTS_QUEUE variant must FAIL.
#include <asio.hpp>
#include "AsioNetworkManager.h"
#include "LoginDeadline.h"

#include <chrono>
#include <cstdio>
#include <map>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); std::fflush(stdout); } } while (0)

using Clock = std::chrono::steady_clock;
using Session = std::shared_ptr<AsioNetworkSession>;
using Tcp = asio::ip::tcp;

static void TestPure()
{
    using LoginDeadline::Check;
    using V = LoginDeadline::Verdict;
    // No wait: the old 30 s rule exactly.
    CHECK(Check(1000 + 29999, 1000, 0, 0, 30000, 120000) == V::Live);
    CHECK(Check(1000 + 30000, 1000, 0, 0, 30000, 120000) == V::Expired);
    // Open wait of 25 s started at +10 s: at +40 s only 15 s count.
    CHECK(Check(1000 + 40000, 1000, 0, 1000 + 10000, 30000, 120000) == V::Live);
    // Closed waits total 20 s: expires at +50 s, not before.
    CHECK(Check(1000 + 49999, 1000, 20000, 0, 30000, 120000) == V::Live);
    CHECK(Check(1000 + 50000, 1000, 20000, 0, 30000, 120000) == V::Expired);
    // Hard cap wins over any wait.
    CHECK(Check(1000 + 119999, 1000, 0, 1000 + 1, 30000, 120000) == V::Live);
    CHECK(Check(1000 + 120000, 1000, 0, 1000 + 1, 30000, 120000) == V::HardCap);
    CHECK(Check(1000 + 120000, 1000, 500000, 0, 30000, 120000) == V::HardCap);
    // Clock before accept: live (no underflow).
    CHECK(Check(500, 1000, 0, 0, 30000, 120000) == V::Live);
}

struct Client {
    asio::io_context io;
    Tcp::socket socket;
    explicit Client(uint16_t port) : socket(io) { socket.connect(Tcp::endpoint(asio::ip::address_v4::loopback(), port)); }
};

static void TestTransport()
{
    {
        AsioNetworkManager::Config bad;
        bad.loginTimeoutMs = 200;
        bad.loginHardCapMs = 100;  // cap below the deadline: refused
        AsioNetworkManager m(bad);
        CHECK(!m.Initialize(0));
        m.Shutdown();
    }
    AsioNetworkManager::Config config;
    config.loginTimeoutMs = 300;
    config.loginHardCapMs = 1800;
    config.idleTimeoutMs = 60000;
    config.timerIntervalMs = 2;
    AsioNetworkManager manager(config);
    CHECK(manager.Initialize(0));
    std::vector<Session> order;
    std::map<uint32_t, Clock::time_point> connectedAt, closedAt;
    manager.onConnect = [&](Session s) { order.push_back(s); connectedAt[s->sessionId] = Clock::now(); };
    manager.onReceive = [](Session, PacketType, const char*, size_t) {};
    manager.onDisconnect = [&](Session s) { closedAt[s->sessionId] = Clock::now(); };
    std::vector<std::unique_ptr<Client>> clients;
    // 0 idle (never logs in) / 1 queued then authenticated / 2 queued then rejected / 3 queued forever (slowloris)
    for (int i = 0; i < 4; i++) {
        clients.push_back(std::make_unique<Client>(manager.BoundPort()));
        const auto until = Clock::now() + std::chrono::seconds(3);
        while (order.size() < size_t(i + 1) && Clock::now() < until) { manager.Update(); std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
        if (order.size() < size_t(i + 1)) throw std::runtime_error("connect timed out");
        if (i > 0) order.back()->SetAuthWait(true);  // Login posted: waiting for the server's KDF queue
    }
    const auto t0 = Clock::now();
    auto ms = [&](Clock::time_point t) { return (long long)std::chrono::duration_cast<std::chrono::milliseconds>(t - t0).count(); };
    bool released1 = false, released2 = false, live2Before = false, live3Before = false;
    while (Clock::now() - t0 < std::chrono::milliseconds(2600)) {
        manager.Update();
        const long long now = ms(Clock::now());
        if (!released1 && now >= 900) { order[1]->SetAuthWait(false); order[1]->MarkAuthenticated(); released1 = true; }
        if (!released2 && now >= 600) { order[2]->SetAuthWait(false); released2 = true; }  // rejected: clock resumes
        if (now < 750) live2Before = order[2]->IsLive();   // last sample before 750 ms (deadline 300 + 600 ms)
        if (now < 1500) live3Before = order[3]->IsLive();  // last sample before 1500 ms (hard cap 1800 ms)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    auto closeMs = [&](int i) -> long long {
        auto it = closedAt.find(order[(size_t)i]->sessionId);
        if (it == closedAt.end()) return -1;  // measured from that session's own accept
        return (long long)std::chrono::duration_cast<std::chrono::milliseconds>(it->second - connectedAt[order[(size_t)i]->sessionId]).count();
    };
    std::printf("close ms: idle=%lld queued-auth=%lld queued-rejected=%lld slowloris=%lld\n", closeMs(0), closeMs(1),
                closeMs(2), closeMs(3));
    // Idle unauthenticated: closed at the plain 300 ms deadline.
    CHECK(closeMs(0) >= 250 && closeMs(0) <= 900);
    // Queued 900 ms (3x the deadline) then authenticated: never closed (the server's queue does not count).
    CHECK(closeMs(1) == -1 && order[1]->IsLive());
    // Queued 600 ms then rejected: the deadline resumes, 300 + 600 ms after accept.
    CHECK(live2Before);
    CHECK(closeMs(2) >= 850 && closeMs(2) <= 1500);
    // Queued forever: the hard cap closes it at 1800 ms.
    CHECK(live3Before);
    CHECK(closeMs(3) >= 1750 && closeMs(3) <= 2550);
    manager.Shutdown();
}

int main()
{
    try {
        TestPure();
        TestTransport();
    } catch (const std::exception& e) {
        std::printf("FAIL exception: %s\n", e.what());
        ++g_fail;
    }
    std::printf("login_deadline_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
