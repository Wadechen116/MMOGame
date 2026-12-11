// Party loot windows wired into GameServer (owner: Claude). Usage: gameserver_loot_tests <scratch dir>
// The kill captures owner = the killer's CharacterId and the killer's party at kill time; the world store refuses a
// pickup outside the windows through the existing refusal path (S2C_Error 409, item stays). Windows are shortened
// through GameServer::Options (lootOwnerMs / lootPublicMs) and measured on the real DB clock. Real GameServer +
// SQLite WorldStore, the in-process fake transport of gameserver_motion_tests (copied: each test file is a
// standalone executable).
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
#include "../../Server/Platform/Platform.h"

#include <atomic>
#include <chrono>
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

#include "sqlite3.h"

using namespace mmo;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); std::fflush(stdout); } } while (0)

static constexpr int64_t kOwnerMs = 4000, kPublicMs = 8000;  // shortened windows (defaults: 30 s / 60 s)
static constexpr uint32_t kDropItem = 12;                      // --fixture-drop-item: every kill drops this item

struct GameServerTestPeer {
    static GameServer& gs() { return GameServer::GetInstance(); }
    static NetworkManager& net() { return NetworkManager::GetInstance(); }
    static bool Start(const std::string& db)
    {
        GameServer::Options o;
        o.allowUnpinnedCapsForTest = true;  // suites exercise non-release capability versions
        o.dbPath = db;
        o.kdfIterations = 1000;
        o.monsters = 3;
        o.seed = 7;
        o.nodeId = 1;
        o.bootId = 0x4c4f;
        o.fixtureDropItem = kDropItem;
        o.lootOwnerMs = kOwnerMs;
        o.lootPublicMs = kPublicMs;
        return gs().Initialize(o);
    }
    static void Pump() { gs().PumpIngress(); }
    static void Settle(int rounds = 4)
    {
        for (int i = 0; i < rounds; i++) {
            Pump();
            gs().persistence->Flush();
            if (gs().worldSvc) gs().worldSvc->Flush();
        }
        Pump();
    }
    static void Shutdown() { gs().ShutdownGracefully(); }
    static bool HasWorld() { return gs().worldSvc != nullptr; }
    static mmo::core::party::PartyCore& Parties() { return gs().PartiesForTest(); }
    static void PlaceAt(uint32_t sid, float x, float y)
    {
        PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(sid);
        if (!p) return;
        p->x = x;
        p->y = y;
        gs().aoi.Upsert(mmo::core::MakeKey(mmo::core::EntityKind::Player, sid), x, y);
    }
};
using P = GameServerTestPeer;

static PlayerEntity* Player(uint32_t sid) { return PlayerManager::GetInstance().GetPlayer(sid); }
static int64_t CharOf(uint32_t sid) { return Player(sid) ? Player(sid)->characterDbId : 0; }

// Register (ignored if it exists) + login + create (or re-select) the character.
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
    cc.characterClass = 0;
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

static int Held(uint32_t sid)
{
    int n = 0;
    if (PlayerEntity* p = Player(sid))
        for (const auto& s : p->inventory) if (s.itemId == kDropItem) n += (int)s.quantity;
    return n;
}

static bool FormParty(uint32_t leader, uint32_t who)
{
    auto& pc = P::Parties();
    const int64_t now = (int64_t)mmo::platform::NowMs();
    if (pc.PartyOf(CharOf(leader)) == 0 && pc.Create(CharOf(leader)).result != mmo::core::party::Result::Ok) return false;
    const auto inv = pc.Invite(CharOf(leader), CharOf(who), now);
    if (inv.result != mmo::core::party::Result::Ok) return false;
    return pc.Accept(CharOf(who), inv.inviteId, now).result == mmo::core::party::Result::Ok;
}

// Kills monster `wire` with one legacy attack by `sid`; returns the wire id of the drop announced to the killer (0 = none).
static uint32_t Kill(uint32_t sid, uint32_t wire)
{
    MonsterEntity* m = MonsterManager::GetInstance().GetMonster(wire);
    PlayerEntity* p = Player(sid);
    if (!m || !p || !m->isAlive) return 0;
    P::PlaceAt(sid, m->x, m->y);
    p->lastAttackTime = 0;
    m->hp = 1;
    const size_t mk = g_net.Mark();
    C2S_Attack a{};
    a.targetId = wire;
    P::net().Inject(sid, PacketType::C2S_Attack, a);
    P::Settle();
    const auto drops = Of(g_net.Since(mk), sid, PacketType::S2C_ItemDrop);
    return drops.empty() ? 0 : As<S2C_ItemDrop>(drops.back()).itemEntityId;
}

struct PickResult { bool picked = false; bool refused = false; };
// Pickup by `sid` standing on the drop: picked = the item went to sid; refused = S2C_Error 409 to sid and no pickup.
static PickResult Pickup(uint32_t sid, uint32_t itemWire, float x, float y)
{
    P::PlaceAt(sid, x, y);
    const int before = Held(sid);
    const size_t mk = g_net.Mark();
    C2S_PickupItem pk{};
    pk.itemEntityId = itemWire;
    P::net().Inject(sid, PacketType::C2S_PickupItem, pk);
    P::Settle();
    const auto ev = g_net.Since(mk);
    PickResult r;
    r.picked = Held(sid) == before + 1;
    bool err409 = false;
    for (const auto& e : Of(ev, sid, PacketType::S2C_Error)) err409 = err409 || As<S2C_Error>(e).errorCode == 409;
    bool gone = false;
    for (const auto& e : ev)
        if (e.kind == NetEvent::Kind::Packet && e.type == PacketType::S2C_ItemPickup && As<S2C_ItemPickup>(e).itemEntityId == itemWire) gone = true;
    r.refused = err409 && !gone && Held(sid) == before;
    return r;
}

static int64_t DbScalar(const std::string& db, const std::string& sql)
{
    sqlite3* h = nullptr;
    int64_t v = INT64_MIN;
    if (sqlite3_open_v2(db.c_str(), &h, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK) {
        sqlite3_stmt* s = nullptr;
        if (sqlite3_prepare_v2(h, sql.c_str(), -1, &s, nullptr) == SQLITE_OK && sqlite3_step(s) == SQLITE_ROW) v = sqlite3_column_int64(s, 0);
        sqlite3_finalize(s);
    }
    sqlite3_close(h);
    return v;
}

static void SleepUntil(std::chrono::steady_clock::time_point t) { std::this_thread::sleep_until(t); }

static void Run(const std::string& db)
{
    CHECK(P::HasWorld());
    if (!P::HasWorld()) return;
    const uint32_t a = Join("lootkiller"), b = Join("lootmate"), c = Join("lootlate"), d = Join("lootstranger");
    CHECK(CharOf(a) > 0 && CharOf(b) > 0 && CharOf(c) > 0 && CharOf(d) > 0);
    CHECK(FormParty(a, b));

    // Kill 1 by A (party A+B). C joins the party only afterwards.
    const auto killed1 = std::chrono::steady_clock::now();
    const uint32_t w1 = Kill(a, 1);
    CHECK(w1 != 0);
    if (w1 == 0) return;
    CHECK(FormParty(a, c));
    CHECK(P::Parties().IsMember(P::Parties().PartyOf(CharOf(a)), CharOf(c)));
    MonsterEntity* m1 = MonsterManager::GetInstance().GetMonster(1);
    const float x1 = m1 ? m1->x : 0, y1 = m1 ? m1->y : 0;
    // The capture is durable: owner = A's CharacterId, eligible = {A, B} (never C, never a session or party id).
    CHECK(DbScalar(db, "SELECT loot_owner FROM world_ground_items WHERE taken_by=0 AND loot_owner<>0 ORDER BY entity_id LIMIT 1") == CharOf(a));
    CHECK(DbScalar(db, "SELECT COUNT(*) FROM world_ground_item_loot") == 2);
    CHECK(DbScalar(db, "SELECT COUNT(*) FROM world_ground_item_loot WHERE character_id=" + std::to_string(CharOf(b))) == 1);
    CHECK(DbScalar(db, "SELECT COUNT(*) FROM world_ground_item_loot WHERE character_id=" + std::to_string(CharOf(c))) == 0);
    CHECK(DbScalar(db, "SELECT loot_public_at_db_ms - loot_owner_until_db_ms FROM world_ground_items WHERE loot_owner<>0 LIMIT 1") ==
          kPublicMs - kOwnerMs);

    // Owner window: B (member), C (later joiner) and D (stranger) are refused through the existing path.
    {
        const auto rb = Pickup(b, w1, x1, y1), rc = Pickup(c, w1, x1, y1), rd = Pickup(d, w1, x1, y1);
        CHECK(std::chrono::steady_clock::now() < killed1 + std::chrono::milliseconds(kOwnerMs));  // still inside the window
        CHECK(rb.refused && !rb.picked);
        CHECK(rc.refused && !rc.picked);
        CHECK(rd.refused && !rd.picked);
    }
    // Party window: C (joined after the kill) and D still refused; B (captured member) gets it.
    SleepUntil(killed1 + std::chrono::milliseconds(kOwnerMs + 300));
    {
        const auto rc = Pickup(c, w1, x1, y1), rd = Pickup(d, w1, x1, y1);
        CHECK(std::chrono::steady_clock::now() < killed1 + std::chrono::milliseconds(kPublicMs));
        CHECK(rc.refused && rd.refused);
        const auto rb = Pickup(b, w1, x1, y1);
        CHECK(rb.picked && !rb.refused);
    }

    // Kill 2 by A, then A reconnects (new session, same CharacterId) and picks it up inside the owner window.
    const uint32_t w2 = Kill(a, 2);
    CHECK(w2 != 0);
    MonsterEntity* m2 = MonsterManager::GetInstance().GetMonster(2);
    const float x2 = m2 ? m2->x : 0, y2 = m2 ? m2->y : 0;
    const int64_t charA = CharOf(a);
    const auto killed2 = std::chrono::steady_clock::now();
    {
        const auto rd = Pickup(d, w2, x2, y2);
        CHECK(rd.refused);
    }
    P::net().InjectDisconnect(a);
    P::Settle();
    const uint32_t a2 = Join("lootkiller");
    CHECK(a2 != a && CharOf(a2) == charA);
    if (w2 != 0) {
        const auto ra = Pickup(a2, w2, x2, y2);
        CHECK(std::chrono::steady_clock::now() < killed2 + std::chrono::milliseconds(kOwnerMs));
        CHECK(ra.picked && !ra.refused);
    }

    // Kill 3 by B (now in A's party with C): stranger D is refused until publicAt, then anyone may take it.
    const auto killed3 = std::chrono::steady_clock::now();
    const uint32_t w3 = Kill(b, 3);
    CHECK(w3 != 0);
    MonsterEntity* m3 = MonsterManager::GetInstance().GetMonster(3);
    const float x3 = m3 ? m3->x : 0, y3 = m3 ? m3->y : 0;
    if (w3 != 0) {
        CHECK(Pickup(d, w3, x3, y3).refused);
        SleepUntil(killed3 + std::chrono::milliseconds(kPublicMs + 300));
        const auto rd = Pickup(d, w3, x3, y3);
        CHECK(rd.picked && !rd.refused);
    }
}

int main(int argc, char** argv)
{
    if (argc < 2) { std::printf("usage: gameserver_loot_tests <scratch dir>\n"); return 2; }
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string db = std::string(argv[1]) + "/gameserver_loot.db";
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    if (!P::Start(db)) { std::printf("FAIL: Initialize failed\n"); return 1; }
    Run(db);
    P::Shutdown();
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    std::printf("gameserver_loot_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 && g_pass > 0 ? 0 : 1;
}
