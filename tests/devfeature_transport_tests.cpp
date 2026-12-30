// rtt-dispatch lane (2026-12-30): DevelopmentFeaturesV1 receive framing in BOTH server transports (owner: Claude).
// (1) Pure: mmo::net::InspectIngress(Disabled) == PacketValidation::InspectClientPacket for every opcode 0..2047 x
//     sizes; with DevelopmentFeaturesV1 the ONLY differences are C2S 55/5 B and 59/12 B (no ceiling raise).
// (2) Asio transport over real loopback sockets, profile on and off.
// (3) Legacy (Winsock) transport over real loopback sockets, profile on and off (Windows only).
// Built a second time with RTTDISP_MUTANT_FRAMER_ANY_SIZE: must FAIL (WILL_FAIL).
#ifdef _WIN32
#include "LegacyNetworkManager.h"  // first: it defines NOMINMAX / WIN32_LEAN_AND_MEAN unconditionally
#endif
#ifndef ASIO_STANDALONE
#define ASIO_STANDALONE
#endif
#include <asio.hpp>
#include "AsioNetworkManager.h"
#include "DevFeatureIngress.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using Clock = std::chrono::steady_clock;
using Tcp = asio::ip::tcp;
namespace DFP = DevelopmentFeatureProfile;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); std::fflush(stdout); } } while (0)

static std::vector<char> Frame(uint16_t type, uint32_t declaredSize, const std::vector<uint8_t>& body)
{
    PacketHeader h{ static_cast<PacketType>(type), declaredSize };
    std::vector<char> out(sizeof(h) + body.size());
    std::memcpy(out.data(), &h, sizeof(h));
    if (!body.empty()) std::memcpy(out.data() + sizeof(h), body.data(), body.size());
    return out;
}
static std::vector<char> Frame(uint16_t type, const std::vector<uint8_t>& body) { return Frame(type, (uint32_t)body.size(), body); }
static std::vector<char> Heartbeat() { return Frame((uint16_t)PacketType::C2S_Heartbeat, { 1 }); }
static std::vector<uint8_t> Caps(uint8_t version, uint32_t mask)
{
    return { version, uint8_t(mask), uint8_t(mask >> 8), uint8_t(mask >> 16), uint8_t(mask >> 24) };
}
static std::vector<uint8_t> Bytes(size_t n) { std::vector<uint8_t> v(n); for (size_t i = 0; i < n; ++i) v[i] = uint8_t(i + 1); return v; }

// ---------------------------------------------------------------- (1) pure table ----------------------------------
static void PureTable()
{
    const size_t sizes[] = { 0, 1, 4, 5, 6, 11, 12, 13, 24, 64 };
    size_t diffs = 0, cases = 0;
    for (uint32_t op = 0; op < 2048; ++op)
        for (size_t n : sizes) {
            std::vector<char> f = Frame((uint16_t)op, Bytes(n));
            PacketHeader a{}, b{}, c{};
            const auto legacy = PacketValidation::InspectClientPacket(f.data(), f.size(), a);
            const auto off = mmo::net::InspectIngress(f.data(), f.size(), b, DFP::Profile::Disabled);
            const auto on = mmo::net::InspectIngress(f.data(), f.size(), c, DFP::Profile::DevelopmentFeaturesV1);
            ++cases;
            if (off != legacy) { ++g_fail; std::printf("FAIL off differs op %u size %zu\n", op, n); }
            const bool extra = (op == 55 && n == 5) || (op == 59 && n == 12);
            if (extra) { CHECK(legacy == PacketValidation::FrameStatus::Invalid && on == PacketValidation::FrameStatus::Ready); ++diffs; }
            else if (on != legacy) { ++g_fail; std::printf("FAIL on differs op %u size %zu\n", op, n); }
        }
    CHECK(diffs == 2 && cases == 2048 * (sizeof(sizes) / sizeof(sizes[0])));
    // header-only: rejected before any attacker-selected body is awaited
    for (uint16_t op : { (uint16_t)55, (uint16_t)59 }) {
        std::vector<char> h = Frame(op, 5000, {});
        PacketHeader x{};
        CHECK(mmo::net::InspectIngress(h.data(), h.size(), x, DFP::Profile::DevelopmentFeaturesV1) == PacketValidation::FrameStatus::Invalid);
    }
    // exact sizes with a partial body wait (Incomplete), invalid cap semantics are NOT inspected (Ready)
    std::vector<char> part = Frame(55, Caps(1, 2));
    part.pop_back();
    PacketHeader x{};
    CHECK(mmo::net::InspectIngress(part.data(), part.size(), x, DFP::Profile::DevelopmentFeaturesV1) == PacketValidation::FrameStatus::Incomplete);
    for (auto body : { Caps(2, 2), Caps(1, 0x80), Caps(0, 0xffffffffu) }) {
        std::vector<char> f = Frame(55, body);
        CHECK(mmo::net::InspectIngress(f.data(), f.size(), x, DFP::Profile::DevelopmentFeaturesV1) == PacketValidation::FrameStatus::Ready);
    }
    std::printf("pure table: %zu cases, %zu extra admissions\n", cases, diffs);
}

// ---------------------------------------------------------------- transport scenarios ----------------------------
struct Received { uint16_t type; std::vector<char> body; };
struct Scenario {
    const char* name;
    std::vector<char> bytes;              // one client write (frames may be coalesced)
    std::vector<std::pair<uint16_t, size_t>> expect;  // delivered frames, in order
    bool close;                           // the transport must close the connection
    bool prefixOnly = false;              // close discards already-framed events (Asio): a prefix is acceptable
};

static std::vector<Scenario> Scenarios(bool on)
{
    auto cat = [](std::vector<std::vector<char>> parts) {
        std::vector<char> out;
        for (auto& p : parts) out.insert(out.end(), p.begin(), p.end());
        return out;
    };
    const uint16_t hb = (uint16_t)PacketType::C2S_Heartbeat;
    std::vector<Scenario> s;
    if (on) {
        s.push_back({ "55/5 valid + 59/12 + heartbeat coalesced", cat({ Frame(55, Caps(1, 2)), Frame(59, Bytes(12)), Heartbeat() }),
                      { { 55, 5 }, { 59, 12 }, { hb, 1 } }, false });
        s.push_back({ "55/5 bad version reaches the latch", cat({ Frame(55, Caps(2, 2)), Heartbeat() }), { { 55, 5 }, { hb, 1 } }, false });
        s.push_back({ "55/5 unknown bit reaches the latch", cat({ Frame(55, Caps(1, 0x80)), Heartbeat() }), { { 55, 5 }, { hb, 1 } }, false });
        s.push_back({ "55/4 rejected", Frame(55, Bytes(4)), {}, true });
        s.push_back({ "55/6 rejected", Frame(55, Bytes(6)), {}, true });
        s.push_back({ "59/11 rejected", Frame(59, Bytes(11)), {}, true });
        s.push_back({ "59/13 rejected", Frame(59, Bytes(13)), {}, true });
        s.push_back({ "55 header-only size 5000 rejected", Frame(55, 5000, {}), {}, true });
        s.push_back({ "C2S 1060/12 rejected", Frame(1060, Bytes(12)), {}, true });
        s.push_back({ "1053/12 rejected (no ceiling raise)", Frame(1053, Bytes(12)), {}, true });
        s.push_back({ "56/24 rejected (no dungeon admission)", Frame(56, Bytes(24)), {}, true });
        s.push_back({ "valid 55 then 59/11 in one write: close (55 at most delivered first)",
                      cat({ Frame(55, Caps(1, 2)), Frame(59, Bytes(11)) }), { { 55, 5 } }, true, true });
    } else {
        s.push_back({ "off: 55/5 rejected", Frame(55, Caps(1, 2)), {}, true });
        s.push_back({ "off: 59/12 rejected", Frame(59, Bytes(12)), {}, true });
        s.push_back({ "off: C2S 1060/12 rejected", Frame(1060, Bytes(12)), {}, true });
    }
    s.push_back({ "heartbeat unchanged", Heartbeat(), { { hb, 1 } }, false });
    return s;
}

class Client
{
public:
    explicit Client(uint16_t port) : socket(io)
    {
        socket.connect(Tcp::endpoint(asio::ip::address_v4::loopback(), port));
    }
    void Send(const std::vector<char>& data) { asio::write(socket, asio::buffer(data)); }
    asio::io_context io;
    Tcp::socket socket;
};

// Manager-agnostic driver: Update pumps the owner API. Bounded by a deadline.
template <typename Manager, typename SessionPtr>
static void RunScenarios(const char* transport, Manager& m, uint16_t port, bool on)
{
    for (const Scenario& sc : Scenarios(on)) {
        SessionPtr session;
        std::vector<Received> got;
        bool closed = false;
        m.onConnect = [&](SessionPtr s) { if (!session) session = s; };
        m.onReceive = [&](SessionPtr s, PacketType t, const char* b, size_t n) {
            if (s == session) got.push_back({ (uint16_t)t, std::vector<char>(b, b + n) });
        };
        m.onDisconnect = [&](SessionPtr s) { if (s == session) closed = true; };
        Client c(port);
        auto pump = [&](uint32_t ms, const std::function<bool()>& done) {
            const auto deadline = Clock::now() + std::chrono::milliseconds(ms);
            do {
                m.Update();
                if (done()) return true;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            } while (Clock::now() < deadline);
            return false;
        };
        const bool connected = pump(3000, [&] { return (bool)session; });
        CHECK(connected);
        if (!connected) continue;
        c.Send(sc.bytes);
        if (sc.close) pump(3000, [&] { return closed; });
        else pump(3000, [&] { return got.size() >= sc.expect.size(); });
        pump(50, [] { return false; });  // settle: nothing further may arrive
        bool ok = (sc.prefixOnly ? got.size() <= sc.expect.size() : got.size() == sc.expect.size()) && closed == sc.close;
        for (size_t i = 0; ok && i < got.size(); ++i)
            ok = got[i].type == sc.expect[i].first && got[i].body.size() == sc.expect[i].second;
        if (!ok) std::printf("  [%s %s] '%s': delivered %zu (want %zu), closed %d (want %d)\n", transport, on ? "on" : "off",
                             sc.name, got.size(), sc.expect.size(), (int)closed, (int)sc.close);
        CHECK(ok);
        if (!closed && session) session->Disconnect();
        pump(1000, [&] { return closed; });
        m.onConnect = nullptr;
        m.onReceive = nullptr;
        m.onDisconnect = nullptr;
    }
}

static void AsioTransport()
{
    for (bool on : { true, false }) {
        AsioNetworkManager m;
        CHECK(m.ConfigureDevelopmentFeatureProfile(on ? DFP::Profile::DevelopmentFeaturesV1 : DFP::Profile::Disabled));
        CHECK(m.Initialize(0, "127.0.0.1"));
        CHECK(!m.ConfigureDevelopmentFeatureProfile(DFP::Profile::Disabled));  // fixed while listening
        RunScenarios<AsioNetworkManager, std::shared_ptr<AsioNetworkSession>>("asio", m, m.BoundPort(), on);
        m.Shutdown();
    }
    std::printf("asio transport scenarios done\n");
}

#ifdef _WIN32
static void LegacyTransport()
{
    NetworkManager& m = NetworkManager::GetInstance();
    for (bool on : { true, false }) {
        CHECK(m.ConfigureDevelopmentFeatureProfile(on ? DFP::Profile::DevelopmentFeaturesV1 : DFP::Profile::Disabled));
        CHECK(m.Initialize(0, "127.0.0.1"));
        CHECK(m.BoundPort() != 0);
        CHECK(!m.ConfigureDevelopmentFeatureProfile(DFP::Profile::Disabled));
        RunScenarios<NetworkManager, std::shared_ptr<NetworkSession>>("legacy", m, m.BoundPort(), on);
        m.Shutdown();
    }
    std::printf("legacy transport scenarios done\n");
}
#endif

int main()
{
    try {
        PureTable();
        AsioTransport();
#ifdef _WIN32
        LegacyTransport();
#else
        std::printf("legacy transport: Winsock only, not built on this platform\n");
#endif
    } catch (const std::exception& e) {
        std::printf("FAIL exception: %s\n", e.what());
        return 1;
    }
    std::printf("devfeature_transport_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
