// Lane equipauth (2026-12-31): town catalog equip authority in the real GameServer. Usage:
//   gameserver_equipauth_tests <scratch dir> <Server/Data dir>
// Proves (town ON): a level-1 Warrior is refused (403) the level-5 axe 2003 and nothing changes; a 2H weapon (2002)
// equipped over a shield (2004) moves the shield to the bag (1017 + 1018 slot 3 cleared); with the bag full the 2H
// equip is refused (403) and nothing changes; a shield is REFUSED (403, not swapped) while a catalog 2H is equipped.
// Town OFF: legacy equip unchanged and a catalog id is ignored. Mutant EQUIPAUTH_MUTANT_NO_LEVEL (WILL_FAIL).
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

#include <algorithm>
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
    static void Observe() { gs().TownObserveAll(); }
    static const mmo::world::NpcDef* Npc(uint32_t id) { return gs().townNpcs.ById(id); }
    static size_t NpcCount() { return gs().townNpcs.Size(); }
    static bool TownConfigured() { return gs().townSvc.Configured(); }
    static void Inv(uint32_t sid, int slot) { gs().SendInventorySlot(net().GetSession(sid), *PlayerManager::GetInstance().GetPlayer(sid), slot); }
    static bool Info(uint32_t id, ItemData& out) { return gs().LookupItemInfo(id, out); }
    static const mmo::items::Catalog* Cat() { return gs().townSvc.OwnedCatalog(); }
    static void Hurt(uint32_t sid, int64_t dHp, int64_t dMp)
    { gs().ChangeVitals(sid, *PlayerManager::GetInstance().GetPlayer(sid), dHp, dMp, mmo::core::vitals::HpSource::MonsterDamage); }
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
static uint32_t Join(const char* user, uint8_t cls, uint32_t build = TownDevProfile::kClientBuild)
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
    cc.characterClass = cls;
    P::net().Inject(sid, PacketType::C2S_CreateCharacter, cc);
    P::Settle();
    return sid;
}
static void Drop(uint32_t sid) { P::net().InjectDisconnect(sid); P::Settle(8); }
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

static bool Created(uint32_t sid) { return Player(sid) && Player(sid)->characterCreated; }
static bool StatsMatchMetadata(const PlayerEntity& p, uint32_t cls)
{
    CharacterClassMetadata::BaseStats b;
    if (!CharacterClassMetadata::TryGetBaseStats(cls, b)) return false;
    return p.baseStats.maxHp == b.maxHp && p.baseStats.maxMp == b.maxMp && p.baseStats.attack == b.attack &&
           p.baseStats.defense == b.defense && p.baseStats.critChance == b.critChance &&
           p.baseStats.critDamage == b.critDamage;
}
// Puts the item in slot 0 and asks to equip it; returns the main-hand (or shield) equipment item id afterwards.
static uint32_t TryEquip(uint32_t sid, uint32_t itemId, int equipSlot = 0)
{
    for (int i = 0; i < MAX_EQUIP_SLOTS; i++) Player(sid)->equipment[i] = EquipSlot();
    Player(sid)->inventory[0].itemId = itemId;
    Player(sid)->inventory[0].quantity = 1;
    C2S_EquipItem e{};
    e.itemId = itemId;
    P::net().Inject(sid, PacketType::C2S_EquipItem, e);
    P::Settle();
    return Player(sid)->equipment[equipSlot].itemId;
}


template <class T, size_t N>
static std::vector<uint8_t> Enc(const T& v) { tw::Body<N> b{}; tw::Encode(v, b); return { b.begin(), b.end() }; }
static std::vector<uint8_t> InteractB(uint64_t req, uint32_t npc) { return Enc<tw::Interact, tw::kInteractSize>(tw::Interact{ req, npc }); }
static std::vector<uint8_t> BuyB(uint64_t req, uint32_t npc, uint64_t ctx, uint32_t item, uint32_t qty)
{ return Enc<tw::Buy, tw::kBuySize>(tw::Buy{ req, npc, ctx, item, qty, TownItemRules::Currency::Gold }); }
static bool HasNpcSpawn(const std::vector<Ev>& ev, uint32_t npcId)
{
    for (const Ev& e : ev) {
        if (e.kind != (int)NetEvent::Kind::Packet || e.type != tw::kNpcSpawnOpcode) continue;
        tw::NpcSpawn s{};
        if (tw::Decode(e.payload.data(), e.payload.size(), s) && s.npcId == npcId) return true;
    }
    return false;
}
static bool LastInv(const std::vector<Ev>& ev, uint32_t itemId, S2C_InventoryUpdate& out)
{
    bool found = false;
    for (const Ev& e : ev)
        if (e.kind == (int)NetEvent::Kind::Packet && e.type == (uint16_t)PacketType::S2C_InventoryUpdate &&
            e.payload.size() == sizeof(S2C_InventoryUpdate)) {
            S2C_InventoryUpdate u;
            std::memcpy(&u, e.payload.data(), sizeof(u));
            if (u.itemId == itemId) { out = u; found = true; }
        }
    return found;
}
static bool LastEquip(const std::vector<Ev>& ev, uint32_t itemId, S2C_EquipUpdate& out)
{
    bool found = false;
    for (const Ev& e : ev)
        if (e.kind == (int)NetEvent::Kind::Packet && e.type == (uint16_t)PacketType::S2C_EquipUpdate &&
            e.payload.size() == sizeof(S2C_EquipUpdate)) {
            S2C_EquipUpdate u;
            std::memcpy(&u, e.payload.data(), sizeof(u));
            if (u.itemId == itemId) { out = u; found = true; }
        }
    return found;
}
static int SlotOf(uint32_t sid, uint32_t itemId)
{
    for (int i = 0; i < MAX_INVENTORY_SLOTS; i++) if (Player(sid)->inventory[i].itemId == itemId) return i;
    return -1;
}
static std::vector<Ev> Equip(uint32_t sid, uint32_t itemId)
{
    const size_t mark = g_net.Mark();
    C2S_EquipItem e{};
    e.itemId = itemId;
    P::net().Inject(sid, PacketType::C2S_EquipItem, e);
    P::Settle();
    return Since(mark, sid);
}

static uint32_t QtyOf(uint32_t sid, uint32_t itemId)
{
    const int s = SlotOf(sid, itemId);
    return s < 0 ? 0 : Player(sid)->inventory[s].quantity;
}
static bool Has403(const std::vector<Ev>& ev)
{
    for (const Ev& e : ev)
        if (e.kind == (int)NetEvent::Kind::Packet && e.type == (uint16_t)PacketType::S2C_Error &&
            e.payload.size() >= sizeof(S2C_Error)) {
            S2C_Error er; std::memcpy(&er, e.payload.data(), sizeof(er));
            if (er.errorCode == 403) return true;
        }
    return false;
}
struct Snap { InventorySlot inv[MAX_INVENTORY_SLOTS]; EquipSlot eq[MAX_EQUIP_SLOTS]; };
static Snap Take(uint32_t sid) { Snap s; std::memcpy(s.inv, Player(sid)->inventory, sizeof(s.inv)); std::memcpy(s.eq, Player(sid)->equipment, sizeof(s.eq)); return s; }
static bool Same(uint32_t sid, const Snap& s)
{ return std::memcmp(s.inv, Player(sid)->inventory, sizeof(s.inv)) == 0 && std::memcmp(s.eq, Player(sid)->equipment, sizeof(s.eq)) == 0; }
static void Reset(uint32_t sid)
{
    for (int i = 0; i < MAX_EQUIP_SLOTS; i++) Player(sid)->equipment[i] = EquipSlot();
    for (int i = 0; i < MAX_INVENTORY_SLOTS; i++) { Player(sid)->inventory[i].itemId = 0; Player(sid)->inventory[i].quantity = 0; }
}
static void Give(uint32_t sid, int slot, uint32_t id) { Player(sid)->inventory[slot].itemId = id; Player(sid)->inventory[slot].quantity = 1; }

int main(int argc, char** argv)
{
    if (argc < 3) { std::printf("usage: gameserver_equipauth_tests <scratch dir> <Server/Data dir>\n"); return 2; }
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string dir = std::string(argv[1]) + "/equipauth_gs";
    std::filesystem::create_directories(dir);
    g_data = argv[2];
    const std::string db = dir + "/equipauth.db";
    const std::string offDb = dir + "/equipauth_off.db";
    RemoveDb(db);
    RemoveDb(offDb);
    const uint8_t kWarrior = (uint8_t)CharacterClass::Warrior;

    // ---- 1. town OFF: legacy equip unchanged; catalog ids ignored ----
    {
        if (!P::gs().Initialize(P::Opts(offDb, false))) { std::printf("FAIL: Initialize (off)\n"); return 1; }
        const uint32_t s = Join("eaoff", kWarrior, ClientReleaseRules::kClientBuildId);
        CHECK(Created(s));
        Reset(s);
        Give(s, 0, 1);
        auto ev = Equip(s, 1);
        S2C_EquipUpdate eu{};
        CHECK(Player(s)->equipment[0].itemId == 1 && LastEquip(ev, 1, eu) && eu.slotIndex == 0);
        Give(s, 1, 2003);
        const Snap before = Take(s);
        ev = Equip(s, 2003);
        CHECK(Same(s, before) && !Has403(ev) && !FindType(ev, (uint16_t)PacketType::S2C_EquipUpdate));
        Drop(s);
        P::Shutdown();
    }

    // ---- 2. town ON ----
    {
        if (!P::gs().Initialize(P::Opts(db, true))) { std::printf("FAIL: Initialize (on)\n"); return 1; }
        CHECK(P::TownConfigured());
        const auto* axe = P::Cat()->Find(2003);
        const auto* great = P::Cat()->Find(2002);
        const auto* shield = P::Cat()->Find(2004);
        CHECK(axe && axe->levelReq == 5 && mmo::items::IsTwoHanded(axe->subtype));
        CHECK(great && great->levelReq <= 1 && mmo::items::IsTwoHanded(great->subtype));
        CHECK(shield && shield->subtype == mmo::items::ItemSubtype::Shield);
        const uint32_t a = Join("eaon", kWarrior);
        CHECK(Created(a));
        CHECK(Player(a)->level < 5);

        // 2a. level too low: refused, nothing changes
        Reset(a);
        Give(a, 0, 2003);
        Snap before = Take(a);
        auto ev = Equip(a, 2003);
        CHECK(Has403(ev));
        CHECK(Same(a, before));
        CHECK(!FindType(ev, (uint16_t)PacketType::S2C_EquipUpdate));
        // at level 5 the same item equips
        Player(a)->level = 5;
        ev = Equip(a, 2003);
        CHECK(Player(a)->equipment[0].itemId == 2003 && !Has403(ev));
        Player(a)->level = 1;

        // 2b. 2H over a shield: shield moves to the bag, 1017 + 1018 (slot 3 cleared)
        Reset(a);
        Give(a, 0, 2004);
        ev = Equip(a, 2004);
        CHECK(Player(a)->equipment[3].itemId == 2004);
        Give(a, 1, 2002);
        ev = Equip(a, 2002);
        CHECK(!Has403(ev));
        CHECK(Player(a)->equipment[0].itemId == 2002);
        CHECK(Player(a)->equipment[3].itemId == 0);
        CHECK(QtyOf(a, 2004) == 1 && QtyOf(a, 2002) == 0);
        S2C_InventoryUpdate iu{};
        CHECK(LastInv(ev, 2004, iu) && iu.quantity == 1);
        bool cleared = false;
        for (const Ev& e : ev)
            if (e.kind == (int)NetEvent::Kind::Packet && e.type == (uint16_t)PacketType::S2C_EquipUpdate &&
                e.payload.size() == sizeof(S2C_EquipUpdate)) {
                S2C_EquipUpdate u; std::memcpy(&u, e.payload.data(), sizeof(u));
                if (u.slotIndex == 3 && u.itemId == 0) cleared = true;
            }
        CHECK(cleared);
        S2C_EquipUpdate eu{};
        CHECK(LastEquip(ev, 2002, eu) && eu.slotIndex == 0);

        // 2c. shield while a 2H is equipped: refused (rule chosen: refuse, never swap), nothing changes
        before = Take(a);
        ev = Equip(a, 2004);
        CHECK(Has403(ev) && Same(a, before) && Player(a)->equipment[0].itemId == 2002);

        // 2d. bag full: 1H main hand + shield equipped, every bag slot used -> 2H refused, nothing changes
        Reset(a);
        Player(a)->equipment[0].itemId = 2001;
        Player(a)->equipment[3].itemId = 2004;
        for (int i = 0; i < MAX_INVENTORY_SLOTS; i++) Give(a, i, 2301);
        Give(a, 7, 2002);
        before = Take(a);
        ev = Equip(a, 2002);
        CHECK(Has403(ev));
        CHECK(Same(a, before));
        CHECK(!FindType(ev, (uint16_t)PacketType::S2C_EquipUpdate) && !FindType(ev, (uint16_t)PacketType::S2C_InventoryUpdate));
        // one free slot is enough (the 1H returns to the 2H's freed source slot, the shield to the free slot)
        Player(a)->inventory[9].itemId = 0; Player(a)->inventory[9].quantity = 0;
        ev = Equip(a, 2002);
        CHECK(!Has403(ev) && Player(a)->equipment[0].itemId == 2002 && Player(a)->equipment[3].itemId == 0);
        CHECK(Player(a)->inventory[7].itemId == 2001 && Player(a)->inventory[9].itemId == 2004);

        // 2e. legacy weapon on town ON unchanged
        Reset(a);
        Give(a, 0, 1);
        ev = Equip(a, 1);
        CHECK(Player(a)->equipment[0].itemId == 1);
        Drop(a);
        P::Shutdown();
    }

    RemoveDb(db);
    RemoveDb(offDb);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::printf("gameserver_equipauth_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
