// rtt-dispatch lane (2026-12-30): DevelopmentFeaturesV1 ordered dispatch in the real GameServer (owner: Claude).
// Usage: gameserver_rtt_dispatch_tests <scratch dir>
// Proves, with net.dev_features_v1.enabled: exact (protocol 1, build 3) Hello acceptance (never build >=, Build2
// unchanged); C2S 55 routed to the central latch right after HelloGate, before the logged-in/characterCreated/frozen
// guard (coalesced Hello+55+Login); exact-5 B invalid cap55 soft-disables without disconnect; every C2S 59
// authorization negative (paired Hello, generation, latch, mode, active world, frozen, committed); probe Tick excludes
// frozen sessions; production 1060 sink only to paired sessions, refusal -> CancelPending; episode reset forgets RTT.
// Then profile OFF: 55/59/1060 behave exactly like an unknown opcode, build 3 Hello refused, no sink.
// Mutants (WILL_FAIL): RTTDISP_MUTANT_CAPS_AFTER_GUARDS, _PONG_IGNORES_FROZEN, _NO_EPISODE_FORGET, _HELLO_BUILD_GE.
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
#include "../../Server/Network/IngressSecurity.h"
#include "../../Server/Platform/Platform.h"
#include "sqlite3.h"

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
#include <optional>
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
static bool g_tryQueueOk = true;

class NetworkSession
{
public:
    explicit NetworkSession(uint32_t id) : sessionId(id) {}
    const uint32_t sessionId;
    std::atomic<bool> isConnected{true};
    std::atomic<bool> closeRequested{false};
    std::atomic<uint64_t> lastHeartbeat{0};
    bool authenticated = false;
    // Test-controlled ingress (portal scenarios). Default Unknown == the previous fake (no property): never attested.
    mmo::net::IngressSecurity ingress = mmo::net::IngressSecurity::Unknown;
    mmo::net::IngressSecurity GetIngressSecurity() const { return ingress; }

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
    // Explicit synchronous enqueue result (ProbeSendSink prefers it): g_tryQueueOk = false models an outbox refusal.
    bool TryQueueSend(std::vector<char>&& data)
    {
        if (!g_tryQueueOk || !IsLive() || data.empty()) return false;
        QueueSend(data.data(), data.size());
        data.clear();
        return true;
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
    uint32_t Connect(uint32_t build = ClientReleaseRules::kClientBuildId, uint32_t protocol = ClientReleaseRules::kReleaseProtocolVersion)
    {
        const uint32_t id = nextId_++;
        auto s = std::make_shared<NetworkSession>(id);
        s->lastHeartbeat = mmo::platform::NowMs();
        sessions_[id] = s;
        inputs_.push_back({ Input::Kind::Connect, id, {}, {} });
        // Release gate: every connection handshakes first (a valid C2S_ClientHello, exact release and build).
        ClientReleaseRules::HelloBytes hello{};
        ClientReleaseRules::EncodeHello(C2S_ClientHello{ ClientReleaseRules::kHelloMagic, protocol, build }, hello);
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
    void InjectRaw(uint32_t id, uint16_t type, const void* body, size_t size)
    {
        Input in{ Input::Kind::Packet, id, (PacketType)type, {} };
        in.payload.assign((const char*)body, (const char*)body + size);
        inputs_.push_back(std::move(in));
    }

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

#include <algorithm>
#include <fstream>

using namespace mmo;
using RttProbe::LagCompMode;
using RttProbe::PongResult;
namespace DFP = DevelopmentFeatureProfile;
namespace CFC = ClientFeatureCapabilities;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); std::fflush(stdout); } } while (0)

static uint64_t g_clock = 5000000;
static uint64_t g_rngNext = 0x9e37;

struct GameServerTestPeer {
    static GameServer& gs() { return GameServer::GetInstance(); }
    static NetworkManager& net() { return NetworkManager::GetInstance(); }
    static bool Start(const std::string& db, const std::string& portalTable)
    {
        GameServer::Options o;
        o.allowUnpinnedCapsForTest = true;
        o.dbPath = db;
        o.kdfIterations = 1000;
        o.monsters = 2;
        o.seed = 11;
        o.nodeId = 1;
        o.bootId = 0x5a71;
        o.netDevFeaturesV1 = true;
        o.mapId = 1;
        o.portalTablePath = portalTable;  // portal episode scenarios; inert unless a session declares C2S32
        o.portalsEnabled = true;
        return gs().Initialize(o);
    }
    static void Settle(int rounds = 4)
    {
        for (int i = 0; i < rounds; i++) { gs().PumpIngress(); gs().persistence->Flush(); }
        gs().PumpIngress();
    }
    static void Pump() { gs().PumpIngress(); }
    static void Shutdown() { gs().ShutdownGracefully(); }
    static DFP::Profile& Profile() { return gs().devProfile; }
    // followup1 build3: the width decision and the party-reward gate inputs of one connection.
    static bool SendPing(uint32_t sid, const ServerProbeWire::Bytes& b) { return gs().LagCompSendPing(sid, b); }
    static bool Widths(uint32_t sid) { return gs().UsesBuild2PayloadWidths(sid); }
    static uint32_t Accepted(uint32_t sid) { return gs().AcceptedClientBuild(sid); }
    static Exp16WireDispatch::SendContext Exp16Ctx(uint32_t sid) { return gs().Exp16Context(net().GetSession(sid)); }
    static bool& PartyAwards() { return gs().partyAwards; }
    static bool& PartyRewardFeedback() { return gs().partyRewardFeedback; }
    static void Injected(LagCompMode m)
    {
        gs().InitLagComp(LagCompMode::Off);
        gs().lagComp = std::make_unique<RttProbe::LagCompManager>(m, [] { return g_clock; }, [] { return g_rngNext++; });
    }
    static void InitLag(LagCompMode m) { gs().InitLagComp(m); }
    static std::unique_ptr<RttProbe::LagCompManager>& LagPtr() { return gs().lagComp; }
    static RttProbe::LagCompManager* Lag() { return gs().lagComp.get(); }
    static void Sink(RttProbe::LagCompManager::PingSink s) { gs().lagCompPingSink = std::move(s); }
    static void ProductionSink()
    {
        gs().lagCompPingSink = [](uint32_t sid, const ServerProbeWire::Bytes& b) { return gs().LagCompSendPing(sid, b); };
    }
    static bool HasSink() { return (bool)gs().lagCompPingSink; }
    static void Tick() { gs().LagCompTick(); }
    static FeatureCaps::State CapsState(uint32_t sid) { return gs().featureCaps.StateOf(sid, gs().FeatureCapsGeneration(sid)); }
    static bool Capable(uint32_t sid) { return gs().LagCompCapable(sid); }
    static bool Forbidden(uint32_t sid) { return gs().FeatureCapsForbidden(sid); }
    static bool DirectCaps(uint32_t sid, uint32_t f)
    {
        CFC::Body b{};
        CFC::Encode(CFC::Declaration{ f }, b);
        return gs().LagCompOnFeatureCaps(sid, b.data(), b.size());
    }
    static void Undeclare(uint32_t sid) { gs().featureCaps.ResetSession(sid); }
    static const GameServer::DevFeatureStats& Dev() { return gs().devStats; }
    static std::unordered_set<uint32_t>& Frozen() { return gs().portalFrozen; }
    static std::unordered_set<uint32_t>& Committed() { return gs().portalCommitted; }
    static std::unordered_map<uint32_t, uint64_t>& Gens() { return gs().sessionGenerations; }
    static void EpisodeReset(uint32_t sid) { gs().LagCompEpisodeReset(sid); }
    static void SimTick()
    {
        uint64_t la = platform::NowMs(), lh = platform::NowMs();
        gs().SimulationTick(platform::NowMs(), la, lh);
    }
    static void Place(uint32_t sid, float x, float y)
    {
        auto* p = PlayerManager::GetInstance().GetPlayer(sid);
        if (!p) return;
        p->x = x;
        p->y = y;
        const auto key = core::MakeKey(core::EntityKind::Player, sid);
        gs().aoi.Upsert(key, x, y);
        gs().interest.MarkDirty(key);
    }
    static void SaveNow(uint32_t sid) { if (auto* p = PlayerManager::GetInstance().GetPlayer(sid)) gs().saves->Save(gs().ToRecord(*p)); }
    static uint64_t Gen(uint32_t sid) { return gs().SessionGeneration(sid); }
    static uint64_t PortalsStarted() { return gs().portalStats.started; }
    static uint64_t PortalsFailed() { return gs().portalStats.failed; }
    static uint64_t TransfersEntered() { return gs().transferStats.entered; }
};
using P = GameServerTestPeer;

static PlayerEntity* Player(uint32_t sid) { return PlayerManager::GetInstance().GetPlayer(sid); }

template <typename T>
static void Fill(T& field, const char* s) { mmo::platform::CopyStr(field, s); }

static void Register(uint32_t sid, const char* user)
{
    C2S_Register reg{};
    Fill(reg.username, user);
    Fill(reg.password, "password1");
    P::net().Inject(sid, PacketType::C2S_Register, reg);
}
static void Login(uint32_t sid, const char* user)
{
    C2S_Login login{};
    Fill(login.username, user);
    Fill(login.password, "password1");
    P::net().Inject(sid, PacketType::C2S_Login, login);
}
static void Create(uint32_t sid, const char* user)
{
    C2S_CreateCharacter cc{};
    Fill(cc.name, user);
    cc.characterClass = (uint8_t)CharacterClass::Warrior;
    P::net().Inject(sid, PacketType::C2S_CreateCharacter, cc);
}
static uint32_t Join(const char* user, uint32_t build)
{
    const uint32_t sid = P::net().Connect(build);
    Register(sid, user);
    P::Settle();
    Login(sid, user);
    P::Settle();
    Create(sid, user);
    P::Settle();
    return sid;
}
// Raw 5 B body (version, u32 LE mask): built by hand so invalid masks are not normalised by the encoder.
static CFC::Body CapsBody(uint32_t features, uint8_t version = CFC::kBodyVersion)
{
    return CFC::Body{ version, uint8_t(features), uint8_t(features >> 8), uint8_t(features >> 16), uint8_t(features >> 24) };
}
static void Send55(uint32_t sid, const CFC::Body& b) { P::net().InjectRaw(sid, CFC::kOpcode, b.data(), b.size()); }
static void Send59(uint32_t sid, const ServerProbeWire::Bytes& b) { P::net().InjectRaw(sid, ServerProbeWire::kPongOpcode, b.data(), b.size()); }

// The HelloResult the server sent to `sid` since `mark` (result byte; 0xff = none).
static uint8_t HelloResultSince(size_t mark, uint32_t sid, uint32_t* requiredBuild = nullptr)
{
    for (auto& e : g_net.Since(mark))
        if (e.kind == NetEvent::Kind::Packet && e.session == sid && e.type == PacketType::S2C_HelloResult) {
            S2C_HelloResult r{};
            if (!ClientReleaseRules::DecodeResult(e.payload.data(), e.payload.size(), r)) return 0xfe;
            if (requiredBuild) *requiredBuild = r.requiredClientBuild;
            return r.result;
        }
    return 0xff;
}
static bool DisconnectedSince(size_t mark, uint32_t sid)
{
    for (auto& e : g_net.Since(mark))
        if (e.kind == NetEvent::Kind::Disconnect && e.session == sid) return true;
    return false;
}
static size_t PingsSince(size_t mark, uint32_t sid)
{
    size_t n = 0;
    for (auto& e : g_net.Since(mark))
        if (e.kind == NetEvent::Kind::Packet && e.session == sid && (uint16_t)e.type == ServerProbeWire::kPingOpcode &&
            e.payload.size() == ServerProbeWire::kBodySize) ++n;
    return n;
}

struct Ev { int kind; uint16_t type; std::vector<char> payload; };
static std::vector<Ev> RawEvents(uint32_t sid, uint16_t op, const void* body, size_t n)
{
    const size_t mark = g_net.Mark();
    P::net().InjectRaw(sid, op, body, n);
    P::Settle();
    std::vector<Ev> out;
    for (auto& e : g_net.Since(mark))
        if (e.session == sid || e.kind != NetEvent::Kind::Packet) out.push_back({ (int)e.kind, (uint16_t)e.type, e.payload });
    return out;
}
static bool SameEvents(const std::vector<Ev>& a, const std::vector<Ev>& b)
{
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (a[i].kind != b[i].kind || a[i].type != b[i].type || a[i].payload != b[i].payload) return false;
    return true;
}

static void HelloTuples()
{
    CHECK(P::Profile() == DFP::Profile::DevelopmentFeaturesV1);
    struct Case { uint32_t proto, build; bool ok; } cases[] = {
        { 1, ClientReleaseRules::kClientBuildId, true },   // production Build2 tuple unchanged
        { 1, DFP::kClientBuild, true },                    // the exact paired tuple
        { 1, DFP::kClientBuild + 1, false },               // never build >=
        { 1, 0xffffffffu, false },
        { 2, DFP::kClientBuild, false },                   // wrong release protocol
        { 1, 1, false },                                   // Build1
    };
    for (const Case& c : cases) {
        const size_t mark = g_net.Mark();
        const uint32_t sid = P::net().Connect(c.build, c.proto);
        P::Settle();
        uint32_t req = 0;
        const uint8_t r = HelloResultSince(mark, sid, &req);
        CHECK((r == (uint8_t)ClientHelloResultCode::Ok) == c.ok);
        if (c.ok) CHECK(req == c.build);
        else CHECK(r != 0xff && r != (uint8_t)ClientHelloResultCode::Ok);
        P::net().InjectDisconnect(sid);
        P::Settle();
    }
    CHECK(P::Dev().helloAccepted == 1);
}

// Hello + 55 + Login in ONE receive batch: 55 must reach the latch before Login has created any player.
static void CoalescedHelloCapsLogin()
{
    const uint32_t r = P::net().Connect(DFP::kClientBuild);
    Register(r, "rttcoal");
    P::Settle();
    P::net().InjectDisconnect(r);
    P::Settle();
    const uint32_t s = P::net().Connect(DFP::kClientBuild);  // queues Connect + Hello
    Send55(s, CapsBody(CFC::ServerProbeRtt));
    Login(s, "rttcoal");
    const uint64_t routed = P::Dev().caps55Routed;
    P::Pump();  // one ordered batch
    CHECK(P::Dev().caps55Routed == routed + 1);
    CHECK(P::CapsState(s) == FeatureCaps::State::Declared);
    P::Settle();
    CHECK(Player(s) != nullptr);  // Login still processed after the early declaration
    CHECK(P::CapsState(s) == FeatureCaps::State::Declared);
    P::net().InjectDisconnect(s);
    P::Settle();
}

static void InvalidCapsSoftDisable()
{
    const uint32_t d = Join("rttinval", DFP::kClientBuild);
    CHECK(Player(d) != nullptr);
    const size_t mark = g_net.Mark();
    Send55(d, CapsBody(CFC::ServerProbeRtt, 2));          // exact 5 B, bad version
    P::Settle();
    CHECK(P::Forbidden(d) && !DisconnectedSince(mark, d));
    Send55(d, CapsBody(CFC::ServerProbeRtt));             // valid afterwards: never recovers
    P::Settle();
    CHECK(P::Forbidden(d) && !P::Capable(d) && !DisconnectedSince(mark, d));
    const uint32_t u = Join("rttunk", DFP::kClientBuild);
    Send55(u, CapsBody(0x80u));                           // unknown bit, exact 5 B
    P::Settle();
    CHECK(P::Forbidden(u) && !DisconnectedSince(mark, u));
    // Build2 session: profile on locally, but not the paired Hello: 55 never touches the latch.
    const uint32_t b2 = Join("rttb2caps", ClientReleaseRules::kClientBuildId);
    const uint64_t refused = P::Dev().caps55Refused;
    Send55(b2, CapsBody(CFC::ServerProbeRtt));
    P::Settle();
    CHECK(P::Dev().caps55Refused == refused + 1 && P::CapsState(b2) == FeatureCaps::State::Undeclared);
    for (uint32_t sid : { d, u, b2 }) P::net().InjectDisconnect(sid);
    P::Settle();
}

static void PongAuthorization()
{
    P::Injected(LagCompMode::Probe);
    std::map<uint32_t, std::vector<ServerProbeWire::Bytes>> sent;
    P::Sink([&](uint32_t sid, const ServerProbeWire::Bytes& b) { sent[sid].push_back(b); return true; });
    const uint32_t b = Join("rttpaired", DFP::kClientBuild);
    const uint32_t c = Join("rttbuild2", ClientReleaseRules::kClientBuildId);
    CHECK(Player(b) && Player(c));
    Send55(b, CapsBody(CFC::ServerProbeRtt));
    P::Settle();
    CHECK(P::Capable(b));
    CHECK(P::DirectCaps(c, CFC::ServerProbeRtt) && P::Capable(c));  // latch forced: only the Hello check differs
    P::Tick();
    CHECK(sent[b].size() == 1 && sent[c].size() == 1);
    auto pongOf = [](const ServerProbeWire::Bytes& pingBytes) {
        ServerProbeWire::Ping ping{};
        ServerProbeWire::DecodePing(pingBytes.data(), pingBytes.size(), ping);
        ServerProbeWire::Bytes out{};
        ServerProbeWire::EncodePong(ServerProbeWire::Pong{ ping.nonce, ping.seq }, out);
        return out;
    };
    const ServerProbeWire::Bytes pb = pongOf(sent[b].back()), pc = pongOf(sent[c].back());
    g_clock += 40;
    auto& cnt = P::Lag()->Counters();
    auto refusedOnce = [&](uint32_t sid, const ServerProbeWire::Bytes& pong, const char* what) {
        const uint64_t refused = P::Dev().pongsRefused, matched = cnt.pongsMatched, mism = cnt.pongsMismatched;
        Send59(sid, pong);
        P::Settle();
        const bool ok = P::Dev().pongsRefused == refused + 1 && cnt.pongsMatched == matched && cnt.pongsMismatched == mism &&
            P::Lag() && P::Lag()->Find(sid) && P::Lag()->Find(sid)->HasPending();
        if (!ok) std::printf("  negative '%s' not refused\n", what);
        CHECK(ok);
    };
    refusedOnce(c, pc, "build2 hello");                          // Hello not the exact paired profile
    P::Frozen().insert(b);
    refusedOnce(b, pb, "portalFrozen");
    P::Frozen().erase(b);
    P::Committed().insert(b);
    refusedOnce(b, pb, "portalCommitted");
    P::Committed().erase(b);
    const uint64_t gen = P::Gens()[b];
    P::Gens().erase(b);
    refusedOnce(b, pb, "no generation");
    P::Gens()[b] = gen;
    P::Undeclare(b);
    refusedOnce(b, pb, "latch undeclared");
    CHECK(P::DirectCaps(b, CFC::DungeonV1));
    refusedOnce(b, pb, "latch without RTT bit");
    P::Undeclare(b);
    CHECK(P::DirectCaps(b, CFC::ServerProbeRtt) && P::Capable(b));
    {   // mode: a manager constructed in Off mode (the latch still allows RTT)
        auto offMgr = std::make_unique<RttProbe::LagCompManager>(LagCompMode::Off, [] { return g_clock; }, [] { return g_rngNext++; });
        std::swap(P::LagPtr(), offMgr);
        const uint64_t refused = P::Dev().pongsRefused;
        Send59(b, pb);
        P::Settle();
        CHECK(P::Dev().pongsRefused == refused + 1);
        std::swap(P::LagPtr(), offMgr);
        CHECK(P::Lag()->Find(b) && P::Lag()->Find(b)->HasPending());
    }
    Player(b)->characterCreated = false;
    refusedOnce(b, pb, "not in world");
    Player(b)->characterCreated = true;
    // all conditions hold: dispatched and matched exactly once
    const uint64_t disp = P::Dev().pongsDispatched, matched = cnt.pongsMatched;
    Send59(b, pb);
    P::Settle();
    CHECK(P::Dev().pongsDispatched == disp + 1 && cnt.pongsMatched == matched + 1 && P::Lag()->Find(b)->HasSample());
    Send59(b, pb);  // duplicate: dispatched, but no pending any more
    P::Settle();
    CHECK(cnt.pongsMatched == matched + 1);

    // probe Tick excludes frozen sessions
    g_clock += 10000;
    P::Frozen().insert(b);
    const size_t nb = sent[b].size();
    P::Tick();
    CHECK(sent[b].size() == nb && !P::Lag()->Find(b)->HasPending());
    P::Frozen().erase(b);
    P::Tick();
    CHECK(sent[b].size() == nb + 1 && P::Lag()->Find(b)->HasPending());

    // world-episode reset (transfer): pending + filter forgotten; the stale pong can no longer sample
    const ServerProbeWire::Bytes stale = pongOf(sent[b].back());
    P::EpisodeReset(b);
    CHECK(P::Lag()->Find(b) == nullptr);
    const uint64_t m2 = cnt.pongsMatched;
    Send59(b, stale);
    P::Settle();
    CHECK(cnt.pongsMatched == m2 && P::Lag()->Find(b) == nullptr);

    // production sink: 1060/12 B only to the paired session; refusal cancels the pending probe
    P::ProductionSink();
    g_clock += 10000;
    size_t mark = g_net.Mark();
    const uint64_t refusedPings = cnt.pingsRefused;
    P::Tick();
    CHECK(PingsSince(mark, b) == 1 && P::Lag()->Find(b)->HasPending());
    CHECK(PingsSince(mark, c) == 0 && cnt.pingsRefused == refusedPings + 1 && !P::Lag()->Find(c)->HasPending());
    g_clock += 10000;
    g_tryQueueOk = false;
    mark = g_net.Mark();
    P::Tick();
    CHECK(PingsSince(mark, b) == 0 && !P::Lag()->Find(b)->HasPending());
    g_tryQueueOk = true;
    P::Sink(nullptr);
    for (uint32_t sid : { b, c }) P::net().InjectDisconnect(sid);
    P::Settle();
    CHECK(P::Lag()->Find(b) == nullptr);
}

// ------------------------------------------------ portal episode resets (real portal / transfer flow) ---------------
// Portal 1 on map 1: [40.2, 42) x [39, 41) -> world kWorldId, map 2.
static const char* kPortalTable = "portal 1 1 40.2 39 42 41 -> 1 2 1 5 6\n";

static ServerProbeWire::Bytes PongOf(const ServerProbeWire::Bytes& pingBytes)
{
    ServerProbeWire::Ping ping{};
    ServerProbeWire::DecodePing(pingBytes.data(), pingBytes.size(), ping);
    ServerProbeWire::Bytes out{};
    ServerProbeWire::EncodePong(ServerProbeWire::Pong{ ping.nonce, ping.seq }, out);
    return out;
}
// Paired build-3 session, attested ingress, portal v1 capability, RTT latch declared, in world.
static uint32_t JoinPortal(const char* user)
{
    const uint32_t sid = P::net().Connect(DFP::kClientBuild);
    P::net().GetSession(sid)->ingress = net::IngressSecurity::FrontendTlsAttested;
    Register(sid, user);
    P::Settle();
    Login(sid, user);
    P::Settle();
    C2S_PortalCapabilities cap{ PortalRules::Version };
    P::net().Inject(sid, PacketType::C2S_PortalCapabilities, cap);
    Create(sid, user);
    P::Settle();
    Send55(sid, CapsBody(CFC::ServerProbeRtt));
    P::Settle();
    return sid;
}
static void UsePortal(uint32_t sid)
{
    P::Place(sid, 40.5f, 40.0f);
    C2S_UsePortal u{ 1 };
    P::net().Inject(sid, PacketType::C2S_UsePortal, u);
}
// The character's row as if it lived on another map (2): a ticket must change the map (same-map = InvalidInput).
static bool SqlSetMap(const std::string& db, int64_t cid, int map)
{
    sqlite3* h = nullptr;
    bool ok = sqlite3_open_v2(db.c_str(), &h, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK;
    if (ok) {
        sqlite3_busy_timeout(h, 5000);
        const std::string q = "UPDATE characters SET map_id=" + std::to_string(map) + " WHERE id=" + std::to_string(cid);
        ok = sqlite3_exec(h, q.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK && sqlite3_changes(h) == 1;
    }
    sqlite3_close(h);
    return ok;
}
static bool SideIssueHere(const std::string& db, int64_t cid, persist::TransferId& id, std::array<uint8_t, 32>& secret)
{
    std::string err;
    auto s = store::OpenGameStore(db, 1000, err);
    if (!s || cid == 0) return false;
    auto l = s->AcquireCharacterLease(cid, store::NodeIdentity{ 2, 77 }, 30000);
    if (!l) { std::printf("  side lease: %s\n", persist::ToString(l.error())); return false; }
    auto cur = s->LoadCharacter(cid);
    if (!cur) { std::printf("  side load: %s\n", persist::ToString(cur.error())); return false; }
    const persist::crypto::Bytes sec = persist::crypto::RandomBytes(32), tid = persist::crypto::RandomBytes(16);
    std::memcpy(secret.data(), sec.data(), 32);
    std::memcpy(id.data(), tid.data(), 16);
    const persist::crypto::Bytes hash = persist::crypto::Sha256(secret.data(), secret.size());
    persist::TransferTicketIssue t;
    t.transferId = id;
    std::memcpy(t.ticketHash.data(), hash.data(), 32);
    t.destination = { core::world::kWorldId, 1, core::world::kRegionId };  // this process's map: the destination
    t.x = 5.f;
    t.y = 6.f;
    t.ttlMs = 60000;
    auto r = s->IssueTransferTicket(cur.value(), persist::CharacterFence{ cid, { 2, 77 }, l.value().epoch }, t);
    if (!r) std::printf("  side issue: %s\n", persist::ToString(r.error()));
    return r.ok();
}
static int TransferStatusSince(size_t mark, uint32_t sid)
{
    int st = -1;
    for (const auto& e : g_net.Since(mark))
        if (e.session == sid && e.kind == NetEvent::Kind::Packet && e.type == PacketType::S2C_TransferResult &&
            e.payload.size() == sizeof(S2C_TransferResult)) {
            S2C_TransferResult r;
            std::memcpy(&r, e.payload.data(), sizeof(r));
            st = r.status;
        }
    return st;
}

static void PortalEpisodeResets(const std::string& db)
{
    P::Injected(LagCompMode::Probe);
    std::map<uint32_t, std::vector<ServerProbeWire::Bytes>> sent;
    const RttProbe::LagCompManager::PingSink capture = [&](uint32_t sid, const ServerProbeWire::Bytes& b) {
        sent[sid].push_back(b);
        return true;
    };
    P::Sink(capture);
    auto last = [&](uint32_t sid) { return sent[sid].empty() ? ServerProbeWire::Bytes{} : sent[sid].back(); };  // mutant-safe
    auto probe = [&](uint32_t sid) {  // the production Tick issues a fresh probe to every eligible session
        g_clock += 10000;
        const size_t n = sent[sid].size();
        P::Tick();
        return sent[sid].size() == n + 1 && P::Lag()->Find(sid) && P::Lag()->Find(sid)->HasPending();
    };

    // (1) Freeze: C2S30 UsePortal -> StartPortal freezes and ends the source episode.
    {
        const uint32_t a = JoinPortal("rttfreeze");
        CHECK(Player(a) && Player(a)->characterCreated && P::Capable(a));
        CHECK(probe(a));
        const uint64_t resets = P::Dev().episodeResets, started = P::PortalsStarted();
        UsePortal(a);
        P::Pump();  // the request only (StartPortal runs inside the handler)
        CHECK(P::PortalsStarted() == started + 1);
        CHECK(P::Dev().episodeResets == resets + 1);
        CHECK(P::Lag()->Find(a) == nullptr);
        P::Settle(8);  // the issue completes: the default hook sends S2C1036 and closes the session
        P::net().InjectDisconnect(a);
        P::Settle(8);
    }

    // (2) Abort back to game: frozen in Requested (a pending save), then the run aborts (ingress lost) -> unfrozen.
    {
        const uint32_t c = JoinPortal("rttabort");
        CHECK(Player(c) && P::Capable(c));
        CHECK(probe(c));
        const ServerProbeWire::Bytes preFreezePong = PongOf(last(c));
        P::SaveNow(c);  // keeps the run in Requested
        const uint64_t resets = P::Dev().episodeResets, failed = P::PortalsFailed();
        UsePortal(c);
        P::Pump();
        CHECK(P::Frozen().count(c) == 1);
        CHECK(P::Dev().episodeResets == resets + 1 && P::Lag()->Find(c) == nullptr);  // freeze reset
        // Seed an RTT entry while frozen (Tick skips frozen sessions) so the abort's reset is observable.
        P::Lag()->MaybePing(c, P::Gen(c), capture);
        CHECK(P::Lag()->Find(c) && P::Lag()->Find(c)->HasPending());
        const ServerProbeWire::Bytes frozenPong = PongOf(last(c));
        P::net().GetSession(c)->ingress = net::IngressSecurity::Plaintext;
        P::Pump();  // PumpIngress -> PumpPortals: Requested + ingress not attested -> abort -> ApplyPortalFailure(same session)
        CHECK(P::PortalsFailed() == failed + 1);
        CHECK(P::Frozen().count(c) == 0 && Player(c) && Player(c)->characterCreated);
        CHECK(P::Dev().episodeResets == resets + 2);
        CHECK(P::Lag()->Find(c) == nullptr);

        // Stale pong after a new probe: reset, a new probe pending, then the OLD (nonce, seq) pong arrives.
        CHECK(probe(c));
        auto& cnt = P::Lag()->Counters();
        for (const ServerProbeWire::Bytes* old : { &frozenPong, &preFreezePong }) {
            const uint64_t matched = cnt.pongsMatched;
            Send59(c, *old);
            P::Settle();
            CHECK(cnt.pongsMatched == matched);
            CHECK(P::Lag()->Find(c) && P::Lag()->Find(c)->HasPending() && !P::Lag()->Find(c)->HasSample());
        }
        // The current probe's pong still samples (the stale ones did not consume it).
        const uint64_t matched = cnt.pongsMatched;
        Send59(c, PongOf(last(c)));
        P::Settle();
        CHECK(cnt.pongsMatched == matched + 1 && P::Lag()->Find(c) && P::Lag()->Find(c)->HasSample());
        P::net().InjectDisconnect(c);
        P::Settle(8);
    }

    // (3) Destination transfer enter: claim + finalize a ticket for this map -> OnTransferEntryReply admission.
    {
        const uint32_t d0 = JoinPortal("rttdest");
        const int64_t cid = Player(d0) ? Player(d0)->characterDbId : 0;
        CHECK(cid != 0);
        P::net().InjectDisconnect(d0);
        P::Settle(8);  // logout save + lease release
        persist::TransferId tid{};
        std::array<uint8_t, 32> secret{};
        CHECK(SqlSetMap(db, cid, 2));  // source map 2 -> ticket destination map 1 (this process)
        CHECK(SideIssueHere(db, cid, tid, secret));
        const uint32_t t = P::net().Connect(DFP::kClientBuild);
        P::net().GetSession(t)->ingress = net::IngressSecurity::FrontendTlsAttested;
        P::Settle(1);
        Send55(t, CapsBody(CFC::ServerProbeRtt));
        P::Settle(1);
        std::array<uint8_t, 16> attempt{};
        attempt.fill(3);
        attempt[0] = 0xA7;
        size_t mark = g_net.Mark();
        C2S_ClaimTransfer cl{};
        std::memcpy(cl.ticket, secret.data(), 32);
        std::memcpy(cl.attemptId, attempt.data(), 16);
        P::net().Inject(t, PacketType::C2S_ClaimTransfer, cl);
        P::Settle();
        CHECK(TransferStatusSince(mark, t) == (int)TransferStatus::Claimed);
        CHECK(!Player(t));
        // Seed an RTT entry on the claimed (pre-world) session so the admission reset is observable.
        P::Lag()->MaybePing(t, P::Gen(t), capture);
        CHECK(P::Lag()->Find(t) && P::Lag()->Find(t)->HasPending());
        const ServerProbeWire::Bytes preEntryPong = PongOf(last(t));
        const uint64_t resets = P::Dev().episodeResets, entered = P::TransfersEntered();
        mark = g_net.Mark();
        C2S_FinalizeTransfer fin{};
        std::memcpy(fin.transferId, tid.data(), 16);
        std::memcpy(fin.attemptId, attempt.data(), 16);
        P::net().Inject(t, PacketType::C2S_FinalizeTransfer, fin);
        P::Settle();
        CHECK(TransferStatusSince(mark, t) == (int)TransferStatus::Complete);
        CHECK(Player(t) && Player(t)->characterCreated && Player(t)->characterDbId == cid);
        CHECK(P::TransfersEntered() == entered + 1);
        CHECK(P::Dev().episodeResets == resets + 1);
        CHECK(P::Lag()->Find(t) == nullptr);
        // New episode probe; the pre-entry pong is stale and must not sample it.
        CHECK(probe(t));
        auto& cnt = P::Lag()->Counters();
        const uint64_t matched = cnt.pongsMatched;
        Send59(t, preEntryPong);
        P::Settle();
        CHECK(cnt.pongsMatched == matched && P::Lag()->Find(t) && P::Lag()->Find(t)->HasPending() && !P::Lag()->Find(t)->HasSample());
        // followup1: positive destination path. The current probe's pong samples exactly once (the stale one did not
        // consume it); a duplicate of that same pong does not sample a second time.
        const ServerProbeWire::Bytes currentPong = PongOf(last(t));
        Send59(t, currentPong);
        P::Settle();
        CHECK(cnt.pongsMatched == matched + 1);
        CHECK(P::Lag()->Find(t) && P::Lag()->Find(t)->HasSample() && !P::Lag()->Find(t)->HasPending());
        Send59(t, currentPong);
        P::Settle();
        CHECK(cnt.pongsMatched == matched + 1);
        std::memset(secret.data(), 0, secret.size());
        P::net().InjectDisconnect(t);
        P::Settle(8);
    }
    P::Sink(nullptr);
}

// F1 (followup1): Hello(1,3) + cap55 + Login without CreateCharacter is pre-world: no S2C 1060 during a bounded
// window (12 ticks x 500 ms = 6 s > the 4.5 s counterexample window), production sink installed. A pending probe
// context seeded before entry is retired by the first world entry; after entry the production Tick issues a probe.
static void PreworldSilence()
{
    P::Injected(LagCompMode::Probe);
    P::ProductionSink();
    const uint32_t s = P::net().Connect(DFP::kClientBuild);
    P::Settle(1);
    Send55(s, CapsBody(CFC::ServerProbeRtt));
    P::Settle(1);
    Register(s, "f1pre");
    P::Settle();
    Login(s, "f1pre");
    P::Settle();
    CHECK(Player(s) != nullptr && !Player(s)->characterCreated);  // logged in, not in a world
    CHECK(P::Capable(s));  // latch allows RTT: only the world eligibility withholds the probe
    const size_t mark = g_net.Mark();
    const uint64_t sentBefore = P::Lag()->Counters().pingsSent;
    const uint64_t refusedBefore = P::Lag()->Counters().pingsRefused;
    for (int i = 0; i < 12; ++i) { g_clock += 500; P::Tick(); P::Settle(1); }
    std::printf("F1 preworld: pings=%zu\n", PingsSince(mark, s));
    CHECK(PingsSince(mark, s) == 0);
    CHECK(P::Lag()->Counters().pingsSent == sentBefore);
    CHECK(P::Lag()->Counters().pingsRefused == refusedBefore);  // Tick never even attempted an issue
    CHECK(P::Lag()->Find(s) == nullptr || !P::Lag()->Find(s)->HasPending());
    // The sink itself refuses a pre-world session (direct issue bypassing Tick): no frame, probe never armed.
    const size_t m2 = g_net.Mark();
    P::Lag()->MaybePing(s, P::Gen(s), [](uint32_t sid, const ServerProbeWire::Bytes& b) { return P::SendPing(sid, b); });
    CHECK(PingsSince(m2, s) == 0);
    CHECK(P::Lag()->Find(s) == nullptr || !P::Lag()->Find(s)->HasPending());
    // Seed a pre-entry probe context (capture sink) so the entry retirement is observable.
    g_clock += 10000;  // past the refused attempt's interval
    P::Lag()->MaybePing(s, P::Gen(s), [](uint32_t, const ServerProbeWire::Bytes&) { return true; });
    CHECK(P::Lag()->Find(s) && P::Lag()->Find(s)->HasPending());
    const uint64_t resets = P::Dev().episodeResets;
    Create(s, "f1pre");
    P::Settle();
    CHECK(Player(s) && Player(s)->characterCreated);
    CHECK(P::Lag()->Find(s) == nullptr);  // retired at world entry
    CHECK(P::Dev().episodeResets == resets + 1);
    // Positive: after entry the production Tick issues exactly one 1060.
    g_clock += 10000;
    const size_t m3 = g_net.Mark();
    P::Tick();
    CHECK(PingsSince(m3, s) == 1 && P::Lag()->Find(s) && P::Lag()->Find(s)->HasPending());
    P::Sink(nullptr);
    P::net().InjectDisconnect(s);
    P::Settle(8);
}

// followup1 build3 (policy main_root_policy_20261230.build3): an exact dev3 session privately uses the baseline Build2
// payload widths only; build 2 and build 1 are unchanged; party reward stays OFF for dev3.
static uint8_t PartyReadySince(size_t mark, uint32_t sid)  // body[0] of the S2C1055 sent to sid (0xff = none)
{
    for (auto& e : g_net.Since(mark))
        if (e.kind == NetEvent::Kind::Packet && e.session == sid && e.type == PacketType::S2C_PartyRewardReady)
            return e.payload.empty() ? 0xfe : e.payload[0];
    return 0xff;
}
static void Build3Widths()
{
    const uint32_t d3 = Join("b3dev", DFP::kClientBuild);
    const uint32_t b2 = Join("b3build2", ClientReleaseRules::kClientBuildId);
    CHECK(Player(d3) && Player(b2));
    // build 2: unchanged (accepted build 2, wide widths, party-reward input 2).
    CHECK(P::Accepted(b2) == GameplayV2Wire::Build);
    CHECK(P::Widths(b2));
    {
        const auto c = P::Exp16Ctx(b2);
        CHECK(c.helloAccepted && c.acceptedBuild == GameplayV2Wire::Build && GameplayV2Wire::Supports(c.acceptedBuild));
    }
    // exact dev3: accepted build stays 3 (HelloResult / party gate input), widths are the Build2 widths.
    CHECK(P::Accepted(d3) == DFP::kClientBuild);
    CHECK(P::Widths(d3));
    {
        const auto c = P::Exp16Ctx(d3);
        CHECK(c.helloAccepted && c.acceptedBuild == GameplayV2Wire::Build && GameplayV2Wire::Supports(c.acceptedBuild));
        GameplayV2Wire::ExpBytes eb{};
        GameplayV2Wire::ExpUpdate ev{};
        ev.current = 5; ev.required = 10; ev.level = 1;
        CHECK(GameplayV2Wire::EncodeExp(c.acceptedBuild, ev, eb));  // the wide 1050 body encodes for dev3
    }
    // dev3 never gets party reward: the 1054 hint context (acceptedBuild = AcceptedClientBuild) is refused, and C2S52
    // with feedback + awards forced on yields no Ready(1) for dev3 while build 2 does.
    {
        PartyRewardFeedbackWire::Context pc;
        pc.schema = 17; pc.negotiatedVersion = PartyRewardFeedbackWire::Version; pc.current = pc.live = pc.entered = true;
        pc.acceptedBuild = P::Accepted(d3);
        CHECK(!PartyRewardFeedbackWire::Allowed(pc));
        pc.acceptedBuild = P::Accepted(b2);
        CHECK(PartyRewardFeedbackWire::Allowed(pc));
    }
    const bool awards = P::PartyAwards(), feedback = P::PartyRewardFeedback();
    P::PartyAwards() = true;
    P::PartyRewardFeedback() = true;
    const uint8_t req[2] = { (uint8_t)PartyRewardFeedbackWire::Version, 0 };
    size_t mark = g_net.Mark();
    P::net().InjectRaw(d3, (uint16_t)PacketType::C2S_PartyRewardCapabilities, req, sizeof(req));
    P::Settle();
    const uint8_t r3 = PartyReadySince(mark, d3);
    std::printf("build3: dev3 C2S52 -> 1055 body[0]=%u\n", (unsigned)r3);
    CHECK(r3 != 1);
    mark = g_net.Mark();
    P::net().InjectRaw(b2, (uint16_t)PacketType::C2S_PartyRewardCapabilities, req, sizeof(req));
    P::Settle();
    CHECK(PartyReadySince(mark, b2) == 1);
    P::PartyAwards() = awards;
    P::PartyRewardFeedback() = feedback;
    // build 1 (and build 4): not accepted by this build-2 server -> no widths, no accepted Hello, unchanged.
    for (const uint32_t build : { 1u, DFP::kClientBuild + 1 }) {
        mark = g_net.Mark();
        const uint32_t s1 = P::net().Connect(build);
        P::Settle();
        CHECK(HelloResultSince(mark, s1) == (uint8_t)ClientHelloResultCode::UpdateRequired);
        CHECK(!P::Widths(s1) && P::Accepted(s1) == 0);
        if (P::net().GetSession(s1)) {
            const auto c = P::Exp16Ctx(s1);
            CHECK(!c.helloAccepted && c.acceptedBuild == 0);
        }
        P::net().InjectDisconnect(s1);
        P::Settle();
    }
    P::net().InjectDisconnect(d3);
    P::net().InjectDisconnect(b2);
    P::Settle(8);
}

static void ProfileOffRegression()
{
    P::Profile() = DFP::Profile::Disabled;
    P::InitLag(LagCompMode::Probe);
    CHECK(!P::HasSink());  // no production 1060 sink without the profile
    const size_t mark = g_net.Mark();
    const uint32_t h3 = P::net().Connect(DFP::kClientBuild);
    P::Settle();
    CHECK(HelloResultSince(mark, h3) == (uint8_t)ClientHelloResultCode::UpdateRequired);
    CHECK(!P::Widths(h3));  // build3: profile off -> no dev3 session, no Build2 widths
    P::net().InjectDisconnect(h3);
    P::Settle();
    const uint32_t e = Join("rttoff", ClientReleaseRules::kClientBuildId);
    CHECK(Player(e) != nullptr);
    const auto stats = P::Dev();
    const CFC::Body caps = CapsBody(CFC::ServerProbeRtt);
    const uint8_t twelve[12] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 };
    const std::vector<Ev> unknown = RawEvents(e, 9999, twelve, sizeof(twelve));
    CHECK(SameEvents(unknown, RawEvents(e, CFC::kOpcode, caps.data(), caps.size())));
    CHECK(SameEvents(unknown, RawEvents(e, ServerProbeWire::kPongOpcode, twelve, sizeof(twelve))));
    CHECK(SameEvents(unknown, RawEvents(e, ServerProbeWire::kPingOpcode, twelve, sizeof(twelve))));
    CHECK(P::CapsState(e) == FeatureCaps::State::Undeclared);
    CHECK(P::Dev().caps55Routed == stats.caps55Routed && P::Dev().caps55Refused == stats.caps55Refused &&
          P::Dev().pongsDispatched == stats.pongsDispatched && P::Dev().pongsRefused == stats.pongsRefused);
    for (int i = 0; i < 3; ++i) P::Tick();
    CHECK(P::Lag()->Counters().pingsSent == 0);
    P::net().InjectDisconnect(e);
    P::Settle();
    P::InitLag(LagCompMode::Off);
}

int main(int argc, char** argv)
{
    if (argc < 2) { std::printf("usage: gameserver_rtt_dispatch_tests <scratch dir>\n"); return 2; }
    std::string db = std::string(argv[1]) + "/gameserver_rtt_dispatch";
#if defined(RTTDISP_MUTANT_CAPS_AFTER_GUARDS)
    db += "_m1";
#elif defined(RTTDISP_MUTANT_PONG_IGNORES_FROZEN)
    db += "_m2";
#elif defined(RTTDISP_MUTANT_NO_EPISODE_FORGET)
    db += "_m3";
#elif defined(RTTDISP_MUTANT_HELLO_BUILD_GE)
    db += "_m4";
#elif defined(BUILD3_MUTANT_HELPER_IGNORES_DEV3)
    db += "_m5";
#elif defined(F1_MUTANT_TICK_IGNORES_ELIGIBILITY)
    db += "_m6";
#endif
    db += ".db";
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    const std::string table = std::string(argv[1]) + "/gameserver_rtt_dispatch_portals.txt";
    { std::ofstream f(table, std::ios::binary); f << kPortalTable; }
    if (!P::Start(db, table)) { std::printf("FAIL: Initialize failed\n"); return 1; }
    HelloTuples();
    CoalescedHelloCapsLogin();
    InvalidCapsSoftDisable();
    PongAuthorization();
    PortalEpisodeResets(db);
    Build3Widths();
    PreworldSilence();
    ProfileOffRegression();
    P::Shutdown();
    std::printf("gameserver_rtt_dispatch_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
