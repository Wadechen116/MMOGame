// --lag-comp wiring in GameServer (owner: Claude). Usage: gameserver_lag_comp_tests <scratch dir>
// Proves: (A) off = no LagCompManager, range decisions equal the unwired formula bit for bit and the C2S 59 frame is
// handled exactly like an unknown opcode (same outbound events as probe/on, where it is also not dispatched: the probe
// opcodes are not in the release Protocol.h); (B) probe mode with an injected clock: pings only via a successful sink
// enqueue, RTT matching, mismatch/duplicate/expiry/refusal counters, bounded nonce draws, generation reset, no
// compensation; (C) on mode: player->monster basic/skill range widened by at most the caps (0.5 / 0.75), monster->
// player and pickup get 0, teleport clears vTarget. Built a second time with RTT_PROBE_MUTANT_NO_CAP: must FAIL.
// Real GameServer + SQLite with the in-process fake transport of gameserver_collision_shadow_tests (copied).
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

using namespace mmo;
using RttProbe::AttackKind;
using RttProbe::LagCompMode;
using RttProbe::PongResult;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); std::fflush(stdout); } } while (0)

using ActionCodeT = mmo::motion::ActionResultCode;
static uint64_t g_clock = 1000000;  // injected monotonic ms
static uint64_t g_rngNext = 0x1234;  // injected nonce source (0 = broken RNG)
static bool g_rngBroken = false;

struct GameServerTestPeer {
    static GameServer& gs() { return GameServer::GetInstance(); }
    static NetworkManager& net() { return NetworkManager::GetInstance(); }
    static GameServer::Options Opt(const std::string& db)
    {
        GameServer::Options o;
        o.allowUnpinnedCapsForTest = true;
        o.dbPath = db;
        o.kdfIterations = 1000;
        o.monsters = 2;
        o.seed = 7;
        o.nodeId = 1;
        o.bootId = 0x567a;
        return o;  // lagCompMode left at its default: must be Off
    }
    static bool Start(const std::string& db) { return gs().Initialize(Opt(db)); }
    static void Pump() { gs().PumpIngress(); }
    static void Settle(int rounds = 4)
    {
        for (int i = 0; i < rounds; i++) { Pump(); gs().persistence->Flush(); }
        Pump();
    }
    static void Shutdown() { gs().ShutdownGracefully(); }
    static void SetMode(LagCompMode m) { gs().InitLagComp(m); }
    // Same as InitLagComp but with the injected clock / RNG.
    static void SetInjected(LagCompMode m)
    {
        gs().InitLagComp(LagCompMode::Off);
        gs().lagComp = std::make_unique<RttProbe::LagCompManager>(m, [] { return g_clock; },
            [] { return g_rngBroken ? (uint64_t)0 : g_rngNext++; });
    }
    static RttProbe::LagCompManager* Lag() { return gs().lagComp.get(); }
    static void Sink(RttProbe::LagCompManager::PingSink s) { gs().lagCompPingSink = std::move(s); }
    static void Tick() { gs().LagCompTick(); }
    static PongResult Pong(uint32_t sid, const void* b, size_t n) { return gs().LagCompOnPong(sid, b, n); }
    static uint64_t& Gen(uint32_t sid) { return gs().sessionGenerations[sid]; }
    static ActionCodeT Attack(uint32_t sid, uint32_t mid);
    static ActionCodeT Skill(uint32_t sid, uint32_t skillId, uint32_t mid);
    static double Extra(uint32_t sid, AttackKind k, uint32_t mid) { return gs().LagCompExtra(sid, k, mid); }
    static double Speed(uint32_t mid) { return gs().LagCompMonsterSpeed(mid); }
    static void Emit() { gs().EmitMetrics(mmo::platform::NowMs()); }
    static bool HasSink() { return (bool)gs().lagCompPingSink; }
    static bool Caps(uint32_t sid, uint32_t features, uint8_t version = 1)
    {
        ClientFeatureCapabilities::Body b{};
        ClientFeatureCapabilities::Encode(ClientFeatureCapabilities::Declaration{ features }, b);
        b[0] = version;
        return gs().LagCompOnFeatureCaps(sid, b.data(), b.size());
    }
    static bool Capable(uint32_t sid) { return gs().LagCompCapable(sid); }
    static bool Accept55() { return gs().AcceptFeatureCaps55(); }
    static void Undeclare(uint32_t sid) { gs().featureCaps.ResetSession(sid); }
    static const auto& CapsStats() { return gs().featureCaps.GetStats(); }
    static std::optional<FeatureCaps::Ingress> Caps55(uint32_t sid, bool matched, const void* b, size_t n)
    {
        return gs().OnFeatureCaps55(sid, matched, b, n);
    }
    static bool Forbidden(uint32_t sid) { return gs().FeatureCapsForbidden(sid); }
    static bool Allows(uint32_t sid, uint32_t f) { return gs().FeatureCapsAllows(sid, f); }
};
ActionCodeT GameServerTestPeer::Attack(uint32_t sid, uint32_t mid)
{
    PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(sid);
    p->lastAttackTime = 0;
    return gs().CheckAttack(*p, mid).code;
}
ActionCodeT GameServerTestPeer::Skill(uint32_t sid, uint32_t skillId, uint32_t mid)
{
    PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(sid);
    for (auto& s : p->skills) s.lastUsedTime = 0;
    p->mp = 100000;
    return gs().CheckSkill(*p, skillId, mid).code;
}
using P = GameServerTestPeer;

static PlayerEntity* Player(uint32_t sid) { return PlayerManager::GetInstance().GetPlayer(sid); }

static uint32_t Join(const char* user)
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
    mmo::platform::CopyStr(cc.name, user);
    cc.characterClass = (uint8_t)CharacterClass::Warrior;
    P::net().Inject(sid, PacketType::C2S_CreateCharacter, cc);
    P::Settle();
    return sid;
}

static MonsterEntity* FirstMonster()
{
    auto& ms = MonsterManager::GetInstance().GetMonsters();
    for (auto& m : ms) if (m.isAlive) return &m;
    return nullptr;
}
static void PlaceWest(uint32_t sid, const MonsterEntity& m, float d)
{
    Player(sid)->x = m.x - d;
    Player(sid)->y = m.y;
}
static uint32_t DamageSkill(uint32_t sid, float& range)
{
    for (const auto& s : ItemDatabase::GetInstance().GetClassSkills(CharacterClass::Warrior))
        if (s.type == (uint8_t)SkillType::Attack || s.type == (uint8_t)SkillType::Ultimate)
            for (const auto& own : Player(sid)->skills)
                if (own.skillId == s.id) { range = s.range; return s.id; }
    return 0;
}

// Range decision grid around the edge for attack and skill: codes only.
static std::vector<int> Grid(uint32_t sid, const MonsterEntity& m, uint32_t skillId, float skillRange)
{
    std::vector<int> out;
    for (int i = -12; i <= 24; ++i) {
        const float off = (float)i * 0.05f;
        PlaceWest(sid, m, ATTACK_RANGE + 1.0f + off);
        out.push_back((int)P::Attack(sid, m.id));
        PlaceWest(sid, m, skillRange + off);
        out.push_back((int)P::Skill(sid, skillId, m.id));
    }
    return out;
}
// The unwired formula (pre-change GameServer.h), same float arithmetic.
static std::vector<int> ReferenceGrid(uint32_t sid, const MonsterEntity& m, float skillRange)
{
    std::vector<int> out;
    for (int i = -12; i <= 24; ++i) {
        const float off = (float)i * 0.05f;
        PlaceWest(sid, m, ATTACK_RANGE + 1.0f + off);
        float dx = m.x - Player(sid)->x, dy = m.y - Player(sid)->y;
        out.push_back(sqrt(dx * dx + dy * dy) > ATTACK_RANGE + 1.0f ? (int)ActionCodeT::Range : (int)ActionCodeT::Ok);
        PlaceWest(sid, m, skillRange + off);
        dx = m.x - Player(sid)->x; dy = m.y - Player(sid)->y;
        out.push_back(sqrt(dx * dx + dy * dy) > skillRange ? (int)ActionCodeT::Range : (int)ActionCodeT::Ok);
    }
    return out;
}

struct Ev { int kind; uint16_t type; std::vector<char> payload; };
static std::vector<Ev> Probe59(uint32_t sid)
{
    const size_t mark = g_net.Mark();
    const uint8_t body[12] = { 1, 2, 3, 4, 5, 6, 7, 8, 0, 0, 0, 0 };
    P::net().InjectRaw(sid, ServerProbeWire::kPongOpcode, body, sizeof(body));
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

static void Run()
{
    static_assert(!RttProbe::kProbeOpcodesInReleaseProtocol, "probe opcodes are not in the release Protocol.h");
    const uint32_t a = Join("lagcompa");
    CHECK(Player(a) != nullptr);
    if (!Player(a)) return;
    CHECK(Player(a)->sessionId == a);
    MonsterEntity* m = FirstMonster();
    CHECK(m != nullptr);
    if (!m) return;
    float skillRange = 0;
    const uint32_t skillId = DamageSkill(a, skillRange);
    CHECK(skillId != 0 && skillRange > 0);
    std::printf("monster %u at (%.2f,%.2f) skill %u range %.2f\n", m->id, m->x, m->y, skillId, skillRange);

    // ---------------- (A) off: default, not constructed, decisions == unwired formula ----------------
    CHECK(P::Lag() == nullptr);  // Options default is Off
    CHECK(!P::HasSink());        // production sink is the stub
    CHECK(!P::Accept55());  // C2S 55 acceptance waits for the paired release profile
    CHECK(P::Caps(a, ClientFeatureCapabilities::ServerProbeRtt) && !P::Capable(a));  // off: stored by the central owner, RTT never capable
    const std::vector<int> ref = ReferenceGrid(a, *m, skillRange);
    const std::vector<int> off = Grid(a, *m, skillId, skillRange);
    CHECK(off == ref);
    CHECK(std::count(off.begin(), off.end(), (int)ActionCodeT::Ok) > 0 &&
          std::count(off.begin(), off.end(), (int)ActionCodeT::Range) > 0);
    CHECK(P::Pong(a, "x", 1) == PongResult::NoPending);
    P::Tick();  // not reached by SimulationTick in off, harmless if called: no manager
    const uint32_t offProbe = Join("lagcompoff59");
    const std::vector<Ev> offEv = Probe59(offProbe);

    // probe mode, production clock + stub sink: wire and decisions unchanged, TryIssuePing never called
    P::SetMode(LagCompMode::Probe);
    CHECK(P::Lag() != nullptr && P::Lag()->Mode() == LagCompMode::Probe);
    for (int i = 0; i < 5; ++i) P::Tick();
    CHECK(P::Lag()->Counters().pingsSent == 0 && P::Lag()->Find(a) == nullptr);
    CHECK(Grid(a, *m, skillId, skillRange) == ref);
    const uint32_t probeProbe = Join("lagcomppr59");
    const std::vector<Ev> probeEv = Probe59(probeProbe);
    CHECK(SameEvents(offEv, probeEv));  // C2S 59 = unknown opcode in off and probe alike
    std::printf("C2S 59 as unknown opcode: %zu events (off) vs %zu (probe)\n", offEv.size(), probeEv.size());
    P::SetMode(LagCompMode::On);  // on with stub sink: no sample -> no compensation, still identical
    CHECK(Grid(a, *m, skillId, skillRange) == ref);
    const uint32_t onProbe = Join("lagcompon59");
    CHECK(SameEvents(offEv, Probe59(onProbe)));
    P::SetMode(LagCompMode::Off);
    CHECK(P::Lag() == nullptr);
    for (uint32_t sid : { offProbe, probeProbe, onProbe }) P::net().InjectDisconnect(sid);
    P::Settle();

    // ---------------- (B) probe mode, injected clock ----------------
    P::SetInjected(LagCompMode::Probe);
    std::vector<ServerProbeWire::Bytes> sent;
    bool sinkOk = true;
    P::Sink([&](uint32_t sid, const ServerProbeWire::Bytes& b) { if (sid != a) return true; if (!sinkOk) return false; sent.push_back(b); return true; });
    auto& c = P::Lag()->Counters();
    P::Tick();  // capability gate stub = false: no ping even with a working sink, counted as unsupported
    CHECK(sent.empty() && c.pingsSent == 0 && c.unsupportedSessions == 1 && P::Lag()->Find(a) == nullptr);
    CHECK(P::Caps(a, 0) && !P::Capable(a));  // mask 0: declared, supports nothing
    P::Tick();
    CHECK(sent.empty() && c.unsupportedSessions == 1);
    CHECK(!P::Caps(a, ClientFeatureCapabilities::ServerProbeRtt) && !P::Capable(a));  // changed mask = conflict
    CHECK(P::CapsStats().conflicts == 1);
    P::Undeclare(a);
    CHECK(!P::Caps(a, ClientFeatureCapabilities::ServerProbeRtt, 2) && P::CapsStats().conflicts == 2);  // bad version
    P::Undeclare(a);
    CHECK(P::Caps(a, ClientFeatureCapabilities::ServerProbeRtt | ClientFeatureCapabilities::DungeonV1) && P::Capable(a));
    P::Tick();
    CHECK(sent.size() == 1 && c.unsupportedSessions == 0);
    ServerProbeWire::Ping ping;
    CHECK(!sent.empty() && ServerProbeWire::DecodePing(sent.back().data(), sent.back().size(), ping));
    const RttProbe::RttProbeState* st = P::Lag()->Find(a);
    CHECK(st && st->HasPending());
    P::Tick();  // pending: no second ping
    CHECK(sent.size() == 1);
    g_clock += 80;
    ServerProbeWire::Pong pong{ ping.nonce, ping.seq };
    ServerProbeWire::Pong bad{ ping.nonce ^ 1, ping.seq };
    ServerProbeWire::Bytes pb, bb;
    CHECK(ServerProbeWire::EncodePong(pong, pb) && ServerProbeWire::EncodePong(bad, bb));
    CHECK(P::Pong(a, bb.data(), bb.size()) == PongResult::NonceMismatch);
    CHECK(P::Pong(a, pb.data(), 11) == PongResult::NonceMismatch);  // malformed size: decode clears, discarded
    CHECK(P::Pong(a, pb.data(), pb.size()) == PongResult::Accepted);
    CHECK(P::Pong(a, pb.data(), pb.size()) == PongResult::NoPending);  // consumed once
    CHECK(st->HasSample() && st->RttCompMs() == 80.0);
    CHECK(P::Caps(a, ClientFeatureCapabilities::ServerProbeRtt | ClientFeatureCapabilities::DungeonV1));  // identical
    CHECK(P::CapsStats().duplicates == 1 && P::Lag()->Find(a) == st && st->HasSample() && P::Capable(a));
    CHECK(c.pongsMatched == 1 && c.pongsMismatched == 3);
    CHECK(P::Extra(a, AttackKind::BasicAttack, m->id) == 0.0);  // probe: never applied
    // interval: nothing before 2 s, then a fresh ping; it expires after 5 s
    g_clock += 1000;
    P::Tick();
    CHECK(sent.size() == 1);
    g_clock += 1000;
    P::Tick();
    CHECK(sent.size() == 2 && st->HasPending());
    g_clock += 5000;
    P::Tick();  // expired pending dropped, a new one issued
    CHECK(c.pongsExpired == 1 && sent.size() == 3);
    // outbox refusal: issued ping cancelled, never pending
    g_clock += 6000;
    sinkOk = false;
    P::Tick();
    CHECK(c.pingsRefused == 1 && !st->HasPending());
    sinkOk = true;
    // broken RNG: bounded draws, refused, returns at once (no stall)
    g_rngBroken = true;
    g_clock += 6000;
    const size_t before = sent.size();
    P::Tick();
    CHECK(sent.size() == before && !st->HasPending());
    g_rngBroken = false;
    P::Tick();
    CHECK(sent.size() == before + 1);
    // generation change: pending probe and filter discarded; old-generation pong never sampled
    CHECK(ServerProbeWire::DecodePing(sent.back().data(), sent.back().size(), ping));
    ServerProbeWire::Pong old{ ping.nonce, ping.seq };
    ServerProbeWire::Bytes ob;
    CHECK(ServerProbeWire::EncodePong(old, ob));
    const uint64_t oldGen = P::Gen(a);
    P::Gen(a) = oldGen + 1000;
    CHECK(P::Pong(a, ob.data(), ob.size()) == PongResult::WrongGeneration);
    CHECK(!P::Capable(a));  // fresh session generation: declaration latch starts undeclared
    CHECK(P::Caps(a, ClientFeatureCapabilities::ServerProbeRtt | ClientFeatureCapabilities::DungeonV1));
    P::Tick();
    st = P::Lag()->Find(a);
    CHECK(st && !st->HasSample() && st->Generation() == (uint32_t)(oldGen + 1000));
    P::Gen(a) = oldGen;
    CHECK(P::Caps(a, ClientFeatureCapabilities::ServerProbeRtt | ClientFeatureCapabilities::DungeonV1));
    CHECK(c.pingsSent == sent.size());
    {   // central C2S 55 latch through GameServer: framing rejections untouched, conflict soft-disables + cancels RTT
        g_clock += 10000;
        P::Tick();
        CHECK(P::Lag()->Find(a) && P::Lag()->Find(a)->HasPending() && P::Capable(a));
        const uint32_t both = ClientFeatureCapabilities::ServerProbeRtt | ClientFeatureCapabilities::DungeonV1;
        ClientFeatureCapabilities::Body same{}, changed{};
        CHECK(ClientFeatureCapabilities::Encode({ both }, same));
        CHECK(ClientFeatureCapabilities::Encode({ ClientFeatureCapabilities::ServerProbeRtt }, changed));
        const auto stats0 = P::CapsStats();
        CHECK(!P::Caps55(a, true, changed.data(), 4));       // structurally wrong length: framing rejection
        CHECK(!P::Caps55(a, false, changed.data(), 5));      // profile not matched: framing rejection
        CHECK(P::CapsStats().conflicts == stats0.conflicts && P::Capable(a) && P::Lag()->Find(a)->HasPending());
        CHECK(P::Caps55(a, true, same.data(), 5) == FeatureCaps::Ingress::Duplicate && P::Lag()->Find(a)->HasPending());
        CHECK(P::Allows(a, ClientFeatureCapabilities::DungeonV1) && !P::Forbidden(a));
        CHECK(P::Caps55(a, true, changed.data(), 5) == FeatureCaps::Ingress::ConflictNow);
        CHECK(P::Lag()->Find(a) == nullptr && P::Forbidden(a) && !P::Capable(a));  // pending + filter cancelled
        CHECK(!P::Allows(a, ClientFeatureCapabilities::DungeonV1) && P::CapsStats().conflicts == stats0.conflicts + 1);
        const size_t n = sent.size();
        g_clock += 10000;
        P::Tick();
        CHECK(sent.size() == n && P::Lag()->Find(a) == nullptr);  // no ping while forbidden
        CHECK(P::Caps55(a, true, same.data(), 5) == FeatureCaps::Ingress::ConflictRepeat && P::Forbidden(a));
        CHECK(P::CapsStats().conflicts == stats0.conflicts + 1 && P::CapsStats().conflictRepeats == stats0.conflictRepeats + 1);
        P::Gen(a) = oldGen + 77;  // fresh session generation: latch starts undeclared
        CHECK(!P::Forbidden(a) && !P::Capable(a));
        CHECK(P::Caps55(a, true, same.data(), 5) == FeatureCaps::Ingress::Committed && P::Capable(a));
        P::Gen(a) = oldGen;
    }
    std::printf("probe counters: %s\n", c.Json(LagCompMode::Probe, P::Lag()->Sessions()).c_str());
    P::Emit();

    // ---------------- (C) on mode, caps ----------------
    P::SetInjected(LagCompMode::On);
    CHECK(P::Caps(a, ClientFeatureCapabilities::ServerProbeRtt) && P::Capable(a));  // mode switch cleared declarations
    auto sampleRtt = [&](uint64_t rttMs) {
        g_clock += 10000;
        const size_t n = sent.size();
        P::Tick();
        CHECK(sent.size() == n + 1);
        ServerProbeWire::Ping pg;
        CHECK(ServerProbeWire::DecodePing(sent.back().data(), sent.back().size(), pg));
        ServerProbeWire::Bytes rb;
        CHECK(ServerProbeWire::EncodePong(ServerProbeWire::Pong{ pg.nonce, pg.seq }, rb));
        g_clock += rttMs;
        CHECK(P::Pong(a, rb.data(), rb.size()) == PongResult::Accepted);
    };
    sampleRtt(1000);  // far above the 300 ms cap
    CHECK(P::Lag()->Find(a)->RttCompMs() == 1000.0);
    // no monster motion yet: vTarget 0 -> extra 0 -> unwired decisions
    CHECK(P::Speed(m->id) == 0.0);
    CHECK(Grid(a, *m, skillId, skillRange) == ref);
    // monster at chase speed (0.1 tile/tick at 30 Hz = 3 tiles/s) for 16 ticks
    P::Sink(nullptr);
    for (int i = 0; i < 16; ++i) { m->x += 0.1f; P::Tick(); }
    // hitevent lane: the estimate is capped at MONSTER_CHASE_SPEED (now 2.0, below the 3.0 tiles/s fed here)
    CHECK(std::fabs(P::Speed(m->id) - (double)MonsterManager::MONSTER_CHASE_SPEED) < 1e-3);
    const double eb = P::Extra(a, AttackKind::BasicAttack, m->id), es = P::Extra(a, AttackKind::Skill, m->id);
    std::printf("on: vTarget %.4f extra basic %.4f skill %.4f\n", P::Speed(m->id), eb, es);
    P::Undeclare(a);  // undeclared client: compensation 0, counted
    CHECK(P::Extra(a, AttackKind::BasicAttack, m->id) == 0.0 && P::Lag()->Counters().compUnsupported == 1);
    CHECK(P::Caps(a, ClientFeatureCapabilities::ServerProbeRtt) && P::Capable(a));
    CHECK(eb == 0.5 && es == 0.75);  // capped (uncapped would be 3.0 * 0.4 s = 1.2 tiles)
    PlaceWest(a, *m, ATTACK_RANGE + 1.0f + 0.45f);
    CHECK(P::Attack(a, m->id) == ActionCodeT::Ok);     // widened
    PlaceWest(a, *m, ATTACK_RANGE + 1.0f + 0.55f);
    CHECK(P::Attack(a, m->id) == ActionCodeT::Range);  // beyond the 0.5 cap
    PlaceWest(a, *m, skillRange + 0.7f);
    CHECK(P::Skill(a, skillId, m->id) == ActionCodeT::Ok);
    PlaceWest(a, *m, skillRange + 0.8f);
    CHECK(P::Skill(a, skillId, m->id) == ActionCodeT::Range);  // beyond the 0.75 cap
    const uint64_t gen = P::Gen(a);
    CHECK(P::Lag()->Compensation(a, gen, AttackKind::MonsterToPlayer, 3.0, 4, 100.0) == 0.0);
    CHECK(P::Lag()->Compensation(a, gen, AttackKind::Pickup, 3.0, 4, 100.0) == 0.0);
    CHECK(P::Lag()->Compensation(a, gen + 1, AttackKind::Skill, 3.0, 4, 100.0) == 0.0);  // other generation
    CHECK(P::Lag()->Compensation(a + 999, gen, AttackKind::Skill, 3.0, 4, 100.0) == 0.0); // unknown session
    const auto& cc = P::Lag()->Counters();
    CHECK(cc.compApplied >= 6 && cc.compMaxTiles == 0.75 && cc.compHist[3] == 0);
    // teleport: ring cleared, vTarget 0 -> no compensation
    m->x += 5.0f;
    P::Tick();
    CHECK(P::Speed(m->id) == 0.0);
    PlaceWest(a, *m, ATTACK_RANGE + 1.0f + 0.45f);
    CHECK(P::Attack(a, m->id) == ActionCodeT::Range);
    // death clears too
    for (int i = 0; i < 16; ++i) { m->x += 0.1f; P::Tick(); }
    CHECK(P::Speed(m->id) > (double)MonsterManager::MONSTER_CHASE_SPEED - 0.1);
    m->isAlive = false;
    P::Tick();
    m->isAlive = true;
    CHECK(P::Speed(m->id) == 0.0);
    std::printf("on counters: %s\n", cc.Json(LagCompMode::On, P::Lag()->Sessions()).c_str());
    P::Emit();
    // session end forgets the probe state
    P::net().InjectDisconnect(a);
    P::Settle();
    CHECK(P::Lag()->Find(a) == nullptr && !P::Capable(a));
    P::Sink(nullptr);
    P::SetMode(LagCompMode::Off);
}

int main(int argc, char** argv)
{
    if (argc < 2) { std::printf("usage: gameserver_lag_comp_tests <scratch dir>\n"); return 2; }
#ifdef RTT_PROBE_MUTANT_NO_CAP
    const std::string db = std::string(argv[1]) + "/gameserver_lag_comp_mutant.db";
#else
    const std::string db = std::string(argv[1]) + "/gameserver_lag_comp.db";
#endif
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    if (!P::Start(db)) { std::printf("FAIL: Initialize failed\n"); return 1; }
    Run();
    P::Shutdown();
    std::printf("gameserver_lag_comp_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
