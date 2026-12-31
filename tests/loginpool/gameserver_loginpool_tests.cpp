// Lane loginpool (R-66): GameServer login storm with the real PersistenceService hash pool (owner: Claude).
// Usage: gameserver_loginpool_tests <scratch dir>. Fake in-process transport copied from gameserver_release_hello_tests,
// plus SetAuthWait accounting: every Login/Register must open an auth wait when posted and close it on its reply, so
// the Asio transport pauses the login deadline exactly while the server's own KDF queue holds the session.
#define MMO_GAMESERVER_TEST_SEAM 1
#define MMO_GAMESERVER_FAKE_NETWORK 1
#ifndef MMO_USE_ASIO
#define MMO_USE_ASIO 1
#endif
#ifndef MMO_HAS_GATEWAY_INGRESS
#define MMO_HAS_GATEWAY_INGRESS 1
#endif


#include <Protocol.h>
#include "../../Server/Network/GatewayIngress.h"
#include "../../Server/Platform/Platform.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// ---------------------------------------------------------------- fake transport ----------------------------------

struct NetEvent {
    enum class Kind { Packet, Disconnect, GatewayPublish, GatewayClear } kind = Kind::Packet;
    uint32_t session = 0;
    PacketType type{};
    std::vector<char> payload;
};

struct NetLog {
    std::mutex mu;
    std::vector<NetEvent> events;
    void Add(NetEvent e) { std::lock_guard<std::mutex> lk(mu); events.push_back(std::move(e)); }
    size_t Mark() { std::lock_guard<std::mutex> lk(mu); return events.size(); }
    std::vector<NetEvent> Since(size_t mark)
    {
        std::lock_guard<std::mutex> lk(mu);
        return std::vector<NetEvent>(events.begin() + (std::ptrdiff_t)mark, events.end());
    }
};
static NetLog g_net;
static int g_waitingNow = 0, g_waitingMax = 0;

class NetworkSession
{
public:
    explicit NetworkSession(uint32_t id) : sessionId(id) {}
    const uint32_t sessionId;
    std::atomic<bool> isConnected{true};
    std::atomic<bool> closeRequested{false};
    std::atomic<uint64_t> lastHeartbeat{0};
    bool authenticated = false;

    bool IsLive() const { return isConnected && !closeRequested.load(); }
    void MarkAuthenticated() { authenticated = true; }
    // Lane loginpool: auth-wait accounting (game thread only in this fake).
    bool waiting = false;
    int waitBegins = 0, waitEnds = 0;
    void SetAuthWait(bool w)
    {
        if (w && !waiting) { ++waitBegins; ++g_waitingNow; if (g_waitingNow > g_waitingMax) g_waitingMax = g_waitingNow; }
        if (!w && waiting) { ++waitEnds; --g_waitingNow; }
        waiting = w;
    }
    // Parses the byte stream into frames (a world-sync flush concatenates several) and records each one.
    void QueueSend(const void* data, size_t size)
    {
        if (!IsLive() || size == 0) return;
        const char* p = (const char*)data;
        size_t at = 0;
        while (at + sizeof(PacketHeader) <= size) {
            PacketHeader h;
            std::memcpy(&h, p + at, sizeof(h));
            NetEvent e;
            e.session = sessionId;
            e.type = h.type;
            e.payload.assign(p + at + sizeof(h), p + at + sizeof(h) + h.size);
            g_net.Add(std::move(e));
            at += sizeof(h) + h.size;
        }
    }
    void Disconnect()
    {
        if (closeRequested.exchange(true)) return;
        NetEvent e;
        e.kind = NetEvent::Kind::Disconnect;
        e.session = sessionId;
        g_net.Add(std::move(e));
    }
};

class NetworkManager
{
public:
    static NetworkManager& GetInstance() { static NetworkManager m; return m; }
    bool Initialize(uint16_t) { return true; }
    bool ConfigureGatewayIngress(const mmo::net::GatewayIngressConfig&) { return true; }
    void PublishGatewayAuthority(const mmo::net::GatewayAuthoritySnapshot& s)
    {
        NetEvent e;
        e.kind = NetEvent::Kind::GatewayPublish;
        e.session = s.ready ? 1u : 0u;
        g_net.Add(std::move(e));
    }
    void ClearGatewayAuthority()
    {
        NetEvent e;
        e.kind = NetEvent::Kind::GatewayClear;
        g_net.Add(std::move(e));
    }
    // Dispatches queued connects / inputs / disconnects in order, then reports sessions the server closed.
    void Update()
    {
        std::vector<Input> work;
        work.swap(inputs_);
        for (auto& in : work) {
            auto it = sessions_.find(in.session);
            if (it == sessions_.end()) continue;
            auto s = it->second;
            if (in.kind == Input::Kind::Connect) { if (onConnect) onConnect(s); continue; }
            if (in.kind == Input::Kind::Disconnect) {
                s->isConnected = false;
                sessions_.erase(it);
                if (onDisconnect) onDisconnect(s);
                continue;
            }
            if (!s->IsLive()) continue;
            if (onReceive) onReceive(s, in.type, in.payload.data(), in.payload.size());
        }
        for (auto it = sessions_.begin(); it != sessions_.end();) {
            if (it->second->closeRequested.load()) {
                auto s = it->second;
                s->isConnected = false;
                it = sessions_.erase(it);
                if (onDisconnect) onDisconnect(s);
            } else ++it;
        }
    }
    void WaitForEvents(uint32_t) {}
    void Shutdown() { sessions_.clear(); }
    void Broadcast(const void* data, size_t size, uint32_t excludeId = 0)
    {
        for (auto& kv : sessions_)
            if (kv.first != excludeId && kv.second->IsLive()) kv.second->QueueSend(data, size);
    }
    void SendTo(uint32_t id, const void* data, size_t size) { if (auto s = GetSession(id)) s->QueueSend(data, size); }
    std::shared_ptr<NetworkSession> GetSession(uint32_t id)
    {
        auto it = sessions_.find(id);
        return it == sessions_.end() ? nullptr : it->second;
    }

    // ---- test driver ----
    uint32_t Connect()
    {
        const uint32_t id = nextId_++;
        auto s = std::make_shared<NetworkSession>(id);
        s->lastHeartbeat = mmo::platform::NowMs();
        sessions_[id] = s;
        inputs_.push_back({ Input::Kind::Connect, id, {}, {} });
        return id;
    }
    template <typename T>
    void Inject(uint32_t id, PacketType type, const T& payload)
    {
        Input in{ Input::Kind::Packet, id, type, {} };
        in.payload.assign((const char*)&payload, (const char*)&payload + sizeof(T));
        inputs_.push_back(std::move(in));
    }
    void InjectRaw(uint32_t id, PacketType type, const std::vector<char>& bytes)
    {
        inputs_.push_back({ Input::Kind::Packet, id, type, bytes });
    }
    void InjectDisconnect(uint32_t id) { inputs_.push_back({ Input::Kind::Disconnect, id, {}, {} }); }

    std::function<void(std::shared_ptr<NetworkSession>)> onConnect;
    std::function<void(std::shared_ptr<NetworkSession>, PacketType, const char*, size_t)> onReceive;
    std::function<void(std::shared_ptr<NetworkSession>)> onDisconnect;

private:
    struct Input {
        enum class Kind { Connect, Packet, Disconnect } kind;
        uint32_t session;
        PacketType type;
        std::vector<char> payload;
    };
    std::map<uint32_t, std::shared_ptr<NetworkSession>> sessions_;
    std::vector<Input> inputs_;
    uint32_t nextId_ = 1;
};

#include "GameServer.h"

#include <deque>
#include <filesystem>
#include <set>

using namespace mmo;


#include "GameServer.h"

#include <ClientReleaseRules.h>
#include <filesystem>

using namespace mmo;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); std::fflush(stdout); } } while (0)

static constexpr uint32_t kDeadlineMs = 60000;

struct GameServerTestPeer {
    static GameServer& gs() { return GameServer::GetInstance(); }
    static NetworkManager& net() { return NetworkManager::GetInstance(); }
    static GameServer::Options Opts(const std::string& db)
    {
        GameServer::Options o;  // production capability pinning (allowUnpinnedCapsForTest stays false)
        o.dbPath = db;
        o.kdfIterations = 60000;  // real KDF work per login, so the queue matters
        o.monsters = 0;
        o.seed = 7;
        o.nodeId = 1;
        o.bootId = 0x4e11;
        o.minDeadMs = 0;
        o.helloDeadlineMs = kDeadlineMs;
        return o;
    }
    static bool Start(const std::string& db) { return gs().Initialize(Opts(db)); }
    static persist::PersistenceService& Svc() { return *gs().persistence; }
    static void Pump() { gs().PumpIngress(); }
    static void Settle(int rounds = 4)
    {
        for (int i = 0; i < rounds; i++) { Pump(); gs().persistence->Flush(); }
        Pump();
    }
    static void Shutdown() { gs().ShutdownGracefully(); }
    static bool LootV3() { return gs().partyLootV3Enabled; }
    static bool Pinned() { return gs().capsPinned; }
    static uint32_t RequiredBuild() { return gs().requiredClientBuild; }
    static size_t HelloEntries() { return gs().helloStates.size(); }
    static bool Accepted(uint32_t sid)
    {
        auto it = gs().helloStates.find(sid);
        return it != gs().helloStates.end() && it->second.phase == GameServer::HelloPhase::Accepted;
    }
    static size_t OnlineAccounts() { return gs().onlineAccounts.size(); }
    static void OnConnect(std::shared_ptr<NetworkSession> s) { gs().OnConnect(std::move(s)); }
    static void OnDisconnect(std::shared_ptr<NetworkSession> s) { gs().OnDisconnect(std::move(s)); }
    static void OnReceive(std::shared_ptr<NetworkSession> s, PacketType t, const char* p, size_t n) { gs().OnReceive(std::move(s), t, p, n); }
    static void SetClock(uint64_t ms) { gs().testHelloNowMs = ms; }  // 0 = real clock
    static uint64_t DeadlineOf(uint32_t sid) { auto it = gs().helloStates.find(sid); return it == gs().helloStates.end() ? 0 : it->second.deadlineMs; }
};
using P = GameServerTestPeer;

static std::vector<char> HelloRaw(uint32_t magic, uint32_t release, uint32_t build)
{
    std::vector<char> b(12);
    const uint32_t v[3] = { magic, release, build };
    for (int i = 0; i < 3; i++)
        for (int k = 0; k < 4; k++) b[(size_t)(i * 4 + k)] = (char)((v[i] >> (8 * k)) & 255u);
    return b;
}
static std::vector<char> GoodHello() { return HelloRaw(ClientReleaseRules::kHelloMagic, ClientReleaseRules::kReleaseProtocolVersion, ClientReleaseRules::kClientBuildId); }

static std::vector<NetEvent> To(const std::vector<NetEvent>& ev, uint32_t sid)
{
    std::vector<NetEvent> out;
    for (const auto& e : ev) if (e.session == sid) out.push_back(e);
    return out;
}
static std::vector<NetEvent> Of(const std::vector<NetEvent>& ev, uint32_t sid, PacketType t)
{
    std::vector<NetEvent> out;
    for (const auto& e : ev) if (e.kind == NetEvent::Kind::Packet && e.session == sid && e.type == t) out.push_back(e);
    return out;
}
static bool Closed(const std::vector<NetEvent>& ev, uint32_t sid)
{
    for (const auto& e : ev) if (e.kind == NetEvent::Kind::Disconnect && e.session == sid) return true;
    return false;
}
template <typename T> static T As(const NetEvent& e) { T v{}; std::memcpy(&v, e.payload.data(), std::min(sizeof(T), e.payload.size())); return v; }
static bool HelloResultIs(const std::vector<NetEvent>& ev, uint32_t sid, ClientHelloResultCode code)
{
    const auto r = Of(ev, sid, PacketType::S2C_HelloResult);
    if (r.size() != 1 || r[0].payload.size() != 9) return false;
    S2C_HelloResult out{};
    if (!ClientReleaseRules::DecodeResult(r[0].payload.data(), r[0].payload.size(), out)) return false;
    return out.result == uint8_t(code) && out.serverReleaseProtocolVersion == ClientReleaseRules::kReleaseProtocolVersion &&
           out.requiredClientBuild == P::RequiredBuild();
}
static uint32_t ErrorCode(const std::vector<NetEvent>& ev, uint32_t sid)
{
    const auto r = Of(ev, sid, PacketType::S2C_Error);
    return r.size() == 1 ? As<S2C_Error>(r[0]).errorCode : 0;
}
// Connect (OnConnect runs on the first Pump) and send raw bytes as C2S_ClientHello; returns everything sent.
static std::vector<NetEvent> ConnectAndHello(uint32_t& sid, const std::vector<char>& hello)
{
    const size_t m = g_net.Mark();
    sid = P::net().Connect();
    P::net().InjectRaw(sid, PacketType::C2S_ClientHello, hello);
    P::Pump();
    P::Pump();  // the fake transport reports the close one Update later
    return g_net.Since(m);
}
template <typename T> static std::vector<NetEvent> Send(uint32_t sid, PacketType type, const T& body, int pumps = 2)
{
    const size_t m = g_net.Mark();
    P::net().Inject(sid, type, body);
    for (int i = 0; i < pumps; i++) P::Pump();
    return g_net.Since(m);
}
static C2S_Register Reg(const char* user)
{
    C2S_Register r{};
    mmo::platform::CopyStr(r.username, user);
    mmo::platform::CopyStr(r.password, "password1");
    return r;
}
static C2S_Login Login(const char* user)
{
    C2S_Login l{};
    mmo::platform::CopyStr(l.username, user);
    mmo::platform::CopyStr(l.password, "password1");
    return l;
}
// Accepted connection with a created character.
static uint32_t Join(const char* user, const char* charName)
{
    uint32_t sid = 0;
    const auto ev = ConnectAndHello(sid, GoodHello());
    CHECK(HelloResultIs(ev, sid, ClientHelloResultCode::Ok));
    P::net().Inject(sid, PacketType::C2S_Register, Reg(user));
    P::Settle();
    P::net().Inject(sid, PacketType::C2S_Login, Login(user));
    P::Settle();
    C2S_CreateCharacter cc{};
    mmo::platform::CopyStr(cc.name, charName);
    cc.characterClass = (uint8_t)CharacterClass::Warrior;
    P::net().Inject(sid, PacketType::C2S_CreateCharacter, cc);
    P::Settle();
    return sid;
}

static C2S_Login LoginPw(const char* user, const char* pw)
{
    C2S_Login l{};
    mmo::platform::CopyStr(l.username, user);
    mmo::platform::CopyStr(l.password, pw);
    return l;
}
static bool LoginOk(const std::vector<NetEvent>& ev, uint32_t sid, int* count = nullptr)
{
    const auto r = Of(ev, sid, PacketType::S2C_LoginResult);
    if (count) *count = (int)r.size();
    return r.size() == 1 && As<S2C_LoginResult>(r[0]).success == 1;
}

static void Run()
{
    constexpr int kN = 48;
    std::vector<uint32_t> sids(kN);
    for (int i = 0; i < kN; i++) {
        const auto ev = ConnectAndHello(sids[(size_t)i], GoodHello());
        CHECK(HelloResultIs(ev, sids[(size_t)i], ClientHelloResultCode::Ok));
    }
    CHECK(P::Svc().HashThreads() >= 1);
    // ---- kN concurrent registrations, then kN concurrent logins (all posted in one Pump) ----
    {
        const size_t m = g_net.Mark();
        for (int i = 0; i < kN; i++) {
            char u[32];
            std::snprintf(u, sizeof(u), "lp%03d", i);
            P::net().Inject(sids[(size_t)i], PacketType::C2S_Register, Reg(u));
        }
        P::Pump();
        CHECK(g_waitingNow == kN);  // every registration waits for the server's KDF with its deadline paused
        P::Settle(6);
        const auto ev = g_net.Since(m);
        int ok = 0;
        for (int i = 0; i < kN; i++) {
            const auto r = Of(ev, sids[(size_t)i], PacketType::S2C_RegisterResult);
            if (r.size() == 1 && As<S2C_LoginResult>(r[0]).success == 1) ++ok;
        }
        CHECK(ok == kN);
        CHECK(g_waitingNow == 0);
    }
    const uint64_t jobsBefore = P::Svc().HashJobsRun();
    {
        const size_t m = g_net.Mark();
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < kN; i++) {
            char u[32];
            std::snprintf(u, sizeof(u), "lp%03d", i);
            P::net().Inject(sids[(size_t)i], PacketType::C2S_Login, Login(u));
        }
        P::Pump();
        CHECK(g_waitingNow == kN);
        CHECK(g_waitingMax >= kN);
        P::Settle(6);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        const auto ev = g_net.Since(m);
        int ok = 0, closed = 0;
        for (int i = 0; i < kN; i++) {
            if (LoginOk(ev, sids[(size_t)i])) ++ok;
            if (Closed(ev, sids[(size_t)i])) ++closed;
        }
        std::printf("loginpool: %d/%d logins ok, %d closed, %.0f ms, %zu hash threads\n", ok, kN, closed, ms,
                    P::Svc().HashThreads());
        CHECK(ok == kN);
        CHECK(closed == 0);
        CHECK(P::OnlineAccounts() == (size_t)kN);
        CHECK(g_waitingNow == 0);  // every wait closed by its reply
        CHECK(P::Svc().HashJobsRun() - jobsBefore == (uint64_t)kN);
        CHECK(P::Svc().HashFallbacks() == 0);
    }
    for (int i = 0; i < kN; i++) {
        auto s = P::net().GetSession(sids[(size_t)i]);
        CHECK(s && s->waitBegins == 2 && s->waitEnds == 2 && s->authenticated);
    }
    // ---- security properties unchanged on the pool path ----
    {
        uint32_t a = 0, b = 0, c = 0, d = 0;
        ConnectAndHello(a, GoodHello());
        ConnectAndHello(b, GoodHello());
        ConnectAndHello(c, GoodHello());
        ConnectAndHello(d, GoodHello());
        const size_t m = g_net.Mark();
        P::net().Inject(a, PacketType::C2S_Login, LoginPw("lp000", "wrongpass"));   // wrong password (lp000 online too)
        P::net().Inject(b, PacketType::C2S_Login, LoginPw("nosuchuser", "password1"));  // unknown user
        P::net().Inject(c, PacketType::C2S_Login, LoginPw("bad name!", "password1"));   // invalid username
        P::net().Inject(d, PacketType::C2S_Register, Reg("lp001"));                     // duplicate username
        P::Pump();
        P::Settle(6);
        const auto ev = g_net.Since(m);
        for (uint32_t s : { a, b, c }) {
            const auto r = Of(ev, s, PacketType::S2C_LoginResult);
            CHECK(r.size() == 1 && As<S2C_LoginResult>(r[0]).success == 0 &&
                  std::string(As<S2C_LoginResult>(r[0]).message) == "Invalid credentials");
            auto sp = P::net().GetSession(s);
            CHECK(sp && !sp->authenticated && !sp->waiting);
        }
        const auto r = Of(ev, d, PacketType::S2C_RegisterResult);
        CHECK(r.size() == 1 && As<S2C_LoginResult>(r[0]).success == 0 &&
              std::string(As<S2C_LoginResult>(r[0]).message) == "Username already taken");
        // A second Login of a logged-in session is refused before any KDF (no new wait).
        auto s0 = P::net().GetSession(sids[0]);
        const int before = s0->waitBegins;
        const size_t m2 = g_net.Mark();
        P::net().Inject(sids[0], PacketType::C2S_Login, Login("lp000"));
        P::Pump();
        CHECK(s0->waitBegins == before);
        CHECK(!LoginOk(g_net.Since(m2), sids[0]));
    }
    CHECK(g_waitingNow == 0);
    // ---- a session that closes while its KDF is queued: the reply is dropped, the wait is still closed ----
    {
        uint32_t e = 0;
        ConnectAndHello(e, GoodHello());
        auto se = P::net().GetSession(e);
        P::net().Inject(e, PacketType::C2S_Login, Login("lp047"));  // lp047 online: rejected after the KDF anyway
        P::Pump();
        CHECK(se->waiting);
        P::net().InjectDisconnect(e);
        P::Settle(6);
        CHECK(!se->waiting && se->waitEnds == 1);
    }
}

int main(int argc, char** argv)
{
    if (argc < 2) { std::printf("usage: gameserver_loginpool_tests <scratch dir>\n"); return 2; }
    const std::string db = std::string(argv[1]) + "/gameserver_loginpool.db";
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    if (!P::Start(db)) { std::printf("FAIL: Initialize failed\n"); return 1; }
    Run();
    P::Shutdown();
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    std::printf("gameserver_loginpool_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
