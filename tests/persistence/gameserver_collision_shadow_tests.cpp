// Terrain collision SHADOW mode wired into GameServer (owner: Claude). Usage: gameserver_collision_shadow_tests <scratch dir>
// Proves: (1) Shadow never changes authoritative movement: the same move script through both entrances (legacy C2S_Move
// and Motion v1 C2S_MoveInput) gives bit-identical positions and credit in Off and Shadow; (2) a move into a known
// formula-map wall (Tree) is still ACCEPTED by legacy while Shadow counts a disagreement with that cell; (3) the monster
// A* diagnostic runs and never writes a monster field; (4) startup refusals (map edge > 4096). Real GameServer + SQLite,
// the in-process fake transport of gameserver_motion_tests (copied: each test file is a standalone executable).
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

#include <algorithm>
#include <set>

using namespace mmo;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); std::fflush(stdout); } } while (0)

struct GameServerTestPeer {
    static GameServer& gs() { return GameServer::GetInstance(); }
    static NetworkManager& net() { return NetworkManager::GetInstance(); }
    static GameServer::Options Opt(const std::string& db)
    {
        GameServer::Options o;
        o.allowUnpinnedCapsForTest = true;
        o.dbPath = db;
        o.kdfIterations = 1000;
        o.monsters = 2;
        o.seed = 7;
        o.nodeId = 1;
        o.bootId = 0x5679;
        return o;
    }
    static bool Start(const std::string& db) { return gs().Initialize(Opt(db)); }
    static void Pump() { gs().PumpIngress(); }
    static void Settle(int rounds = 4)
    {
        for (int i = 0; i < rounds; i++) { Pump(); gs().persistence->Flush(); }
        Pump();
    }
    static void Shutdown() { gs().ShutdownGracefully(); }
    static bool SetMode(mmo::world::CollisionMode m, int mapSize = 100)
    {
        GameServer::Options o;
        o.collisionMode = m;
        o.mapSize = mapSize;
        o.mapId = 1;
        return gs().InitCollisionShadow(o);
    }
    static mmo::world::CollisionMode Mode() { return gs().collisionMode; }
    static const mmo::world::CollisionShadowStats& Stats() { return gs().collisionShadow; }
    static void StepAt(uint64_t now)
    {
        gs().motionTick.Advance();
        gs().ApplyMotionInputs(now);
        gs().FlushWorldSync();
    }
    static void MonsterDiag() { gs().CollisionShadowMonsters(); }
};
using P = GameServerTestPeer;

static PlayerEntity* Player(uint32_t sid) { return PlayerManager::GetInstance().GetPlayer(sid); }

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
    cc.characterClass = (uint8_t)CharacterClass::Warrior;
    P::net().Inject(sid, PacketType::C2S_CreateCharacter, cc);
    P::Settle();
    return sid;
}
static void OptIn(uint32_t sid)
{
    C2S_MotionCapabilities c{};
    c.version = 1;
    P::net().Inject(sid, PacketType::C2S_MotionCapabilities, c);
    P::Pump();
}
static void LegacyMove(uint32_t sid, float x, float y)
{
    C2S_Move m{};
    m.x = x;
    m.y = y;
    m.direction = 3;
    P::net().Inject(sid, PacketType::C2S_Move, m);
    P::Pump();
}
static void MoveInput(uint32_t sid, uint32_t seq, float x, float y)
{
    C2S_MoveInput in{};
    in.seq = seq;
    in.x = x;
    in.y = y;
    in.direction = 3;
    in.clientTimeMs = 0xffff;
    P::net().Inject(sid, PacketType::C2S_MoveInput, in);
    P::Pump();
}

// Pose = position + movement credit, compared bit for bit.
struct Pose { float x, y; uint64_t at; double dist; };
static Pose PoseOf(uint32_t sid)
{
    const PlayerEntity* p = Player(sid);
    return p ? Pose{ p->x, p->y, p->movement.updatedAt, p->movement.distance } : Pose{ 0, 0, 0, 0 };
}
static bool Same(const Pose& a, const Pose& b)
{
    return std::memcmp(&a.x, &b.x, sizeof(float)) == 0 && std::memcmp(&a.y, &b.y, sizeof(float)) == 0 && a.at == b.at &&
           std::memcmp(&a.dist, &b.dist, sizeof(double)) == 0;
}
static void Reset(uint32_t sid, float x, float y)
{
    PlayerEntity* p = Player(sid);
    if (!p) return;
    p->x = x;
    p->y = y;
    p->movement.updatedAt = 0;  // elapsed clamps to 250 ms: deterministic credit whatever NowMs is
    p->movement.distance = 0;
}

// A formula-map Tree with free (Grass/Path) west and east neighbours and free rows above/below: the wall to walk into.
static bool FindTree(int& tx, int& ty)
{
    using namespace mmo::world;
    const int W = 100;
    auto free = [&](int x, int y) { return (CellByte(FormulaTile(x, y, W, W)) & TerrainCollision::kPlayer) == 0; };
    for (int y = 30; y < 70; ++y)
        for (int x = 30; x < 70; ++x)
            if (FormulaTile(x, y, W, W) == (uint8_t)TileType::Tree && free(x - 1, y) && free(x - 2, y) && free(x - 1, y - 1) &&
                free(x - 1, y + 1) && free(x - 2, y - 1) && free(x - 2, y + 1))
            { tx = x; ty = y; return true; }
    return false;
}

// Move script (both entrances), from a fixed start west of the tree toward and into it; returns the final poses.
static void Script(uint32_t legacy, uint32_t motion, float sx, float sy, float wallX, std::vector<Pose>& out)
{
    Reset(legacy, sx, sy);
    Reset(motion, sx, sy);
    const float targets[][2] = { { wallX + 0.25f, sy }, { sx + 0.3f, sy - 0.4f }, { wallX + 0.6f, sy + 0.1f }, { sx, sy } };
    static uint32_t seq = 1000;  // Motion v1 drops non-increasing seq: keep counting across scripts
    uint64_t now = 1000000;
    for (auto& t : targets) {
        LegacyMove(legacy, t[0], t[1]);
        Pose lp = PoseOf(legacy);
        lp.at = 0;  // the legacy entrance stamps NowMs (differs between runs); position + credit are compared
        out.push_back(lp);
        MoveInput(motion, seq++, t[0], t[1]);
        P::StepAt(now);
        now += 250;
        out.push_back(PoseOf(motion));
        // replenish deterministically for the next step (legacy entrance uses NowMs)
        Player(legacy)->movement.updatedAt = 0;
    }
}

static void Run()
{
    int tx = 0, ty = 0;
    CHECK(FindTree(tx, ty));
    std::printf("known wall: Tree cell (%d,%d)\n", tx, ty);
    const uint32_t a = Join("shadowlegacy");
    const uint32_t b = Join("shadowmotion");
    OptIn(b);
    CHECK(Player(a) && Player(b));
    if (!Player(a) || !Player(b)) return;
    const float sx = (float)tx - 0.5f, sy = (float)ty + 0.5f;  // centre of the free cell west of the tree
    const float wallX = (float)tx;                             // west face of the tree cell

    // ---- (1) Off vs Shadow: bit-identical authoritative movement ----
    CHECK(P::Mode() == mmo::world::CollisionMode::Off);
    std::vector<Pose> off, shadow;
    Script(a, b, sx, sy, wallX, off);
    CHECK(P::Stats().attempted == 0);  // Off never evaluates
    CHECK(P::SetMode(mmo::world::CollisionMode::Shadow));
    CHECK(P::Mode() == mmo::world::CollisionMode::Shadow);
    Script(a, b, sx, sy, wallX, shadow);
    CHECK(off.size() == shadow.size() && off.size() == 8);
    bool identical = off.size() == shadow.size();
    for (size_t i = 0; identical && i < off.size(); ++i) identical = Same(off[i], shadow[i]);
    CHECK(identical);
    for (size_t i = 0; i < off.size() && i < shadow.size(); ++i)
        std::printf("  step %zu off (%.6f,%.6f d=%.6f) shadow (%.6f,%.6f d=%.6f)\n", i, off[i].x, off[i].y, off[i].dist,
            shadow[i].x, shadow[i].y, shadow[i].dist);
    // legacy really entered the tree cell (accepted), so Shadow must have seen disagreements there
    bool enteredWall = false;
    for (const Pose& p : shadow) if ((int)std::floor(p.x) == tx && (int)std::floor(p.y) == ty) enteredWall = true;
    CHECK(enteredWall);
    const auto& st = P::Stats();
    std::printf("shadow stats: %s\n", st.Json().c_str());
    CHECK(st.attempted == 8 && st.evaluated + st.gapCanonical + st.gapInvalid + st.gapMissingGrid == 8);
    CHECK(st.evaluated >= 2 && st.legacyAccepted == 8);
    CHECK(st.Disagreements() >= 2);  // one per entrance at least
    CHECK(st.terrainHit >= 2);
    bool cellSeen = false;
    for (size_t i = 0; i < std::min<uint64_t>(st.recentCount, mmo::world::CollisionShadowStats::kRecent); ++i)
        if (st.recent[i].cellX == tx && st.recent[i].cellY == ty) cellSeen = true;
    CHECK(cellSeen);
    // both sessions reported
    std::set<uint32_t> sessions;
    for (size_t i = 0; i < std::min<uint64_t>(st.recentCount, mmo::world::CollisionShadowStats::kRecent); ++i) sessions.insert(st.recent[i].session);
    CHECK(sessions.count(a) == 1 && sessions.count(b) == 1);

    // ---- (2) single known-wall move: accepted, counted ----
    const uint64_t before = st.Disagreements();
    Reset(a, wallX - 0.5f, sy);
    LegacyMove(a, wallX + 0.25f, sy);
    CHECK(Player(a)->x == wallX + 0.25f);  // legacy accepted the full move into the tree cell
    CHECK(st.Disagreements() == before + 1);
    CHECK(st.recent[(st.recentCount - 1) % mmo::world::CollisionShadowStats::kRecent].cellX == tx);
    CHECK(st.recent[(st.recentCount - 1) % mmo::world::CollisionShadowStats::kRecent].kind == mmo::world::CollisionShadowStats::WouldClip);

    // ---- (3) monster A* diagnostic: read-only ----
    auto& monsters = MonsterManager::GetInstance().GetMonsters();
    CHECK(!monsters.empty());
    struct M { float x, y, px, py; uint32_t aggro; int32_t hp; bool alive; };
    std::vector<M> snap;
    for (auto& m : monsters) {
        m.aggroTarget = a;  // chase the legacy player: exercises the A* comparison
        snap.push_back({ m.x, m.y, m.patrolX, m.patrolY, m.aggroTarget, m.hp, m.isAlive });
    }
    P::MonsterDiag();
    bool untouched = snap.size() == monsters.size();
    for (size_t i = 0; untouched && i < snap.size(); ++i) {
        const auto& m = monsters[i];
        untouched = m.x == snap[i].x && m.y == snap[i].y && m.patrolX == snap[i].px && m.patrolY == snap[i].py &&
                    m.aggroTarget == snap[i].aggro && m.hp == snap[i].hp && m.isAlive == snap[i].alive;
    }
    CHECK(untouched);
    uint64_t paths = 0;
    for (auto n : st.pathStatus) paths += n;
    CHECK(st.monsterChecks >= monsters.size() && st.monsterChaseChecks >= 1 && paths == st.monsterChaseChecks);
    std::printf("monster diag: %s\n", st.Json().c_str());
    for (auto& m : monsters) m.aggroTarget = 0;

    // ---- (4) startup refusal + back to Off ----
    CHECK(!P::SetMode(mmo::world::CollisionMode::Shadow, 5000));  // edge > 4096 refused
    CHECK(P::SetMode(mmo::world::CollisionMode::Shadow, 4096));
    CHECK(P::SetMode(mmo::world::CollisionMode::Off));
    CHECK(P::Stats().attempted == 0);
    Reset(a, wallX - 0.5f, sy);
    LegacyMove(a, wallX + 0.25f, sy);
    CHECK(Player(a)->x == wallX + 0.25f && P::Stats().attempted == 0);
}

int main(int argc, char** argv)
{
    if (argc < 2) { std::printf("usage: gameserver_collision_shadow_tests <scratch dir>\n"); return 2; }
    const std::string db = std::string(argv[1]) + "/gameserver_collision_shadow.db";
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    if (!P::Start(db)) { std::printf("FAIL: Initialize failed\n"); return 1; }
    Run();
    P::Shutdown();
    std::printf("gameserver_collision_shadow_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
