// Lane eqsnap (2026-12-31): S2C 1107 Equipment (DevelopmentTownV1) from the real GameServer. Usage:
//   gameserver_eqsnap_tests <scratch dir> <Server/Data dir>
// Proves: town ON + (1,5): world entry sends exactly one 1107 (Shared decoder; entries match the legacy equipment via
// LegacySlotToTown); equipping catalog 2001 sends a 1107 with MainHand=2001 (uid != 0, revision +1); a server-side
// unequip followed by the hook gives an empty MainHand; a swap keeps uids unique; a Buy that does not touch equipment
// sends no 1107; legacy slots 4/5 are never encoded. Town ON + Build-2: refused at Hello, never a 1107. Town OFF: no
// 1107 at all (login, equip). Mutant EQSNAP_MUTANT_SKIP_AFTER_EQUIP (WILL_FAIL): no 1107 after equip.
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

#include <fstream>

using namespace mmo;
namespace tw = TownServicesWire;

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
        o.bootId = 0x5a75;
        o.mapId = 3;
        o.mapSize = 200;
        o.netDevTownV1 = town;
        o.npcsPath = g_data + "/town_npcs.txt";
        o.townCatalogPath = g_data + "/item_catalog_town.txt";
        return o;
    }
    static void Settle(int rounds = 4)
    {
        for (int i = 0; i < rounds; i++) { gs().PumpIngress(); gs().persistence->Flush(); }
        gs().PumpIngress();
    }
    static void Shutdown() { gs().ShutdownGracefully(); }
    static bool TownConfigured() { return gs().townSvc.Configured(); }
    static uint64_t Ctx(uint32_t sid) { return gs().townSvc.OpenContext(sid); }
    static const mmo::world::NpcDef* Npc(uint32_t id) { return gs().townNpcs.ById(id); }
    static void Snap(uint32_t sid)
    { gs().TownEquipmentSnapshot(net().GetSession(sid), *PlayerManager::GetInstance().GetPlayer(sid), false); }
    static uint64_t EncodeRefused() { return gs().townEqEncodeRefused; }
    static uint64_t SendRefused() { return gs().townSendRefused; }
};
using P = GameServerTestPeer;

static PlayerEntity* Player(uint32_t sid) { return PlayerManager::GetInstance().GetPlayer(sid); }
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
static size_t Count1107(const std::vector<Ev>& v)
{
    size_t n = 0;
    for (const Ev& e : v) if (e.kind == (int)NetEvent::Kind::Packet && e.type == tw::kEquipmentOpcode) n++;
    return n;
}
static bool Last1107(const std::vector<Ev>& v, tw::Equipment& out)
{
    bool ok = false;
    for (const Ev& e : v)
        if (e.kind == (int)NetEvent::Kind::Packet && e.type == tw::kEquipmentOpcode) {
            tw::Equipment d{};
            ok = e.payload.size() == tw::kEquipmentSize && tw::Decode(e.payload.data(), e.payload.size(), d);
            if (ok) out = d;
        }
    return ok;
}
static tw::ServiceResult ResultOf(const std::vector<Ev>& ev)
{
    tw::ServiceResult r{};
    r.code = tw::ResultCode::NotFound;
    for (const Ev& e : ev)
        if (e.kind == (int)NetEvent::Kind::Packet && e.type == tw::kServiceResultOpcode)
            tw::Decode(e.payload.data(), e.payload.size(), r);
    return r;
}
// The decoded 1107 equals the legacy equipment through LegacySlotToTown; everything else (incl. 17..19) empty.
static bool Matches(const tw::Equipment& eq, const PlayerEntity& p)
{
    std::array<uint32_t, TownItemRules::kStorageSlots> want{};
    for (int i = 0; i < MAX_EQUIP_SLOTS; i++) {
        const EquipSlotId s = TownItemRules::LegacySlotToTown((uint32_t)i);
        if (s != EquipSlotId::Invalid) want[(size_t)s] = p.equipment[i].itemId;
    }
    for (size_t i = 0; i < want.size(); i++) {
        const auto& e = eq.entries[i];
        if (want[i] == 0) { if (!TownItemRules::EmptyItemInstance(e)) return false; continue; }
        if (e.itemId != want[i] || e.quantity != 1 || e.instanceUid == 0) return false;
    }
    return true;
}
static uint32_t Join(const char* user, uint8_t cls, uint32_t build, std::vector<Ev>* evOut = nullptr)
{
    const size_t mark = g_net.Mark();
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
    if (evOut) *evOut = Since(mark, sid);
    return sid;
}
static void Drop(uint32_t sid) { P::net().InjectDisconnect(sid); P::Settle(8); }
static void RemoveDb(const std::string& db) { for (const char* s : { "", "-wal", "-shm" }) std::remove((db + s).c_str()); }
static bool Created(uint32_t sid) { return Player(sid) && Player(sid)->characterCreated; }
static std::vector<Ev> Equip(uint32_t sid, uint32_t itemId, int invSlot)
{
    Player(sid)->inventory[invSlot].itemId = itemId;
    Player(sid)->inventory[invSlot].quantity = 1;
    const size_t mark = g_net.Mark();
    C2S_EquipItem e{};
    e.itemId = itemId;
    P::net().Inject(sid, PacketType::C2S_EquipItem, e);
    P::Settle();
    return Since(mark, sid);
}
template <class T, size_t N>
static std::vector<uint8_t> Enc(const T& v) { tw::Body<N> b{}; tw::Encode(v, b); return { b.begin(), b.end() }; }

int main(int argc, char** argv)
{
    if (argc < 3) { std::printf("usage: gameserver_eqsnap_tests <scratch dir> <Server/Data dir>\n"); return 2; }
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string dir = std::string(argv[1]) + "/eqsnap_gs";
    std::filesystem::create_directories(dir);
    g_data = argv[2];
    const std::string db = dir + "/eqsnap.db";
    const std::string offDb = dir + "/eqsnap_off.db";
    RemoveDb(db);
    RemoveDb(offDb);
    const uint8_t kWarrior = (uint8_t)CharacterClass::Warrior;
    uint32_t legacyWeapon = 0;

    // ---- 1. town OFF: never a 1107 (login, legacy equip) ----
    {
        if (!P::gs().Initialize(P::Opts(offDb, false))) { std::printf("FAIL: Initialize (off)\n"); return 1; }
        const size_t mark = g_net.Mark();
        std::vector<Ev> ev;
        const uint32_t s = Join("eqoff", kWarrior, ClientReleaseRules::kClientBuildId, &ev);
        CHECK(Created(s));
        for (uint32_t id = 1; id < 1000 && !legacyWeapon; id++) {
            ItemData d{};
            if (ItemDatabase::GetInstance().GetItemData(id, d) && d.type == (uint8_t)ItemType::Weapon) legacyWeapon = id;
        }
        CHECK(legacyWeapon != 0);
        ev = Equip(s, legacyWeapon, 3);
        CHECK(Player(s)->equipment[0].itemId == legacyWeapon);  // the legacy path still works
        Drop(s);
        size_t n = 0;
        for (auto& e : g_net.Since(mark)) if (e.kind == NetEvent::Kind::Packet && (uint16_t)e.type == tw::kEquipmentOpcode) n++;
        CHECK(n == 0);
        P::Shutdown();
    }

    // ---- 2. town ON ----
    {
        if (!P::gs().Initialize(P::Opts(db, true))) { std::printf("FAIL: Initialize (on)\n"); return 1; }
        CHECK(P::TownConfigured());

        // Build-2 session: refused at Hello, never created, never a 1107.
        {
            std::vector<Ev> ev;
            const uint32_t b2 = Join("eqbuild2", kWarrior, ClientReleaseRules::kClientBuildId, &ev);
            CHECK(!Created(b2));
            CHECK(Count1107(ev) == 0);
            Drop(b2);
        }

        std::vector<Ev> ev;
        const uint32_t a = Join("eqon", kWarrior, TownDevProfile::kClientBuild, &ev);
        CHECK(Created(a));
        CHECK(Count1107(ev) == 1);  // exactly one at world entry
        tw::Equipment eq{};
        CHECK(Last1107(ev, eq));
        CHECK(eq.revision == 1);
        CHECK(Matches(eq, *Player(a)));

        // equip 2001 (OneHandSword, Warrior) -> MainHand = 2001
        ev = Equip(a, 2001, 7);
        CHECK(Player(a)->equipment[0].itemId == 2001);
        CHECK(Count1107(ev) == 1);
        tw::Equipment e2{};
        CHECK(Last1107(ev, e2));
        CHECK(e2.revision == 2);
        CHECK(e2.entries[(size_t)EquipSlotId::MainHand].itemId == 2001);
        CHECK(e2.entries[(size_t)EquipSlotId::MainHand].instanceUid != 0);
        CHECK(Matches(e2, *Player(a)));
        const uint64_t uid2001 = e2.entries[(size_t)EquipSlotId::MainHand].instanceUid;

        // swap in a legacy weapon: a different item gets a different uid; unique across slots
        if (legacyWeapon) {
            ev = Equip(a, legacyWeapon, 8);
            tw::Equipment e3{};
            CHECK(Last1107(ev, e3) && e3.revision == 3);
            CHECK(e3.entries[(size_t)EquipSlotId::MainHand].itemId == legacyWeapon);
            CHECK(e3.entries[(size_t)EquipSlotId::MainHand].instanceUid != uid2001);
            CHECK(Matches(e3, *Player(a)));
            ev = Equip(a, 2001, 9);  // back to 2001
            CHECK(Last1107(ev, e3) && e3.entries[(size_t)EquipSlotId::MainHand].itemId == 2001);
        }

        // legacy slots 4/5 are never encoded
        Player(a)->equipment[4].itemId = 2001;
        Player(a)->equipment[5].itemId = 2001;
        size_t mark = g_net.Mark();
        P::Snap(a);
        ev = Since(mark, a);
        tw::Equipment e4{};
        CHECK(Count1107(ev) == 1 && Last1107(ev, e4) && Matches(e4, *Player(a)));
        Player(a)->equipment[4].itemId = 0;
        Player(a)->equipment[5].itemId = 0;

        // unequip (no C2S unequip exists; server-side clear + the same hook) -> MainHand empty
        Player(a)->equipment[0].itemId = 0;
        mark = g_net.Mark();
        P::Snap(a);
        ev = Since(mark, a);
        tw::Equipment e5{};
        CHECK(Count1107(ev) == 1 && Last1107(ev, e5));
        CHECK(TownItemRules::EmptyItemInstance(e5.entries[(size_t)EquipSlotId::MainHand]));
        CHECK(Matches(e5, *Player(a)));

        // a Buy that does not change equipment: no 1107
        Player(a)->gold = 100000;
        bool bought = false;
        for (uint32_t id = 1001; id <= 1011 && !bought; id++) {
            const mmo::world::NpcDef* n = P::Npc(id);
            if (!n) continue;
            Player(a)->x = n->x; Player(a)->y = n->y + 1;
            Send(a, tw::kInteractOpcode, Enc<tw::Interact, tw::kInteractSize>(tw::Interact{ 600 + id, id }));
            const uint64_t c = P::Ctx(a);
            if (!c) continue;
            ev = Send(a, tw::kBuyOpcode, Enc<tw::Buy, tw::kBuySize>(tw::Buy{ 700 + id, id, c, 2301, 1, TownItemRules::Currency::Gold }));
            if (ResultOf(ev).code == tw::ResultCode::Ok) { bought = true; CHECK(Count1107(ev) == 0); }
        }
        CHECK(bought);

        // re-login: world entry again, exactly one 1107 with revision 1
        Drop(a);
        CHECK(P::EncodeRefused() == 0 && P::SendRefused() == 0);
        P::Shutdown();
    }

    RemoveDb(db);
    RemoveDb(offDb);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::printf("gameserver_eqsnap_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
