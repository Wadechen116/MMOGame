// Lane outbox (2026-12-31, risk R-64): town Buy / Sell delivery outbox in the real GameServer (owner: Claude). Usage:
//   gameserver_outbox_tests <scratch dir> <Server/Data dir>
// Failure injection: testDropSnapshots makes SaveCharacter queue nothing, i.e. the process dies after transaction A
// (points + receipt + outbox row) and before transaction B (the legacy gold + inventory snapshot). Proves: the restart
// world entry delivers the item and the gold delta once; a crash during that replay replays again exactly once; later
// restarts deliver nothing; the normal path leaves no undelivered row; the in-memory mark list drains on the save ACK;
// the lost-reply retry of the replayed Buy answers Ok (item now in its slot) and charges nothing.
// (Harness copied from gameserver_town_store_tests.cpp.)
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
#include "../../Server/Network/DevFeatureIngress.h"  // also brings TownDevProfile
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
    bool ConfigureTownProfile(TownDevProfile::Profile) { return true; }  // the fake transport does no framing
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

#include "sqlite3.h"
#include <fstream>

using namespace mmo;
namespace tw = TownServicesWire;
namespace pt = mmo::persistence::town;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); std::fflush(stdout); } } while (0)

static std::string g_data;

struct GameServerTestPeer {
    static GameServer& gs() { return GameServer::GetInstance(); }
    static NetworkManager& net() { return NetworkManager::GetInstance(); }
    static GameServer::Options Opts(const std::string& db, bool town)
    {
        GameServer::Options o;
        o.allowUnpinnedCapsForTest = true;
        o.dbPath = db;
        o.kdfIterations = 1000;
        o.monsters = 0;
        o.seed = 11;
        o.nodeId = 1;
        o.bootId = 0x5a74;
        o.mapId = 3;
        o.mapSize = 200;
        o.netDevTownV1 = town;
        o.npcsPath = g_data + "/town_npcs.txt";
        o.townCatalogPath = g_data + "/item_catalog_town.txt";
        return o;
    }
    static bool InitTownOnly(const GameServer::Options& o)
    {
        gs().townProfile = o.netDevTownV1 ? TownDevProfile::Profile::DevelopmentTownV1 : TownDevProfile::Profile::Disabled;
        return gs().InitTown(o);
    }
    static void Settle(int rounds = 4)
    {
        for (int i = 0; i < rounds; i++) { gs().PumpIngress(); gs().persistence->Flush(); }
        gs().PumpIngress();
    }
    static int FailureCode() { return gs().startupFailureCode; }
    static void Abort() { gs().AbortStartup(); }
    static bool StoreOpen() { return gs().townItems.IsOpen() && gs().townDbConn != nullptr; }
    static pt::TownItemStore& Items() { return gs().townItems; }
    static uint64_t Ctx(uint32_t sid) { return gs().townSvc.OpenContext(sid); }
    static bool Wallet(uint32_t sid, mmo::town::Wallet& w) { return gs().townSvc.WalletOf(sid, w); }
    static uint64_t SlotUid(uint32_t sid, size_t slot) { return gs().townSvc.SlotUid(sid, slot); }
    static void Shutdown() { gs().ShutdownGracefully(); }
    static void DropSnapshots(bool on) { gs().testDropSnapshots = on; }
    static size_t Marks(int64_t ch) { auto it = gs().townOutboxMarks.find(ch); return it == gs().townOutboxMarks.end() ? 0 : it->second.size(); }
    static uint64_t Applied() { return gs().townOutboxStats.applied; }
};
using P = GameServerTestPeer;

static PlayerEntity* Player(uint32_t sid) { return PlayerManager::GetInstance().GetPlayer(sid); }
static int64_t CharOf(uint32_t sid) { return Player(sid) ? Player(sid)->characterDbId : 0; }
template <typename T>
static void Fill(T& field, const char* s) { mmo::platform::CopyStr(field, s); }

struct Ev { int kind; uint16_t type; std::vector<char> payload; };
static std::vector<Ev> Since(size_t mark, uint32_t sid)
{
    std::vector<Ev> out;
    for (auto& e : g_net.Since(mark))
        if (e.session == sid) out.push_back({ (int)e.kind, (uint16_t)e.type, e.payload });
    return out;
}
static std::vector<Ev> Send(uint32_t sid, uint16_t op, const std::vector<uint8_t>& body)
{
    const size_t mark = g_net.Mark();
    P::net().InjectRaw(sid, op, body.data(), body.size());
    P::Settle();
    return Since(mark, sid);
}
static const Ev* FindType(const std::vector<Ev>& v, uint16_t type)
{
    for (const Ev& e : v) if (e.kind == (int)NetEvent::Kind::Packet && e.type == type) return &e;
    return nullptr;
}
static tw::ServiceResult ResultOf(const std::vector<Ev>& ev)
{
    tw::ServiceResult r{};
    r.code = tw::ResultCode::NotFound;
    const Ev* e = FindType(ev, tw::kServiceResultOpcode);
    if (e) tw::Decode(e->payload.data(), e->payload.size(), r);
    return r;
}
// Register (ignored when it exists) + login + create-or-select the character.
static uint32_t Join(const char* user, uint32_t build = TownDevProfile::kClientBuild)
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
static void Drop(uint32_t sid) { P::net().InjectDisconnect(sid); P::Settle(8); }

template <class T, size_t N>
static std::vector<uint8_t> Enc(const T& v) { tw::Body<N> b{}; tw::Encode(v, b); return { b.begin(), b.end() }; }
static std::vector<uint8_t> InteractB(uint64_t req, uint32_t npc) { return Enc<tw::Interact, tw::kInteractSize>(tw::Interact{ req, npc }); }
static std::vector<uint8_t> BuyB(uint64_t req, uint32_t npc, uint64_t ctx, uint32_t item, uint32_t qty, TownItemRules::Currency c)
{ return Enc<tw::Buy, tw::kBuySize>(tw::Buy{ req, npc, ctx, item, qty, c }); }
static std::vector<uint8_t> SellB(uint64_t req, uint32_t npc, uint64_t ctx, uint8_t slot, uint64_t uid, uint32_t qty)
{ return Enc<tw::Sell, tw::kSellSize>(tw::Sell{ req, npc, ctx, slot, uid, qty, TownItemRules::Currency::Gold }); }
static uint64_t OpenNpc(uint32_t sid, uint32_t npc, uint64_t req, float x, float y)
{
    Player(sid)->x = x; Player(sid)->y = y;
    Send(sid, tw::kInteractOpcode, InteractB(req, npc));
    return P::Ctx(sid);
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
static bool RawExec(const std::string& db, const char* sql)
{
    sqlite3* h = nullptr;
    bool ok = sqlite3_open_v2(db.c_str(), &h, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK;
    if (ok) { sqlite3_busy_timeout(h, 5000); ok = sqlite3_exec(h, sql, nullptr, nullptr, nullptr) == SQLITE_OK; }
    sqlite3_close(h);
    return ok;
}
static void RemoveDb(const std::string& db) { for (const char* s : { "", "-wal", "-shm" }) std::remove((db + s).c_str()); }
static const char* kTownTables = "SELECT count(*) FROM sqlite_master WHERE name IN "
                                 "('mmo_town_items_meta','town_wallets','town_op_receipts')";

static int Slot(uint32_t sid, uint32_t item)
{
    for (int i = 0; i < MAX_INVENTORY_SLOTS; i++)
        if (Player(sid)->inventory[i].itemId == item) return i;
    return -1;
}
static int CountItem(uint32_t sid, uint32_t item)
{
    int n = 0;
    for (int i = 0; i < MAX_INVENTORY_SLOTS; i++)
        if (Player(sid)->inventory[i].itemId == item) n += (int)Player(sid)->inventory[i].quantity;
    return n;
}

int main(int argc, char** argv)
{
    if (argc < 3) { std::printf("usage: gameserver_outbox_tests <scratch dir> <Server/Data dir>\n"); return 2; }
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string dir = std::string(argv[1]) + "/outbox_gs";
    std::filesystem::create_directories(dir);
    g_data = argv[2];
    const std::string db = dir + "/outbox.db";
    RemoveDb(db);
    int64_t ch = 0;

    // ---- 1. normal path: Buy -> snapshot ACK marks the row, mark list drains ----
    {
        if (!P::gs().Initialize(P::Opts(db, true))) { std::printf("FAIL: Initialize\n"); return 1; }
        uint32_t a = Join("obxbuyer");
        ch = CharOf(a);
        CHECK(ch > 0);
        Drop(a);
        P::Shutdown();
        CHECK(RawExec(db, "UPDATE characters SET gold = 500 WHERE name = 'obxbuyer'"));
        CHECK(RawExec(db, "DELETE FROM inventory"));
    }
    {
        if (!P::gs().Initialize(P::Opts(db, true))) { std::printf("FAIL: Initialize 1b\n"); return 1; }
        CHECK(P::Items().SaveWallet((uint64_t)ch, pt::Wallet{ 0, 1000 }) == pt::TwStatus::Ok);
        const uint32_t a = Join("obxbuyer");
        CHECK(CharOf(a) == ch && Player(a)->gold == 500);
        const uint64_t ctx = OpenNpc(a, 1001, 1, 40, 40);
        CHECK(ctx != 0);
        auto ev = Send(a, tw::kBuyOpcode, BuyB(10, 1001, ctx, 2001, 1, TownItemRules::Currency::Gold));
        CHECK(ResultOf(ev).code == tw::ResultCode::Ok && Player(a)->gold == 380);
        P::Settle(8);
        CHECK(RawCount(db, "SELECT count(*) FROM town_outbox") == 1);
        CHECK(RawCount(db, "SELECT count(*) FROM town_outbox WHERE delivered = 0") == 0);
        CHECK(P::Marks(ch) == 0);
        Drop(a);
        P::Shutdown();
    }

    // ---- 2. crash after A, before B: Buy (gold) + Buy (points) committed, no snapshot durable ----
    {
        if (!P::gs().Initialize(P::Opts(db, true))) { std::printf("FAIL: Initialize 2\n"); return 1; }
        const uint32_t a = Join("obxbuyer");
        CHECK(Player(a)->gold == 380 && CountItem(a, 2001) == 1);
        P::DropSnapshots(true);
        uint64_t ctx = OpenNpc(a, 1001, 2, 40, 40);
        auto ev = Send(a, tw::kBuyOpcode, BuyB(20, 1001, ctx, 2001, 1, TownItemRules::Currency::Gold));
        CHECK(ResultOf(ev).code == tw::ResultCode::Ok && Player(a)->gold == 260);
        ctx = OpenNpc(a, 1003, 3, 60, 40);
        ev = Send(a, tw::kBuyOpcode, BuyB(21, 1003, ctx, 2201, 1, TownItemRules::Currency::Points));
        CHECK(ResultOf(ev).code == tw::ResultCode::Ok);
        CHECK(RawCount(db, "SELECT count(*) FROM town_outbox WHERE delivered = 0") == 2);
        CHECK(P::Marks(ch) == 2);
        Drop(a);
        P::Shutdown();  // models the crash: the logout snapshot is dropped too
        P::DropSnapshots(false);
        CHECK(RawCount(db, "SELECT gold FROM characters WHERE name = 'obxbuyer'") == 380);  // B never landed
        CHECK(RawCount(db, "SELECT count(*) FROM town_wallets WHERE points = 700") == 1);     // A did
    }

    // ---- 3. restart, crash again during the replay (its snapshot never durable) ----
    {
        if (!P::gs().Initialize(P::Opts(db, true))) { std::printf("FAIL: Initialize 3\n"); return 1; }
        P::DropSnapshots(true);
        const uint32_t a = Join("obxbuyer");
        CHECK(Player(a)->gold == 260 && CountItem(a, 2001) == 2 && CountItem(a, 2201) == 1);  // replayed in memory
        CHECK(P::Marks(ch) == 2);
        Drop(a);
        P::Shutdown();
        P::DropSnapshots(false);
        CHECK(RawCount(db, "SELECT count(*) FROM town_outbox WHERE delivered = 0") == 2);
        CHECK(RawCount(db, "SELECT gold FROM characters WHERE name = 'obxbuyer'") == 380);
    }

    // ---- 4. restart: replay once, snapshot ACKed, rows marked; the lost-reply retry answers Ok, charges nothing ----
    {
        if (!P::gs().Initialize(P::Opts(db, true))) { std::printf("FAIL: Initialize 4\n"); return 1; }
        const uint64_t before = P::Applied();
        const uint32_t a = Join("obxbuyer");
        CHECK(P::Applied() - before == 2);
        CHECK(Player(a)->gold == 260 && CountItem(a, 2001) == 2 && CountItem(a, 2201) == 1);
        P::Settle(8);
        CHECK(RawCount(db, "SELECT count(*) FROM town_outbox WHERE delivered = 0") == 0);
        CHECK(P::Marks(ch) == 0);
        CHECK(RawCount(db, "SELECT gold FROM characters WHERE name = 'obxbuyer'") == 260);
        const uint64_t ctx = OpenNpc(a, 1001, 4, 40, 40);
        const auto ev = Send(a, tw::kBuyOpcode, BuyB(20, 1001, ctx, 2001, 1, TownItemRules::Currency::Gold));
        CHECK(ResultOf(ev).code == tw::ResultCode::Ok && Player(a)->gold == 260 && CountItem(a, 2001) == 2);
        mmo::town::Wallet w;
        CHECK(P::Wallet(a, w) && w.points == 700);
        Drop(a);
        P::Shutdown();
    }

    // ---- 5. restarts 2 and 3: nothing delivered again ----
    for (int round = 0; round < 2; ++round) {
        if (!P::gs().Initialize(P::Opts(db, true))) { std::printf("FAIL: Initialize 5\n"); return 1; }
        const uint64_t before = P::Applied();
        const uint32_t a = Join("obxbuyer");
        CHECK(P::Applied() == before);
        CHECK(Player(a)->gold == 260 && CountItem(a, 2001) == 2 && CountItem(a, 2201) == 1);
        CHECK(P::Marks(ch) == 0);
        Drop(a);
        P::Shutdown();
    }

    // ---- 6. Sell crash: A only, restart credits the gold once and removes the item ----
    {
        if (!P::gs().Initialize(P::Opts(db, true))) { std::printf("FAIL: Initialize 6\n"); return 1; }
        const uint32_t a = Join("obxbuyer");
        P::DropSnapshots(true);
        const int s = Slot(a, 2001);
        CHECK(s >= 0);
        const uint64_t ctx = OpenNpc(a, 1001, 5, 40, 40);
        const uint32_t g0 = Player(a)->gold;
        if (s >= 0) {
            const auto ev = Send(a, tw::kSellOpcode, SellB(30, 1001, ctx, (uint8_t)s, P::SlotUid(a, (size_t)s), 1));
            CHECK(ResultOf(ev).code == tw::ResultCode::Ok && Player(a)->gold > g0);
        }
        const uint32_t g1 = Player(a)->gold;
        Drop(a);
        P::Shutdown();
        P::DropSnapshots(false);
        if (!P::gs().Initialize(P::Opts(db, true))) { std::printf("FAIL: Initialize 6b\n"); return 1; }
        const uint32_t b = Join("obxbuyer");
        CHECK(Player(b)->gold == g1 && CountItem(b, 2001) == 1);
        P::Settle(8);
        Drop(b);
        P::Shutdown();
        if (!P::gs().Initialize(P::Opts(db, true))) { std::printf("FAIL: Initialize 6c\n"); return 1; }
        const uint32_t c = Join("obxbuyer");
        CHECK(Player(c)->gold == g1 && CountItem(c, 2001) == 1 && CountItem(c, 2201) == 1);
        Drop(c);
        P::Shutdown();
        CHECK(RawCount(db, "SELECT count(*) FROM town_outbox WHERE delivered = 0") == 0);
        CHECK(RawCount(db, "SELECT count(*) FROM town_outbox") == 4);
    }

    RemoveDb(db);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::printf("gameserver_outbox_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
