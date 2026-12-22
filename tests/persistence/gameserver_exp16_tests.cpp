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
    static GameServer::Exp16Stats Stats() { return gs().exp16Stats; }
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
    for (const auto& e : Of(ev, sid, PacketType::S2C_MonsterDie)) {
        const auto d = As<S2C_MonsterDie>(e);
        CHECK(d.killerId == 0 && d.expReward == 0 && d.goldReward == 0);
    }
    CHECK(Of(ev, sid, PacketType::S2C_ExpUpdate).empty());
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
    o.requiredClientBuild = 2;  // even an explicit Build2 requirement does not unlock it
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

int main(int argc, char** argv)
{
    if (argc < 3) { std::printf("usage: gameserver_exp16_tests <refuse-exp16|control-legacy|refuse-legacy-on-v16|runtime> <scratch dir>\n"); return 2; }
    const std::string mode = argv[1], dir = argv[2];
    int rc = 2;
    if (mode == "refuse-exp16") rc = RunRefuseExp16(dir);
    else if (mode == "control-legacy") rc = RunControlLegacy(dir);
    else if (mode == "refuse-legacy-on-v16") rc = RunRefuseLegacyOnV16(dir);
    else if (mode == "runtime") rc = RunRuntime(dir);
    std::printf("gameserver_exp16_tests %s: %d checks passed, %d failed\n", mode.c_str(), g_pass, g_fail);
    return rc;
}
