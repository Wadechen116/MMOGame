// Lane catinfo (2026-12-31): town catalog item info + stats in the real GameServer, Goddess NPC accepted. Usage:
//   gameserver_catinfo_tests <scratch dir> <Server/Data dir>
// Proves: town ON, a bought catalog item (2001) reaches the client in S2C 1017 InventoryUpdate with the catalog name
// and the Shared-adapter type (Weapon), and in 1018 EquipUpdate with its name; equipping a catalog weapon raises
// attack by the catalog atk and swapping / clearing it returns attack; town OFF: the 1017 bytes of a legacy item are
// unchanged and an unknown id (2001) still carries an empty name / type 0; the Goddess (1011) loads with the town
// table (11 NPCs), Configure accepts her, she is kept OFF the town wire (no NpcSpawn, Interact -> no dialog) because
// the wire requires a service bit and none is assigned yet.
// Mutant CATINFO_MUTANT_NO_FALLBACK (WILL_FAIL): no catalog fallback for item info and stats.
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
    static void Observe() { gs().TownObserveAll(); }
    static const mmo::world::NpcDef* Npc(uint32_t id) { return gs().townNpcs.ById(id); }
    static size_t NpcCount() { return gs().townNpcs.Size(); }
    static bool TownConfigured() { return gs().townSvc.Configured(); }
    static void Inv(uint32_t sid, int slot) { gs().SendInventorySlot(net().GetSession(sid), *PlayerManager::GetInstance().GetPlayer(sid), slot); }
    static bool Info(uint32_t id, ItemData& out) { return gs().LookupItemInfo(id, out); }
    static const mmo::items::Catalog* Cat() { return gs().townSvc.OwnedCatalog(); }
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

int main(int argc, char** argv)
{
    if (argc < 3) { std::printf("usage: gameserver_catinfo_tests <scratch dir> <Server/Data dir>\n"); return 2; }
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string dir = std::string(argv[1]) + "/catinfo_gs";
    std::filesystem::create_directories(dir);
    g_data = argv[2];
    const std::string db = dir + "/catinfo.db";
    const std::string offDb = dir + "/catinfo_off.db";
    RemoveDb(db);
    RemoveDb(offDb);
    const uint8_t kWarrior = (uint8_t)CharacterClass::Warrior;

    // ---- 1. town OFF: legacy 1017 bytes unchanged; catalog ids stay unknown (no fallback) ----
    {
        if (!P::gs().Initialize(P::Opts(offDb, false))) { std::printf("FAIL: Initialize (off)\n"); return 1; }
        CHECK(TownCatalogStatHook() == nullptr);
        const uint32_t s = Join("cioff", kWarrior, ClientReleaseRules::kClientBuildId);
        CHECK(Created(s));
        ItemData legacy{};
        CHECK(ItemDatabase::GetInstance().GetItemData(1, legacy));
        Player(s)->inventory[5].itemId = 1; Player(s)->inventory[5].quantity = 1;
        Player(s)->inventory[6].itemId = 2001; Player(s)->inventory[6].quantity = 1;
        size_t mark = g_net.Mark();
        P::Inv(s, 5);
        P::Inv(s, 6);
        auto ev = Since(mark, s);
        S2C_InventoryUpdate u{};
        S2C_InventoryUpdate expect{};  // the pre-lane construction, byte for byte
        expect.slotIndex = 5; expect.itemId = 1; expect.quantity = 1;
        mmo::platform::CopyStr(expect.itemName, legacy.name); expect.rarity = legacy.rarity; expect.itemType = legacy.type;
        CHECK(LastInv(ev, 1, u) && std::memcmp(&u, &expect, sizeof(u)) == 0);
        S2C_InventoryUpdate unknown{};
        unknown.slotIndex = 6; unknown.itemId = 2001; unknown.quantity = 1;
        CHECK(LastInv(ev, 2001, u) && std::memcmp(&u, &unknown, sizeof(u)) == 0);
        const int32_t atk0 = Player(s)->currentStats.attack;
        Player(s)->equipment[0].itemId = 2001;  // forced: town OFF gives a catalog id nothing
        Player(s)->RecalculateStats();
        CHECK(Player(s)->currentStats.attack == atk0);
        Player(s)->equipment[0].itemId = 0;
        Player(s)->RecalculateStats();
        Drop(s);
        P::Shutdown();
    }

    // ---- 2. town ON: Goddess loads, kept off the wire; buy 2001 -> 1017 carries catalog name + type ----
    {
        if (!P::gs().Initialize(P::Opts(db, true))) { std::printf("FAIL: Initialize (on)\n"); return 1; }
        CHECK(P::TownConfigured());
        CHECK(P::NpcCount() == 12);  // lane server6: + PetShop 1012
        const mmo::world::NpcDef* g = P::Npc(1011);
        CHECK(g && g->kind == mmo::world::NpcKind::Goddess && g->map == 3);
        const uint32_t a = Join("cion", kWarrior);
        CHECK(Created(a));
        // AOI at the Goddess (50, 44): her neighbours spawn, she does not (no service bit -> not on the wire)
        Player(a)->x = 50; Player(a)->y = 46;
        size_t mark = g_net.Mark();
        P::Observe();
        auto ev = Since(mark, a);
        CHECK(FindType(ev, tw::kNpcSpawnOpcode) != nullptr);
        CHECK(!HasNpcSpawn(ev, 1011));
        ev = Send(a, tw::kInteractOpcode, InteractB(1, 1011));
        CHECK(!FindType(ev, tw::kDialogOpenOpcode) && P::Ctx(a) == 0);

        Player(a)->gold = 500;
        Player(a)->x = 40; Player(a)->y = 40;
        Send(a, tw::kInteractOpcode, InteractB(2, 1001));
        const uint64_t ctx = P::Ctx(a);
        CHECK(ctx != 0);
        ev = Send(a, tw::kBuyOpcode, BuyB(3, 1001, ctx, 2001, 1));
        CHECK(ResultOf(ev).code == tw::ResultCode::Ok && Player(a)->gold == 380);
        const int slot = SlotOf(a, 2001);
        CHECK(slot >= 0);
        mark = g_net.Mark();
        if (slot >= 0) P::Inv(a, slot);
        ev = Since(mark, a);
        S2C_InventoryUpdate u{};
        CHECK(LastInv(ev, 2001, u));
        CHECK(std::string(u.itemName) == "Brightsteel Saber");
        CHECK(u.itemType == (uint8_t)ItemType::Weapon && u.rarity == 0 && u.quantity == 1);
        CHECK(u.slotIndex == (uint32_t)slot);
        // a helmet / potion map through the adapter too
        ItemData info{};
        const mmo::items::CatalogItem* helm = nullptr;
        for (const auto& kv : P::Cat()->items)
            if (kv.second.subtype == mmo::items::ItemSubtype::Helmet) { helm = &kv.second; break; }
        CHECK(helm && P::Info(helm->id, info) && info.type == (uint8_t)ItemType::Helmet &&
              std::string(info.name) == helm->name);

        // equip: attack rises by the catalog atk (2001 atk = 10), 1018 carries the name; swap/clear restores it
        for (int i = 0; i < MAX_EQUIP_SLOTS; i++) Player(a)->equipment[i] = EquipSlot();
        Player(a)->RecalculateStats();
        const int32_t atk0 = Player(a)->currentStats.attack;
        const mmo::items::CatalogItem* ci = P::Cat()->Find(2001);
        CHECK(ci && ci->atk == 10);
        ev = Equip(a, 2001);
        CHECK(Player(a)->equipment[0].itemId == 2001);
        CHECK(Player(a)->currentStats.attack == atk0 + (ci ? ci->atk : 0));
        S2C_EquipUpdate eu{};
        CHECK(LastEquip(ev, 2001, eu) && std::string(eu.itemName) == "Brightsteel Saber");
        ItemData legacy{};
        CHECK(ItemDatabase::GetInstance().GetItemData(1, legacy));
        Player(a)->inventory[10].itemId = 1; Player(a)->inventory[10].quantity = 1;
        Equip(a, 1);  // swap back to the legacy weapon: catalog bonus gone, legacy bonus applies
        CHECK(Player(a)->equipment[0].itemId == 1);
        CHECK(Player(a)->currentStats.attack == atk0 + legacy.attackBonus);
        Player(a)->equipment[0] = EquipSlot();
        Player(a)->RecalculateStats();
        CHECK(Player(a)->currentStats.attack == atk0);
        Drop(a);
        P::Shutdown();
    }

    // ---- 3. town OFF again on the same singleton: the catalog hook is gone ----
    {
        if (!P::gs().Initialize(P::Opts(offDb, false))) { std::printf("FAIL: Initialize (off2)\n"); return 1; }
        CHECK(TownCatalogStatHook() == nullptr);
        ItemData info{};
        CHECK(!P::Info(2001, info));
        P::Shutdown();
    }

    RemoveDb(db);
    RemoveDb(offDb);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::printf("gameserver_catinfo_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
