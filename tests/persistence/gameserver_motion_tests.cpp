// Motion v1 wiring into GameServer (owner: Claude). Usage: gameserver_motion_tests <scratch dir>
// Opt-in handshake, legacy sessions unaffected next to v1 ones, MoveInput queue/ack (one input per tick), SelfAck
// flags, AOI-scoped WorldSnapshot (players + monsters), spawn metadata before the first snapshot mention,
// ActionResult reasons, CombatEvent routing, TimeSync echo. Real GameServer + SQLite, the in-process fake transport
// of gameserver_combat_tests (copied: each test file is a standalone executable).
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

#include <algorithm>
#include <deque>
#include <set>

using namespace mmo;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); std::fflush(stdout); } } while (0)

struct Pin { float x, y; };
static std::map<uint32_t, Pin> g_pins;  // monster id -> pinned position (monster AI is not run by these tests)

// World store wrapper (pattern of gameserver_interleave_tests' FaultyWorldStore): counts CommitKill calls and can
// answer a definitive refusal (InvalidInput, nothing written). The reply is held simply by not pumping ingress.
static std::atomic<int> g_killRefuse{0}, g_kills{0};
// Test-only CommitKill gate: while closed, the WorldService worker blocks inside CommitKill, so the kill reply cannot
// reach OnKillReply (not even within the same Pump that posted it). KillGateHold opens it on scope exit, so an early
// CHECK return can never leave the worker blocked.
static std::mutex g_killGateMu;
static std::condition_variable g_killGateCv;
static bool g_killGateClosed = false;
static std::atomic<int> g_killsBlocked{0}, g_killGateTimeouts{0};
struct KillGateHold {
    KillGateHold() { std::lock_guard<std::mutex> l(g_killGateMu); g_killGateClosed = true; }
    void Open() { { std::lock_guard<std::mutex> l(g_killGateMu); g_killGateClosed = false; } g_killGateCv.notify_all(); }
    ~KillGateHold() { Open(); }
};
class KillFaultWorldStore final : public mmo::store::IWorldStore {
public:
    explicit KillFaultWorldStore(std::unique_ptr<mmo::store::IWorldStore> in) : in_(std::move(in)) {}
    template <typename T> using R = mmo::store::WResult<T>;
    R<mmo::store::Lease> Acquire(const mmo::store::RegionKey& r, const mmo::store::NodeIdentity& w, uint32_t t) override { return in_->Acquire(r, w, t); }
    R<mmo::store::Lease> Renew(const mmo::store::Fence& f, uint32_t t) override { return in_->Renew(f, t); }
    R<mmo::persist::Unit> Release(const mmo::store::Fence& f) override { return in_->Release(f); }
    R<uint64_t> Append(const mmo::store::Fence& f, const mmo::store::RequestId& q, uint64_t s, std::vector<mmo::store::Event> e,
                       const std::vector<mmo::store::EntityState>& u) override { return in_->Append(f, q, s, std::move(e), u); }
    R<mmo::store::KillOutcome> CommitKill(const mmo::store::Fence& f, uint64_t s, const mmo::store::KillRequest& k) override
    {
        g_kills++;
        {
            std::unique_lock<std::mutex> l(g_killGateMu);
            if (g_killGateClosed)
            {
                g_killsBlocked++;
                // Bounded: a forgotten Open() fails the test (g_killGateTimeouts) instead of hanging Flush/Shutdown.
                if (!g_killGateCv.wait_for(l, std::chrono::seconds(30), [] { return !g_killGateClosed; })) g_killGateTimeouts++;
                g_killsBlocked--;
            }
        }
        int v = g_killRefuse.load();
        if (v > 0 && g_killRefuse.compare_exchange_strong(v, v - 1)) return mmo::store::WErr::InvalidInput;
        return in_->CommitKill(f, s, k);
    }
    R<mmo::store::PickupOutcome> CommitPickup(const mmo::store::Fence& f, uint64_t s, const mmo::store::PickupRequest& p) override { return in_->CommitPickup(f, s, p); }
    R<uint64_t> ExpireGroundItems(const mmo::store::Fence& f, const mmo::store::RequestId& q, uint64_t s, const std::vector<mmo::store::ItemKey>& i) override
    { return in_->ExpireGroundItems(f, q, s, i); }
    R<uint32_t> CheckpointMonsterHp(const mmo::store::Fence& f, const std::vector<mmo::store::MonsterHp>& b) override { return in_->CheckpointMonsterHp(f, b); }
    R<mmo::store::RegionSnapshot> LoadRegion(const mmo::store::RegionKey& r) override { return in_->LoadRegion(r); }
    R<std::vector<mmo::store::Event>> ReadEvents(const mmo::store::RegionKey& r, uint64_t a, uint32_t m) override { return in_->ReadEvents(r, a, m); }
    R<mmo::store::RegionHead> ReadRegionHead(const mmo::store::RegionKey& r) override { return in_->ReadRegionHead(r); }
private:
    std::unique_ptr<mmo::store::IWorldStore> in_;
};

struct GameServerTestPeer {
    static GameServer& gs() { return GameServer::GetInstance(); }
    static NetworkManager& net() { return NetworkManager::GetInstance(); }
    static bool Start(const std::string& db)
    {
        GameServer::Options o;
        o.allowUnpinnedCapsForTest = true;  // suites exercise non-release capability versions
        o.dbPath = db;
        o.kdfIterations = 1000;
        o.monsters = 2;
        o.seed = 7;
        o.nodeId = 1;
        o.bootId = 0x5678;
        o.testWrapWorldStore = [](std::unique_ptr<mmo::store::IWorldStore> st) -> std::unique_ptr<mmo::store::IWorldStore> {
            return std::make_unique<KillFaultWorldStore>(std::move(st));
        };
        return gs().Initialize(o);
    }
    static void Pump() { gs().PumpIngress(); }
    static void Settle(int rounds = 4)
    {
        for (int i = 0; i < rounds; i++) { Pump(); gs().persistence->Flush(); }
        Pump();
    }
    static void Shutdown() { gs().ShutdownGracefully(); }
    static void Place(uint32_t sid, float x, float y)
    {
        auto* p = PlayerManager::GetInstance().GetPlayer(sid);
        if (!p) return;
        p->x = x;
        p->y = y;
        const auto key = mmo::core::MakeKey(mmo::core::EntityKind::Player, sid);
        gs().aoi.Upsert(key, x, y);
        gs().interest.MarkDirty(key);
    }
    // The motion part of SimulationTick (tick advance, inputs, world sync) without monster AI: pinned monsters.
    static void Step()
    {
        for (const auto& kv : g_pins)
            if (MonsterEntity* m = MonsterManager::GetInstance().GetMonster(kv.first)) {
                m->x = kv.second.x;
                m->y = kv.second.y;
                m->aggroTarget = 0;
            }
        gs().motionTick.Advance();
        gs().ApplyMotionInputs(mmo::platform::NowMs());
        gs().FlushWorldSync();
    }
    // Step() at a caller-chosen server time (deterministic MovementRules budget).
    static void StepAt(uint64_t now)
    {
        gs().motionTick.Advance();
        gs().ApplyMotionInputs(now);
        gs().FlushWorldSync();
    }
    static size_t Queued(uint32_t sid) { auto it = gs().motion.find(sid); return it == gs().motion.end() ? 0 : it->second.input.Queued(); }
    static uint32_t Tick() { return gs().motionTick.tick; }
    static bool IsMotion(uint32_t sid) { return gs().IsMotion(sid); }
    static bool HasObserver(uint32_t sid) { return gs().snapshots.HasObserver(sid); }
    static void MonsterDie(uint32_t wire) { gs().BroadcastMonsterDie(wire, 0, 0, 0); }
    static void SetSnapshotInterval(uint32_t n) { gs().motionSnapshotInterval = n; }
    static bool HasWorld() { return gs().worldSvc != nullptr; }
    static bool DeathPending(uint32_t wire) { return gs().MonsterDeathPending(wire); }
    static bool Seen(uint32_t sid, uint32_t wire)
    {
        auto it = gs().motion.find(sid);
        return it != gs().motion.end() && it->second.seenMonsters.count(wire) != 0;
    }
    // Every persistence + world worker request answered and every reply applied (the CommitKill reply included).
    static void SettleWorld(int rounds = 4)
    {
        for (int i = 0; i < rounds; i++) {
            Pump();
            gs().persistence->Flush();
            if (gs().worldSvc) gs().worldSvc->Flush();
        }
        Pump();
    }
};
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

static std::vector<NetEvent> Of(const std::vector<NetEvent>& ev, uint32_t sid, PacketType t)
{
    std::vector<NetEvent> out;
    for (const auto& e : ev)
        if (e.kind == NetEvent::Kind::Packet && e.session == sid && e.type == t) out.push_back(e);
    return out;
}
template <typename T> static T As(const NetEvent& e) { T v{}; std::memcpy(&v, e.payload.data(), std::min(sizeof(T), e.payload.size())); return v; }
static bool AnyV1(const std::vector<NetEvent>& ev, uint32_t sid)
{
    for (const auto& e : ev)
        if (e.kind == NetEvent::Kind::Packet && e.session == sid && (uint16_t)e.type >= 1030 && (uint16_t)e.type <= 1035) return true;
    return false;
}

struct Snap { uint32_t tick = 0; bool keyframe = false; std::vector<MotionEntity> ents; };
static Snap Parse(const NetEvent& e)
{
    Snap s;
    S2C_WorldSnapshot h{};
    CHECK(MotionRules::Snapshot(e.payload.data(), e.payload.size()));
    std::memcpy(&h, e.payload.data(), sizeof h);
    s.tick = h.serverTick;
    s.keyframe = (h.flags & 1) != 0;
    for (size_t i = 0; i < h.count; i++) {
        MotionEntity m{};
        std::memcpy(&m, e.payload.data() + sizeof h + i * sizeof(MotionEntity), sizeof m);
        s.ents.push_back(m);
    }
    return s;
}
static bool Has(const Snap& s, uint8_t kind, uint32_t id)
{
    for (const auto& m : s.ents) if (m.kind == kind && m.id == id) return true;
    return false;
}
static void OptIn(uint32_t sid)
{
    C2S_MotionCapabilities c{};
    c.version = 1;
    P::net().Inject(sid, PacketType::C2S_MotionCapabilities, c);
    P::Pump();
}
static void MoveInput(uint32_t sid, uint32_t seq, float x, float y, uint8_t dir = 1)
{
    C2S_MoveInput in{};
    in.seq = seq;
    in.x = x;
    in.y = y;
    in.direction = dir;
    in.clientTimeMs = 0xffff;  // never earns movement
    P::net().Inject(sid, PacketType::C2S_MoveInput, in);
}
static S2C_ActionResult Action(uint32_t sid, uint32_t castSeq, uint8_t kind, uint32_t skillId, uint32_t target, std::vector<NetEvent>* out = nullptr)
{
    C2S_ActionV1 a{};
    a.castSeq = castSeq;
    a.kind = kind;
    a.skillId = skillId;
    a.targetId = target;
    const size_t mk = g_net.Mark();
    P::net().Inject(sid, PacketType::C2S_ActionV1, a);
    P::Pump();
    auto ev = g_net.Since(mk);
    if (out) *out = ev;
    auto r = Of(ev, sid, PacketType::S2C_ActionResult);
    CHECK(r.size() == 1);
    S2C_ActionResult res{};
    if (!r.empty()) res = As<S2C_ActionResult>(r[0]);
    CHECK(res.castSeq == castSeq);
    return res;
}

// Positions on the 100x100 map, AOI cell 16, radius 1 cell: "near" area is cell (2,2), "far" is cell (5,5).
static constexpr float NX = 40.0f, NY = 40.0f, FX = 90.0f, FY = 90.0f;

static void Run()
{
    const size_t logStart = g_net.Mark();
    // ---- 1) Handshake ----
    const uint32_t pre = P::net().Connect();  // connected, no character: gameplay packets are dropped
    P::Pump();
    size_t mk = g_net.Mark();
    OptIn(pre);
    CHECK(Of(g_net.Since(mk), pre, PacketType::S2C_MotionReady).empty());
    CHECK(!P::IsMotion(pre));

    const uint32_t v = Join("mo_v"), l = Join("mo_l"), v2 = Join("mo_v2"), vf = Join("mo_vf"), f = Join("mo_f");
    CHECK(Player(v) && Player(l) && Player(v2) && Player(vf) && Player(f));
    if (!Player(v) || !Player(l) || !Player(v2) || !Player(vf) || !Player(f)) return;
    MonsterEntity* m1 = MonsterManager::GetInstance().GetMonster(1);
    MonsterEntity* m2 = MonsterManager::GetInstance().GetMonster(2);
    CHECK(m1 && m2);
    if (!m1 || !m2) return;
    g_pins[1] = { NX + 1.0f, NY + 1.0f };
    g_pins[2] = { FX, FY - 2.0f };

    mk = g_net.Mark();
    OptIn(v);
    auto ev = g_net.Since(mk);
    auto rd = Of(ev, v, PacketType::S2C_MotionReady);
    CHECK(rd.size() == 1);
    if (!rd.empty()) {
        const auto r = As<S2C_MotionReady>(rd[0]);
        CHECK(r.version == 1 && r.tickHz == 30 && r.serverTick == P::Tick());
    }
    CHECK(P::IsMotion(v));
    // Unsupported version: version 0 reply, the session stays legacy.
    mk = g_net.Mark();
    C2S_MotionCapabilities bad{};
    bad.version = 2;
    P::net().Inject(l, PacketType::C2S_MotionCapabilities, bad);
    P::Pump();
    rd = Of(g_net.Since(mk), l, PacketType::S2C_MotionReady);
    CHECK(rd.size() == 1 && !rd.empty() && As<S2C_MotionReady>(rd[0]).version == 0 && As<S2C_MotionReady>(rd[0]).tickHz == 0);
    CHECK(!P::IsMotion(l));
    OptIn(v2);
    OptIn(vf);

    // Layout: v, l, v2 near (cell 2,2) with monster 1; vf, f far (cell 5,5) with monster 2.
    P::Place(v, NX, NY);
    P::Place(l, NX + 0.5f, NY);
    P::Place(v2, NX, NY + 0.5f);
    P::Place(vf, FX, FY);
    P::Place(f, FX - 0.5f, FY);
    mk = g_net.Mark();
    P::Step();
    ev = g_net.Since(mk);

    // ---- 2) First snapshot of v: keyframe, only its AOI (l, v2, monster 1); not f, vf, monster 2, not itself ----
    auto sn = Of(ev, v, PacketType::S2C_WorldSnapshot);
    CHECK(sn.size() == 1);
    if (!sn.empty()) {
        const Snap s = Parse(sn[0]);
        CHECK(s.keyframe && s.tick == P::Tick());
        CHECK(Has(s, 1, l) && Has(s, 1, v2) && Has(s, 2, 1));
        CHECK(!Has(s, 1, f) && !Has(s, 1, vf) && !Has(s, 2, 2) && !Has(s, 1, v));
        CHECK(s.ents.size() == 3);
    }
    sn = Of(ev, vf, PacketType::S2C_WorldSnapshot);
    CHECK(sn.size() == 1);
    if (!sn.empty()) {
        const Snap s = Parse(sn[0]);
        CHECK(Has(s, 1, f) && Has(s, 2, 2) && !Has(s, 2, 1) && !Has(s, 1, v) && s.ents.size() == 2);
    }
    // Monster spawn metadata only for AOI monsters (v1); legacy l gets no v1 packet at all.
    {
        auto sp = Of(ev, v, PacketType::S2C_MonsterSpawn);
        CHECK(sp.size() == 1 && !sp.empty() && As<S2C_MonsterSpawn>(sp[0]).monsterId == 1);
        CHECK(Of(ev, l, PacketType::S2C_MonsterSpawn).empty());
        CHECK(!AnyV1(ev, l));
        CHECK(Of(ev, v, PacketType::S2C_PlayerMove).empty());
    }

    // ---- 3) Legacy unaffected: l moves with C2S_Move -> l gets its self PlayerMove; v gets no PlayerMove but a
    //         delta snapshot with l only (state moving) ----
    {
        C2S_Move mv{};
        mv.x = NX + 0.6f;
        mv.y = NY;
        mv.direction = 2;
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        P::net().Inject(l, PacketType::C2S_Move, mv);
        P::Pump();
        mk = g_net.Mark();
        P::Step();
        ev = g_net.Since(mk);
        CHECK(Of(ev, l, PacketType::S2C_PlayerMove).size() == 1);
        CHECK(Of(ev, v, PacketType::S2C_PlayerMove).empty());
        CHECK(Of(ev, v2, PacketType::S2C_PlayerMove).empty());
        CHECK(!AnyV1(ev, l));
        sn = Of(ev, v, PacketType::S2C_WorldSnapshot);
        CHECK(sn.size() == 1);
        if (!sn.empty()) {
            const Snap s = Parse(sn[0]);
            CHECK(s.keyframe == mmo::motion::IsKeyframeTick(s.tick, v));
            if (!s.keyframe) CHECK(s.ents.size() == 1 && Has(s, 1, l));
            for (const auto& e : s.ents) if (e.kind == 1 && e.id == l) CHECK(e.state == 1 && e.direction == 2);
        }
    }

    // ---- 4) v moves with MoveInput: l (legacy observer) gets PlayerMove of v; v gets SelfAck, no PlayerMove ----
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    MoveInput(v, 1, NX + 0.05f, NY);
    P::Pump();
    mk = g_net.Mark();
    P::Step();
    ev = g_net.Since(mk);
    {
        auto pm = Of(ev, l, PacketType::S2C_PlayerMove);
        CHECK(pm.size() == 1 && !pm.empty() && As<S2C_PlayerMove>(pm[0]).playerId == v);
        CHECK(Of(ev, v, PacketType::S2C_PlayerMove).empty());
        auto ack = Of(ev, v, PacketType::S2C_SelfAck);
        CHECK(ack.size() == 1);
        if (!ack.empty()) {
            const auto a = As<S2C_SelfAck>(ack[0]);
            CHECK(a.ackSeq == 1 && a.serverTick == P::Tick() && a.flags == 0);
            CHECK(std::fabs(a.x - (NX + 0.05f)) < 1e-4f && a.y == NY);
        }
        CHECK(!AnyV1(ev, l));
        // v2 sees v move in its snapshot (delta unless keyframe tick).
        sn = Of(ev, v2, PacketType::S2C_WorldSnapshot);
        CHECK(sn.size() == 1 && !sn.empty() && Has(Parse(sn[0]), 1, v));
    }

    // ---- 5) Seq: one input per tick (up to 3 when > 1 queued), stale/dup dropped, monotonic acks; C2S_Move from v ignored ----
    {
        MoveInput(v, 5, NX + 0.06f, NY);
        MoveInput(v, 3, NX + 0.07f, NY);  // stale
        MoveInput(v, 5, NX + 0.08f, NY);  // duplicate
        MoveInput(v, 6, NX + 0.09f, NY);
        MoveInput(v, 7, NX + 0.10f, NY);
        C2S_Move legacyMove{};
        legacyMove.x = NX + 5.0f;
        legacyMove.y = NY;
        P::net().Inject(v, PacketType::C2S_Move, legacyMove);
        P::Pump();
        CHECK(Player(v)->x < NX + 0.06f);  // nothing applied on arrival; C2S_Move ignored
        std::vector<uint32_t> acks;
        for (int i = 0; i < 4; i++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            mk = g_net.Mark();
            P::Step();
            auto a = Of(g_net.Since(mk), v, PacketType::S2C_SelfAck);
            CHECK(a.size() <= 1);
            for (const auto& e : a) acks.push_back(As<S2C_SelfAck>(e).ackSeq);
        }
        CHECK((acks == std::vector<uint32_t>{ 7 }));  // 3 queued: backlog drained in one tick, ack = last applied
        CHECK(std::fabs(Player(v)->x - (NX + 0.10f)) < 1e-4f);
        // Seq below the last applied one is dropped even with an empty queue.
        MoveInput(v, 7, NX, NY);
        MoveInput(v, 2, NX, NY);
        P::Pump();
        mk = g_net.Mark();
        P::Step();
        CHECK(Of(g_net.Since(mk), v, PacketType::S2C_SelfAck).empty());
    }

    // ---- 6) SelfAck flags: far target -> clamped (bit0); dead -> rejected (bit1) ----
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        MoveInput(v, 8, NX + 10.0f, NY);
        P::Pump();
        mk = g_net.Mark();
        P::Step();
        auto a = Of(g_net.Since(mk), v, PacketType::S2C_SelfAck);
        CHECK(a.size() == 1);
        if (!a.empty()) {
            const auto s = As<S2C_SelfAck>(a[0]);
            CHECK(s.ackSeq == 8 && s.flags == mmo::motion::SelfAckClamped);
            CHECK(s.x > NX && s.x < NX + 1.0f && s.x == Player(v)->x);
        }
        const int32_t hp = Player(v)->hp;
        Player(v)->hp = 0;
        const float x0 = Player(v)->x;
        MoveInput(v, 9, NX + 0.3f, NY);
        P::Pump();
        mk = g_net.Mark();
        P::Step();
        a = Of(g_net.Since(mk), v, PacketType::S2C_SelfAck);
        CHECK(a.size() == 1);
        if (!a.empty()) {
            const auto s = As<S2C_SelfAck>(a[0]);
            CHECK(s.ackSeq == 9 && s.flags == mmo::motion::SelfAckRejected && s.x == x0);
        }
        Player(v)->hp = hp;
        P::Place(v, NX, NY);
        P::Step();
    }

    // ---- 7) AOI entry metadata: f walks into the near cell -> PlayerEnter before its first snapshot mention;
    //         monster 2 moved near -> MonsterSpawn first; monster 1 leaves -> keyframe without it ----
    {
        P::Place(f, NX - 0.5f, NY);
        g_pins[2] = { NX - 1.0f, NY - 1.0f };
        g_pins[1] = { FX, FY };
        mk = g_net.Mark();
        P::Step();
        ev = g_net.Since(mk);
        int enterAt = -1, spawnAt = -1, snapAt = -1, i = 0;
        for (const auto& e : ev) {
            if (e.kind == NetEvent::Kind::Packet && e.session == v) {
                if (e.type == PacketType::S2C_PlayerEnter && As<S2C_PlayerEnter>(e).playerId == f) enterAt = i;
                if (e.type == PacketType::S2C_MonsterSpawn && As<S2C_MonsterSpawn>(e).monsterId == 2) spawnAt = i;
                if (e.type == PacketType::S2C_WorldSnapshot && snapAt < 0) {
                    snapAt = i;
                    const Snap s = Parse(e);
                    CHECK(s.keyframe);  // monster 1 left
                    CHECK(Has(s, 1, f) && Has(s, 2, 2) && !Has(s, 2, 1));
                }
            }
            i++;
        }
        CHECK(enterAt >= 0 && spawnAt >= 0 && snapAt > enterAt && snapAt > spawnAt);
        // f leaves again -> PlayerLeave for it; the following snapshots never mention it.
        P::Place(f, FX, FY);
        mk = g_net.Mark();
        P::Step();
        P::Step();
        ev = g_net.Since(mk);
        bool left = false;
        for (const auto& e : Of(ev, v, PacketType::S2C_PlayerLeave)) left |= As<S2C_PlayerLeave>(e).playerId == f;
        CHECK(left);
        for (const auto& e : Of(ev, v, PacketType::S2C_WorldSnapshot)) CHECK(!Has(Parse(e), 1, f));
        // Monster 1 back near, monster 2 back far.
        g_pins[1] = { NX + 1.0f, NY + 1.0f };
        g_pins[2] = { FX, FY - 2.0f };
        P::Step();
    }

    // ---- 8) Keyframes staggered: over 31 ticks each v1 observer gets exactly one or two keyframes, at
    //         IsKeyframeTick(tick, id); idle ticks between them are empty (no parts) ----
    {
        mk = g_net.Mark();
        for (int i = 0; i < 31; i++) P::Step();
        ev = g_net.Since(mk);
        for (uint32_t sid : { v, v2, vf }) {
            int keys = 0;
            for (const auto& e : Of(ev, sid, PacketType::S2C_WorldSnapshot)) {
                const Snap s = Parse(e);
                CHECK(s.keyframe && mmo::motion::IsKeyframeTick(s.tick, sid));
                keys++;
            }
            CHECK(keys >= 1 && keys <= 2);
        }
    }

    // ---- 9) ActionResult reasons (v1) + combat routing ----
    {
        Player(v)->lastAttackTime = 0;
        Player(v)->mp = Player(v)->currentStats.maxMp;
        m1->hp = m1->maxHp;
        P::Place(v, m1->x, m1->y);
        P::Step();
        uint32_t seq = 100;
        // Target unknown / dead monster
        CHECK(Action(v, ++seq, 1, 0, 999999).result == 4);
        m2->isAlive = false;
        CHECK(Action(v, ++seq, 1, 0, 2).result == 4);
        m2->isAlive = true;
        // Range (monster 2 is far)
        CHECK(Action(v, ++seq, 1, 0, 2).result == 2);
        CHECK(Player(v)->lastAttackTime == 0);
        // Invalid packet (kind 3) / unknown skill
        CHECK(Action(v, ++seq, 3, 0, 1).result == 6);
        const int32_t mp0 = Player(v)->mp;
        CHECK(Action(v, ++seq, 2, 9999, 1).result == 6);
        CHECK(Player(v)->mp == mp0);
        // Dead player
        const int32_t hp = Player(v)->hp;
        const mmo::core::vitals::Vitals alive = Player(v)->vitals;  // hp/mp authority (PlayerEntity::hp is its mirror)
        Player(v)->vitals = mmo::core::vitals::Init(0, alive.maxHp, alive.mp, alive.maxMp);
        Player(v)->hp = 0;
        CHECK(Action(v, ++seq, 1, 0, 1).result == 5);
        CHECK(Action(v, ++seq, 2, 1, 1).result == 5);
        Player(v)->vitals = alive;
        Player(v)->hp = hp;
        // Ok attack: ActionResult first, then CombatEvent to v + v2 (near v1), DamageResult to l (near legacy), none to vf.
        std::vector<NetEvent> aev;
        const uint32_t okSeq = ++seq;
        auto r = Action(v, okSeq, 1, 0, 1, &aev);
        CHECK(r.result == 0 && r.cooldownRemainMs == (uint16_t)PLAYER_ATTACK_COOLDOWN_MS && r.serverTick == P::Tick());
        {
            int resAt = -1, evAt = -1, i = 0;
            for (const auto& e : aev) {
                if (e.kind == NetEvent::Kind::Packet && e.session == v) {
                    if (e.type == PacketType::S2C_ActionResult) resAt = i;
                    if (e.type == PacketType::S2C_CombatEvent && evAt < 0) evAt = i;
                }
                i++;
            }
            CHECK(resAt >= 0 && evAt > resAt);
            auto ce = Of(aev, v2, PacketType::S2C_CombatEvent);
            CHECK(ce.size() == 1);
            if (!ce.empty()) {
                const auto c = As<S2C_CombatEvent>(ce[0]);
                CHECK(c.attackerId == v && c.targetId == 1 && c.damage > 0 && (c.flags & mmo::motion::CombatSkill) == 0);
                CHECK(c.targetHp == (std::max)(0, m1->hp));
            }
            CHECK(Of(aev, v, PacketType::S2C_CombatEvent).size() == 1);
            CHECK(Of(aev, v, PacketType::S2C_DamageResult).empty());
            CHECK(Of(aev, v2, PacketType::S2C_DamageResult).empty());
            CHECK(Of(aev, l, PacketType::S2C_DamageResult).size() == 1);
            CHECK(Of(aev, l, PacketType::S2C_CombatEvent).empty());
            CHECK(Of(aev, vf, PacketType::S2C_CombatEvent).empty() && Of(aev, vf, PacketType::S2C_DamageResult).empty());
            CHECK(Of(aev, f, PacketType::S2C_DamageResult).empty());
        }
        // Cooldown (attack just used)
        r = Action(v, ++seq, 1, 0, 1);
        CHECK(r.result == 1 && r.cooldownRemainMs > 0 && r.cooldownRemainMs <= PLAYER_ATTACK_COOLDOWN_MS);
        // Skill: MP, ok, cooldown
        const uint32_t kSlash = 1;
        SkillInfo* si = nullptr;
        for (auto& s : Player(v)->skills) if (s.skillId == kSlash) si = &s;
        CHECK(si != nullptr);
        if (si) {
            si->lastUsedTime = 0;
            m1->hp = m1->maxHp;
            Player(v)->mp = 0;
            CHECK(Action(v, ++seq, 2, kSlash, 1).result == 3);
            CHECK(si->lastUsedTime == 0);
            Player(v)->mp = Player(v)->currentStats.maxMp;
            CHECK(Action(v, ++seq, 2, kSlash, 999999).result == 4);
            CHECK(Player(v)->mp == Player(v)->currentStats.maxMp && si->lastUsedTime == 0);
            r = Action(v, ++seq, 2, kSlash, 1, &aev);
            CHECK(r.result == 0 && r.cooldownRemainMs > 0);
            CHECK(Player(v)->mp < Player(v)->currentStats.maxMp && si->lastUsedTime != 0);
            auto ce = Of(aev, v2, PacketType::S2C_CombatEvent);
            CHECK(ce.size() == 1 && !ce.empty() && (As<S2C_CombatEvent>(ce[0]).flags & mmo::motion::CombatSkill) != 0);
            auto dr = Of(aev, l, PacketType::S2C_DamageResult);
            CHECK(dr.size() == 1 && !dr.empty() && As<S2C_DamageResult>(dr[0]).isSkill);
            r = Action(v, ++seq, 2, kSlash, 1);
            CHECK(r.result == 1 && r.cooldownRemainMs > 0);
        }
        // Legacy attacker l: l gets DamageResult, v/v2 get CombatEvent, no ActionResult anywhere.
        Player(l)->lastAttackTime = 0;
        P::Place(l, m1->x, m1->y);
        P::Step();
        m1->hp = m1->maxHp;
        mk = g_net.Mark();
        C2S_Attack la{};
        la.targetId = 1;
        P::net().Inject(l, PacketType::C2S_Attack, la);
        P::Pump();
        ev = g_net.Since(mk);
        CHECK(Of(ev, l, PacketType::S2C_DamageResult).size() == 1);
        CHECK(Of(ev, v, PacketType::S2C_CombatEvent).size() == 1);
        CHECK(Of(ev, v2, PacketType::S2C_CombatEvent).size() == 1);
        CHECK(Of(ev, v, PacketType::S2C_DamageResult).empty());
        CHECK(Of(ev, vf, PacketType::S2C_CombatEvent).empty());
        CHECK(!AnyV1(ev, l));
        // ActionV1 from a legacy session is ignored.
        mk = g_net.Mark();
        C2S_ActionV1 ignored{};
        ignored.castSeq = 1;
        ignored.kind = 1;
        ignored.targetId = 1;
        P::net().Inject(l, PacketType::C2S_ActionV1, ignored);
        P::Pump();
        ev = g_net.Since(mk);
        CHECK(Of(ev, l, PacketType::S2C_ActionResult).empty() && Of(ev, l, PacketType::S2C_DamageResult).empty());
    }

    // ---- 10) MonsterDie: legacy sessions near the monster (3x3 AOI cells); v1 only if the monster is in its AOI ----
    {
        mk = g_net.Mark();
        P::MonsterDie(1);
        ev = g_net.Since(mk);
        CHECK(Of(ev, v, PacketType::S2C_MonsterDie).size() == 1);
        CHECK(Of(ev, v2, PacketType::S2C_MonsterDie).size() == 1);
        CHECK(Of(ev, vf, PacketType::S2C_MonsterDie).empty());
        CHECK(Of(ev, l, PacketType::S2C_MonsterDie).size() == 1);
        CHECK(Of(ev, f, PacketType::S2C_MonsterDie).empty());  // far legacy session: not on the AOI any more
    }

    // ---- 11) TimeSync echo (v1); ignored for legacy ----
    {
        mk = g_net.Mark();
        C2S_TimeSync t{};
        t.clientTimeMs = 0xdeadbeef;
        P::net().Inject(v, PacketType::C2S_TimeSync, t);
        P::net().Inject(l, PacketType::C2S_TimeSync, t);
        P::Pump();
        ev = g_net.Since(mk);
        auto ts = Of(ev, v, PacketType::S2C_TimeSync);
        CHECK(ts.size() == 1);
        if (!ts.empty()) {
            const auto r = As<S2C_TimeSync>(ts[0]);
            CHECK(r.clientTimeMs == 0xdeadbeefu && r.serverTick == P::Tick() && r.serverTimeMs > 0 && r.serverTimeMs < 3600u * 1000u);
        }
        CHECK(Of(ev, l, PacketType::S2C_TimeSync).empty());
    }

    // ---- 12) Whole log: every snapshot entity a v1 client got was announced first (PlayerEnter / MonsterSpawn),
    //          and no legacy session ever received a v1 packet ----
    {
        std::map<uint32_t, std::set<uint64_t>> known;
        int checked = 0;
        for (const auto& e : g_net.Since(logStart)) {
            if (e.kind != NetEvent::Kind::Packet) continue;
            if (e.type == PacketType::S2C_PlayerEnter) known[e.session].insert((1ull << 32) | As<S2C_PlayerEnter>(e).playerId);
            if (e.type == PacketType::S2C_MonsterSpawn) known[e.session].insert((2ull << 32) | As<S2C_MonsterSpawn>(e).monsterId);
            if (e.type == PacketType::S2C_WorldSnapshot)
                for (const auto& m : Parse(e).ents) { CHECK(known[e.session].count((uint64_t(m.kind) << 32) | m.id) == 1); checked++; }
            if ((e.session == l || e.session == f) && e.type != PacketType::S2C_MotionReady)  // l: the version-0 refusal
                CHECK(!((uint16_t)e.type >= 1030 && (uint16_t)e.type <= 1035));
        }
        CHECK(checked > 10);
    }

    // ---- 12b) Regression (Codex Qt e2e): an opted-in player alone (no player or monster in its AOI) still gets a
    //           WorldSnapshot keyframe (one part, count 0) within 30 ticks, so the client gets its first snapshot ----
    {
        const uint32_t a = Join("mo_alone");
        CHECK(Player(a) != nullptr);
        if (Player(a)) {
            OptIn(a);
            CHECK(P::IsMotion(a));
            P::Place(a, 5.0f, 95.0f);  // cell (0,5): no player and no pinned monster within one cell
            const size_t mka = g_net.Mark();
            int keyframes = 0, snaps = 0;
            for (int t = 0; t < 30 && keyframes == 0; ++t) {
                P::Step();
                auto sn = Of(g_net.Since(mka), a, PacketType::S2C_WorldSnapshot);
                snaps = (int)sn.size();
                for (const auto& e : sn) {
                    const Snap s = Parse(e);
                    CHECK(s.ents.empty());
                    S2C_WorldSnapshot h{}; std::memcpy(&h, e.payload.data(), sizeof h);
                    CHECK(h.count == 0 && h.partIndex == 0 && h.partCount == 1);
                    if (s.keyframe) ++keyframes;
                }
            }
            CHECK(keyframes == 1 && snaps == 1);
            P::net().InjectDisconnect(a);
            P::Pump();
            CHECK(!P::IsMotion(a) && !P::HasObserver(a));
        }
    }

    // ---- 12c) Snapshot interval N (2 and 4) + 12d) interval 1 unchanged ----
    //  - WorldSnapshot only on the observer's send ticks ((tick + observer) % N == 0), one per send tick while a
    //    neighbour moves every tick; SelfAck to the mover every tick;
    //  - a move on a skipped tick is in the next snapshot; a move and a second move/stop inside the skipped ticks
    //    end with the final position; keyframes about once per second, on send ticks.
    for (uint32_t N : { 2u, 4u, 1u }) {
        char na[32], nb[32];
        std::snprintf(na, sizeof na, "mo_iv_a%u", N);
        std::snprintf(nb, sizeof nb, "mo_iv_b%u", N);
        const uint32_t a = Join(na), b = Join(nb);
        CHECK(Player(a) && Player(b));
        if (!Player(a) || !Player(b)) continue;
        OptIn(a);
        OptIn(b);
        P::SetSnapshotInterval(N);
        const float X0 = 60.0f, Y0 = 8.0f;  // cell (3,0): no other player or pinned monster within one cell
        P::Place(a, X0, Y0);
        P::Place(b, X0 + 1.0f, Y0);
        for (int t = 0; t < 8; ++t) P::Step();  // first keyframes
        auto sendTick = [&](uint32_t tick) { return (tick + a) % N == 0; };
        auto qOf = [](float x) { return (int32_t)std::lround(double(x) * 64.0); };
        // (a) b moves every tick for 6N ticks.
        uint32_t seq = 1;
        float bx = X0 + 1.0f;
        int sendTicks = 0, snaps = 0, offTick = 0, acks = 0, keyframes = 0;
        const int ticks = 30 + 6 * (int)N;
        for (int t = 0; t < ticks; ++t) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            bx += 0.02f;
            MoveInput(b, seq++, bx, Y0);
            P::Pump();
            const size_t m0 = g_net.Mark();
            P::Step();
            const auto e0 = g_net.Since(m0);
            const uint32_t tick = P::Tick();
            const auto sn = Of(e0, a, PacketType::S2C_WorldSnapshot);
            acks += (int)Of(e0, b, PacketType::S2C_SelfAck).size();
            CHECK(Of(e0, b, PacketType::S2C_SelfAck).size() == 1);
            if (sendTick(tick)) {
                ++sendTicks;
                CHECK(sn.size() == 1);
            }
            else if (!sn.empty()) ++offTick;
            for (const auto& e : sn) {
                ++snaps;
                const Snap s = Parse(e);
                CHECK(s.tick == tick);
                if (s.keyframe) ++keyframes;
                CHECK(s.keyframe == mmo::motion::IsKeyframeSlot(tick, a, N));
                bool found = false;
                for (const auto& m : s.ents)
                    if (m.kind == 1 && m.id == b) { found = true; CHECK(m.qx == qOf(Player(b)->x)); CHECK(m.state == 1); }
                CHECK(found);
            }
        }
        CHECK(offTick == 0);
        CHECK(snaps == sendTicks && sendTicks >= ticks / (int)N - 1 && sendTicks <= ticks / (int)N + 1);
        CHECK(acks == ticks);
        CHECK(keyframes >= 1);
        if (N == 1) CHECK(snaps == ticks);
        if (N == 1) { P::SetSnapshotInterval(1); P::net().InjectDisconnect(a); P::net().InjectDisconnect(b); P::Pump(); continue; }
        // (b) one move on the first skipped tick, then idle: the next send tick carries the new position.
        // (c) N == 4: move on skipped tick 1, move again on skipped tick 2, idle on 3: the send tick has the final one.
        for (int rep = 0; rep < 2; ++rep) {
            while (!sendTick(P::Tick())) P::Step();  // now just after a send tick
            const size_t m1 = g_net.Mark();
            const int moves = (rep == 1 && N >= 3) ? 2 : 1;
            for (int k = 0; k < moves; ++k) {
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
                bx += 0.03f;
                MoveInput(b, seq++, bx, Y0);
                P::Pump();
                P::Step();
                CHECK(!sendTick(P::Tick()));
            }
            while (!sendTick(P::Tick())) P::Step();
            const auto e1 = g_net.Since(m1);
            const auto sn = Of(e1, a, PacketType::S2C_WorldSnapshot);
            CHECK(sn.size() == 1);
            CHECK(Of(e1, b, PacketType::S2C_SelfAck).size() == (size_t)moves);
            CHECK(std::fabs(Player(b)->x - bx) < 1e-3f);
            if (!sn.empty()) {
                const Snap s = Parse(sn[0]);
                CHECK(s.tick == P::Tick());
                bool found = false;
                for (const auto& m : s.ents)
                    if (m.kind == 1 && m.id == b) { found = true; CHECK(m.qx == qOf(bx)); }
                CHECK(found);
            }
            // Stopped: within one more interval b is reported idle at the same position, then nothing more.
            for (uint32_t t = 0; t < N; ++t) P::Step();
            const size_t m2 = g_net.Mark();
            for (uint32_t t = 0; t < 2 * N; ++t) P::Step();
            for (const auto& e : Of(g_net.Since(m2), a, PacketType::S2C_WorldSnapshot)) {
                const Snap s = Parse(e);
                CHECK(sendTick(s.tick));
                for (const auto& m : s.ents) if (m.kind == 1 && m.id == b) CHECK(m.qx == qOf(bx) && m.state == 0);
            }
        }
        // Keyframes in snapshot slots: about one per second (30 ticks), only on send ticks.
        {
            const size_t m3 = g_net.Mark();
            for (int t = 0; t < 90; ++t) P::Step();
            int kf = 0;
            for (const auto& e : Of(g_net.Since(m3), a, PacketType::S2C_WorldSnapshot)) {
                const Snap s = Parse(e);
                CHECK(sendTick(s.tick));
                if (s.keyframe) ++kf;
            }
            const int slots = (int)(mmo::motion::KeyframeInterval / N);
            CHECK(kf >= 90 / ((int)N * slots) && kf <= 90 / ((int)N * slots) + 1);
        }
        // Leave on a skipped tick + re-enter (PlayerEnter) before the next send tick at the last-sent position: that
        // snapshot is a keyframe and mentions b (a delta would omit it: unchanged against the last-sent state).
        {
            while (!sendTick(P::Tick())) P::Step();
            const float px = Player(b)->x, py = Player(b)->y;
            const size_t m4 = g_net.Mark();
            P::Place(b, 5.0f, 60.0f);  // far from a
            P::Step();
            CHECK(Of(g_net.Since(m4), a, PacketType::S2C_PlayerLeave).size() == 1);
            for (uint32_t t = 1; t + 1 < N; ++t) P::Step();
            CHECK(!sendTick(P::Tick() + 0) || N == 1);
            P::Place(b, px, py);
            const size_t m5 = g_net.Mark();
            P::Step();
            CHECK(sendTick(P::Tick()));
            const auto e5 = g_net.Since(m5);
            CHECK(Of(e5, a, PacketType::S2C_PlayerEnter).size() == 1);
            const auto sn = Of(e5, a, PacketType::S2C_WorldSnapshot);
            CHECK(sn.size() == 1);
            if (!sn.empty()) { const Snap s = Parse(sn[0]); CHECK(s.keyframe && Has(s, 1, b)); }
            // PlayerEnter precedes the snapshot that mentions b.
            size_t enterAt = SIZE_MAX, snapAt = SIZE_MAX;
            for (size_t i = 0; i < e5.size(); ++i) {
                if (e5[i].session != a) continue;
                if (e5[i].type == PacketType::S2C_PlayerEnter && enterAt == SIZE_MAX) enterAt = i;
                if (e5[i].type == PacketType::S2C_WorldSnapshot && snapAt == SIZE_MAX) snapAt = i;
            }
            CHECK(enterAt < snapAt);
        }
        P::SetSnapshotInterval(1);
        P::net().InjectDisconnect(a);
        P::net().InjectDisconnect(b);
        P::Pump();
    }

    // ---- 12b) Backlog drain (up to MaxCatchUpPerTick per tick) never beats the MovementRules speed budget ----
    for (uint32_t N : { 1u, 2u }) {
        P::SetSnapshotInterval(N);
        const uint32_t c = Join(N == 1 ? "mo_cu1" : "mo_cu2");
        CHECK(Player(c) != nullptr);
        if (!Player(c)) continue;
        OptIn(c);
        const float speed = PLAYER_MOVE_SPEED;
        const double allowance = speed * 0.25;  // MovementRules credit cap
        constexpr uint64_t Tms = 33;
        uint64_t now = mmo::platform::NowMs() + 100000;
        P::Place(c, 20.0f, 20.0f);
        Player(c)->movement.Reset(now);
        uint32_t seq = 0;
        float cx = 20.0f;  // client-predicted x
        auto acksOf = [&](const std::vector<NetEvent>& ev) {
            std::vector<S2C_SelfAck> v;
            for (const auto& e : Of(ev, c, PacketType::S2C_SelfAck)) v.push_back(As<S2C_SelfAck>(e));
            return v;
        };
        // Steady 30 Hz: identical to one-Move-per-tick reference (positions bit-exact, ack per tick).
        {
            MovementRules::Budget ref = Player(c)->movement;
            float rx = Player(c)->x, ry = Player(c)->y;
            bool same = true;
            for (int t = 0; t < 120; ++t) {
                now += Tms;
                cx += 0.1f;
                MoveInput(c, ++seq, cx, 20.0f);
                P::Pump();
                const size_t m = g_net.Mark();
                P::StepAt(now);
                MovementRules::Move(ref, rx, ry, cx, 20.0f, now, 1, speed, 0.5f, 0.5f, 99.5f, 99.5f);
                const auto a = acksOf(g_net.Since(m));
                same = same && a.size() == 1 && a[0].ackSeq == seq && a[0].x == rx && a[0].y == ry && Player(c)->x == rx;
            }
            CHECK(same);
            cx = Player(c)->x;
        }
        // Burst after a 300 ms stall: 8 queued inputs drain within 3 ticks; distance within speed * elapsed + allowance.
        {
            const float x0 = Player(c)->x;
            const uint64_t t0 = now;
            now += 300;
            const uint32_t first = seq + 1;
            for (int i = 0; i < 8; ++i) { cx += 0.1f; MoveInput(c, ++seq, cx, 20.0f); }
            P::Pump();
            CHECK(P::Queued(c) == 8);
            int ticks = 0;
            std::vector<uint32_t> acked;
            while (P::Queued(c) > 0 && ticks < 10) {
                if (ticks) now += Tms;
                const size_t m = g_net.Mark();
                P::StepAt(now);
                ++ticks;
                for (const auto& a : acksOf(g_net.Since(m))) acked.push_back(a.ackSeq);
            }
            CHECK(ticks <= 3);
            CHECK(!acked.empty() && acked.back() == seq);  // SelfAck = last applied seq
            for (size_t i = 1; i < acked.size(); ++i) CHECK(acked[i] > acked[i - 1]);
            CHECK(acked.front() >= first);
            const double dist = std::fabs(double(Player(c)->x) - x0);
            CHECK(dist <= speed * double(now - t0) / 1000.0 + allowance + 1e-4);
            CHECK(std::fabs(Player(c)->x - cx) < 1e-3f);  // 0.8 u is within the banked credit: fully caught up
            // Replayed / duplicate seqs: never applied twice.
            const float xb = Player(c)->x;
            for (uint32_t s2 = first; s2 <= seq; ++s2) MoveInput(c, s2, xb + 5.0f, 20.0f);
            P::Pump();
            CHECK(P::Queued(c) == 0);
            now += Tms;
            const size_t m = g_net.Mark();
            P::StepAt(now);
            CHECK(acksOf(g_net.Since(m)).empty() && Player(c)->x == xb);
        }
        // Saturated: client sends 2x rate claiming 2x speed for 10 s; never beats speed over the window, acks bounded.
        {
            const float x0 = Player(c)->x;
            const uint64_t t0 = now;
            bool bounded = true, lagOk = true;
            double maxStep = 0;
            float prev = x0;
            for (int t = 0; t < 300; ++t) {
                now += Tms;
                for (int k = 0; k < 2; ++k) { cx += 0.1f; if (cx > 95.0f) cx = 95.0f; MoveInput(c, ++seq, cx, 20.0f); }
                P::Pump();
                const size_t m = g_net.Mark();
                P::StepAt(now);
                const auto a = acksOf(g_net.Since(m));
                lagOk = lagOk && a.size() == 1 && seq - a[0].ackSeq < mmo::motion::MaxQueuedInputs;
                const double d = std::fabs(double(Player(c)->x) - x0);
                bounded = bounded && d <= speed * double(now - t0) / 1000.0 + allowance + 1e-4;
                maxStep = std::max(maxStep, std::fabs(double(Player(c)->x) - prev));
                prev = Player(c)->x;
            }
            CHECK(bounded && lagOk);
            CHECK(maxStep <= speed * Tms / 1000.0 + allowance + 1e-4);
            CHECK(P::Queued(c) <= mmo::motion::MaxQueuedInputs);
        }
        P::net().InjectDisconnect(c);
        P::Pump();
    }
    P::SetSnapshotInterval(1);

    // ---- 13) Disconnect forgets the observer ----
    {
        CHECK(P::HasObserver(vf));
        P::net().InjectDisconnect(vf);
        P::Pump();
        CHECK(!P::IsMotion(vf) && !P::HasObserver(vf));
        // logout of v
        P::net().Inject(v, PacketType::C2S_Logout, uint8_t(0));
        P::Pump();
        CHECK(!P::IsMotion(v) && !P::HasObserver(v));
        P::Step();
        CHECK(P::IsMotion(v2));
    }
    P::Settle();
}

// ---- 14) Committed MonsterDie reaches v1 observers while CommitKill is in flight (regression) ----
// DamageMonster sets isAlive=false at once, CommitKill (WorldService) answers later; BroadcastMonsterDie only reaches
// v1 sessions whose seenMonsters still holds the monster. A death-pending monster must stay in the motion AOI (not
// snapshotted, not re-announced) until the reply, else the v1 observer and the v1 killer never get S2C_MonsterDie.
// The reply is held by not pumping ingress (Step = motion tick + FlushWorldSync only).
static void PendingDeathScenario()
{
    CHECK(P::HasWorld());
    if (!P::HasWorld()) return;
    P::SetSnapshotInterval(1);
    const uint32_t k = Join("mo_pk"), o = Join("mo_po");
    CHECK(Player(k) && Player(o));
    if (!Player(k) || !Player(o)) return;
    OptIn(k);
    OptIn(o);
    MonsterEntity* m = MonsterManager::GetInstance().GetMonster(1);
    CHECK(m && m->isAlive && !P::DeathPending(1));
    if (!m || !m->isAlive) return;
    const float mx = 20.0f, my = 20.0f;  // cell (1,1): nobody else from Run() is near
    g_pins[1] = { mx, my };
    P::Place(k, mx, my);
    P::Place(o, mx + 0.5f, my);
    P::SettleWorld();
    P::Step();
    P::Step();
    CHECK(P::Seen(k, 1) && P::Seen(o, 1));
    uint32_t seq = 500;

    auto dieTo = [](const std::vector<NetEvent>& ev, uint32_t sid, uint32_t wire) {
        int n = 0;
        for (const auto& e : Of(ev, sid, PacketType::S2C_MonsterDie)) if (As<S2C_MonsterDie>(e).monsterId == wire) n++;
        return n;
    };
    auto mentions = [](const std::vector<NetEvent>& ev, uint32_t sid, uint32_t wire) {
        int n = 0;
        for (const auto& e : Of(ev, sid, PacketType::S2C_WorldSnapshot)) if (Has(Parse(e), 2, wire)) n++;
        for (const auto& e : Of(ev, sid, PacketType::S2C_MonsterSpawn)) if (As<S2C_MonsterSpawn>(e).monsterId == wire) n++;
        return n;
    };

    // (a) Committed kill, reply held across 4 FlushMotion ticks.
    {
        const int kills0 = g_kills.load();
        Player(k)->lastAttackTime = 0;
        m->hp = 1;
        const size_t mk = g_net.Mark();
        KillGateHold gate;                                 // CommitKill blocks in the worker: the reply is truly held
        CHECK(Action(k, ++seq, 1, 0, 1).result == 0);
        CHECK(!m->isAlive && P::DeathPending(1));
        for (int i = 0; i < 4; i++) P::Step();
        auto ev = g_net.Since(mk);
        CHECK(P::DeathPending(1));                         // reply still held
        CHECK(P::Seen(k, 1) && P::Seen(o, 1));            // kept in the v1 seen sets while pending
        CHECK(mentions(ev, k, 1) == 0 && mentions(ev, o, 1) == 0);  // never snapshotted / re-announced while pending
        CHECK(dieTo(ev, k, 1) == 0 && dieTo(ev, o, 1) == 0);
        const size_t mk2 = g_net.Mark();
        gate.Open();
        P::SettleWorld();                                  // CommitKill reply applied -> committed MonsterDie
        CHECK(g_kills.load() == kills0 + 1);
        CHECK(!P::DeathPending(1) && !m->isAlive);
        ev = g_net.Since(mk2);
        CHECK(dieTo(ev, o, 1) == 1);                       // the bug: 0 here without the FlushMotion pending branch
        CHECK(dieTo(ev, k, 1) == 1);
        // Next flush: the dead monster leaves the seen sets, still never snapshotted.
        const size_t mk3 = g_net.Mark();
        P::Step();
        ev = g_net.Since(mk3);
        CHECK(!P::Seen(k, 1) && !P::Seen(o, 1));
        CHECK(mentions(ev, k, 1) == 0 && mentions(ev, o, 1) == 0);
        CHECK(dieTo(ev, k, 1) == 0 && dieTo(ev, o, 1) == 0);  // exactly one in total
    }

    // (b) Refused kill: the monster stays alive, no MonsterDie to anyone. Monster 2 is moved next to the pair.
    {
        MonsterEntity* m2 = MonsterManager::GetInstance().GetMonster(2);
        CHECK(m2 && m2->isAlive && !P::DeathPending(2));
        if (!m2 || !m2->isAlive) return;
        g_pins[2] = { mx + 0.2f, my + 0.2f };
        P::Step();
        P::Step();
        CHECK(P::Seen(k, 2) && P::Seen(o, 2));
        g_killRefuse = 1;
        const int kills0 = g_kills.load();
        Player(k)->lastAttackTime = 0;
        m2->hp = 1;
        const size_t mk = g_net.Mark();
        KillGateHold gate;                                 // the refusal is computed only after the gate opens
        CHECK(Action(k, ++seq, 1, 0, 2).result == 0);
        CHECK(!m2->isAlive && P::DeathPending(2));
        for (int i = 0; i < 3; i++) P::Step();
        CHECK(P::Seen(o, 2));
        gate.Open();
        P::SettleWorld();
        CHECK(g_kills.load() == kills0 + 1 && g_killRefuse.load() == 0);
        CHECK(!P::DeathPending(2) && m2->isAlive && m2->hp >= 1);
        P::Step();
        P::Step();
        const auto ev = g_net.Since(mk);
        int dies = 0;
        for (const auto& e : ev) if (e.kind == NetEvent::Kind::Packet && e.type == PacketType::S2C_MonsterDie) dies++;
        CHECK(dies == 0);
        CHECK(P::Seen(o, 2) && P::Seen(k, 2));            // alive again: still in the AOI
    }
    CHECK(g_killGateTimeouts.load() == 0 && g_killsBlocked.load() == 0);
    P::Settle();
}

int main(int argc, char** argv)
{
    if (argc < 2) { std::printf("usage: gameserver_motion_tests <scratch dir>\n"); return 2; }
    const std::string db = std::string(argv[1]) + "/gameserver_motion.db";
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    if (!P::Start(db)) { std::printf("FAIL: Initialize failed\n"); return 1; }
    Run();
    PendingDeathScenario();
    P::Shutdown();
    std::printf("gameserver_motion_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
