// Map-side reliable social delivery wired into GameServer (owner: Claude). Usage: map_social_core_tests <scratch dir> [scenario]
// Real GameServer + real SQLite stores, the in-process fake transport of gameserver_interleave_tests (copied: that
// file is a standalone executable) and a fake IMapSocialBridge recording every call. One process per scenario.
#define MMO_GAMESERVER_TEST_SEAM 1
#define MMO_GAMESERVER_FAKE_NETWORK 1
// Compile the Gateway-authority calls of GameServer against the fake transport (scenario 7).
#ifndef MMO_USE_ASIO
#define MMO_USE_ASIO 1
#endif
#ifndef MMO_HAS_GATEWAY_INGRESS
#define MMO_HAS_GATEWAY_INGRESS 1
#endif

#include <Protocol.h>
#include <ClientReleaseRules.h>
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
        // Release gate: every connection handshakes first (a valid C2S_ClientHello, exact release and build).
        ClientReleaseRules::HelloBytes hello{};
        ClientReleaseRules::EncodeHello(ClientReleaseRules::Hello(), hello);
        inputs_.push_back({ Input::Kind::Packet, id, PacketType::C2S_ClientHello, std::vector<char>(hello.begin(), hello.end()) });
        return id;
    }
    template <typename T>
    void Inject(uint32_t id, PacketType type, const T& payload)
    {
        Input in{ Input::Kind::Packet, id, type, {} };
        in.payload.assign((const char*)&payload, (const char*)&payload + sizeof(T));
        inputs_.push_back(std::move(in));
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
#include "RegistryStore.h"

#include <deque>
#include <filesystem>

using namespace mmo;
namespace sv = mmo::services;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); std::fflush(stdout); } } while (0)

// ---------------------------------------------------------------- fake bridge --------------------------------------

struct FakeBridge final : sv::IMapSocialBridge {
    struct Pub { sv::MapSocialTarget sender; sv::ChatScope scope; uint64_t target; std::string text; };
    std::vector<sv::MapSocialTarget> tracked;
    std::vector<std::pair<uint64_t, uint64_t>> forgotten;
    std::vector<Pub> published;
    std::vector<std::pair<sv::MapSocialTarget, sv::SocialAck>> acks;
    std::deque<sv::MapSocialCompletion> queue;
    int stops = 0, drains = 0;
    bool acceptTrack = true;
    bool TrackRecipient(const sv::MapSocialTarget& t) override { tracked.push_back(t); return acceptTrack; }
    void ForgetRecipient(uint64_t c, uint64_t token) override { forgotten.push_back({ c, token }); }
    bool Publish(const sv::MapSocialTarget& s, sv::ChatScope sc, uint64_t target, const std::string& text) override
    { published.push_back({ s, sc, target, text }); return true; }
    bool Acknowledge(const sv::MapSocialTarget& t, const sv::SocialAck& a) override { acks.push_back({ t, a }); return true; }
    std::vector<sv::MapSocialCompletion> Drain() override
    {
        drains++;
        std::vector<sv::MapSocialCompletion> out(queue.begin(), queue.end());
        queue.clear();
        return out;
    }
    void Stop() override { stops++; }
    const sv::MapSocialTarget* LastTrack(uint64_t c) const
    {
        for (auto it = tracked.rbegin(); it != tracked.rend(); ++it) if (it->character == c) return &*it;
        return nullptr;
    }
};
static std::shared_ptr<FakeBridge> g_bridge;
static const uint64_t kWorld = 77;

// ---------------------------------------------------------------- registered mode (scenarios 7-8) ----------------
// Real SQLite Registry behind a fake registrar (as gameserver_interleave_tests scenario 10). refuse -> the heartbeat
// worker latches failed; hang -> Heartbeat blocks until released, so the fail-after cutoff elapses (deadline path).
struct TestRegistrar : mmo::core::IMapRegistrar {
    std::string db;
    std::atomic<bool> refuse{false};
    std::mutex mu;
    std::condition_variable cv;
    bool hang = false;
    mmo::core::RegResult Register(uint64_t node, uint64_t boot, const mmo::core::RegistrarEndpoint&, uint32_t) override
    {
        mmo::core::RegResult r;
        auto conn = mmo::persist::Database::Open(db);
        if (!conn.ok()) { r.status = mmo::core::RegStatus::Refused; r.detail = "db"; return r; }
        mmo::store::RegistryStore R(*conn.value(), mmo::persist::kRawHandleForTest);
        using mmo::services::ControlRole;
        if (R.SetPolicy(node, ControlRole::Map, true) != mmo::store::WErr::Ok ||
            R.IssueAdmission(node, boot, 600 + node, ControlRole::Map, 0, 60000) != mmo::store::WErr::Ok) {
            r.status = mmo::core::RegStatus::Refused; r.detail = "admission"; return r;
        }
        mmo::services::RegisterNode m;
        m.role = ControlRole::Map;
        m.endpoint.family = 4;
        m.endpoint.port = 7600;
        m.endpoint.address = { 10, 0, 0, 1 };
        m.capacity = 100;
        auto res = R.Register(mmo::services::AuthenticatedPeer{ node, boot, ControlRole::Map }, mmo::services::RegistryRequestId{ node, 1 }, m);
        if (res.status != mmo::services::WireStatus::Ok || !res.registrationEpoch) { r.status = mmo::core::RegStatus::Refused; r.detail = "register"; return r; }
        r.status = mmo::core::RegStatus::Ok;
        r.registrationEpoch = *res.registrationEpoch;
        return r;
    }
    mmo::core::RegResult Heartbeat() override
    {
        { std::unique_lock<std::mutex> lk(mu); cv.wait(lk, [&] { return !hang; }); }
        mmo::core::RegResult r;
        r.status = refuse.load() ? mmo::core::RegStatus::Refused : mmo::core::RegStatus::Ok;
        if (refuse.load()) r.detail = "test: registration refused";
        return r;
    }
    void SetHang(bool v) { { std::lock_guard<std::mutex> lk(mu); hang = v; } cv.notify_all(); }
};
static std::shared_ptr<TestRegistrar> g_registrar;  // scenarios 7-8 only
static uint32_t g_registryFailMs = 0;

// ---------------------------------------------------------------- harness ------------------------------------------

struct GameServerTestPeer {
    static GameServer& gs() { return GameServer::GetInstance(); }
    static NetworkManager& net() { return NetworkManager::GetInstance(); }
    static bool Start(const std::string& db, bool withBridge)
    {
        GameServer::Options o;
        o.allowUnpinnedCapsForTest = true;  // suites exercise non-release capability versions
        o.dbPath = db;
        o.kdfIterations = 1000;
        o.monsters = 0;
        o.seed = 7;
        o.nodeId = 1;
        o.bootId = 0x4321;
        if (withBridge) { g_bridge = std::make_shared<FakeBridge>(); o.socialBridge = g_bridge; o.socialWorld = kWorld; }
        if (g_registrar) {
            o.registrar = g_registrar;
            o.advertiseIp = "10.0.0.1";
            o.registryWaitMs = 5000;
            o.registryHeartbeatMs = 100;
            o.registryHeartbeatFailMs = g_registryFailMs;
        }
        return gs().Initialize(o);
    }
    static void Pump() { gs().PumpIngress(); }
    static void Settle(int rounds = 4)
    {
        for (int i = 0; i < rounds; i++) { Pump(); gs().persistence->Flush(); }
        Pump();
    }
    static void PumpSocialOnly() { gs().PumpSocial(); }
    static void FlushWorld() { gs().FlushWorldSync(); }
    static void AbandonLease(int64_t c) { gs().persistence->AbandonLease(c, gs().characterLeases.EpochOf(c)); }
    static void SetFailStopFlag(bool v) { gs().worldFailStop = v; }
    static void FailStop() { gs().FailStopWorld("test"); }
    static void Shutdown() { gs().ShutdownGracefully(); }
    static bool WorldFailStop() { return gs().worldFailStop; }
    static void SeedSocialTokens(uint64_t lastIssued) { gs().socialTokens = mmo::core::social::TokenCounter(lastIssued); }
    static void FlushPersistence() { gs().persistence->Flush(); }
    static bool Registered() { return gs().registryHeartbeat != nullptr; }
    static bool RegistrationFailed() { return gs().registryHeartbeat->GetHealth().failed; }
    static bool SocialHealthy() { return gs().SocialRegistrationHealthy(); }
    // Network input + persistence replies + social pump WITHOUT CheckRegistration (which would turn an unhealthy
    // heartbeat into the full fail-stop): isolates the per-message registration-health gate.
    static void PumpNoRegistrationCheck()
    {
        net().Update();
        gs().ProcessPersistenceReplies();
        gs().PumpSocial();
    }
};
using P = GameServerTestPeer;

static PlayerEntity* Player(uint32_t sid) { return PlayerManager::GetInstance().GetPlayer(sid); }
template <typename T> static T As(const NetEvent& e)
{
    T t{};
    std::memcpy(&t, e.payload.data(), std::min(sizeof(T), e.payload.size()));
    return t;
}
static std::vector<NetEvent> To(const std::vector<NetEvent>& v, uint32_t sid)
{
    std::vector<NetEvent> out;
    for (const auto& e : v) if (e.kind == NetEvent::Kind::Packet && e.session == sid) out.push_back(e);
    return out;
}
static int Count(const std::vector<NetEvent>& v, PacketType t)
{
    int n = 0;
    for (const auto& e : v) if (e.kind == NetEvent::Kind::Packet && e.type == t) n++;
    return n;
}
static std::vector<uint32_t> ErrorCodes(const std::vector<NetEvent>& v, uint32_t sid)
{
    std::vector<uint32_t> out;
    for (const auto& e : To(v, sid)) if (e.type == PacketType::S2C_Error) out.push_back(As<S2C_Error>(e).errorCode);
    return out;
}

static uint32_t Join(const char* user, const char* charName)
{
    const uint32_t sid = P::net().Connect();
    C2S_Register reg{};
    mmo::platform::CopyStr(reg.username, user);
    mmo::platform::CopyStr(reg.password, "password1");
    P::net().Inject(sid, PacketType::C2S_Register, reg);
    P::Settle();
    C2S_Login login{};
    mmo::platform::CopyStr(login.username, user);
    mmo::platform::CopyStr(login.password, "password1");
    P::net().Inject(sid, PacketType::C2S_Login, login);
    P::Settle();
    C2S_CreateCharacter cc{};
    mmo::platform::CopyStr(cc.name, charName);
    P::net().Inject(sid, PacketType::C2S_CreateCharacter, cc);
    P::Settle();
    return sid;
}
static int64_t Char(uint32_t sid) { return Player(sid) ? Player(sid)->characterDbId : 0; }

static void SendCaps(uint32_t sid, uint16_t v = 1) { C2S_SocialCapabilities c{}; c.version = v; P::net().Inject(sid, PacketType::C2S_SocialCapabilities, c); }
static void SendWhisper(uint32_t sid, const char* name, const char* text)
{
    C2S_SocialPublish p;
    std::memset(&p, 0, sizeof(p));
    p.scope = 1;
    std::memcpy(p.targetName, name, std::strlen(name));
    p.textLength = (uint16_t)std::strlen(text);
    std::memcpy(p.text, text, std::strlen(text));
    P::net().Inject(sid, PacketType::C2S_SocialPublish, p);
}
static void SendGuildPublish(uint32_t sid, const char* text)
{
    C2S_SocialPublish p;
    std::memset(&p, 0, sizeof(p));
    p.scope = 2;
    p.textLength = (uint16_t)std::strlen(text);
    std::memcpy(p.text, text, std::strlen(text));
    P::net().Inject(sid, PacketType::C2S_SocialPublish, p);
}
static void SendReceipt(uint32_t sid, uint64_t world, uint64_t recipient, uint64_t hi, uint64_t lo, uint64_t seq)
{
    C2S_SocialReceipt r;
    std::memset(&r, 0, sizeof(r));
    r.world = world; r.recipientCharacter = recipient; r.serverHi = hi; r.serverLo = lo; r.recipientSeq = seq;
    P::net().Inject(sid, PacketType::C2S_SocialReceipt, r);
}
// A Whisper delivery for the current target of `recipient` (tracked by the fake bridge).
static sv::MapSocialDeliveryEvent Delivery(uint64_t recipient, uint64_t sender, uint64_t seq,
                                          sv::SocialAcceptOutcome o = sv::SocialAcceptOutcome::Accepted)
{
    sv::MapSocialDeliveryEvent e;
    e.target = *g_bridge->LastTrack(recipient);
    e.outcome = o;
    auto& d = e.delivery;
    d.world = kWorld; d.sender = sender; d.recipient = recipient; d.recipientLeaseEpoch = e.target.leaseEpoch;
    d.client = { 1, seq }; d.server = { 9, 1000 + seq };
    d.scope = sv::ChatScope::Whisper; d.target = recipient; d.recipientSequence = seq;
    d.text = "hello " + std::to_string(seq);
    return e;
}
static int Deliveries(const std::vector<NetEvent>& v, uint32_t sid) { return Count(To(v, sid), PacketType::S2C_SocialDelivery); }

// ---------------------------------------------------------------- scenarios ----------------------------------------

// 1) No bridge: S2C_SocialReady v0 (one-shot), SocialPublish refused, legacy chat still broadcast.
static void Scenario1()
{
    const uint32_t a = Join("alice", "Alice");
    const uint32_t b = Join("bobby", "Bob");
    CHECK(Char(a) > 0 && Char(b) > 0);
    size_t m = g_net.Mark();
    SendCaps(a);
    SendCaps(a);  // one-shot: the second is ignored
    P::Settle();
    auto ev = To(g_net.Since(m), a);
    CHECK(Count(ev, PacketType::S2C_SocialReady) == 1);
    for (const auto& e : ev) if (e.type == PacketType::S2C_SocialReady) {
        const auto r = As<S2C_SocialReady>(e);
        CHECK(r.version == 0 && r.world == 0 && r.character == 0);
        CHECK(e.payload.size() == sizeof(S2C_SocialReady));
    }
    m = g_net.Mark();
    SendWhisper(a, "Bob", "hi");
    P::Settle();
    CHECK(ErrorCodes(g_net.Since(m), a) == std::vector<uint32_t>{ 503 });
    m = g_net.Mark();
    C2S_Chat c{};
    mmo::platform::CopyStr(c.message, "legacy hello");
    P::net().Inject(a, PacketType::C2S_Chat, c);
    P::Settle();
    P::FlushWorld();  // H2: normal chat is delivered with the next world-sync tick
    const auto all = g_net.Since(m);
    CHECK(Count(To(all, b), PacketType::S2C_ChatMessage) == 1);
    CHECK(Count(To(all, a), PacketType::S2C_ChatMessage) == 1);
}

// 2) Bridge: tracking on enter world, handshake ordering (no 1028 before 1029 v1), delivery content, legacy chat.
static void Scenario2()
{
    const uint32_t a = Join("alice", "Alice");
    const uint32_t b = Join("bobby", "Bob");
    const uint64_t ca = (uint64_t)Char(a), cb = (uint64_t)Char(b);
    const auto* ta = g_bridge->LastTrack(ca);
    const auto* tb = g_bridge->LastTrack(cb);
    CHECK(ta && tb);
    if (!ta || !tb) return;
    CHECK(ta->sessionToken != 0 && tb->sessionToken > ta->sessionToken);
    CHECK(ta->leaseEpoch != 0 && ta->usableUntilMs > mmo::platform::NowMs());
    // Delivery before the handshake: never offered.
    size_t m = g_net.Mark();
    g_bridge->queue.push_back(Delivery(ca, cb, 1));
    P::Settle();
    CHECK(Deliveries(g_net.Since(m), a) == 0);
    // Handshake, then a delivery queued in the same pass: 1029 strictly before 1028.
    m = g_net.Mark();
    SendCaps(a);
    g_bridge->queue.push_back(Delivery(ca, cb, 2));
    P::Settle();
    auto ev = To(g_net.Since(m), a);
    int readyAt = -1, deliveryAt = -1;
    for (int i = 0; i < (int)ev.size(); i++) {
        if (ev[i].type == PacketType::S2C_SocialReady && readyAt < 0) readyAt = i;
        if (ev[i].type == PacketType::S2C_SocialDelivery && deliveryAt < 0) deliveryAt = i;
    }
    CHECK(readyAt >= 0 && deliveryAt > readyAt);
    CHECK(Count(ev, PacketType::S2C_SocialDelivery) == 1);
    if (readyAt >= 0) {
        const auto r = As<S2C_SocialReady>(ev[readyAt]);
        CHECK(r.version == 1 && r.world == kWorld && r.character == ca);
    }
    if (deliveryAt >= 0) {
        CHECK(ev[deliveryAt].payload.size() == sizeof(S2C_SocialDelivery));
        const auto d = As<S2C_SocialDelivery>(ev[deliveryAt]);
        CHECK(SocialPlayerRules::Valid(d));
        CHECK(d.world == kWorld && d.recipientCharacter == ca && d.senderCharacter == cb && d.recipientSeq == 2);
        CHECK(d.serverHi == 9 && d.serverLo == 1002 && d.scope == 1 && d.target == ca);
        CHECK(std::string(d.senderName) == "Bob" && d.textLength == 7 && std::string(d.text, d.textLength) == "hello 2");
    }
    CHECK(g_bridge->acks.empty());  // offered, but no receipt: never acknowledged
    // Cancelled / Unknown outcomes are never offered.
    m = g_net.Mark();
    g_bridge->queue.push_back(Delivery(ca, cb, 3, sv::SocialAcceptOutcome::Cancelled));
    g_bridge->queue.push_back(Delivery(ca, cb, 4, sv::SocialAcceptOutcome::Unknown));
    g_bridge->queue.push_back(Delivery(ca, cb, 5, sv::SocialAcceptOutcome::Duplicate));
    P::Settle();
    ev = To(g_net.Since(m), a);
    CHECK(Count(ev, PacketType::S2C_SocialDelivery) == 1);
    for (const auto& e : ev) if (e.type == PacketType::S2C_SocialDelivery) CHECK(As<S2C_SocialDelivery>(e).recipientSeq == 5);
    // A second handshake is ignored.
    m = g_net.Mark();
    SendCaps(a);
    P::Settle();
    CHECK(Count(To(g_net.Since(m), a), PacketType::S2C_SocialReady) == 0);
    // Legacy chat still works with the bridge.
    m = g_net.Mark();
    C2S_Chat c{};
    mmo::platform::CopyStr(c.message, "legacy");
    P::net().Inject(b, PacketType::C2S_Chat, c);
    P::Settle();
    P::FlushWorld();  // H2: normal chat is delivered with the next world-sync tick
    CHECK(Count(To(g_net.Since(m), a), PacketType::S2C_ChatMessage) == 1);
}

// 3) Whisper resolution: found -> Publish with the authenticated sender; not found -> 404; self -> 400; before the
//    handshake -> 503. Guild without a guild -> 409; with a guild -> Publish(Guild, guildId).
static void Scenario3()
{
    const uint32_t a = Join("alice", "Alice");
    const uint32_t b = Join("bobby", "Bob");
    const uint64_t ca = (uint64_t)Char(a), cb = (uint64_t)Char(b);
    size_t m = g_net.Mark();
    SendWhisper(a, "Bob", "too early");
    P::Settle();
    CHECK(ErrorCodes(g_net.Since(m), a) == std::vector<uint32_t>{ 503 });
    CHECK(g_bridge->published.empty());
    SendCaps(a);
    P::Settle();
    m = g_net.Mark();
    SendWhisper(a, "bob", "hi bob");  // case-insensitive directory lookup
    P::Settle();
    CHECK(ErrorCodes(g_net.Since(m), a).empty());
    CHECK(g_bridge->published.size() == 1);
    if (g_bridge->published.size() == 1) {
        const auto& p = g_bridge->published[0];
        const auto* ta = g_bridge->LastTrack(ca);
        CHECK(p.scope == sv::ChatScope::Whisper && p.target == cb && p.text == "hi bob");
        CHECK(ta && p.sender.character == ca && p.sender.sessionToken == ta->sessionToken && p.sender.leaseEpoch == ta->leaseEpoch);
    }
    m = g_net.Mark();
    SendWhisper(a, "Nobody", "hi");
    P::Settle();
    CHECK(ErrorCodes(g_net.Since(m), a) == std::vector<uint32_t>{ 404 });
    m = g_net.Mark();
    SendWhisper(a, "ALICE", "me");
    P::Settle();
    CHECK(ErrorCodes(g_net.Since(m), a) == std::vector<uint32_t>{ 400 });
    CHECK(g_bridge->published.size() == 1);
    // Requester left before the lookup answered: nothing published.
    SendCaps(b);
    P::Settle();
    SendWhisper(b, "Alice", "bye");
    P::net().InjectDisconnect(b);
    P::Settle();
    CHECK(g_bridge->published.size() == 1);
    // Guild.
    m = g_net.Mark();
    SendGuildPublish(a, "guild hi");
    P::Settle();
    CHECK(ErrorCodes(g_net.Since(m), a) == std::vector<uint32_t>{ 409 });
    CHECK(g_bridge->published.size() == 1);
    Player(a)->gold = 5000;
    C2S_GuildCreate gc{};
    mmo::platform::CopyStr(gc.guildName, "Knights");
    P::net().Inject(a, PacketType::C2S_GuildCreate, gc);
    P::Settle();
    const uint32_t gid = Player(a)->guildId;
    CHECK(gid != 0);
    m = g_net.Mark();
    SendGuildPublish(a, "guild hi");
    P::Settle();
    CHECK(ErrorCodes(g_net.Since(m), a).empty());
    CHECK(g_bridge->published.size() == 2);
    if (g_bridge->published.size() == 2)
        CHECK(g_bridge->published[1].scope == sv::ChatScope::Guild && g_bridge->published[1].target == gid &&
              g_bridge->published[1].sender.character == ca);
}

// 4) Delivery revalidation: wrong token / wrong epoch / registration unhealthy / local lease expired -> not sent.
//    Receipts: mismatches dropped, the matching one -> exactly one Acknowledge, a repeat -> none.
static void Scenario4()
{
    const uint32_t a = Join("alice", "Alice");
    const uint32_t b = Join("bobby", "Bob");
    const uint64_t ca = (uint64_t)Char(a), cb = (uint64_t)Char(b);
    SendCaps(a);
    P::Settle();
    size_t m = g_net.Mark();
    auto bad = Delivery(ca, cb, 1);
    bad.target.sessionToken += 100;
    g_bridge->queue.push_back(bad);
    auto badEpoch = Delivery(ca, cb, 2);
    badEpoch.target.leaseEpoch += 1;
    badEpoch.delivery.recipientLeaseEpoch += 1;
    g_bridge->queue.push_back(badEpoch);
    auto badWorld = Delivery(ca, cb, 3);
    badWorld.delivery.world = kWorld + 1;
    g_bridge->queue.push_back(badWorld);
    P::Settle();
    CHECK(Deliveries(g_net.Since(m), a) == 0);
    // Registration unhealthy (worldFailStop flag only, without the fail-stop side effects).
    m = g_net.Mark();
    P::SetFailStopFlag(true);
    g_bridge->queue.push_back(Delivery(ca, cb, 4));
    P::PumpSocialOnly();
    P::SetFailStopFlag(false);
    CHECK(Deliveries(g_net.Since(m), a) == 0);
    // Good delivery: offered, not acknowledged.
    m = g_net.Mark();
    g_bridge->queue.push_back(Delivery(ca, cb, 5));
    P::Settle();
    CHECK(Deliveries(g_net.Since(m), a) == 1);
    CHECK(g_bridge->acks.empty());
    // Receipt mismatches.
    SendReceipt(a, kWorld, ca, 9, 1005, 6);       // wrong seq
    SendReceipt(a, kWorld, ca, 9, 1004, 5);       // wrong server id
    SendReceipt(a, kWorld + 1, ca, 9, 1005, 5);   // wrong world
    SendReceipt(a, kWorld, cb, 9, 1005, 5);       // someone else's character
    SendReceipt(a, kWorld, ca, 9, 1004, 4);       // never offered (registration was unhealthy)
    P::Settle();
    CHECK(g_bridge->acks.empty());
    // Matching receipt from another session (Bob, opted in) for Alice's message: dropped.
    SendCaps(b);
    P::Settle();
    SendReceipt(b, kWorld, ca, 9, 1005, 5);
    P::Settle();
    CHECK(g_bridge->acks.empty());
    SendReceipt(a, kWorld, ca, 9, 1005, 5);
    P::Settle();
    CHECK(g_bridge->acks.size() == 1);
    if (g_bridge->acks.size() == 1) {
        const auto& t = g_bridge->acks[0].first;
        const auto& k = g_bridge->acks[0].second;
        const auto* ta = g_bridge->LastTrack(ca);
        CHECK(ta && t.sessionToken == ta->sessionToken && t.character == ca && t.leaseEpoch == ta->leaseEpoch);
        CHECK(k.world == kWorld && k.recipient == ca && k.recipientLeaseEpoch == ta->leaseEpoch && k.server.hi == 9 &&
              k.server.lo == 1005 && k.recipientSequence == 5);
    }
    SendReceipt(a, kWorld, ca, 9, 1005, 5);  // repeat
    P::Settle();
    CHECK(g_bridge->acks.size() == 1);
    // Local lease expired (deadline no longer published) before the delivery is handled: not sent; the next ingress
    // pass declares the lease lost and forgets the recipient with its token.
    const uint64_t tokenA = g_bridge->LastTrack(ca)->sessionToken;
    m = g_net.Mark();
    P::AbandonLease((int64_t)ca);
    g_bridge->queue.push_back(Delivery(ca, cb, 6));
    P::PumpSocialOnly();
    CHECK(Deliveries(g_net.Since(m), a) == 0);
    P::Settle();
    CHECK(Deliveries(g_net.Since(m), a) == 0);
    bool forgot = false;
    for (const auto& f : g_bridge->forgotten) forgot = forgot || (f.first == ca && f.second == tokenA);
    CHECK(forgot);
}

// 5) Bounded drain (64 per pass), name cache miss -> held until the lookup answers, disconnect -> ForgetRecipient
//    with the old token, re-enter -> a new, larger token; shutdown -> Stop once.
static void Scenario5()
{
    const uint32_t a = Join("alice", "Alice");
    const uint32_t b = Join("bobby", "Bob");
    const uint64_t ca = (uint64_t)Char(a), cb = (uint64_t)Char(b);
    SendCaps(a);
    P::Settle();
    // Name miss: the first pass holds the delivery (lookup posted), it is sent once the reply arrives.
    size_t m = g_net.Mark();
    g_bridge->queue.push_back(Delivery(ca, cb, 1));
    P::Pump();
    CHECK(Deliveries(g_net.Since(m), a) == 0);
    P::Settle();
    CHECK(Deliveries(g_net.Since(m), a) == 1);
    // 100 completions in one Drain: 64 handled this pass, the rest on the next.
    m = g_net.Mark();
    for (uint64_t s = 10; s < 110; s++) g_bridge->queue.push_back(Delivery(ca, cb, s));
    const int drains0 = g_bridge->drains;
    P::Pump();
    CHECK(Deliveries(g_net.Since(m), a) == 64);
    P::Pump();
    CHECK(Deliveries(g_net.Since(m), a) == 100);
    CHECK(g_bridge->drains >= drains0 + 1);
    CHECK(g_bridge->acks.empty());
    // Disconnect: ForgetRecipient(character, old token).
    const uint64_t oldToken = g_bridge->LastTrack(ca)->sessionToken;
    P::net().InjectDisconnect(a);
    P::Settle();
    CHECK(!g_bridge->forgotten.empty() && g_bridge->forgotten.back() == std::make_pair(ca, oldToken));
    // A late delivery for the old session is dropped (no live session / token).
    m = g_net.Mark();
    sv::MapSocialDeliveryEvent late = Delivery(ca, cb, 200);
    g_bridge->queue.push_back(late);
    P::Settle();
    CHECK(Count(g_net.Since(m), PacketType::S2C_SocialDelivery) == 0);
    // Re-enter (after the final save released the lease): new token.
    for (int i = 0; i < 50 && g_bridge->LastTrack(ca)->sessionToken == oldToken; i++) {
        const uint32_t a2 = P::net().Connect();
        C2S_Login login{};
        mmo::platform::CopyStr(login.username, "alice");
        mmo::platform::CopyStr(login.password, "password1");
        P::net().Inject(a2, PacketType::C2S_Login, login);
        P::Settle();
        C2S_CreateCharacter cc{};
        mmo::platform::CopyStr(cc.name, "Alice");
        P::net().Inject(a2, PacketType::C2S_CreateCharacter, cc);
        P::Settle();
        if (g_bridge->LastTrack(ca)->sessionToken == oldToken) {
            P::net().InjectDisconnect(a2);
            P::Settle();
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
    CHECK(g_bridge->LastTrack(ca)->sessionToken > oldToken);
    // Shutdown: every tracked recipient forgotten, then Stop exactly once.
    const size_t forgotten0 = g_bridge->forgotten.size();
    P::Shutdown();
    CHECK(g_bridge->stops == 1);
    CHECK(g_bridge->forgotten.size() >= forgotten0 + 2);  // alice (new session) and bob
}

// 6) Fail-stop: recipients forgotten, bridge stopped, nothing delivered afterwards; shutdown does not stop twice.
static void Scenario6()
{
    const uint32_t a = Join("alice", "Alice");
    const uint32_t b = Join("bobby", "Bob");
    const uint64_t ca = (uint64_t)Char(a), cb = (uint64_t)Char(b);
    SendCaps(a);
    P::Settle();
    P::FailStop();
    CHECK(g_bridge->stops == 1);
    CHECK(g_bridge->forgotten.size() == 2);
    size_t m = g_net.Mark();
    g_bridge->queue.push_back(Delivery(ca, cb, 1));
    P::Settle();
    CHECK(Deliveries(g_net.Since(m), a) == 0);
    P::Shutdown();
    CHECK(g_bridge->stops == 1);
}

// 7/8) Registered mode: while the heartbeat is healthy deliveries are offered; once GetHealth() reports failed
//      (8: Registry refused -> worker latch) or the fail-after cutoff passed (7: Heartbeat hangs) -> no delivery is
//      offered and a receipt for a message offered while healthy is NOT acknowledged. CheckRegistration is kept out
//      of the loop until the end, so this is the per-message gate, not the fail-stop (worldFailStop stays false).
static void ScenarioRegistrationUnhealthy(bool hang)
{
    CHECK(P::Registered());
    const uint32_t a = Join("alice", "Alice");
    const uint32_t b = Join("bobby", "Bob");
    const uint64_t ca = (uint64_t)Char(a), cb = (uint64_t)Char(b);
    CHECK(ca > 0 && cb > 0 && g_bridge->LastTrack(ca) != nullptr);
    if (!g_bridge->LastTrack(ca)) return;
    SendCaps(a);
    P::Settle();
    CHECK(P::SocialHealthy() && !P::RegistrationFailed());
    size_t m = g_net.Mark();
    g_bridge->queue.push_back(Delivery(ca, cb, 1));
    P::Settle();
    CHECK(Deliveries(g_net.Since(m), a) == 1);  // healthy: offered (sender name resolved by Settle)
    m = g_net.Mark();
    g_bridge->queue.push_back(Delivery(ca, cb, 2));
    P::Settle();
    CHECK(Deliveries(g_net.Since(m), a) == 1);
    CHECK(g_bridge->acks.empty());
    // A whisper whose name lookup is posted while healthy (reply not processed yet).
    const size_t published0 = g_bridge->published.size();
    const size_t mWhisper = g_net.Mark();
    SendWhisper(a, "Bob", "late");
    P::net().Update();
    // Make the registration unhealthy without letting CheckRegistration fail-stop the world.
    if (hang) g_registrar->SetHang(true);
    else g_registrar->refuse = true;
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(10000);
    while (!P::RegistrationFailed() && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(P::RegistrationFailed());
    CHECK(!P::SocialHealthy());
    CHECK(!P::WorldFailStop());
    // The lookup answered while unhealthy: 503, nothing published.
    for (int i = 0; i < 4; i++) { P::FlushPersistence(); P::PumpNoRegistrationCheck(); }
    CHECK(ErrorCodes(g_net.Since(mWhisper), a) == std::vector<uint32_t>{ 503 });
    CHECK(g_bridge->published.size() == published0);
    // A new publish (whisper and guild) while unhealthy: 503 at once, nothing published.
    m = g_net.Mark();
    SendWhisper(a, "Bob", "refused");
    SendGuildPublish(a, "refused");
    P::PumpNoRegistrationCheck();
    CHECK(ErrorCodes(g_net.Since(m), a) == (std::vector<uint32_t>{ 503, 503 }));
    for (int i = 0; i < 4; i++) { P::FlushPersistence(); P::PumpNoRegistrationCheck(); }
    CHECK(g_bridge->published.size() == published0);
    CHECK(!P::WorldFailStop());
    // Delivery: not offered.
    m = g_net.Mark();
    g_bridge->queue.push_back(Delivery(ca, cb, 3));
    P::PumpNoRegistrationCheck();
    P::PumpNoRegistrationCheck();
    CHECK(Deliveries(g_net.Since(m), a) == 0);
    // Receipt for seq 2 (offered while healthy): not acknowledged.
    SendReceipt(a, kWorld, ca, 9, 1002, 2);
    P::PumpNoRegistrationCheck();
    CHECK(g_bridge->acks.empty());
    CHECK(!P::WorldFailStop());
    // The next full ingress pass turns it into the fail-stop: bridge stopped, still nothing delivered / acknowledged.
    if (hang) g_registrar->SetHang(false);
    m = g_net.Mark();
    g_bridge->queue.push_back(Delivery(ca, cb, 4));
    P::Settle();
    CHECK(P::WorldFailStop());
    CHECK(g_bridge->stops == 1);
    CHECK(Deliveries(g_net.Since(m), a) == 0);
    CHECK(g_bridge->acks.empty());
    P::Shutdown();
    CHECK(g_bridge->stops == 1);
}
static void Scenario7() { ScenarioRegistrationUnhealthy(true); }
static void Scenario8() { ScenarioRegistrationUnhealthy(false); }

// 9) TokenCounter fails closed at UINT64_MAX (never wraps); a session that gets token 0 is never tracked and its
//    capability handshake answers version 0 (no reliable social for it). Legacy chat is unaffected.
static void Scenario9()
{
    using mmo::core::social::TokenCounter;
    TokenCounter d;
    CHECK(!d.Exhausted() && d.Next() == 1 && d.Next() == 2);
    TokenCounter c(UINT64_MAX - 2);
    CHECK(c.Next() == UINT64_MAX - 1);
    CHECK(!c.Exhausted());
    CHECK(c.Next() == UINT64_MAX);
    CHECK(c.Exhausted());
    CHECK(c.Next() == 0);
    CHECK(c.Next() == 0);
    CHECK(c.Exhausted());

    // Last valid token: tracked normally.
    P::SeedSocialTokens(UINT64_MAX - 1);
    const uint32_t a = Join("alice", "Alice");
    const auto* ta = g_bridge->LastTrack((uint64_t)Char(a));
    CHECK(ta && ta->sessionToken == UINT64_MAX);
    // Exhausted: the next session gets token 0 and no TrackRecipient call.
    const size_t tracksBefore = g_bridge->tracked.size();
    const uint32_t b = Join("bobby", "Bob");
    CHECK(Char(b) > 0);
    CHECK(g_bridge->tracked.size() == tracksBefore);
    CHECK(g_bridge->LastTrack((uint64_t)Char(b)) == nullptr);
    size_t m = g_net.Mark();
    SendCaps(b);
    P::Settle();
    auto ev = To(g_net.Since(m), b);
    CHECK(Count(ev, PacketType::S2C_SocialReady) == 1);
    for (const auto& e : ev) if (e.type == PacketType::S2C_SocialReady) CHECK(As<S2C_SocialReady>(e).version == 0);
    // Still exhausted on re-entry: no tracking ever again.
    P::net().InjectDisconnect(b);
    P::Settle(8);
    const uint32_t b2 = Join("bobby", "Bob");
    CHECK(Char(b2) > 0 && g_bridge->tracked.size() == tracksBefore);
    // The tracked session keeps working: its handshake is version 1.
    m = g_net.Mark();
    SendCaps(a);
    P::Settle();
    ev = To(g_net.Since(m), a);
    CHECK(Count(ev, PacketType::S2C_SocialReady) == 1);
    for (const auto& e : ev) if (e.type == PacketType::S2C_SocialReady) CHECK(As<S2C_SocialReady>(e).version == 1);
}

static int RunScenario(int n, const std::string& dir)
{
    const std::string db = dir + "/map_social_" + std::to_string(n) + ".db";
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    if (n == 7 || n == 8) {
        g_registrar = std::make_shared<TestRegistrar>();
        g_registrar->db = db;
        g_registryFailMs = n == 7 ? 1500 : 60000;  // 8: the cutoff stays far away, only the failed latch trips
    }
    if (!P::Start(db, n != 1)) { std::printf("FAIL scenario %d: Initialize failed\n", n); return 1; }
    switch (n) {
    case 1: Scenario1(); break;
    case 2: Scenario2(); break;
    case 3: Scenario3(); break;
    case 4: Scenario4(); break;
    case 5: Scenario5(); break;
    case 6: Scenario6(); break;
    case 7: Scenario7(); break;
    case 8: Scenario8(); break;
    case 9: Scenario9(); break;
    default: std::printf("unknown scenario %d\n", n); return 2;
    }
    if (n != 5 && n != 6 && n != 7 && n != 8) P::Shutdown();
    std::printf("SCENARIO %d: %d passed, %d failed\n", n, g_pass, g_fail);
    if (FILE* f = std::fopen((dir + "/map_social_" + std::to_string(n) + ".result").c_str(), "w")) {
        std::fprintf(f, "%d %d\n", g_pass, g_fail);
        std::fclose(f);
    }
    return g_fail == 0 ? 0 : 1;
}

static const int kScenarios = 9;

int main(int argc, char** argv)
{
    if (argc < 2) { std::printf("usage: map_social_core_tests <scratch dir> [scenario 1-%d]\n", kScenarios); return 2; }
    const std::string dir = argv[1];
    if (argc >= 3) return RunScenario(std::atoi(argv[2]), dir);
    int pass = 0, fail = 0, failed = 0;
    for (int n = 1; n <= kScenarios; n++) {
        const std::string result = dir + "/map_social_" + std::to_string(n) + ".result";
        std::remove(result.c_str());
        std::string cmd = "\"" + std::string(argv[0]) + "\" \"" + dir + "\" " + std::to_string(n);
#ifdef _WIN32
        cmd = "\"" + cmd + "\"";
#endif
        const int rc = std::system(cmd.c_str());
        int p = 0, f = 0;
        bool have = false;
        if (FILE* fp = std::fopen(result.c_str(), "r")) { have = std::fscanf(fp, "%d %d", &p, &f) == 2; std::fclose(fp); }
        if (!have) { f++; std::printf("FAIL scenario %d: no result (exit %d)\n", n, rc); }
        if (rc != 0 || f != 0 || !have) failed++;
        pass += p;
        fail += f;
    }
    std::printf("map_social_core_tests: %d checks passed, %d failed, %d/%d scenarios failed\n", pass, fail, failed, kScenarios);
    return failed == 0 ? 0 : 1;
}
