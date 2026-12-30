// Lane edin: real GameServer adoption of the map-3 Edinburgh Castle City layout. Usage: gameserver_edinburgh_layout_tests <scratch dir>
// Proves on the real GameServer (fake transport, SQLite): (1) map 3 @200x200 SendMapData ships 40000 tiles equal to
// EdinburghCityLayout::TileAt; (2) the collision-shadow grid and the spawn-placement grid built at startup are the same
// per-map grid (moat/wall block, bridges pass); (3) the resolved respawn point stays on the plaza; (4) maps 1 and 2
// SendMapData bytes are byte-identical to the pre-lane inline formula. Fake transport copied from
// gameserver_collision_shadow_tests.cpp (each test file is a standalone executable).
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

using namespace mmo;
namespace el = EdinburghCityLayout;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); std::fflush(stdout); } } while (0)

// Verbatim copy of GameServer::SendMapData's inline formula at base ad4fe9f (the "before" bytes).
static std::uint8_t Golden(int x, int y, int W, int H)
{
    if (x == 0 || y == 0 || x == W - 1 || y == H - 1) return (std::uint8_t)TileType::Wall;
    if (x % 20 == 0 || y % 20 == 0) return (std::uint8_t)TileType::Path;
    if ((x * 7 + y * 13) % 37 == 0) return (std::uint8_t)TileType::Tree;
    if ((x * 11 + y * 17) % 53 == 0) return (std::uint8_t)TileType::Rock;
    if ((x * 3 + y * 5) % 71 == 0) return (std::uint8_t)TileType::Water;
    return (std::uint8_t)TileType::Grass;
}

struct GameServerTestPeer {
    static GameServer& gs() { return GameServer::GetInstance(); }
    static GameServer::Options Opt(const std::string& db)
    {
        GameServer::Options o;
        o.allowUnpinnedCapsForTest = true;
        o.dbPath = db;
        o.kdfIterations = 1000;
        o.monsters = 2;
        o.seed = 7;
        o.nodeId = 1;
        o.bootId = 0x5680;
        o.mapId = 3;
        o.mapSize = 200;
        return o;
    }
    static bool Start(const std::string& db) { return gs().Initialize(Opt(db)); }
    static void Shutdown() { gs().ShutdownGracefully(); }
    // Header + tile frames SendMapData produced for (mapId, W) on this process.
    static bool Capture(std::uint32_t mapId, int W, S2C_MapData& header, std::vector<char>& tiles)
    {
        gs().mapContext.mapId = mapId;
        ::world::g_width = ::world::g_height = W;
        auto s = std::make_shared<NetworkSession>(900u + mapId);
        const size_t mark = g_net.Mark();
        gs().SendMapData(s);
        const auto ev = g_net.Since(mark);
        if (ev.size() != 2 || ev[0].type != PacketType::S2C_MapData || ev[1].type != PacketType::S2C_MapData ||
            ev[0].payload.size() != sizeof(S2C_MapData)) return false;
        std::memcpy(&header, ev[0].payload.data(), sizeof(header));
        tiles = ev[1].payload;
        return true;
    }
    static bool CollisionOn()
    {
        GameServer::Options o;
        o.collisionMode = mmo::world::CollisionMode::Shadow;
        o.mapSize = 200;
        o.mapId = 3;
        return gs().InitCollisionShadow(o);
    }
    static std::shared_ptr<const TerrainCollision::CollisionGrid> CollisionGrid() { return gs().collisionView.grid; }
    static void Restore() { ::world::g_width = ::world::g_height = 200; gs().mapContext.mapId = 3; }
    static void Respawn(float& x, float& y) { x = gs().respawnPointX; y = gs().respawnPointY; }
};
using P = GameServerTestPeer;

static void Run()
{
    // Startup (map 3, 200x200, map-validate warn) built the placement grid from the per-map source.
    const auto placement = mmo::world::g_placementGrid;
    CHECK(placement != nullptr);
    float rx = 0, ry = 0;
    P::Respawn(rx, ry);
    std::printf("map 3 respawn point (%.2f,%.2f)\n", rx, ry);
    CHECK((int)rx == el::Plaza.x && (int)ry == el::Plaza.y);

    // (1) map 3 SendMapData == TileAt, all 40000 tiles.
    S2C_MapData h{};
    std::vector<char> tiles;
    CHECK(P::Capture(3, 200, h, tiles));
    CHECK(h.mapId == 3 && h.width == 200 && h.height == 200 && h.tileCount == 40000 && tiles.size() == 40000);
    long diff = 0;
    for (int y = 0; y < 200 && tiles.size() == 40000; ++y)
        for (int x = 0; x < 200; ++x)
            if ((std::uint8_t)tiles[(size_t)y * 200 + x] != (std::uint8_t)el::TileAt(x, y)) ++diff;
    std::printf("map 3 SendMapData: %zu tiles, %ld differ from TileAt\n", tiles.size(), diff);
    CHECK(diff == 0);
    CHECK(el::Matches(3, 200, 200, [&](int x, int y) { return (std::uint8_t)tiles[(size_t)y * 200 + x]; }));

    // (2) collision grid and placement grid agree with the shipped bytes (moat/wall block, bridges pass).
    CHECK(P::CollisionOn());
    const auto collision = P::CollisionGrid();
    CHECK(collision != nullptr);
    long gridDiff = 0;
    for (const auto& g : { placement, collision }) {
        if (!g) continue;
        for (int y = 0; y < 200; ++y)
            for (int x = 0; x < 200; ++x)
                if (g->Blocked(x, y, TerrainCollision::kPlayer) != !el::Walkable(el::TileAt(x, y))) ++gridDiff;
    }
    std::printf("map 3 collision+placement grids: %ld walkability differences\n", gridDiff);
    CHECK(gridDiff == 0);
    if (collision) {
        CHECK(collision->Blocked(el::MoatOuter.left + 1, el::MoatOuter.top + 1, TerrainCollision::kPlayer));
        CHECK(collision->Blocked(el::Island.left, el::Island.top + 3, TerrainCollision::kPlayer));
        for (const auto& b : el::Bridges) CHECK(!collision->Blocked(b.left, b.top, TerrainCollision::kPlayer));
    }

    // (4) maps 1 and 2 byte-identical to the legacy formula (100x100 and 200x200).
    for (std::uint32_t map : { 1u, 2u })
        for (int W : { 100, 200 }) {
            CHECK(P::Capture(map, W, h, tiles));
            long d = 0;
            for (int y = 0; y < W; ++y)
                for (int x = 0; x < W; ++x)
                    if ((size_t)y * W + x >= tiles.size() || (std::uint8_t)tiles[(size_t)y * W + x] != Golden(x, y, W, W)) ++d;
            std::printf("map %u %dx%d SendMapData: %zu tiles, %ld differ from legacy\n", map, W, W, tiles.size(), d);
            CHECK(h.mapId == map && (int)h.width == W && tiles.size() == (size_t)W * W && d == 0);
        }
    P::Restore();
}

int main(int argc, char** argv)
{
    if (argc < 2) { std::printf("usage: gameserver_edinburgh_layout_tests <scratch dir>\n"); return 2; }
    const std::string db = std::string(argv[1]) + "/gameserver_edinburgh_layout.db";
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    if (!P::Start(db)) { std::printf("FAIL: Initialize failed\n"); return 1; }
    Run();
    P::Shutdown();
    std::printf("gameserver_edinburgh_layout_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
