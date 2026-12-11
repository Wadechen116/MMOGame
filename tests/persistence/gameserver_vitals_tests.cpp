// Player vitals wiring into GameServer (owner: Claude). Usage: gameserver_vitals_tests <scratch dir>
// Monster hit -> self PlayerUpdate (v1 and legacy), no update without a change, death = hp 0 exactly once, every
// dead-state gate, C2S_Respawn (34) / S2C_PlayerRespawn (1039), auto-respawn + minDead, Motion v1 seq continuity and
// queued-input drop across a respawn, dead logout saves hp 0 / login revives. Real GameServer + SQLite with the
// in-process fake transport of gameserver_motion_tests (copied: each test file is a standalone executable).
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
    void InjectEmpty(uint32_t id, PacketType type) { inputs_.push_back({ Input::Kind::Packet, id, type, {} }); }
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

namespace vit = mmo::core::vitals;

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
        o.bootId = 0x5679;
        o.autoRespawnMs = 0;
        o.minDeadMs = 300;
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
    // One full simulation tick (monster AI included); autosave/heartbeat checks are not due.
    static void Tick()
    {
        const uint64_t now = mmo::platform::NowMs();
        uint64_t la = now, lh = now;
        gs().SimulationTick(now, la, lh);
    }
    static uint32_t ServerTick() { return gs().motionTick.tick; }
    static void SetAuto(uint64_t autoMs, uint64_t minDeadMs) { gs().respawnCfg.autoRespawnMs = autoMs; gs().respawnCfg.minDeadMs = minDeadMs; }
    static void SetSnapshotInterval(uint32_t n) { gs().motionSnapshotInterval = n; }
    static void ApplyRecordSave(uint32_t sid) { if (auto* p = PlayerManager::GetInstance().GetPlayer(sid)) gs().SaveCharacter(sid, *p); }
};
using P = GameServerTestPeer;

static PlayerEntity* Player(uint32_t sid) { return PlayerManager::GetInstance().GetPlayer(sid); }

static void Enter(uint32_t sid, const char* user, bool reg)
{
    if (reg) {
        C2S_Register r{};
        mmo::platform::CopyStr(r.username, user);
        mmo::platform::CopyStr(r.password, "password1");
        P::net().Inject(sid, PacketType::C2S_Register, r);
        P::Settle();
    }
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
}
static uint32_t Join(const char* user) { const uint32_t sid = P::net().Connect(); Enter(sid, user, true); return sid; }

static std::vector<NetEvent> Of(const std::vector<NetEvent>& ev, uint32_t sid, PacketType t)
{
    std::vector<NetEvent> out;
    for (const auto& e : ev)
        if (e.kind == NetEvent::Kind::Packet && e.session == sid && e.type == t) out.push_back(e);
    return out;
}
static size_t CountAll(const std::vector<NetEvent>& ev, PacketType t)
{
    size_t n = 0;
    for (const auto& e : ev) if (e.kind == NetEvent::Kind::Packet && e.type == t) n++;
    return n;
}
template <typename T> static T As(const NetEvent& e) { T v{}; std::memcpy(&v, e.payload.data(), std::min(sizeof(T), e.payload.size())); return v; }

struct Snap { uint32_t tick = 0; bool keyframe = false; uint16_t part = 0, parts = 0; std::vector<MotionEntity> ents; };
static Snap Parse(const NetEvent& e)
{
    Snap s;
    S2C_WorldSnapshot h{};
    CHECK(MotionRules::Snapshot(e.payload.data(), e.payload.size()));
    std::memcpy(&h, e.payload.data(), sizeof h);
    s.tick = h.serverTick;
    s.keyframe = (h.flags & 1) != 0;
    s.part = h.partIndex;
    s.parts = h.partCount;
    for (size_t i = 0; i < h.count; i++) {
        MotionEntity m{};
        std::memcpy(&m, e.payload.data() + sizeof h + i * sizeof(MotionEntity), sizeof m);
        s.ents.push_back(m);
    }
    return s;
}
static const MotionEntity* Find(const Snap& s, uint32_t id)
{
    for (const auto& m : s.ents) if (m.kind == 1 && m.id == id) return &m;
    return nullptr;
}
static void OptIn(uint32_t sid)
{
    C2S_MotionCapabilities c{};
    c.version = 1;
    P::net().Inject(sid, PacketType::C2S_MotionCapabilities, c);
    P::Pump();
}
static void MoveInput(uint32_t sid, uint32_t seq, float x, float y)
{
    C2S_MoveInput in{};
    in.seq = seq;
    in.x = x;
    in.y = y;
    in.direction = 1;
    in.clientTimeMs = 0xffff;
    P::net().Inject(sid, PacketType::C2S_MoveInput, in);
}
static void InjectEmpty(uint32_t sid, PacketType t)
{
    P::net().InjectEmpty(sid, t);  // empty body (C2S_Respawn, like Logout): delivered with size 0
}

// Monster 1 hits `sid` once with `attack` (real UpdateMonsterAI path through onPlayerDamaged); monster 2 parked.
static void Hit(uint32_t sid, int32_t attack)
{
    auto* p = Player(sid);
    MonsterEntity* m = MonsterManager::GetInstance().GetMonster(1);
    MonsterEntity* m2 = MonsterManager::GetInstance().GetMonster(2);
    if (!p || !m || !m2) { CHECK(false); return; }
    m->isAlive = true;
    m->x = p->x + 0.5f;
    m->y = p->y;
    m->attack = attack;
    m->aggroTarget = sid;
    m->lastAttackTime = 0;
    m2->x = 95.f; m2->y = 5.f; m2->aggroTarget = 0; m2->patrolX = 95.f; m2->patrolY = 5.f;
    P::Tick();
    m->aggroTarget = 0;
    m->x = 5.f; m->y = 95.f; m->patrolX = 5.f; m->patrolY = 95.f;
    m->lastMoveTime = mmo::platform::NowMs();
    m2->lastMoveTime = mmo::platform::NowMs();
}
static void Park()
{
    for (uint32_t id : { 1u, 2u })
        if (MonsterEntity* m = MonsterManager::GetInstance().GetMonster(id)) {
            m->aggroTarget = 0;
            m->x = id == 1 ? 5.f : 95.f; m->y = id == 1 ? 95.f : 5.f;
            m->patrolX = m->x; m->patrolY = m->y;
            m->lastMoveTime = mmo::platform::NowMs();
        }
}

static std::unique_ptr<persist::IGameStore> Side(const std::string& db)
{
    std::string err;
    return store::OpenGameStore(db, 1000, err);
}
static bool DbRow(const std::string& db, int64_t cid, persist::CharacterRecord& out)
{
    auto side = Side(db);
    if (!side) return false;
    auto r = side->LoadCharacter(cid);
    if (!r) return false;
    out = r.value();
    return true;
}

static void WaitMs(uint64_t ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// Respawn point: the safe-zone centre (50,50). Old area (20,20) is beyond the 3x3-cell AOI of (50,50).
static constexpr float OX = 20.0f, OY = 20.0f, RX = 50.0f, RY = 50.0f;

// Stream order around a respawn, for one observer: every snapshot part before 1039 is a complete snapshot, no part of
// an old tick after it, and the first snapshot after it is a keyframe at tick >= respawnTick.
// expect1039 false: an observer of the NEW view only (it gets PlayerEnter, not 1039): the boundary is respawnTick.
static void CheckOrder(const std::vector<NetEvent>& ev, uint32_t sid, uint32_t respawnTick, bool expectSnapAfter, bool expect1039 = true)
{
    bool seen1039 = false, firstAfter = true;
    uint32_t lastTickBefore = 0;
    uint16_t openParts = 0, nextPart = 0;
    for (const auto& e : ev) {
        if (e.kind != NetEvent::Kind::Packet || e.session != sid) continue;
        if (e.type == PacketType::S2C_PlayerRespawn) {
            CHECK(openParts == 0);  // never inside a multipart snapshot
            seen1039 = true;
            continue;
        }
        if (e.type != PacketType::S2C_WorldSnapshot) continue;
        const Snap s = Parse(e);
        if (!expect1039 && !seen1039 && s.tick >= respawnTick) seen1039 = true;
        if (s.part == 0) { openParts = s.parts; nextPart = 0; }
        CHECK(s.part == nextPart);  // contiguous parts
        nextPart++;
        if (nextPart == openParts) openParts = 0;
        if (!seen1039) { lastTickBefore = s.tick; continue; }
        CHECK(s.tick >= respawnTick && s.tick > lastTickBefore);
        if (firstAfter && s.part == 0) { CHECK(s.keyframe); firstAfter = false; }
    }
    if (!seen1039 || (expectSnapAfter && firstAfter)) std::printf("  CheckOrder session %u tick %u\n", sid, respawnTick);
    CHECK(seen1039);
    if (expectSnapAfter) CHECK(!firstAfter);
}

static void RunAll(const std::string& db)
{
    // v: Motion v1 subject; l: legacy subject; ol/ov: legacy / v1 observers at the old area;
    // tl/tv: legacy / v1 observers at the respawn point.
    const uint32_t v = Join("vt_v"), l = Join("vt_l"), ol = Join("vt_ol"), ov = Join("vt_ov"), tl = Join("vt_tl"), tv = Join("vt_tv");
    CHECK(Player(v) && Player(l) && Player(ol) && Player(ov) && Player(tl) && Player(tv));
    if (!Player(v) || !Player(l) || !Player(ol) || !Player(ov) || !Player(tl) || !Player(tv)) return;
    OptIn(v);
    OptIn(ov);
    OptIn(tv);
    P::Place(v, OX, OY);
    P::Place(l, OX + 1.f, OY);
    P::Place(ol, OX, OY + 1.f);
    P::Place(ov, OX + 1.f, OY + 1.f);
    P::Place(tl, RX + 2.f, RY);
    P::Place(tv, RX, RY + 2.f);
    Park();
    P::Tick();
    P::Tick();

    // ---- 1) Monster hit: self PlayerUpdate with the lowered hp (v1 and legacy); observers get the public update ----
    for (uint32_t who : { v, l }) {
        const int32_t before = Player(who)->hp;
        size_t mk = g_net.Mark();
        Hit(who, 30);
        auto ev = g_net.Since(mk);
        const int32_t after = Player(who)->hp;
        CHECK(after < before && after > 0);
        CHECK(Player(who)->vitals.hp == after && !Player(who)->vitals.dead);
        auto self = Of(ev, who, PacketType::S2C_PlayerUpdate);
        CHECK(self.size() == 1);
        if (!self.empty()) CHECK(As<S2C_PlayerUpdate>(self[0]).playerId == who && As<S2C_PlayerUpdate>(self[0]).hp == after);
        for (uint32_t obs : { ol, ov }) {
            auto o = Of(ev, obs, PacketType::S2C_PlayerUpdate);
            CHECK(o.size() == 1 && As<S2C_PlayerUpdate>(o[0]).playerId == who && As<S2C_PlayerUpdate>(o[0]).hp == after);
        }
        CHECK(Of(ev, tl, PacketType::S2C_PlayerUpdate).empty());  // out of AOI
    }

    // ---- 2) Nothing changed: no PlayerUpdate at all ----
    {
        size_t mk = g_net.Mark();
        Park();
        for (int i = 0; i < 3; i++) P::Tick();
        CHECK(CountAll(g_net.Since(mk), PacketType::S2C_PlayerUpdate) == 0);
    }

    // ---- 3) Motion v1 seq before death, then death: hp == 0 exactly once ----
    MoveInput(v, 10, OX + 0.1f, OY);
    P::Pump();
    {
        size_t mk = g_net.Mark();
        P::Tick();
        auto acks = Of(g_net.Since(mk), v, PacketType::S2C_SelfAck);
        CHECK(acks.size() == 1 && As<S2C_SelfAck>(acks[0]).ackSeq == 10 && !(As<S2C_SelfAck>(acks[0]).flags & 2));
    }
    uint32_t deathTick = 0;
    for (uint32_t who : { v, l }) {
        size_t mk = g_net.Mark();
        Hit(who, 100000);
        for (int i = 0; i < 3; i++) { Hit(who, 100000); P::Tick(); }  // further hits are refused (dead)
        auto ev = g_net.Since(mk);
        CHECK(Player(who)->hp == 0 && Player(who)->vitals.dead);
        auto self = Of(ev, who, PacketType::S2C_PlayerUpdate);
        CHECK(self.size() == 1);
        if (!self.empty()) CHECK(As<S2C_PlayerUpdate>(self[0]).hp == 0);
        for (uint32_t obs : { ol, ov }) {
            auto o = Of(ev, obs, PacketType::S2C_PlayerUpdate);
            CHECK(o.size() == 1 && !o.empty() && As<S2C_PlayerUpdate>(o[0]).hp == 0);
        }
        // Snapshot state 3 for the v1 observer
        auto sn = Of(ev, ov, PacketType::S2C_WorldSnapshot);
        CHECK(!sn.empty());
        if (!sn.empty()) { const Snap s = Parse(sn.back()); const MotionEntity* e = Find(s, who); CHECK(e && e->state == 3); }
        deathTick = P::ServerTick();
    }
    (void)deathTick;

    // ---- 4) Every gated action is refused while dead; chat / timesync stay allowed ----
    {
        PlayerEntity* pl = Player(l);
        pl->inventory[0].itemId = 12; pl->inventory[0].quantity = 1;   // Healing Potion
        pl->inventory[1].itemId = 1;  pl->inventory[1].quantity = 1;   // Rusty Sword
        MonsterEntity* m = MonsterManager::GetInstance().GetMonster(1);
        m->x = pl->x + 0.5f; m->y = pl->y; m->isAlive = true;
        const float lx = pl->x, ly = pl->y;
        size_t mk = g_net.Mark();
        C2S_Attack a{}; a.targetId = 1;
        P::net().Inject(l, PacketType::C2S_Attack, a);
        C2S_UseSkill sk{}; sk.skillId = Player(l)->skills.empty() ? 0 : Player(l)->skills[0].skillId; sk.targetId = 1;
        P::net().Inject(l, PacketType::C2S_UseSkill, sk);
        C2S_UseItem ui{}; ui.itemId = 12;
        P::net().Inject(l, PacketType::C2S_UseItem, ui);
        C2S_EquipItem eq{}; eq.itemId = 1;
        P::net().Inject(l, PacketType::C2S_EquipItem, eq);
        C2S_PickupItem pk{}; pk.itemEntityId = 1;
        P::net().Inject(l, PacketType::C2S_PickupItem, pk);
        C2S_Move mv{}; mv.x = lx + 0.2f; mv.y = ly; mv.direction = 1;
        P::net().Inject(l, PacketType::C2S_Move, mv);
        C2S_Chat chat{}; chat.channel = 0; mmo::platform::CopyStr(chat.message, "still here");
        P::net().Inject(l, PacketType::C2S_Chat, chat);
        P::Pump();
        MoveInput(v, 11, OX + 0.3f, OY);   // v1 move while dead
        C2S_ActionV1 av{}; av.castSeq = 1; av.kind = 1; av.targetId = 1;
        P::net().Inject(v, PacketType::C2S_ActionV1, av);
        C2S_TimeSync ts{}; ts.clientTimeMs = 1;
        P::net().Inject(v, PacketType::C2S_TimeSync, ts);
        P::Pump();
        P::Tick();
        auto ev = g_net.Since(mk);
        CHECK(Of(ev, l, PacketType::S2C_DamageResult).empty());
        CHECK(pl->inventory[0].itemId == 12 && pl->inventory[0].quantity == 1);   // potion not used
        CHECK(pl->inventory[1].itemId == 1 && pl->equipment[0].itemId == 0);      // not equipped
        CHECK(pl->hp == 0 && pl->vitals.dead);
        CHECK(pl->x == lx && pl->y == ly);                                         // legacy move refused
        auto pm = Of(ev, l, PacketType::S2C_PlayerMove);                           // self correction as today
        CHECK(!pm.empty() && As<S2C_PlayerMove>(pm.back()).x == lx);
        CHECK(Of(ev, l, PacketType::S2C_Error).empty());                           // pickup refused before any reply
        CHECK(!Of(ev, l, PacketType::S2C_ChatMessage).empty());                    // chat allowed
        auto acks = Of(ev, v, PacketType::S2C_SelfAck);
        CHECK(acks.size() == 1 && !acks.empty() && As<S2C_SelfAck>(acks[0]).ackSeq == 11 && (As<S2C_SelfAck>(acks[0]).flags & 2));
        auto ar = Of(ev, v, PacketType::S2C_ActionResult);
        CHECK(ar.size() == 1 && !ar.empty() && As<S2C_ActionResult>(ar[0]).result == 5);
        CHECK(Of(ev, v, PacketType::S2C_TimeSync).size() == 1);                   // timesync allowed
        for (auto g : { vit::GatedAction::Move, vit::GatedAction::Attack, vit::GatedAction::UseSkill, vit::GatedAction::UseItem,
                        vit::GatedAction::EquipItem, vit::GatedAction::UnequipItem, vit::GatedAction::PickupItem,
                        vit::GatedAction::DropItem, vit::GatedAction::EnterPortal, vit::GatedAction::Trade })
            CHECK(vit::CheckAction(pl->vitals, g) == vit::VitalsRefusal::Dead);
        Park();
    }

    // ---- 5) Manual respawn (C2S 34): too early ignored; queued inputs dropped; seq continues; 1039 + PlayerUpdate ----
    {
        P::SetAuto(0, 300);
        const uint64_t dead0 = Player(v)->vitals.deathMs;
        size_t mk = g_net.Mark();
        InjectEmpty(v, PacketType::C2S_Respawn);
        P::Pump();
        if (mmo::platform::NowMs() - dead0 < 300) {
            CHECK(Of(g_net.Since(mk), v, PacketType::S2C_PlayerRespawn).empty());
            CHECK(Player(v)->vitals.dead);
        }
        WaitMs(350);
        P::Tick();
        mk = g_net.Mark();
        MoveInput(v, 12, OX + 0.4f, OY);   // queued before the respawn: must never apply
        MoveInput(v, 13, OX + 0.5f, OY);
        InjectEmpty(v, PacketType::C2S_Respawn);
        InjectEmpty(v, PacketType::C2S_Respawn);   // duplicate: idempotent
        P::Pump();
        const uint32_t respawnTick = P::ServerTick();
        CHECK(!Player(v)->vitals.dead && Player(v)->hp == Player(v)->currentStats.maxHp);
        CHECK(Player(v)->x == RX && Player(v)->y == RY);
        P::Tick();
        P::Tick();
        auto ev = g_net.Since(mk);
        auto rs = Of(ev, v, PacketType::S2C_PlayerRespawn);
        CHECK(rs.size() == 1);
        if (!rs.empty()) {
            const auto r = As<S2C_PlayerRespawn>(rs[0]);
            CHECK(r.playerId == v && r.x == RX && r.y == RY && r.hp == r.maxHp && r.hp > 0 && PortalRules::Valid(r));
        }
        for (uint32_t obs : { ol, ov }) CHECK(Of(ev, obs, PacketType::S2C_PlayerRespawn).size() == 1);  // old view
        auto pu = Of(ev, v, PacketType::S2C_PlayerUpdate);
        CHECK(pu.size() == 1 && !pu.empty() && As<S2C_PlayerUpdate>(pu[0]).hp > 0);
        CHECK(Of(ev, v, PacketType::S2C_SelfAck).empty());   // 12/13 dropped: no ack, no move
        CHECK(Player(v)->x == RX && Player(v)->y == RY);
        // observers: legacy old view -> PlayerLeave, legacy new view -> PlayerEnter at the respawn point
        bool left = false; for (auto& e : Of(ev, ol, PacketType::S2C_PlayerLeave)) left |= As<S2C_PlayerLeave>(e).playerId == v;
        CHECK(left);
        bool entered = false;
        for (auto& e : Of(ev, tl, PacketType::S2C_PlayerEnter)) { auto pe = As<S2C_PlayerEnter>(e); if (pe.playerId == v) entered = pe.x == RX && pe.y == RY; }
        CHECK(entered);
        // v1 new-view observer sees v at the respawn point in a keyframe
        auto sn = Of(ev, tv, PacketType::S2C_WorldSnapshot);
        bool seen = false; for (auto& e : sn) { Snap s = Parse(e); if (const MotionEntity* me = Find(s, v)) seen = me->qx == (int32_t)(RX * 64) && me->qy == (int32_t)(RY * 64) && me->state != 3; }
        CHECK(seen);
        for (uint32_t obs : { v, ov }) CheckOrder(ev, obs, respawnTick, true);
        CheckOrder(ev, tv, respawnTick, true, false);
        CheckOrder(ev, ol, respawnTick, false);
        // retransmit of a dropped seq is stale; seq 14 (continuing) is accepted and acked at the new position
        mk = g_net.Mark();
        MoveInput(v, 13, RX + 0.2f, RY);
        P::Pump();
        P::Tick();
        CHECK(Of(g_net.Since(mk), v, PacketType::S2C_SelfAck).empty());
        WaitMs(100);  // movement budget is earned by server time
        mk = g_net.Mark();
        MoveInput(v, 14, RX + 0.1f, RY);
        P::Pump();
        P::Tick();
        auto acks = Of(g_net.Since(mk), v, PacketType::S2C_SelfAck);
        CHECK(acks.size() == 1);
        if (!acks.empty()) {
            const auto a = As<S2C_SelfAck>(acks[0]);
            if (a.ackSeq != 14 || (a.flags & 2) || std::fabs(a.x - (RX + 0.1f)) >= 0.01f) std::printf("  ack seq=%u flags=%u x=%.3f y=%.3f\n", a.ackSeq, a.flags, a.x, a.y);
            CHECK(a.ackSeq == 14 && !(a.flags & 2) && std::fabs(a.x - (RX + 0.1f)) < 0.01f && a.y == RY);
        }
        // saved through the normal path
        P::Settle(6);
        persist::CharacterRecord row;
        CHECK(DbRow(db, Player(v)->characterDbId, row) && row.hp > 0 && std::fabs(row.x - RX) < 0.5f && std::fabs(row.y - RY) < 0.5f);
        // a respawn request while alive changes nothing
        mk = g_net.Mark();
        InjectEmpty(v, PacketType::C2S_Respawn);
        P::Pump();
        CHECK(CountAll(g_net.Since(mk), PacketType::S2C_PlayerRespawn) == 0);
    }

    // ---- 6) Auto-respawn of the legacy player l (minDead 400 > auto 100: minDead wins) ----
    {
        P::Place(ol, OX, OY + 1.f);
        P::Tick();
        // l died during 3); kill clock restarts with a fresh life: respawn l manually is not needed, l is still dead.
        CHECK(Player(l)->vitals.dead);
        Player(l)->vitals.deathMs = mmo::platform::NowMs();  // test: restart the dead clock now
        P::SetAuto(100, 400);
        size_t mk = g_net.Mark();
        WaitMs(150);
        P::Tick();
        CHECK(Player(l)->vitals.dead);                                       // auto 100 < minDead 400: not yet
        CHECK(Of(g_net.Since(mk), l, PacketType::S2C_PlayerRespawn).empty());
        WaitMs(300);
        mk = g_net.Mark();
        const uint32_t respawnTick = P::ServerTick() + 1;
        P::Tick();
        P::Tick();
        auto ev = g_net.Since(mk);
        CHECK(!Player(l)->vitals.dead && Player(l)->hp > 0 && Player(l)->x == RX && Player(l)->y == RY);
        CHECK(Of(ev, l, PacketType::S2C_PlayerRespawn).size() == 1);
        auto pu = Of(ev, l, PacketType::S2C_PlayerUpdate);
        CHECK(pu.size() == 1 && !pu.empty() && As<S2C_PlayerUpdate>(pu[0]).hp > 0);
        auto pm = Of(ev, l, PacketType::S2C_PlayerMove);                      // legacy self teleport
        CHECK(!pm.empty() && As<S2C_PlayerMove>(pm.back()).x == RX);
        bool entered = false;
        for (auto& e : Of(ev, tl, PacketType::S2C_PlayerEnter)) { auto pe = As<S2C_PlayerEnter>(e); if (pe.playerId == l) entered = pe.x == RX; }
        CHECK(entered);                                                       // observer sees the move
        CHECK(Of(ev, ol, PacketType::S2C_PlayerRespawn).size() == 1);
        CheckOrder(ev, tv, respawnTick, true, false);
        P::Settle(6);
        persist::CharacterRecord row;
        CHECK(DbRow(db, Player(l)->characterDbId, row) && row.hp > 0 && std::fabs(row.x - RX) < 0.5f);
        P::SetAuto(0, 300);
    }

    // ---- 7) Snapshot interval 2: ordering + keyframe for self and observers ----
    {
        P::SetSnapshotInterval(2);
        P::Place(v, OX, OY);
        P::Place(ov, OX + 1.f, OY + 1.f);
        P::Place(tv, RX, RY + 2.f);
        for (int i = 0; i < 4; i++) P::Tick();
        Hit(v, 100000);
        CHECK(Player(v)->vitals.dead);
        for (int i = 0; i < 3; i++) P::Tick();
        WaitMs(350);
        size_t mk = g_net.Mark();
        P::Tick();
        InjectEmpty(v, PacketType::C2S_Respawn);
        P::Pump();
        const uint32_t respawnTick = P::ServerTick();
        for (int i = 0; i < 4; i++) P::Tick();
        auto ev = g_net.Since(mk);
        CHECK(!Player(v)->vitals.dead);
        for (uint32_t obs : { v, ov }) CheckOrder(ev, obs, respawnTick, true);
        CheckOrder(ev, tv, respawnTick, true, false);
        P::SetSnapshotInterval(1);
    }

    // ---- 8) Dead logout saves hp 0; login keeps today's restore (alive at full hp) ----
    {
        Park();
        P::Place(l, OX, OY);  // out of the safe zone (monsters never hit there)
        P::Tick();
        Hit(l, 100000);
        CHECK(Player(l)->vitals.dead);
        const int64_t cid = Player(l)->characterDbId;
        P::net().InjectDisconnect(l);
        P::Settle(8);
        persist::CharacterRecord row;
        CHECK(DbRow(db, cid, row) && row.hp == 0);
        const uint32_t l2 = P::net().Connect();
        Enter(l2, "vt_l", false);
        CHECK(Player(l2) && Player(l2)->characterCreated);
        if (Player(l2)) CHECK(!Player(l2)->vitals.dead && Player(l2)->hp == Player(l2)->currentStats.maxHp && Player(l2)->hp > 0);
    }
    P::Settle();
}

int main(int argc, char** argv)
{
    if (argc < 2) { std::printf("usage: gameserver_vitals_tests <scratch dir>\n"); return 2; }
    const std::string db = std::string(argv[1]) + "/gameserver_vitals.db";
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    if (!P::Start(db)) { std::printf("FAIL: Initialize failed\n"); return 1; }
    RunAll(db);
    P::Shutdown();
    std::printf("gameserver_vitals_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
