// Lane dwire (2026-12-30): DungeonCounterStore wired into the GameServer dungeon path, DevelopmentDungeonV1 only.
// Usage: gameserver_dungeon_counter_tests <scratch dir>
// Proves: profile OFF never opens / touches the counter store (no counter tables in the DB); profile ON: a new
// instance takes its instance_seq from the persisted allocator and every admitted party member gets +1 entry for the
// UTC day; both survive a full server restart (reattach); an exhausted allocator fails closed (InstanceExhausted, no
// entry counted); a counter schema that is too new makes attach fail -> admission answers ServerBusy, no crash.
// Mutant (WILL_FAIL): DWIRE_MUTANT_NO_INCREMENT (entries are never counted).
#define MMO_GAMESERVER_TEST_SEAM 1
#include <sqlite3.h>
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
#include "../../Server/Network/DevFeatureIngress.h"
#include "../../Server/Platform/Platform.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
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
namespace DFP = DevelopmentFeatureProfile;
namespace CFC = ClientFeatureCapabilities;
namespace DW = DungeonWire;
namespace dg = mmo::world::dungeon;
namespace DFP = DevelopmentFeatureProfile;
namespace CFC = ClientFeatureCapabilities;
namespace DW = DungeonWire;
namespace dg = mmo::world::dungeon;
namespace pd = mmo::persistence::dungeon;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); std::fflush(stdout); } } while (0)

static int64_t g_dclock = 1000000;
static const int64_t kUtcMs = 1798675200000LL;  // 2027-01-01T00:00:00Z (fixed UTC clock)
static const uint32_t kDay = (uint32_t)(kUtcMs / 86400000);

struct GameServerTestPeer {
    static GameServer& gs() { return GameServer::GetInstance(); }
    static NetworkManager& net() { return NetworkManager::GetInstance(); }
    static bool Start(const std::string& db, const std::string& catalog, bool profile)
    {
        GameServer::Options o;
        o.allowUnpinnedCapsForTest = true;
        o.dbPath = db;
        o.kdfIterations = 1000;
        o.monsters = 2;
        o.seed = 11;
        o.nodeId = 1;
        o.bootId = 0x5a72;
        o.netDevFeaturesV1 = true;
        o.netDevDungeonV1 = profile;
        o.dungeonCatalogPath = catalog;
        Clock();
        const bool ok = gs().Initialize(o);
        Clock();
        return ok;
    }
    static void Clock()
    {
        gs().dungeonClock = [] { return g_dclock; };
        gs().dungeonUtcClock = [] { return kUtcMs; };
    }
    static void Settle(int rounds = 4)
    {
        for (int i = 0; i < rounds; i++) { gs().PumpIngress(); gs().persistence->Flush(); }
        gs().PumpIngress();
    }
    static void Shutdown() { gs().ShutdownGracefully(); }
    static bool& ProfileAllows() { return gs().dungeonTestProfileAllows; }
    static bool DirectCaps(uint32_t sid, uint32_t f)
    {
        CFC::Body b{};
        CFC::Encode(CFC::Declaration{ f }, b);
        return gs().LagCompOnFeatureCaps(sid, b.data(), b.size());
    }
    static bool ConnOpen() { return gs().dungeonDbConn != nullptr; }
    static pd::DungeonCounterStore& Store() { return gs().dungeonCounters; }
    static bool Required() { return gs().dungeonCountersRequired; }
    static const GameServer::DungeonCounterStats& CStats() { return gs().dungeonCounterStats; }
    static mmo::core::party::PartyCore& Parties() { return gs().parties; }
    static dg::Status Ready(uint32_t seq) { return gs().DungeonInstanceReady(seq); }
};
using P = GameServerTestPeer;

static PlayerEntity* Player(uint32_t sid) { return PlayerManager::GetInstance().GetPlayer(sid); }
template <typename T>
static void Fill(T& field, const char* s) { mmo::platform::CopyStr(field, s); }

static uint32_t Join(const char* user, uint32_t build)
{
    const uint32_t sid = P::net().Connect(build);
    C2S_Register reg{};
    Fill(reg.username, user);
    Fill(reg.password, "password1");
    P::net().Inject(sid, PacketType::C2S_Register, reg);
    P::Settle();
    C2S_Login login{};
    Fill(login.username, user);
    Fill(login.password, "password1");
    P::net().Inject(sid, PacketType::C2S_Login, login);
    P::Settle();
    C2S_CreateCharacter cc{};
    Fill(cc.name, user);
    cc.characterClass = (uint8_t)CharacterClass::Warrior;
    P::net().Inject(sid, PacketType::C2S_CreateCharacter, cc);
    P::Settle();
    return sid;
}
static std::vector<uint8_t> EnterBody(uint32_t req, uint32_t tmpl, uint64_t party = 0)
{
    std::vector<uint8_t> b(24, 0);
    b[0] = 1; b[1] = DW::kFlagCreateIfNone; b[2] = 0;
    for (int i = 0; i < 4; ++i) { b[4 + i] = uint8_t(tmpl >> (8 * i)); b[8 + i] = uint8_t(req >> (8 * i)); }
    for (int i = 0; i < 8; ++i) b[12 + i] = uint8_t(party >> (8 * i));
    return b;
}
static uint32_t U32(const std::vector<char>& p, size_t at)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) v |= uint32_t(uint8_t(p[at + i])) << (8 * i);
    return v;
}
static uint16_t U16(const std::vector<char>& p, size_t at) { return uint16_t(uint8_t(p[at]) | uint8_t(p[at + 1]) << 8); }

struct Reply { bool got = false; uint16_t status = 0xffff; uint32_t seq = 0; bool disconnected = false; };
static Reply Send(uint32_t sid, uint16_t op, const std::vector<uint8_t>& body)
{
    g_dclock += 1000;
    const size_t mark = g_net.Mark();
    P::net().InjectRaw(sid, op, body.data(), body.size());
    P::Settle();
    Reply r;
    for (auto& e : g_net.Since(mark)) {
        if (e.session != sid) continue;
        if (e.kind == NetEvent::Kind::Disconnect) r.disconnected = true;
        if (e.kind == NetEvent::Kind::Packet && (uint16_t)e.type == DW::kResultOpcode && e.payload.size() == 24 && !r.got) {
            r.got = true;
            r.status = U16(e.payload, 2);
            r.seq = U32(e.payload, 8);
        }
    }
    return r;
}
// Profile ON session: exact dungeon tuple + real C2S 55 latch.
static uint32_t JoinOn(const char* user)
{
    const uint32_t sid = Join(user, DungeonDevProfile::kClientBuild);
    CFC::Body caps{};
    CFC::Encode(CFC::Declaration{ CFC::DungeonV1 }, caps);
    const std::vector<uint8_t> c(caps.begin(), caps.end());
    g_dclock += 1000;
    P::net().InjectRaw(sid, CFC::kOpcode, c.data(), c.size());
    P::Settle();
    return sid;
}
static int64_t CharOf(uint32_t sid) { return Player(sid) ? Player(sid)->characterDbId : 0; }
static uint32_t Entries(int64_t ch)
{
    pd::EntryCounterRow row;
    bool found = false;
    if (P::Store().LoadCounter(pd::EntryCounterKey{ (uint64_t)ch, 1001, 0, kDay }, row, found) != pd::DcStatus::Ok) return 9999;
    return found ? row.entries : 0;
}
static void DropAll(std::initializer_list<uint32_t> sids)
{
    for (uint32_t s : sids) P::net().InjectDisconnect(s);
    P::Settle();
}
static bool RawExec(const std::string& db, const char* sql)
{
    sqlite3* h = nullptr;
    bool ok = sqlite3_open_v2(db.c_str(), &h, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK;
    if (ok) { sqlite3_busy_timeout(h, 5000); ok = sqlite3_exec(h, sql, nullptr, nullptr, nullptr) == SQLITE_OK; }
    sqlite3_close(h);
    return ok;
}
static int RawCount(const std::string& db, const char* sql)
{
    sqlite3* h = nullptr;
    int n = -1;
    if (sqlite3_open_v2(db.c_str(), &h, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK) {
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(h, sql, -1, &st, nullptr) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int(st, 0);
        sqlite3_finalize(st);
    }
    sqlite3_close(h);
    return n;
}
static void WriteFile(const std::string& path, const std::string& text) { std::ofstream f(path, std::ios::binary); f << text; }
static void RemoveDb(const std::string& db) { for (const char* s : { "", "-wal", "-shm" }) std::remove((db + s).c_str()); }
static const char* kCatalog =
    "enabled 1\ndifficulties normal hard\nquota normal 0\nquota hard 3\nquota hell 1\nquota bossrush 1\n"
    "dungeon 1001 1\ndungeon 1002 1\n";
static const char* kMetaTables = "SELECT count(*) FROM sqlite_master WHERE name IN "
                                 "('mmo_dungeon_counters_meta','instance_counters','dungeon_entry_counters')";

// ---- 1. profile OFF: the store is never opened or touched (in-memory allocator, as before) ----
static void ProfileOff(const std::string& dir, const std::string& catalog)
{
    const std::string db = dir + "/dwire_off.db";
    RemoveDb(db);
    if (!P::Start(db, catalog, false)) { CHECK(false); return; }
    CHECK(!P::Required() && !P::ConnOpen() && !P::Store().IsOpen());
    P::ProfileAllows() = true;  // test seam: dispatch without the profile
    const uint32_t a = Join("dwoff", ClientReleaseRules::kClientBuildId);
    CHECK(P::DirectCaps(a, CFC::DungeonV1));
    const Reply r = Send(a, DW::kEnterOpcode, EnterBody(1, 1001));
    CHECK(r.got && r.status == 0x100 && r.seq == 1);
    CHECK(!P::ConnOpen() && !P::Store().IsOpen() && P::CStats().refusedDetached == 0);
    P::ProfileAllows() = false;
    DropAll({ a });
    P::Shutdown();
    CHECK(RawCount(db, kMetaTables) == 0);
    RemoveDb(db);
}

// ---- 2..4. profile ON: party entries, store seq, restart, exhaustion ----
static void ProfileOn(const std::string& dir, const std::string& catalog)
{
    const std::string db = dir + "/dwire_on.db";
    RemoveDb(db);
    if (!P::Start(db, catalog, true)) { CHECK(false); return; }
    CHECK(P::Required() && P::ConnOpen() && P::Store().IsOpen());
    const uint32_t a = JoinOn("dwleader"), b = JoinOn("dwmember"), c = JoinOn("dwsolo");
    const int64_t ca = CharOf(a), cb = CharOf(b), cc = CharOf(c);
    CHECK(ca > 0 && cb > 0 && cc > 0 && ca != cb);
    // party a (leader) + b, formed on the authoritative party core
    auto& parties = P::Parties();
    parties.Create((mmo::core::party::CharId)ca);
    const auto inv = parties.Invite((mmo::core::party::CharId)ca, (mmo::core::party::CharId)cb, 1000);
    parties.Accept((mmo::core::party::CharId)cb, inv.inviteId, 1000);
    const auto pid = parties.PartyOf((mmo::core::party::CharId)ca);
    CHECK(pid != 0 && parties.PartyOf((mmo::core::party::CharId)cb) == pid);
    uint32_t next0 = 0;
    CHECK(P::Store().LoadNextSeq(next0) == pd::DcStatus::Ok && next0 == 1);
    const Reply r1 = Send(a, DW::kEnterOpcode, EnterBody(1, 1001, pid));
    CHECK(r1.got && r1.status == 0x100 && r1.seq == 1);
    uint32_t next1 = 0;
    CHECK(P::Store().LoadNextSeq(next1) == pd::DcStatus::Ok && next1 == 2);
    CHECK(Entries(ca) == 1 && Entries(cb) == 1 && Entries(cc) == 0);  // every admitted member, once
    // the member joining the same Pending instance does not count again
    const Reply rb = Send(b, DW::kEnterOpcode, EnterBody(1, 1001, pid));
    CHECK(rb.got && rb.status == 0x100 && rb.seq == r1.seq);
    CHECK(Entries(ca) == 1 && Entries(cb) == 1);
    // solo: seq 2 from the store
    const Reply r2 = Send(c, DW::kEnterOpcode, EnterBody(1, 1001));
    CHECK(r2.got && r2.status == 0x100 && r2.seq == 2 && Entries(cc) == 1);
    DropAll({ a, b, c });
    P::Shutdown();
    CHECK(!P::ConnOpen() && !P::Store().IsOpen());

    // restart: the in-memory model restarts at 1, the persisted allocator does not; counters survive
    if (!P::Start(db, catalog, true)) { CHECK(false); return; }
    CHECK(P::Store().IsOpen());
    CHECK(Entries(ca) == 1 && Entries(cb) == 1 && Entries(cc) == 1);
    const uint32_t d = JoinOn("dwafter");
    const Reply r3 = Send(d, DW::kEnterOpcode, EnterBody(1, 1001));
    CHECK(r3.got && r3.status == 0x100 && r3.seq == 3 && Entries(CharOf(d)) == 1);

    // exhausted allocator: fail closed (InstanceExhausted), nothing counted, connection stays
    CHECK(P::Store().SaveNextSeq(pd::kMaxInstanceSeq + 1) == pd::DcStatus::Ok);
    const uint32_t e = JoinOn("dwexhaust");
    const Reply r4 = Send(e, DW::kEnterOpcode, EnterBody(1, 1001));
    CHECK(r4.got && r4.status == (uint16_t)DW::Status::InstanceExhausted && !r4.disconnected);
    CHECK(Entries(CharOf(e)) == 0 && P::CStats().seqRefused == 1);
    DropAll({ d, e });
    P::Shutdown();

    // ---- 5. attach failure: counter schema too new -> started, detached, admission ServerBusy, no crash ----
    CHECK(RawExec(db, "DROP TABLE mmo_dungeon_counters_meta; CREATE TABLE mmo_dungeon_counters_meta(k INTEGER PRIMARY KEY,"
                      " version INTEGER); INSERT INTO mmo_dungeon_counters_meta VALUES (1, 99);"));
    if (!P::Start(db, catalog, true)) { CHECK(false); return; }
    CHECK(P::Required() && !P::Store().IsOpen());
    const uint32_t f = JoinOn("dwbusy");
    const Reply r5 = Send(f, DW::kEnterOpcode, EnterBody(1, 1001));
    CHECK(r5.got && r5.status == (uint16_t)DW::Status::ServerBusy && !r5.disconnected);
    CHECK(P::CStats().refusedDetached == 1);
    DropAll({ f });
    P::Shutdown();
    RemoveDb(db);
}

int main(int argc, char** argv)
{
    if (argc < 2) { std::printf("usage: gameserver_dungeon_counter_tests <scratch dir>\n"); return 2; }
    std::setvbuf(stdout, nullptr, _IONBF, 0);
#ifdef DWIRE_MUTANT_NO_INCREMENT
    const std::string dir = std::string(argv[1]) + "/dwire_m1";
#else
    const std::string dir = std::string(argv[1]) + "/dwire";
#endif
    std::filesystem::create_directories(dir);
    const std::string catalog = dir + "/catalog.txt";
    WriteFile(catalog, kCatalog);
    ProfileOff(dir, catalog);
    ProfileOn(dir, catalog);
    std::remove(catalog.c_str());
    std::printf("gameserver_dungeon_counter_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
