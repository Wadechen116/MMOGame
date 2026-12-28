// Party loot windows wired into GameServer (owner: Claude). Usage: gameserver_loot_tests <scratch dir>
// The kill captures owner = the killer's CharacterId and the killer's party at kill time; the world store refuses a
// pickup outside the windows (S2C_Error 409 "Not your loot yet", item stays). Shared window: killer + party. Windows are shortened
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
#include <limits>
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

static constexpr int64_t kOwnerMs = 0, kPublicMs = 4000;  // shortened shared window (defaults: 0 / 30 s)
static constexpr uint32_t kDropItem = 12;                      // --fixture-drop-item: every kill drops this item

struct GameServerTestPeer {
    static GameServer& gs() { return GameServer::GetInstance(); }
    static NetworkManager& net() { return NetworkManager::GetInstance(); }
    static bool Start(const std::string& db, int64_t publicMs = kPublicMs)
    {
        GameServer::Options o;
        o.allowUnpinnedCapsForTest = true;  // suites exercise non-release capability versions
        o.dbPath = db;
        o.kdfIterations = 1000;
        o.monsters = 11;  // kill 11 (R-36 reach) uses the last monster
        o.seed = 7;
        o.nodeId = 1;
        o.bootId = 0x4c4f;
        o.fixtureDropItem = kDropItem;
        o.lootOwnerMs = kOwnerMs;
        o.lootPublicMs = publicMs;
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
    // Pickup waiting queue seams: emulate a local loot gate that opens before the DB window (clock skew: BeginKill
    // earlier than the DB created_at) or a drop without a local gate (restored / evicted), and bound the queue.
    static void SkewLootGates(uint64_t by) { for (auto& kv : gs().localLootGates) kv.second.openMs -= by; }
    static void ForgetLootGates() { gs().localLootGates.clear(); gs().localLootGateOrder.clear(); }
    static bool OnGround(uint32_t wire) { return gs().groundItems.Find(wire) != nullptr; }
    static bool DropAt(uint32_t wire, float& x, float& y)
    {
        const auto* d = gs().groundItems.Find(wire);
        if (!d) return false;
        x = d->x;
        y = d->y;
        return true;
    }
    static bool PickupPending(uint32_t wire) { return gs().worldLedger && gs().worldLedger->PickupPending(wire); }
    static uint64_t WaitsTotal() { return gs().pickupWaitsTotal; }
    static void SetWaiterCap(size_t n) { gs().pickupWaiterCap = n; }
    static size_t Waiters() { size_t n = 0; for (const auto& kv : gs().pickupWaiters) n += kv.second.size(); return n; }
    static void Lifetime(int64_t publicMs)
    {
        CHECK(gs().lootPublicMs == publicMs);
        const uint64_t start = 1000, publicAt = start + uint64_t(publicMs);
        const uint64_t end = publicAt + uint64_t(ITEM_DESPAWN_TIME_MS);
        const auto wire = gs().groundItems.Spawn(kDropItem, 0.f, 0.f, start);
        CHECK(wire != 0);
        CHECK(gs().groundItems.InReach(wire, 0.f, 0.f, 1, 1.f, publicAt));
        CHECK(gs().groundItems.InReach(wire, 0.f, 0.f, 1, 1.f, end - 1));
        CHECK(gs().groundItems.Expire(end - 1).empty());
        CHECK(!gs().groundItems.InReach(wire, 0.f, 0.f, 1, 1.f, end));
        CHECK(gs().groundItems.Expire(end) == std::vector<uint32_t>{wire});
        CHECK(gs().groundItems.Expire(end + 1).empty());
        const auto next = gs().groundItems.Spawn(kDropItem, 0.f, 0.f, end + 1);
        CHECK(next > wire);
        gs().groundItems.SetLifetime(uint64_t(publicMs) + uint64_t(ITEM_DESPAWN_TIME_MS));
        CHECK(gs().groundItems.Find(next) != nullptr);
        CHECK(gs().groundItems.Remove(next));
        const auto last = gs().groundItems.Spawn(kDropItem, 0.f, 0.f, end + 1);
        CHECK(last > next);
        CHECK(gs().groundItems.Remove(last));
    }
    static inline bool shutDown = false;
    static void Shutdown() { if (!shutDown) gs().ShutdownGracefully(); shutDown = true; }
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

struct PickResult { bool picked = false; bool refused = false; bool notYours = false; };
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
    for (const auto& e : Of(ev, sid, PacketType::S2C_Error))
        if (As<S2C_Error>(e).errorCode == 409 && std::strncmp(As<S2C_Error>(e).message, kNotYourLootMessage, sizeof(S2C_Error::message)) == 0)
            r.notYours = r.refused;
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
    // Defaults carry the user decision: one 30 s window shared by the killer and its kill-time party.
    {
        const GameServer::Options def;
        CHECK(def.lootOwnerMs == 0 && def.lootPublicMs == 30000);
    }
    const uint32_t a = Join("lootkiller"), b = Join("lootmate"), c = Join("lootlate"), d = Join("lootstranger");
    CHECK(CharOf(a) > 0 && CharOf(b) > 0 && CharOf(c) > 0 && CharOf(d) > 0);
    CHECK(FormParty(a, b));

    // Kill 1 by A (party A+B). C joins the party only afterwards, B leaves it afterwards.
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
    CHECK(DbScalar(db, "SELECT loot_owner_until_db_ms - loot_created_db_ms FROM world_ground_items WHERE loot_owner<>0 LIMIT 1") == 0);
    CHECK(DbScalar(db, "SELECT loot_public_at_db_ms - loot_owner_until_db_ms FROM world_ground_items WHERE loot_owner<>0 LIMIT 1") ==
          kPublicMs);

    // Window: C (later joiner) and D (stranger) are refused with the distinct loot message; B, who LEFT the party
    // after the kill, is still eligible (snapshot) and gets it at once (no killer-only phase).
    {
        const auto rc = Pickup(c, w1, x1, y1), rd = Pickup(d, w1, x1, y1);
        CHECK(rc.refused && !rc.picked && rc.notYours);
        CHECK(rd.refused && !rd.picked && rd.notYours);
        CHECK(P::Parties().Leave(CharOf(b)).result == mmo::core::party::Result::Ok);
        CHECK(P::Parties().PartyOf(CharOf(b)) == 0);
        const auto rb = Pickup(b, w1, x1, y1);
        CHECK(std::chrono::steady_clock::now() < killed1 + std::chrono::milliseconds(kPublicMs));  // inside the window
        CHECK(rb.picked && !rb.refused);
    }

    // Kill 2 by A, then A goes offline and reconnects (new session, same CharacterId) and picks it up in the window.
    const uint32_t w2 = Kill(a, 2);
    CHECK(w2 != 0);
    MonsterEntity* m2 = MonsterManager::GetInstance().GetMonster(2);
    const float x2 = m2 ? m2->x : 0, y2 = m2 ? m2->y : 0;
    const int64_t charA = CharOf(a);
    const auto killed2 = std::chrono::steady_clock::now();
    {
        const auto rd = Pickup(d, w2, x2, y2);
        CHECK(rd.refused && rd.notYours);
    }
    P::net().InjectDisconnect(a);
    P::Settle();
    const uint32_t a2 = Join("lootkiller");
    CHECK(a2 != a && CharOf(a2) == charA);
    if (w2 != 0) {
        const auto ra = Pickup(a2, w2, x2, y2);
        CHECK(std::chrono::steady_clock::now() < killed2 + std::chrono::milliseconds(kPublicMs));
        CHECK(ra.picked && !ra.refused);
    }

    // Kill 3 by B, now partyless (solo): A (B's former partner) and D are refused until publicAt, then anyone.
    const auto killed3 = std::chrono::steady_clock::now();
    const uint32_t w3 = Kill(b, 3);
    CHECK(w3 != 0);
    MonsterEntity* m3 = MonsterManager::GetInstance().GetMonster(3);
    const float x3 = m3 ? m3->x : 0, y3 = m3 ? m3->y : 0;
    if (w3 != 0) {
        CHECK(Pickup(a2, w3, x3, y3).notYours);
        CHECK(Pickup(d, w3, x3, y3).notYours);
        SleepUntil(killed3 + std::chrono::milliseconds(kPublicMs + 300));
        const auto rd = Pickup(d, w3, x3, y3);
        CHECK(rd.picked && !rd.refused);
    }

    // Kill 4 by C (party: A, C): A and C pick up in the same tick -> exactly one winner, the other is refused.
    // A's disconnect removed it from the party (PartyCore OnCharacterOffline); rebuild {A, C} from scratch.
    if (P::Parties().PartyOf(CharOf(c)) != 0) P::Parties().Leave(CharOf(c));
    if (P::Parties().PartyOf(charA) != 0) P::Parties().Leave(charA);
    CHECK(FormParty(a2, c));
    const uint32_t w4 = Kill(c, 4);
    CHECK(w4 != 0);
    MonsterEntity* m4 = MonsterManager::GetInstance().GetMonster(4);
    if (w4 != 0 && m4) {
        P::PlaceAt(a2, m4->x, m4->y);
        P::PlaceAt(c, m4->x, m4->y);
        const int ha = Held(a2), hc = Held(c);
        C2S_PickupItem pk{};
        pk.itemEntityId = w4;
        P::net().Inject(a2, PacketType::C2S_PickupItem, pk);
        P::net().Inject(c, PacketType::C2S_PickupItem, pk);
        P::Settle();
        const int gained = (Held(a2) - ha) + (Held(c) - hc);
        CHECK(gained == 1);
        CHECK(DbScalar(db, "SELECT COUNT(*) FROM world_ground_items WHERE taken_by IN (" + std::to_string(charA) + "," +
                           std::to_string(CharOf(c)) + ")") >= 1);
    }

    // Kills 5 / 6 by D (solo): an INELIGIBLE request arriving first must not occupy the item's in-flight pickup slot.
    // C's request comes first, D's (the killer's) second: D gets the item, C gets 409 "Not your loot yet".
    // Kill 5: both in the same tick. Kill 6: C in one tick, D in the next (C's request is not yet answered).
    for (const uint32_t mw : { 5u, 6u }) {
        const uint32_t w = Kill(d, mw);
        CHECK(w != 0);
        MonsterEntity* m = MonsterManager::GetInstance().GetMonster(mw);
        if (w == 0 || !m) continue;
        P::PlaceAt(c, m->x, m->y);
        P::PlaceAt(d, m->x, m->y);
        const int hc = Held(c), hd = Held(d);
        const size_t mk = g_net.Mark();
        const uint64_t waits = P::WaitsTotal();
        C2S_PickupItem pk{};
        pk.itemEntityId = w;
        P::net().Inject(c, PacketType::C2S_PickupItem, pk);
        if (mw == 6) P::Pump();
        P::net().Inject(d, PacketType::C2S_PickupItem, pk);
        P::Settle();
        const auto ev = g_net.Since(mk);
        bool cNotYours = false, dError = false;
        for (const auto& e : Of(ev, c, PacketType::S2C_Error))
            cNotYours = cNotYours || (As<S2C_Error>(e).errorCode == 409 &&
                std::strncmp(As<S2C_Error>(e).message, kNotYourLootMessage, sizeof(S2C_Error::message)) == 0);
        dError = !Of(ev, d, PacketType::S2C_Error).empty();
        std::printf("race kill %u: killer gained %d, other gained %d, other notYours %d, killer error %d\n", mw,
            Held(d) - hd, Held(c) - hc, (int)cNotYours, (int)dError);
        CHECK(Held(d) == hd + 1);
        CHECK(Held(c) == hc);
        CHECK(cNotYours);
        CHECK(!dError);
        CHECK(P::WaitsTotal() == waits);  // fast path: the ineligible request never held the slot, nobody waited
    }

    // Kills 7..9 by D: the local gate lets the ineligible C through (it cannot know), C occupies the in-flight slot and
    // the DB refuses it. The killer's request must WAIT (never dropped) and start once C's refusal arrives.
    auto errorsTo = [](const std::vector<NetEvent>& ev, uint32_t sid, const char* msg) {
        int n = 0;
        for (const auto& e : Of(ev, sid, PacketType::S2C_Error))
            if (As<S2C_Error>(e).errorCode == 409 && std::strncmp(As<S2C_Error>(e).message, msg, sizeof(S2C_Error::message)) == 0) n++;
        return n;
    };
    {   // Kill 7: clock skew (local gate already public, DB window still running); C first, the killer queued.
        const uint32_t w = Kill(d, 7);
        MonsterEntity* m = MonsterManager::GetInstance().GetMonster(7);
        CHECK(w != 0 && m);
        if (w != 0 && m) {
            P::SkewLootGates((uint64_t)kPublicMs + 1);
            P::PlaceAt(c, m->x, m->y);
            P::PlaceAt(d, m->x, m->y);
            const int hc = Held(c), hd = Held(d);
            const size_t mk = g_net.Mark();
            const uint64_t waits = P::WaitsTotal();
            C2S_PickupItem pk{};
            pk.itemEntityId = w;
            P::net().Inject(c, PacketType::C2S_PickupItem, pk);
            P::net().Inject(d, PacketType::C2S_PickupItem, pk);
            P::Settle();
            P::Settle();
            const auto ev = g_net.Since(mk);
            std::printf("queue skew: killer gained %d, other gained %d, other notYours %d, killer errors %zu, waiters %zu\n",
                Held(d) - hd, Held(c) - hc, errorsTo(ev, c, kNotYourLootMessage), Of(ev, d, PacketType::S2C_Error).size(), P::Waiters());
            CHECK(Held(d) == hd + 1);
            CHECK(Held(c) == hc);
            CHECK(errorsTo(ev, c, kNotYourLootMessage) == 1);
            CHECK(Of(ev, d, PacketType::S2C_Error).empty());
            CHECK(P::Waiters() == 0);
            CHECK(P::WaitsTotal() == waits + 1);  // the killer waited instead of being dropped
        }
    }
    {   // Kill 8: no local gate (restored/evicted), queue capacity 1: C in flight, D waits, B gets an explicit busy 409.
        const uint32_t w = Kill(d, 8);
        MonsterEntity* m = MonsterManager::GetInstance().GetMonster(8);
        CHECK(w != 0 && m);
        if (w != 0 && m) {
            P::ForgetLootGates();
            P::SetWaiterCap(1);
            P::PlaceAt(b, m->x, m->y);
            P::PlaceAt(c, m->x, m->y);
            P::PlaceAt(d, m->x, m->y);
            const int hb = Held(b), hc = Held(c), hd = Held(d);
            const size_t mk = g_net.Mark();
            C2S_PickupItem pk{};
            pk.itemEntityId = w;
            P::net().Inject(c, PacketType::C2S_PickupItem, pk);
            P::net().Inject(d, PacketType::C2S_PickupItem, pk);
            P::net().Inject(b, PacketType::C2S_PickupItem, pk);
            P::Settle();
            P::Settle();
            const auto ev = g_net.Since(mk);
            std::printf("queue overflow: killer gained %d, other gained %d, third busy %d, other notYours %d, waiters %zu\n",
                Held(d) - hd, Held(c) - hc, errorsTo(ev, b, "Item is already being picked up"), errorsTo(ev, c, kNotYourLootMessage), P::Waiters());
            CHECK(Held(d) == hd + 1);
            CHECK(Held(c) == hc && Held(b) == hb);
            CHECK(errorsTo(ev, b, "Item is already being picked up") == 1);
            CHECK(errorsTo(ev, c, kNotYourLootMessage) == 1);
            CHECK(Of(ev, d, PacketType::S2C_Error).empty());
            CHECK(P::Waiters() == 0);
            P::SetWaiterCap(8);
        }
    }
    {   // Kill 9: no local gate; the waiting killer disconnects before C's refusal: its wait is dropped, the item stays.
        const uint32_t w = Kill(d, 9);
        MonsterEntity* m = MonsterManager::GetInstance().GetMonster(9);
        CHECK(w != 0 && m);
        if (w != 0 && m) {
            P::ForgetLootGates();
            P::PlaceAt(c, m->x, m->y);
            P::PlaceAt(d, m->x, m->y);
            const int hc = Held(c);
            const size_t mk = g_net.Mark();
            C2S_PickupItem pk{};
            pk.itemEntityId = w;
            P::net().Inject(c, PacketType::C2S_PickupItem, pk);
            P::net().Inject(d, PacketType::C2S_PickupItem, pk);
            P::net().InjectDisconnect(d);
            P::Settle();
            P::Settle();
            const auto ev = g_net.Since(mk);
            std::printf("queue disconnect: other gained %d, other notYours %d, waiters %zu, item on ground %d\n",
                Held(c) - hc, errorsTo(ev, c, kNotYourLootMessage), P::Waiters(), (int)P::OnGround(w));
            CHECK(Held(c) == hc);
            CHECK(errorsTo(ev, c, kNotYourLootMessage) == 1);
            CHECK(P::Waiters() == 0);
            CHECK(P::OnGround(w));
            CHECK(Of(ev, d, PacketType::S2C_Error).empty() && Of(ev, d, PacketType::S2C_InventoryUpdate).empty());
        }
    }
    {   // Kill 11 (R-36): the drop lands up to 1 tile from where the monster died, so a killer standing on its spawn
        // point can be beyond ATTACK_RANGE. Such a pickup is ignored (no reply, no in-flight slot, item stays); the
        // same killer walking within reach then picks it up. pg_gateway_tls_process walks its heroes for this reason.
        const uint32_t r = Join("lootreach");
        const uint32_t w = Kill(r, 11);
        float dx = 0, dy = 0;
        CHECK(w != 0 && P::DropAt(w, dx, dy));
        if (w != 0 && P::DropAt(w, dx, dy)) {
            P::PlaceAt(r, dx + ATTACK_RANGE + 0.2f, dy);
            const int before = Held(r);
            const size_t mk = g_net.Mark();
            C2S_PickupItem pk{};
            pk.itemEntityId = w;
            P::net().Inject(r, PacketType::C2S_PickupItem, pk);
            P::Settle();
            const auto ev = g_net.Since(mk);
            std::printf("out of reach: gained %d, errors %zu, pending %d, on ground %d\n", Held(r) - before,
                Of(ev, r, PacketType::S2C_Error).size(), (int)P::PickupPending(w), (int)P::OnGround(w));
            CHECK(Held(r) == before);
            CHECK(Of(ev, r, PacketType::S2C_Error).empty() && Of(ev, r, PacketType::S2C_ItemPickup).empty());
            CHECK(!P::PickupPending(w) && P::Waiters() == 0);
            CHECK(P::OnGround(w));
            const PickResult inReach = Pickup(r, w, dx + ATTACK_RANGE - 0.1f, dy);
            std::printf("within reach: picked %d\n", (int)inReach.picked);
            CHECK(inReach.picked);
            CHECK(!P::OnGround(w));
        }
    }
    {   // Kill 10: shutdown with a refusal chain. C in flight, B (ineligible) and the killer D waiting; the server stops
        // before any reply is applied. No waiter may be posted after Stop begins (its reply could be lost): the waiters
        // get 503 and no pickup commits behind the final reply drains.
        auto errorsCode = [](const std::vector<NetEvent>& ev, uint32_t sid, uint16_t code) {
            int n = 0;
            for (const auto& e : Of(ev, sid, PacketType::S2C_Error)) n += As<S2C_Error>(e).errorCode == code;
            return n;
        };
        const uint32_t kd = Join("lootstranger");  // D reconnects (disconnected in kill 9)
        const uint32_t w = Kill(kd, 10);
        MonsterEntity* m = MonsterManager::GetInstance().GetMonster(10);
        CHECK(w != 0 && m);
        if (w != 0 && m) {
            P::ForgetLootGates();
            P::PlaceAt(b, m->x, m->y);
            P::PlaceAt(c, m->x, m->y);
            P::PlaceAt(kd, m->x, m->y);
            const int64_t takenBefore = DbScalar(db, "SELECT COUNT(*) FROM world_ground_items WHERE taken_by>0");
            const size_t mk = g_net.Mark();
            C2S_PickupItem pk{};
            pk.itemEntityId = w;
            P::net().Inject(c, PacketType::C2S_PickupItem, pk);
            P::net().Inject(b, PacketType::C2S_PickupItem, pk);
            P::net().Inject(kd, PacketType::C2S_PickupItem, pk);
            P::Pump();  // C posted, B and D wait; no reply applied yet
            const size_t waiting = P::Waiters();
            P::Shutdown();
            const auto ev = g_net.Since(mk);
            const int64_t takenAfter = DbScalar(db, "SELECT COUNT(*) FROM world_ground_items WHERE taken_by>0");
            std::printf("shutdown chain: waiting %zu, taken before %lld after %lld, killer 503 %d\n", waiting,
                (long long)takenBefore, (long long)takenAfter, errorsCode(ev, kd, 503));
            CHECK(waiting == 2);
            CHECK(takenAfter == takenBefore);
            CHECK(errorsCode(ev, kd, 503) == 1 && errorsCode(ev, b, 503) == 1);
        }
    }
}

int main(int argc, char** argv)
{
    if (argc < 2) { std::printf("usage: gameserver_loot_tests <scratch dir>\n"); return 2; }
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string db = std::string(argv[1]) + "/gameserver_loot.db";
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    const std::string mode = argc >= 3 ? argv[2] : "";
    int64_t requested = kPublicMs, expected = kPublicMs;
    if (mode == "lifetime-zero") requested = expected = 0;
    else if (mode == "lifetime-default") requested = expected = 30000;
    else if (mode == "lifetime-max") requested = expected = mmo::store::kMaxLootWindowMs;
    else if (mode == "lifetime-clamp-high") { requested = (std::numeric_limits<int64_t>::max)(); expected = mmo::store::kMaxLootWindowMs; }
    else if (mode == "lifetime-clamp-low") { requested = -1; expected = 0; }
    else if (!mode.empty()) { std::printf("unknown lifetime mode\n"); return 2; }
    if (!P::Start(db, requested)) { std::printf("FAIL: Initialize failed\n"); return 1; }
    if (mode.empty()) Run(db); else P::Lifetime(expected);
    P::Shutdown();
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    std::printf("gameserver_loot_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 && g_pass > 0 ? 0 : 1;
}
