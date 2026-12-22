// Schema16 step E1 (owner: Claude): Exp16 profile in the REAL GameServer (fake in-process transport copied from
// gameserver_combat_tests.cpp, lines 1-204 verbatim apart from this header). Usage: gameserver_exp16_tests <mode> <scratch dir>
//   refuse-exp16        : Options.expProfile = Exp16 -> Initialize refuses (exit code 2) before any store/listener/Hello.
//   refuse-legacy-on-v16: Legacy profile on a schema-16 SQLite file -> startup refused, the file is unchanged.
//   runtime             : OnKillReply under Exp16 (profile set by the test peer AFTER a Legacy start: the network
//                         start of Exp16 has no bypass); a world-store wrapper decorates real Legacy commits with
//                         Exp16 after-values / replay / mustReload / Io, and a latch mutates state mid-flight.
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

static uint32_t g_helloBuild = ClientReleaseRules::kClientBuildId;  // build of the next Connect()'s Hello

class NetworkManager
{
public:
    static NetworkManager& GetInstance() { static NetworkManager m; return m; }
    int initCalls = 0;  // listener starts (refuse-exp16 checks it stays 0)
    bool Initialize(uint16_t) { ++initCalls; return true; }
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
        ClientReleaseRules::EncodeHello(ClientReleaseRules::Hello(g_helloBuild), hello);  // E2: test-selected build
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

#include "CappedOpen.h"
#include "DeployLock.h"
#include "Persistence.h"

#include <fstream>
#include <iterator>

using namespace mmo;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); std::fflush(stdout); } } while (0)

// ---- world store wrapper: decorates the NEXT real CommitKill ----
enum class Deco { Pass, Fresh, MustReload, Replay, Unknown, AfterVersion };
static std::atomic<int> g_deco{ (int)Deco::Pass };
static std::mutex g_mu;
static mmo::store::KillAfter g_after;          // Fresh / MustReload / AfterVersion: levelAfter/expAfter/goldAfter used
static mmo::store::RequestId g_lost{};
static bool g_lostValid = false;
static std::string g_dbPath;
// Latch: holds the NEXT CommitKill after the commit, before the reply (bounded wait).
static std::condition_variable g_cv;
static bool g_latchArmed = false, g_latchReached = false, g_latchClosed = false;
static bool g_latchBeforeArmed = false;

struct DbRow { bool ok = false; int64_t level = 0, exp = -1, gold = -1, dataVersion = -1; };
static DbRow ReadRow(int64_t characterId)
{
    DbRow r;
    sqlite3* h = nullptr;
    if (sqlite3_open_v2(g_dbPath.c_str(), &h, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) { sqlite3_close(h); return r; }
    sqlite3_busy_timeout(h, 5000);
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(h, "SELECT level, exp, gold, data_version FROM characters WHERE id=?1", -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, characterId);
        if (sqlite3_step(st) == SQLITE_ROW) {
            r.ok = true;
            r.level = sqlite3_column_int64(st, 0);
            r.exp = sqlite3_column_int64(st, 1);
            r.gold = sqlite3_column_int64(st, 2);
            r.dataVersion = sqlite3_column_int64(st, 3);
        }
    }
    sqlite3_finalize(st);
    sqlite3_close(h);
    return r;
}

class Exp16DecoStore final : public mmo::store::IWorldStore {
public:
    explicit Exp16DecoStore(std::unique_ptr<mmo::store::IWorldStore> in) : in_(std::move(in)) {}
    template <typename T> using R = mmo::store::WResult<T>;
    R<mmo::store::Lease> Acquire(const mmo::store::RegionKey& r, const mmo::store::NodeIdentity& w, uint32_t t) override { return in_->Acquire(r, w, t); }
    R<mmo::store::Lease> Renew(const mmo::store::Fence& f, uint32_t t) override { return in_->Renew(f, t); }
    R<mmo::persist::Unit> Release(const mmo::store::Fence& f) override { return in_->Release(f); }
    R<uint64_t> Append(const mmo::store::Fence& f, const mmo::store::RequestId& q, uint64_t s, std::vector<mmo::store::Event> e,
                       const std::vector<mmo::store::EntityState>& u) override { return in_->Append(f, q, s, std::move(e), u); }
    R<mmo::store::KillOutcome> CommitKill(const mmo::store::Fence& f, uint64_t s, const mmo::store::KillRequest& k) override
    {
        {
            std::lock_guard<std::mutex> l(g_mu);
            if (g_lostValid && k.request.hi == g_lost.hi && k.request.lo == g_lost.lo) return mmo::store::WErr::Io;
        }
        const Deco mode = (Deco)g_deco.exchange((int)Deco::Pass);
        {
            // F1 latch BEFORE the store call (nothing committed yet).
            std::unique_lock<std::mutex> l(g_mu);
            if (g_latchBeforeArmed) {
                g_latchBeforeArmed = false;
                g_latchReached = true;
                g_cv.notify_all();
                g_cv.wait_for(l, std::chrono::seconds(30), [] { return !g_latchClosed; });
            }
        }
        auto r = in_->CommitKill(f, s, k);
        {
            std::unique_lock<std::mutex> l(g_mu);
            if (g_latchArmed) {
                g_latchArmed = false;
                g_latchReached = true;
                g_cv.notify_all();
                g_cv.wait_for(l, std::chrono::seconds(30), [] { return !g_latchClosed; });
            }
        }
        if (!std::holds_alternative<mmo::store::KillOutcome>(r)) return r;
        mmo::store::KillOutcome o = std::get<mmo::store::KillOutcome>(r);
        mmo::store::KillAfter a;
        { std::lock_guard<std::mutex> l(g_mu); a = g_after; }
        a.dataVersionAfter = o.characterDataVersion;
        switch (mode) {
        case Deco::Pass: return o;  // a Legacy outcome (no after)
        case Deco::Fresh: o.after = a; return o;
        case Deco::AfterVersion: a.dataVersionAfter += 1; o.after = a; return o;
        case Deco::MustReload: o.after = a; o.mustReload = true; return o;
        case Deco::Replay: {
            auto again = in_->CommitKill(f, s, k);  // the store's idempotent answer to the same RequestId
            if (!std::holds_alternative<mmo::store::KillOutcome>(again)) return again;
            mmo::store::KillOutcome ro = std::get<mmo::store::KillOutcome>(again);
            ro.after = a;          // diagnostics only (a V16 replay carries the historical receipt)
            ro.mustReload = true;  // every V16 replay sets it
            return ro;
        }
        case Deco::Unknown: {
            std::lock_guard<std::mutex> l(g_mu);
            g_lost = k.request;
            g_lostValid = true;
            return mmo::store::WErr::Io;
        }
        }
        return o;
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
    static GameServer::Options Base(const std::string& db)
    {
        GameServer::Options o;
        o.allowUnpinnedCapsForTest = true;
        o.dbPath = db;
        o.kdfIterations = 1000;
        o.monsters = 2;
        o.seed = 7;
        o.nodeId = 1;
        o.bootId = 0x5678;
        return o;
    }
    static bool Init(const GameServer::Options& o) { return gs().Initialize(o); }
    static int FailureCode() { return gs().startupFailureCode; }
    static bool StoresOpen() { return gs().persistence != nullptr || gs().worldSvc != nullptr; }
    static void SetProfile(mmo::store::ExperienceProfile p) { gs().expProfile = p; }
    static mmo::store::ExperienceProfile Profile() { return gs().expProfile; }
    // Schema16 E3 (review S1): the killer dies through the normal vitals path (ChangeVitals -> NoteVitals).
    static void KillPlayer(uint32_t sid)
    {
        PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(sid);
        gs().ChangeVitals(sid, *p, -(int64_t)p->vitals.maxHp - 1, 0, mmo::core::vitals::HpSource::MonsterDamage);
    }
    static GameServer::Exp16Stats Stats() { return gs().exp16Stats; }
    static GameServer::Exp16WireStats Wire() { return gs().exp16Wire; }
    static std::pair<bool, std::string> Gm(uint32_t sid, const std::string& line)
    {
        auto r = gs().GmExecute(NetworkManager::GetInstance().GetSession(sid), *PlayerManager::GetInstance().GetPlayer(sid), line.c_str());
        return { r.ok, r.status };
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
    // Pumps world replies only (no persistence flush) until the Exp16 decision count moves.
    static bool PumpUntilDecision(uint64_t before)
    {
        for (int i = 0; i < 400; i++) {
            const auto s = gs().exp16Stats;
            if (s.applied + s.reloaded + s.nothing != before) return true;
            if (gs().worldSvc) gs().worldSvc->Flush();
            Pump();
        }
        return false;
    }
    static void Shutdown() { gs().ShutdownGracefully(); }
    static void Autosave() { gs().AutosaveDirty(); }
    static void RespawnPolicy()
    {
        gs().respawnCfg.minDeadMs = 0;
        gs().respawnCfg.xpPenaltyPermille = 0;  // product rule: dying never deducts EXP (default 0)
    }
    static void RespawnDelay(uint64_t ms) { gs().respawnCfg.minDeadMs = ms; }
    static void RequestRespawn(uint32_t sid)
    {
        gs().HandleRespawnRequest(net().GetSession(sid));
    }
    static void PumpWorldOnly() { if (gs().worldSvc) gs().worldSvc->Flush(); Pump(); }
    static GameServer::AutosaveStats AutoStats() { return gs().autosaveStats; }
    static uint64_t SaveCalls() { return gs().testSaveCharacterCalls; }
    static bool Dirty(uint32_t sid)
    {
        auto it = gs().lastSaved.find(sid);
        return it == gs().lastSaved.end() || !GameServer::SameRecord(it->second, gs().ToRecord(*PlayerManager::GetInstance().GetPlayer(sid)));
    }
    static bool GrantBusy(int64_t id) { return gs().WorldGrantBusy(id); }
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
static void Attack(uint32_t sid, uint32_t target)
{
    C2S_Attack a{};
    a.targetId = target;
    P::net().Inject(sid, PacketType::C2S_Attack, a);
    P::Pump();
}
static std::vector<NetEvent> Of(const std::vector<NetEvent>& ev, uint32_t sid, PacketType t)
{
    std::vector<NetEvent> out;
    for (const auto& e : ev)
        if (e.kind == NetEvent::Kind::Packet && e.session == sid && e.type == t) out.push_back(e);
    return out;
}
template <typename T> static T As(const NetEvent& e) { T v{}; std::memcpy(&v, e.payload.data(), std::min(sizeof(T), e.payload.size())); return v; }

static MonsterEntity* AliveMonster()
{
    for (int round = 0; round < 6; ++round) {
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

// ---------------------------------------------------------------- runtime cases ----------------------------------
enum class Mid { None, ExpChange, VersionBump };
struct Want { bool apply; mmo::core::exp16::KillRefusal why; };
struct Mem { uint16_t level; uint64_t exp; uint32_t gold; int64_t dv; };
static Mem Snap(PlayerEntity* p) { return { p->level, p->exp, p->gold, p->dataVersion }; }

static int g_caseN = 0;
static bool Case(const char* name, Deco deco, Mid mid, Want want, uint16_t L0, uint64_t E0, uint32_t G0, uint64_t award,
                 uint32_t goldAward, mmo::store::KillAfter after)
{
    const int fail0 = g_fail;
    char user[32], cname[32];
    std::snprintf(user, sizeof(user), "e16u%d", ++g_caseN);
    std::snprintf(cname, sizeof(cname), "E16c%d", g_caseN);
    const uint32_t sid = Join(user, cname);
    PlayerEntity* p = Player(sid);
    CHECK(p != nullptr && p->characterCreated);
    if (!p) return false;
    const int64_t id = p->characterDbId;
    p->level = L0; p->exp = E0; p->gold = G0; p->RecalculateStats();
    P::Save(sid);
    SettleUntilIdle(id);
    const DbRow before = ReadRow(id);
    CHECK(before.ok && before.level == L0 && (uint64_t)before.exp == E0 && before.dataVersion == p->dataVersion);
    MonsterEntity* t = AliveMonster();
    CHECK(t != nullptr);
    if (!t) return false;
    t->expReward = award;
    t->goldReward = goldAward;
    P::Place(sid, t->x, t->y);
    P::FlushWorld();
    { std::lock_guard<std::mutex> l(g_mu); g_after = after; g_latchArmed = mid != Mid::None; g_latchReached = false; g_latchClosed = mid != Mid::None; }
    g_deco = (int)deco;
    const auto st0 = P::Stats();
    const uint64_t n0 = st0.applied + st0.reloaded + st0.nothing;
    const size_t mk = g_net.Mark();
    for (int i = 0; i < 200 && t->isAlive; ++i) { p->lastAttackTime = 0; p->hp = p->currentStats.maxHp; t->hp = 1; Attack(sid, t->id); }
    CHECK(!t->isAlive);
    if (mid != Mid::None) {
        { std::unique_lock<std::mutex> l(g_mu); g_cv.wait_for(l, std::chrono::seconds(30), [] { return g_latchReached; }); CHECK(g_latchReached); }
        if (mid == Mid::ExpChange) p->exp += 1;        // an EXP change nobody serialized
        if (mid == Mid::VersionBump) p->dataVersion += 1;
        { std::lock_guard<std::mutex> l(g_mu); g_latchClosed = false; }
        g_cv.notify_all();
    }
    const bool decided = P::PumpUntilDecision(n0);
    p = Player(sid);
    const Mem m = Snap(p);
    const DbRow committed = ReadRow(id);
    const auto st = P::Stats();
    const auto ev = g_net.Since(mk);
    if (deco == Deco::Unknown) {
        // Unknown never reaches the Exp16 decision: the shared hold + reload path runs (no apply).
        CHECK(!decided);
        CHECK(st.applied == st0.applied);
    } else {
        CHECK(decided);
        CHECK(st.byWhy[(size_t)want.why] == st0.byWhy[(size_t)want.why] + 1);
        CHECK((st.applied == st0.applied + 1) == want.apply);
    }
    // Every Exp16 MonsterDie is the non-reward form; no Legacy ExpUpdate is ever emitted on the Exp16 path.
    // Exp16 never emits the Legacy EXP-bearing packets (E2: these Build1 sessions get no wide frame either).
    CHECK(Of(ev, sid, PacketType::S2C_MonsterDie).empty());
    CHECK(Of(ev, sid, PacketType::S2C_ExpUpdate).empty());
    CHECK(Of(ev, sid, PacketType::S2C_MonsterDie64).empty() && Of(ev, sid, PacketType::S2C_ExpUpdate64).empty());
    if (want.apply) {
        // Exactly the committed after-values (chosen unlike any legacy GainExp result): GainExp was not used.
        CHECK(m.level == after.levelAfter && m.exp == (uint64_t)after.expAfter && m.gold == (uint32_t)after.goldAfter &&
              m.dv == before.dataVersion + 1 && committed.dataVersion == m.dv);
    } else {
        CHECK(!(m.level == after.levelAfter && m.exp == (uint64_t)after.expAfter && after.levelAfter != 0));
    }
    SettleUntilIdle(id);
    if (!want.apply) {
        // Reload: memory becomes the authoritative row.
        p = Player(sid);
        const DbRow db = ReadRow(id);
        CHECK(p && db.ok && p->level == db.level && p->exp == (uint64_t)db.exp && p->dataVersion == db.dataVersion && (int64_t)p->gold == db.gold);
    }
    const bool ok = g_fail == fail0;
    std::printf("[EXP16-GS] %-40s decided=%d applied=%llu reloaded=%llu mem L%u/%llu g%u dv%lld db dv%lld => %s\n", name, (int)decided,
        (unsigned long long)(st.applied - st0.applied), (unsigned long long)(st.reloaded - st0.reloaded), (unsigned)m.level,
        (unsigned long long)m.exp, (unsigned)m.gold, (long long)m.dv, (long long)committed.dataVersion, ok ? "PASS" : "FAIL");
    std::fflush(stdout);
    return ok;
}

static int RunRuntime(const std::string& dir)
{
    const std::string db = dir + "/gameserver_exp16_runtime.db";
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    g_dbPath = db;
    GameServer::Options o = P::Base(db);
    o.requiredClientBuild = 1;  // explicit Build1 sessions (the release default is now Build2)
    g_helloBuild = 1;
    o.testWrapWorldStore = [](std::unique_ptr<mmo::store::IWorldStore> st) -> std::unique_ptr<mmo::store::IWorldStore> {
        return std::make_unique<Exp16DecoStore>(std::move(st));
    };
    if (!P::Init(o)) { std::printf("FAIL: Initialize failed\n"); return 1; }
    P::SetProfile(mmo::store::ExperienceProfile::Exp16);  // networkless harness only (see header)
    using KR = mmo::core::exp16::KillRefusal;
    const mmo::store::KillAfter small{7, 123, 0, 0, 77, 0};
    int failed = 0, total = 0;
    auto run = [&](const char* n, Deco d, Mid mid, Want w, uint16_t L, uint64_t E, uint32_t G, uint64_t a, uint32_t ga, mmo::store::KillAfter af) {
        ++total;
        if (!Case(n, d, mid, w, L, E, G, a, ga, af)) ++failed;
    };
    run("fresh apply exact level/exp/gold/dv", Deco::Fresh, Mid::None, {true, KR::None}, 3, 10, 5, 20, 3, small);
    run("fresh apply no level change", Deco::Fresh, Mid::None, {true, KR::None}, 7, 0, 0, 5, 0, {7, 100, 5, 0, 0, 0});
    run("must-reload", Deco::MustReload, Mid::None, {false, KR::MustReload}, 3, 10, 5, 20, 3, small);
    run("replay (store answer + mustReload)", Deco::Replay, Mid::None, {false, KR::MustReload}, 3, 10, 5, 20, 3, small);
    run("no after (legacy-shaped outcome)", Deco::Pass, Mid::None, {false, KR::NoAfter}, 3, 10, 5, 20, 3, small);
    run("after.dataVersionAfter != before+1", Deco::AfterVersion, Mid::None, {false, KR::AfterVersion}, 3, 10, 5, 20, 3, small);
    run("unserialized EXP change mid-flight", Deco::Fresh, Mid::ExpChange, {false, KR::UnserializedExp}, 3, 10, 5, 20, 3, small);
    run("memVersion != expectedBefore", Deco::Fresh, Mid::VersionBump, {false, KR::MemVersion}, 3, 10, 5, 20, 3, small);
    run("unknown (Io, every retry lost)", Deco::Unknown, Mid::None, {false, KR::None}, 3, 10, 5, 20, 3, small);
    // Wide: after-values above uint32 are applied exactly (memory int64 domain); last, because the Legacy test store
    // underneath cannot persist them (the in-memory apply is what is checked).
    run("fresh apply wide exp above u32 (L1000)", Deco::Fresh, Mid::None, {true, KR::None}, 3, 10, 5, 20, 3,
        {1000, 0x100000005LL, 0x100000005LL, 0, 0xffffffffLL, 0});
    std::printf("[EXP16-GS] runtime: %d/%d cases passed\n", total - failed, total);
    P::Shutdown();
    return g_fail == 0 ? 0 : 1;
}

static int RunRefuseExp16(const std::string& dir)
{
    const std::string db = dir + "/gameserver_exp16_refused.db";
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    GameServer::Options o = P::Base(db);
    o.expProfile = mmo::store::ExperienceProfile::Exp16;
    o.requiredClientBuild = 2;  // Build2 without --db-instance-id is still refused (candidate gate)
    const bool started = P::Init(o);
    std::error_code ec;
    const bool noFile = !std::filesystem::exists(std::filesystem::u8path(db), ec);
    CHECK(!started);
    CHECK(P::FailureCode() == 2);
    CHECK(!P::StoresOpen());
    CHECK(P::net().initCalls == 0);  // no listener
    CHECK(noFile);                   // no store was opened or created
    std::printf("refuse-exp16: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
static int RunControlLegacy(const std::string& dir)
{
    const std::string db = dir + "/gameserver_exp16_control.db";
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    GameServer::Options o = P::Base(db);
    o.requiredClientBuild = 2;
    const bool started = P::Init(o);
    CHECK(started);
    CHECK(P::net().initCalls == 1);
    if (started) P::Shutdown();
    std::printf("control-legacy: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}

static std::string Bytes(const std::string& p)
{
    std::ifstream f(std::filesystem::u8path(p), std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}
static int RunRefuseLegacyOnV16(const std::string& dir)
{
    const std::string db = dir + "/gameserver_exp16_v16_" + std::to_string((long long)mmo::platform::NowMs()) + ".db";
    {
        mmo::deploy::LockStatus st;
        std::string e;
        auto x = mmo::deploy::FileDeployLock::Acquire(db, mmo::deploy::LockMode::Exclusive, st, e);
        std::unique_ptr<mmo::persist::Database> h;
        const auto s = x ? mmo::persist::offline::InitFresh(db, *x, 16, mmo::persist::DbIdentity::Exact("gs_exp16_v16"), "gameserver_exp16_tests", h)
                         : mmo::persist::offline::OfflineStatus::Io;
        CHECK(s == mmo::persist::offline::OfflineStatus::Ok);
        if (s != mmo::persist::offline::OfflineStatus::Ok) return 1;
    }
    const std::string before = Bytes(db);
    CHECK(!before.empty());
    GameServer::Options o = P::Base(db);  // Legacy (default)
    const bool started = P::Init(o);
    CHECK(!started);
    CHECK(P::net().initCalls == 0);
    CHECK(Bytes(db) == before);
    std::printf("refuse-legacy-on-v16: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}

// ---------------------------------------------------------------- E2: wire acceptance ------------------------------
static std::vector<NetEvent> Frames(const std::vector<NetEvent>& ev, uint32_t sid)
{
    std::vector<NetEvent> out;
    for (const auto& e : ev) if (e.kind == NetEvent::Kind::Packet && e.session == sid) out.push_back(e);
    return out;
}
// A kill of a Build2 session's character whose committed after-values carry `exp` at level 1000. Checks the exact
// 1051 (killer) and 1050 frames: opcode, 20-byte body, decoded values; no Legacy EXP packet.
static bool WireCase(const char* name, uint64_t exp, uint64_t applied)
{
    const int fail0 = g_fail;
    char user[32], cname[32];
    std::snprintf(user, sizeof(user), "w16u%d", ++g_caseN);
    std::snprintf(cname, sizeof(cname), "W16c%d", g_caseN);
    const uint32_t sid = Join(user, cname);
    PlayerEntity* p = Player(sid);
    CHECK(p && p->characterCreated);
    if (!p) return false;
    const int64_t id = p->characterDbId;
    p->level = 3; p->exp = 10; p->gold = 5; p->RecalculateStats();
    P::Save(sid);
    SettleUntilIdle(id);
    MonsterEntity* t = AliveMonster();
    CHECK(t != nullptr);
    if (!t) return false;
    t->expReward = 20; t->goldReward = 3;
    P::Place(sid, t->x, t->y);
    P::FlushWorld();
    { std::lock_guard<std::mutex> l(g_mu); g_after = mmo::store::KillAfter{1000, (int64_t)exp, (int64_t)applied, 0, 9, 0}; }
    g_deco = (int)Deco::Fresh;
    const auto st0 = P::Stats();
    const size_t mk = g_net.Mark();
    for (int i = 0; i < 200 && t->isAlive; ++i) { p->lastAttackTime = 0; p->hp = p->currentStats.maxHp; t->hp = 1; Attack(sid, t->id); }
    CHECK(P::PumpUntilDecision(st0.applied + st0.reloaded + st0.nothing));
    const auto ev = Frames(g_net.Since(mk), sid);
    CHECK(P::Stats().applied == st0.applied + 1);
    std::vector<NetEvent> d64, x64;
    for (const auto& e : ev) {
        CHECK(e.type != PacketType::S2C_MonsterDie && e.type != PacketType::S2C_ExpUpdate);  // never Legacy EXP packets
        if (e.type == PacketType::S2C_MonsterDie64) d64.push_back(e);
        if (e.type == PacketType::S2C_ExpUpdate64) x64.push_back(e);
    }
    CHECK(d64.size() == 1 && x64.size() == 1);
    if (d64.size() == 1) {
        GameplayV2Wire::MonsterDeath d;
        CHECK(d64[0].payload.size() == 20 && GameplayV2Wire::DecodeDeath(2, d64[0].payload.data(), d64[0].payload.size(), d));
        CHECK(d.monsterId == t->id && d.killerId == sid && d.exp == applied && d.gold == 4);  // gold 5 -> 9
    }
    if (x64.size() == 1) {
        GameplayV2Wire::ExpUpdate x;
        CHECK(x64[0].payload.size() == 20 && GameplayV2Wire::DecodeExp(2, x64[0].payload.data(), x64[0].payload.size(), x));
        CHECK(x.current == exp && x.required == 10000000000ull && x.level == 1000);
        // Mutation control: the same body is not a valid Build1 decode, and is not a death body.
        GameplayV2Wire::ExpUpdate y;
        CHECK(!GameplayV2Wire::DecodeExp(1, x64[0].payload.data(), x64[0].payload.size(), y));
    }
    CHECK(p->level == 1000 && p->exp == exp);
    const bool ok = g_fail == fail0;
    std::printf("[EXP16-WIRE] %-28s exp=%llu applied=%llu frames=%zu => %s\n", name, (unsigned long long)exp,
        (unsigned long long)applied, ev.size(), ok ? "PASS" : "FAIL");
    return ok;
}
static void CheckLeaderboard(uint32_t sid, bool expectBatch)
{
    const auto w0 = P::Wire();
    const size_t mk = g_net.Mark();
    P::net().Inject(sid, PacketType::C2S_Leaderboard, (uint8_t)0);
    P::Pump();
    const auto ev = Frames(g_net.Since(mk), sid);
    if (!expectBatch) {
        CHECK(ev.empty());
        CHECK(P::Wire().rankingRefused == w0.rankingRefused + 1);
        std::printf("[EXP16-WIRE] leaderboard refused as a whole: frames=%zu\n", ev.size());
        return;
    }
    CHECK(!ev.empty() && ev[0].type == PacketType::S2C_LeaderboardData && ev[0].payload.size() == 4);
    if (ev.empty()) return;
    uint32_t count = 0;
    std::memcpy(&count, ev[0].payload.data(), 4);
    CHECK(count >= 1 && ev.size() == 1 + (size_t)count);  // exactly count entries, nothing else
    uint16_t lastLevel = 0xffff; uint64_t lastExp = UINT64_MAX;
    for (size_t i = 1; i < ev.size(); ++i) {
        CHECK(ev[i].type == PacketType::S2C_LeaderboardEntry64 && ev[i].payload.size() == 78);  // never 74-byte entries
        GameplayV2Wire::RankingEntry r;
        CHECK(GameplayV2Wire::DecodeRanking(2, ev[i].payload.data(), ev[i].payload.size(), r));
        const PlayerEntity* pl = Player(r.playerId);
        CHECK(pl && r.level == pl->level && r.exp == pl->exp && std::strncmp(r.name.data(), pl->name, 32) == 0);
        CHECK(r.level < lastLevel || (r.level == lastLevel && r.exp <= lastExp));
        lastLevel = r.level; lastExp = r.exp;
    }
    CHECK(P::Wire().rankingBatches == w0.rankingBatches + 1);
    std::printf("[EXP16-WIRE] leaderboard batch count=%u frames=%zu\n", count, ev.size());
}

static int RunWire(const std::string& dir)
{
    const std::string db = dir + "/gameserver_exp16_wire.db";
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    g_dbPath = db;
    GameServer::Options o = P::Base(db);
    o.requiredClientBuild = 2;  // the Hello gate demands exactly Build2
    o.testWrapWorldStore = [](std::unique_ptr<mmo::store::IWorldStore> st) -> std::unique_ptr<mmo::store::IWorldStore> {
        return std::make_unique<Exp16DecoStore>(std::move(st));
    };
    if (!P::Init(o)) { std::printf("FAIL: Initialize failed\n"); return 1; }
    // Build mismatch: a Build1 client is refused at the Hello gate and never sees gameplay (wide or Legacy).
    {
        g_helloBuild = 1;
        const size_t mk = g_net.Mark();
        const uint32_t bad = Join("w16bad", "W16Bad");
        g_helloBuild = 2;
        bool gameplay = false, closed = false;
        for (const auto& e : g_net.Since(mk)) {
            if (e.session != bad) continue;
            if (e.kind == NetEvent::Kind::Disconnect) closed = true;
            if (e.kind == NetEvent::Kind::Packet && e.type != PacketType::S2C_HelloResult && e.type != PacketType::S2C_Error) gameplay = true;
        }
        CHECK(!gameplay && closed && Player(bad) == nullptr);
        std::printf("[EXP16-WIRE] build1 client on a Build2 gate: gameplay=%d closed=%d\n", (int)gameplay, (int)closed);
    }
    g_helloBuild = 2;
    P::SetProfile(mmo::store::ExperienceProfile::Exp16);  // networkless harness (Exp16 network start is refused)
    int failed = 0, total = 0;
    auto run = [&](const char* n, uint64_t e, uint64_t a) { ++total; if (!WireCase(n, e, a)) ++failed; };
    run("UINT32_MAX", 0xffffffffull, 0xffffffffull);
    run("UINT32_MAX+1", 0x100000000ull, 7);
    run("2^53+1", (1ull << 53) + 1, (1ull << 53) + 1);
    run("INT64_MAX", (uint64_t)INT64_MAX, (uint64_t)INT64_MAX);
    std::printf("[EXP16-WIRE] paired values: %d/%d cases passed\n", total - failed, total);
    // Leaderboard: whole batch, 4-byte count + 78-byte 1052 entries, order and exact wide EXP.
    const uint32_t viewer = Join("w16lb", "W16Lb");
    CheckLeaderboard(viewer, true);
    // Mutation control: one invalid UTF-8 name refuses the WHOLE batch (no count frame, no partial entries).
    PlayerEntity* v = Player(viewer);
    char saved[MAX_NAME_LENGTH];
    std::memcpy(saved, v->name, sizeof(saved));
    v->name[0] = (char)0xff;
    CheckLeaderboard(viewer, false);
    std::memcpy(v->name, saved, sizeof(saved));
    CheckLeaderboard(viewer, true);
    // GM tools are refused under Exp16 (no Legacy-curve remap).
    v->gmLevel = 3;
    const auto g1 = P::Gm(viewer, "/level 5"), g2 = P::Gm(viewer, "/stat exp 5");
    CHECK(!g1.first && g1.second == "refused:exp16");
    CHECK(!g2.first && g2.second == "refused:exp16");
    std::printf("[EXP16-WIRE] gm /level -> %s, /stat exp -> %s\n", g1.second.c_str(), g2.second.c_str());
    P::Shutdown();
    return g_fail == 0 ? 0 : 1;
}

static int RunRefuseExp16Build1(const std::string& dir)
{
    const std::string db = dir + "/gameserver_exp16_build1.db";
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    GameServer::Options o = P::Base(db);
    o.expProfile = mmo::store::ExperienceProfile::Exp16;
    o.requiredClientBuild = 1;
    std::error_code ec;
    CHECK(!P::Init(o));
    CHECK(P::FailureCode() == 2 && !P::StoresOpen() && P::net().initCalls == 0 && !std::filesystem::exists(std::filesystem::u8path(db), ec));
    std::printf("refuse-exp16-build1: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}

// ---------------------------------------------------------------- F1: autosave vs world grant ----------------------
// Legacy profile. While a kill grant is in flight (latched before / after the commit), while its reply is being
// applied, and while a hold + reload is pending, AutosaveDirty must defer: no SaveCharacter, lastSaved unchanged,
// the character stays dirty and is saved by a later autosave. Codex's L44 / cap case: L44, exp cap-5, award 10.
// Known Legacy limit (recorded, not changed here): the Legacy store does not normalize level/exp durably; the
// committed row is (L44, cap) and the level-up exists only in memory until the next successful save.
enum class LatchAt { BeforeCommit, AfterCommit };
static bool AutosaveCase(const char* name, LatchAt where)
{
    const int fail0 = g_fail;
    char user[32], cname[32];
    std::snprintf(user, sizeof(user), "f1u%d", ++g_caseN);
    std::snprintf(cname, sizeof(cname), "F1c%d", g_caseN);
    const uint32_t sid = Join(user, cname);
    PlayerEntity* p = Player(sid);
    CHECK(p && p->characterCreated);
    if (!p) return false;
    const int64_t id = p->characterDbId;
    const uint64_t cap = mmo::exp64::kV15ExpCap;
    p->level = 44; p->exp = cap - 5; p->RecalculateStats();
    P::Save(sid);
    SettleUntilIdle(id);
    MonsterEntity* t = AliveMonster();
    CHECK(t != nullptr);
    if (!t) return false;
    t->expReward = 10; t->goldReward = 0;
    P::Place(sid, t->x, t->y);
    P::FlushWorld();
    {
        std::lock_guard<std::mutex> l(g_mu);
        g_latchBeforeArmed = where == LatchAt::BeforeCommit;
        g_latchArmed = where == LatchAt::AfterCommit;
        g_latchReached = false;
        g_latchClosed = true;
    }
    for (int i = 0; i < 200 && t->isAlive; ++i) { p->lastAttackTime = 0; p->hp = p->currentStats.maxHp; t->hp = 1; Attack(sid, t->id); }
    CHECK(!t->isAlive);
    { std::unique_lock<std::mutex> l(g_mu); g_cv.wait_for(l, std::chrono::seconds(30), [] { return g_latchReached; }); CHECK(g_latchReached); }
    // (1) grant in flight: make the character dirty (hp) and autosave -> deferred, dirty kept, no save.
    CHECK(P::GrantBusy(id));
    p->hp = (std::max)(1, p->hp - 3);
    const auto a0 = P::AutoStats();
    const uint64_t c0 = P::SaveCalls();
    CHECK(P::Dirty(sid));
    P::Autosave();
    CHECK(P::SaveCalls() == c0 && P::AutoStats().deferred == a0.deferred + 1 && P::Dirty(sid));
    // Release the latch; (2) reply applied (Legacy InMemory: GainExp + its own grant save).
    { std::lock_guard<std::mutex> l(g_mu); g_latchClosed = false; }
    g_cv.notify_all();
    for (int i = 0; i < 400 && P::KillPending(t->id); ++i) P::PumpWorldOnly();
    CHECK(!P::KillPending(t->id));
    // (3) save-ACK / reload: hold + reload pending; a dirty character autosaved now is deferred, dirty kept.
    P::Reload(sid);
    p = Player(sid);
    p->hp = (std::max)(1, p->hp - 1);
    const auto a1 = P::AutoStats();
    const uint64_t c1 = P::SaveCalls();
    P::Autosave();
    CHECK(P::SaveCalls() == c1 && P::AutoStats().deferred == a1.deferred + 1);
    SettleUntilIdle(id);
    // (4) after the reload: memory == DB; a later dirty change is saved by the next autosave (intent not dropped).
    p = Player(sid);
    const DbRow afterReload = ReadRow(id);
    CHECK(afterReload.ok && p->level == afterReload.level && p->exp == (uint64_t)afterReload.exp && p->dataVersion == afterReload.dataVersion);
    p->hp = (std::max)(1, p->hp - 1);
    const uint64_t c2 = P::SaveCalls();
    P::Autosave();
    CHECK(P::SaveCalls() == c2 + 1 && !P::Dirty(sid));
    SettleUntilIdle(id);
    const DbRow fin = ReadRow(id);
    CHECK(fin.ok && fin.level == p->level && (uint64_t)fin.exp == p->exp && fin.dataVersion == p->dataVersion);
    const bool ok = g_fail == fail0;
    std::printf("[F1] %-34s final L%u exp=%llu dv=%lld (db L%lld exp=%lld dv=%lld) => %s\n", name, (unsigned)p->level,
        (unsigned long long)p->exp, (long long)p->dataVersion, (long long)fin.level, (long long)fin.exp, (long long)fin.dataVersion, ok ? "PASS" : "FAIL");
    return ok;
}
static int RunAutosave(const std::string& dir)
{
    const std::string db = dir + "/gameserver_exp16_autosave.db";
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    g_dbPath = db;
    GameServer::Options o = P::Base(db);
    o.testWrapWorldStore = [](std::unique_ptr<mmo::store::IWorldStore> st) -> std::unique_ptr<mmo::store::IWorldStore> {
        return std::make_unique<Exp16DecoStore>(std::move(st));
    };
    if (!P::Init(o)) { std::printf("FAIL: Initialize failed\n"); return 1; }
    int failed = 0;
    if (!AutosaveCase("L44 cap-5 +10, latch before commit", LatchAt::BeforeCommit)) ++failed;
    if (!AutosaveCase("L44 cap-5 +10, latch after commit", LatchAt::AfterCommit)) ++failed;
    std::printf("[F1] autosave vs grant: %d/2 cases passed\n", 2 - failed);
    P::Shutdown();
    return g_fail == 0 ? 0 : 1;
}

// ---------------------------------------------------------------- E3: end to end on a real v16 SQLite file ---------
// The REAL GameServer (fake transport) on a real schema-16 SQLite database with Options.expProfile = Exp16: the game
// store (SqliteGameStore::OpenProfile) and the world store (WorldStore::Open) both open through the capped V16 path
// with the configured db_instance_id. The candidate network gate admits it (build 2 + SQLite + db_instance_id; no seam). No store
// wrapper: every kill is the real WorldStore::CommitKill16; every save is the real Exp16 game store.
static const char* kE3Id = "gs_exp16_e3_instance";
static std::string MakeV16(const std::string& dir, const char* tag, int version)
{
    const std::string db = dir + "/gameserver_exp16_" + tag + "_" + std::to_string((long long)mmo::platform::NowMs()) + ".db";
    mmo::deploy::LockStatus st;
    std::string e;
    auto x = mmo::deploy::FileDeployLock::Acquire(db, mmo::deploy::LockMode::Exclusive, st, e);
    std::unique_ptr<mmo::persist::Database> h;
    const auto s = x ? mmo::persist::offline::InitFresh(db, *x, version, mmo::persist::DbIdentity::Exact(kE3Id), "gameserver_exp16_tests", h)
                     : mmo::persist::offline::OfflineStatus::Io;
    CHECK(s == mmo::persist::offline::OfflineStatus::Ok);
    return db;
}
static std::string Q1Db(const std::string& sql)
{
    sqlite3* h = nullptr;
    std::string out = "<none>";
    if (sqlite3_open_v2(g_dbPath.c_str(), &h, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK) {
        sqlite3_busy_timeout(h, 5000);
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(h, sql.c_str(), -1, &st, nullptr) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) {
            auto* t = reinterpret_cast<const char*>(sqlite3_column_text(st, 0));
            out = t ? t : "<null>";
        }
        sqlite3_finalize(st);
    }
    sqlite3_close(h);
    return out;
}
// Login + C2S_CreateCharacter with the existing name = select-or-create: loads the stored character (LoadCharacter).
static uint32_t Relogin(const char* user, const char* charName)
{
    const uint32_t sid = P::net().Connect();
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
// One value: Join -> level 1000 / exp = target - 20 saved -> kill (+20 exp, +3 gold) committed by the real Exp16
// world store -> exact 1051 + 1050 frames and memory -> autosave -> logout -> login reload shows the value exactly.
static bool E2eCase(const char* name, uint64_t target)
{
    const int fail0 = g_fail;
    constexpr uint64_t kAward = 20;
    char user[32], cname[32];
    std::snprintf(user, sizeof(user), "e3u%d", ++g_caseN);
    std::snprintf(cname, sizeof(cname), "E3c%d", g_caseN);
    const uint32_t sid = Join(user, cname);
    PlayerEntity* p = Player(sid);
    CHECK(p && p->characterCreated);
    if (!p) return false;
    const int64_t id = p->characterDbId;
    CHECK(Q1Db("SELECT exp_curve_version FROM characters WHERE id=" + std::to_string(id)) == "16");
    p->level = 1000; p->exp = target - kAward; p->gold = 5; p->RecalculateStats();
    P::Save(sid);
    SettleUntilIdle(id);
    const DbRow pre = ReadRow(id);
    CHECK(pre.ok && pre.level == 1000 && (uint64_t)pre.exp == target - kAward && pre.gold == 5);
    // kill -> commit -> 1051 + 1050
    MonsterEntity* t = AliveMonster();
    CHECK(t != nullptr);
    if (!t) return false;
    t->expReward = (decltype(t->expReward))kAward; t->goldReward = 3;
    P::Place(sid, t->x, t->y);
    P::FlushWorld();
    const auto st0 = P::Stats();
    const size_t mk = g_net.Mark();
    for (int i = 0; i < 200 && t->isAlive; ++i) { p->lastAttackTime = 0; p->hp = p->currentStats.maxHp; t->hp = 1; Attack(sid, t->id); }
    CHECK(P::PumpUntilDecision(st0.applied + st0.reloaded + st0.nothing));
    CHECK(P::Stats().applied == st0.applied + 1);
    const auto ev = Frames(g_net.Since(mk), sid);
    std::vector<NetEvent> d64, x64;
    for (const auto& e : ev) {
        CHECK(e.type != PacketType::S2C_MonsterDie && e.type != PacketType::S2C_ExpUpdate);
        if (e.type == PacketType::S2C_MonsterDie64) d64.push_back(e);
        if (e.type == PacketType::S2C_ExpUpdate64) x64.push_back(e);
    }
    CHECK(d64.size() == 1 && x64.size() == 1);
    if (d64.size() == 1) {
        GameplayV2Wire::MonsterDeath d;
        CHECK(d64[0].payload.size() == 20 && GameplayV2Wire::DecodeDeath(2, d64[0].payload.data(), d64[0].payload.size(), d));
        CHECK(d.monsterId == t->id && d.killerId == sid && d.exp == kAward && d.gold == 3);
    }
    if (x64.size() == 1) {
        GameplayV2Wire::ExpUpdate x;
        CHECK(x64[0].payload.size() == 20 && GameplayV2Wire::DecodeExp(2, x64[0].payload.data(), x64[0].payload.size(), x));
        CHECK(x.current == target && x.level == 1000 && x.required == 10000000000ull);
    }
    CHECK(p->level == 1000 && p->exp == target && p->gold == 8);
    SettleUntilIdle(id);
    const DbRow afterKill = ReadRow(id);
    CHECK(afterKill.ok && afterKill.level == 1000 && (uint64_t)afterKill.exp == target && afterKill.gold == 8 &&
          afterKill.dataVersion == pre.dataVersion + 1 && afterKill.dataVersion == p->dataVersion);
    CHECK(Q1Db("SELECT exp_after || ':' || level_after || ':' || legacy_v15 FROM world_kills WHERE killer_character_id=" + std::to_string(id)) ==
          std::to_string(target) + ":1000:0");
    // autosave: a dirty change (hp) is saved by the autosave pass with the wide exp intact.
    p->hp = (std::max)(1, p->hp - 1);
    CHECK(P::Dirty(sid));
    const uint64_t c0 = P::SaveCalls();
    P::Autosave();
    CHECK(P::SaveCalls() == c0 + 1 && !P::Dirty(sid));
    SettleUntilIdle(id);
    const DbRow afterAuto = ReadRow(id);
    CHECK(afterAuto.ok && afterAuto.level == 1000 && (uint64_t)afterAuto.exp == target && afterAuto.dataVersion == p->dataVersion);
    CHECK(Q1Db("SELECT typeof(exp) FROM characters WHERE id=" + std::to_string(id)) == "integer");
    // Review V2: a leaderboard request with this wide value online never aborts and is one whole 4 + 78*n batch.
    {
        const size_t mk3 = g_net.Mark();
        const auto w0 = P::Wire();
        P::net().Inject(sid, PacketType::C2S_Leaderboard, (uint8_t)0);
        P::Pump();
        const auto lb = Frames(g_net.Since(mk3), sid);
        CHECK(!lb.empty() && lb[0].type == PacketType::S2C_LeaderboardData && lb[0].payload.size() == 4);
        uint32_t count = 0;
        if (!lb.empty() && lb[0].payload.size() == 4) std::memcpy(&count, lb[0].payload.data(), 4);
        CHECK(count >= 1 && lb.size() == 1 + (size_t)count && P::Wire().rankingBatches == w0.rankingBatches + 1);
        bool sawSelf = false;
        for (size_t i = 1; i < lb.size(); ++i) {
            CHECK(lb[i].type == PacketType::S2C_LeaderboardEntry64 && lb[i].payload.size() == 78);
            GameplayV2Wire::RankingEntry r;
            if (GameplayV2Wire::DecodeRanking(2, lb[i].payload.data(), lb[i].payload.size(), r) && r.playerId == sid)
                sawSelf = r.exp == target && r.level == 1000;
        }
        CHECK(sawSelf);
    }
    // logout -> login: the reloaded character shows the value exactly.
    P::net().InjectDisconnect(sid);
    P::Settle();
    SettleUntilIdle(id);
    CHECK(Player(sid) == nullptr);
    const size_t mk2 = g_net.Mark();
    const uint32_t sid2 = Relogin(user, cname);
    SettleUntilIdle(id);
    PlayerEntity* q = Player(sid2);
    CHECK(q && q->characterCreated && q->characterDbId == id);
    if (q) CHECK(q->level == 1000 && q->exp == target && q->gold == 8 && q->dataVersion == afterAuto.dataVersion);
    size_t initialUpdates = 0;
    bool selectedBeforeExp = false;
    for (const auto& e : Frames(g_net.Since(mk2), sid2)) {
        if (e.type == PacketType::S2C_CharacterCreated) selectedBeforeExp = true;
        CHECK(e.type != PacketType::S2C_ExpUpdate);  // never a narrow EXP frame for a Build2 session under Exp16
        if (e.type == PacketType::S2C_ExpUpdate64) {
            ++initialUpdates;
            CHECK(selectedBeforeExp);
            GameplayV2Wire::ExpUpdate x;
            CHECK(GameplayV2Wire::DecodeExp(2, e.payload.data(), e.payload.size(), x) && x.current == target && x.level == 1000);
        }
    }
    CHECK(initialUpdates == 1);
    const DbRow fin = ReadRow(id);
    const bool ok = g_fail == fail0;
    std::printf("[EXP16-E3] %-13s target=%llu mem L%u exp=%llu db L%lld exp=%lld dv=%lld => %s\n", name, (unsigned long long)target,
        q ? (unsigned)q->level : 0u, q ? (unsigned long long)q->exp : 0ull, (long long)fin.level, (long long)fin.exp,
        (long long)fin.dataVersion, ok ? "PASS" : "FAIL");
    if (q) { P::net().InjectDisconnect(sid2); P::Settle(); SettleUntilIdle(id); }
    return ok;
}
// Review S1: an Exp16 committed level-up while the killer is dead. GameServer sets p->hp = maxHp, then
// LevelUpVitals -> ChangeVitals is refused on a dead Vitals and NoteVitals mirrors p.hp back to vitals.hp (0): the
// saved row and memory both keep hp 0 / dead, at the new level.
static bool E2eDeadLevelUp()
{
    const int fail0 = g_fail;
    const uint32_t sid = Join("e3dead", "E3Dead");
    PlayerEntity* p = Player(sid);
    CHECK(p && p->characterCreated);
    if (!p) return false;
    const int64_t id = p->characterDbId;
    const uint64_t req999 = 10ull * 999 * 999 * 999;
    p->level = 999; p->exp = req999 - 10; p->gold = 0; p->RecalculateStats();
    P::Save(sid);
    SettleUntilIdle(id);
    MonsterEntity* t = AliveMonster();
    CHECK(t != nullptr);
    if (!t) return false;
    t->expReward = 20; t->goldReward = 0;
    P::Place(sid, t->x, t->y);
    P::FlushWorld();
    const auto st0 = P::Stats();
    for (int i = 0; i < 200 && t->isAlive; ++i) { p->lastAttackTime = 0; p->hp = p->currentStats.maxHp; t->hp = 1; Attack(sid, t->id); }
    const auto st1 = P::Stats();
    const bool undecided = st1.applied + st1.reloaded + st1.nothing == st0.applied + st0.reloaded + st0.nothing;
    CHECK(undecided);  // the reply is still pending: the death below happens before the apply
    P::KillPlayer(sid);
    CHECK(p->vitals.dead && p->hp == 0);
    CHECK(P::PumpUntilDecision(st0.applied + st0.reloaded + st0.nothing));
    CHECK(P::Stats().applied == st0.applied + 1);
    CHECK(p->level == 1000);  // exp after the level-up follows curve 16 (Exp16KillReceipt); compared with the row below
    CHECK(p->vitals.dead && p->vitals.hp == 0 && p->hp == 0);
    SettleUntilIdle(id);
    const DbRow r = ReadRow(id);
    CHECK(r.ok && r.level == 1000 && (uint64_t)r.exp == p->exp && r.dataVersion == p->dataVersion);
    CHECK(Q1Db("SELECT exp_after FROM world_kills WHERE killer_character_id=" + std::to_string(id)) == std::to_string(p->exp));
    CHECK(Q1Db("SELECT hp FROM characters WHERE id=" + std::to_string(id)) == "0");
    const bool ok = g_fail == fail0;
    std::printf("[EXP16-E3] dead-killer level-up: mem L%u exp=%llu hp=%d vitals.hp=%d dead=%d db hp=%s => %s\n", (unsigned)p->level, (unsigned long long)p->exp, p->hp,
        p->vitals.hp, (int)p->vitals.dead, Q1Db("SELECT hp FROM characters WHERE id=" + std::to_string(id)).c_str(), ok ? "PASS" : "FAIL");
    return ok;
}
static int RunE3E2e(const std::string& dir)
{
    const std::string db = MakeV16(dir, "e3", 16);
    g_dbPath = db;
    GameServer::Options o = P::Base(db);
    o.expProfile = mmo::store::ExperienceProfile::Exp16;
    o.requiredClientBuild = 2;
    o.dbInstanceId = kE3Id;
    g_helloBuild = 2;
    // Negative controls first (candidate network gate, no seam): no db_instance_id / required build 1 / a postgres
    // url are each refused before any store or listener.
    {
        GameServer::Options n = o; n.dbInstanceId.clear();
        CHECK(!P::Init(n) && P::FailureCode() == 2 && !P::StoresOpen() && P::net().initCalls == 0);
        n = o; n.requiredClientBuild = 1;
        CHECK(!P::Init(n) && P::FailureCode() == 2 && !P::StoresOpen() && P::net().initCalls == 0);
        n = o; n.dbInstanceId = "bad id!";
        CHECK(!P::Init(n) && P::FailureCode() == 2 && !P::StoresOpen() && P::net().initCalls == 0);
        n = P::Base("postgres:host=127.0.0.1 port=1 dbname=none"); n.expProfile = o.expProfile;
        n.requiredClientBuild = 2; n.dbInstanceId = kE3Id;
        CHECK(!P::Init(n) && P::FailureCode() == 2 && !P::StoresOpen() && P::net().initCalls == 0);
    }
    if (!P::Init(o)) { std::printf("FAIL: Initialize (Exp16, v16, build 2, db_instance_id) failed\n"); return 1; }
    CHECK(P::Profile() == mmo::store::ExperienceProfile::Exp16);
    int failed = 0, total = 0;
    auto run = [&](const char* n, uint64_t v) { ++total; if (!E2eCase(n, v)) ++failed; };
    run("UINT32_MAX", 0xffffffffull);
    run("UINT32_MAX+1", 0x100000000ull);
    run("2^53+1", (1ull << 53) + 1);
    run("INT64_MAX", (uint64_t)INT64_MAX);
    ++total; if (!E2eDeadLevelUp()) ++failed;
    // Review V1 / V2 / S2: over the WHOLE run (kills, reloads, relogins, leaderboards) no Legacy EXP-bearing packet
    // and no 74-byte Legacy leaderboard entry was sent to anyone.
    size_t legacyDie = 0, legacyExp = 0, narrowEntries = 0;
    for (const auto& e : g_net.Since(0)) {
        if (e.kind != NetEvent::Kind::Packet) continue;
        if (e.type == PacketType::S2C_MonsterDie) ++legacyDie;
        if (e.type == PacketType::S2C_ExpUpdate) ++legacyExp;
        if (e.type == PacketType::S2C_LeaderboardData && e.payload.size() != 4) ++narrowEntries;
    }
    CHECK(legacyDie == 0 && legacyExp == 0 && narrowEntries == 0);
    std::printf("[EXP16-E3] whole run: legacy MonsterDie=%zu ExpUpdate=%zu 74-byte entries=%zu\n", legacyDie, legacyExp, narrowEntries);
    std::printf("[EXP16-E3] end-to-end: %d/%d cases passed\n", total - failed, total);
    P::Shutdown();
    return g_fail == 0 ? 0 : 1;
}
// Regression: the real Exp16 respawn saves and publishes the deducted EXP once, at every wire boundary.
static bool E3RespawnCase(uint64_t before)
{
    const int fail0 = g_fail;
    char user[32], cname[32];
    std::snprintf(user, sizeof(user), "rsu%d", ++g_caseN);
    std::snprintf(cname, sizeof(cname), "Rsc%d", g_caseN);
    const uint32_t sid = Join(user, cname);
    PlayerEntity* p = Player(sid);
    CHECK(p && p->characterCreated);
    if (!p) return false;
    const int64_t id = p->characterDbId;
    p->level = 1000; p->exp = before; p->RecalculateStats();
    P::Save(sid); SettleUntilIdle(id);
    P::KillPlayer(sid);
    CHECK(p->vitals.dead && p->hp == 0);
    // A too-early request neither revives, deducts, saves nor publishes an EXP update.
    P::RespawnDelay(1000000);
    const size_t earlyMark = g_net.Mark();
    const uint64_t earlySaves = P::SaveCalls();
    P::RequestRespawn(sid);
    CHECK(p->vitals.dead && p->exp == before && P::SaveCalls() == earlySaves);
    CHECK(Frames(g_net.Since(earlyMark), sid).empty());
    P::RespawnDelay(0);
    const size_t mark = g_net.Mark();
    P::RequestRespawn(sid);
    const uint64_t after = before;  // product rule: no death penalty -> EXP and level unchanged
    CHECK(!p->vitals.dead && p->hp > 0 && p->exp == before && p->level == 1000);
    size_t updates = 0, respawns = 0;
    for (const auto& e : Frames(g_net.Since(mark), sid)) {
        CHECK(e.type != PacketType::S2C_ExpUpdate);
        if (e.type == PacketType::S2C_PlayerRespawn) ++respawns;
        if (e.type == PacketType::S2C_ExpUpdate64) {
            ++updates;
            GameplayV2Wire::ExpUpdate x;
            CHECK(GameplayV2Wire::DecodeExp(2, e.payload.data(), e.payload.size(), x));
            CHECK(x.current == after && x.required == 10000000000ull && x.level == 1000);
        }
    }
    CHECK(respawns == 1 && updates == 1);
    const size_t duplicateMark = g_net.Mark();
    const uint64_t saves = P::SaveCalls();
    P::RequestRespawn(sid);
    CHECK(p->exp == after && !p->vitals.dead && P::SaveCalls() == saves);
    for (const auto& e : Frames(g_net.Since(duplicateMark), sid))
        CHECK(e.type != PacketType::S2C_PlayerRespawn && e.type != PacketType::S2C_ExpUpdate64);
    SettleUntilIdle(id);
    const auto row = ReadRow(id);
    CHECK(row.ok && row.level == 1000 && row.exp == (int64_t)after && row.dataVersion == p->dataVersion);
    P::net().InjectDisconnect(sid); P::Settle(); SettleUntilIdle(id);
    const size_t reloginMark = g_net.Mark();
    const uint32_t sid2 = Relogin(user, cname);
    SettleUntilIdle(id);
    PlayerEntity* q = Player(sid2);
    CHECK(q && q->level == 1000 && q->exp == after);
    size_t initialUpdates = 0;
    for (const auto& e : Frames(g_net.Since(reloginMark), sid2)) {
        CHECK(e.type != PacketType::S2C_ExpUpdate);
        if (e.type == PacketType::S2C_ExpUpdate64) {
            ++initialUpdates;
            GameplayV2Wire::ExpUpdate x;
            CHECK(GameplayV2Wire::DecodeExp(2, e.payload.data(), e.payload.size(), x));
            CHECK(x.current == after && x.level == 1000);
        }
    }
    CHECK(initialUpdates == 1);
    P::net().InjectDisconnect(sid2); P::Settle(); SettleUntilIdle(id);
    std::printf("[E3-RESPAWN] before=%llu after=%llu updates=%zu initial=%zu => %s\n",
        (unsigned long long)before, (unsigned long long)after, updates, initialUpdates, g_fail == fail0 ? "PASS" : "FAIL");
    return g_fail == fail0;
}
static int RunE3Respawn(const std::string& dir)
{
    g_dbPath = MakeV16(dir, "respawn", 16);
    auto o = P::Base(g_dbPath);
    o.expProfile = mmo::store::ExperienceProfile::Exp16;
    o.requiredClientBuild = 2; o.dbInstanceId = kE3Id;
    g_helloBuild = 2;
    if (!P::Init(o)) { std::printf("FAIL Exp16 respawn init\n"); return 1; }
    P::RespawnPolicy();
    E3RespawnCase(0xffffffffull);
    E3RespawnCase(0x100000000ull);
    E3RespawnCase((1ull << 53) + 1);
    E3RespawnCase((uint64_t)INT64_MAX);
    P::Shutdown();
    return g_fail == 0 ? 0 : 1;
}
// Exp16 on a v15 file / with the wrong db_instance_id refuses startup, the file is unchanged.
static int RunE3Refuse(const std::string& dir, bool v15)
{
    const std::string db = MakeV16(dir, v15 ? "e3r15" : "e3rid", v15 ? 15 : 16);
    const std::string before = Bytes(db);
    GameServer::Options o = P::Base(db);
    o.expProfile = mmo::store::ExperienceProfile::Exp16;
    o.requiredClientBuild = 2;
    o.dbInstanceId = v15 ? kE3Id : "gs_exp16_other_instance";
    CHECK(!P::Init(o));
    CHECK(P::net().initCalls == 0);
    CHECK(!before.empty() && Bytes(db) == before);
    std::printf("e3-refuse-%s: %d passed, %d failed\n", v15 ? "v15" : "identity", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}

int main(int argc, char** argv)
{
    if (argc < 3) { std::printf("usage: gameserver_exp16_tests <refuse-exp16|control-legacy|refuse-legacy-on-v16|runtime> <scratch dir>\n"); return 2; }
    const std::string mode = argv[1], dir = argv[2];
    int rc = 2;
    if (mode == "refuse-exp16") rc = RunRefuseExp16(dir);
    else if (mode == "control-legacy") rc = RunControlLegacy(dir);
    else if (mode == "refuse-legacy-on-v16") rc = RunRefuseLegacyOnV16(dir);
    else if (mode == "runtime") rc = RunRuntime(dir);
    else if (mode == "wire") rc = RunWire(dir);
    else if (mode == "autosave") rc = RunAutosave(dir);
    else if (mode == "refuse-exp16-build1") rc = RunRefuseExp16Build1(dir);
    else if (mode == "e3-e2e") rc = RunE3E2e(dir);
    else if (mode == "e3-respawn") rc = RunE3Respawn(dir);
    else if (mode == "e3-refuse-v15") rc = RunE3Refuse(dir, true);
    else if (mode == "e3-refuse-identity") rc = RunE3Refuse(dir, false);
    std::printf("gameserver_exp16_tests %s: %d checks passed, %d failed\n", mode.c_str(), g_pass, g_fail);
    return rc;
}
