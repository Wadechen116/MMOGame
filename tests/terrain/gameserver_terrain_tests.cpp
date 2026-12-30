// Lane terrain (2026-12-31): authoritative terrain on the town map in the real GameServer. Usage:
//   gameserver_terrain_tests <scratch dir> <Server/Data dir>
// Proves: town ON + map 3 (200x200 Edinburgh): legacy C2S_Move and the MotionInput entry (same AuthoritativeMove
// gate) refuse a step into the moat / castle wall (position + credit unchanged, self S2C_PlayerMove correction sent),
// the west bridge crossing passes; with --collision shadow too; town OFF on map 3, and maps 1 / 2 (town ON) keep the
// legacy result (blocked tiles walkable). Mutant TERRAIN_MUTANT_DIAGNOSTIC_ONLY (WILL_FAIL): gate allows everything.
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
    static GameServer::Options Opts(const std::string& db, bool town, uint32_t mapId, bool shadow = false)
    {
        GameServer::Options o;
        o.allowUnpinnedCapsForTest = true;
        o.dbPath = db;
        o.kdfIterations = 1000;
        o.monsters = 0;
        o.seed = 11;
        o.nodeId = 1;
        o.bootId = 0x5a74;
        o.mapId = mapId;
        o.mapSize = 200;
        o.netDevTownV1 = town;
        o.npcsPath = g_data + "/town_npcs.txt";
        o.townCatalogPath = g_data + "/item_catalog_town.txt";
        if (shadow) o.collisionMode = mmo::world::CollisionMode::Shadow;
        return o;
    }
    static void Settle(int rounds = 4)
    {
        for (int i = 0; i < rounds; i++) { gs().PumpIngress(); gs().persistence->Flush(); }
        gs().PumpIngress();
    }
    static void Shutdown() { gs().ShutdownGracefully(); }
    static void Flush() { gs().FlushWorldSync(); }
    static bool GateOn() { return gs().townTerrainGrid != nullptr; }
    static void EnableMotion(uint32_t sid)
    {
        auto ins = gs().motion.try_emplace(sid);
        if (ins.second) ins.first->second.input.Enable(mmo::motion::ProtocolVersion);
    }
    static void ApplyMotion() { gs().ApplyMotionInputs(mmo::platform::NowMs()); }
    static uint8_t AckFlags(uint32_t sid) { return gs().motion[sid].ackFlags; }
    static void DisableMotion(uint32_t sid) { gs().motion.erase(sid); }
};
using P = GameServerTestPeer;

static PlayerEntity* Player(uint32_t sid) { return PlayerManager::GetInstance().GetPlayer(sid); }
template <typename T>
static void Fill(T& field, const char* s) { mmo::platform::CopyStr(field, s); }
static uint32_t Join(const char* user, uint32_t build)
{
    const uint32_t sid = P::net().Connect(build);
    C2S_Register reg{};
    Fill(reg.username, user); Fill(reg.password, "password1");
    P::net().Inject(sid, PacketType::C2S_Register, reg);
    P::Settle();
    C2S_Login login{};
    Fill(login.username, user); Fill(login.password, "password1");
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
static void RemoveDb(const std::string& db) { for (const char* s : { "", "-wal", "-shm" }) std::remove((db + s).c_str()); }

// Full 0.75-tile credit (speed 3 * 250 ms) for the next step.
static void Credit(PlayerEntity& p) { p.movement.updatedAt = mmo::platform::NowMs() - 300; p.movement.distance = 0; }
static void Place(uint32_t sid, float x, float y) { Player(sid)->x = x; Player(sid)->y = y; }

// Legacy C2S_Move step: returns true when the authoritative position reached (tx,ty). Counts self PlayerMove frames.
static bool LegacyStep(uint32_t sid, float tx, float ty, int* selfMoves = nullptr)
{
    Credit(*Player(sid));
    const size_t mark = g_net.Mark();
    C2S_Move m{ tx, ty, 0 };
    P::net().Inject(sid, PacketType::C2S_Move, m);
    P::Settle();
    P::Flush();
    if (selfMoves) {
        *selfMoves = 0;
        for (auto& e : g_net.Since(mark))
            if (e.session == sid && e.kind == NetEvent::Kind::Packet && e.type == PacketType::S2C_PlayerMove) ++*selfMoves;
    }
    return Player(sid)->x == tx && Player(sid)->y == ty;
}
static uint32_t g_seq = 0;
static bool MotionStep(uint32_t sid, float tx, float ty)
{
    Credit(*Player(sid));
    C2S_MoveInput in{};
    in.seq = ++g_seq; in.x = tx; in.y = ty; in.direction = 0; in.clientTimeMs = 0;
    P::net().Inject(sid, PacketType::C2S_MoveInput, in);
    P::Settle();
    P::ApplyMotion();
    return Player(sid)->x == tx && Player(sid)->y == ty;
}
// Walk in 0.5-tile steps along x; returns the number of accepted steps.
template <class StepFn>
static int Walk(uint32_t sid, float x0, float x1, float y, StepFn step)
{
    Place(sid, x0, y);
    int ok = 0;
    const float dir = x1 > x0 ? 0.5f : -0.5f;
    for (int i = 0; i < 64; i++) {  // bounded
        const float nx = Player(sid)->x + dir;
        if ((dir > 0 && nx > x1) || (dir < 0 && nx < x1)) break;
        if (!step(sid, nx, y)) break;
        ++ok;
    }
    return ok;
}

// Scenario on map 3: expectTerrain = the gate is authoritative.
static void TownMap3(const std::string& db, bool town, bool shadow, const char* user)
{
    RemoveDb(db);
    if (!P::gs().Initialize(P::Opts(db, town, 3, shadow))) { std::printf("FAIL: Initialize\n"); ++g_fail; return; }
    const bool gate = town;
    CHECK(P::GateOn() == gate);
    const uint32_t s = Join(user, town ? TownDevProfile::kClientBuild : ClientReleaseRules::kClientBuildId);
    CHECK(Player(s) && Player(s)->characterCreated);
    if (!Player(s)) { P::Shutdown(); return; }
    auto legacy = [](uint32_t sid, float x, float y) { return LegacyStep(sid, x, y); };
    auto mot = [](uint32_t sid, float x, float y) { return MotionStep(sid, x, y); };

    // moat: road west of the moat at y=40.5 (grass x<22), walking east into the water at x=22
    {
        const int n = Walk(s, 18.5f, 24.5f, 40.5f, legacy);
        if (gate) { CHECK(n < 12); CHECK(Player(s)->x < 22.0f); }
        else CHECK(n == 12);
        // the refused step: position + credit unchanged, a self PlayerMove correction goes out
        if (gate) {
            const float bx = Player(s)->x;
            int self = 0;
            CHECK(!LegacyStep(s, bx + 0.5f, 40.5f, &self));
            CHECK(Player(s)->x == bx && Player(s)->y == 40.5f);
            CHECK(self >= 1);
        }
    }
    // castle wall from inside the island (x=27 is wall at y=40), walking west
    {
        const int n = Walk(s, 31.5f, 25.5f, 40.5f, legacy);
        if (gate) { CHECK(n < 12); CHECK(Player(s)->x > 28.0f); }
        else CHECK(n == 12);
    }
    // west bridge + gate at y=50.5: x 18.5 -> 31.5 always passes
    CHECK(Walk(s, 18.5f, 31.5f, 50.5f, legacy) == 26);
    CHECK(Player(s)->x == 31.5f);

    // MotionInput entry
    P::EnableMotion(s);
    {
        const int n = Walk(s, 18.5f, 24.5f, 40.5f, mot);
        if (gate) {
            CHECK(n < 12 && Player(s)->x < 22.0f);
            CHECK((P::AckFlags(s) & mmo::motion::SelfAckRejected) != 0);
        } else CHECK(n == 12);
        const int w = Walk(s, 31.5f, 25.5f, 40.5f, mot);
        if (gate) CHECK(w < 12 && Player(s)->x > 28.0f); else CHECK(w == 12);
        CHECK(Walk(s, 18.5f, 31.5f, 50.5f, mot) == 26);
        CHECK((P::AckFlags(s) & mmo::motion::SelfAckRejected) == 0);
    }
    P::DisableMotion(s);
    Drop(s);
    P::Shutdown();
    RemoveDb(db);
}

// Maps 1 / 2, town ON: the formula map's blocked tiles stay walkable (legacy).
static void FormulaMap(const std::string& db, uint32_t mapId, const char* user)
{
    RemoveDb(db);
    if (!P::gs().Initialize(P::Opts(db, true, mapId))) { std::printf("FAIL: Initialize map %u\n", mapId); ++g_fail; return; }
    CHECK(!P::GateOn());
    const uint32_t s = Join(user, TownDevProfile::kClientBuild);
    CHECK(Player(s) && Player(s)->characterCreated);
    if (!Player(s)) { P::Shutdown(); return; }
    // find a row with a blocked formula tile (Water/Tree/Rock) at x in [30,150)
    int bx = -1, by = -1;
    for (int y = 25; y < 150 && bx < 0; y++)
        for (int x = 30; x < 150; x++) {
            const auto t = (TileType)mmo::world::FormulaTile(x, y, 200, 200);
            if (t == TileType::Water || t == TileType::Tree || t == TileType::Rock) { bx = x; by = y; break; }
        }
    CHECK(bx > 0);
    const float y = by + 0.5f;
    CHECK(Walk(s, bx - 2.5f, bx + 3.5f, y, [](uint32_t sid, float x, float yy) { return LegacyStep(sid, x, yy); }) == 12);
    Drop(s);
    P::Shutdown();
    RemoveDb(db);
}

int main(int argc, char** argv)
{
    if (argc < 3) { std::printf("usage: gameserver_terrain_tests <scratch dir> <Server/Data dir>\n"); return 2; }
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string dir = std::string(argv[1]) + "/terrain_gs";
    std::filesystem::create_directories(dir);
    g_data = argv[2];

    // pure gate on the canonical grid
    {
        const auto g = mmo::world::BuildTownTerrainGrid(true, 3, 200, 200);
        CHECK(g != nullptr);
        CHECK(!mmo::world::BuildTownTerrainGrid(false, 3, 200, 200));
        CHECK(!mmo::world::BuildTownTerrainGrid(true, 1, 200, 200));
        CHECK(!mmo::world::BuildTownTerrainGrid(true, 2, 200, 200));
        CHECK(!mmo::world::BuildTownTerrainGrid(true, 3, 256, 256));
        CHECK(!mmo::world::TownTerrainMoveAllowed(g.get(), 21.0f, 40.5f, 21.8f, 40.5f));   // into the moat (radius 20/64)
        CHECK(!mmo::world::TownTerrainMoveAllowed(g.get(), 28.6f, 40.5f, 28.0f, 40.5f));   // into the wall
        CHECK(mmo::world::TownTerrainMoveAllowed(g.get(), 21.5f, 50.5f, 22.2f, 50.5f));    // onto the bridge
        CHECK(mmo::world::TownTerrainMoveAllowed(g.get(), 24.5f, 40.5f, 21.0f, 40.5f));    // escape from water
        CHECK(mmo::world::TownTerrainMoveAllowed(nullptr, 21.0f, 40.5f, 24.0f, 40.5f));    // gate off
    }

    TownMap3(dir + "/on.db", true, false, "terron");
    TownMap3(dir + "/onshadow.db", true, true, "terrsh");
    TownMap3(dir + "/off.db", false, false, "terroff");
    FormulaMap(dir + "/m1.db", 1, "terrm1");
    FormulaMap(dir + "/m2.db", 2, "terrm2");

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::printf("gameserver_terrain_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
