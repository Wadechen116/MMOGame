// GameServer-level spawn placement tests (owner: Claude, lane spawnres 2026-12-30). Usage: <exe> <scratch dir>
// Proves, through the real GameServer (SQLite, in-process fake transport copied from gameserver_lag_comp_tests):
//  (1) PlacePlayer filter end to end: a character created at / restored into a portal source rect enters the world
//      outside every rect on a standable cell, and the in_portal metric stays 0;
//  (2) the respawn anchor is re-validated AFTER LoadPortals (it was resolved before the rects existed);
//  (3) GM /goto into a portal rect or onto blocked terrain is resolved by the same routine; an unresolvable target is
//      refused with a GM-visible message and the player does not move; /summon likewise.
// Built a second time with SPAWN_PLACEMENT_MUTANT_NO_PORTAL_FILTER (PlacePlayer ignores the rects): must FAIL.
//  (4) startup refusal (lane spawnstart): a portal table whose source rects cover the whole map leaves the respawn
//      anchor no standable cell outside the rects -> Initialize returns false, StartupFailureCode() == 2 (runs first,
//      in the default mode; the refusal happens before the stores are opened, so the normal Initialize follows).
//  (5) modes "nogrid" / "norects" (argv[2], own ctest entries): with --map-validate off (no placement grid) or with no
//      portal table (no rects) startup SUCCEEDS; with no grid but rects (policy nogrid_spawn, followup1) the anchor is
//      moved to the nearest map cell centre outside every rect ((50,50) -> (49.5,46.5)). Mode "nogridcover": no grid
//      and rects covering the whole map -> Initialize false, StartupFailureCode() == 2.
// Built a fourth time with SPAWN_NOGRID_MUTANT_SKIP_AVOID (the no-grid rect avoidance is skipped), run in mode nogrid:
// must FAIL. The SKIP_REVAL fixture mutant also compiles that macro (with no grid there is otherwise no skip left).
// Built a third time with SPAWN_START_MUTANT_SKIP_REVALIDATION (fixture mutant: the (4) fixture runs with
// --map-validate off, i.e. the revalidation is skipped, so Initialize succeeds): must FAIL.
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
#include "../../Server/Platform/Platform.h"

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

#include <algorithm>
#include <fstream>

using namespace mmo;
namespace pl = mmo::world::placement;
namespace tc = TerrainCollision;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); std::fflush(stdout); } } while (0)

// Portal 1: source rect [47,54) x [47,54) on map 1 covers the configured respawn / start point (50,50).
static const char* kTable =
    "# spawnres test portals\n"
    "portal 1 1 47 47 54 54 -> 7 2 9 5 6\n";
static const float kR0 = 47.f, kR1 = 54.f;
// Four 50x50 rects (kMaxPortalSide 64) tiling the whole 100x100 map 1: no cell outside every rect exists.
static const char* kCoverTable =
    "# spawnstart: rects cover the whole map\n"
    "portal 1 1 0 0 50 50 -> 7 2 9 5 6\n"
    "portal 2 1 50 0 100 50 -> 7 2 9 5 6\n"
    "portal 3 1 0 50 50 100 -> 7 2 9 5 6\n"
    "portal 4 1 50 50 100 100 -> 7 2 9 5 6\n";
static bool InRect(float x, float y) { return x >= kR0 && x < kR1 && y >= kR0 && y < kR1; }

struct GameServerTestPeer {
    static GameServer& gs() { return GameServer::GetInstance(); }
    static NetworkManager& net() { return NetworkManager::GetInstance(); }
    static GameServer::Options Opt(const std::string& db, const std::string& table)
    {
        GameServer::Options o;
        o.allowUnpinnedCapsForTest = true;
        o.dbPath = db;
        o.kdfIterations = 1000;
        o.monsters = 0;
        o.seed = 7;
        o.nodeId = 1;
        o.bootId = 0x5a7e;
        o.mapId = 1;
        o.portalTablePath = table;
        o.portalsEnabled = false;  // rects are loaded either way; no transfer machinery needed
        return o;
    }
    static bool Init(const GameServer::Options& o) { return gs().Initialize(o); }
    static int FailureCode() { return gs().StartupFailureCode(); }
    static void Pump() { gs().PumpIngress(); }
    static void Settle(int rounds = 4)
    {
        for (int i = 0; i < rounds; i++) { Pump(); gs().persistence->Flush(); }
        Pump();
    }
    static void Shutdown() { gs().ShutdownGracefully(); }
    static float RespawnX() { return gs().respawnPointX; }
    static float RespawnY() { return gs().respawnPointY; }
    static pl::PlayerPlace Place(PlayerEntity& p) { return gs().PlacePlayer(p); }
    static bool Revalidate() { return gs().RevalidateRespawnAfterPortals(); }
    static void SetRespawn(float x, float y) { gs().respawnPointX = x; gs().respawnPointY = y; }
    static std::pair<bool, std::string> Gm(uint32_t sid, const char* text)
    {
        auto s = net().GetSession(sid);
        PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(sid);
        if (!s || !p) return { false, "no-session" };
        const auto r = gs().GmExecute(s, *p, text);
        return { r.ok, r.status + "|" + r.message };
    }
    static void Emit() { gs().EmitMetrics(mmo::platform::NowMs()); }
};
using P = GameServerTestPeer;

static PlayerEntity* Player(uint32_t sid) { return PlayerManager::GetInstance().GetPlayer(sid); }

static uint32_t Join(const char* user, bool create)
{
    const uint32_t sid = P::net().Connect();
    if (create) {
        C2S_Register reg{};
        mmo::platform::CopyStr(reg.username, user);
        mmo::platform::CopyStr(reg.password, "password1");
        P::net().Inject(sid, PacketType::C2S_Register, reg);
        P::Settle();
    }
    C2S_Login login{};
    mmo::platform::CopyStr(login.username, user);
    mmo::platform::CopyStr(login.password, "password1");
    P::net().Inject(sid, PacketType::C2S_Login, login);
    P::Settle();
    {  // relogin also sends CreateCharacter: an existing character is loaded (gameserver_exp16_tests Relogin)
        C2S_CreateCharacter cc{};
        mmo::platform::CopyStr(cc.name, user);
        cc.characterClass = (uint8_t)CharacterClass::Warrior;
        P::net().Inject(sid, PacketType::C2S_CreateCharacter, cc);
        P::Settle();
    }
    return sid;
}

static bool Placeable(float x, float y)
{
    return pl::Standable(mmo::world::g_placementGrid.get(), x, y, tc::kPlayer) && !InRect(x, y);
}

// A grid of the live map's size: walls on the border and on every cell for which wall(x, y) holds.
template <typename F>
static std::shared_ptr<const tc::CollisionGrid> MakeGrid(F wall)
{
    const auto& live = mmo::world::g_placementGrid;
    const uint32_t W = live->Width(), H = live->Height();
    const uint8_t grass = mmo::world::CellByte((uint8_t)TileType::Grass), wallB = mmo::world::CellByte((uint8_t)TileType::Wall);
    std::vector<uint8_t> c((size_t)W * H, grass);
    for (uint32_t y = 0; y < H; ++y)
        for (uint32_t x = 0; x < W; ++x)
            if (x == 0 || y == 0 || x + 1 == W || y + 1 == H || wall((int)x, (int)y)) c[(size_t)y * W + x] = wallB;
    return tc::CollisionGrid::Create(live->Map(), live->Revision(), W, H, c);
}

static void Run()
{
    // ---- (2) respawn anchor re-validated after LoadPortals ----
    CHECK(mmo::world::g_placementGrid != nullptr);
    CHECK(pl::g_portalSourceRects.size() == 1);
    CHECK(!InRect(P::RespawnX(), P::RespawnY()));
    CHECK(Placeable(P::RespawnX(), P::RespawnY()));
    std::printf("respawn anchor after LoadPortals: (%.2f,%.2f)\n", P::RespawnX(), P::RespawnY());
    const float rx = P::RespawnX(), ry = P::RespawnY();
    P::SetRespawn(50.5f, 50.5f);  // a stale (pre-portal) anchor inside the rect is moved out again
    CHECK(P::Revalidate());
    CHECK(Placeable(P::RespawnX(), P::RespawnY()));
    std::printf("stale anchor (50.5,50.5) re-validated to (%.2f,%.2f)\n", P::RespawnX(), P::RespawnY());
    P::SetRespawn(rx, ry);
    CHECK(pl::g_stats.inPortal == 0);

    // ---- (1) PlacePlayer end to end: new character at the configured start (inside the rect) ----
    const uint32_t a = Join("spawnresa", true);
    PlayerEntity* pa = Player(a);
    CHECK(pa != nullptr);
    if (!pa) return;
    std::printf("created character placed at (%.2f,%.2f)\n", pa->x, pa->y);
    CHECK(Placeable(pa->x, pa->y));
    CHECK(pl::g_stats.inPortal == 0);

    // direct: a standable point inside the rect is moved out (Moved), in_portal stays 0
    pa->x = 50.5f;
    pa->y = 50.5f;
    CHECK(pl::Standable(mmo::world::g_placementGrid.get(), 50.5f, 50.5f, tc::kPlayer));  // standable, only the rect bans it
    CHECK(P::Place(*pa) == pl::PlayerPlace::Moved);
    CHECK(Placeable(pa->x, pa->y));
    CHECK(pl::g_stats.inPortal == 0);

    // restored position inside the rect (logout save, relogin): ApplyRecord -> PlacePlayer moves it out
    pa->x = 52.25f;
    pa->y = 48.75f;
    P::net().InjectDisconnect(a);
    P::Settle(8);
    CHECK(Player(a) == nullptr);
    const uint32_t a2 = Join("spawnresa", false);
    PlayerEntity* pa2 = Player(a2);
    CHECK(pa2 != nullptr);
    if (pa2) {
        std::printf("relogin (saved 52.25,48.75) placed at (%.2f,%.2f)\n", pa2->x, pa2->y);
        CHECK(Placeable(pa2->x, pa2->y));
    }
    CHECK(pl::g_stats.inPortal == 0);
    P::Emit();  // [PLACEMENT-METRICS] ... "in_portal":0

    // ---- (3) GM /goto ----
    if (!pa2) return;
    pa2->gmLevel = (uint8_t)mmo::persist::kMaxGmLevel;
    auto r = P::Gm(a2, "/goto 1 50.5 50.5");  // into the portal rect -> resolved outside it
    std::printf("goto rect: %s -> (%.2f,%.2f)\n", r.second.c_str(), pa2->x, pa2->y);
    CHECK(r.first);
    CHECK(Placeable(pa2->x, pa2->y));

    auto live = mmo::world::g_placementGrid;
    // blocked block around (20,20); everything else walkable: resolvable -> nearest standable
    mmo::world::g_placementGrid = MakeGrid([](int x, int y) { return x >= 15 && x <= 25 && y >= 15 && y <= 25; });
    CHECK(mmo::world::g_placementGrid != nullptr);
    r = P::Gm(a2, "/goto 1 20.5 20.5");
    std::printf("goto blocked: %s -> (%.2f,%.2f)\n", r.second.c_str(), pa2->x, pa2->y);
    CHECK(r.first);
    CHECK(Placeable(pa2->x, pa2->y));
    CHECK(pa2->x == 20.5f && pa2->y == 14.5f);  // nearest standable centre (ties: smaller y)

    // unresolvable (only the far corner walkable): refused, GM-visible message, NOT moved
    mmo::world::g_placementGrid = MakeGrid([](int x, int y) { return !(x >= 90 && y >= 90); });
    CHECK(mmo::world::g_placementGrid != nullptr);
    const float bx = pa2->x, by = pa2->y;
    const auto failedBefore = pl::g_stats.failed;
    r = P::Gm(a2, "/goto 1 10.5 10.5");
    std::printf("goto unresolvable: %s -> (%.2f,%.2f)\n", r.second.c_str(), pa2->x, pa2->y);
    CHECK(!r.first);
    CHECK(r.second.rfind("refused:placement|", 0) == 0);
    CHECK(r.second.find("not moved") != std::string::npos);
    CHECK(pa2->x == bx && pa2->y == by);
    CHECK(pl::g_stats.failed == failedBefore + 1);

    // /summon of another player to a GM standing on blocked terrain with no standable cell nearby: refused
    const uint32_t b = Join("spawnresb", true);  // placed with the corner-only grid: unresolvable -> anchor fallback
    PlayerEntity* pb = Player(b);
    CHECK(pb != nullptr);
    if (pb) {
        const float sx = pb->x, sy = pb->y;
        r = P::Gm(a2, "/summon spawnresb");
        std::printf("summon unresolvable: %s\n", r.second.c_str());
        CHECK(!r.first);
        CHECK(r.second.rfind("refused:placement|", 0) == 0);
        CHECK(pb->x == sx && pb->y == sy);
    }
    // restore the live grid: summon now succeeds next to the GM, outside the rect
    mmo::world::g_placementGrid = live;
    if (pb) {
        r = P::Gm(a2, "/summon spawnresb");
        CHECK(r.first);
        CHECK(Placeable(pb->x, pb->y));
    }
    CHECK(pl::g_stats.inPortal == 0);
}

int main(int argc, char** argv)
{
    if (argc < 2) { std::printf("usage: gameserver_spawn_placement_tests <scratch dir>\n"); return 2; }
#ifdef SPAWN_PLACEMENT_MUTANT_NO_PORTAL_FILTER
    const std::string tag = "gameserver_spawn_placement_mutant";
#elif defined(SPAWN_START_MUTANT_SKIP_REVALIDATION)
    const std::string tag = "gameserver_spawn_start_mutant";
#else
    const std::string tag = "gameserver_spawn_placement";
#endif
    const std::string mode = argc >= 3 ? argv[2] : "";
    const std::string tagm = mode.empty() ? tag : tag + "_" + mode;  // modes run as separate ctest entries: own files
    const std::string db = std::string(argv[1]) + "/" + tagm + ".db";
    const std::string table = std::string(argv[1]) + "/" + tagm + "_portals.txt";
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    { std::ofstream f(table, std::ios::binary); f << kTable; }
    if (mode == "nogridcover") {
        // no grid + rects covering the whole map: no cell centre outside every rect -> startup refused, code 2.
        const std::string cover = std::string(argv[1]) + "/" + tagm + "_cover_portals.txt";
        { std::ofstream f(cover, std::ios::binary); f << kCoverTable; }
        auto o = P::Opt(db, cover);
        o.mapValidate = GameServer::Options::MapValidate::Off;
        const bool ok = P::Init(o);
        std::printf("nogridcover: Initialize=%d StartupFailureCode=%d grid=%d rects=%zu\n", (int)ok, P::FailureCode(),
            (int)(mmo::world::g_placementGrid != nullptr), pl::g_portalSourceRects.size());
        CHECK(!ok);
        CHECK(P::FailureCode() == 2);
        CHECK(mmo::world::g_placementGrid == nullptr);
        CHECK(pl::g_portalSourceRects.size() == 4);
        if (ok) P::Shutdown();
        std::remove(cover.c_str());
        std::remove(table.c_str());
        std::printf("gameserver_spawn_placement_tests(%s): %d checks passed, %d failed\n", mode.c_str(), g_pass, g_fail);
        return g_fail == 0 ? 0 : 1;
    }
    if (mode == "nogrid" || mode == "norects") {
        // (5) revalidation skipped: startup succeeds.
        auto o = P::Opt(db, table);
        if (mode == "nogrid") o.mapValidate = GameServer::Options::MapValidate::Off;
        else o.portalTablePath.clear();
        const bool ok = P::Init(o);
        CHECK(ok);
        if (!ok) { std::printf("FAIL: Initialize failed (%s)\n", mode.c_str()); return 1; }
        std::printf("%s: grid=%d rects=%zu respawn=(%.2f,%.2f)\n", mode.c_str(), (int)(mmo::world::g_placementGrid != nullptr),
            pl::g_portalSourceRects.size(), P::RespawnX(), P::RespawnY());
        if (mode == "nogrid") {
            CHECK(mmo::world::g_placementGrid == nullptr);
            CHECK(pl::g_portalSourceRects.size() == 1);
            CHECK(!InRect(P::RespawnX(), P::RespawnY()));  // moved out even without a grid
            CHECK(!pl::InAnyRect(pl::g_portalSourceRects, P::RespawnX(), P::RespawnY()));
            CHECK(P::RespawnX() == 49.5f && P::RespawnY() == 46.5f);  // nearest centre (ties: smaller y, then x)
            CHECK(P::RespawnX() >= 0.f && P::RespawnX() < 100.f && P::RespawnY() >= 0.f && P::RespawnY() < 100.f);
            CHECK(P::Revalidate());  // idempotent: already outside
            CHECK(P::RespawnX() == 49.5f && P::RespawnY() == 46.5f);
        } else {
            CHECK(mmo::world::g_placementGrid != nullptr);
            CHECK(pl::g_portalSourceRects.empty());
            CHECK(pl::Standable(mmo::world::g_placementGrid.get(), P::RespawnX(), P::RespawnY(), tc::kPlayer));
            CHECK(P::Revalidate());
        }
        P::Shutdown();
        std::remove(table.c_str());
        std::printf("gameserver_spawn_placement_tests(%s): %d checks passed, %d failed\n", mode.c_str(), g_pass, g_fail);
        return g_fail == 0 ? 0 : 1;
    }
    {  // (4) unsolvable respawn anchor after LoadPortals -> startup refused with code 2
        const std::string cover = std::string(argv[1]) + "/" + tag + "_cover_portals.txt";
        { std::ofstream f(cover, std::ios::binary); f << kCoverTable; }
        const std::string cdb = std::string(argv[1]) + "/" + tag + "_cover.db";
        for (const char* sfx : { "", "-wal", "-shm" }) std::remove((cdb + sfx).c_str());
        auto o = P::Opt(cdb, cover);
#ifdef SPAWN_START_MUTANT_SKIP_REVALIDATION
        o.mapValidate = GameServer::Options::MapValidate::Off;  // mutant: no grid -> revalidation skipped
#endif
        const bool ok = P::Init(o);
        std::printf("cover table: Initialize=%d StartupFailureCode=%d rects=%zu\n", (int)ok, P::FailureCode(),
            pl::g_portalSourceRects.size());
        CHECK(!ok);
        CHECK(P::FailureCode() == 2);
        CHECK(pl::g_portalSourceRects.size() == 4);
        std::remove(cover.c_str());
        if (ok) {  // unexpected success opened the stores: stop here instead of initializing twice
            P::Shutdown();
            std::printf("gameserver_spawn_placement_tests: %d checks passed, %d failed\n", g_pass, g_fail);
            return 1;
        }
    }
    if (!P::gs().Initialize(P::Opt(db, table))) { std::printf("FAIL: Initialize failed\n"); return 1; }
    Run();
    P::Shutdown();
    std::remove(table.c_str());
    std::printf("gameserver_spawn_placement_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
