// Lane server6 (2026-12-31): DevelopmentTownV2 (protocol 1, build 6) Goddess + pets in the real GameServer. Usage:
//   gameserver_server6_tests <scratch dir> <Server/Data dir>
// Proves: V2 OFF realm unchanged (build 6 refused); V2 ON: a build-5 session never receives 1108..1113 / V2 spawns and
// cannot use C2S 85; a build-6 session sees the Goddess (1111) and PetShop, a restore heals (1108 Ok), a second
// restore is refused OnCooldown, a replayed request id heals nothing; pet buy with points -> PetResult Ok + roster,
// a double-sent buy request id charges once (same session window AND after a restart through the store receipt),
// gold pets are refused (points-only decision), summon shows in the roster and survives a server restart.
// Mutant SERVER6_MUTANT_BUILD5_SEES_GODDESS (WILL_FAIL): a build-5 session is treated as build 6.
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
    bool ConfigureTownAdvProfile(TownAdvDevProfile::Profile) { return true; }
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
#include <EdinburghCityLayout.h>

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
        o.netDevTownV2 = town;
        o.companionCatalogPath = g_data + "/companion_catalog.txt";
        o.npcsPath = g_data + "/town_npcs.txt";
        o.townCatalogPath = g_data + "/item_catalog_town.txt";
        return o;
    }
    static uint64_t RosterRev(uint32_t sid) { return gs().townAdv.RosterRevision(sid); }
    static uint64_t SendRefused() { return gs().townSendRefused; }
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

template <class T, size_t N>
static std::vector<uint8_t> Enc(const T& v) { tw::Body<N> b{}; tw::Encode(v, b); return { b.begin(), b.end() }; }
static std::vector<uint8_t> InteractB(uint64_t req, uint32_t npc) { return Enc<tw::Interact, tw::kInteractSize>(tw::Interact{ req, npc }); }
static bool HasNpcSpawn(const std::vector<Ev>& ev, uint32_t npcId)
{
    for (const Ev& e : ev) {
        if (e.kind != (int)NetEvent::Kind::Packet || e.type != tw::kNpcSpawnOpcode) continue;
        tw::NpcSpawn s{};
        if (tw::Decode(e.payload.data(), e.payload.size(), s) && s.npcId == npcId) return true;
    }
    return false;
}

namespace taw = TownAdvancedWire;
static bool Created(uint32_t sid) { return Player(sid) && Player(sid)->characterCreated; }
static constexpr uint32_t kB5 = 5, kB6 = 6;

static bool HasOp(const std::vector<Ev>& ev, uint16_t lo, uint16_t hi)
{
    for (const Ev& e : ev) if (e.kind == (int)NetEvent::Kind::Packet && e.type >= lo && e.type <= hi) return true;
    return false;
}
static bool HasV2Spawn(const std::vector<Ev>& ev, uint32_t npcId, uint32_t services)
{
    for (const Ev& e : ev) {
        if (e.kind != (int)NetEvent::Kind::Packet || e.type != taw::kNpcSpawnV2Opcode) continue;
        taw::NpcSpawnV2 s{};
        if (taw::Decode(e.payload.data(), e.payload.size(), s) && s.npcId == npcId && s.services == services) return true;
    }
    return false;
}
static bool LastRoster(const std::vector<Ev>& ev, taw::PetRoster& out)
{
    bool f = false;
    for (const Ev& e : ev)
        if (e.kind == (int)NetEvent::Kind::Packet && e.type == taw::kPetRosterOpcode) {
            taw::PetRoster r;
            if (taw::Decode(e.payload.data(), e.payload.size(), r)) { out = r; f = true; }
        }
    return f;
}
static bool PetRes(const std::vector<Ev>& ev, taw::PetResult& out)
{
    const Ev* e = FindType(ev, taw::kPetResultOpcode);
    return e && taw::Decode(e->payload.data(), e->payload.size(), out);
}
static bool GodRes(const std::vector<Ev>& ev, taw::GoddessResult& out)
{
    const Ev* e = FindType(ev, taw::kGoddessResultOpcode);
    return e && taw::Decode(e->payload.data(), e->payload.size(), out);
}
static std::vector<Ev> ObserveAt(uint32_t sid, float x, float y)
{
    Player(sid)->x = x; Player(sid)->y = y;
    const size_t mark = g_net.Mark();
    P::Observe();
    return Since(mark, sid);
}
template <class T>
static std::vector<uint8_t> EncA(const T& v)
{ taw::Body<taw::detail::Size<T>::value> b{}; taw::Encode(v, b); return { b.begin(), b.end() }; }
static std::vector<uint8_t> RestoreB(uint64_t req, uint32_t npc, uint64_t ctx) { return EncA(taw::GoddessRestore{ req, npc, ctx }); }
static std::vector<uint8_t> PetBuyB(uint64_t req, uint32_t npc, uint64_t ctx, uint32_t cat, CompanionEffects::Tenure t,
                                    TownItemRules::Currency c)
{ return EncA(taw::PetBuy{ req, npc, ctx, cat, t, c }); }
static std::vector<uint8_t> SummonB(uint64_t req, uint64_t rev, uint64_t uid) { return EncA(taw::PetSummon{ req, rev, uid }); }
static std::vector<uint8_t> DismissB(uint64_t req, uint64_t rev, uint64_t uid) { return EncA(taw::PetDismiss{ req, rev, uid }); }
static int64_t StorePoints(uint32_t sid)
{
    pt::Wallet w;
    return P::Items().LoadWallet((uint64_t)CharOf(sid), w) == pt::TwStatus::Ok ? w.points : -1;
}

int main(int argc, char** argv)
{
    if (argc < 3) { std::printf("usage: gameserver_server6_tests <scratch dir> <Server/Data dir>\n"); return 2; }
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string dir = std::string(argv[1]) + "/server6_gs";
    std::filesystem::create_directories(dir);
    g_data = argv[2];
    const std::string db = dir + "/server6.db";
    const std::string offDb = dir + "/server6_off.db";
    RemoveDb(db);
    RemoveDb(offDb);
    const uint8_t kWarrior = (uint8_t)CharacterClass::Warrior;
    const uint32_t kGoddess = 1011, kPetShop = 1012;
    uint64_t petUid = 0;

    // ---- 0. EdinburghCityLayout: the PetShop stands on a walkable plaza road tile ----
    {
        mmo::world::NpcRegistry npcs;
        mmo::world::NpcRegistry::Config cfg;
        cfg.mapSizes[3] = { 200.f, 200.f };
        CHECK(npcs.LoadFile(g_data + "/town_npcs.txt", cfg).ok());
        const auto* ps = npcs.ById(kPetShop);
        CHECK(ps && ps->kind == mmo::world::NpcKind::PetShop && ps->map == 3);
        if (ps) CHECK(EdinburghCityLayout::Walkable(EdinburghCityLayout::TileAt((int)ps->x, (int)ps->y)));
        CHECK(taw::ServicesFromNpcKind((uint32_t)mmo::world::NpcKind::PetShop) == taw::Pet);
        CHECK(taw::ServicesFromNpcKind((uint32_t)mmo::world::NpcKind::Goddess) == taw::Goddess);
    }

    // ---- 1. V2 OFF (town OFF): build 6 is not accepted, nothing of lane server6 runs ----
    {
        if (!P::gs().Initialize(P::Opts(offDb, false))) { std::printf("FAIL: Initialize (off)\n"); return 1; }
        const uint32_t s = Join("s6off", kWarrior, kB6);
        CHECK(!Created(s));
        Drop(s);
        P::Shutdown();
    }

    // ---- 2. V2 ON: build 5 never sees V2; build 6 sees the Goddess, restore heals, cooldown refuses ----
    {
        if (!P::gs().Initialize(P::Opts(db, true))) { std::printf("FAIL: Initialize (on)\n"); return 1; }
        const size_t m5 = g_net.Mark();
        const uint32_t b5 = Join("s6five", kWarrior, kB5);
        CHECK(Created(b5));
        auto ev5 = Since(m5, b5);
        auto o5 = ObserveAt(b5, 50, 45);
        ev5.insert(ev5.end(), o5.begin(), o5.end());
        o5 = ObserveAt(b5, 50, 55);
        ev5.insert(ev5.end(), o5.begin(), o5.end());
        CHECK(HasNpcSpawn(ev5, 1002));                 // ordinary V1 NPCs still spawn for build 5
        CHECK(!HasNpcSpawn(ev5, kGoddess) && !HasNpcSpawn(ev5, kPetShop));
        P::Hurt(b5, -50, 0);
        const int32_t hp5 = Player(b5)->hp;
        Player(b5)->x = 50; Player(b5)->y = 45;
        auto i5 = Send(b5, tw::kInteractOpcode, InteractB(1, kGoddess));
        ev5.insert(ev5.end(), i5.begin(), i5.end());
        CHECK(P::Ctx(b5) == 0);                        // NoService: no dialog for build 5
        auto r5 = Send(b5, taw::kGoddessRestoreOpcode, RestoreB(2, kGoddess, 1));
        ev5.insert(ev5.end(), r5.begin(), r5.end());
        CHECK(Player(b5)->hp == hp5);                  // not handled for build 5
        CHECK(!HasOp(ev5, taw::kGoddessResultOpcode, taw::kPetResultOpcode));  // never 1108..1113
        CHECK(!HasOp(ev5, taw::kGoddessRestoreOpcode, taw::kPetDismissOpcode));

        const size_t m6 = g_net.Mark();
        const uint32_t a = Join("s6six", kWarrior, kB6);
        CHECK(Created(a));
        auto ev = Since(m6, a);
        taw::PetRoster roster;
        CHECK(LastRoster(ev, roster) && roster.pets.empty() && roster.activeUid == 0);  // world entry snapshot
        ev = ObserveAt(a, 50, 45);
        CHECK(HasV2Spawn(ev, kGoddess, taw::Goddess));
        CHECK(HasV2Spawn(ev, kPetShop, taw::Pet));     // same AOI neighbourhood as the Goddess
        CHECK(HasNpcSpawn(ev, 1002));                  // basic NPCs keep the V1 1100 body
        ev = Send(a, tw::kInteractOpcode, InteractB(10, kGoddess));
        const Ev* dlg = FindType(ev, taw::kDialogOpenV2Opcode);
        taw::DialogOpenV2 d2{};
        CHECK(dlg && taw::Decode(dlg->payload.data(), dlg->payload.size(), d2) && d2.services == taw::Goddess &&
              d2.shopTableId == 0 && d2.npcId == kGoddess);
        const uint64_t ctx = P::Ctx(a);
        CHECK(ctx != 0 && ctx == d2.contextId);
        P::Hurt(a, -60, -(int64_t)Player(a)->mp / 2);
        const int32_t maxHp = Player(a)->currentStats.maxHp, maxMp = Player(a)->currentStats.maxMp;
        CHECK(Player(a)->hp < maxHp);
        ev = Send(a, taw::kGoddessRestoreOpcode, RestoreB(11, kGoddess, ctx));
        taw::GoddessResult g{};
        CHECK(GodRes(ev, g) && g.code == taw::GoddessCode::Ok && g.requestId == 11 && g.clearedAilments == 0);
        CHECK(Player(a)->hp == maxHp && Player(a)->mp == maxMp);
        // the same request id again: identical reply bytes, nothing healed
        P::Hurt(a, -40, 0);
        const int32_t hpHurt = Player(a)->hp;
        const Ev* first = FindType(ev, taw::kGoddessResultOpcode);
        const std::vector<char> firstBytes = first ? first->payload : std::vector<char>{};
        ev = Send(a, taw::kGoddessRestoreOpcode, RestoreB(11, kGoddess, ctx));
        const Ev* again = FindType(ev, taw::kGoddessResultOpcode);
        CHECK(again && again->payload == firstBytes);
        CHECK(Player(a)->hp == hpHurt);
        // a new request inside the 30 s cooldown: OnCooldown with a remaining duration, nothing healed
        ev = Send(a, taw::kGoddessRestoreOpcode, RestoreB(12, kGoddess, ctx));
        CHECK(GodRes(ev, g) && g.code == taw::GoddessCode::OnCooldown && g.retryAfterMs > 0 &&
              g.retryAfterMs <= mmo::town::kGoddessCooldownMs);
        CHECK(Player(a)->hp == hpHurt);
        // stale context
        ev = Send(a, taw::kGoddessRestoreOpcode, RestoreB(13, kGoddess, ctx + 999));
        CHECK(GodRes(ev, g) && g.code == taw::GoddessCode::Stale);

        // ---- 3. pets: points only, buy -> roster, double send charges once, summon ----
        CHECK(P::Items().SaveWallet((uint64_t)CharOf(a), pt::Wallet{ 0, 1000 }) == pt::TwStatus::Ok);
        ObserveAt(a, 50, 55);
        ev = Send(a, tw::kInteractOpcode, InteractB(20, kPetShop));
        const Ev* cat = FindType(ev, taw::kPetCatalogOpcode);
        taw::PetCatalog pc;
        CHECK(cat && taw::Decode(cat->payload.data(), cat->payload.size(), pc));
        bool has202 = false, has201 = false;
        for (const auto& e : pc.entries) {
            if (e.catalogId == 202) has202 = e.currency == TownItemRules::Currency::Points && e.price7 == 200;
            if (e.catalogId == 201) has201 = true;
        }
        CHECK(has202 && !has201);                      // gold pets are not offered
        const uint64_t pctx = P::Ctx(a);
        CHECK(pctx != 0);
        // gold pet refused before any charge
        ev = Send(a, taw::kPetBuyOpcode, PetBuyB(30, kPetShop, pctx, 201, CompanionEffects::Tenure::SevenDays,
                                                 TownItemRules::Currency::Gold));
        taw::PetResult pr{};
        CHECK(PetRes(ev, pr) && pr.code == taw::PetCode::Unavailable && pr.instanceUid == 0);
        const uint32_t goldBefore = Player(a)->gold;
        ev = Send(a, taw::kPetBuyOpcode, PetBuyB(31, kPetShop, pctx, 202, CompanionEffects::Tenure::SevenDays,
                                                 TownItemRules::Currency::Points));
        CHECK(PetRes(ev, pr) && pr.code == taw::PetCode::Ok && pr.instanceUid != 0 && pr.walletRevision != 0 &&
              pr.balance.points == 800 && pr.balance.gold == goldBefore);
        petUid = pr.instanceUid;
        CHECK(LastRoster(ev, roster) && roster.pets.size() == 1 && roster.pets[0].instanceUid == petUid &&
              roster.revision == pr.rosterRevision);
        CHECK(StorePoints(a) == 800 && Player(a)->gold == goldBefore);
        // double send, same session: replayed, charged once
        const std::vector<char> buyBytes = FindType(ev, taw::kPetResultOpcode)->payload;
        ev = Send(a, taw::kPetBuyOpcode, PetBuyB(31, kPetShop, pctx, 202, CompanionEffects::Tenure::SevenDays,
                                                 TownItemRules::Currency::Points));
        CHECK(FindType(ev, taw::kPetResultOpcode) && FindType(ev, taw::kPetResultOpcode)->payload == buyBytes);
        CHECK(StorePoints(a) == 800);
        CHECK(RawCount(db, "SELECT COUNT(*) FROM town_pets") == 1);
        // summon
        const uint64_t rev = P::RosterRev(a);
        ev = Send(a, taw::kPetSummonOpcode, SummonB(40, rev, petUid));
        CHECK(PetRes(ev, pr) && pr.code == taw::PetCode::Ok && pr.instanceUid == petUid && pr.rosterRevision == rev + 1);
        CHECK(LastRoster(ev, roster) && roster.activeUid == petUid);
        // stale summon / dismiss of another uid
        ev = Send(a, taw::kPetSummonOpcode, SummonB(41, rev, petUid));
        CHECK(PetRes(ev, pr) && pr.code == taw::PetCode::Stale);
        ev = Send(a, taw::kPetDismissOpcode, DismissB(42, P::RosterRev(a), petUid + 7));
        CHECK(PetRes(ev, pr) && pr.code == taw::PetCode::NotOwned);
        CHECK(P::SendRefused() == 0);
        Drop(a);
        Drop(b5);
        P::Shutdown();
    }

    // ---- 4. restart: the roster (summoned pet) survives; the old buy request id replays from the receipt ----
    {
        if (!P::gs().Initialize(P::Opts(db, true))) { std::printf("FAIL: Initialize (restart)\n"); return 1; }
        const size_t m6 = g_net.Mark();
        const uint32_t a = Join("s6six", kWarrior, kB6);
        CHECK(Created(a));
        auto ev = Since(m6, a);
        taw::PetRoster roster;
        CHECK(LastRoster(ev, roster) && roster.pets.size() == 1 && roster.pets[0].instanceUid == petUid &&
              roster.pets[0].catalogId == 202 && roster.activeUid == petUid);
        CHECK(StorePoints(a) == 800);
        ObserveAt(a, 50, 55);
        Send(a, tw::kInteractOpcode, InteractB(50, kPetShop));
        const uint64_t pctx = P::Ctx(a);
        ev = Send(a, taw::kPetBuyOpcode, PetBuyB(31, kPetShop, pctx, 202, CompanionEffects::Tenure::SevenDays,
                                                 TownItemRules::Currency::Points));
        taw::PetResult pr{};
        CHECK(PetRes(ev, pr) && pr.code == taw::PetCode::Ok && pr.instanceUid == petUid);
        CHECK(StorePoints(a) == 800);                  // receipt replay: not charged again
        // same id, other body -> Conflict, nothing charged
        ev = Send(a, taw::kPetBuyOpcode, PetBuyB(31, kPetShop, pctx, 204, CompanionEffects::Tenure::SevenDays,
                                                 TownItemRules::Currency::Points));
        CHECK(PetRes(ev, pr) && pr.code == taw::PetCode::Conflict);
        CHECK(StorePoints(a) == 800);
        // dismiss the summoned pet
        ev = Send(a, taw::kPetDismissOpcode, DismissB(60, P::RosterRev(a), petUid));
        CHECK(PetRes(ev, pr) && pr.code == taw::PetCode::Ok);
        CHECK(LastRoster(ev, roster) && roster.activeUid == 0);
        CHECK(P::SendRefused() == 0);
        Drop(a);
        P::Shutdown();
    }

    RemoveDb(db);
    RemoveDb(offDb);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::printf("gameserver_server6_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
