// Portal v1 wire through the real GameServer (SQLite file shared by a source-map and a target-map process, leases on,
// fake transport). Usage: gameserver_portal_wire_tests <dir> [phase]. Tickets are never printed.
#define MMO_GAMESERVER_TEST_SEAM 1
#define MMO_GAMESERVER_FAKE_NETWORK 1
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
    mmo::net::IngressSecurity ingress = mmo::net::IngressSecurity::Plaintext;  // test-controlled, immutable per session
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

#include <array>
#include <filesystem>
#include <fstream>

using namespace mmo;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); std::fflush(stdout); } } while (0)

struct HookCall { uint32_t sid; persist::TransferId id; persist::TransferDestination dest; };
static std::vector<HookCall> g_hooks;

// Source map 1: portal 1 [40.2, 42) x [39, 41) -> this deployment's region of map 2 (RegionOf: world 1, region 1).
static const char* kSourceTable = "portal 1 1 40.2 39 42 41 -> 1 2 1 5 6\n";
// Target map 2: an unrelated portal back to map 1 (portals must be configured to be enabled).
static const char* kTargetTable = "portal 5 2 50 50 52 52 -> 1 1 1 30 30\n";
static constexpr uint64_t kTargetBoot = 0x9abc;
// Target pre-world admission deadline (wall clock inside the server, from the first claim, never reset).
// Phases 1-3 use a LONG deadline so no case there depends on finishing in time under machine load (a 3 s window
// made the LeaseHeld -> RetryLater -> Claimed -> Finalize case flaky under ctest -j8 on Windows). Only phase 4, which
// runs nothing but the deadline case, uses the short one, and it waits until the deadline has certainly passed.
static constexpr uint64_t kLongAdmissionMs = 60000;
static constexpr uint64_t kShortAdmissionMs = 3000;

struct GameServerTestPeer {
    static GameServer& gs() { return GameServer::GetInstance(); }
    static NetworkManager& net() { return NetworkManager::GetInstance(); }
    static GameServer::Options Opts(const std::string& db, const std::string& table, uint32_t map, bool enabled, uint64_t admissionMs)
    {
        GameServer::Options o;
        o.allowUnpinnedCapsForTest = true;  // suites exercise non-release capability versions
        o.dbPath = db;
        o.kdfIterations = 1000;
        o.monsters = 0;
        o.seed = 7;
        o.nodeId = 1;
        o.bootId = map == 1 ? 0x5678 : kTargetBoot;
        o.mapId = map;
        o.portalTablePath = table;
        o.portalsEnabled = enabled;
        o.testTransferAdmissionMs = admissionMs;
        o.testOnTransferTicketReady = [](uint32_t sid, const core::transfer::TransferHandoff& h) {
            g_hooks.push_back({ sid, h.transferId, h.destination });
        };
        return o;
    }
    static void Settle(int rounds = 4)
    {
        for (int i = 0; i < rounds; i++) { gs().PumpIngress(); gs().persistence->Flush(); }
        gs().PumpIngress();
    }
    static void Tick()
    {
        uint64_t la = platform::NowMs(), lh = platform::NowMs();
        gs().SimulationTick(platform::NowMs(), la, lh);
    }
    static void Shutdown() { gs().ShutdownGracefully(); }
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
    static void Kill(uint32_t sid)
    {
        auto* p = PlayerManager::GetInstance().GetPlayer(sid);
        if (!p) return;
        p->vitals = core::vitals::Init(0, p->currentStats.maxHp, p->mp, p->currentStats.maxMp, platform::NowMs(), p->x, p->y);
        gs().MirrorVitals(*p);
    }
    static bool Frozen(uint32_t sid) { return gs().portalFrozen.count(sid) != 0; }
    static size_t Runs() { return gs().portalRuns.size(); }
    static uint64_t Started() { return gs().portalStats.started; }
    static bool InAoi(uint32_t sid) { return gs().aoi.CellOfKey(core::MakeKey(core::EntityKind::Player, sid)) >= 0; }
    static size_t Slots() { return gs().transferSlots.size(); }
    static void Unmotion(uint32_t sid) { gs().ForgetMotion(sid); }
    // Bypasses HandleCreateCharacter's reservation check: models a select already in flight when the claim landed.
    static void RawSelect(uint32_t sid, const char* name)
    {
        auto session = net().GetSession(sid);
        auto* p = PlayerManager::GetInstance().GetPlayer(sid);
        if (!session || !p) return;
        const persist::Ticket t = gs().TrackRequest(session);
        gs().persistence->PostSelectOrCreate(t, p->accountDbId, name, (int32_t)CharacterClass::Warrior);
    }
    static bool ReleaseFenced(int64_t cid, uint64_t epoch) { return gs().persistence->PostReleaseFenced(0, cid, epoch); }
    static uint64_t LeaseEpochOf(int64_t cid) { core::LeaseDeadline d; return gs().persistence->LeaseDeadlineOf(cid, d) ? d.epoch : 0; }
    static TransferStatus StatusOf(persist::Error e) { return GameServer::ClaimStatusOf(e); }
};
using P = GameServerTestPeer;

static PlayerEntity* Player(uint32_t sid) { return PlayerManager::GetInstance().GetPlayer(sid); }
static int64_t CharOf(uint32_t sid) { return Player(sid) ? Player(sid)->characterDbId : 0; }

static uint32_t Connect(net::IngressSecurity ingress)
{
    const uint32_t sid = P::net().Connect();
    P::net().GetSession(sid)->ingress = ingress;
    return sid;
}
static void Login(uint32_t sid, const char* user, bool reg)
{
    if (reg) {
        C2S_Register r{};
        platform::CopyStr(r.username, user);
        platform::CopyStr(r.password, "password1");
        P::net().Inject(sid, PacketType::C2S_Register, r);
        P::Settle();
    }
    C2S_Login login{};
    platform::CopyStr(login.username, user);
    platform::CopyStr(login.password, "password1");
    P::net().Inject(sid, PacketType::C2S_Login, login);
    P::Settle();
}
static void Capable(uint32_t sid)
{
    C2S_PortalCapabilities cap{ PortalRules::Version };
    P::net().Inject(sid, PacketType::C2S_PortalCapabilities, cap);
}
static void Select(uint32_t sid, const char* charName)
{
    C2S_CreateCharacter cc{};
    platform::CopyStr(cc.name, charName);
    cc.characterClass = (uint8_t)CharacterClass::Warrior;
    P::net().Inject(sid, PacketType::C2S_CreateCharacter, cc);
    P::Settle();
}
static uint32_t Join(const char* user, const char* charName, net::IngressSecurity ingress, bool capable, bool reg = true)
{
    const uint32_t sid = Connect(ingress);
    Login(sid, user, reg);
    if (capable) Capable(sid);
    Select(sid, charName);
    return sid;
}
static void Leave(uint32_t sid)
{
    P::net().InjectDisconnect(sid);
    P::Settle(8);
}

static std::unique_ptr<persist::IGameStore> Side(const std::string& db)
{
    std::string err;
    return store::OpenGameStore(db, 1000, err);
}
static persist::Error SideAcquire(const std::string& db, int64_t cid)
{
    auto side = Side(db);
    if (!side) return persist::Error::NotFound;
    auto r = side->AcquireCharacterLease(cid, store::NodeIdentity{ 2, 77 }, 30000);
    if (!r) return r.error();
    side->ReleaseCharacterLease(persist::CharacterFence{ cid, { 2, 77 }, r.value().epoch });
    return persist::Error::Ok;
}
static int32_t DbMap(const std::string& db, int64_t cid)
{
    auto side = Side(db);
    if (!side) return -1;
    auto r = side->LoadCharacter(cid);
    return r ? r.value().mapId : -1;
}
static int64_t CharByLogin(const std::string& db, const char* user)
{
    auto side = Side(db);
    if (!side) return 0;
    auto a = side->VerifyLogin(user, "password1");
    if (!a) return 0;
    auto l = side->ListCharacters(a.value());
    return l && !l.value().empty() ? l.value()[0].id : 0;
}
static int TicketState(const std::string& db, const persist::TransferId& id)
{
    auto side = Side(db);
    if (!side) return -2;
    auto r = side->LookupTransferReceipt(id);
    return r && r.value().found ? int(r.value().state) : -1;
}
static bool Sql(const std::string& db, const std::string& stmt)
{
    sqlite3* h = nullptr;
    bool ok = sqlite3_open_v2(db.c_str(), &h, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK;
    if (ok) {
        sqlite3_busy_timeout(h, 5000);
        ok = sqlite3_exec(h, stmt.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK;
    }
    sqlite3_close(h);
    return ok;
}
static std::string HexOf(const persist::TransferId& id)
{
    static const char* d = "0123456789ABCDEF";
    std::string h;
    for (uint8_t b : id) { h += d[b >> 4]; h += d[b & 15]; }
    return h;
}
// expires_db_ms - issued_db_ms of a ticket (DB clock values), -1 if not found.
static int64_t TicketLifetimeMs(const std::string& db, const persist::TransferId& id)
{
    sqlite3* h = nullptr;
    int64_t out = -1;
    if (sqlite3_open_v2(db.c_str(), &h, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK) {
        sqlite3_busy_timeout(h, 5000);
        sqlite3_stmt* st = nullptr;
        const std::string q = "SELECT expires_db_ms - issued_db_ms FROM transfer_tickets WHERE transfer_id = X'" + HexOf(id) + "'";
        if (sqlite3_prepare_v2(h, q.c_str(), -1, &st, nullptr) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW)
            out = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
    }
    sqlite3_close(h);
    return out;
}
static int64_t LeaseBoot(const std::string& db, int64_t cid)
{
    sqlite3* h = nullptr;
    int64_t v = -1;
    if (sqlite3_open_v2(db.c_str(), &h, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK) {
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(h, "SELECT owner_boot FROM character_leases WHERE character_id = ?", -1, &st, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, cid);
            if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
        }
        sqlite3_finalize(st);
    }
    sqlite3_close(h);
    return v;
}

// A ticket issued straight through the store (source node {2,77}): the secret stays in test memory only.
struct SideTicket {
    persist::TransferId id{};
    std::array<uint8_t, 32> secret{};
    ~SideTicket() { core::transfer::Wipe(secret.data(), secret.size()); }
};
static bool SideIssue(const std::string& db, int64_t cid, uint32_t ttlMs, SideTicket& out)
{
    auto s = Side(db);
    if (!s || cid == 0) return false;
    auto l = s->AcquireCharacterLease(cid, store::NodeIdentity{ 2, 77 }, 30000);
    if (!l) return false;
    auto cur = s->LoadCharacter(cid);
    if (!cur) return false;
    const persist::crypto::Bytes sec = persist::crypto::RandomBytes(32), tid = persist::crypto::RandomBytes(16);
    std::memcpy(out.secret.data(), sec.data(), 32);
    std::memcpy(out.id.data(), tid.data(), 16);
    const persist::crypto::Bytes hash = persist::crypto::Sha256(out.secret.data(), out.secret.size());
    persist::TransferTicketIssue t;
    t.transferId = out.id;
    std::memcpy(t.ticketHash.data(), hash.data(), 32);
    t.destination = { core::world::kWorldId, 2, core::world::kRegionId };
    t.x = 5.f;
    t.y = 6.f;
    t.ttlMs = ttlMs;
    return s->IssueTransferTicket(cur.value(), persist::CharacterFence{ cid, { 2, 77 }, l.value().epoch }, t).ok();
}

static std::array<uint8_t, 16> Attempt(uint8_t k)
{
    std::array<uint8_t, 16> a{};
    a.fill(k);
    a[0] = 0xA7;
    return a;
}
static void Claim(uint32_t sid, const std::array<uint8_t, 32>& ticket, const std::array<uint8_t, 16>& attempt)
{
    C2S_ClaimTransfer c{};
    std::memcpy(c.ticket, ticket.data(), 32);
    std::memcpy(c.attemptId, attempt.data(), 16);
    P::net().Inject(sid, PacketType::C2S_ClaimTransfer, c);
    std::memset(&c, 0, sizeof(c));
}
static void Finalize(uint32_t sid, const persist::TransferId& id, const std::array<uint8_t, 16>& attempt)
{
    C2S_FinalizeTransfer f{};
    std::memcpy(f.transferId, id.data(), 16);
    std::memcpy(f.attemptId, attempt.data(), 16);
    P::net().Inject(sid, PacketType::C2S_FinalizeTransfer, f);
}
struct Results {
    std::vector<S2C_TransferResult> r;
    std::vector<PacketType> order;  // every packet type of the session, in order
    bool closed = false;
};
static Results ResultsSince(size_t mark, uint32_t sid)
{
    Results out;
    for (const auto& e : g_net.Since(mark)) {
        if (e.session != sid) continue;
        if (e.kind == NetEvent::Kind::Disconnect) { out.closed = true; continue; }
        if (e.kind != NetEvent::Kind::Packet) continue;
        out.order.push_back(e.type);
        if (e.type == PacketType::S2C_TransferResult && e.payload.size() == sizeof(S2C_TransferResult)) {
            S2C_TransferResult t;
            std::memcpy(&t, e.payload.data(), sizeof(t));
            out.r.push_back(t);
        }
    }
    return out;
}
static bool Is(const S2C_TransferResult& r, TransferStatus st, const std::array<uint8_t, 16>& attempt)
{
    return PortalRules::Valid(r) && r.status == uint16_t(st) && std::memcmp(r.attemptId, attempt.data(), 16) == 0;
}
// Claim on a fresh session and expect exactly one result with this status.
static Results ClaimExpect(uint32_t sid, const std::array<uint8_t, 32>& ticket, const std::array<uint8_t, 16>& attempt, TransferStatus st)
{
    const size_t mk = g_net.Mark();
    Claim(sid, ticket, attempt);
    P::Settle();
    Results res = ResultsSince(mk, sid);
    CHECK(res.r.size() == 1);
    if (!res.r.empty()) {
        CHECK(Is(res.r[0], st, attempt));
        if (st != TransferStatus::Claimed) CHECK(res.r[0].sessionId == 0);
    }
    return res;
}

static std::string HandoffPath(const std::string& dir) { return dir + "/portal_wire_handoff.bin"; }

// -------------------------------------------------- phase 1: source map 1 ------------------------------------------
static void Phase1(const std::string& dir, const std::string& db)
{
    // (a) No capability: the automatic trigger and UsePortal never issue a ticket.
    {
        const uint32_t s = Join("nocap", "NoCap", net::IngressSecurity::FrontendTlsAttested, false);
        CHECK(CharOf(s) != 0);
        P::Place(s, 40.f, 40.f);
        platform::SleepMs(120);
        C2S_Move m{};
        m.x = 40.5f;
        m.y = 40.f;
        P::net().Inject(s, PacketType::C2S_Move, m);
        P::Settle(1);
        P::Tick();
        P::Settle();
        CHECK(Player(s) && Player(s)->x > 40.2f && !P::Frozen(s));
        const size_t mk = g_net.Mark();
        P::net().Inject(s, PacketType::C2S_UsePortal, C2S_UsePortal{ 1 });
        P::Settle();
        int errors = 0;
        for (const auto& e : g_net.Since(mk)) if (e.session == s && e.type == PacketType::S2C_Error) errors++;
        CHECK(errors == 1 && !P::Frozen(s) && P::Started() == 0 && g_hooks.empty());
        CHECK(DbMap(db, CharOf(s)) == 1);
        Leave(s);
    }
    // Refusals of a capable session: dead, far from the portal, unknown portal, plaintext.
    auto refused = [&](uint32_t s, uint32_t portal) {
        const size_t mk = g_net.Mark();
        P::net().Inject(s, PacketType::C2S_UsePortal, C2S_UsePortal{ portal });
        P::Settle();
        int errors = 0, transfers = 0;
        for (const auto& e : g_net.Since(mk)) {
            if (e.session != s) continue;
            if (e.type == PacketType::S2C_Error) errors++;
            if (e.type == PacketType::S2C_MapTransfer) transfers++;
        }
        CHECK(errors == 1 && transfers == 0);
        CHECK(!P::Frozen(s) && P::Runs() == 0 && P::Started() == 0 && g_hooks.empty());
        CHECK(DbMap(db, CharOf(s)) == 1);
    };
    {
        const uint32_t s = Join("deadp", "DeadP", net::IngressSecurity::FrontendTlsAttested, true);
        P::Place(s, 40.5f, 40.f);
        P::Kill(s);
        CHECK(Player(s) && Player(s)->vitals.dead);
        refused(s, 1);
        Leave(s);
    }
    {
        const uint32_t s = Join("farp", "FarP", net::IngressSecurity::FrontendTlsAttested, true);
        P::Place(s, 10.f, 10.f);
        refused(s, 1);
        P::Place(s, 43.f, 40.f);  // 1 tile right of the rect: beyond the 0.5 tolerance
        refused(s, 1);
        P::Place(s, 40.5f, 40.f);
        refused(s, 99);  // unknown portal id
        Leave(s);
    }
    {
        const uint32_t s = Join("plainp", "PlainP", net::IngressSecurity::Plaintext, true);
        P::Place(s, 40.5f, 40.f);
        refused(s, 1);
        Leave(s);
    }
    // (b) Happy path: capability -> UsePortal -> one valid S2C1036 -> the session closes; the character is on map 2.
    {
        const uint32_t s = Join("alice", "Alice", net::IngressSecurity::FrontendTlsAttested, true);
        const int64_t alice = CharOf(s);
        CHECK(alice != 0);
        P::Place(s, 40.5f, 40.f);
        const size_t mk = g_net.Mark();
        P::net().Inject(s, PacketType::C2S_UsePortal, C2S_UsePortal{ 1 });
        P::Settle(1);
        CHECK(P::Frozen(s) || !Player(s));
        P::Settle(8);
        CHECK(g_hooks.size() == 1);
        int transfers = 0, closes = 0, after = 0;
        S2C_MapTransfer m{};
        for (const auto& e : g_net.Since(mk)) {
            if (e.session != s) continue;
            if (e.kind == NetEvent::Kind::Disconnect) { closes++; continue; }
            if (closes) after++;
            if (e.type == PacketType::S2C_MapTransfer && e.payload.size() == sizeof(m)) {
                transfers++;
                CHECK(closes == 0);
                std::memcpy(&m, e.payload.data(), sizeof(m));
            }
        }
        CHECK(transfers == 1 && closes == 1 && after == 0);
        CHECK(PortalRules::Valid(m) && m.version == PortalRules::Version);
        CHECK(m.world == core::world::kWorldId && m.map == 2 && m.region == core::world::kRegionId);
        CHECK(m.remainingMs > 0 && m.remainingMs <= persist::kTransferTicketTtlMs);
        CHECK(!g_hooks.empty() && std::memcmp(m.transferId, g_hooks[0].id.data(), 16) == 0);
        CHECK(!Player(s) && !P::net().GetSession(s));
        CHECK(DbMap(db, alice) == 2);
        persist::TransferId tid;
        std::memcpy(tid.data(), m.transferId, 16);
        CHECK(TicketState(db, tid) == int(persist::TransferState::Issued));
        // Hand the ticket to the target phase through the test directory only (never printed).
        {
            std::ofstream f(HandoffPath(dir), std::ios::binary | std::ios::trunc);
            f.write(reinterpret_cast<const char*>(m.ticket), sizeof(m.ticket));
            f.write(reinterpret_cast<const char*>(m.transferId), sizeof(m.transferId));
        }
        core::transfer::Wipe(reinterpret_cast<uint8_t*>(&m), sizeof(m));
    }
    // Characters for the target phase's store-issued tickets (all end on map 1, leases released at logout).
    for (const char* u : { "expu", "conu", "heldu", "finu", "ddlu", "dscu", "racu", "stayu" }) {
        std::string c = std::string(u);
        c[0] = (char)std::toupper((unsigned char)c[0]);
        const uint32_t s = Join(u, c.c_str(), net::IngressSecurity::FrontendTlsAttested, false);
        CHECK(CharOf(s) != 0);
        Leave(s);
    }
}

// -------------------------------------------------- phase 2: target map 2 ------------------------------------------
static void Phase2(const std::string& dir, const std::string& db)
{
    std::array<uint8_t, 32> ticket{};
    persist::TransferId tid{};
    {
        std::ifstream f(HandoffPath(dir), std::ios::binary);
        f.read(reinterpret_cast<char*>(ticket.data()), 32);
        f.read(reinterpret_cast<char*>(tid.data()), 16);
        CHECK(f.good());
    }
    std::remove(HandoffPath(dir).c_str());
    // The phase-1 ticket lives kTransferTicketTtlMs by the DB clock, and phase 1 -> phase 2 is a process restart of
    // load-dependent length. Check its exact lifetime, then move its expiry an hour out (DB-clock values) so no case
    // below races it; ticket expiry itself is covered by the 1 ms store-issued ticket case (Expired).
    CHECK(TicketLifetimeMs(db, tid) == int64_t(persist::kTransferTicketTtlMs));
    CHECK(Sql(db, "UPDATE transfer_tickets SET expires_db_ms = expires_db_ms + 3600000 WHERE transfer_id = X'" + HexOf(tid) + "'"));
    const int64_t alice = CharByLogin(db, "alice");
    CHECK(alice != 0 && DbMap(db, alice) == 2);
    const auto attA = Attempt(1), attB = Attempt(2), attC = Attempt(3), attD = Attempt(4);

    // Refused: plaintext session; a session already logged in. No DB claim happens.
    {
        const uint32_t s = Connect(net::IngressSecurity::Plaintext);
        P::Settle(1);
        ClaimExpect(s, ticket, attA, TransferStatus::Refused);
        Leave(s);
        const uint32_t u = Connect(net::IngressSecurity::Unknown);
        P::Settle(1);
        ClaimExpect(u, ticket, attA, TransferStatus::Refused);
        Leave(u);
        const uint32_t l = Connect(net::IngressSecurity::FrontendTlsAttested);
        Login(l, "stayu", false);
        CHECK(Player(l) != nullptr);
        ClaimExpect(l, ticket, attA, TransferStatus::Refused);
        Leave(l);
        CHECK(TicketState(db, tid) == int(persist::TransferState::Issued));
    }
    // Invalid: an unknown ticket.
    {
        const uint32_t s = Connect(net::IngressSecurity::FrontendTlsAttested);
        P::Settle(1);
        std::array<uint8_t, 32> bogus{};
        bogus.fill(0x5c);
        ClaimExpect(s, bogus, attA, TransferStatus::Invalid);
        // One admission per session: a second claim here is refused even with the real ticket.
        ClaimExpect(s, ticket, attB, TransferStatus::Refused);
        Leave(s);
        CHECK(TicketState(db, tid) == int(persist::TransferState::Issued));
    }
    // Happy path with replay / second attempt / other socket.
    {
        const uint32_t t1 = Connect(net::IngressSecurity::FrontendTlsAttested);
        P::Settle(1);
        Results c1 = ClaimExpect(t1, ticket, attA, TransferStatus::Claimed);
        if (!c1.r.empty()) {
            CHECK(std::memcmp(c1.r[0].transferId, tid.data(), 16) == 0);
            CHECK(c1.r[0].sessionId == t1);
        }
        CHECK(TicketState(db, tid) == int(persist::TransferState::Claimed));
        CHECK(!Player(t1));
        // Replay on the same socket: the cached Claimed, same session id, no second session.
        Results c2 = ClaimExpect(t1, ticket, attA, TransferStatus::Claimed);
        if (!c2.r.empty()) CHECK(c2.r[0].sessionId == t1 && std::memcmp(c2.r[0].transferId, tid.data(), 16) == 0);
        CHECK(!Player(t1) && P::Slots() == 1);
        // A second attempt on the same socket: refused (the claim stays).
        ClaimExpect(t1, ticket, attB, TransferStatus::Refused);
        // Another socket with the same ticket (any attempt): refused, no DB call, nothing changes.
        const uint32_t t2 = Connect(net::IngressSecurity::FrontendTlsAttested);
        P::Settle(1);
        ClaimExpect(t2, ticket, attA, TransferStatus::Refused);
        const uint32_t t2b = Connect(net::IngressSecurity::FrontendTlsAttested);
        P::Settle(1);
        ClaimExpect(t2b, ticket, attC, TransferStatus::Refused);
        Leave(t2b);
        // Finalize from a session that claimed nothing: refused.
        {
            const size_t mk = g_net.Mark();
            Finalize(t2, tid, attA);
            P::Settle();
            Results r = ResultsSince(mk, t2);
            CHECK(r.r.size() == 1 && !r.r.empty() && Is(r.r[0], TransferStatus::Refused, attA));
        }
        CHECK(TicketState(db, tid) == int(persist::TransferState::Claimed) && !Player(t2));
        // The claimed slot reserves the account and character: a normal login on another socket is refused.
        {
            const uint32_t n = Connect(net::IngressSecurity::FrontendTlsAttested);
            const size_t mk = g_net.Mark();
            Login(n, "alice", false);
            int ok = 0, fail = 0;
            for (const auto& e : g_net.Since(mk))
                if (e.session == n && e.type == PacketType::S2C_LoginResult && e.payload.size() == sizeof(S2C_LoginResult)) {
                    S2C_LoginResult lr;
                    std::memcpy(&lr, e.payload.data(), sizeof(lr));
                    (lr.success ? ok : fail)++;
                }
            CHECK(ok == 0 && fail == 1 && !Player(n));
            Leave(n);
            CHECK(TicketState(db, tid) == int(persist::TransferState::Claimed));
        }
        // Finalize on the claimed session: world entry like a normal select, then Complete.
        {
            const size_t mk = g_net.Mark();
            Finalize(t1, tid, attA);
            P::Settle();
            Results r = ResultsSince(mk, t1);
            CHECK(r.r.size() == 1 && !r.r.empty() && Is(r.r[0], TransferStatus::Complete, attA));
            if (!r.r.empty()) CHECK(r.r[0].sessionId == t1 && std::memcmp(r.r[0].transferId, tid.data(), 16) == 0);
            int createdAt = -1, completeAt = -1;
            for (size_t i = 0; i < r.order.size(); i++) {
                if (r.order[i] == PacketType::S2C_CharacterCreated && createdAt < 0) createdAt = (int)i;
                if (r.order[i] == PacketType::S2C_TransferResult) completeAt = (int)i;
            }
            // Agreed order: 1038 Complete is the first packet; every world-entry packet follows it.
            CHECK(createdAt >= 0 && completeAt == 0 && createdAt > completeAt && !r.closed);
        }
        CHECK(Player(t1) && Player(t1)->characterCreated && CharOf(t1) == alice && P::InAoi(t1));
        CHECK(Player(t1) && Player(t1)->x == 5.f && Player(t1)->y == 6.f);
        CHECK(TicketState(db, tid) == int(persist::TransferState::Finalized));
        CHECK(SideAcquire(db, alice) == persist::Error::LeaseHeld);   // the target owns the character lease
        CHECK(LeaseBoot(db, alice) == (int64_t)kTargetBoot);
        // A fenced release with any other epoch touches nothing.
        {
            const uint64_t ep = P::LeaseEpochOf(alice);
            CHECK(ep != 0 && P::ReleaseFenced(alice, ep + 7));
            P::Settle();
            CHECK(P::LeaseEpochOf(alice) == ep && SideAcquire(db, alice) == persist::Error::LeaseHeld);
        }
        CHECK(P::Slots() == 0);
        // The ticket is spent: a fresh socket gets Consumed from the DB.
        const uint32_t t3 = Connect(net::IngressSecurity::FrontendTlsAttested);
        P::Settle(1);
        ClaimExpect(t3, ticket, attD, TransferStatus::Consumed);
        // Motion v1 caps after entry (as after a normal select): S2C1030 MotionReady.
        {
            const size_t mk = g_net.Mark();
            P::net().Inject(t1, PacketType::C2S_MotionCapabilities, C2S_MotionCapabilities{ mmo::motion::ProtocolVersion });
            P::Settle(1);
            int ready = 0;
            for (const auto& e : g_net.Since(mk)) if (e.session == t1 && e.type == PacketType::S2C_MotionReady) ready++;
            CHECK(ready == 1);
        }
        // In-game movement works on the transferred session (legacy move: Motion sessions move via MoveInput).
        P::Unmotion(t1);
        platform::SleepMs(120);
        C2S_Move m{};
        m.x = 5.5f;
        m.y = 6.f;
        P::net().Inject(t1, PacketType::C2S_Move, m);
        P::Settle(1);
        CHECK(Player(t1) && Player(t1)->x > 5.f);
        Leave(t1);
        Leave(t2);
        Leave(t3);
        CHECK(SideAcquire(db, alice) == persist::Error::Ok);  // normal logout released it
    }
    // Expired: a store-issued ticket with a 1 ms lifetime.
    {
        SideTicket st;
        CHECK(SideIssue(db, CharByLogin(db, "expu"), 1, st));
        platform::SleepMs(30);
        const uint32_t s = Connect(net::IngressSecurity::FrontendTlsAttested);
        P::Settle(1);
        ClaimExpect(s, st.secret, attA, TransferStatus::Expired);
        Leave(s);
    }
    // Consumed: claimed earlier by another attempt (another node).
    {
        SideTicket st;
        const int64_t cid = CharByLogin(db, "conu");
        CHECK(SideIssue(db, cid, 60000, st));
        {
            auto side = Side(db);
            persist::TransferClaim cl;
            const persist::crypto::Bytes h = persist::crypto::Sha256(st.secret.data(), 32);
            std::memcpy(cl.ticketHash.data(), h.data(), 32);
            cl.clientAttempt.fill(0x33);
            cl.destination = { core::world::kWorldId, 2, core::world::kRegionId };
            CHECK(side && side->ClaimTransferTicket(cl, store::NodeIdentity{ 3, 33 }, 30000).ok());
        }
        const uint32_t s = Connect(net::IngressSecurity::FrontendTlsAttested);
        P::Settle(1);
        ClaimExpect(s, st.secret, attA, TransferStatus::Consumed);
        Leave(s);
    }
    // LeaseHeld -> RetryLater (500..2000 ms); the same attempt on the same socket then claims and finalizes.
    {
        SideTicket st;
        const int64_t cid = CharByLogin(db, "heldu");
        CHECK(SideIssue(db, cid, 60000, st));
        CHECK(Sql(db, "UPDATE character_leases SET owner_node=4, owner_boot=4, expires_db_ms=9000000000000000 WHERE character_id=" + std::to_string(cid)));
        const uint32_t s = Connect(net::IngressSecurity::FrontendTlsAttested);
        P::Settle(1);
        Results r = ClaimExpect(s, st.secret, attA, TransferStatus::RetryLater);
        if (!r.r.empty()) CHECK(r.r[0].retryAfterMs >= 500 && r.r[0].retryAfterMs <= 2000);
        CHECK(Sql(db, "UPDATE character_leases SET expires_db_ms=0 WHERE character_id=" + std::to_string(cid)));
        Results c = ClaimExpect(s, st.secret, attA, TransferStatus::Claimed);
        const size_t mk = g_net.Mark();
        Finalize(s, st.id, attA);
        P::Settle();
        Results f = ResultsSince(mk, s);
        CHECK(f.r.size() == 1 && !f.r.empty() && Is(f.r[0], TransferStatus::Complete, attA));
        CHECK(Player(s) && Player(s)->characterCreated && CharOf(s) == cid);
        Leave(s);
        // The packets after Complete are exactly those of a normal select of the same character on this map.
        const uint32_t n = Connect(net::IngressSecurity::FrontendTlsAttested);
        Login(n, "heldu", false);
        const size_t mk2 = g_net.Mark();
        Select(n, "Heldu");
        Results sel = ResultsSince(mk2, n);
        CHECK(!f.order.empty() && f.order[0] == PacketType::S2C_TransferResult);
        std::vector<PacketType> afterComplete(f.order.begin() + (f.order.empty() ? 0 : 1), f.order.end());
        CHECK(!sel.order.empty() && afterComplete == sel.order);
        CHECK(Player(n) && Player(n)->characterCreated);
        Leave(n);
    }
    // Every mapping, including Io (no store fault injection here: checked on the mapping itself).
    CHECK(P::StatusOf(persist::Error::Io) == TransferStatus::RetryLater);
    CHECK(P::StatusOf(persist::Error::LeaseHeld) == TransferStatus::RetryLater);
    CHECK(P::StatusOf(persist::Error::TicketInvalid) == TransferStatus::Invalid);
    CHECK(P::StatusOf(persist::Error::TicketExpired) == TransferStatus::Expired);
    CHECK(P::StatusOf(persist::Error::TicketConsumed) == TransferStatus::Consumed);
    CHECK(P::StatusOf(persist::Error::Unregistered) == TransferStatus::Refused);
    CHECK(P::StatusOf(persist::Error::InvalidInput) == TransferStatus::Refused);
    // Finalize failure (the claimed lease was taken over): Refused, then the session closes; no player.
    {
        SideTicket st;
        const int64_t cid = CharByLogin(db, "finu");
        CHECK(SideIssue(db, cid, 60000, st));
        const uint32_t s = Connect(net::IngressSecurity::FrontendTlsAttested);
        P::Settle(1);
        ClaimExpect(s, st.secret, attA, TransferStatus::Claimed);
        CHECK(Sql(db, "UPDATE character_leases SET owner_node=5, owner_boot=5, epoch=epoch+1 WHERE character_id=" + std::to_string(cid)));
        const size_t mk = g_net.Mark();
        Finalize(s, st.id, attA);
        P::Settle(8);
        Results r = ResultsSince(mk, s);
        CHECK(r.r.size() == 1 && !r.r.empty() && Is(r.r[0], TransferStatus::Refused, attA));
        CHECK(r.closed && !Player(s) && !P::net().GetSession(s));
        CHECK(TicketState(db, st.id) == int(persist::TransferState::Claimed));
        CHECK(P::Slots() == 0);
        CHECK(LeaseBoot(db, cid) == 5 && SideAcquire(db, cid) == persist::Error::LeaseHeld);  // the other owner's lease stands
        CHECK(Sql(db, "UPDATE character_leases SET expires_db_ms=0 WHERE character_id=" + std::to_string(cid)));
    }
    // (Pre-world deadline: phase 4, with the short deadline.)
    // Disconnect between claim and finalize: the slot releases the lease once.
    {
        SideTicket st;
        const int64_t cid = CharByLogin(db, "dscu");
        CHECK(SideIssue(db, cid, 60000, st));
        const uint32_t s = Connect(net::IngressSecurity::FrontendTlsAttested);
        P::Settle(1);
        Claim(s, st.secret, attA);
        P::net().InjectDisconnect(s);  // the claim reply arrives after the session ended
        P::Settle(8);
        CHECK(P::Slots() == 0 && !Player(s));
        CHECK(SideAcquire(db, cid) == persist::Error::Ok);
    }
    // Race: a normal login/select of the claimed character on the same node. The Core reservation refuses a new
    // select; one already in flight is refused by the DAL (LeaseHeld, never a same-owner Keep of the claim epoch).
    {
        SideTicket st;
        const int64_t cid = CharByLogin(db, "racu");
        CHECK(SideIssue(db, cid, 60000, st));
        const uint32_t n = Connect(net::IngressSecurity::FrontendTlsAttested);
        Login(n, "racu", false);  // logged in before the claim: no reservation yet
        CHECK(Player(n) != nullptr);
        const uint32_t s = Connect(net::IngressSecurity::FrontendTlsAttested);
        P::Settle(1);
        ClaimExpect(s, st.secret, attA, TransferStatus::Claimed);
        // A normal select now is refused by the reservation...
        {
            const size_t mk = g_net.Mark();
            Select(n, "Racu");
            int e409 = 0;
            for (const auto& e : g_net.Since(mk))
                if (e.session == n && e.type == PacketType::S2C_Error && e.payload.size() == sizeof(S2C_Error)) {
                    S2C_Error er;
                    std::memcpy(&er, e.payload.data(), sizeof(er));
                    if (er.errorCode == 409) e409++;
                }
            CHECK(e409 == 1 && !Player(n)->characterCreated);
        }
        // ...and one that was already in flight is refused by the DAL (no same-owner Keep of a live claim lease).
        const uint64_t ep = P::LeaseEpochOf(cid);
        const size_t mk = g_net.Mark();
        P::RawSelect(n, "Racu");
        P::Settle(8);
        CHECK(Player(n) && !Player(n)->characterCreated);
        Results r = ResultsSince(mk, s);
        CHECK(r.r.empty() && !r.closed && P::Slots() == 1);   // the admission is untouched
        CHECK(P::LeaseEpochOf(cid) == ep && ep != 0);
        CHECK(TicketState(db, st.id) == int(persist::TransferState::Claimed));
        Leave(n);  // the other session ends: it never owned the lease, nothing is released
        CHECK(P::LeaseEpochOf(cid) == ep && SideAcquire(db, cid) == persist::Error::LeaseHeld);
        const size_t mk2 = g_net.Mark();
        Finalize(s, st.id, attA);
        P::Settle();
        Results f = ResultsSince(mk2, s);
        CHECK(!f.r.empty() && Is(f.r[0], TransferStatus::Complete, attA));
        CHECK(Player(s) && Player(s)->characterCreated && CharOf(s) == cid);
        Leave(s);
        CHECK(SideAcquire(db, cid) == persist::Error::Ok);
    }
    // WrongMapHint: capable session -> S2C1037 (map 1) right before the 421; a legacy session gets only the 421.
    for (int capable = 1; capable >= 0; capable--) {
        const uint32_t s = Connect(net::IngressSecurity::FrontendTlsAttested);
        Login(s, "stayu", false);
        if (capable) Capable(s);
        const size_t mk = g_net.Mark();
        Select(s, "Stayu");
        int hintAt = -1, errAt = -1, i = 0, hints = 0;
        for (const auto& e : g_net.Since(mk)) {
            if (e.session != s || e.kind != NetEvent::Kind::Packet) continue;
            if (e.type == PacketType::S2C_WrongMapHint) {
                hints++;
                hintAt = i;
                S2C_WrongMapHint h{};
                if (e.payload.size() == sizeof(h)) std::memcpy(&h, e.payload.data(), sizeof(h));
                CHECK(PortalRules::Valid(h) && h.world == core::world::kWorldId && h.map == 1 && h.region == core::world::kRegionId);
            }
            if (e.type == PacketType::S2C_Error) {
                S2C_Error er{};
                if (e.payload.size() == sizeof(er)) std::memcpy(&er, e.payload.data(), sizeof(er));
                if (er.errorCode == 421) errAt = i;
            }
            i++;
        }
        CHECK(errAt >= 0 && !(Player(s) && Player(s)->characterCreated));
        if (capable) CHECK(hints == 1 && errAt == hintAt + 1);
        else CHECK(hints == 0);
        Leave(s);
    }
    core::transfer::Wipe(ticket.data(), ticket.size());
}

// -------------------------------------------------- phase 3: target with portals disabled --------------------------
static void Phase3(const std::string& db)
{
    const uint32_t s = Connect(net::IngressSecurity::FrontendTlsAttested);
    P::Settle(1);
    std::array<uint8_t, 32> any{};
    any.fill(0x42);
    ClaimExpect(s, any, Attempt(9), TransferStatus::Refused);
    Leave(s);
}

// -------------------------------------------------- phase 4: pre-world deadline (short admission window) -----------
// Claimed, never finalized -> Refused + close, the claimed lease is released. No check relies on the machine being
// fast: the wait is measured from AFTER the claim was processed (the server's Begin happened before that point), so
// the deadline has certainly passed when the results are read. The "not early" part (exactly Claimed and the lease
// held before the deadline) only runs when the claim itself provably settled within half the window; otherwise it
// is reported as skipped, never as passed or failed.
static void Phase4(const std::string& db)
{
    SideTicket st;
    const int64_t cid = CharByLogin(db, "ddlu");
    CHECK(cid != 0 && SideIssue(db, cid, 60000, st));
    const auto attA = Attempt(1);
    const uint32_t s = Connect(net::IngressSecurity::FrontendTlsAttested);
    P::Settle(1);
    const size_t mk = g_net.Mark();
    const auto t0 = std::chrono::steady_clock::now();
    Claim(s, st.secret, attA);
    P::Settle();
    const auto t1 = std::chrono::steady_clock::now();
    const auto claimMs = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
    if (claimMs < int64_t(kShortAdmissionMs / 2)) {
        Results first = ResultsSince(mk, s);
        CHECK(first.r.size() == 1 && !first.r.empty() && Is(first.r[0], TransferStatus::Claimed, attA) && !first.closed);
        CHECK(SideAcquire(db, cid) == persist::Error::LeaseHeld);
    } else {
        std::printf("NOTE phase 4: claim took %lld ms (>= %llu): not-early check skipped\n", (long long)claimMs,
                    (unsigned long long)(kShortAdmissionMs / 2));
    }
    std::this_thread::sleep_until(t1 + std::chrono::milliseconds(kShortAdmissionMs + 200));
    P::Settle(8);
    Results all = ResultsSince(mk, s);
    CHECK(!all.r.empty() && Is(all.r.back(), TransferStatus::Refused, attA));
    CHECK(all.r.size() <= 2 && (all.r.size() == 1 || Is(all.r[0], TransferStatus::Claimed, attA)));
    CHECK(all.closed && !Player(s) && P::Slots() == 0);
    CHECK(SideAcquire(db, cid) == persist::Error::Ok);
}

static std::string ResultPath(const std::string& dir, int n) { return dir + "/gs_portal_wire_" + std::to_string(n) + ".result"; }

static int RunPhase(int n, const std::string& dir)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string db = dir + "/gameserver_portal_wire.db";
    const std::string src = dir + "/portal_wire_src.txt", dst = dir + "/portal_wire_dst.txt";
    const uint32_t map = n == 1 ? 1 : 2;
    if (!P::gs().Initialize(P::Opts(db, n == 1 ? src : dst, map, n != 3, n == 4 ? kShortAdmissionMs : kLongAdmissionMs))) { std::printf("FAIL phase %d: Initialize failed\n", n); return 1; }
    if (n == 1) Phase1(dir, db);
    else if (n == 2) Phase2(dir, db);
    else if (n == 3) Phase3(db);
    else Phase4(db);
    P::Shutdown();
    if (FILE* fp = std::fopen(ResultPath(dir, n).c_str(), "w")) { std::fprintf(fp, "%d %d\n", g_pass, g_fail); std::fclose(fp); }
    std::printf("phase %d: %d passed, %d failed\n", n, g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}

static int RunChild(const char* self, const std::string& dir, int n)
{
    std::remove(ResultPath(dir, n).c_str());
    std::string cmd = "\"" + std::string(self) + "\" \"" + dir + "\" " + std::to_string(n);
#ifdef _WIN32
    cmd = "\"" + cmd + "\"";
#endif
    return std::system(cmd.c_str());
}

int main(int argc, char** argv)
{
    if (argc < 2) { std::printf("usage: gameserver_portal_wire_tests <scratch dir> [phase]\n"); return 2; }
    const std::string dir = argv[1];
    if (argc >= 3) return RunPhase(std::atoi(argv[2]), dir);
    const std::string db = dir + "/gameserver_portal_wire.db";
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    std::remove(HandoffPath(dir).c_str());
    { std::ofstream f(dir + "/portal_wire_src.txt", std::ios::binary); f << kSourceTable; }
    { std::ofstream f(dir + "/portal_wire_dst.txt", std::ios::binary); f << kTargetTable; }
    int pass = 0, fail = 0;
    for (int n = 1; n <= 4; n++) {
        const int rc = RunChild(argv[0], dir, n);
        int p = 0, f = 0;
        bool have = false;
        if (FILE* fp = std::fopen(ResultPath(dir, n).c_str(), "r")) { have = std::fscanf(fp, "%d %d", &p, &f) == 2; std::fclose(fp); }
        if (!have || rc != 0) { std::printf("FAIL phase %d: no result / exit %d\n", n, rc); f++; }
        pass += p;
        fail += f;
    }
    std::remove(HandoffPath(dir).c_str());
    std::printf("gameserver_portal_wire_tests: %d checks passed, %d failed\n", pass, fail);
    return fail == 0 ? 0 : 1;
}
