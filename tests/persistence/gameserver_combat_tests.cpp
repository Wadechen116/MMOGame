// Combat input validation ordering (owner: Claude). Usage: gameserver_combat_tests <scratch dir>
// A rejected skill cast (unknown/dead target, out of range) must not spend MP or start the cooldown; a rejected basic
// attack must not start the attack cooldown. Real GameServer + SQLite, the in-process fake transport of
// map_social_core_tests (copied: each test file is a standalone executable).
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
#include <variant>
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

#include <deque>
#include <filesystem>
#include <set>

#include "sqlite3.h"

using namespace mmo;

// ---- EXP store/memory oracle: world store wrapper (owner: Claude) ----
// Pass-through unless a mode is armed for the NEXT CommitKill:
//   Unknown: the kill is committed by the real store, then the reply is "lost" (Io) -> the server must reload.
//   Replay : the kill is committed, then the SAME request is sent again; the store's replay answer (replayed=true,
//            characterDataVersion 0) is what the server receives (duplicate RequestId).
// After every successful commit the characters row the store just wrote is read back (own SQLite connection, WAL),
// i.e. the committed authoritative (level, exp, data_version) of the killer.
enum class KillMode { Pass, Unknown, Replay };
static std::atomic<int> g_killMode{ (int)KillMode::Pass };
static std::string g_dbPath;
struct DbRow { bool ok = false; int64_t level = 0, exp = -1, dataVersion = -1; };
static std::mutex g_rowMu;
static DbRow g_committedRow;
static int g_replayedSeen = 0;
static mmo::store::RequestId g_lost{};
// Respawn-race latch (Codex 042): holds the NEXT CommitKill either before the store call (Before) or after the
// commit with the reply withheld (After). Bounded wait: a forgotten Open() fails instead of hanging.
enum class Gate { None, Before, After };
static std::mutex g_gateMu;
static std::condition_variable g_gateCv;
static Gate g_gate = Gate::None;
static bool g_gateClosed = false, g_gateReached = false, g_gateTimeout = false;
static void GateWait()
{
    std::unique_lock<std::mutex> l(g_gateMu);
    g_gateReached = true;
    g_gateCv.notify_all();
    if (!g_gateCv.wait_for(l, std::chrono::seconds(30), [] { return !g_gateClosed; })) g_gateTimeout = true;
}
static bool g_lostValid = false;
static DbRow ReadRow(int64_t characterId)
{
    DbRow r;
    sqlite3* h = nullptr;
    if (sqlite3_open_v2(g_dbPath.c_str(), &h, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) { sqlite3_close(h); return r; }
    sqlite3_busy_timeout(h, 5000);
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(h, "SELECT level, exp, data_version FROM characters WHERE id=?1", -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, characterId);
        if (sqlite3_step(st) == SQLITE_ROW) {
            r.ok = true;
            r.level = sqlite3_column_int64(st, 0);
            r.exp = sqlite3_column_int64(st, 1);
            r.dataVersion = sqlite3_column_int64(st, 2);
        }
    }
    sqlite3_finalize(st);
    sqlite3_close(h);
    return r;
}
class ExpOracleWorldStore final : public mmo::store::IWorldStore {
public:
    explicit ExpOracleWorldStore(std::unique_ptr<mmo::store::IWorldStore> in) : in_(std::move(in)) {}
    template <typename T> using R = mmo::store::WResult<T>;
    R<mmo::store::Lease> Acquire(const mmo::store::RegionKey& r, const mmo::store::NodeIdentity& w, uint32_t t) override { return in_->Acquire(r, w, t); }
    R<mmo::store::Lease> Renew(const mmo::store::Fence& f, uint32_t t) override { return in_->Renew(f, t); }
    R<mmo::persist::Unit> Release(const mmo::store::Fence& f) override { return in_->Release(f); }
    R<uint64_t> Append(const mmo::store::Fence& f, const mmo::store::RequestId& q, uint64_t s, std::vector<mmo::store::Event> e,
                       const std::vector<mmo::store::EntityState>& u) override { return in_->Append(f, q, s, std::move(e), u); }
    R<mmo::store::KillOutcome> CommitKill(const mmo::store::Fence& f, uint64_t s, const mmo::store::KillRequest& k) override
    {
        {
            // The lost request: every WorldService retry of it (same RequestId) is lost too, so the Io really
            // reaches OnKillReply as an unknown outcome (a single lost reply is absorbed by the worker's retry,
            // which then receives the store's replay answer).
            std::lock_guard<std::mutex> l(g_rowMu);
            if (g_lostValid && k.request.hi == g_lost.hi && k.request.lo == g_lost.lo) return mmo::store::WErr::Io;
        }
        const KillMode mode = (KillMode)g_killMode.exchange((int)KillMode::Pass);
        Gate gate;
        { std::lock_guard<std::mutex> l(g_gateMu); gate = g_gate; g_gate = Gate::None; }
        if (gate == Gate::Before) GateWait();
        auto r = in_->CommitKill(f, s, k);
        if (gate == Gate::After) {
            { std::lock_guard<std::mutex> l(g_rowMu); g_committedRow = ReadRow(k.killerCharacterId); }
            GateWait();
        }
        if (!std::holds_alternative<mmo::store::KillOutcome>(r)) return r;
        { std::lock_guard<std::mutex> l(g_rowMu); g_committedRow = ReadRow(k.killerCharacterId); }
        if (mode == KillMode::Unknown) {
            std::lock_guard<std::mutex> l(g_rowMu);
            g_lost = k.request;
            g_lostValid = true;
            return mmo::store::WErr::Io;
        }
        if (mode == KillMode::Replay) {
            auto again = in_->CommitKill(f, s, k);  // duplicate request id: the store's idempotent answer
            if (std::holds_alternative<mmo::store::KillOutcome>(again) && std::get<mmo::store::KillOutcome>(again).replayed) { std::lock_guard<std::mutex> l(g_rowMu); ++g_replayedSeen; }
            return again;
        }
        return r;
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

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); std::fflush(stdout); } } while (0)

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
        g_dbPath = db;
        o.testWrapWorldStore = [](std::unique_ptr<mmo::store::IWorldStore> st) -> std::unique_ptr<mmo::store::IWorldStore> {
            return std::make_unique<ExpOracleWorldStore>(std::move(st));
        };
        return gs().Initialize(o);
    }
    static void Pump() { gs().PumpIngress(); }
    static void Settle(int rounds = 4)
    {
        for (int i = 0; i < rounds; i++) { Pump(); gs().persistence->Flush(); }
        Pump();
    }
    static void SettleWorld(int rounds = 8)
    {
        for (int i = 0; i < rounds; i++) {
            Pump();
            gs().persistence->Flush();
            if (gs().worldSvc) gs().worldSvc->Flush();
        }
        Pump();
    }
    static void Shutdown() { gs().ShutdownGracefully(); }
    // Teleports a player (authoritative position + AOI grid), as a move would, without flushing the world sync.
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
    static void FlushWorld() { gs().FlushWorldSync(); }
    static bool Drop(uint64_t entityId, uint32_t itemId, float x, float y, uint32_t killer)
    { return gs().ShowWorldItem(entityId, 1, itemId, x, y, true, killer); }
    static void Pickup(uint32_t wire, uint32_t by) { gs().RemoveWorldItem(wire, by); }
    static void ExpireAll() { gs().ExpireGroundItems(mmo::platform::NowMs() + 24ull * 3600 * 1000); }
    static void MonsterDie(uint32_t wire, uint32_t killer) { gs().BroadcastMonsterDie(wire, killer, 0, 0); }
    static void LevelUp(uint32_t sid) { gs().SendLevelUp(sid, *PlayerManager::GetInstance().GetPlayer(sid)); }
    static auto& LeaveHook() { return gs().testOnGroundItemsLeave; }
    static auto& ItemViews() { return gs().itemViews; }
    static auto& ChatScope() { return gs().chatScope; }
    static mmo::core::party::PartyCore& Parties() { return gs().PartiesForTest(); }
    static void Save(uint32_t sid) { gs().SaveCharacter(sid, *PlayerManager::GetInstance().GetPlayer(sid)); }
    static void Reload(uint32_t sid)
    {
        auto* p = PlayerManager::GetInstance().GetPlayer(sid);
        gs().saves->HoldForReload(p->characterDbId, p->accountDbId);
    }
    static bool Held(int64_t id) { return gs().saves->IsHeld(id) || gs().reloads.count(id) != 0; }
    static bool SavesPending(int64_t id) { return gs().saves->HasPending(id); }
    static void RespawnDue(MonsterEntity& m) { gs().OnRespawnDue(m); }
    static bool KillPending(uint32_t wire) { return gs().MonsterDeathPending(wire); }
    static void SetPenalty(uint32_t permille, uint64_t minDeadMs) { gs().respawnCfg.xpPenaltyPermille = permille; gs().respawnCfg.minDeadMs = minDeadMs; }
    static void Die(uint32_t sid) { auto* p = Player(sid); gs().OnMonsterHitPlayer(sid, *p, p->vitals.hp + 1000000, mmo::platform::NowMs(), 0); }
    static void RespawnRequest(uint32_t sid) { gs().HandleRespawnRequest(NetworkManager::GetInstance().GetSession(sid)); }
    static void FlushPersistence() { gs().persistence->Flush(); }
    static PlayerEntity* Player(uint32_t sid) { return PlayerManager::GetInstance().GetPlayer(sid); }
    static size_t PendingCount() { return gs().pendingRespawns.size(); }
    static GameServer::RespawnDeferStats Defer() { return gs().respawnDefer; }
    static uint64_t Respawns() { return gs().vitalsStats.respawns; }
    static void SetAuto(uint64_t ms) { gs().respawnCfg.autoRespawnMs = ms; }
    static void AutoDue(uint64_t now) { gs().AutoRespawnDue(now); }
    static void FreezePortal(uint32_t sid, bool frozen)
    {
        if (frozen) gs().portalFrozen.insert(sid);
        else gs().portalFrozen.erase(sid);
    }
    static void Disconnect(uint32_t sid) { gs().OnDisconnect(NetworkManager::GetInstance().GetSession(sid)); }
};
using P = GameServerTestPeer;

static PlayerEntity* Player(uint32_t sid) { return PlayerManager::GetInstance().GetPlayer(sid); }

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
    cc.characterClass = (uint8_t)CharacterClass::Warrior;
    P::net().Inject(sid, PacketType::C2S_CreateCharacter, cc);
    P::Settle();
    return sid;
}

static SkillInfo* Skill(PlayerEntity* p, uint32_t id)
{
    for (auto& s : p->skills) if (s.skillId == id) return &s;
    return nullptr;
}
static SkillData Data(uint32_t id)
{
    for (auto& s : ItemDatabase::GetInstance().GetClassSkills(CharacterClass::Warrior)) if (s.id == id) return s;
    return SkillData{};
}
// Injects a skill cast and dispatches it immediately (no persistence flush in between).
static void Cast(uint32_t sid, uint32_t skillId, uint32_t target)
{
    C2S_UseSkill u{};
    u.skillId = skillId;
    u.targetId = target;
    P::net().Inject(sid, PacketType::C2S_UseSkill, u);
    P::Pump();
}
static void Attack(uint32_t sid, uint32_t target)
{
    C2S_Attack a{};
    a.targetId = target;
    P::net().Inject(sid, PacketType::C2S_Attack, a);
    P::Pump();
}

static void Run()
{
    const uint32_t a = Join("alice", "Alice");
    PlayerEntity* p = Player(a);
    CHECK(p != nullptr && p->characterCreated);
    if (!p) return;
    const uint32_t kSlash = 1;
    const SkillData slash = Data(kSlash);
    CHECK(slash.id == kSlash && slash.mpCost > 0 && slash.cooldown > 0 && slash.range > 0);
    SkillInfo* si = Skill(p, kSlash);
    CHECK(si != nullptr);
    if (!si) return;
    MonsterEntity* m = MonsterManager::GetInstance().GetMonster(1);
    CHECK(m != nullptr && m->isAlive);
    if (!m) return;
    p->mp = p->currentStats.maxMp;
    CHECK(p->mp >= (int32_t)slash.mpCost * 2);

    // 1) Out of range: nothing spent, cooldown not started, monster untouched.
    p->x = m->x + slash.range + 20.0f;
    p->y = m->y;
    int32_t mp0 = p->mp, hp0 = m->hp;
    Cast(a, kSlash, m->id);
    CHECK(p->mp == mp0);
    CHECK(si->lastUsedTime == 0);
    CHECK(m->hp == hp0);

    // 2) Unknown target: unchanged.
    Cast(a, kSlash, 999999);
    CHECK(p->mp == mp0);
    CHECK(si->lastUsedTime == 0);

    // 3) Dead target: unchanged.
    MonsterEntity* m2 = MonsterManager::GetInstance().GetMonster(2);
    CHECK(m2 != nullptr);
    if (m2) {
        p->x = m2->x;
        p->y = m2->y;
        m2->isAlive = false;
        Cast(a, kSlash, m2->id);
        CHECK(p->mp == mp0);
        CHECK(si->lastUsedTime == 0);
        m2->isAlive = true;
    }

    // 4) Unknown skill id: unchanged.
    p->x = m->x;
    p->y = m->y;
    Cast(a, 9999, m->id);
    CHECK(p->mp == mp0);
    CHECK(si->lastUsedTime == 0);

    // 5) Valid in-range cast right after the rejects (still usable immediately): MP spent, cooldown started, hit.
    m->hp = m->maxHp;
    hp0 = m->hp;
    const uint64_t before = mmo::platform::NowMs();
    Cast(a, kSlash, m->id);
    CHECK(p->mp == mp0 - (int32_t)slash.mpCost);
    CHECK(si->lastUsedTime >= before);
    CHECK(m->hp < hp0 || !m->isAlive);

    // 6) Cast again during cooldown: rejected, nothing more spent.
    const int32_t mp1 = p->mp;
    const uint64_t used = si->lastUsedTime;
    if (m->isAlive) {
        Cast(a, kSlash, m->id);
        CHECK(p->mp == mp1);
        CHECK(si->lastUsedTime == used);
    }

    // 7) Not enough MP (cooldown cleared): rejected, unchanged.
    si->lastUsedTime = 0;
    p->mp = (int32_t)slash.mpCost - 1;
    if (m->isAlive) {
        Cast(a, kSlash, m->id);
        CHECK(p->mp == (int32_t)slash.mpCost - 1);
        CHECK(si->lastUsedTime == 0);
    }
    p->mp = p->currentStats.maxMp;

    // 8) Basic attack: out-of-range / unknown target does not start the attack cooldown; in range does.
    MonsterEntity* t = (m->isAlive) ? m : m2;
    CHECK(t != nullptr && t->isAlive);
    if (t && t->isAlive) {
        p->lastAttackTime = 0;
        p->x = t->x + ATTACK_RANGE + 20.0f;
        p->y = t->y;
        const int32_t thp = t->hp;
        Attack(a, t->id);
        CHECK(p->lastAttackTime == 0);
        CHECK(t->hp == thp);
        Attack(a, 999999);
        CHECK(p->lastAttackTime == 0);
        p->x = t->x;
        p->y = t->y;
        t->hp = t->maxHp;
        Attack(a, t->id);
        CHECK(p->lastAttackTime != 0);
    }
    P::Settle();
}

// ---- AOI combat fan-out ----
static std::vector<NetEvent> Of(const std::vector<NetEvent>& ev, uint32_t sid, PacketType t)
{
    std::vector<NetEvent> out;
    for (const auto& e : ev)
        if (e.kind == NetEvent::Kind::Packet && e.session == sid && e.type == t) out.push_back(e);
    return out;
}
template <typename T> static T As(const NetEvent& e) { T v{}; std::memcpy(&v, e.payload.data(), std::min(sizeof(T), e.payload.size())); return v; }

static void HitOnce(uint32_t sid, MonsterEntity* t)
{
    Player(sid)->lastAttackTime = 0;
    t->hp = t->maxHp;
    Attack(sid, t->id);
}

static void RunAoi()
{
    const size_t logStart = g_net.Mark();
    const uint32_t a = Join("aoi_a", "AoiA");
    const uint32_t b = Join("aoi_b", "AoiB");
    const uint32_t c = Join("aoi_c", "AoiC");
    const uint32_t d = Join("aoi_d", "AoiD");
    PlayerEntity* pa = Player(a);
    CHECK(pa && Player(b) && Player(c) && Player(d));
    if (!pa || !Player(b) || !Player(c) || !Player(d)) return;
    MonsterEntity* t = MonsterManager::GetInstance().GetMonster(1);
    if (!t || !t->isAlive) t = MonsterManager::GetInstance().GetMonster(2);
    CHECK(t != nullptr && t->isAlive);
    if (!t || !t->isAlive) return;
    const float farX = t->x < 50.0f ? 95.0f : 2.0f, farY = t->y < 50.0f ? 95.0f : 2.0f;
    P::Place(a, t->x, t->y);
    P::Place(b, t->x, t->y);   // near: same AOI cell as the attacker
    P::Place(c, farX, farY);   // far: outside the attacker's 3x3 cells
    P::Place(d, farX, farY);   // far for now; walks in later (ordering)
    P::FlushWorld();

    // 9) First hit: DamageResult to attacker + near observer only; the first PlayerUpdate (never sent to observers
    //    yet) likewise. The far observers get nothing.
    size_t mk = g_net.Mark();
    HitOnce(a, t);
    auto ev = g_net.Since(mk);
    CHECK(Of(ev, a, PacketType::S2C_DamageResult).size() == 1);
    CHECK(Of(ev, b, PacketType::S2C_DamageResult).size() == 1);
    CHECK(Of(ev, c, PacketType::S2C_DamageResult).empty());
    CHECK(Of(ev, d, PacketType::S2C_DamageResult).empty());
    CHECK(Of(ev, c, PacketType::S2C_PlayerUpdate).empty());
    CHECK(Of(ev, d, PacketType::S2C_PlayerUpdate).empty());
    if (!Of(ev, b, PacketType::S2C_DamageResult).empty()) {
        const auto dr = As<S2C_DamageResult>(Of(ev, b, PacketType::S2C_DamageResult)[0]);
        CHECK(dr.attackerId == a && dr.targetId == t->id && !dr.isSkill);
    }

    // 10) Unchanged stats: the next hit sends no PlayerUpdate to anyone (attacker included).
    mk = g_net.Mark();
    HitOnce(a, t);
    ev = g_net.Since(mk);
    CHECK(Of(ev, a, PacketType::S2C_DamageResult).size() == 1);
    CHECK(Of(ev, a, PacketType::S2C_PlayerUpdate).empty());
    CHECK(Of(ev, b, PacketType::S2C_PlayerUpdate).empty());

    // 11) HP changed: attacker + near observer get the PlayerUpdate, far observers do not.
    mmo::core::vitals::ApplyHp(pa->vitals, pa->vitals.hp > 5 ? -5 : 0, 0, pa->x, pa->y);  // hp/mp authority
    pa->hp = pa->vitals.hp;
    mk = g_net.Mark();
    HitOnce(a, t);
    ev = g_net.Since(mk);
    CHECK(Of(ev, a, PacketType::S2C_PlayerUpdate).size() == 1);
    CHECK(Of(ev, b, PacketType::S2C_PlayerUpdate).size() == 1);
    CHECK(Of(ev, c, PacketType::S2C_PlayerUpdate).empty());
    if (Of(ev, b, PacketType::S2C_PlayerUpdate).size() == 1)
        CHECK(As<S2C_PlayerUpdate>(Of(ev, b, PacketType::S2C_PlayerUpdate)[0]).hp == pa->hp);

    // 12) Skill that only spends MP: DamageResult to attacker + near; PlayerUpdate to the caster only.
    const uint32_t kSlash = 1;
    if (SkillInfo* si = Skill(pa, kSlash)) {
        si->lastUsedTime = 0;
        mmo::core::vitals::ApplyMp(pa->vitals, pa->currentStats.maxMp);
        pa->mp = pa->vitals.mp;
        t->hp = t->maxHp;
        mk = g_net.Mark();
        Cast(a, kSlash, t->id);
        ev = g_net.Since(mk);
        CHECK(Of(ev, a, PacketType::S2C_DamageResult).size() == 1);
        CHECK(Of(ev, b, PacketType::S2C_DamageResult).size() == 1);
        CHECK(Of(ev, c, PacketType::S2C_DamageResult).empty());
        CHECK(Of(ev, a, PacketType::S2C_PlayerUpdate).size() == 1);
        CHECK(Of(ev, b, PacketType::S2C_PlayerUpdate).empty());
        CHECK(Of(ev, c, PacketType::S2C_PlayerUpdate).empty());
    } else CHECK(false);

    // 13) Ordering: d walks next to the attacker this tick (no world sync yet) -> no combat for a player it has
    //     not seen enter; after the flush it has a's PlayerEnter and then receives the next hit.
    P::Place(d, t->x, t->y);
    mk = g_net.Mark();
    HitOnce(a, t);
    ev = g_net.Since(mk);
    CHECK(Of(ev, d, PacketType::S2C_DamageResult).empty());
    P::FlushWorld();
    HitOnce(a, t);
    ev = g_net.Since(mk);
    bool sawEnter = false, damageAfterEnter = false;
    for (const auto& e : ev) {
        if (e.kind != NetEvent::Kind::Packet || e.session != d) continue;
        if (e.type == PacketType::S2C_PlayerEnter && As<S2C_PlayerEnter>(e).playerId == a) sawEnter = true;
        if (e.type == PacketType::S2C_DamageResult) { CHECK(sawEnter); damageAfterEnter = sawEnter; }
    }
    CHECK(damageAfterEnter);

    // 14) Whole log of this section: every DamageResult / PlayerUpdate a client got about ANOTHER player came
    //     after that player's PlayerEnter to the same client.
    std::map<uint32_t, std::map<uint32_t, bool>> seen;  // client -> player -> entered
    int checked = 0;
    for (const auto& e : g_net.Since(logStart)) {
        if (e.kind != NetEvent::Kind::Packet) continue;
        if (e.type == PacketType::S2C_PlayerEnter) seen[e.session][As<S2C_PlayerEnter>(e).playerId] = true;
        if (e.type == PacketType::S2C_PlayerLeave) seen[e.session][As<S2C_PlayerLeave>(e).playerId] = false;
        uint32_t subject = 0;
        if (e.type == PacketType::S2C_DamageResult) subject = As<S2C_DamageResult>(e).attackerId;
        else if (e.type == PacketType::S2C_PlayerUpdate) subject = As<S2C_PlayerUpdate>(e).playerId;
        else continue;
        if (subject == e.session) continue;
        CHECK(seen[e.session][subject]);
        checked++;
    }
    CHECK(checked >= 4);
    P::Settle();
}

// ---- AOI scope of the former whole-server broadcasts (EquipUpdate, LevelUp, ItemDrop, ItemPickup, legacy
//      MonsterDie): near observers get them, far observers do not, the killer always gets its drop, and a
//      player walking in later gets the ground items by the ground-item AOI enter (drop before any removal). ----
static void RunScope()
{
    const size_t logStart = g_net.Mark();
    const uint32_t e = Join("sc_e", "ScE"), f = Join("sc_f", "ScF"), g = Join("sc_g", "ScG"), h = Join("sc_h", "ScH"),
                   k = Join("sc_k", "ScK");
    CHECK(Player(e) && Player(f) && Player(g) && Player(h) && Player(k));
    if (!Player(e) || !Player(f) || !Player(g) || !Player(h) || !Player(k)) return;
    const float NX = 20.0f, NY = 20.0f, FX = 90.0f, FY = 90.0f;  // cells (1,1) and (5,5): never within one cell
    P::Place(e, NX, NY);
    P::Place(f, NX + 0.5f, NY);
    P::Place(g, FX, FY);
    P::Place(h, FX - 0.5f, FY);
    P::Place(k, FX, FY - 0.5f);
    P::FlushWorld();

    // EquipUpdate: e equips a weapon -> e + f.
    uint32_t weapon = 0;
    for (uint32_t id = 1; id < 1000 && !weapon; ++id) {
        ItemData d;
        if (ItemDatabase::GetInstance().GetItemData(id, d) && d.type == (uint8_t)ItemType::Weapon) weapon = id;
    }
    CHECK(weapon != 0);
    {
        Player(e)->inventory[MAX_INVENTORY_SLOTS - 1].itemId = weapon;
        Player(e)->inventory[MAX_INVENTORY_SLOTS - 1].quantity = 1;
        C2S_EquipItem eq{};
        eq.itemId = weapon;
        const size_t mk = g_net.Mark();
        P::net().Inject(e, PacketType::C2S_EquipItem, eq);
        P::Pump();
        const auto ev = g_net.Since(mk);
        CHECK(Of(ev, e, PacketType::S2C_EquipUpdate).size() == 1);
        CHECK(Of(ev, f, PacketType::S2C_EquipUpdate).size() == 1);
        CHECK(Of(ev, g, PacketType::S2C_EquipUpdate).empty() && Of(ev, h, PacketType::S2C_EquipUpdate).empty() &&
              Of(ev, k, PacketType::S2C_EquipUpdate).empty());
    }
    // LevelUp: e + f.
    {
        const size_t mk = g_net.Mark();
        P::LevelUp(e);
        const auto ev = g_net.Since(mk);
        CHECK(Of(ev, e, PacketType::S2C_LevelUp).size() == 1);
        CHECK(Of(ev, f, PacketType::S2C_LevelUp).size() == 1);
        CHECK(Of(ev, g, PacketType::S2C_LevelUp).empty() && Of(ev, h, PacketType::S2C_LevelUp).empty());
    }
    // Legacy MonsterDie: players near the monster + the killer.
    MonsterEntity* m = MonsterManager::GetInstance().GetMonster(1);
    CHECK(m != nullptr);
    if (m) {
        m->x = NX + 1.0f;
        m->y = NY + 1.0f;
        size_t mk = g_net.Mark();
        P::MonsterDie(m->id, e);
        auto ev = g_net.Since(mk);
        CHECK(Of(ev, e, PacketType::S2C_MonsterDie).size() == 1);
        CHECK(Of(ev, f, PacketType::S2C_MonsterDie).size() == 1);
        CHECK(Of(ev, g, PacketType::S2C_MonsterDie).empty() && Of(ev, h, PacketType::S2C_MonsterDie).empty());
        mk = g_net.Mark();
        P::MonsterDie(m->id, g);  // far killer: still gets its reward packet
        ev = g_net.Since(mk);
        CHECK(Of(ev, g, PacketType::S2C_MonsterDie).size() == 1);
        CHECK(Of(ev, f, PacketType::S2C_MonsterDie).size() == 1);
        CHECK(Of(ev, h, PacketType::S2C_MonsterDie).empty());
    }
    // ItemDrop near e/f: killer g (far) gets it too; h, k do not.
    uint32_t w1 = 0, w2 = 0;
    {
        size_t mk = g_net.Mark();
        CHECK(P::Drop(900001, weapon, NX + 0.3f, NY + 0.3f, g));
        auto ev = g_net.Since(mk);
        CHECK(Of(ev, e, PacketType::S2C_ItemDrop).size() == 1);
        CHECK(Of(ev, f, PacketType::S2C_ItemDrop).size() == 1);
        CHECK(Of(ev, g, PacketType::S2C_ItemDrop).size() == 1);
        CHECK(Of(ev, h, PacketType::S2C_ItemDrop).empty() && Of(ev, k, PacketType::S2C_ItemDrop).empty());
        if (!Of(ev, e, PacketType::S2C_ItemDrop).empty()) w1 = As<S2C_ItemDrop>(Of(ev, e, PacketType::S2C_ItemDrop)[0]).itemEntityId;
        mk = g_net.Mark();
        CHECK(P::Drop(900002, weapon, NX - 0.3f, NY, e));
        ev = g_net.Since(mk);
        CHECK(Of(ev, e, PacketType::S2C_ItemDrop).size() == 1);
        CHECK(Of(ev, f, PacketType::S2C_ItemDrop).size() == 1);
        CHECK(Of(ev, g, PacketType::S2C_ItemDrop).empty() && Of(ev, h, PacketType::S2C_ItemDrop).empty());
        if (!Of(ev, e, PacketType::S2C_ItemDrop).empty()) w2 = As<S2C_ItemDrop>(Of(ev, e, PacketType::S2C_ItemDrop)[0]).itemEntityId;
        // A world-sync flush with nobody moving resends nothing.
        mk = g_net.Mark();
        P::FlushWorld();
        ev = g_net.Since(mk);
        for (uint32_t s : { e, f, g, h, k }) CHECK(Of(ev, s, PacketType::S2C_ItemDrop).empty());
        // ...but the far killer g leaves w1's view: exactly one S2C_ItemLeave(w1); nobody else gets a leave.
        const auto gl = Of(ev, g, PacketType::S2C_ItemLeave);
        CHECK(gl.size() == 1 && !gl.empty() && As<S2C_ItemLeave>(gl[0]).itemEntityId == w1);
        for (uint32_t s : { e, f, h, k }) CHECK(Of(ev, s, PacketType::S2C_ItemLeave).empty());
    }
    CHECK(w1 != 0 && w2 != 0 && w1 != w2);
    // Ground-item AOI enter: h walks in later and gets both items (once) at the next flush.
    {
        P::Place(h, NX, NY + 0.5f);
        const size_t mk = g_net.Mark();
        P::FlushWorld();
        const auto ev = g_net.Since(mk);
        const auto drops = Of(ev, h, PacketType::S2C_ItemDrop);
        CHECK(drops.size() == 2);
        std::set<uint32_t> got;
        for (const auto& d : drops) got.insert(As<S2C_ItemDrop>(d).itemEntityId);
        CHECK(got.count(w1) == 1 && got.count(w2) == 1);
        CHECK(Of(ev, e, PacketType::S2C_ItemDrop).empty() && Of(ev, k, PacketType::S2C_ItemDrop).empty());
    }
    // Pickup of w1: every session that still knows it (e, f, h), not k, and not the far killer g (its drop left
    // g's view at the next flush: ground-item AOI leave).
    {
        const size_t mk = g_net.Mark();
        P::Pickup(w1, e);
        const auto ev = g_net.Since(mk);
        for (uint32_t s : { e, f, h }) CHECK(Of(ev, s, PacketType::S2C_ItemPickup).size() == 1);
        CHECK(Of(ev, g, PacketType::S2C_ItemPickup).empty() && Of(ev, k, PacketType::S2C_ItemPickup).empty());
    }
    // Expiry of w2: e, f, h (got its drop); not g, k.
    {
        const size_t mk = g_net.Mark();
        P::ExpireAll();
        const auto ev = g_net.Since(mk);
        for (uint32_t s : { e, f, h }) CHECK(Of(ev, s, PacketType::S2C_ItemPickup).size() == 1);
        CHECK(Of(ev, g, PacketType::S2C_ItemPickup).empty() && Of(ev, k, PacketType::S2C_ItemPickup).empty());
    }
    // Whole section: no ItemPickup for an item whose ItemDrop the client did not get first.
    {
        std::map<uint32_t, std::set<uint32_t>> known;
        int checked = 0;
        for (const auto& ev : g_net.Since(logStart)) {
            if (ev.kind != NetEvent::Kind::Packet) continue;
            if (ev.type == PacketType::S2C_ItemDrop) known[ev.session].insert(As<S2C_ItemDrop>(ev).itemEntityId);
            if (ev.type == PacketType::S2C_ItemPickup) { CHECK(known[ev.session].count(As<S2C_ItemPickup>(ev).itemEntityId) == 1); checked++; }
        }
        CHECK(checked == 6);
    }
    P::Settle();
}

// ---- Ground-item AOI leave (OnGroundItemsLeave hook -> S2C_ItemLeave) ----
static void RunItemLeave()
{
    std::map<uint32_t, std::vector<std::vector<uint32_t>>> hooks;
    P::LeaveHook() = [&](uint32_t sid, const std::vector<uint32_t>& ids) { hooks[sid].push_back(ids); };
    const uint32_t a = Join("il_a", "IlA"), b = Join("il_b", "IlB");
    CHECK(Player(a) && Player(b));
    if (!Player(a) || !Player(b)) { P::LeaveHook() = nullptr; return; }
    const float NX = 50.0f, NY = 20.0f, FX = 50.0f, FY = 90.0f;  // cells (3,1) / (3,5): never within one cell
    P::Place(a, NX, NY);
    P::Place(b, NX + 0.5f, NY);
    P::FlushWorld();
    uint32_t weapon = 0;
    for (uint32_t id = 1; id < 1000 && !weapon; ++id) {
        ItemData d;
        if (ItemDatabase::GetInstance().GetItemData(id, d) && d.type == (uint8_t)ItemType::Weapon) weapon = id;
    }
    uint32_t w1 = 0, w2 = 0;
    {
        size_t mk = g_net.Mark();
        CHECK(P::Drop(910001, weapon, NX + 0.2f, NY, a));
        CHECK(P::Drop(910002, weapon, NX - 0.2f, NY, a));
        auto ev = g_net.Since(mk);
        const auto da = Of(ev, a, PacketType::S2C_ItemDrop);
        CHECK(da.size() == 2 && Of(ev, b, PacketType::S2C_ItemDrop).size() == 2);
        if (da.size() == 2) { w1 = As<S2C_ItemDrop>(da[0]).itemEntityId; w2 = As<S2C_ItemDrop>(da[1]).itemEntityId; }
        P::FlushWorld();
    }
    CHECK(w1 && w2);
    CHECK(hooks.empty());  // still in range: no leave (after the item-grid change flush)
    std::vector<uint32_t> both{ (std::min)(w1, w2), (std::max)(w1, w2) };
    // Walk away: one hook call with both ids + one S2C_ItemLeave each; nothing for b; no ItemPickup.
    {
        const size_t mk = g_net.Mark();
        P::Place(a, FX, FY);
        P::FlushWorld();
        const auto ev = g_net.Since(mk);
        CHECK(hooks[a].size() == 1 && hooks[a][0] == both);
        CHECK(hooks.count(b) == 0);
        CHECK(Of(ev, a, PacketType::S2C_ItemPickup).empty() && Of(ev, a, PacketType::S2C_ItemDrop).empty());
        const auto lv = Of(ev, a, PacketType::S2C_ItemLeave);
        CHECK(lv.size() == 2 && As<S2C_ItemLeave>(lv[0]).itemEntityId == both[0] &&
              As<S2C_ItemLeave>(lv[1]).itemEntityId == both[1]);
        CHECK(Of(ev, b, PacketType::S2C_ItemLeave).empty());
        P::FlushWorld();
        CHECK(hooks[a].size() == 1);  // no repeat
    }
    // Walk back: exactly one ItemDrop per item again, then nothing on the following flushes.
    {
        size_t mk = g_net.Mark();
        P::Place(a, NX, NY + 0.3f);
        P::FlushWorld();
        auto ev = g_net.Since(mk);
        const auto da = Of(ev, a, PacketType::S2C_ItemDrop);
        CHECK(da.size() == 2);
        std::set<uint32_t> got;
        for (const auto& d : da) got.insert(As<S2C_ItemDrop>(d).itemEntityId);
        CHECK(got.count(w1) == 1 && got.count(w2) == 1);
        CHECK(hooks[a].size() == 1);
        mk = g_net.Mark();
        P::FlushWorld();
        P::Place(a, NX + 0.1f, NY + 0.3f);  // same cell
        P::FlushWorld();
        ev = g_net.Since(mk);
        CHECK(Of(ev, a, PacketType::S2C_ItemDrop).empty() && hooks[a].size() == 1);
    }
    // Pickup by b while a is far: no ItemPickup to a; b gets it.
    {
        P::Place(a, FX, FY);
        P::FlushWorld();
        CHECK(hooks[a].size() == 2 && hooks[a][1] == both);
        const size_t mk = g_net.Mark();
        P::Pickup(w1, b);
        const auto ev = g_net.Since(mk);
        CHECK(Of(ev, a, PacketType::S2C_ItemPickup).empty());
        CHECK(Of(ev, b, PacketType::S2C_ItemPickup).size() == 1);
        P::FlushWorld();
        CHECK(hooks[a].size() == 2 && hooks.count(b) == 0);  // the item-grid change does not re-report a
    }
    // Logout clears the state: a near w2, logs out -> no ItemView, no hook later.
    {
        P::Place(a, NX, NY);
        P::FlushWorld();
        CHECK(P::ItemViews().count(a) == 1 && P::ItemViews()[a].seen.count(w2) == 1);
        P::net().InjectDisconnect(a);
        P::Settle();
        CHECK(P::ItemViews().count(a) == 0);
        P::Pickup(w2, b);
        P::FlushWorld();
        CHECK(hooks[a].size() == 2 && P::ItemViews().count(a) == 0);
    }
    P::LeaveHook() = nullptr;
    P::net().InjectDisconnect(b);
    P::Settle();
}

// ---- Legacy C2S_Chat scope (Options::chatScope) ----
static void RunChatScope()
{
    const uint32_t s = Join("cs_s", "CsS"), n = Join("cs_n", "CsN"), f = Join("cs_f", "CsF");
    CHECK(Player(s) && Player(n) && Player(f));
    if (!Player(s) || !Player(n) || !Player(f)) return;
    P::Place(s, 50.0f, 20.0f);
    P::Place(n, 50.5f, 20.0f);
    P::Place(f, 50.0f, 90.0f);
    P::FlushWorld();
    auto say = [&](uint8_t channel) {
        C2S_Chat c{};
        c.channel = channel;
        mmo::platform::CopyStr(c.message, "hello");
        const size_t mk = g_net.Mark();
        P::net().Inject(s, PacketType::C2S_Chat, c);
        P::Pump();
        P::FlushWorld();  // H2: normal chat is delivered with the next world-sync tick
        return g_net.Since(mk);
    };
    CHECK(P::ChatScope() == GameServer::Options::ChatScope::Legacy);  // default
    {
        const auto ev = say((uint8_t)ChatChannel::Normal);  // legacy: everyone, sender echo
        for (uint32_t x : { s, n, f }) CHECK(Of(ev, x, PacketType::S2C_ChatMessage).size() == 1);
    }
    P::ChatScope() = GameServer::Options::ChatScope::Aoi;
    {
        const auto ev = say((uint8_t)ChatChannel::Normal);  // aoi say: sender echo + near only
        CHECK(Of(ev, s, PacketType::S2C_ChatMessage).size() == 1);
        CHECK(Of(ev, n, PacketType::S2C_ChatMessage).size() == 1);
        CHECK(Of(ev, f, PacketType::S2C_ChatMessage).empty());
        const auto m = Of(ev, n, PacketType::S2C_ChatMessage);
        if (!m.empty()) { const auto cm = As<S2C_ChatMessage>(m[0]); CHECK(cm.senderId == s && std::strcmp(cm.message, "hello") == 0); }
    }
    P::ChatScope() = GameServer::Options::ChatScope::Legacy;
    // Fail-closed in both scopes: legacy C2S_Chat carries only Normal. Party/Guild/Whisper/System (and unknown bytes)
    // are refused with one S2C_Error to the sender and reach nobody (no map-wide leak, no spoofed System).
    for (auto scope : { GameServer::Options::ChatScope::Legacy, GameServer::Options::ChatScope::Aoi })
    {
        P::ChatScope() = scope;
        for (uint8_t ch : { (uint8_t)ChatChannel::Guild, (uint8_t)ChatChannel::Party, (uint8_t)ChatChannel::Whisper,
                            (uint8_t)ChatChannel::System, (uint8_t)200 })
        {
            const auto ev = say(ch);
            for (uint32_t x : { s, n, f }) CHECK(Of(ev, x, PacketType::S2C_ChatMessage).empty());
            CHECK(Of(ev, s, PacketType::S2C_Error).size() == 1);
            CHECK(Of(ev, n, PacketType::S2C_Error).empty() && Of(ev, f, PacketType::S2C_Error).empty());
        }
    }
    P::ChatScope() = GameServer::Options::ChatScope::Legacy;
    for (uint32_t x : { s, n, f }) P::net().InjectDisconnect(x);
    P::Settle();
}

// ---- Party chat (ChatChannel::Party via PartyCore; parties formed through the test seam, no wire yet) ----
static int64_t CharOf(uint32_t sid) { return Player(sid) ? Player(sid)->characterDbId : 0; }
static bool FormParty(uint32_t leader, uint32_t who)
{
    auto& pc = P::Parties();
    const int64_t now = (int64_t)mmo::platform::NowMs();
    const auto inv = pc.Invite(CharOf(leader), CharOf(who), now);
    if (inv.result != mmo::core::party::Result::Ok) return false;
    return pc.Accept(CharOf(who), inv.inviteId, now).result == mmo::core::party::Result::Ok;
}
static std::vector<NetEvent> SayParty(uint32_t from, const char* text)
{
    C2S_Chat c{};
    c.channel = (uint8_t)ChatChannel::Party;
    mmo::platform::CopyStr(c.message, text);
    const size_t mk = g_net.Mark();
    P::net().Inject(from, PacketType::C2S_Chat, c);
    P::Pump();
    return g_net.Since(mk);
}
static void RunPartyChat()
{
    const uint32_t a = Join("pc_a", "PcA"), b = Join("pc_b", "PcB"), c = Join("pc_c", "PcC");
    CHECK(Player(a) && Player(b) && Player(c));
    if (!Player(a) || !Player(b) || !Player(c)) return;
    CHECK(CharOf(a) > 0 && CharOf(b) > 0 && CharOf(c) > 0);
    P::Place(a, 50.0f, 20.0f);
    P::Place(b, 50.5f, 20.0f);
    P::Place(c, 51.0f, 20.0f);
    P::FlushWorld();
    auto refused = [&](const std::vector<NetEvent>& ev, uint32_t from, std::initializer_list<uint32_t> all) {
        for (uint32_t x : all) CHECK(Of(ev, x, PacketType::S2C_ChatMessage).empty());
        CHECK(Of(ev, from, PacketType::S2C_Error).size() == 1);
        for (uint32_t x : all) if (x != from) CHECK(Of(ev, x, PacketType::S2C_Error).empty());
    };
    auto got = [&](const std::vector<NetEvent>& ev, uint32_t to, uint32_t from, const char* text) {
        const auto m = Of(ev, to, PacketType::S2C_ChatMessage);
        CHECK(m.size() == 1);
        if (m.size() != 1) return;
        const auto cm = As<S2C_ChatMessage>(m[0]);
        CHECK(cm.channel == (uint8_t)ChatChannel::Party && cm.senderId == from && std::strcmp(cm.message, text) == 0);
    };
    for (auto scope : { GameServer::Options::ChatScope::Legacy, GameServer::Options::ChatScope::Aoi })
    {
        P::ChatScope() = scope;
        // No party: refused, nobody gets a ChatMessage.
        CHECK(P::Parties().PartyOf(CharOf(a)) == 0);
        refused(SayParty(a, "solo"), a, { a, b, c });
        // A + B party, C outside. B is moved far away (same map): AOI distance is ignored.
        CHECK(FormParty(a, b));
        P::Place(b, 50.0f, 95.0f);
        P::FlushWorld();
        {
            const auto ev = SayParty(a, "hi party");
            got(ev, a, a, "hi party");
            got(ev, b, a, "hi party");
            CHECK(Of(ev, c, PacketType::S2C_ChatMessage).empty());
            for (uint32_t x : { a, b, c }) CHECK(Of(ev, x, PacketType::S2C_Error).empty());
        }
        {
            const auto ev = SayParty(b, "back");
            got(ev, a, b, "back");
            got(ev, b, b, "back");
            CHECK(Of(ev, c, PacketType::S2C_ChatMessage).empty());
        }
        refused(SayParty(c, "intruder"), c, { a, b, c });  // C is not in a party
        P::Place(b, 50.5f, 20.0f);
        P::FlushWorld();
        CHECK(P::Parties().Leave(CharOf(a)).result == mmo::core::party::Result::Ok);  // B keeps a solo party
        CHECK(P::Parties().PartyOf(CharOf(a)) == 0 && P::Parties().PartyOf(CharOf(b)) != 0);
        CHECK(P::Parties().Leave(CharOf(b)).result == mmo::core::party::Result::Ok);  // last leaver deletes it
        CHECK(P::Parties().PartyCount() == 0);
    }
    P::ChatScope() = GameServer::Options::ChatScope::Legacy;

    auto soloEcho = [&](const std::vector<NetEvent>& ev, uint32_t from, std::initializer_list<uint32_t> others, const char* text) {
        got(ev, from, from, text);
        for (uint32_t x : others) CHECK(Of(ev, x, PacketType::S2C_ChatMessage).empty());
        CHECK(Of(ev, from, PacketType::S2C_Error).empty());
        for (uint32_t x : others) CHECK(Of(ev, x, PacketType::S2C_Error).empty());
    };
    // Solo party (Create): Party chat echoes to the creator only.
    CHECK(P::Parties().Create(CharOf(c)).result == mmo::core::party::Result::Ok);
    soloEcho(SayParty(c, "just me"), c, { a, b }, "just me");
    CHECK(P::Parties().Leave(CharOf(c)).result == mmo::core::party::Result::Ok && P::Parties().PartyCount() == 0);

    // B disconnects: A keeps a solo party; A's Party chat now echoes to A only.
    CHECK(FormParty(a, b));
    const int64_t bId = CharOf(b);
    const mmo::core::party::PartyId abParty = P::Parties().PartyOf(CharOf(a));
    P::net().InjectDisconnect(b);
    P::Settle();
    CHECK(!Player(b));
    // R-39 Phase 0: B stays a member (offline) for the grace; chat already reaches only online members.
    CHECK(P::Parties().PartyOf(bId) == abParty && P::gs().PartyMemberOfflineForTest(bId));
    soloEcho(SayParty(a, "anyone yet?"), a, { c }, "anyone yet?");
    P::gs().PartyGraceTickForTest(INT64_MAX / 2);  // grace expiry: B leaves
    CHECK(P::Parties().PartyOf(bId) == 0 && P::Parties().PartyOf(CharOf(a)) == abParty && P::Parties().PartyCount() == 1);
    CHECK(P::Parties().Members(abParty).size() == 1 && P::Parties().Leader(abParty) == CharOf(a));
    soloEcho(SayParty(a, "anyone?"), a, { c }, "anyone?");
    // Idempotent: a second offline for the same character is harmless.
    CHECK(P::Parties().OnCharacterOffline(bId, (int64_t)mmo::platform::NowMs()).result == mmo::core::party::Result::Ok);

    // 3-member party (A, C, D); D disconnects; A and C still reach each other, D's old session gets nothing.
    const uint32_t d = Join("pc_d", "PcD");
    CHECK(Player(d) && CharOf(d) > 0);
    if (!Player(d)) return;
    CHECK(FormParty(a, c) && FormParty(a, d));
    CHECK(P::Parties().Members(P::Parties().PartyOf(CharOf(a))).size() == 3);
    {
        const auto ev = SayParty(c, "three");
        for (uint32_t x : { a, c, d }) got(ev, x, c, "three");
    }
    const int64_t dId = CharOf(d);
    P::net().InjectDisconnect(d);
    P::Settle();
    CHECK(!Player(d) && P::Parties().PartyOf(dId) != 0 && P::gs().PartyMemberOfflineForTest(dId));  // grace: kept
    CHECK(P::Parties().PartyOf(CharOf(a)) != 0 && P::Parties().PartyOf(CharOf(a)) == P::Parties().PartyOf(CharOf(c)));
    {
        const auto ev = SayParty(a, "two left");
        got(ev, a, a, "two left");
        got(ev, c, a, "two left");
        CHECK(Of(ev, d, PacketType::S2C_ChatMessage).empty());
    }
    {
        const auto ev = SayParty(c, "still here");
        got(ev, a, c, "still here");
        got(ev, c, c, "still here");
    }
    P::gs().PartyGraceTickForTest(INT64_MAX / 2);
    CHECK(P::Parties().PartyOf(dId) == 0);
    for (uint32_t x : { a, c }) P::net().InjectDisconnect(x);
    P::Settle();
    P::gs().PartyGraceTickForTest(INT64_MAX / 2);
    CHECK(P::Parties().PartyCount() == 0 && P::Parties().InviteCount() == 0);

    // Cap 7 (user decision 2026-12-09): a full 7-party, spread over the map, gets each Party message exactly once
    // per member; an 8th character cannot join and receives nothing.
    {
        std::vector<uint32_t> m;
        for (int i = 0; i < 8; i++)
        {
            const std::string acc = "p7_" + std::to_string(i), nm = "P7n" + std::to_string(i);
            m.push_back(Join(acc.c_str(), nm.c_str()));
        }
        bool all = true;
        for (uint32_t x : m) all = all && Player(x) && CharOf(x) > 0;
        CHECK(all);
        if (!all) return;
        for (int i = 0; i < 8; i++) P::Place(m[i], 10.0f + 11.0f * i, 10.0f + 10.0f * i);  // far apart, same map
        P::FlushWorld();
        for (int i = 1; i < 7; i++) CHECK(FormParty(m[0], m[i]));
        CHECK(P::Parties().Members(P::Parties().PartyOf(CharOf(m[0]))).size() == 7);
        CHECK(!FormParty(m[0], m[7]));  // 8th refused (PartyFull)
        CHECK(P::Parties().PartyOf(CharOf(m[7])) == 0);
        const auto ev = SayParty(m[3], "seven");
        for (int i = 0; i < 7; i++) got(ev, m[i], m[3], "seven");
        CHECK(Of(ev, m[7], PacketType::S2C_ChatMessage).empty());
        for (uint32_t x : m) P::net().InjectDisconnect(x);
        P::Settle();
        P::gs().PartyGraceTickForTest(INT64_MAX / 2);
        CHECK(P::Parties().PartyCount() == 0 && P::Parties().InviteCount() == 0);
    }
}

// ---- EXP64 preparation: uint64 server EXP types, Build1 wire bytes and v15 values unchanged ----
#include "exp64_prep_cases.h"
static void RunExp64Prep()
{
    auto chk = [](bool c) { CHECK(c); };
    exp64_prep_cases::RunCurveAndGain(chk);
    exp64_prep_cases::RunDeathPenalty(chk);
    exp64_prep_cases::RunRanking(chk);

    // Wire layout of the Build1 EXP fields is untouched (uint32 everywhere).
    static_assert(sizeof(S2C_ExpUpdate::currentExp) == 4 && sizeof(S2C_ExpUpdate::requiredExp) == 4, "Build1 wire");
    static_assert(sizeof(S2C_MonsterDie::expReward) == 4 && sizeof(LeaderboardEntry::exp) == 4, "Build1 wire");

    // End to end: a real kill reaching the cap exactly (level 100, exp UINT32_MAX-reward). The committed MonsterDie carries the
    // monster's reward, the ExpUpdate carries UINT32_MAX / UINT32_MAX, no wrap.
    const uint32_t s = Join("exp64", "ExpCap");
    PlayerEntity* p = Player(s);
    CHECK(p != nullptr);
    if (!p) return;
    MonsterEntity* t = nullptr;
    for (uint32_t id = 1; id <= 2 && !t; ++id) {
        MonsterEntity* m = MonsterManager::GetInstance().GetMonster(id);
        if (m && m->isAlive) t = m;
    }
    CHECK(t != nullptr);
    if (!t) return;
    p->level = 100;
    p->RecalculateStats();
    const uint64_t reward = t->expReward;
    CHECK(reward >= 1);
    p->exp = 0xffffffffull - reward;  // lands exactly on UINT32_MAX (no wrap involved)
    P::Place(s, t->x, t->y);
    P::FlushWorld();
    const size_t mk = g_net.Mark();
    for (int i = 0; i < 200 && t->isAlive; ++i) {
        p->lastAttackTime = 0;
        t->hp = 1;
        Attack(s, t->id);
    }
    CHECK(!t->isAlive);
    P::SettleWorld();
    const auto ev = g_net.Since(mk);
    const auto dies = Of(ev, s, PacketType::S2C_MonsterDie);
    const auto ups = Of(ev, s, PacketType::S2C_ExpUpdate);
    CHECK(dies.size() == 1);
    if (!dies.empty()) CHECK((uint64_t)As<S2C_MonsterDie>(dies.back()).expReward == reward);
    CHECK(!ups.empty());
    if (!ups.empty()) {
        const auto u = As<S2C_ExpUpdate>(ups.back());
        CHECK(u.currentExp == 0xffffffffu && u.requiredExp == 0xffffffffu && u.level == 100);
    }
    CHECK(p->level == 100 && p->exp == 0xffffffffull);
}

// ---- EXP store/memory oracle (named bugfix "exp-store-memory-fix"; Codex 20261213-010) ----
// Real flow: SaveCharacter (setup row) -> attack -> CommitKill (real SQLite WorldStore) -> kill reply ->
// in-memory apply -> SaveCharacter -> authoritative reload (HoldForReload -> ApplyRecord from the DB row).
// Invariants (v15 domain: cap UINT32_MAX, MAX_LEVEL 100, legacy capped curve):
//   I1 the committed row C is (L0, min(cap, E0 + award)) (the store's cap; level untouched by the store);
//   I2 InMemory reply: memory == LevelUp(C) (the committed exp, then the unchanged legacy level-up loop; no wrap,
//      no second add after commit), data_version == C.data_version. Holds here because nothing else changes the
//      character while the kill is in flight; it is NOT a general store/memory equality (see RunRespawnRace);
//   I3 after save + reload, memory == DB row == LevelUp(C) (what memory had is what is durable);
//   Replay (duplicate RequestId answered from world_requests): first reply for this posting -> same as I2/I3.
//   I4 Unknown (reply lost, every retry lost): nothing applied in memory; hold + reload, memory == DB row == C
//      (the store does not level up: a pending level-up stays in exp until the next GainExp, as before).
namespace expfix {
struct Mem { uint16_t level = 0; uint64_t exp = 0; int64_t dataVersion = 0; };
static Mem Snap(PlayerEntity* p) { return { p->level, p->exp, p->dataVersion }; }
static Mem LevelUp(uint64_t level, uint64_t exp)
{
    // The legacy GainExp loop on an already committed exp (model of the expectation, not production code).
    while (exp >= mmo::exp64::LegacyRequiredExp((uint32_t)level) && level < MAX_LEVEL) {
        exp -= mmo::exp64::LegacyRequiredExp((uint32_t)level);
        ++level;
    }
    return { (uint16_t)level, exp, 0 };
}
static int g_caseFail = 0;
#define OCHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; ++expfix::g_caseFail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); std::fflush(stdout); } } while (0)

static MonsterEntity* AliveMonster()
{
    for (int round = 0; round < 4; ++round) {
        for (uint32_t id = 1; id <= 2; ++id) {
            MonsterEntity* m = MonsterManager::GetInstance().GetMonster(id);
            if (m && m->isAlive && !P::KillPending(id)) return m;
        }
        for (uint32_t id = 1; id <= 2; ++id) {
            MonsterEntity* m = MonsterManager::GetInstance().GetMonster(id);
            if (m && !m->isAlive && !P::KillPending(id)) P::RespawnDue(*m);
        }
        P::SettleWorld();
    }
    return nullptr;
}
static void SettleUntilIdle(int64_t id)
{
    for (int i = 0; i < 40 && (P::Held(id) || P::SavesPending(id)); ++i) P::SettleWorld();
    P::SettleWorld();
}

// One case. Returns true when every invariant held.
static bool Case(uint32_t sid, const char* name, KillMode mode, uint16_t L0, uint64_t E0, uint64_t award)
{
    g_caseFail = 0;
    PlayerEntity* p = Player(sid);
    const int64_t id = p->characterDbId;
    // Setup: the authoritative row holds (L0, E0) through the normal save path.
    p->level = L0;
    p->exp = E0;
    p->RecalculateStats();
    P::Save(sid);
    SettleUntilIdle(id);
    const DbRow before = ReadRow(id);
    OCHECK(before.ok && before.level == L0 && (uint64_t)before.exp == E0 && before.dataVersion == p->dataVersion);

    MonsterEntity* t = AliveMonster();
    OCHECK(t != nullptr);
    if (!t) return false;
    t->expReward = award;
    t->goldReward = 0;
    P::Place(sid, t->x, t->y);
    P::FlushWorld();
    { std::lock_guard<std::mutex> l(g_rowMu); g_committedRow = DbRow{}; }
    const int replayedBefore = g_replayedSeen;
    g_killMode = (int)mode;
    for (int i = 0; i < 200 && t->isAlive; ++i) {
        p->lastAttackTime = 0;
        p->hp = p->currentStats.maxHp;
        t->hp = 1;
        Attack(sid, t->id);
    }
    OCHECK(!t->isAlive);
    P::SettleWorld();
    p = Player(sid);
    const Mem afterReply = Snap(p);
    DbRow C;
    { std::lock_guard<std::mutex> l(g_rowMu); C = g_committedRow; }
    const uint64_t cap = mmo::exp64::kV15ExpCap;
    const uint64_t capped = award > cap - E0 ? cap : E0 + award;
    // I1
    OCHECK(C.ok && C.level == L0 && (uint64_t)C.exp == capped && C.dataVersion == before.dataVersion + 1);
    const Mem want = LevelUp((uint64_t)C.level, (uint64_t)C.exp);
    // A replayed answer (characterDataVersion 0) to the request this server posted once is still the first
    // reply it handles (WorldLedger::TakeKill): DecideGrantApply applies it in memory like a fresh commit.
    const bool inMemory = mode != KillMode::Unknown;
    if (mode == KillMode::Replay) OCHECK(g_replayedSeen == replayedBefore + 1);
    if (inMemory) {
        // I2: memory follows the committed result.
        OCHECK(afterReply.level == want.level && afterReply.exp == want.exp && afterReply.dataVersion == C.dataVersion);
    }
    SettleUntilIdle(id);
    const Mem afterSave = Snap(p);
    const DbRow saved = ReadRow(id);
    // Authoritative reload (InMemory path) / the reload the server already did (Replay / Unknown).
    P::Reload(sid);
    SettleUntilIdle(id);
    p = Player(sid);
    const Mem reloaded = Snap(p);
    const DbRow db = ReadRow(id);
    OCHECK(db.ok && reloaded.level == db.level && reloaded.exp == (uint64_t)db.exp && reloaded.dataVersion == db.dataVersion);
    if (inMemory) {
        // I3
        OCHECK(reloaded.level == want.level && reloaded.exp == want.exp);
    } else {
        // I4 (Unknown): no in-memory apply at all; the hold + reload makes memory the committed row.
        OCHECK(afterSave.level == C.level && afterSave.exp == (uint64_t)C.exp);
        OCHECK(reloaded.level == C.level && reloaded.exp == (uint64_t)C.exp && db.dataVersion == C.dataVersion);
    }
    std::printf("[EXPFIX] %-34s %-7s L0=%-3u E0=%-10llu award=%-10llu | committed L%lld/%lld dv%lld | memory after reply L%u/%llu"
                " | after save L%u/%llu (db L%lld/%lld) | reloaded L%u/%llu (db L%lld/%lld dv%lld) | want L%u/%llu => %s\n",
        name, mode == KillMode::Pass ? "inmem" : mode == KillMode::Replay ? "replay" : "unknown", L0,
        (unsigned long long)E0, (unsigned long long)award, (long long)C.level, (long long)C.exp, (long long)C.dataVersion,
        afterReply.level, (unsigned long long)afterReply.exp, afterSave.level, (unsigned long long)afterSave.exp,
        (long long)saved.level, (long long)saved.exp, reloaded.level, (unsigned long long)reloaded.exp, (long long)db.level,
        (long long)db.exp, (long long)db.dataVersion, inMemory ? want.level : (uint16_t)C.level,
        (unsigned long long)(inMemory ? want.exp : (uint64_t)C.exp), g_caseFail == 0 ? "PASS" : "FAIL");
    std::fflush(stdout);
    return g_caseFail == 0;
}
} // namespace expfix

static void RunExpStoreMemoryOracle()
{
    using expfix::Case;
    const uint32_t s = Join("expfix", "ExpFix");
    PlayerEntity* p = Player(s);
    CHECK(p != nullptr && p->characterCreated);
    if (!p) return;
    const uint64_t cap = mmo::exp64::kV15ExpCap;
    const uint64_t r43 = mmo::exp64::LegacyRequiredExp(43), r44 = mmo::exp64::LegacyRequiredExp(44);
    CHECK(r44 == 3731849658ull && mmo::exp64::LegacyRequiredExp(45) == cap);
    int failed = 0, total = 0;
    auto run = [&](const char* n, KillMode m, uint16_t L, uint64_t E, uint64_t a) { ++total; if (!Case(s, n, m, L, E, a)) ++failed; };
    run("codex-example L1 cap-5 +10", KillMode::Pass, 1, cap - 5, 10);
    run("zero award", KillMode::Pass, 10, 5, 0);
    run("zero award at cap", KillMode::Pass, 100, cap, 0);
    run("exactly on cap L44", KillMode::Pass, 44, cap - 10, 10);
    run("just over cap L44", KillMode::Pass, 44, cap - 5, 10);
    run("exactly on cap L45 (threshold=cap)", KillMode::Pass, 45, cap - 1, 1);
    run("just over cap L45", KillMode::Pass, 45, cap - 1, 2);
    run("just over cap L99", KillMode::Pass, 99, cap - 1, 2);
    run("just over cap L100 (max level)", KillMode::Pass, 100, cap - 1, 2);
    run("chain L43->44 no cap", KillMode::Pass, 43, 0, r43 + 5);
    run("chain L43->44 award cap", KillMode::Pass, 43, r43 - 1, cap);
    run("chain L43 at cap-1 +award req44", KillMode::Pass, 43, cap - 1, r44);
    run("max award from 0 at L1", KillMode::Pass, 1, 0, cap);
    run("replay just over cap L44", KillMode::Replay, 44, cap - 5, 10);
    run("replay zero award", KillMode::Replay, 20, 7, 0);
    run("unknown just over cap L44", KillMode::Unknown, 44, cap - 5, 10);
    run("unknown on cap L45", KillMode::Unknown, 45, cap - 1, 1);
    run("unknown zero award", KillMode::Unknown, 20, 7, 0);
    std::printf("[EXPFIX] oracle: %d/%d cases passed\n", total - failed, total);
}

// ---- Respawn vs in-flight kill grant (Codex 042 bug, Codex 047 fix A): HARD-checked ----
// Defined order: the published kill grant completes first (reply, and the authoritative reload it may require),
// then the whole respawn runs against the latest authoritative version; the penalty comes from the level and
// requiredExp at the moment of the respawn. Oracle (no hard-coded value):
//   C  = committed row (L0, min(cap, E0 + award))                 (the store's cap discards the excess)
//   K  = state after the grant: LevelUp(C) for an in-memory apply (Pass / Replay), C for an Unknown (reload only)
//   loss = min(LegacyRequiredExp(K.level) * permille / 1000, K.exp)    (VitalsCore TryRespawn)
//   final = (K.level, K.exp - loss), durable (save + reload), exactly one respawn.
namespace expfix {
enum class Scn { Normal, ReloadWhileDeferred, Disconnect, StaleGen, PortalFrozen };
static const char* ScnName(Scn s)
{
    return s == Scn::Normal ? "normal" : s == Scn::ReloadWhileDeferred ? "reload-while-deferred" : s == Scn::Disconnect ? "disconnect" : s == Scn::PortalFrozen ? "portal-frozen" : "stale-death-gen";
}
static uint64_t PenaltyOf(const Mem& k, uint32_t permille)
{
    const uint64_t req = mmo::exp64::LegacyRequiredExp(k.level);
    return (std::min)(req * permille / 1000u, k.exp);
}
static int g_raceN = 0;
static bool RespawnCase(const char* name, Gate where, KillMode mode, Scn scn, uint16_t L0, uint64_t E0, uint64_t award, uint32_t permille)
{
    g_caseFail = 0;
    char user[32], cname[32];
    std::snprintf(user, sizeof(user), "rrace%d", ++g_raceN);
    std::snprintf(cname, sizeof(cname), "RRace%d", g_raceN);
    const uint32_t sid = Join(user, cname);
    PlayerEntity* p = Player(sid);
    OCHECK(p != nullptr && p->characterCreated);
    if (!p) return false;
    const int64_t id = p->characterDbId;
    P::SetPenalty(permille, 0);
    const uint64_t cap = mmo::exp64::kV15ExpCap;
    p->level = L0; p->exp = E0; p->RecalculateStats();
    P::Save(sid);
    SettleUntilIdle(id);
    const DbRow before = ReadRow(id);
    OCHECK(before.ok && before.level == L0 && (uint64_t)before.exp == E0);
    MonsterEntity* t = AliveMonster();
    OCHECK(t != nullptr);
    if (!t) return false;
    t->expReward = award; t->goldReward = 0;
    P::Place(sid, t->x, t->y);
    P::FlushWorld();
    { std::lock_guard<std::mutex> l(g_rowMu); g_committedRow = DbRow{}; }
    { std::lock_guard<std::mutex> l(g_gateMu); g_gate = where; g_gateClosed = true; g_gateReached = false; g_gateTimeout = false; }
    g_killMode = (int)mode;
    for (int i = 0; i < 200 && t->isAlive; ++i) { p->lastAttackTime = 0; t->hp = 1; Attack(sid, t->id); }
    OCHECK(!t->isAlive);
    { std::unique_lock<std::mutex> l(g_gateMu); g_gateCv.wait_for(l, std::chrono::seconds(30), [] { return g_gateReached; }); }
    OCHECK(g_gateReached);

    // The kill is published and held. The player dies and asks to respawn (three times: deduplicated).
    const auto st0 = P::Defer();
    const uint64_t respawns0 = P::Respawns();
    P::Die(sid);
    OCHECK(p->vitals.dead);
    const uint32_t gen0 = p->vitals.deathGen;
    P::RespawnRequest(sid);
    P::RespawnRequest(sid);
    P::RespawnRequest(sid);
    OCHECK(p->vitals.dead);                          // nothing revived early
    OCHECK(p->exp == E0);                            // no penalty taken early
    OCHECK(P::Respawns() == respawns0);
    OCHECK(P::PendingCount() == 1);                  // one intent
    OCHECK(P::Defer().deferred == st0.deferred + 1);
    OCHECK(P::Defer().deduped == st0.deduped + 2);   // repeats deduplicated
    // The auto path is blocked too (retries on its due check).
    P::SetAuto(1);
    P::AutoDue(mmo::platform::NowMs() + 10);
    P::SetAuto(0);
    OCHECK(p->vitals.dead && P::Respawns() == respawns0);
    for (int i = 0; i < 4; ++i) { P::FlushPersistence(); P::Pump(); }
    OCHECK(p->vitals.dead && P::PendingCount() == 1);  // still deferred while the grant is held

    if (scn == Scn::ReloadWhileDeferred) {
        // An authoritative reload while the respawn is deferred: the reload completes, the intent survives.
        P::Reload(sid);
        for (int i = 0; i < 40 && P::Held(id); ++i) { P::FlushPersistence(); P::Pump(); }
        OCHECK(!P::Held(id));
        OCHECK(p->vitals.dead && p->vitals.deathGen == gen0 && P::PendingCount() == 1 && P::Respawns() == respawns0);
    } else if (scn == Scn::PortalFrozen) {
        P::FreezePortal(sid, true); // the intent was valid before a later portal transfer froze actions
    } else if (scn == Scn::Disconnect) {
        P::Disconnect(sid);
        OCHECK(P::PendingCount() == 0);              // the intent ends with its session
    } else if (scn == Scn::StaleGen) {
        // Revived by other means and killed again: the pending intent was made for the earlier death.
        p->vitals.dead = false; p->vitals.hp = p->vitals.maxHp; p->hp = p->vitals.maxHp;
        P::Die(sid);
        OCHECK(p->vitals.dead && p->vitals.deathGen == gen0 + 1);
    }

    { std::lock_guard<std::mutex> l(g_gateMu); g_gateClosed = false; }
    g_gateCv.notify_all();
    P::SettleWorld();
    SettleUntilIdle(id);
    P::SettleWorld();
    DbRow C;
    { std::lock_guard<std::mutex> l(g_rowMu); C = g_committedRow; }
    const uint64_t capped = award > cap - E0 ? cap : E0 + award;
    OCHECK(C.ok && C.level == L0 && (uint64_t)C.exp == capped && C.dataVersion == before.dataVersion + 1);
    const bool online = scn != Scn::Disconnect;
    // A reload after the commit (Gate::After) already brings memory to C's dataVersion, so the reply no longer
    // matches expectedBefore and the grant completes through an authoritative reload (no in-memory level-up): K = C.
    const bool reloadedAfterCommit = scn == Scn::ReloadWhileDeferred && where == Gate::After;
    const bool inMemory = mode != KillMode::Unknown && scn != Scn::Disconnect && !reloadedAfterCommit;
    const Mem K = inMemory ? LevelUp((uint64_t)C.level, (uint64_t)C.exp) : Mem{ (uint16_t)C.level, (uint64_t)C.exp, 0 };
    const uint64_t loss = PenaltyOf(K, permille);
    if (scn == Scn::PortalFrozen) {
        // Grant/reload has settled, but a portal freeze still forbids respawn and its EXP mutation.
        // Keep the one intent, without charging or consuming it. Auto and ingress paths agree.
        OCHECK(p && p->vitals.dead && p->exp == K.exp);
        OCHECK(P::Respawns() == respawns0 && P::PendingCount() == 1);
        const DbRow frozen = ReadRow(id);
        OCHECK(frozen.ok && frozen.level == K.level && uint64_t(frozen.exp) == K.exp);
        P::Pump();
        OCHECK(P::Respawns() == respawns0 && P::PendingCount() == 1);
        P::FreezePortal(sid, false);
        P::Pump();
        SettleUntilIdle(id);
        P::SettleWorld();
    }
    OCHECK(loss > 0);                                // a double or missing charge is visible
    Mem want = K;
    if (scn == Scn::Normal || scn == Scn::ReloadWhileDeferred || scn == Scn::PortalFrozen) want.exp = K.exp - loss;
    p = online ? Player(sid) : nullptr;
    const uint64_t respawned = P::Respawns() - respawns0;
    OCHECK(P::PendingCount() == 0);
    if (scn == Scn::Normal || scn == Scn::ReloadWhileDeferred || scn == Scn::PortalFrozen) {
        OCHECK(respawned == 1);                      // exactly once
        OCHECK(p && !p->vitals.dead);
        OCHECK(P::Defer().retried == st0.retried + 1);
    } else {
        OCHECK(respawned == 0);                      // never applied to another session / a later death
        OCHECK(P::Defer().dropped >= st0.dropped + (scn == Scn::StaleGen ? 1u : 0u));
        if (p) OCHECK(p->vitals.dead && p->vitals.deathGen == gen0 + 1);
    }
    Mem mem{};
    if (p) {
        mem = Snap(p);
        OCHECK(mem.level == want.level && mem.exp == want.exp);
    }
    const DbRow settled = ReadRow(id);
    OCHECK(settled.ok && settled.level == want.level && (uint64_t)settled.exp == want.exp);  // durable, not stale-dropped
    if (p) OCHECK(settled.dataVersion == mem.dataVersion);
    // Authoritative reload: memory == DB == oracle (the penalty survived; nothing was swallowed).
    Mem reloaded = want;
    if (p) {
        P::Reload(sid);
        SettleUntilIdle(id);
        p = Player(sid);
        reloaded = Snap(p);
        OCHECK(reloaded.level == want.level && reloaded.exp == want.exp);
    }
    const DbRow db = ReadRow(id);
    OCHECK(db.ok && db.level == want.level && (uint64_t)db.exp == want.exp);
    if (scn == Scn::StaleGen && p) {
        // The current death still respawns normally, exactly once, with the penalty of this moment.
        const uint64_t r1 = P::Respawns();
        P::RespawnRequest(sid);
        SettleUntilIdle(id);
        const Mem k2 = Snap(p);
        OCHECK(P::Respawns() == r1 + 1 && !p->vitals.dead);
        OCHECK(k2.level == K.level && k2.exp == K.exp - loss);
        const DbRow d2 = ReadRow(id);
        OCHECK(d2.ok && d2.level == K.level && (uint64_t)d2.exp == K.exp - loss);
    }
    OCHECK(!g_gateTimeout);
    P::SetPenalty(0, 3000);
    std::printf("[EXPFIX-RACE] %-44s gate=%-6s mode=%-7s scn=%-21s L0=%u E0=%llu award=%llu permille=%u | committed L%lld/%lld dv%lld"
                " | K L%u/%llu loss %llu | respawns %llu | db L%lld/%lld dv%lld | want L%u/%llu => %s\n",
        name, where == Gate::Before ? "before" : "after", mode == KillMode::Pass ? "inmem" : mode == KillMode::Replay ? "replay" : "unknown",
        ScnName(scn), L0, (unsigned long long)E0, (unsigned long long)award, permille, (long long)C.level, (long long)C.exp,
        (long long)C.dataVersion, K.level, (unsigned long long)K.exp, (unsigned long long)loss, (unsigned long long)respawned,
        (long long)db.level, (long long)db.exp, (long long)db.dataVersion, want.level, (unsigned long long)want.exp,
        g_caseFail == 0 ? "PASS" : "FAIL");
    std::fflush(stdout);
    return g_caseFail == 0;
}
} // namespace expfix

static void RunRespawnRace()
{
    using expfix::RespawnCase; using expfix::Scn;
    const uint64_t cap = mmo::exp64::kV15ExpCap;
    const uint64_t r10 = mmo::exp64::LegacyRequiredExp(10);
    int failed = 0, total = 0;
    auto run = [&](const char* n, Gate g, KillMode m, Scn s, uint16_t L, uint64_t E, uint64_t a, uint32_t pm) {
        ++total; if (!RespawnCase(n, g, m, s, L, E, a, pm)) ++failed;
    };
    run("latch before commit, cap discard + level-up", Gate::Before, KillMode::Pass, Scn::Normal, 44, cap - 5, 10, 1);
    run("latch after commit, cap discard + level-up", Gate::After, KillMode::Pass, Scn::Normal, 44, cap - 5, 10, 1);
    run("latch after commit, no cap, level-up", Gate::After, KillMode::Pass, Scn::Normal, 10, r10 - 1, 10, 100);
    run("latch after commit, no level change", Gate::After, KillMode::Pass, Scn::Normal, 20, 1000, 50, 5);
    run("replay + reload while deferred", Gate::After, KillMode::Replay, Scn::ReloadWhileDeferred, 44, cap - 5, 10, 1);
    run("replay (latch before commit)", Gate::Before, KillMode::Replay, Scn::Normal, 44, cap - 5, 10, 1);
    run("unknown -> reload, cap discard", Gate::After, KillMode::Unknown, Scn::Normal, 44, cap - 5, 10, 1);
    run("unknown -> reload (latch before)", Gate::Before, KillMode::Unknown, Scn::Normal, 10, r10 - 1, 10, 100);
    run("portal frozen before commit", Gate::Before, KillMode::Pass, Scn::PortalFrozen, 44, cap - 5, 10, 1);
    run("portal frozen after commit", Gate::After, KillMode::Pass, Scn::PortalFrozen, 44, cap - 5, 10, 1);
    run("disconnect drops the intent", Gate::After, KillMode::Pass, Scn::Disconnect, 44, cap - 5, 10, 1);
    run("stale death generation drops the intent", Gate::After, KillMode::Pass, Scn::StaleGen, 44, cap - 5, 10, 1);
    std::printf("[EXPFIX-RACE] respawn race: %d/%d cases passed\n", total - failed, total);
    CHECK(failed == 0);
}

int main(int argc, char** argv)
{
    if (argc < 2) { std::printf("usage: gameserver_combat_tests <scratch dir>\n"); return 2; }
    const std::string db = std::string(argv[1]) + "/gameserver_combat.db";
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    if (!P::Start(db)) { std::printf("FAIL: Initialize failed\n"); return 1; }
    Run();
    RunAoi();
    RunScope();
    RunItemLeave();
    RunChatScope();
    RunPartyChat();
    RunExp64Prep();
    RunExpStoreMemoryOracle();
    RunRespawnRace();
    P::Shutdown();
    std::printf("gameserver_combat_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
