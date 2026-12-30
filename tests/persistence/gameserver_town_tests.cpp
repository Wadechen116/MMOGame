// Lane twire (2026-12-30): DevelopmentTownV1 in the real GameServer (owner: Claude). Usage:
//   gameserver_town_tests <scratch dir> <Server/Data dir>
// Proves: profile OFF = C2S 81..84 take the unknown-opcode path byte-identically and the framer is the legacy one;
// town ON: build 2 Hello -> UpdateRequired naming build 5, build 5 -> Ok; framer admits exactly 81/13 82/21 83/30
// 84/35 (wrong size Invalid; 80/85 legacy); NpcSpawn over the wire == Shared codec bytes; out-of-range interact ->
// 403 and no dialog; in range -> 1102/1104/1106; buy -> 1105 Ok, 1106, legacy 1017; duplicate request id replays the
// same bytes without a second charge; wrong-size body at the dispatcher -> unknown path; leaving range -> 1103;
// disconnect retires the town state; --npcs parse error / town ON without catalog refuse startup.
// Mutant (WILL_FAIL): TWIRE_MUTANT_FRAMER_ANY_SIZE.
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

#include <fstream>

using namespace mmo;
namespace tw = TownServicesWire;
using FS = PacketValidation::FrameStatus;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); std::fflush(stdout); } } while (0)

static std::string g_data;

struct GameServerTestPeer {
    static GameServer& gs() { return GameServer::GetInstance(); }
    static NetworkManager& net() { return NetworkManager::GetInstance(); }
    static GameServer::Options Opts(const std::string& db)
    {
        GameServer::Options o;
        o.allowUnpinnedCapsForTest = true;
        o.dbPath = db;
        o.kdfIterations = 1000;
        o.monsters = 0;
        o.seed = 11;
        o.nodeId = 1;
        o.bootId = 0x5a73;
        o.mapId = 3;
        o.mapSize = 200;
        o.netDevTownV1 = true;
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
    static TownDevProfile::Profile& Profile() { return gs().townProfile; }
    static void Observe() { gs().TownObserveAll(); }
    static bool Has(uint32_t sid) { return gs().townSvc.Has(sid); }
    static uint64_t Ctx(uint32_t sid) { return gs().townSvc.OpenContext(sid); }
    static uint64_t Refused() { return gs().townSendRefused; }
    static void Shutdown() { gs().ShutdownGracefully(); }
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
static bool SameEvents(const std::vector<Ev>& a, const std::vector<Ev>& b)
{
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (a[i].kind != b[i].kind || a[i].type != b[i].type || a[i].payload != b[i].payload) return false;
    return true;
}
static const Ev* FindType(const std::vector<Ev>& v, uint16_t type)
{
    for (const Ev& e : v) if (e.kind == (int)NetEvent::Kind::Packet && e.type == type) return &e;
    return nullptr;
}

// Returns the session; `hello` receives the S2C_HelloResult (result 255 when none).
static uint32_t Join(const char* user, uint32_t build, S2C_HelloResult* hello = nullptr)
{
    const size_t mark = g_net.Mark();
    const uint32_t sid = P::net().Connect(build);
    C2S_Register reg{};
    Fill(reg.username, user);
    Fill(reg.password, "password1");
    P::net().Inject(sid, PacketType::C2S_Register, reg);
    P::Settle();
    if (hello) {
        hello->result = 255;
        for (auto& e : Since(mark, sid))
            if (e.type == (uint16_t)PacketType::S2C_HelloResult) ClientReleaseRules::DecodeResult(e.payload.data(), e.payload.size(), *hello);
    }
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

template <class T, size_t N>
static std::vector<uint8_t> Enc(const T& v) { tw::Body<N> b{}; tw::Encode(v, b); return { b.begin(), b.end() }; }
static std::vector<uint8_t> Interact(uint64_t req, uint32_t npc) { return Enc<tw::Interact, tw::kInteractSize>(tw::Interact{ req, npc }); }
static std::vector<uint8_t> BuyBody(uint64_t req, uint32_t npc, uint64_t ctx, uint32_t item, uint32_t qty)
{ return Enc<tw::Buy, tw::kBuySize>(tw::Buy{ req, npc, ctx, item, qty, TownItemRules::Currency::Gold }); }

static FS Frame(uint16_t op, uint32_t bodySize, TownDevProfile::Profile town)
{
    std::vector<char> bytes(sizeof(PacketHeader) + bodySize, 0);
    PacketHeader h{}; h.type = (PacketType)op; h.size = bodySize;
    std::memcpy(bytes.data(), &h, sizeof(h));
    if (bodySize) bytes[sizeof(h)] = 1;
    PacketHeader out{};
    return mmo::net::InspectIngress(bytes.data(), bytes.size(), out, DevelopmentFeatureProfile::Profile::Disabled,
                                    DungeonDevProfile::Profile::Disabled, town);
}
static FS Legacy(uint16_t op, uint32_t bodySize)
{
    std::vector<char> bytes(sizeof(PacketHeader) + bodySize, 0);
    PacketHeader h{}; h.type = (PacketType)op; h.size = bodySize;
    std::memcpy(bytes.data(), &h, sizeof(h));
    if (bodySize) bytes[sizeof(h)] = 1;
    PacketHeader out{};
    return PacketValidation::InspectClientPacket(bytes.data(), bytes.size(), out);
}

static void FramerProfile()
{
    constexpr auto OFF = TownDevProfile::Profile::Disabled, ON = TownDevProfile::Profile::DevelopmentTownV1;
    // OFF: byte-identical legacy framing for every opcode 0..2047 at a spread of sizes.
    bool same = true;
    for (uint16_t op = 0; op < 2048; ++op)
        for (uint32_t n : { 0u, 5u, 12u, 13u, 21u, 30u, 35u, 64u })
            if (Frame(op, n, OFF) != Legacy(op, n)) same = false;
    CHECK(same);
    // ON: exact sizes only
    const std::pair<uint16_t, uint32_t> exact[] = { { 81, 13 }, { 82, 21 }, { 83, 30 }, { 84, 35 } };
    for (const auto& [op, n] : exact) {
        CHECK(Frame(op, n, ON) == FS::Ready);
        CHECK(Frame(op, n - 1, ON) == FS::Invalid);
        CHECK(Frame(op, n + 1, ON) == FS::Invalid);
        CHECK(Frame(op, 0, ON) == FS::Invalid);
    }
    for (uint16_t op : { uint16_t(80), uint16_t(85), uint16_t(95), uint16_t(1100) })
        for (uint32_t n : { 5u, 13u }) CHECK(Frame(op, n, ON) == Legacy(op, n));
    CHECK(TownDevProfile::SessionAccepted(ON, 1, 5) && !TownDevProfile::SessionAccepted(ON, 1, 2) &&
          !TownDevProfile::SessionAccepted(ON, 1, 4) && !TownDevProfile::SessionAccepted(OFF, 1, 5));
}

static void StartupChecks(const std::string& dir)
{
    // --npcs parse error: refused
    const std::string badNpcs = dir + "/gameserver_town_bad_npcs.txt";
    { std::ofstream f(badNpcs, std::ios::binary); f << "npc 1 3 10 10 0 NotAKind 3 Bad\n"; }
    auto o = P::Opts("unused.db");
    o.npcsPath = badNpcs;
    CHECK(!P::InitTownOnly(o));
    o.netDevTownV1 = false;
    CHECK(!P::InitTownOnly(o));  // fail closed even with the profile off
    std::remove(badNpcs.c_str());
    // town ON without a catalog: refused
    o = P::Opts("unused.db");
    o.townCatalogPath.clear();
    CHECK(!P::InitTownOnly(o));
}

int main(int argc, char** argv)
{
    if (argc < 3) { std::printf("usage: gameserver_town_tests <scratch dir> <Server/Data dir>\n"); return 2; }
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string dir = argv[1];
    g_data = argv[2];
#ifdef TWIRE_MUTANT_FRAMER_ANY_SIZE
    const std::string db = dir + "/gameserver_town_m1.db";
#else
    const std::string db = dir + "/gameserver_town.db";
#endif
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    FramerProfile();
    StartupChecks(dir);
    if (!P::gs().Initialize(P::Opts(db))) { std::printf("FAIL: Initialize failed\n"); return 1; }
    const std::vector<uint8_t> thirteen(13, 1);

    // ---- (a) profile OFF (same process, profile flipped): 81..84 = unknown path, byte-identical ----
    P::Profile() = TownDevProfile::Profile::Disabled;
    S2C_HelloResult hr{};
    const uint32_t off = Join("twoff", ClientReleaseRules::kClientBuildId, &hr);
    CHECK(hr.result == uint8_t(ClientHelloResultCode::Ok));
    CHECK(Player(off) && Player(off)->characterCreated && !P::Has(off));
    const auto unknownOff = Send(off, 85, thirteen);
    CHECK(SameEvents(unknownOff, Send(off, tw::kInteractOpcode, Interact(1, 1001))));
    S2C_HelloResult hr5{};
    const uint32_t off5 = Join("twoff5", TownDevProfile::kClientBuild, &hr5);
    CHECK(hr5.result == uint8_t(ClientHelloResultCode::UpdateRequired) && hr5.requiredClientBuild == ClientReleaseRules::kClientBuildId);
    CHECK(!Player(off5) || !Player(off5)->characterCreated);

    // ---- (b) profile ON ----
    P::Profile() = TownDevProfile::Profile::DevelopmentTownV1;
    S2C_HelloResult hr2{};
    const uint32_t old2 = Join("twold2", ClientReleaseRules::kClientBuildId, &hr2);
    CHECK(hr2.result == uint8_t(ClientHelloResultCode::UpdateRequired) && hr2.requiredClientBuild == 5 &&
          hr2.serverReleaseProtocolVersion == 1);
    CHECK(!Player(old2) || !Player(old2)->characterCreated);
    S2C_HelloResult hrOk{};
    const uint32_t a = Join("twon", TownDevProfile::kClientBuild, &hrOk);
    CHECK(hrOk.result == uint8_t(ClientHelloResultCode::Ok) && hrOk.requiredClientBuild == 5);
    CHECK(Player(a) && Player(a)->characterCreated && P::Has(a));
    // the build-2 session from (a) under the ON profile: still the unknown path
    CHECK(SameEvents(unknownOff, Send(off, tw::kInteractOpcode, Interact(2, 1001))));

    // NPC AOI enter at (40, 40): NpcSpawn bytes == Shared codec
    Player(a)->x = 40; Player(a)->y = 40;
    size_t mark = g_net.Mark();
    P::Observe();
    auto ev = Since(mark, a);
    const Ev* sp = FindType(ev, tw::kNpcSpawnOpcode);
    CHECK(sp && sp->payload.size() == tw::kNpcSpawnSize);
    if (sp) {
        tw::NpcSpawn e{}; e.npcId = 1001; e.mapId = 3; e.x = 40; e.y = 38; e.services = tw::Shop; e.shopTableId = 1;
        e.facing = 90; e.radius = 3; tw::MakeName("Armsmaster Kael", e.name);
        tw::NpcSpawnBody g{};
        CHECK(tw::Encode(e, g) && std::memcmp(g.data(), sp->payload.data(), g.size()) == 0);
    }

    // out-of-range interact: 403, no dialog
    Player(a)->x = 45; Player(a)->y = 50;
    ev = Send(a, tw::kInteractOpcode, Interact(10, 1001));
    CHECK(FindType(ev, (uint16_t)PacketType::S2C_Error) && !FindType(ev, tw::kDialogOpenOpcode) && P::Ctx(a) == 0);
    // wrong size at the dispatcher (12 B): unknown path, no dialog
    Player(a)->x = 40; Player(a)->y = 40;
    const auto unknownA = Send(a, 85, thirteen);
    auto i12 = Interact(11, 1001); i12.pop_back();
    CHECK(SameEvents(unknownA, Send(a, tw::kInteractOpcode, i12)) && P::Ctx(a) == 0);
    // in range: 1102 1104 1106
    ev = Send(a, tw::kInteractOpcode, Interact(12, 1001));
    CHECK(FindType(ev, tw::kDialogOpenOpcode) && FindType(ev, tw::kShopListOpcode) && FindType(ev, tw::kWalletOpcode));
    const uint64_t ctx = P::Ctx(a);
    CHECK(ctx != 0);
    // buy with gold
    Player(a)->gold = 500;
    int freeSlot = -1;
    for (int i = 0; i < MAX_INVENTORY_SLOTS && freeSlot < 0; i++) if (Player(a)->inventory[i].itemId == 0) freeSlot = i;
    ev = Send(a, tw::kBuyOpcode, BuyBody(20, 1001, ctx, 2001, 1));
    const Ev* res = FindType(ev, tw::kServiceResultOpcode);
    tw::ServiceResult r{};
    CHECK(res && tw::Decode(res->payload.data(), res->payload.size(), r) && r.code == tw::ResultCode::Ok);
    CHECK(Player(a)->gold == 380 && freeSlot >= 0 && Player(a)->inventory[freeSlot].itemId == 2001);
    CHECK(ev.size() >= 3 && ev[0].type == tw::kServiceResultOpcode && ev[1].type == tw::kWalletOpcode &&
          FindType(ev, (uint16_t)PacketType::S2C_InventoryUpdate));
    // duplicate request id: same bytes for 1105/1106, no second charge
    const auto dup = Send(a, tw::kBuyOpcode, BuyBody(20, 1001, ctx, 2001, 1));
    CHECK(dup.size() == 2 && dup[0].payload == ev[0].payload && dup[1].payload == ev[1].payload && Player(a)->gold == 380);
    // insufficient gold
    ev = Send(a, tw::kBuyOpcode, BuyBody(21, 1001, ctx, 2003, 3));
    res = FindType(ev, tw::kServiceResultOpcode);
    CHECK(res && tw::Decode(res->payload.data(), res->payload.size(), r) && r.code == tw::ResultCode::InsufficientGold);
    CHECK(Player(a)->gold == 380);
    // leaving range: 1103 OutOfRange
    Player(a)->x = 150; Player(a)->y = 150;
    mark = g_net.Mark();
    P::Observe();
    ev = Since(mark, a);
    const Ev* cl = FindType(ev, tw::kDialogCloseOpcode);
    tw::DialogClose dc{};
    CHECK(cl && tw::Decode(cl->payload.data(), cl->payload.size(), dc) && dc.reason == tw::CloseReason::OutOfRange &&
          dc.contextId == ctx);
    CHECK(FindType(ev, tw::kNpcDespawnOpcode) && P::Ctx(a) == 0);
    // disconnect retires the state
    P::net().InjectDisconnect(a);
    P::Settle();
    CHECK(!P::Has(a));
    CHECK(P::Refused() == 0);

    P::Shutdown();
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    std::printf("gameserver_town_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
