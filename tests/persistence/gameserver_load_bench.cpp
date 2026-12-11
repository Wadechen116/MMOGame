// Legacy-protocol load baseline (owner: Claude). Usage: gameserver_load_bench <scratch dir>
// N players (50/100/200) in ONE AOI area of a real GameServer (SQLite store, in-process fake transport of
// map_social_core_tests / gameserver_combat_tests, MMO_GAMESERVER_TEST_SEAM). Scenarios: idle, all moving
// (one C2S_Move per player per tick), moving + attacking one monster every 500 ms, and "spread": N players split
// into 4 groups in 4 distant AOI areas (map corners), each group moving + attacking its own monster. 300 measured ticks at 30 Hz
// (real time) after warm-up. Counts downstream TCP payload bytes (PacketHeader + body; no TCP/IP framing) per
// session and packet type, upstream injected bytes, and the wall time of SimulationTick (incl. FlushWorldSync).
// Motion v1 variants (v1 move / v1 move+atk / v1 spread4): the same bots, every session opted in
// (C2S_MotionCapabilities), moving with C2S_MoveInput and attacking with C2S_ActionV1. N=200 also runs v1 move and
// v1 spread4 at snapshot interval 2 ("iv2").
// Manual benchmark: built only with -DMMO_ENABLE_BENCH=ON, not registered with ctest.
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

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

// ---------------------------------------------------------------- fake transport (counting only) ------------------

static constexpr int kTypeBase = 1001, kTypeCount = 40;
struct DownCounters {
    uint64_t bytes[kTypeCount] = {}, packets[kTypeCount] = {}, other = 0, sends = 0;
    void Reset() { *this = DownCounters{}; }
};
static DownCounters g_down;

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
    // Walks the framed byte stream (a world-sync flush concatenates frames) and counts each frame by type.
    void QueueSend(const void* data, size_t size)
    {
        if (!IsLive() || size == 0) return;
        g_down.sends++;
        const char* p = (const char*)data;
        size_t at = 0;
        while (at + sizeof(PacketHeader) <= size) {
            PacketHeader h;
            std::memcpy(&h, p + at, sizeof(h));
            const size_t frame = sizeof(h) + h.size;
            const int t = (int)h.type - kTypeBase;
            if (t >= 0 && t < kTypeCount) { g_down.bytes[t] += frame; g_down.packets[t]++; }
            else g_down.other += frame;
            at += frame;
        }
    }
    void Disconnect() { closeRequested.exchange(true); }
};

class NetworkManager
{
public:
    static NetworkManager& GetInstance() { static NetworkManager m; return m; }
    bool Initialize(uint16_t) { return true; }
    bool ConfigureGatewayIngress(const mmo::net::GatewayIngressConfig&) { return true; }
    void PublishGatewayAuthority(const mmo::net::GatewayAuthoritySnapshot&) {}
    void ClearGatewayAuthority() {}
    void Update()
    {
        std::vector<Input> work;
        work.swap(inputs_);
        for (auto& in : work) {
            auto it = sessions_.find(in.session);
            if (it == sessions_.end()) continue;
            auto s = it->second;
            if (in.kind == Input::Kind::Connect) { if (onConnect) onConnect(s); continue; }
            if (!s->IsLive()) continue;
            upBytes += sizeof(PacketHeader) + in.payload.size();
            upPackets++;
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

    // ---- bench driver ----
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
    void TouchAll(uint64_t now) { for (auto& kv : sessions_) kv.second->lastHeartbeat = now; }
    size_t LiveCount() const { size_t n = 0; for (auto& kv : sessions_) n += kv.second->IsLive(); return n; }

    uint64_t upBytes = 0, upPackets = 0;
    std::function<void(std::shared_ptr<NetworkSession>)> onConnect;
    std::function<void(std::shared_ptr<NetworkSession>, PacketType, const char*, size_t)> onReceive;
    std::function<void(std::shared_ptr<NetworkSession>)> onDisconnect;

private:
    struct Input {
        enum class Kind { Connect, Packet } kind;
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

// Area: one 16x16 AOI cell [48,64)^2, so every player sees every other player (InterestManager radius 1 cell).
static constexpr float kAreaMin = 48.5f, kAreaMax = 63.5f, kMonX = 56.0f, kMonY = 56.0f;
// Spread: 4 group centres in cells (0,0), (5,0), (0,5), (5,5) of the 100x100 map: >= 5 cells apart, so no group sees
// another (radius 1 cell). Monster g+1 is pinned at centre g.
static constexpr int kGroups = 4;
static constexpr float kGroupX[kGroups] = { 8.0f, 88.0f, 8.0f, 88.0f }, kGroupY[kGroups] = { 8.0f, 8.0f, 88.0f, 88.0f };

struct GameServerTestPeer {
    static GameServer& gs() { return GameServer::GetInstance(); }
    static NetworkManager& net() { return NetworkManager::GetInstance(); }
    static bool Start(const std::string& db)
    {
        GameServer::Options o;
        o.allowUnpinnedCapsForTest = true;  // suites exercise non-release capability versions
        o.dbPath = db;
        o.kdfIterations = 1000;
        o.monsters = kGroups;  // monster 1 = single-area target; 1..4 = spread targets
        o.seed = 7;
        o.nodeId = 1;
        o.bootId = 0x5678;
        return gs().Initialize(o);
    }
    static void Pump() { gs().PumpIngress(); }
    static void Settle(int rounds = 4)
    {
        for (int i = 0; i < rounds; i++) { Pump(); gs().persistence->Flush(); }
        Pump();
    }
    static void Shutdown() { gs().ShutdownGracefully(); }
    static void SetSnapshotInterval(uint32_t n) { gs().motionSnapshotInterval = n; }
    static void OptOut(uint32_t sid) { gs().ForgetMotion(sid); }  // bench only: back to legacy for the next N
    static size_t MotionCount() { return gs().motion.size(); }
    static uint64_t SnapshotErrors() { return gs().motionSnapshotErrors; }
    static void Place(uint32_t sid, float x, float y)
    {
        PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(sid);
        if (!p) return;
        p->x = x;
        p->y = y;
        const auto key = mmo::core::MakeKey(mmo::core::EntityKind::Player, sid);
        gs().aoi.Upsert(key, x, y);
        gs().interest.MarkDirty(key);
    }
    // SimulationTick, step by step, with FlushWorldSync timed on its own (same order as GameServer::SimulationTick).
    static void Tick(uint64_t now, uint64_t& lastAutosave, uint64_t& lastHb, double& flushUs)
    {
        auto& g = gs();
        MonsterManager::GetInstance().Update();
        g.MarkMovedMonsters();
        g.ExpireGroundItems(now);
        g.motionTick.Advance();
        g.ApplyMotionInputs(now);  // Motion v1 sessions only (no-op for legacy)
        const auto f0 = std::chrono::steady_clock::now();
        g.FlushWorldSync();
        flushUs = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - f0).count();
        if (now - lastAutosave >= GameServer::AUTOSAVE_INTERVAL_MS) { g.AutosaveDirty(); lastAutosave = now; }
        if (now - lastHb > HEARTBEAT_INTERVAL_MS) { g.CheckTimeouts(); lastHb = now; }
    }
};
using P = GameServerTestPeer;

static uint32_t Join(const std::string& user)
{
    const uint32_t sid = P::net().Connect();
    C2S_Register reg{};
    mmo::platform::CopyStr(reg.username, user.c_str());
    mmo::platform::CopyStr(reg.password, "password1");
    P::net().Inject(sid, PacketType::C2S_Register, reg);
    P::Settle();
    C2S_Login login{};
    mmo::platform::CopyStr(login.username, user.c_str());
    mmo::platform::CopyStr(login.password, "password1");
    P::net().Inject(sid, PacketType::C2S_Login, login);
    P::Settle();
    C2S_CreateCharacter cc{};
    mmo::platform::CopyStr(cc.name, user.c_str());
    cc.characterClass = (uint8_t)CharacterClass::Warrior;
    P::net().Inject(sid, PacketType::C2S_CreateCharacter, cc);
    P::Settle();
    return sid;
}

static const char* TypeName(int t)
{
    static const char* names[] = { "LoginResult", "RegisterResult", "CharacterCreated", "MapData", "PlayerEnter",
        "PlayerLeave", "PlayerMove", "PlayerUpdate", "MonsterSpawn", "MonsterDie", "MonsterAttack", "DamageResult",
        "LevelUp", "ExpUpdate", "ItemDrop", "ItemPickup", "InventoryUpdate", "EquipUpdate", "ChatMessage", "GuildInfo",
        "GuildMemberUpdate", "GuildChat", "LeaderboardData", "DungeonEnter", "DungeonClear", "Error", "HeartbeatAck",
        "SocialDelivery", "SocialReady", "MotionReady", "SelfAck", "WorldSnapshot", "ActionResult", "CombatEvent",
        "TimeSync" };
    return t < (int)(sizeof(names) / sizeof(names[0])) ? names[t] : "?";
}

static double Pct(std::vector<double> v, double q)
{
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    size_t i = (size_t)std::ceil(q * v.size()) - 1;
    return v[std::min(i, v.size() - 1)];
}

struct Result {
    int n = 0, scenario = 0;
    double seconds = 0;
    DownCounters down;
    uint64_t upBytes = 0, upPackets = 0;
    std::vector<double> simUs, flushUs, ingressUs;
};

static const char* kScenarioName[] = { "", "idle", "move", "move+attack", "spread4", "v1 move", "v1 move+atk", "v1 spread4", "v1 move iv2", "v1 spr4 iv2" };

static Result RunScenario(const std::vector<uint32_t>& sids, int scenarioId, std::mt19937& rng)
{
    const bool v1 = scenarioId >= 5;
    // v1 move/move+atk/spread4 = legacy 2/3/4 bot behaviour; 8/9 = v1 move/spread4 at --motion-snapshot-interval 2
    const int scenario = scenarioId == 8 ? 2 : scenarioId == 9 ? 4 : v1 ? scenarioId - 3 : scenarioId;
    static uint32_t seq = 0;  // MoveInput seq / castSeq (monotonic per session: one counter for all is enough)
    constexpr int kWarmup = 60, kMeasure = 300;
    const uint64_t tickMs = 1000 / 30;  // GameServer::TICK_MS (private)
    std::uniform_real_distribution<float> area(kAreaMin, kAreaMax), nearMon(-1.4f, 1.4f);
    struct Bot { float tx, ty; };
    std::vector<Bot> bots(sids.size());
    auto pick = [&](Bot& b, size_t i) {
        if (scenario == 3) { b.tx = kMonX + nearMon(rng); b.ty = kMonY + nearMon(rng); }
        else if (scenario == 4) { b.tx = kGroupX[i % kGroups] + nearMon(rng); b.ty = kGroupY[i % kGroups] + nearMon(rng); }
        else { b.tx = area(rng); b.ty = area(rng); }
    };
    // Start positions: scenarios 3/4 start within attack range of their monster.
    for (size_t i = 0; i < sids.size(); i++) {
        pick(bots[i], i);
        P::Place(sids[i], bots[i].tx, bots[i].ty);
        pick(bots[i], i);
    }
    Result r;
    r.n = (int)sids.size();
    r.scenario = scenarioId;
    uint64_t lastAutosave = mmo::platform::NowMs(), lastHb = mmo::platform::NowMs();  // no autosave in the window
    auto next = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point measureStart;
    for (int tick = 0; tick < kWarmup + kMeasure; tick++) {
        next += std::chrono::milliseconds(tickMs);
        std::this_thread::sleep_until(next);
        const bool measuring = tick >= kWarmup;
        if (tick == kWarmup) {
            g_down.Reset();
            P::net().upBytes = P::net().upPackets = 0;
            measureStart = std::chrono::steady_clock::now();
        }
        const uint64_t now = mmo::platform::NowMs();
        P::net().TouchAll(now);
        // Keep the target monster alive and in place, and the players alive (monster AI hits back; no packets).
        for (uint32_t g = 0; g < (uint32_t)kGroups; g++)
            if (MonsterEntity* m = MonsterManager::GetInstance().GetMonster(g + 1)) {
                m->isAlive = true;
                m->hp = m->maxHp;
                m->x = (scenario != 4 && g == 0) ? kMonX : kGroupX[g];
                m->y = (scenario != 4 && g == 0) ? kMonY : kGroupY[g];
            }
        for (uint32_t sid : sids)
            if (PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(sid)) p->hp = p->currentStats.maxHp;

        if (scenario >= 2) {
            for (size_t i = 0; i < sids.size(); i++) {
                PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(sids[i]);
                if (p && std::hypot(p->x - bots[i].tx, p->y - bots[i].ty) < 0.2f) pick(bots[i], i);
                if (v1) {
                    C2S_MoveInput mi{};
                    mi.seq = ++seq;
                    mi.x = bots[i].tx;
                    mi.y = bots[i].ty;
                    mi.direction = (uint8_t)(i % 4);
                    mi.clientTimeMs = (uint16_t)now;
                    P::net().Inject(sids[i], PacketType::C2S_MoveInput, mi);
                    continue;
                }
                C2S_Move mv{};
                mv.x = bots[i].tx;
                mv.y = bots[i].ty;
                mv.direction = (uint8_t)(i % 4);
                P::net().Inject(sids[i], PacketType::C2S_Move, mv);
            }
        }
        if (scenario >= 3) {
            // Every 500 ms per player: the client attacks as soon as its 500 ms cooldown allows (15 x 33 ms ticks are
            // 495 ms, so a fixed 15-tick cadence would be rejected every other time); first attacks staggered.
            for (size_t i = 0; i < sids.size(); i++) {
                PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(sids[i]);
                if (p && tick >= (int)(i % 15) && now - p->lastAttackTime >= (uint64_t)PLAYER_ATTACK_COOLDOWN_MS) {
                    const uint32_t target = scenario == 4 ? (uint32_t)(i % kGroups) + 1 : 1;
                    if (v1) {
                        C2S_ActionV1 a{};
                        a.castSeq = ++seq;
                        a.kind = 1;
                        a.targetId = target;
                        P::net().Inject(sids[i], PacketType::C2S_ActionV1, a);
                        continue;
                    }
                    C2S_Attack a{};
                    a.targetId = target;
                    P::net().Inject(sids[i], PacketType::C2S_Attack, a);
                }
            }
        }
        const auto i0 = std::chrono::steady_clock::now();
        P::Pump();
        const auto i1 = std::chrono::steady_clock::now();
        double flushUs = 0;
        P::Tick(mmo::platform::NowMs(), lastAutosave, lastHb, flushUs);
        const auto i2 = std::chrono::steady_clock::now();
        if (measuring) {
            r.ingressUs.push_back(std::chrono::duration<double, std::micro>(i1 - i0).count());
            r.simUs.push_back(std::chrono::duration<double, std::micro>(i2 - i1).count());
            r.flushUs.push_back(flushUs);
        }
    }
    r.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - measureStart).count();
    r.down = g_down;
    r.upBytes = P::net().upBytes;
    r.upPackets = P::net().upPackets;
    return r;
}

static void Print(const std::vector<Result>& rs)
{
    std::printf("\n=== BENCH gameserver_load_bench (legacy protocol + Motion v1 variants) ===\n");
    std::printf("Bytes = TCP payload only (PacketHeader %zu B + body per frame); no TCP/IP/TLS overhead counted.\n", sizeof(PacketHeader));
    std::printf("idle/move/move+attack: all N players in one 16x16 AOI cell; spread4: N/4 players in each of 4 distant cells.\n"
                "300 measured ticks at 30 Hz real time after 60 warm-up ticks.\n");
    std::printf("Per-player rates = all downstream to the N sessions / N / measured seconds.\n\n");
    std::printf("%-4s %-12s %6s | %12s %10s %9s | %12s %10s | %8s %8s %8s | %8s %8s %8s | %8s %8s %8s\n",
        "N", "scenario", "secs", "down B/p/s", "pkt/p/s", "sends/p/s", "up B/s total", "up pkt/s",
        "sim p50", "sim p99", "sim max", "fws p50", "fws p99", "fws max", "ing p50", "ing p99", "ing max");
    for (const auto& r : rs) {
        uint64_t b = r.down.other, k = 0;
        for (int t = 0; t < kTypeCount; t++) { b += r.down.bytes[t]; k += r.down.packets[t]; }
        const double d = r.n * r.seconds;
        std::printf("%-4d %-12s %6.2f | %12.0f %10.1f %9.1f | %12.0f %10.1f | %8.1f %8.1f %8.1f | %8.1f %8.1f %8.1f | %8.1f %8.1f %8.1f\n",
            r.n, kScenarioName[r.scenario], r.seconds, b / d, k / d, r.down.sends / d, r.upBytes / r.seconds, r.upPackets / r.seconds,
            Pct(r.simUs, .5), Pct(r.simUs, .99), Pct(r.simUs, 1), Pct(r.flushUs, .5), Pct(r.flushUs, .99), Pct(r.flushUs, 1),
            Pct(r.ingressUs, .5), Pct(r.ingressUs, .99), Pct(r.ingressUs, 1));
    }
    std::printf("(times in microseconds; sim = SimulationTick incl. FlushWorldSync; fws = FlushWorldSync alone;\n"
                " ing = PumpIngress, where C2S handlers run and send their immediate combat packets)\n");
    std::printf("\nDownstream by packet type (B/p/s = bytes per player per second, pkt/p/s, share of bytes):\n");
    for (const auto& r : rs) {
        uint64_t total = r.down.other;
        for (int t = 0; t < kTypeCount; t++) total += r.down.bytes[t];
        const double d = r.n * r.seconds;
        std::printf("N=%-4d %-12s", r.n, kScenarioName[r.scenario]);
        bool any = false;
        for (int t = 0; t < kTypeCount; t++) {
            if (!r.down.packets[t]) continue;
            any = true;
            std::printf("\n    %-18s %12.0f B/p/s %10.1f pkt/p/s %6.1f%%", TypeName(t), r.down.bytes[t] / d, r.down.packets[t] / d,
                total ? 100.0 * r.down.bytes[t] / total : 0.0);
        }
        if (!any) std::printf(" (no downstream)");
        std::printf("\n");
    }
}

int main(int argc, char** argv)
{
    if (argc < 2) { std::printf("usage: gameserver_load_bench <scratch dir>\n"); return 2; }
    const std::string db = std::string(argv[1]) + "/gameserver_load_bench.db";
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    if (!P::Start(db)) { std::printf("FAIL: Initialize failed\n"); return 1; }
    std::mt19937 rng(12345);
    std::vector<uint32_t> sids;
    std::vector<Result> results;
    for (int n : { 50, 100, 200 }) {
        while ((int)sids.size() < n) {
            const uint32_t sid = Join("bench" + std::to_string(sids.size()));
            PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(sid);
            if (!p || !p->characterCreated) { std::printf("FAIL: join %zu\n", sids.size()); return 1; }
            sids.push_back(sid);
        }
        for (int sc = 1; sc <= 4; sc++) {
            results.push_back(RunScenario(sids, sc, rng));
            if (P::net().LiveCount() != sids.size()) { std::printf("FAIL: sessions dropped\n"); return 1; }
        }
        // All sessions opt in to Motion v1 (handshake outside the measured window), then the v1 variants.
        for (uint32_t sid : sids) {
            C2S_MotionCapabilities c{};
            c.version = 1;
            P::net().Inject(sid, PacketType::C2S_MotionCapabilities, c);
        }
        P::Pump();
        if (P::MotionCount() != sids.size()) { std::printf("FAIL: opt-in %zu/%zu\n", P::MotionCount(), sids.size()); return 1; }
        for (int sc = 5; sc <= 7; sc++) {
            results.push_back(RunScenario(sids, sc, rng));
            if (P::net().LiveCount() != sids.size()) { std::printf("FAIL: sessions dropped\n"); return 1; }
        }
        if (n == 200) {  // snapshot interval 2 (per-observer phase), same bots
            P::SetSnapshotInterval(2);
            for (int sc : { 8, 9 }) {
                results.push_back(RunScenario(sids, sc, rng));
                if (P::net().LiveCount() != sids.size()) { std::printf("FAIL: sessions dropped\n"); return 1; }
            }
            P::SetSnapshotInterval(1);
        }
        for (uint32_t sid : sids) P::OptOut(sid);  // next N starts legacy again
    }
    Print(results);
    std::printf("motion snapshot errors: %llu\n", (unsigned long long)P::SnapshotErrors());
    std::fflush(stdout);
    P::Shutdown();
    return 0;
}
