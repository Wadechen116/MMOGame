// Map portals through the real GameServer (SQLite, leases on, fake transport). Usage: gameserver_portal_tests <dir> [phase]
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

#include <filesystem>
#include <fstream>

using namespace mmo;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); std::fflush(stdout); } } while (0)

// Hook observations (the secret is only checked for being nonzero, never kept).
struct HookCall { uint32_t sid; persist::TransferId id; persist::TransferDestination dest; float x, y; bool secretNonZero; };
static std::vector<HookCall> g_hooks;
static std::vector<uint32_t> g_partyAtHook;  // PartyCore::PartyOf(the hooked character) when the hook runs

// Portal 1 on map 1: [40.2, 42) x [39, 41) -> world 7, map 2, region 9, spawn (5, 6).
static const char* kTable =
    "# test portals\n"
    "portal 1 1 40.2 39 42 41 -> 7 2 9 5 6\n"
    "portal 2 1 60 60 62 62 -> 7 2 9 7 7 500\n";

struct GameServerTestPeer {
    static GameServer& gs() { return GameServer::GetInstance(); }
    static NetworkManager& net() { return NetworkManager::GetInstance(); }
    static GameServer::Options Opts(const std::string& db, const std::string& table, bool enabled)
    {
        GameServer::Options o;
        o.allowUnpinnedCapsForTest = true;  // suites exercise non-release capability versions
        o.dbPath = db;
        o.kdfIterations = 1000;
        o.monsters = 0;
        o.seed = 7;
        o.nodeId = 1;
        o.bootId = 0x5678;
        o.mapId = 1;
        o.portalTablePath = table;
        o.portalsEnabled = enabled;
        o.testOnTransferTicketReady = [](uint32_t sid, const core::transfer::TransferHandoff& h) {
            g_hooks.push_back({ sid, h.transferId, h.destination, h.x, h.y, !core::transfer::IsZero(h.secret) });
            auto* hp = PlayerManager::GetInstance().GetPlayer(sid);
            g_partyAtHook.push_back(hp ? GameServer::GetInstance().PartiesForTest().PartyOf(hp->characterDbId) : 0xFFFFFFFFu);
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
    static void Pump() { gs().PumpIngress(); }
    static void SaveNow(uint32_t sid) { if (auto* p = PlayerManager::GetInstance().GetPlayer(sid)) gs().saves->Save(gs().ToRecord(*p)); }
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
    static bool Frozen(uint32_t sid) { return gs().portalFrozen.count(sid) != 0; }
    static bool Committed(uint32_t sid) { return gs().portalCommitted.count(sid) != 0; }
    static size_t Runs() { return gs().portalRuns.size(); }
    static size_t Actors() { return gs().portalActors.Size(); }
    static size_t Orphans() { return gs().portalOrphans.size(); }
    static size_t FrozenCount() { return gs().portalFrozen.size(); }
    static uint64_t IngressRefused() { return gs().portalStats.ingressRefused; }
    static uint64_t Started() { return gs().portalStats.started; }
    static uint64_t Orphaned() { return gs().portalStats.orphaned; }
    static bool InAoi(uint32_t sid) { return gs().aoi.CellOfKey(core::MakeKey(core::EntityKind::Player, sid)) >= 0; }
};
using P = GameServerTestPeer;

static PlayerEntity* Player(uint32_t sid) { return PlayerManager::GetInstance().GetPlayer(sid); }

// capable: C2S32 PortalCapabilities v1 after login (before the select). Without it no ticket is ever issued.
static uint32_t Join(const char* user, const char* charName, net::IngressSecurity ingress, bool capable = true)
{
    const uint32_t sid = P::net().Connect();
    P::net().GetSession(sid)->ingress = ingress;
    C2S_Register reg{};
    platform::CopyStr(reg.username, user);
    platform::CopyStr(reg.password, "password1");
    P::net().Inject(sid, PacketType::C2S_Register, reg);
    P::Settle();
    C2S_Login login{};
    platform::CopyStr(login.username, user);
    platform::CopyStr(login.password, "password1");
    P::net().Inject(sid, PacketType::C2S_Login, login);
    P::Settle();
    if (capable) {
        C2S_PortalCapabilities cap{ PortalRules::Version };
        P::net().Inject(sid, PacketType::C2S_PortalCapabilities, cap);
    }
    C2S_CreateCharacter cc{};
    platform::CopyStr(cc.name, charName);
    cc.characterClass = (uint8_t)CharacterClass::Warrior;
    P::net().Inject(sid, PacketType::C2S_CreateCharacter, cc);
    P::Settle();
    return sid;
}

// Legacy move from just outside portal 1 into it (committed by HandleMove, checked at the simulation tick).
static void WalkIn(uint32_t sid)
{
    P::Place(sid, 40.0f, 40.0f);
    platform::SleepMs(120);
    C2S_Move m{};
    m.x = 40.5f;
    m.y = 40.0f;
    m.direction = 1;
    P::net().Inject(sid, PacketType::C2S_Move, m);
}
static void MoveTo(uint32_t sid, float x, float y)
{
    C2S_Move m{};
    m.x = x;
    m.y = y;
    P::net().Inject(sid, PacketType::C2S_Move, m);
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
static int TicketRows(const std::string& db, int64_t cid)
{
    sqlite3* h = nullptr;
    int n = -1;
    if (sqlite3_open_v2(db.c_str(), &h, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK) {
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(h, "SELECT COUNT(*) FROM transfer_tickets WHERE character_id = ?", -1, &st, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(st, 1, cid);
            if (sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int(st, 0);
        }
        sqlite3_finalize(st);
    }
    sqlite3_close(h);
    return n;
}
static int64_t CharOf(uint32_t sid) { return Player(sid) ? Player(sid)->characterDbId : 0; }

// Walks in and runs ticks / pumps; nothing may happen (disabled or not attested).
static void ExpectNothing(const std::string& db, uint32_t sid)
{
    const int64_t cid = CharOf(sid);
    CHECK(cid != 0);
    const size_t hooks = g_hooks.size();
    WalkIn(sid);
    P::Settle(1);
    CHECK(Player(sid) && Player(sid)->x > 40.2f && Player(sid)->x < 42.f);  // inside the rect
    P::Tick();
    P::Settle();
    P::Tick();
    P::Settle();
    CHECK(g_hooks.size() == hooks);
    CHECK(!P::Frozen(sid) && !P::Committed(sid));
    CHECK(P::Runs() == 0 && P::Actors() == 0 && P::Orphans() == 0);
    CHECK(TicketRows(db, cid) == 0);
    CHECK(DbMap(db, cid) == 1);
    CHECK(SideAcquire(db, cid) == persist::Error::LeaseHeld);  // still owned here
    // Still free to move.
    platform::SleepMs(120);
    MoveTo(sid, 39.5f, 40.f);
    P::Settle(1);
    CHECK(Player(sid) && Player(sid)->x < 40.5f);
}

// Phase 1: table loaded, portals disabled. An attested session walking in triggers nothing.
static void Phase1(const std::string& db)
{
    const uint32_t a = Join("dave", "Dave", net::IngressSecurity::FrontendTlsAttested);
    ExpectNothing(db, a);
    CHECK(P::Started() == 0 && P::IngressRefused() == 0);
    P::net().InjectDisconnect(a);
    P::Settle(8);
}

// Phase 2: portals enabled.
static void Phase2(const std::string& db)
{
    // (a) Plaintext and Unknown ingress: nothing happens.
    const uint32_t pl = Join("paula", "Paula", net::IngressSecurity::Plaintext);
    ExpectNothing(db, pl);
    CHECK(P::IngressRefused() >= 1);
    const uint32_t un = Join("uma", "Uma", net::IngressSecurity::Unknown);
    ExpectNothing(db, un);
    CHECK(P::Started() == 0);

    // (b) Attested: ticket issued, hook called once, frozen, row exists, lease released. Retry storm: one ticket.
    const uint32_t a = Join("alice", "Alice", net::IngressSecurity::FrontendTlsAttested);
    const int64_t alice = CharOf(a);
    CHECK(alice != 0);
    // Party (same-map): alice + uma. The portal exit removes alice before the hook; uma keeps a solo party.
    const int64_t uma = CharOf(un);
    CHECK(uma != 0);
    {
        auto& pc = P::gs().PartiesForTest();
        const auto inv = pc.Invite(alice, uma, (int64_t)platform::NowMs());
        CHECK(inv.result == core::party::Result::Ok);
        CHECK(pc.Accept(uma, inv.inviteId, (int64_t)platform::NowMs()).result == core::party::Result::Ok);
        CHECK(pc.PartyOf(alice) != 0 && pc.PartyOf(alice) == pc.PartyOf(uma));
    }
    g_partyAtHook.clear();
    g_hooks.clear();
    WalkIn(a);
    P::Settle(1);
    CHECK(Player(a) && Player(a)->x > 40.2f);
    // Min-level portal 2 does not fire for a level-1 character.
    P::Tick();
    CHECK(P::Frozen(a));
    CHECK(P::Started() == 1);
    // Storm: more moves inside the rect (and out of it) while frozen, more ticks: ignored.
    const float fx = Player(a)->x, fy = Player(a)->y;
    for (int i = 0; i < 20; i++) {
        MoveTo(a, 40.3f + 0.05f * (float)(i % 5), 40.f);
        P::Settle(1);
        P::Tick();
    }
    P::Settle();
    CHECK(g_hooks.size() == 1);
    CHECK(g_partyAtHook.size() == 1 && g_partyAtHook[0] == 0);  // out of the party when the handoff is delivered
    {
        auto& pc = P::gs().PartiesForTest();
        const auto up = pc.PartyOf(uma);
        CHECK(pc.PartyOf(alice) == 0 && up != 0 && pc.Members(up).size() == 1 && pc.Leader(up) == uma);
    }
    CHECK(Player(un) != nullptr);  // uma stays online on this map, leading a solo party
    if (!g_hooks.empty()) {
        const HookCall& h = g_hooks[0];
        CHECK(h.sid == a && h.secretNonZero);
        CHECK(h.dest.world == 7 && h.dest.map == 2 && h.dest.region == 9 && h.x == 5.f && h.y == 6.f);
        persist::TransferId zero{};
        CHECK(h.id != zero);
    }
    (void)fx; (void)fy;
    // The default hook sent exactly one S2C1036 MapTransfer (valid payload, the hook's transfer id) and then closed
    // the session (fake transport: no queue to drain), with no save and no lease release attempt.
    {
        int transfers = 0, closes = 0;
        for (const auto& e : g_net.Since(0)) {
            if (e.session != a) continue;
            if (e.kind == NetEvent::Kind::Disconnect) { closes++; continue; }
            if (e.type != PacketType::S2C_MapTransfer) continue;
            transfers++;
            CHECK(closes == 0);  // the transfer frame precedes the close
            CHECK(e.payload.size() == sizeof(S2C_MapTransfer));
            if (e.payload.size() == sizeof(S2C_MapTransfer) && !g_hooks.empty()) {
                S2C_MapTransfer m;
                std::memcpy(&m, e.payload.data(), sizeof(m));
                CHECK(PortalRules::Valid(m) && m.world == 7 && m.map == 2 && m.region == 9);
                CHECK(std::memcmp(m.transferId, g_hooks[0].id.data(), 16) == 0);
                CHECK(m.remainingMs > 0 && m.remainingMs <= persist::kTransferTicketTtlMs);
                std::memset(&m, 0, sizeof(m));
            }
        }
        CHECK(transfers == 1 && closes == 1);
    }
    CHECK(!Player(a) && !P::net().GetSession(a));
    CHECK(!P::Frozen(a) && !P::Committed(a) && P::FrozenCount() == 0);
    CHECK(P::Runs() == 0 && P::Actors() == 0 && P::Orphans() == 0);
    CHECK(TicketRows(db, alice) == 1);
    // More storm after the close (the session is gone): still one ticket, still one hook.
    for (int i = 0; i < 5; i++) { MoveTo(a, 40.6f, 40.f); P::Settle(1); P::Tick(); }
    P::Settle(8);
    CHECK(g_hooks.size() == 1 && TicketRows(db, alice) == 1);
    CHECK(DbMap(db, alice) == 2);
    CHECK(SideAcquire(db, alice) == persist::Error::Ok);  // released by the issue transaction (TTL is 30 s)

    // (c) Disconnect mid-issue: the reply arrives after the session ended -> orphan, secret wiped, no hook, no leak.
    const uint32_t b = Join("bob", "Bob", net::IngressSecurity::FrontendTlsAttested);
    const int64_t bob = CharOf(b);
    CHECK(bob != 0);
    g_hooks.clear();
    WalkIn(b);
    P::Pump();  // the move only
    P::Tick();              // trigger + post (no pending save: issued at once)
    CHECK(P::Frozen(b) && P::Runs() == 1);
    P::net().InjectDisconnect(b);
    P::Pump();  // disconnect first (Update), then the issue reply (orphan)
    P::Settle(8);
    CHECK(g_hooks.empty());
    CHECK(P::Orphaned() == 1);
    CHECK(P::Runs() == 0 && P::Actors() == 0 && P::Orphans() == 0 && P::FrozenCount() == 0 && !P::Committed(b));
    CHECK(TicketRows(db, bob) == 1);  // committed by the issue transaction
    CHECK(DbMap(db, bob) == 2);
    CHECK(SideAcquire(db, bob) == persist::Error::Ok);  // lease released, nothing left behind
    // The account can sign in again (no unsafe-save block left); the character is on map 2 now -> 421 here.
    {
        const size_t mk = g_net.Mark();
        const uint32_t b2 = Join("bob", "Bob", net::IngressSecurity::FrontendTlsAttested);
        CHECK(!Player(b2) || !Player(b2)->characterCreated);
        // Capable session: S2C1037 WrongMapHint (this deployment's region of map 2) right before the 421.
        int hintAt = -1, errAt = -1, i = 0;
        for (const auto& e : g_net.Since(mk)) {
            if (e.session == b2 && e.kind == NetEvent::Kind::Packet && e.type == PacketType::S2C_WrongMapHint && hintAt < 0) {
                hintAt = i;
                S2C_WrongMapHint h{};
                if (e.payload.size() == sizeof(h)) std::memcpy(&h, e.payload.data(), sizeof(h));
                CHECK(PortalRules::Valid(h) && h.map == 2 && h.world == core::world::kWorldId && h.region == core::world::kRegionId);
            }
            if (e.session == b2 && e.kind == NetEvent::Kind::Packet && e.type == PacketType::S2C_Error && errAt < 0) {
                S2C_Error er{};
                if (e.payload.size() == sizeof(er)) std::memcpy(&er, e.payload.data(), sizeof(er));
                if (er.errorCode == 421) errAt = i;
            }
            i++;
        }
        CHECK(hintAt >= 0 && errAt == hintAt + 1);
        P::net().InjectDisconnect(b2);
        P::Settle(8);
    }

    // (d) Disconnect while Requested (before the issue is posted): no ticket, normal logout save + release.
    const uint32_t c = Join("carl", "Carl", net::IngressSecurity::FrontendTlsAttested);
    const int64_t carl = CharOf(c);
    WalkIn(c);
    P::Pump();
    P::SaveNow(c);  // a pending save keeps the run in Requested
    P::Tick();
    CHECK(P::Frozen(c) && P::Runs() == 1);
    P::net().InjectDisconnect(c);
    P::Settle(8);
    CHECK(P::Runs() == 0 && P::Actors() == 0 && P::Orphans() == 0 && P::FrozenCount() == 0);
    CHECK(TicketRows(db, carl) == 0 && DbMap(db, carl) == 1);
    CHECK(SideAcquire(db, carl) == persist::Error::Ok);

    P::net().InjectDisconnect(pl);
    P::net().InjectDisconnect(un);
    P::Settle(8);
}

// Phase 3: bad configuration -> Initialize fails with exit code 2, before any store is opened.
static void Phase3(const std::string& dir)
{
    const std::string db = dir + "/gameserver_portal_bad.db";
    const std::string bad = dir + "/portals_bad.txt";
    { std::ofstream f(bad, std::ios::binary); f << "portal 1 1 0 0 2 2 -> 7 2 9 1 1\nportal 1 1 4 4 6 6 -> 7 2 9 1 1 SECRETLINE\n"; }
    CHECK(!P::gs().Initialize(P::Opts(db, bad, true)));
    CHECK(P::gs().StartupFailureCode() == 2);
    CHECK(!P::gs().Initialize(P::Opts(db, "", true)));  // enabled without a table
    CHECK(P::gs().StartupFailureCode() == 2);
    CHECK(!P::gs().Initialize(P::Opts(db, dir + "/no-such-portals.txt", false)));  // unreadable table
    CHECK(P::gs().StartupFailureCode() == 2);
    CHECK(!std::filesystem::exists(db));
    std::remove(bad.c_str());
}

static std::string ResultPath(const std::string& dir, int n) { return dir + "/gs_portal_" + std::to_string(n) + ".result"; }

static int RunPhase(int n, const std::string& dir)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string db = dir + "/gameserver_portal.db";
    const std::string table = dir + "/gameserver_portals.txt";
    if (n == 3) Phase3(dir);
    else {
        if (!P::gs().Initialize(P::Opts(db, table, n == 2))) { std::printf("FAIL phase %d: Initialize failed\n", n); return 1; }
        if (n == 1) Phase1(db);
        else Phase2(db);
        P::Shutdown();
    }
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
    if (argc < 2) { std::printf("usage: gameserver_portal_tests <scratch dir> [phase]\n"); return 2; }
    const std::string dir = argv[1];
    if (argc >= 3) return RunPhase(std::atoi(argv[2]), dir);
    const std::string db = dir + "/gameserver_portal.db";
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    { std::ofstream f(dir + "/gameserver_portals.txt", std::ios::binary); f << kTable; }
    int pass = 0, fail = 0;
    for (int n = 1; n <= 3; n++) {
        const int rc = RunChild(argv[0], dir, n);
        int p = 0, f = 0;
        bool have = false;
        if (FILE* fp = std::fopen(ResultPath(dir, n).c_str(), "r")) { have = std::fscanf(fp, "%d %d", &p, &f) == 2; std::fclose(fp); }
        if (!have || rc != 0) { std::printf("FAIL phase %d: no result / exit %d\n", n, rc); f++; }
        pass += p;
        fail += f;
    }
    std::printf("gameserver_portal_tests: %d checks passed, %d failed\n", pass, fail);
    return fail == 0 ? 0 : 1;
}
