// Schema17 party award lane D2 (owner: Claude): --party-awards in the REAL GameServer on a real schema-17 SQLite file
// (fake in-process transport copied from gameserver_exp16_tests.cpp lines 9-202, i.e. gameserver_combat_tests.cpp).
// Usage: gameserver_party_award_tests <mode> <scratch dir>
//   e2e    : Exp16 + --party-awards on v17. Parties of 2 and 3 (one far member): every kill is ONE CommitKillParty16;
//            each member's memory EXP / level / gold / dataVersion equals its DB row, gold is split by CharId, every
//            eligible member gets exactly one 1050 (absolute), every near session exactly one 1051 per kill.
//   retry  : a committed party kill whose reply is lost (Io): same RequestId retried -> Replayed -> every participant
//            reloaded, nothing applied twice, one 1051.
//   feedback: --party-reward-feedback (C2S 52 / S2C 1055 Ready / S2C 1054 hint). A Committed party kill sends each
//            Ready member exactly one 1054 (applied EXP/gold, RequestId = the kill's, per-session seq 1, 2, ...), an
//            incapable member none, 1051 still once; a Replayed kill sends none; feature off: C2S 52 gets no 1055 at
//            all; feature on without --party-awards (v16): only the explicit Unavailable (0,0), never Ready.
//   refuse : startup refusals of the flag (Legacy, PostgreSQL, v16 file, flag off on a v17 file); files unchanged.
// MMO_PARTY_AWARD_PG (gameserver_party_award_pg_tests.cpp, party-PG lane): the SAME cases on a private PostgreSQL schema
// (postgres:<MMO_PG_CONNINFO> options='-csearch_path=<own schema>'), upgraded 15 -> 16 -> 17 through the explicit
// operator upgrades. Without MMO_PG_CONNINFO it prints NOT TESTED and exits 77. Its refuse mode covers the PG open:
// v16 schema, flag off on v17, wrong identity, Legacy + flag, a forged 17 (v16 objects + version row 17, no party17
// contract) and a tampered 17 (party17 trigger disabled); every refused schema is unchanged afterwards.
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

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>

#include "sqlite3.h"

#include "CappedOpen.h"
#include "DeployLock.h"
#include "Party17Upgrade.h"
#include "Persistence.h"
#include <LevelDifferenceExpRules.h>
#include <GameplayV2Wire.h>
#include <PartyRewardFeedbackWire.h>
#include <array>
#ifdef MMO_PARTY_AWARD_PG
#include "PgCappedOpen.h"
#include "PgConn.h"
#include "PgExp16Upgrade.h"
#include "PgParty17Upgrade.h"
#include "PgWorldStore.h"
#ifdef _WIN32
#include <process.h>
#define MMO_GETPID _getpid
#else
#include <unistd.h>
#define MMO_GETPID getpid
#endif
#endif

using namespace mmo;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); std::fflush(stdout); } } while (0)

static std::string g_dbPath;
// Per-process identity (R-25): the deployment lock key is derived from the identity, so the e2e/retry/refuse/... ctest
// entries of this binary, which run in parallel against one PG database, must not share it.
#ifdef MMO_PARTY_AWARD_PG
static const std::string kId = "gs_party17_instance_" + std::to_string(MMO_GETPID());
#else
static const std::string kId = "gs_party17_instance";
#endif

struct DbRow { bool ok = false; int64_t level = 0, exp = -1, gold = -1, dataVersion = -1; };
#ifdef MMO_PARTY_AWARD_PG
// ---- PostgreSQL fixture: g_dbPath = "postgres:" + conninfo of the current private schema.
static std::string g_pgBase;                      // MMO_PG_CONNINFO (no password)
static std::unique_ptr<mmo::pg::Conn> g_pgAdmin;  // base connection (CREATE/DROP of OWN schemas only)
static std::vector<std::string> g_pgSchemas;
static int g_pgSeq = 0;
static std::string PgKv(const std::string& ci, const std::string& key)
{
    std::size_t p = 0;
    while (p < ci.size()) {
        while (p < ci.size() && ci[p] == ' ') ++p;
        std::size_t e = ci.find(' ', p);
        if (e == std::string::npos) e = ci.size();
        const std::string tok = ci.substr(p, e - p);
        if (tok.rfind(key + "=", 0) == 0) return tok.substr(key.size() + 1);
        p = e;
    }
    return "";
}
static std::string PgInfo(const std::string& url) { return url.rfind("postgres:", 0) == 0 ? url.substr(9) : url; }
static std::string PgSchemaOf(const std::string& url)
{
    const std::string ci = PgInfo(url);
    const auto at = ci.find("search_path=");
    if (at == std::string::npos) return "";
    const auto end = ci.find('\'', at);
    return ci.substr(at + 12, end == std::string::npos ? std::string::npos : end - at - 12);
}
// One read-only query on the schema of `url` (fresh connection: never shares state with the server's stores).
static std::string PgQ1(const std::string& url, const std::string& sql)
{
    std::string e;
    auto c = mmo::pg::Conn::Open(PgInfo(url), e);
    if (!c) return "<noconn>";
    auto r = c->Exec(sql);
    return (r.Ok() && r.Rows() == 1 && !r.IsNull(0, 0)) ? r.Text(0, 0) : "<none>";
}
static DbRow ReadRow(int64_t characterId)
{
    DbRow r;
    std::string e;
    auto c = mmo::pg::Conn::Open(PgInfo(g_dbPath), e);
    if (!c) return r;
    auto s = c->Exec("SELECT level, exp, gold, data_version FROM characters WHERE id=$1", {mmo::pg::Param::I(characterId)});
    if (s.Ok() && s.Rows() == 1) { r.ok = true; r.level = s.I(0, 0); r.exp = s.I(0, 1); r.gold = s.I(0, 2); r.dataVersion = s.I(0, 3); }
    return r;
}
static std::string Q1Db(const std::string& sql) { return PgQ1(g_dbPath, sql); }
// Content digest of an own schema (refuse mode "unchanged"): version, every table's row count, trigger states.
static std::string Bytes(const std::string& url)
{
    const std::string schema = PgSchemaOf(url);
    std::string e;
    auto c = mmo::pg::Conn::Open(PgInfo(url), e);
    if (!c) return "";
    std::string out = "v=" + PgQ1(url, "SELECT version FROM mmo_schema_version");
    auto t = c->Exec("SELECT relname::text FROM pg_class WHERE relkind = 'r' AND relnamespace = (SELECT oid FROM pg_namespace WHERE nspname = $1::text)"
                     " ORDER BY relname::text", {mmo::pg::Param::T(schema)});
    if (!t.Ok()) return "";
    for (int i = 0; i < t.Rows(); ++i) {
        auto n = c->Exec("SELECT count(*) FROM " + schema + "." + t.Text(i, 0));
        out += " " + t.Text(i, 0) + "=" + (n.Ok() && n.Rows() == 1 ? n.Text(0, 0) : std::string("?"));
    }
    auto g = c->Exec("SELECT string_agg(tgname::text || ':' || tgenabled::text, ',' ORDER BY tgname::text) FROM pg_trigger WHERE NOT tgisinternal AND"
                     " tgrelid IN (SELECT oid FROM pg_class WHERE relnamespace = (SELECT oid FROM pg_namespace WHERE nspname = $1::text))",
                     {mmo::pg::Param::T(schema)});
    out += " trg=" + std::string(g.Ok() && g.Rows() == 1 && !g.IsNull(0, 0) ? g.Text(0, 0) : "");
    return out;
}
static std::string LastEligibleN(int64_t killerId)
{
    return Q1Db("SELECT p.eligible_n FROM world_kill_party p JOIN world_kill_awards a ON a.world_id = p.world_id AND"
                " a.entity_id = p.entity_id AND a.generation = p.generation WHERE a.character_id = " + std::to_string(killerId));
}
#else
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
static std::string Bytes(const std::string& p)
{
    std::ifstream f(std::filesystem::u8path(p), std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}
static std::string LastEligibleN(int64_t) { return Q1Db("SELECT eligible_n FROM world_kill_party ORDER BY rowid DESC LIMIT 1"); }
#endif

// ---- world store wrapper (mode retry): the NEXT CommitKillParty16 commits for real, then answers Io (lost reply).
// WorldService retries the SAME request; the store answers Replayed. Records every RequestId it saw.
static std::atomic<bool> g_loseNextReply{false};
static std::mutex g_mu;
static std::vector<mmo::store::RequestId> g_partyCalls;
static std::vector<mmo::store::PartyKillStatus> g_partyStatus;
static std::atomic<int64_t> g_staleAfterFor{0};  // reply line whose after-values are stale -> Reload
static std::atomic<int64_t> g_badAfterFor{0};    // reply line whose after-values fail ToProgress -> Reload
class LostReplyStore final : public mmo::store::IWorldStore {
public:
    explicit LostReplyStore(std::unique_ptr<mmo::store::IWorldStore> in) : in_(std::move(in)) {}
    template <typename T> using R = mmo::store::WResult<T>;
    R<mmo::store::Lease> Acquire(const mmo::store::RegionKey& r, const mmo::store::NodeIdentity& w, uint32_t t) override { return in_->Acquire(r, w, t); }
    R<mmo::store::Lease> Renew(const mmo::store::Fence& f, uint32_t t) override { return in_->Renew(f, t); }
    R<mmo::persist::Unit> Release(const mmo::store::Fence& f) override { return in_->Release(f); }
    R<uint64_t> Append(const mmo::store::Fence& f, const mmo::store::RequestId& q, uint64_t s, std::vector<mmo::store::Event> e,
                       const std::vector<mmo::store::EntityState>& u) override { return in_->Append(f, q, s, std::move(e), u); }
    R<mmo::store::KillOutcome> CommitKill(const mmo::store::Fence& f, uint64_t s, const mmo::store::KillRequest& k) override { return in_->CommitKill(f, s, k); }
    R<mmo::store::KillPartyOutcome> CommitKillParty16(const mmo::store::Fence& f, uint64_t s, const mmo::store::KillPartyRequest& k) override
    {
        auto r = in_->CommitKillParty16(f, s, k);
        std::lock_guard<std::mutex> l(g_mu);
        g_partyCalls.push_back(k.base.request);
        g_partyStatus.push_back(std::holds_alternative<mmo::store::KillPartyOutcome>(r) ? std::get<mmo::store::KillPartyOutcome>(r).status
                                                                                    : mmo::store::PartyKillStatus::Unsupported);
        if (g_loseNextReply.exchange(false)) return mmo::store::WErr::Io;
        // Sender gating (feedback mode): corrupt ONE recipient's committed after-values in the reply only (the DB row
        // stays committed), so that recipient's KillApply decision is Reload while the outcome is still fresh Committed.
        if (auto* o = std::get_if<mmo::store::KillPartyOutcome>(&r); o && o->status == mmo::store::PartyKillStatus::Committed)
            for (auto& l : o->lines) {
                if (l.characterId != 0 && l.characterId == g_staleAfterFor.load()) l.after.dataVersionAfter += 7;  // AfterVersion
                if (l.characterId != 0 && l.characterId == g_badAfterFor.load()) l.after.levelAfter = 0;  // ToProgress fails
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
        o.bootId = 0x5679;
        o.expProfile = mmo::store::ExperienceProfile::Exp16;
        o.requiredClientBuild = 2;
        o.dbInstanceId = kId;
        o.partyAwards = true;
        return o;
    }
    static bool Init(const GameServer::Options& o) { return gs().Initialize(o); }
    static int FailureCode() { return gs().startupFailureCode; }
    static bool StoresOpen() { return gs().persistence != nullptr || gs().worldSvc != nullptr; }
    static bool PartyOn() { return gs().partyAwards; }
    static GameServer::PartyAwardStats Stats() { return gs().partyAwardStats; }
    static GameServer::Exp16Stats E16() { return gs().exp16Stats; }
    static GameServer::RewardFeedbackStats Fb() { return gs().rewardFeedbackStats; }
    // TEST-ONLY sender seams (feedback mode): the per-session sequence state and a direct 1054 emit (retry path).
    static bool FbHas(uint32_t sid) { return gs().rewardFeedback.count(sid) != 0; }
    static uint64_t FbNextSeq(uint32_t sid) { return gs().rewardFeedback.at(sid).nextSeq; }
    static bool FbExhausted(uint32_t sid) { return gs().rewardFeedback.at(sid).sequenceExhausted; }
    static void FbPresetNextSeq(uint32_t sid, uint64_t seq) { gs().rewardFeedback.at(sid).nextSeq = seq; }
    static void EmitHint(uint32_t sid, int64_t id, const mmo::store::RequestId& q, const mmo::store::PartyAwardApplied& line)
    { gs().EmitPartyRewardHint(sid, id, q, line); }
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
    static bool PumpUntilDecided(uint64_t before, uint64_t n)
    {
        for (int i = 0; i < 400; i++) {
            const auto s = gs().partyAwardStats;
            if (s.applied + s.reloaded + s.nothing >= before + n) return true;
            if (gs().worldSvc) gs().worldSvc->Flush();
            Pump();
            gs().persistence->Flush();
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
    static bool Held(int64_t id) { return gs().saves->IsHeld(id) || gs().reloads.count(id) != 0; }
    static bool SavesPending(int64_t id) { return gs().saves->HasPending(id); }
    static void RespawnDue(MonsterEntity& m) { gs().OnRespawnDue(m); }
    static bool KillPending(uint32_t wire) { return gs().MonsterDeathPending(wire); }
    // Map-local party (PartyCore) of the given characters, leader first.
    static bool MakeParty(const std::vector<int64_t>& ids)
    {
        auto& pc = gs().parties;
        if (pc.Create(ids[0]).result != mmo::core::party::Result::Ok) return false;
        for (size_t i = 1; i < ids.size(); ++i) {
            const auto inv = pc.Invite(ids[0], ids[i], 1000);
            if (inv.result != mmo::core::party::Result::Ok) return false;
            if (pc.Accept(ids[i], inv.inviteId, 1000).result != mmo::core::party::Result::Ok) return false;
        }
        return pc.Members(pc.PartyOf(ids[0])).size() == ids.size();
    }
    static void Disband(int64_t id) { gs().parties.Leave(id); }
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
static std::vector<NetEvent> Frames(const std::vector<NetEvent>& ev, uint32_t sid, PacketType t)
{
    std::vector<NetEvent> out;
    for (const auto& e : ev) if (e.kind == NetEvent::Kind::Packet && e.session == sid && e.type == t) out.push_back(e);
    return out;
}

struct Member { uint32_t sid = 0; int64_t id = 0; uint16_t level = 1; uint32_t gold0 = 0; bool isFar = false; uint64_t exp0 = 0; };
static int g_caseN = 0;

// One party kill. members[0] is the killer. Expected awards come from the approved rule (ComposeApproved per
// eligible member, equal gold split with the remainder to the lowest CharIds), computed independently here.
static bool PartyKillCase(const char* name, std::vector<Member> members, uint16_t monsterLevel, uint64_t baseExp, uint32_t baseGold)
{
    const int fail0 = g_fail;
    std::vector<int64_t> ids;
    for (auto& m : members) {
        char user[32], cname[32];
        std::snprintf(user, sizeof(user), "pau%d", ++g_caseN);
        std::snprintf(cname, sizeof(cname), "Pac%d", g_caseN);
        m.sid = Join(user, cname);
        PlayerEntity* p = Player(m.sid);
        CHECK(p && p->characterCreated);
        if (!p) return false;
        m.id = p->characterDbId;
        p->level = m.level; p->exp = m.exp0; p->gold = m.gold0; p->RecalculateStats();
        P::Save(m.sid);
        SettleUntilIdle(m.id);
        ids.push_back(m.id);
    }
    if (members.size() > 1) CHECK(P::MakeParty(ids));
    MonsterEntity* t = AliveMonster();
    CHECK(t != nullptr);
    if (!t) return false;
    t->expReward = baseExp; t->goldReward = baseGold; t->level = monsterLevel;
    for (auto& m : members) P::Place(m.sid, m.isFar ? t->x + 30.0f : t->x, t->y);
    P::FlushWorld();
    std::map<int64_t, DbRow> before;
    for (auto& m : members) before[m.id] = ReadRow(m.id);
    // expected
    std::vector<const Member*> elig;
    for (auto& m : members) if (!m.isFar) elig.push_back(&m);
    std::sort(elig.begin(), elig.end(), [](const Member* a, const Member* b) { return a->id < b->id; });
    std::map<int64_t, int64_t> wantExp, wantGold;
    for (size_t i = 0; i < elig.size(); ++i) {
        const auto a = LevelDifferenceExpRules::ComposeApproved((int64_t)baseExp, elig.size(), monsterLevel, elig[i]->level);
        CHECK((bool)a);
        wantExp[elig[i]->id] = a.experience;
        wantGold[elig[i]->id] = baseGold / elig.size() + (i < baseGold % elig.size() ? 1 : 0);
    }
    const auto st0 = P::Stats();
    const auto e0 = P::E16();
    const size_t mk = g_net.Mark();
    PlayerEntity* killer = Player(members[0].sid);
    for (int i = 0; i < 200 && t->isAlive; ++i) { killer->lastAttackTime = 0; killer->hp = killer->currentStats.maxHp; t->hp = 1; Attack(members[0].sid, t->id); }
    CHECK(!t->isAlive);
    const size_t participants = elig.size() + (members[0].isFar ? 1 : 0);
    CHECK(P::PumpUntilDecided(st0.applied + st0.reloaded + st0.nothing, participants));
    const auto st1 = P::Stats();
    CHECK(st1.kills == st0.kills + 1 && st1.committed == st0.committed + 1 && st1.historical == st0.historical);
    CHECK(st1.applied == st0.applied + participants && st1.reloaded == st0.reloaded);
    CHECK(st1.deathBroadcasts == st0.deathBroadcasts + 1);
    // the single-killer Exp16 path never ran
    const auto e1 = P::E16();
    CHECK(e1.applied == e0.applied && e1.reloaded == e0.reloaded && e1.nothing == e0.nothing);
    for (auto& m : members) SettleUntilIdle(m.id);
    const auto ev = g_net.Since(mk);
    for (auto& m : members) {
        PlayerEntity* p = Player(m.sid);
        const DbRow r = ReadRow(m.id);
        const int64_t we = wantExp.count(m.id) ? wantExp[m.id] : 0;
        const int64_t wg = wantGold.count(m.id) ? wantGold[m.id] : 0;
        CHECK(r.ok && r.exp == (int64_t)m.exp0 + we && r.gold == (int64_t)m.gold0 + wg && r.level == m.level);
        CHECK(p && (int64_t)p->exp == r.exp && (int64_t)p->gold == r.gold && (int64_t)p->level == r.level && p->dataVersion == r.dataVersion);
        const auto x64 = Frames(ev, m.sid, PacketType::S2C_ExpUpdate64);
        const auto d64 = Frames(ev, m.sid, PacketType::S2C_MonsterDie64);
        CHECK(Frames(ev, m.sid, PacketType::S2C_MonsterDie).empty() && Frames(ev, m.sid, PacketType::S2C_ExpUpdate).empty());
        if (!m.isFar) {
            CHECK(x64.size() == 1);
            if (x64.size() == 1) {
                GameplayV2Wire::ExpUpdate x;
                CHECK(GameplayV2Wire::DecodeExp(2, x64[0].payload.data(), x64[0].payload.size(), x));
                CHECK((int64_t)x.current == r.exp && x.level == m.level);
            }
            CHECK(d64.size() == 1);  // ONE monster death per kill, never one per recipient
            if (d64.size() == 1 && m.sid == members[0].sid) {
                GameplayV2Wire::MonsterDeath d;
                CHECK(GameplayV2Wire::DecodeDeath(2, d64[0].payload.data(), d64[0].payload.size(), d));
                CHECK(d.monsterId == t->id && d.killerId == m.sid && (int64_t)d.exp == we && (int64_t)d.gold == wg);
            }
            CHECK(r.dataVersion == before[m.id].dataVersion + 1);
        } else {
            CHECK(x64.empty() && d64.size() <= 1);
            CHECK(r.dataVersion == before[m.id].dataVersion + (m.sid == members[0].sid ? 1 : 0));
        }
        CHECK(Q1Db("SELECT count(*) FROM world_kill_awards WHERE character_id=" + std::to_string(m.id)) ==
              ((!m.isFar || m.sid == members[0].sid) ? "1" : "0"));
    }
    CHECK(LastEligibleN(members[0].id) == std::to_string(elig.size()));
    std::string detail;
    for (auto& m : members) {
        const DbRow r = ReadRow(m.id);
        detail += " id" + std::to_string(m.id) + (m.isFar ? "(far)" : "") + " L" + std::to_string(r.level) + " exp=" + std::to_string(r.exp) +
                  " gold=" + std::to_string(r.gold);
    }
    const bool ok = g_fail == fail0;
    std::printf("[PARTY17] %-28s N=%zu base exp %llu gold %u mL%u:%s => %s\n", name, elig.size(), (unsigned long long)baseExp, baseGold,
        (unsigned)monsterLevel, detail.c_str(), ok ? "PASS" : "FAIL");
    if (members.size() > 1) for (auto& m : members) P::Disband(m.id);
    for (auto& m : members) { P::net().InjectDisconnect(m.sid); P::Settle(); SettleUntilIdle(m.id); }
    return ok;
}

// Lost reply: the party kill commits, its reply is lost (Io), WorldService retries the SAME RequestId and the store
// answers Replayed. The server must reload EVERY participant (never apply the historical receipts), broadcast one 1051,
// and end with memory == DB with each award credited exactly once.
static bool LostReplyCase()
{
    const int fail0 = g_fail;
    std::vector<Member> members = { {0, 0, 10, 0}, {0, 0, 10, 0}, {0, 0, 10, 0} };
    std::vector<int64_t> ids;
    for (auto& m : members) {
        char user[32], cname[32];
        std::snprintf(user, sizeof(user), "pal%d", ++g_caseN);
        std::snprintf(cname, sizeof(cname), "Pal%d", g_caseN);
        m.sid = Join(user, cname);
        PlayerEntity* p = Player(m.sid);
        CHECK(p && p->characterCreated);
        if (!p) return false;
        m.id = p->characterDbId;
        p->level = m.level; p->exp = 0; p->gold = 0; p->RecalculateStats();
        P::Save(m.sid);
        SettleUntilIdle(m.id);
        ids.push_back(m.id);
    }
    CHECK(P::MakeParty(ids));
    MonsterEntity* t = AliveMonster();
    CHECK(t != nullptr);
    if (!t) return false;
    t->expReward = 100; t->goldReward = 10; t->level = 10;
    for (auto& m : members) P::Place(m.sid, t->x, t->y);
    P::FlushWorld();
    std::map<int64_t, DbRow> before;
    for (auto& m : members) before[m.id] = ReadRow(m.id);
    { std::lock_guard<std::mutex> l(g_mu); g_partyCalls.clear(); g_partyStatus.clear(); }
    g_loseNextReply = true;
    const auto st0 = P::Stats();
    const size_t mk = g_net.Mark();
    PlayerEntity* killer = Player(members[0].sid);
    for (int i = 0; i < 200 && t->isAlive; ++i) { killer->lastAttackTime = 0; killer->hp = killer->currentStats.maxHp; t->hp = 1; Attack(members[0].sid, t->id); }
    for (int i = 0; i < 400 && P::Stats().historical == st0.historical; ++i) P::SettleWorld(1);
    for (auto& m : members) SettleUntilIdle(m.id);
    const auto st1 = P::Stats();
    CHECK(st1.kills == st0.kills + 1 && st1.historical == st0.historical + 1 && st1.committed == st0.committed);
    CHECK(st1.applied == st0.applied && st1.reloaded == st0.reloaded + 3 && st1.deathBroadcasts == st0.deathBroadcasts + 1);
    {
        std::lock_guard<std::mutex> l(g_mu);
        CHECK(g_partyCalls.size() == 2 && g_partyStatus.size() == 2);
        if (g_partyCalls.size() == 2) {
            CHECK(g_partyCalls[0].hi == g_partyCalls[1].hi && g_partyCalls[0].lo == g_partyCalls[1].lo);  // same RequestId
            CHECK(g_partyStatus[0] == mmo::store::PartyKillStatus::Committed && g_partyStatus[1] == mmo::store::PartyKillStatus::Replayed);
        }
    }
    const auto ev = g_net.Since(mk);
    for (auto& m : members) {
        PlayerEntity* p = Player(m.sid);
        const DbRow r = ReadRow(m.id);
        CHECK(r.ok && r.exp == 90 && r.dataVersion == before[m.id].dataVersion + 1);  // credited exactly once
        CHECK(p && (int64_t)p->exp == r.exp && (int64_t)p->gold == r.gold && p->dataVersion == r.dataVersion);  // via reload
        CHECK(Frames(ev, m.sid, PacketType::S2C_MonsterDie64).size() == 1);
        CHECK(Q1Db("SELECT count(*) FROM world_kill_awards WHERE character_id=" + std::to_string(m.id)) == "1");
    }
    CHECK(ReadRow(ids[0]).gold + ReadRow(ids[1]).gold + ReadRow(ids[2]).gold == 10);
    const bool ok = g_fail == fail0;
    std::printf("[PARTY17] lost reply -> same RequestId retry -> Replayed -> reload all 3 => %s\n", ok ? "PASS" : "FAIL");
    for (auto& m : members) P::Disband(m.id);
    for (auto& m : members) { P::net().InjectDisconnect(m.sid); P::Settle(); SettleUntilIdle(m.id); }
    return ok;
}

#ifdef MMO_PARTY_AWARD_PG
// Own schema mmo_test_gsp17_<pid>_<n>_<tag>: v15 + identity row kId, explicit upgrade 15 -> 16, then (v17) the explicit
// party17 upgrade 16 -> 17. Returns the server --db url.
static std::unique_ptr<mmo::persist::DeploymentSession> PgSession(const std::string& schema)
{
    mmo::persist::PgTarget t;
    std::string e;
    const std::string spec = "host=" + PgKv(g_pgBase, "host") + " port=" + PgKv(g_pgBase, "port") + " dbname=" + PgKv(g_pgBase, "dbname") +
                             " schema=" + schema + " identity=" + kId + (PgKv(g_pgBase, "user").empty() ? "" : " user=" + PgKv(g_pgBase, "user"));
    if (!mmo::persist::ParsePgTarget(spec, t, e)) { std::printf("  target: %s\n", e.c_str()); return nullptr; }
    mmo::deploy::LockStatus ls;
    auto s = mmo::persist::DeploymentSession::Acquire(t, mmo::deploy::LockMode::Exclusive, ls, e);
    if (!s) std::printf("  session: %s\n", e.c_str());
    return s;
}
static std::string MakeDb(const std::string&, const char* tag, bool v17)
{
    const std::string schema = "mmo_test_gsp17_" + std::to_string(MMO_GETPID()) + "_" + std::to_string(++g_pgSeq) + "_" + tag;
    g_pgSchemas.push_back(schema);
    const std::string info = g_pgBase + " options='-csearch_path=" + schema + "'";
    CHECK(g_pgAdmin->Run("CREATE SCHEMA " + schema));
    std::string e;
    {
        auto c = mmo::pg::Conn::Open(info, e);
        CHECK(c && mmo::store::ApplyPgSchemaUpTo(*c, 15, e));
    }
    CHECK(g_pgAdmin->Run("CREATE TABLE " + schema + ".mmo_db_identity (k INTEGER PRIMARY KEY CHECK (k = 1), db_instance_id TEXT NOT NULL,"
                         " created_by TEXT NOT NULL)"));
    CHECK(g_pgAdmin->Exec("INSERT INTO " + schema + ".mmo_db_identity VALUES (1, $1, 'gameserver_party_award_pg_tests')",
                          {mmo::pg::Param::T(kId)}).Ok());
    {
        auto s = PgSession(schema);
        mmo::store::PgExp16Report rep;
        const bool ok = s && mmo::store::UpgradePgSchemaExplicit(*s, 16, true, rep, e);
        CHECK(ok);
        if (!ok) std::printf("upgrade16: %s\n", e.c_str());
    }
    if (v17) {
        auto s = PgSession(schema);
        mmo::store::PgParty17Report rep;
        const bool ok = s && mmo::store::UpgradePgParty17Explicit(*s, true, rep, e);
        CHECK(ok);
        if (!ok) std::printf("upgrade17: %s\n", e.c_str());
    }
    return "postgres:" + info;
}
#else
static std::string MakeDb(const std::string& dir, const char* tag, bool v17)
{
    const std::string db = dir + "/gameserver_party17_" + tag + "_" + std::to_string((long long)mmo::platform::NowMs()) + ".db";
    {
        mmo::deploy::LockStatus st;
        std::string e;
        auto x = mmo::deploy::FileDeployLock::Acquire(db, mmo::deploy::LockMode::Exclusive, st, e);
        std::unique_ptr<mmo::persist::Database> h;
        const auto s = x ? mmo::persist::offline::InitFresh(db, *x, 16, mmo::persist::DbIdentity::Exact(kId), "gameserver_party_award_tests", h)
                         : mmo::persist::offline::OfflineStatus::Io;
        CHECK(s == mmo::persist::offline::OfflineStatus::Ok);
    }
    if (v17) {
        const auto r = mmo::persist::party17upgrade::RunSqliteParty17Upgrade(db, db + ".v16.bak", "gameserver_party_award_tests");
        CHECK(r.code == mmo::persist::party17upgrade::kOk);
        if (r.code != mmo::persist::party17upgrade::kOk) std::printf("upgrade: %d %s\n", r.code, r.detail.c_str());
    }
    return db;
}
#endif

static int RunE2e(const std::string& dir)
{
    g_dbPath = MakeDb(dir, "e2e", true);
    g_helloBuild = 2;
    if (!P::Init(P::Base(g_dbPath))) { std::printf("FAIL: Initialize (Exp16, v17, --party-awards) failed\n"); return 1; }
    CHECK(P::PartyOn());
    int failed = 0, total = 0;
    auto run = [&](bool ok) { ++total; if (!ok) ++failed; };
    // DESIGN-v2 worked example: base 21, N=2 (95%), d=+1 (105%) -> floor(20.94) = 20 each; gold 5 -> 3/2 by CharId.
    run(PartyKillCase("2 members, 21x95%x105%", { {0, 0, 10, 7}, {0, 0, 10, 0} }, 11, 21, 5));
    // 3 members, own levels differ: N=3 (90%); gold 10 -> 4/3/3.
    run(PartyKillCase("3 members, own levels", { {0, 0, 10, 0}, {0, 0, 12, 100}, {0, 0, 4, 0} }, 10, 100, 10));
    // 3 members, one 30 tiles away: N=2, the far member gets nothing (row untouched).
    { Member farM{}; farM.level = 10; farM.isFar = true;
      run(PartyKillCase("3 members, one far", { {0, 0, 10, 0}, {0, 0, 10, 0}, farM }, 10, 100, 11)); }
    // Solo (partyless): N=1, the legacy single award through the party path.
    run(PartyKillCase("solo", { {0, 0, 10, 0} }, 10, 50, 7));
    // Curve 16 vs the Legacy curve: L10 exp 3800 + 90 = 3890 stays L10 under curve 16 (10*L^3 = 10000) while the
    // Legacy GainExp loop would level up at 3844: memory must be the committed absolute value, never GainExp.
    { Member a{}; a.level = 10; a.exp0 = 3800; Member b{}; b.level = 10; b.exp0 = 3800; Member c{}; c.level = 10; c.exp0 = 3800;
      run(PartyKillCase("3 members, legacy threshold", { a, b, c }, 10, 100, 0)); }
    std::printf("[PARTY17] e2e: %d/%d cases passed\n", total - failed, total);
    P::Shutdown();
    return g_fail == 0 ? 0 : 1;
}

#ifdef MMO_PARTY_AWARD_PG
static int RunRefuse(const std::string& dir)
{
    g_helloBuild = 2;
    const std::string v17 = MakeDb(dir, "r17", true);
    const std::string v16 = MakeDb(dir, "r16", false);
    // Forged 17: genuine v16 objects with the version row moved to 17 (no party17 marker/tables).
    const std::string forged = MakeDb(dir, "rfg", false);
    CHECK(g_pgAdmin->Run("UPDATE " + PgSchemaOf(forged) + ".mmo_schema_version SET version = 17"));
    // Tampered 17: a genuine v17 schema whose party17 immutability trigger is disabled.
    const std::string tampered = MakeDb(dir, "rtp", true);
    CHECK(g_pgAdmin->Run("ALTER TABLE " + PgSchemaOf(tampered) + ".world_kill_awards DISABLE TRIGGER trg_world_kill_awards_immutable"));
    const std::string b17 = Bytes(v17), b16 = Bytes(v16), bf = Bytes(forged), bt = Bytes(tampered);
    CHECK(PgQ1(v17, "SELECT version FROM mmo_schema_version") == "17" && PgQ1(v16, "SELECT version FROM mmo_schema_version") == "16");
    // initCalls is cumulative: the control start below is the only listener start allowed.
    auto refusedNoStore = [](const GameServer::Options& o) { return !P::Init(o) && !P::StoresOpen() && P::net().initCalls == 1; };
    // Control: the genuine v17 schema opens (then shut down) so every refusal below is attributable.
    { auto o = P::Base(v17);
      const bool up = P::Init(o);
      CHECK(up && P::PartyOn());
      std::printf("[PARTY17-PG] control: genuine v17 opens => %s\n", up ? "PASS" : "FAIL");
      if (up) P::Shutdown(); }
    const std::string c17 = Bytes(v17);  // the control open may only add runtime rows (leases/registrations), never schema
    CHECK(PgQ1(v17, "SELECT version FROM mmo_schema_version") == "17");
    const int before = g_fail;
    // Legacy profile + --party-awards on a PG url: refused before any store or listener.
    { auto o = P::Base(v17); o.expProfile = mmo::store::ExperienceProfile::Legacy; o.requiredClientBuild = ClientReleaseRules::kClientBuildId; o.dbInstanceId.clear();
      CHECK(refusedNoStore(o) && P::FailureCode() == 2 && !P::PartyOn()); }
    std::printf("[PARTY17-PG] refuse legacy+flag => %s\n", g_fail == before ? "PASS" : "FAIL");
    int f0 = g_fail;
    { auto o = P::Base(v16); CHECK(refusedNoStore(o)); }  // v16 schema: OpenCappedPg(V17) BelowRequired
    std::printf("[PARTY17-PG] refuse v16 schema + flag => %s\n", g_fail == f0 ? "PASS" : "FAIL");
    f0 = g_fail;
    { auto o = P::Base(v17); o.partyAwards = false; CHECK(refusedNoStore(o)); }  // flag off: exact-16 open refuses 17
    std::printf("[PARTY17-PG] refuse flag off on v17 => %s\n", g_fail == f0 ? "PASS" : "FAIL");
    f0 = g_fail;
    { auto o = P::Base(v17); o.dbInstanceId = "gs_party17_other"; CHECK(refusedNoStore(o)); }  // identity mismatch
    std::printf("[PARTY17-PG] refuse wrong identity on v17 => %s\n", g_fail == f0 ? "PASS" : "FAIL");
    f0 = g_fail;
    { auto o = P::Base(forged); CHECK(refusedNoStore(o)); }  // version 17 without the party17 contract
    std::printf("[PARTY17-PG] refuse forged 17 (v16 objects, version row 17) => %s\n", g_fail == f0 ? "PASS" : "FAIL");
    f0 = g_fail;
    { auto o = P::Base(tampered); CHECK(refusedNoStore(o)); }  // party17 trigger disabled
    std::printf("[PARTY17-PG] refuse tampered 17 (party17 trigger disabled) => %s\n", g_fail == f0 ? "PASS" : "FAIL");
    CHECK(!c17.empty() && Bytes(v17) == c17);
    CHECK(!b16.empty() && Bytes(v16) == b16);
    CHECK(!bf.empty() && Bytes(forged) == bf);
    CHECK(!bt.empty() && Bytes(tampered) == bt);
    std::printf("[PARTY17-PG] refused schemas unchanged: v17 %s | v16 %s\n", c17.c_str(), b16.c_str());
    (void)b17;
    return g_fail == 0 ? 0 : 1;
}
#else
static int RunRefuse(const std::string& dir)
{
    g_helloBuild = 2;
    const std::string v17 = MakeDb(dir, "r17", true);
    const std::string v16 = MakeDb(dir, "r16", false);
    const std::string b17 = Bytes(v17), b16 = Bytes(v16);
    // Legacy profile + --party-awards: refused before any store or listener.
    { auto o = P::Base(v17); o.expProfile = mmo::store::ExperienceProfile::Legacy; o.requiredClientBuild = ClientReleaseRules::kClientBuildId; o.dbInstanceId.clear();
      CHECK(!P::Init(o) && P::FailureCode() == 2 && !P::StoresOpen() && P::net().initCalls == 0 && !P::PartyOn()); }
    // PostgreSQL url without an explicit schema (party-PG lane: PG is now wired): the V17 PG open refuses it
    // before any connection (ParsePgRuntimeTarget needs one search_path); no store, no listener.
    { auto o = P::Base("postgres:host=127.0.0.1 port=1 dbname=none");
      CHECK(!P::Init(o) && !P::StoresOpen() && P::net().initCalls == 0); }
    // A schema-16 file: the V17 open refuses (BelowRequired); nothing written.
    { auto o = P::Base(v16);
      CHECK(!P::Init(o) && !P::StoresOpen() && P::net().initCalls == 0); }
    // Flag OFF on a schema-17 file: the unchanged V16 open refuses it.
    { auto o = P::Base(v17); o.partyAwards = false;
      CHECK(!P::Init(o) && !P::StoresOpen() && P::net().initCalls == 0 && !P::PartyOn()); }
    CHECK(!b17.empty() && Bytes(v17) == b17);
    CHECK(!b16.empty() && Bytes(v16) == b16);
    return g_fail == 0 ? 0 : 1;
}
#endif

static int RunRetry(const std::string& dir)
{
    g_dbPath = MakeDb(dir, "retry", true);
    g_helloBuild = 2;
    auto o = P::Base(g_dbPath);
    o.testWrapWorldStore = [](std::unique_ptr<mmo::store::IWorldStore> in) -> std::unique_ptr<mmo::store::IWorldStore> {
        return std::make_unique<LostReplyStore>(std::move(in));
    };
    if (!P::Init(o)) { std::printf("FAIL: Initialize (retry) failed\n"); return 1; }
    LostReplyCase();
    P::Shutdown();
    return g_fail == 0 ? 0 : 1;
}

// ---- party reward feedback (mode feedback) ----
static void RequestFeedback(uint32_t sid)
{
    const std::array<uint8_t, 2> v1{ 1, 0 };  // C2S 52 {version:u16 LE = 1}
    P::net().Inject(sid, PacketType::C2S_PartyRewardCapabilities, v1);
    P::Settle();
}
static std::vector<std::vector<uint8_t>> Bodies(const std::vector<NetEvent>& ev, uint32_t sid, PacketType t)
{
    std::vector<std::vector<uint8_t>> out;
    for (const auto& e : Frames(ev, sid, t)) out.emplace_back(e.payload.begin(), e.payload.end());
    return out;
}
static const PartyRewardFeedbackWire::Context kFbCtx{ 2, 17, 1, true, true, true };
static const std::vector<uint8_t> kReady{ 1, 0, 17, 0 }, kUnavailable{ 0, 0, 0, 0 };

static std::vector<Member> JoinMembers(size_t n, uint16_t level)
{
    std::vector<Member> members(n);
    for (auto& m : members) {
        char user[32], cname[32];
        std::snprintf(user, sizeof(user), "pfb%d", ++g_caseN);
        std::snprintf(cname, sizeof(cname), "Pfb%d", g_caseN);
        m.sid = Join(user, cname);
        m.level = level;
        PlayerEntity* p = Player(m.sid);
        CHECK(p && p->characterCreated);
        if (!p) continue;
        m.id = p->characterDbId;
        p->level = level; p->exp = 0; p->gold = 0; p->RecalculateStats();
        P::Save(m.sid);
        SettleUntilIdle(m.id);
    }
    return members;
}
// Kills one monster with members[0] (all members placed at the monster); returns the events since the attack.
static std::vector<NetEvent> FeedbackKill(const std::vector<Member>& members, uint64_t exp, uint32_t gold, bool loseReply,
    std::map<int64_t, DbRow>& before)
{
    MonsterEntity* t = AliveMonster();
    CHECK(t != nullptr);
    if (!t) return {};
    t->expReward = exp; t->goldReward = gold; t->level = members[0].level;
    for (auto& m : members) P::Place(m.sid, t->x, t->y);
    P::FlushWorld();
    for (auto& m : members) before[m.id] = ReadRow(m.id);
    { std::lock_guard<std::mutex> l(g_mu); g_partyCalls.clear(); g_partyStatus.clear(); }
    g_loseNextReply = loseReply;
    const auto st0 = P::Stats();
    const size_t mk = g_net.Mark();
    PlayerEntity* killer = Player(members[0].sid);
    for (int i = 0; i < 200 && t->isAlive; ++i) { killer->lastAttackTime = 0; killer->hp = killer->currentStats.maxHp; t->hp = 1; Attack(members[0].sid, t->id); }
    CHECK(!t->isAlive);
    for (int i = 0; i < 400 && P::Stats().committed == st0.committed && P::Stats().historical == st0.historical; ++i) P::SettleWorld(1);
    for (auto& m : members) SettleUntilIdle(m.id);
    const auto st1 = P::Stats();
    CHECK(st1.kills == st0.kills + 1);
    CHECK(loseReply ? (st1.historical == st0.historical + 1 && st1.committed == st0.committed)
                    : (st1.committed == st0.committed + 1 && st1.historical == st0.historical));
    return g_net.Since(mk);
}

static int RunFeedback(const std::string& dir)
{
    g_helloBuild = 2;
    // ---- 1. feature ON + party awards on v17 (lost-reply wrapper for the Replayed case) ----
    g_dbPath = MakeDb(dir, "fb17", true);
    {
        auto o = P::Base(g_dbPath);
        o.partyRewardFeedback = true;
        o.testWrapWorldStore = [](std::unique_ptr<mmo::store::IWorldStore> in) -> std::unique_ptr<mmo::store::IWorldStore> {
            return std::make_unique<LostReplyStore>(std::move(in));
        };
        if (!P::Init(o)) { std::printf("FAIL: Initialize (feedback on, v17, --party-awards) failed\n"); return 1; }
    }
    int f0 = g_fail;
    auto members = JoinMembers(3, 10);  // [0] killer capable, [1] capable, [2] never asks (incapable)
    std::vector<int64_t> ids;
    for (auto& m : members) ids.push_back(m.id);
    CHECK(P::MakeParty(ids));
    {
        const size_t mk = g_net.Mark();
        RequestFeedback(members[0].sid);
        RequestFeedback(members[1].sid);
        const auto ev = g_net.Since(mk);
        CHECK(Bodies(ev, members[0].sid, PacketType::S2C_PartyRewardReady) == std::vector<std::vector<uint8_t>>{ kReady });
        CHECK(Bodies(ev, members[1].sid, PacketType::S2C_PartyRewardReady) == std::vector<std::vector<uint8_t>>{ kReady });
        CHECK(Frames(ev, members[2].sid, PacketType::S2C_PartyRewardReady).empty());
    }
    std::printf("[PARTY-FB] Ready (1,17) to the two requesters, nothing to the third => %s\n", g_fail == f0 ? "PASS" : "FAIL");
    // Committed kills: seq 1 then 2 on each capable session; the second kill has gold 0 (zero amounts allowed).
    struct KillSpec { uint64_t exp; uint32_t gold; };
    const KillSpec kills[] = { { 100, 10 }, { 100, 0 } };
    for (uint64_t k = 0; k < 2; ++k) {
        f0 = g_fail;
        std::map<int64_t, DbRow> before;
        const auto ev = FeedbackKill(members, kills[k].exp, kills[k].gold, false, before);
        mmo::store::RequestId req{};
        { std::lock_guard<std::mutex> l(g_mu); CHECK(g_partyCalls.size() == 1); if (!g_partyCalls.empty()) req = g_partyCalls[0]; }
        for (size_t i = 0; i < members.size(); ++i) {
            const auto& m = members[i];
            const DbRow r = ReadRow(m.id);
            CHECK(Frames(ev, m.sid, PacketType::S2C_MonsterDie64).size() == 1);  // 1051 never duplicated
            CHECK(Frames(ev, m.sid, PacketType::S2C_ExpUpdate64).size() == 1);
            const auto hints = Bodies(ev, m.sid, PacketType::S2C_PartyRewardHint);
            if (i == 2) { CHECK(hints.empty()); continue; }  // incapable member: none
            CHECK(hints.size() == 1);
            if (hints.size() != 1) continue;
            PartyRewardFeedbackWire::Receipt rc;
            CHECK(PartyRewardFeedbackWire::Decode(kFbCtx, hints[0].data(), hints[0].size(), rc));
            CHECK(rc.requestHi == req.hi && rc.requestLo == req.lo);
            CHECK(rc.sequence == k + 1);
            CHECK((int64_t)rc.experience == r.exp - before[m.id].exp && (int64_t)rc.gold == r.gold - before[m.id].gold);
            CHECK(rc.flags == 0);
            if (k == 0) CHECK(rc.experience == 90 && (rc.gold == 3 || rc.gold == 4));  // ComposeApproved(100, N=3, L10 vs L10) = 90; gold 10 -> 4/3/3
            else CHECK(rc.gold == 0 && rc.experience > 0);
            std::printf("[PARTY-FB]   kill %llu member %zu: hint seq %llu exp %llu gold %u\n", (unsigned long long)k + 1, i,
                (unsigned long long)rc.sequence, (unsigned long long)rc.experience, rc.gold);
        }
        std::printf("[PARTY-FB] committed kill %llu: one 1054 per capable member, none to the incapable, one 1051 each => %s\n",
            (unsigned long long)k + 1, g_fail == f0 ? "PASS" : "FAIL");
    }
    // Replayed: the first reply is lost (Io), the same RequestId retried -> Replayed -> NO 1054 for anyone.
    f0 = g_fail;
    {
        const auto fb0 = P::Fb();
        std::map<int64_t, DbRow> before;
        const auto ev = FeedbackKill(members, 100, 10, true, before);
        {
            std::lock_guard<std::mutex> l(g_mu);
            CHECK(g_partyStatus.size() == 2 && g_partyStatus.back() == mmo::store::PartyKillStatus::Replayed);
        }
        for (const auto& m : members) {
            CHECK(Frames(ev, m.sid, PacketType::S2C_PartyRewardHint).empty());
            CHECK(Frames(ev, m.sid, PacketType::S2C_MonsterDie64).size() == 1);
        }
        CHECK(P::Fb().hints == fb0.hints && P::Fb().resent == fb0.resent);
    }
    std::printf("[PARTY-FB] replayed kill: no 1054 to anyone => %s\n", g_fail == f0 ? "PASS" : "FAIL");
    // After the replay the next fresh commit continues the sequence (3): no reuse, no gap reset.
    f0 = g_fail;
    {
        std::map<int64_t, DbRow> before;
        const auto ev = FeedbackKill(members, 100, 10, false, before);
        for (size_t i = 0; i < 2; ++i) {
            const auto hints = Bodies(ev, members[i].sid, PacketType::S2C_PartyRewardHint);
            CHECK(hints.size() == 1);
            PartyRewardFeedbackWire::Receipt rc;
            if (hints.size() == 1) { CHECK(PartyRewardFeedbackWire::Decode(kFbCtx, hints[0].data(), hints[0].size(), rc)); CHECK(rc.sequence == 3); }
        }
        CHECK(Frames(ev, members[2].sid, PacketType::S2C_PartyRewardHint).empty());
    }
    std::printf("[PARTY-FB] next committed kill after the replay: seq 3 => %s\n", g_fail == f0 ? "PASS" : "FAIL");
    for (auto& m : members) P::Disband(m.id);
    for (auto& m : members) { P::net().InjectDisconnect(m.sid); P::Settle(); SettleUntilIdle(m.id); }
    // ---- 1b. sender gating: a fresh Committed kill whose recipient decides Reload (stale after-values) or whose
    // after-values fail ToProgress gets NO 1054; the applied recipient still gets exactly its own. One 1051 each.
    f0 = g_fail;
    {
        auto g = JoinMembers(3, 10);  // [0] killer applies, [1] stale after -> Reload, [2] invalid after -> ToProgress fails
        std::vector<int64_t> gids;
        for (auto& m : g) gids.push_back(m.id);
        CHECK(P::MakeParty(gids));
        for (auto& m : g) RequestFeedback(m.sid);
        g_staleAfterFor = g[1].id;
        g_badAfterFor = g[2].id;
        const auto st0 = P::Stats();
        const auto fb0 = P::Fb();
        std::map<int64_t, DbRow> before;
        const auto ev = FeedbackKill(g, 100, 9, false, before);
        g_staleAfterFor = 0;
        g_badAfterFor = 0;
        const auto st1 = P::Stats();
        CHECK(st1.applied == st0.applied + 1 && st1.reloaded == st0.reloaded + 2);
        for (auto& m : g) CHECK(Frames(ev, m.sid, PacketType::S2C_MonsterDie64).size() == 1);
        const auto h0 = Bodies(ev, g[0].sid, PacketType::S2C_PartyRewardHint);
        CHECK(h0.size() == 1);
        PartyRewardFeedbackWire::Receipt rc;
        if (h0.size() == 1) { CHECK(PartyRewardFeedbackWire::Decode(kFbCtx, h0[0].data(), h0[0].size(), rc)); CHECK(rc.sequence == 1); }
        CHECK(Frames(ev, g[1].sid, PacketType::S2C_PartyRewardHint).empty());  // Reload: no 1054
        CHECK(Frames(ev, g[2].sid, PacketType::S2C_PartyRewardHint).empty());  // ToProgress failure: no 1054
        CHECK(P::Fb().hints == fb0.hints + 1);
        std::printf("[PARTY-FB] gating: applied gets 1054, Reload(stale after) none, invalid after (ToProgress) none => %s\n",
            g_fail == f0 ? "PASS" : "FAIL");
        // ---- 1c. retry of the SAME RequestId resends the immutable original bytes even with changed caller values ----
        f0 = g_fail;
        mmo::store::RequestId req{};
        { std::lock_guard<std::mutex> l(g_mu); if (!g_partyCalls.empty()) req = g_partyCalls[0]; }
        mmo::store::PartyAwardApplied changed{};
        changed.characterId = g[0].id;
        changed.expIntended = changed.expApplied = 123456;
        changed.goldIntended = 777; changed.goldApplied = 5;  // different amounts AND a capped flag
        const auto fbr = P::Fb();
        size_t mk = g_net.Mark();
        P::EmitHint(g[0].sid, g[0].id, req, changed);
        auto rev = Bodies(g_net.Since(mk), g[0].sid, PacketType::S2C_PartyRewardHint);
        CHECK(rev.size() == 1 && h0.size() == 1 && rev[0] == h0[0]);  // byte-identical
        CHECK(P::Fb().resent == fbr.resent + 1 && P::Fb().hints == fbr.hints);
        CHECK(P::FbNextSeq(g[0].sid) == 2);  // the retry allocated nothing
        std::printf("[PARTY-FB] retry of the same RequestId: byte-identical original 1054, no new sequence => %s\n",
            g_fail == f0 ? "PASS" : "FAIL");
        // ---- 1d. sequence exhaustion: UINT64_MAX is assigned once, then no further hint, never 0, never reuse; a
        // repeated Ready on the same live connection does not reset it ----
        f0 = g_fail;
        const uint32_t sid = g[0].sid;
        P::FbPresetNextSeq(sid, UINT64_MAX - 1);  // TEST-ONLY preset
        auto line = changed;
        line.expIntended = line.expApplied = 10;
        line.goldIntended = line.goldApplied = 1;
        std::vector<uint64_t> seqs;
        auto emitNew = [&](uint64_t lo) {
            const size_t m0 = g_net.Mark();
            P::EmitHint(sid, g[0].id, mmo::store::RequestId{ 0xFEEDULL, lo }, line);
            for (const auto& b : Bodies(g_net.Since(m0), sid, PacketType::S2C_PartyRewardHint)) {
                PartyRewardFeedbackWire::Receipt x;
                CHECK(PartyRewardFeedbackWire::Decode(kFbCtx, b.data(), b.size(), x));
                seqs.push_back(x.sequence);
            }
        };
        emitNew(1);  // UINT64_MAX - 1
        emitNew(2);  // UINT64_MAX (last)
        emitNew(3);  // exhausted: nothing
        emitNew(4);  // exhausted: nothing (old code: wrap 0 rejected, then 1 reused)
        CHECK((seqs == std::vector<uint64_t>{ UINT64_MAX - 1, UINT64_MAX }));
        CHECK(P::FbHas(sid) && P::FbExhausted(sid));
        mk = g_net.Mark();
        RequestFeedback(sid);  // Ready again on the same live connection
        const auto rdy = Bodies(g_net.Since(mk), sid, PacketType::S2C_PartyRewardReady);
        CHECK(rdy.size() == 1 && rdy[0] != kReady);  // cannot offer new hints any more
        CHECK(P::FbHas(sid) && P::FbExhausted(sid));  // tombstone kept
        emitNew(5);
        emitNew(6);
        CHECK((seqs == std::vector<uint64_t>{ UINT64_MAX - 1, UINT64_MAX }));
        for (uint64_t q : seqs) CHECK(q != 0 && q != 1);
        std::printf("[PARTY-FB] sequence exhaustion at UINT64_MAX: no wrap, no 0, no reuse, Ready keeps it => %s\n",
            g_fail == f0 ? "PASS" : "FAIL");
        for (auto& m : g) P::Disband(m.id);
        for (auto& m : g) { P::net().InjectDisconnect(m.sid); P::Settle(); SettleUntilIdle(m.id); }
    }
    P::Shutdown();
    // ---- 2. feature OFF (default) on the same v17 store with --party-awards: C2S 52 gets no 1055, kills no 1054 ----
    f0 = g_fail;
    {
        auto o = P::Base(g_dbPath);
        CHECK(!o.partyRewardFeedback);  // default off
        if (!P::Init(o)) { std::printf("FAIL: Initialize (feedback off) failed\n"); return 1; }
        auto solo = JoinMembers(1, 10);
        const size_t mk = g_net.Mark();
        RequestFeedback(solo[0].sid);
        std::map<int64_t, DbRow> before;
        const auto ev = FeedbackKill(solo, 50, 5, false, before);
        const auto all = g_net.Since(mk);
        CHECK(Frames(all, solo[0].sid, PacketType::S2C_PartyRewardReady).empty());
        CHECK(Frames(all, solo[0].sid, PacketType::S2C_PartyRewardHint).empty());
        CHECK(Frames(ev, solo[0].sid, PacketType::S2C_MonsterDie64).size() == 1);
        CHECK(P::Fb().ignored == 1 && P::Fb().ready == 0 && P::Fb().hints == 0);
        P::net().InjectDisconnect(solo[0].sid); P::Settle(); SettleUntilIdle(solo[0].id);
        P::Shutdown();
    }
    std::printf("[PARTY-FB] feature off: no 1055 Ready, no 1054 => %s\n", g_fail == f0 ? "PASS" : "FAIL");
    // ---- 3. feature ON without --party-awards (schema 16): explicit Unavailable (0,0), never Ready ----
    f0 = g_fail;
    {
        g_dbPath = MakeDb(dir, "fb16", false);
        auto o = P::Base(g_dbPath);
        o.partyAwards = false;
        o.partyRewardFeedback = true;
        if (!P::Init(o)) { std::printf("FAIL: Initialize (feedback on, v16, no party awards) failed\n"); return 1; }
        auto solo = JoinMembers(1, 10);
        const size_t mk = g_net.Mark();
        RequestFeedback(solo[0].sid);
        const auto ev = g_net.Since(mk);
        CHECK(Bodies(ev, solo[0].sid, PacketType::S2C_PartyRewardReady) == std::vector<std::vector<uint8_t>>{ kUnavailable });
        CHECK(P::Fb().ready == 0 && P::Fb().unavailable == 1);
        P::net().InjectDisconnect(solo[0].sid); P::Settle(); SettleUntilIdle(solo[0].id);
        P::Shutdown();
    }
    std::printf("[PARTY-FB] feature on without --party-awards: Unavailable (0,0) only => %s\n", g_fail == f0 ? "PASS" : "FAIL");
    return g_fail == 0 ? 0 : 1;
}

int main(int argc, char** argv)
{
    if (argc < 3) { std::printf("usage: gameserver_party_award_tests <e2e|refuse|retry|feedback> <scratch dir>\n"); return 2; }
    const std::string mode = argv[1], dir = argv[2];
#ifdef MMO_PARTY_AWARD_PG
    {
        const char* env = std::getenv("MMO_PG_CONNINFO");  // conninfo WITHOUT password
        if (env) g_pgBase = env;
    }
    if (g_pgBase.empty()) {
        std::printf("NOT TESTED: gameserver_party_award_pg %s (MMO_PG_CONNINFO not set)\n", mode.c_str());
        return 77;
    }
    {
        std::string e;
        g_pgAdmin = mmo::pg::Conn::Open(g_pgBase, e);
        if (!g_pgAdmin) { std::printf("FAIL: cannot connect to MMO_PG_CONNINFO\n"); return 1; }
    }
#endif
    int rc = 2;
    if (mode == "e2e") rc = RunE2e(dir);
    else if (mode == "refuse") rc = RunRefuse(dir);
    else if (mode == "retry") rc = RunRetry(dir);
    else if (mode == "feedback") rc = RunFeedback(dir);
#ifdef MMO_PARTY_AWARD_PG
    int dropped = 0;
    for (const auto& s : g_pgSchemas)
        if (g_pgAdmin->Run("DROP SCHEMA IF EXISTS " + s + " CASCADE")) ++dropped;
    CHECK(dropped == (int)g_pgSchemas.size());
    std::printf("[PARTY17-PG] own schemas dropped: %d/%zu\n", dropped, g_pgSchemas.size());
    if (rc == 0 && g_fail != 0) rc = 1;
#endif
    std::printf("gameserver_party_award_tests %s: %d checks passed, %d failed\n", mode.c_str(), g_pass, g_fail);
    return rc;
}
