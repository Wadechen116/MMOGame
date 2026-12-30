// D-prep (owner: Claude). Usage: gameserver_dprep_tests <scratch dir> <required client build>
// (1) GameServer records the client build its C2S_ClientHello gate accepted, per session (HasAcceptedHello /
//     AcceptedClientBuild), for the default build 1 and for --required-client-build 2 (opt.requiredClientBuild).
// (2) The attacking monster id reaches GameServer::OnMonsterHitPlayer through MonsterManager::onPlayerDamaged
//     (test-seam counter), and the hit emits no new packet type. Fake transport copied from
//     gameserver_release_hello_tests (each test file is a standalone executable).
#define MMO_GAMESERVER_TEST_SEAM 1
#define MMO_GAMESERVER_FAKE_NETWORK 1
#ifndef MMO_USE_ASIO
#define MMO_USE_ASIO 1
#endif
#ifndef MMO_HAS_GATEWAY_INGRESS
#define MMO_HAS_GATEWAY_INGRESS 1
#endif


#include <Protocol.h>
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
        return id;
    }
    template <typename T>
    void Inject(uint32_t id, PacketType type, const T& payload)
    {
        Input in{ Input::Kind::Packet, id, type, {} };
        in.payload.assign((const char*)&payload, (const char*)&payload + sizeof(T));
        inputs_.push_back(std::move(in));
    }
    void InjectRaw(uint32_t id, PacketType type, const std::vector<char>& bytes)
    {
        inputs_.push_back({ Input::Kind::Packet, id, type, bytes });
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

#include <deque>
#include <filesystem>
#include <set>

using namespace mmo;


#include "GameServer.h"

#include <ClientReleaseRules.h>
#include <filesystem>

using namespace mmo;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); std::fflush(stdout); } } while (0)

struct GameServerTestPeer {
    static GameServer& gs() { return GameServer::GetInstance(); }
    static NetworkManager& net() { return NetworkManager::GetInstance(); }
    static bool Start(const std::string& db, uint32_t build)
    {
        GameServer::Options o;
        o.dbPath = db;
        o.kdfIterations = 1000;
        o.monsters = 2;
        o.seed = 7;
        o.nodeId = 1;
        o.bootId = 0x4d50;
        o.autoRespawnMs = 0;
        o.minDeadMs = 300;
        o.requiredClientBuild = build;
        return gs().Initialize(o);
    }
    static void Pump() { gs().PumpIngress(); }
    static void Settle(int rounds = 4)
    {
        for (int i = 0; i < rounds; i++) { Pump(); gs().persistence->Flush(); }
        Pump();
    }
    static void Tick()
    {
        const uint64_t now = mmo::platform::NowMs();
        uint64_t la = now, lh = now;
        gs().SimulationTick(now, la, lh);
    }
    static void Shutdown() { gs().ShutdownGracefully(); }
    static void Place(uint32_t sid, float x, float y)  // as gameserver_vitals_tests: out of the safe zone
    {
        auto* p = PlayerManager::GetInstance().GetPlayer(sid);
        if (!p) return;
        p->x = x;
        p->y = y;
        const auto key = mmo::core::MakeKey(mmo::core::EntityKind::Player, sid);
        gs().aoi.Upsert(key, x, y);
        gs().interest.MarkDirty(key);
    }
    static void OnConnect(std::shared_ptr<NetworkSession> s) { gs().OnConnect(std::move(s)); }
    static void OnDisconnect(std::shared_ptr<NetworkSession> s) { gs().OnDisconnect(std::move(s)); }
    static uint64_t HitCalls() { return gs().testMonsterHitCalls; }
    static uint32_t LastHitMonster() { return gs().testLastHitMonsterId; }
};
using P = GameServerTestPeer;

static std::vector<char> Hello(uint32_t build)
{
    std::vector<char> b(12);
    const uint32_t v[3] = { ClientReleaseRules::kHelloMagic, ClientReleaseRules::kReleaseProtocolVersion, build };
    for (int i = 0; i < 3; i++)
        for (int k = 0; k < 4; k++) b[(size_t)(i * 4 + k)] = (char)((v[i] >> (8 * k)) & 255u);
    return b;
}
static uint32_t ConnectAndHello(uint32_t build)
{
    const uint32_t sid = P::net().Connect();
    P::net().InjectRaw(sid, PacketType::C2S_ClientHello, Hello(build));
    P::Pump();
    P::Pump();
    return sid;
}
static constexpr float OX = 20.0f, OY = 20.0f;  // outside the safe zone (as gameserver_vitals_tests)
static void Run(uint32_t build)
{
    // ---- (1) accepted build recorded per session; a refused Hello records nothing ----
    const uint32_t ok = ConnectAndHello(build);
    CHECK(P::gs().HasAcceptedHello(ok));
    CHECK(P::gs().AcceptedClientBuild(ok) == build);
    const uint32_t bad = ConnectAndHello(build + 1);  // wrong build: refused + closed
    CHECK(!P::gs().HasAcceptedHello(bad));
    CHECK(P::gs().AcceptedClientBuild(bad) == 0);
    CHECK(!P::gs().HasAcceptedHello(9999));            // unknown session
    CHECK(P::gs().AcceptedClientBuild(ok) == build);   // unaffected by the other session
    // pre-Hello: connected (OnConnect ran) but no Hello yet
    const uint32_t pre = P::net().Connect();
    P::Pump();
    CHECK(!P::gs().HasAcceptedHello(pre));
    CHECK(P::gs().AcceptedClientBuild(pre) == 0);
    // malformed Hello (short body): refused
    P::net().InjectRaw(pre, PacketType::C2S_ClientHello, std::vector<char>(5, 'x'));
    P::Pump();
    CHECK(!P::gs().HasAcceptedHello(pre));
    CHECK(P::gs().AcceptedClientBuild(pre) == 0);
    P::Pump();
    // duplicate Hello on an accepted session: 400 + Closing -> not accepted, build reads 0
    const uint32_t dup = ConnectAndHello(build);
    CHECK(P::gs().AcceptedClientBuild(dup) == build);
    P::net().InjectRaw(dup, PacketType::C2S_ClientHello, Hello(build));
    P::Pump();
    CHECK(!P::gs().HasAcceptedHello(dup));
    CHECK(P::gs().AcceptedClientBuild(dup) == 0);
    P::Pump();
    // disconnect clears the record
    const uint32_t gone = ConnectAndHello(build);
    CHECK(P::gs().HasAcceptedHello(gone));
    P::net().InjectDisconnect(gone);
    P::Pump();
    CHECK(!P::gs().HasAcceptedHello(gone));
    CHECK(P::gs().AcceptedClientBuild(gone) == 0);
    // reused session id (new connection instance, same id): fresh 0, never the old build
    {
        auto reused = std::make_shared<NetworkSession>(gone);
        P::OnConnect(reused);
        CHECK(!P::gs().HasAcceptedHello(gone));
        CHECK(P::gs().AcceptedClientBuild(gone) == 0);
        P::OnDisconnect(reused);
        CHECK(P::gs().AcceptedClientBuild(gone) == 0);
    }

    // ---- (2) monster id reaches OnMonsterHitPlayer ----
    C2S_Register r{};
    mmo::platform::CopyStr(r.username, "dprepuser");
    mmo::platform::CopyStr(r.password, "password1");
    P::net().Inject(ok, PacketType::C2S_Register, r);
    P::Settle();
    C2S_Login l{};
    mmo::platform::CopyStr(l.username, "dprepuser");
    mmo::platform::CopyStr(l.password, "password1");
    P::net().Inject(ok, PacketType::C2S_Login, l);
    P::Settle();
    C2S_CreateCharacter cc{};
    mmo::platform::CopyStr(cc.name, "Dprep");
    cc.characterClass = (uint8_t)CharacterClass::Warrior;
    P::net().Inject(ok, PacketType::C2S_CreateCharacter, cc);
    P::Settle();
    PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(ok);
    CHECK(p != nullptr);
    if (!p) return;
    P::Place(ok, OX, OY);
    CHECK(!MonsterManager::InSafeZone(p->x, p->y));
    for (uint32_t attackerId : { 2u, 1u })
    {
        MonsterEntity* m = MonsterManager::GetInstance().GetMonster(attackerId);
        MonsterEntity* other = MonsterManager::GetInstance().GetMonster(attackerId == 1 ? 2u : 1u);
        CHECK(m && other);
        if (!m || !other) return;
        other->aggroTarget = 0;
        other->x = other->patrolX = 5.f; other->y = other->patrolY = 5.f;
        other->lastMoveTime = mmo::platform::NowMs();
        m->isAlive = true;
        m->x = p->x + 0.5f; m->y = p->y;
        m->attack = 1;
        m->aggroTarget = ok;
        m->lastAttackTime = 0;
        const uint64_t before = P::HitCalls();
        const int32_t hpBefore = p->hp;
        const size_t mark = g_net.Mark();
        P::Tick();
        CHECK(P::HitCalls() == before + 1);
        CHECK(P::LastHitMonster() == attackerId);
        CHECK(p->hp < hpBefore);  // damage path unchanged: the hit still lands
        // hitevent lane (2026-12-30): the hit now emits S2C_HitEvent (1049) to Build2 sessions only (monster -> player,
        // the HP actually removed); a Build1 session never receives it.
        int hits = 0;
        for (const auto& e : g_net.Since(mark))
            if (e.kind == NetEvent::Kind::Packet && e.type == PacketType::S2C_HitEvent) {
                ++hits;
                S2C_HitEvent h{};
                CHECK(e.payload.size() == sizeof(h));
                std::memcpy(&h, e.payload.data(), (std::min)(sizeof(h), e.payload.size()));
                CHECK(e.session == ok && h.attackerId == attackerId && h.attackerKind == (uint8_t)HitEntityKind::Monster);
                CHECK(h.targetId == ok && h.targetKind == (uint8_t)HitEntityKind::Player && h.damage == hpBefore - p->hp);
            }
        CHECK(hits == (build == 2 ? 1 : 0));
        m->aggroTarget = 0;
        m->x = m->patrolX = 95.f; m->y = m->patrolY = 95.f;
        m->lastMoveTime = mmo::platform::NowMs();
    }
}

int main(int argc, char** argv)
{
    if (argc < 3) { std::printf("usage: gameserver_dprep_tests <scratch dir> <required client build>\n"); return 2; }
    const uint32_t build = (uint32_t)std::strtoul(argv[2], nullptr, 10);
    const std::string db = std::string(argv[1]) + "/gameserver_dprep_b" + argv[2] + ".db";
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    if (!P::Start(db, build)) { std::printf("FAIL: Initialize failed\n"); return 1; }
    Run(build);
    P::Shutdown();
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    std::printf("gameserver_dprep_tests(build %u): %d checks passed, %d failed\n", build, g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
