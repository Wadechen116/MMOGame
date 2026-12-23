// Party loot modes + money split wired into GameServer (owner: Claude). Usage: gameserver_party_loot_tests <scratch dir>
// Covers the server-internal API (no wire packet): leader-only SetPartyLootMode, PlanPartyLoot (Sequential rotation,
// reproducible Random with an injected seed, money split conservation / remainder order / solo / off-map members),
// Basic unchanged on the real kill path, and the kill-time snapshot when a member leaves before the drop appears.
// Real GameServer + SQLite WorldStore; the fake transport is copied from gameserver_loot_tests (standalone exe).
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

#include <atomic>
#include <chrono>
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
#include <set>
#include <tuple>
#include <algorithm>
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


#include "sqlite3.h"

using namespace mmo;
namespace pl = mmo::core::partyloot;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); std::fflush(stdout); } } while (0)

static constexpr uint32_t kDropItem = 12;
static constexpr uint64_t kSeed = 0xC0FFEE1234ull;  // injected Random seed

struct GameServerTestPeer {
    static GameServer& gs() { return GameServer::GetInstance(); }
    static NetworkManager& net() { return NetworkManager::GetInstance(); }
    static bool Start(const std::string& db)
    {
        GameServer::Options o;
        o.allowUnpinnedCapsForTest = true;  // suites exercise non-release capability versions
        o.dbPath = db;
        o.kdfIterations = 1000;
        o.monsters = 4;
        o.seed = 7;
        o.nodeId = 1;
        o.bootId = 0x4c50;
        o.fixtureDropItem = kDropItem;
        o.partyLootSeed = kSeed;
        return gs().Initialize(o);
    }
    static void Pump() { gs().PumpIngress(); }
    static void Settle(int rounds = 4)
    {
        for (int i = 0; i < rounds; i++) {
            Pump();
            gs().persistence->Flush();
            if (gs().worldSvc) gs().worldSvc->Flush();
        }
        Pump();
    }
    static void Shutdown() { gs().ShutdownGracefully(); }
    static bool HasWorld() { return gs().worldSvc != nullptr; }
    static mmo::core::party::PartyCore& Parties() { return gs().PartiesForTest(); }
    static void PlaceAt(uint32_t sid, float x, float y)
    {
        PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(sid);
        if (!p) return;
        p->x = x;
        p->y = y;
        gs().aoi.Upsert(mmo::core::MakeKey(mmo::core::EntityKind::Player, sid), x, y);
    }
};
using P = GameServerTestPeer;

static PlayerEntity* Player(uint32_t sid) { return PlayerManager::GetInstance().GetPlayer(sid); }
static int64_t CharOf(uint32_t sid) { return Player(sid) ? Player(sid)->characterDbId : 0; }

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
    cc.characterClass = 0;
    P::net().Inject(sid, PacketType::C2S_CreateCharacter, cc);
    P::Settle();
    return sid;
}

static bool AddMember(int64_t leader, int64_t who)
{
    auto& pc = P::Parties();
    const int64_t now = (int64_t)mmo::platform::NowMs();
    if (pc.PartyOf(leader) == 0 && pc.Create(leader).result != mmo::core::party::Result::Ok) return false;
    const auto inv = pc.Invite(leader, who, now);
    if (inv.result != mmo::core::party::Result::Ok) return false;
    return pc.Accept(who, inv.inviteId, now).result == mmo::core::party::Result::Ok;
}

static bool Kill(uint32_t sid, uint32_t wire)
{
    MonsterEntity* m = MonsterManager::GetInstance().GetMonster(wire);
    PlayerEntity* p = Player(sid);
    if (!m || !p || !m->isAlive) return false;
    P::PlaceAt(sid, m->x, m->y);
    p->lastAttackTime = 0;
    m->hp = 1;
    C2S_Attack a{};
    a.targetId = wire;
    P::net().Inject(sid, PacketType::C2S_Attack, a);
    P::Settle();
    return !m->isAlive;
}

static int64_t DbScalar(const std::string& db, const std::string& sql)
{
    sqlite3* h = nullptr;
    int64_t v = INT64_MIN;
    if (sqlite3_open_v2(db.c_str(), &h, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK) {
        sqlite3_stmt* s = nullptr;
        if (sqlite3_prepare_v2(h, sql.c_str(), -1, &s, nullptr) == SQLITE_OK && sqlite3_step(s) == SQLITE_ROW) v = sqlite3_column_int64(s, 0);
        sqlite3_finalize(s);
    }
    sqlite3_close(h);
    return v;
}

static uint64_t Sum(const std::vector<std::pair<int64_t, uint64_t>>& m)
{
    uint64_t s = 0;
    for (const auto& kv : m) s += kv.second;
    return s;
}

static void Run(const std::string& db)
{
    CHECK(P::HasWorld());
    if (!P::HasWorld()) return;
    GameServer& gs = P::gs();
    const uint32_t a = Join("plootlead"), b = Join("plootmate"), c = Join("plootthird"), d = Join("plootsolo");
    const int64_t A = CharOf(a), B = CharOf(b), C = CharOf(c), D = CharOf(d);
    CHECK(A > 0 && B > 0 && C > 0 && D > 0);
    std::vector<std::tuple<int64_t, uint32_t, pl::Mode, PartyLootEmitReason>> emitted;
    gs.testOnPartyLootState = [&](int64_t who, uint32_t party, pl::Mode m, PartyLootEmitReason r) { emitted.emplace_back(who, party, m, r); };

    // ---- Solo: Basic, owner = killer, all money to the killer.
    {
        CHECK(gs.PartyLootModeForTest(D) == pl::Mode::Basic);
        const auto plan = gs.PlanPartyLootForTest(D, 77, 101, 1000);
        CHECK(plan.party == 0 && plan.item.owner == D && plan.eligible == std::vector<int64_t>{ D });
        CHECK(plan.money.size() == 1 && plan.money[0].first == D && plan.money[0].second == 101);
        CHECK(gs.ChangePartyLootMode(D, 0, (uint8_t)pl::Mode::Random) == PartyLootModeChange::NotInParty);
        CHECK(gs.SetPartyLootModeForTest(D, pl::Mode::Random) == pl::Result::InvalidId);
    }

    CHECK(AddMember(A, B));
    CHECK(AddMember(A, C));
    const uint32_t pid = P::Parties().PartyOf(A);
    CHECK(pid != 0);

    // ---- Basic unchanged on the real kill path: no plan recorded, DB owner = killer, gold to the killer only.
    {
        CHECK(gs.PartyLootModeForTest(B) == pl::Mode::Basic);
        const uint32_t goldA = Player(a)->gold, goldB = Player(b)->gold;
        const uint32_t reward = MonsterManager::GetInstance().GetMonster(1)->goldReward;
        CHECK(Kill(a, 1));
        CHECK(gs.PartyLootPlansForTest().empty());
        CHECK(DbScalar(db, "SELECT loot_owner FROM world_ground_items WHERE loot_owner<>0 ORDER BY entity_id DESC LIMIT 1") == A);
        CHECK(Player(a)->gold == goldA + reward && Player(b)->gold == goldB);
        const auto plan = gs.PlanPartyLootForTest(A, 5, 9, 1000);  // Basic: killer owns; money still split (core rule)
        CHECK(plan.mode == pl::Mode::Basic && plan.item.owner == A);
        CHECK(plan.item.ownerUntilMs == 1000 + 0 && plan.item.partyUntilMs == 1000 + 30000);  // defaults 0 / 30 s
    }

    // ---- Leader-only mode change.
    {
        emitted.clear();
        CHECK(gs.ChangePartyLootMode(B, 0, (uint8_t)pl::Mode::Sequential) == PartyLootModeChange::NotLeader);
        CHECK(gs.SetPartyLootModeForTest(B, pl::Mode::Sequential) == pl::Result::NotLeader);
        CHECK(gs.ChangePartyLootMode(A, pid + 1000, (uint8_t)pl::Mode::Sequential) == PartyLootModeChange::StaleParty);
        CHECK(gs.ChangePartyLootMode(A, pid, 3) == PartyLootModeChange::InvalidMode);
        CHECK(emitted.empty() && gs.PartyLootModeForTest(A) == pl::Mode::Basic);
        CHECK(gs.ChangePartyLootMode(A, pid, (uint8_t)pl::Mode::Sequential) == PartyLootModeChange::Ok);
        CHECK(emitted.size() == 3);  // A, B, C online
        for (const auto& e : emitted)
            CHECK(std::get<1>(e) == pid && std::get<2>(e) == pl::Mode::Sequential && std::get<3>(e) == PartyLootEmitReason::ModeChanged);
        emitted.clear();
        CHECK(gs.ChangePartyLootMode(A, 0, (uint8_t)pl::Mode::Sequential) == PartyLootModeChange::Unchanged);
        CHECK(emitted.empty());
        CHECK(gs.PartyLootModeForTest(B) == pl::Mode::Sequential && gs.PartyLootModeForTest(C) == pl::Mode::Sequential);
    }

    // ---- Sequential rotation: smallest CharId above the cursor, wrapping; each member once per 3 drops.
    {
        std::vector<int64_t> sorted{ A, B, C };
        std::sort(sorted.begin(), sorted.end());
        std::vector<int64_t> owners;
        for (uint64_t i = 1; i <= 6; ++i) owners.push_back(gs.PlanPartyLootForTest(A, 100 + i, 0, 1000).item.owner);
        for (size_t i = 0; i < 6; ++i) CHECK(owners[i] == sorted[i % 3]);
        CHECK(gs.PlanPartyLootForTest(A, 0, 5, 1000).item.owner == A);  // no item: cursor not moved
        CHECK(gs.PlanPartyLootForTest(B, 200, 0, 1000).item.owner == sorted[0]);
        CHECK(gs.ChangePartyLootMode(A, 0, (uint8_t)pl::Mode::Sequential) == PartyLootModeChange::Unchanged);
        CHECK(gs.PlanPartyLootForTest(A, 201, 0, 1000).item.owner == sorted[1]);  // re-set: cursor kept
    }

    // ---- Money split: Members order, remainder first, conserved; off-map (not online here) member excluded.
    {
        const auto plan = gs.PlanPartyLootForTest(B, 300, 10, 1000);
        CHECK(plan.eligible == (std::vector<int64_t>{ A, B, C }));
        CHECK(plan.money.size() == 3 && plan.money[0] == std::make_pair(A, (uint64_t)4) &&
              plan.money[1] == std::make_pair(B, (uint64_t)3) && plan.money[2] == std::make_pair(C, (uint64_t)3));
        CHECK(Sum(plan.money) == 10);
        const auto big = gs.PlanPartyLootForTest(A, 301, UINT64_MAX, 1000);
        CHECK(Sum(big.money) == UINT64_MAX);
        const int64_t offMap = 900001;  // a member on another map server: never online here
        CHECK(AddMember(A, offMap));
        const auto p2 = gs.PlanPartyLootForTest(A, 302, 8, 1000);
        CHECK(p2.eligible == (std::vector<int64_t>{ A, B, C }) && Sum(p2.money) == 8);
        for (const auto& kv : p2.money) CHECK(kv.first != offMap);
        P::Parties().Leave(offMap);
    }

    // ---- Deterministic Random: equals an independent PartyLootCore with the injected seed; repeatable.
    {
        CHECK(gs.ChangePartyLootMode(A, pid, (uint8_t)pl::Mode::Random) == PartyLootModeChange::Ok);
        pl::Config cfg;
        cfg.seed = kSeed;
        pl::PartyLootCore ref1(cfg), ref2(cfg);
        CHECK(ref1.SetMode(pid, A, A, pl::Mode::Random) == pl::Result::Ok);
        CHECK(ref2.SetMode(pid, A, A, pl::Mode::Random) == pl::Result::Ok);
        const std::vector<int64_t> el{ A, B, C };
        std::set<int64_t> seen;
        for (uint64_t drop = 1000; drop < 1060; ++drop) {
            const int64_t got = gs.PlanPartyLootForTest(A, drop, 0, 1000).item.owner;
            CHECK(got == ref1.AssignDrop(pid, drop, A, el, 1000).owner);
            CHECK(got == ref2.AssignDrop(pid, drop, A, el, 1000).owner);
            seen.insert(got);
        }
        CHECK(seen.size() == 3);
    }

    // ---- Member leaving between kill and drop: the kill-time decision is kept; the persisted request is unchanged.
    {
        CHECK(gs.ChangePartyLootMode(A, pid, (uint8_t)pl::Mode::Sequential) == PartyLootModeChange::Ok);
        const size_t before = gs.PartyLootPlansForTest().size();
        CHECK(Kill(a, 2));
        CHECK(gs.PartyLootPlansForTest().size() == before + 1);
        if (gs.PartyLootPlansForTest().size() == before + 1) {
            const PartyLootPlan snap = gs.PartyLootPlansForTest().back();
            CHECK(snap.mode == pl::Mode::Sequential && snap.eligible == (std::vector<int64_t>{ A, B, C }) && snap.dropId != 0);
            CHECK(P::Parties().Leave(B).result == mmo::core::party::Result::Ok);
            const PartyLootPlan& after = gs.PartyLootPlansForTest().back();
            CHECK(after.eligible == snap.eligible && after.item.owner == snap.item.owner && after.money == snap.money);
            // Not applied (Persistence blocked): DB owner = killer, eligible = the party at kill time.
            CHECK(DbScalar(db, "SELECT loot_owner FROM world_ground_items WHERE loot_owner<>0 ORDER BY entity_id DESC LIMIT 1") == A);
            CHECK(DbScalar(db, "SELECT COUNT(*) FROM world_ground_item_loot WHERE character_id=" + std::to_string(B)) == 2);
            // B is out of later decisions.
            const auto next = gs.PlanPartyLootForTest(A, 400, 7, 1000);
            CHECK(next.eligible == (std::vector<int64_t>{ A, C }) && Sum(next.money) == 7);
            CHECK(gs.PartyLootModeForTest(B) == pl::Mode::Basic);  // partyless now
        }
    }
    // Delegation keeps the mode; the new leader may change it, the old one may not.
    {
        CHECK(P::Parties().Delegate(A, C).result == mmo::core::party::Result::Ok);
        CHECK(gs.PartyLootModeForTest(A) == pl::Mode::Sequential);
        CHECK(gs.ChangePartyLootMode(A, pid, (uint8_t)pl::Mode::Basic) == PartyLootModeChange::NotLeader);
        CHECK(gs.ChangePartyLootMode(C, pid, (uint8_t)pl::Mode::Basic) == PartyLootModeChange::Ok);
    }
    gs.testOnPartyLootState = nullptr;
}

int main(int argc, char** argv)
{
    if (argc < 2) { std::printf("usage: gameserver_party_loot_tests <scratch dir>\n"); return 2; }
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string db = std::string(argv[1]) + "/gameserver_party_loot.db";
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    if (!P::Start(db)) { std::printf("FAIL: Initialize failed\n"); return 1; }
    Run(db);
    P::Shutdown();
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    std::printf("gameserver_party_loot_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 && g_pass > 0 ? 0 : 1;
}
