// Deterministic in-process GameServer interleaving tests (owner: Claude). Usage: gameserver_interleave_tests <scratch dir> [scenario]
// The real GameServer (Server/Core/GameServer.h) runs against:
//   - a fake network manager (same game-facing API as Legacy/Asio): records every frame sent per session, lets the test
//     inject C2S packets and disconnects; inputs are dispatched inside NetworkManager::Update() like the real transport,
//   - real SQLite game + world stores opened through the production opener (MakeBackendOpeners) and wrapped by
//     fault-injection decorators (Io after commit, gates that block the worker, forced refusals, short leases),
//   - manual loop driving: GameServer::PumpIngress() / SimulationTick() through the MMO_GAMESERVER_TEST_SEAM friend.
// Each scenario runs in its own child process (GameServer and the GameData managers are process singletons).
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
#include "RegistryStore.h"

#include <filesystem>
#include <fstream>
#include <sstream>

using namespace mmo;
using persist::Error;
using store::WErr;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); std::fflush(stdout); } } while (0)

// ---------------------------------------------------------------- fault injection -----------------------------------

// A gate blocks the store call on the worker thread until the test opens it.
struct Gate {
    std::mutex mu;
    std::condition_variable cv;
    bool armed = false, open = false;
    int entered = 0;
    void Arm() { std::lock_guard<std::mutex> lk(mu); armed = true; open = false; entered = 0; }
    void Pass()
    {
        std::unique_lock<std::mutex> lk(mu);
        if (!armed) return;
        entered++;
        cv.notify_all();
        cv.wait(lk, [&] { return open; });
        armed = false;
    }
    bool WaitEntered(int ms = 5000)
    {
        std::unique_lock<std::mutex> lk(mu);
        return cv.wait_for(lk, std::chrono::milliseconds(ms), [&] { return entered > 0; });
    }
    void Open() { std::lock_guard<std::mutex> lk(mu); open = true; cv.notify_all(); }
};

struct Faults {
    std::atomic<int64_t> target{0};               // character the game-store faults apply to (0 = none)
    std::atomic<int> saveIoAfterCommit{0};        // fenced SaveCharacter: commit, then answer Io (count)
    std::atomic<int> guildCreateIoAfterCommit{0}; // fenced SaveCharacterAndCreateGuild: commit, then Io
    std::atomic<int> loadIo{0};                   // LoadCharacter answers Io (reload kept failing)
    std::atomic<int64_t> shortLeaseMs{0};         // AcquireCharacterLease: locally usable only this long
    Gate saveGate, guildAdminGate, guildJoinGate;
    std::atomic<int> fencedSaves{0}, fencedSaveCommits{0};
    // world store
    Gate killGate;
    std::atomic<int> killRefuse{0};               // CommitKill answers InvalidInput without writing (count)
    std::atomic<bool> renewNotOwner{false};
    std::atomic<int> kills{0};
    // scenarios 8-11
    std::atomic<int64_t> saveGateTarget{0};       // character whose fenced save passes saveGate (0 = target)
    std::atomic<int> targetFencedSaves{0};        // fenced SaveCharacter calls for `target`
    std::atomic<bool> worldReleased{false};       // region lease Release called
    std::atomic<int> worldWritesAfterRelease{0};  // Append/CommitKill/CommitPickup/Expire/Checkpoint after Release
    std::atomic<int> hpCheckpointCalls{0};
};
static Faults g_faults;

static bool Take(std::atomic<int>& n)
{
    int v = n.load();
    while (v != 0) {
        if (v < 0) return true;  // always
        if (n.compare_exchange_weak(v, v - 1)) return true;
    }
    return false;
}

class FaultyGameStore final : public persist::IGameStore {
public:
    explicit FaultyGameStore(std::unique_ptr<persist::IGameStore> in) : in_(std::move(in)) {}
    using CharacterRecord = persist::CharacterRecord;
    template <typename T> using R = persist::Result<T>;
    int SchemaVersion() const override { return in_->SchemaVersion(); }
    R<persist::AccountId> CreateAccount(const std::string& u, const std::string& p) override { return in_->CreateAccount(u, p); }
    R<persist::AccountId> VerifyLogin(const std::string& u, const std::string& p) override { return in_->VerifyLogin(u, p); }
    R<persist::CharacterId> CreateCharacter(persist::AccountId a, const std::string& n, int32_t c) override { return in_->CreateCharacter(a, n, c); }
    R<persist::CharacterId> CreateCharacterAs(persist::AccountId a, const std::string& n, int32_t c, const store::NodeIdentity& w) override
    { return in_->CreateCharacterAs(a, n, c, w); }
    R<std::vector<CharacterRecord>> ListCharacters(persist::AccountId a) override { return in_->ListCharacters(a); }
    R<CharacterRecord> LoadCharacter(persist::CharacterId id) override
    {
        if (id == g_faults.target.load() && Take(g_faults.loadIo)) return Error::Io;
        return in_->LoadCharacter(id);
    }
    R<persist::Unit> SaveCharacter(const CharacterRecord& r) override { return in_->SaveCharacter(r); }
    R<persist::Unit> AddGold(persist::CharacterId id, int64_t d) override { return in_->AddGold(id, d); }
    R<persist::GuildId> CreateGuild(persist::CharacterId l, const std::string& n) override { return in_->CreateGuild(l, n); }
    R<persist::GuildId> SaveCharacterAndCreateGuild(const CharacterRecord& r, const std::string& n) override { return in_->SaveCharacterAndCreateGuild(r, n); }
    R<persist::Unit> AddGuildMember(persist::GuildId g, persist::CharacterId m, size_t mx) override { return in_->AddGuildMember(g, m, mx); }
    R<persist::Unit> RemoveGuildMember(persist::GuildId g, persist::CharacterId m) override { return in_->RemoveGuildMember(g, m); }
    R<persist::Unit> SetGuildRank(persist::GuildId g, persist::CharacterId m, persist::GuildRank k) override { return in_->SetGuildRank(g, m, k); }
    R<persist::Unit> TransferGuildLeader(persist::GuildId g, persist::CharacterId m) override { return in_->TransferGuildLeader(g, m); }
    R<persist::GuildRecord> LoadGuild(persist::GuildId g) override { return in_->LoadGuild(g); }
    R<persist::GuildId> FindGuildByCharacter(persist::CharacterId c) override { return in_->FindGuildByCharacter(c); }
    R<persist::CharacterLease> AcquireCharacterLease(persist::CharacterId id, const store::NodeIdentity& o, uint32_t ttl) override
    {
        auto r = in_->AcquireCharacterLease(id, o, ttl);
        const int64_t shortMs = g_faults.shortLeaseMs.load();
        if (r && id == g_faults.target.load() && shortMs > 0) {
            // Report a remaining time of margin + shortMs: the local deadline passes after shortMs (the DB lease is
            // still valid, so a late write by the worker still commits).
            persist::CharacterLease l = r.value();
            l.expiresAtMs = l.dbNowMs + (int64_t)(ttl / 6) + shortMs;
            return l;
        }
        return r;
    }
    R<persist::CharacterLease> RenewCharacterLease(const persist::CharacterFence& f, uint32_t ttl) override { return in_->RenewCharacterLease(f, ttl); }
    R<persist::Unit> ReleaseCharacterLease(const persist::CharacterFence& f) override { return in_->ReleaseCharacterLease(f); }
    R<persist::Unit> SaveCharacter(const CharacterRecord& r, const persist::CharacterFence& f) override
    {
        const bool mine = r.id == g_faults.target.load();
        const int64_t gateFor = g_faults.saveGateTarget.load() ? g_faults.saveGateTarget.load() : g_faults.target.load();
        if (mine) g_faults.targetFencedSaves++;
        if (r.id == gateFor) g_faults.saveGate.Pass();
        g_faults.fencedSaves++;
        auto res = in_->SaveCharacter(r, f);
        if (res) g_faults.fencedSaveCommits++;
        if (mine && res && Take(g_faults.saveIoAfterCommit)) return Error::Io;  // lost COMMIT reply
        return res;
    }
    R<persist::GuildId> SaveCharacterAndCreateGuild(const CharacterRecord& r, const std::string& n, const persist::CharacterFence& f) override
    {
        auto res = in_->SaveCharacterAndCreateGuild(r, n, f);
        if (r.id == g_faults.target.load() && res && Take(g_faults.guildCreateIoAfterCommit)) return Error::Io;
        return res;
    }
    R<persist::Unit> AddGuildMember(persist::GuildId g, persist::CharacterId m, size_t mx, const persist::CharacterFence& f) override
    {
        if (m == g_faults.target.load()) g_faults.guildJoinGate.Pass();
        return in_->AddGuildMember(g, m, mx, f);
    }
    R<persist::Unit> RemoveGuildMember(persist::GuildId g, persist::CharacterId m, const persist::CharacterFence& f) override { return in_->RemoveGuildMember(g, m, f); }
    R<persist::Unit> SetGuildRank(persist::GuildId g, persist::CharacterId m, persist::GuildRank k, const persist::CharacterFence& f) override
    {
        if (f.characterId == g_faults.target.load()) g_faults.guildAdminGate.Pass();
        return in_->SetGuildRank(g, m, k, f);
    }
    R<persist::Unit> TransferGuildLeader(persist::GuildId g, persist::CharacterId m, const persist::CharacterFence& f) override
    {
        if (f.characterId == g_faults.target.load()) g_faults.guildAdminGate.Pass();
        return in_->TransferGuildLeader(g, m, f);
    }
    R<persist::Unit> KickGuildMember(persist::GuildId g, persist::CharacterId m, const persist::CharacterFence& f) override
    {
        return in_->KickGuildMember(g, m, f);
    }
    bool ArmNextOp(const persist::CharacterOp& op) override { return in_->ArmNextOp(op); }
    persist::OpApplied LastOpApplied() const override { return in_->LastOpApplied(); }

private:
    std::unique_ptr<persist::IGameStore> in_;
};

class FaultyWorldStore final : public store::IWorldStore {
public:
    explicit FaultyWorldStore(std::unique_ptr<store::IWorldStore> in) : in_(std::move(in)) {}
    template <typename T> using R = store::WResult<T>;
    R<store::Lease> Acquire(const store::RegionKey& r, const store::NodeIdentity& w, uint32_t t) override { return in_->Acquire(r, w, t); }
    R<store::Lease> Renew(const store::Fence& f, uint32_t t) override
    {
        if (g_faults.renewNotOwner.load()) return WErr::NotOwner;
        return in_->Renew(f, t);
    }
    R<persist::Unit> Release(const store::Fence& f) override { g_faults.worldReleased = true; return in_->Release(f); }
    static void Write() { if (g_faults.worldReleased.load()) g_faults.worldWritesAfterRelease++; }
    R<uint64_t> Append(const store::Fence& f, const store::RequestId& q, uint64_t s, std::vector<store::Event> e,
                       const std::vector<store::EntityState>& u) override { Write(); return in_->Append(f, q, s, std::move(e), u); }
    R<store::KillOutcome> CommitKill(const store::Fence& f, uint64_t s, const store::KillRequest& k) override
    {
        g_faults.killGate.Pass();
        Write();
        g_faults.kills++;
        if (Take(g_faults.killRefuse)) return WErr::InvalidInput;  // definitive refusal, nothing written
        return in_->CommitKill(f, s, k);
    }
    R<store::PickupOutcome> CommitPickup(const store::Fence& f, uint64_t s, const store::PickupRequest& p) override { Write(); return in_->CommitPickup(f, s, p); }
    R<uint64_t> ExpireGroundItems(const store::Fence& f, const store::RequestId& q, uint64_t s, const std::vector<store::ItemKey>& i) override
    { Write(); return in_->ExpireGroundItems(f, q, s, i); }
    R<uint32_t> CheckpointMonsterHp(const store::Fence& f, const std::vector<store::MonsterHp>& b) override { Write(); g_faults.hpCheckpointCalls++; return in_->CheckpointMonsterHp(f, b); }
    R<store::RegionSnapshot> LoadRegion(const store::RegionKey& r) override { return in_->LoadRegion(r); }
    R<std::vector<store::Event>> ReadEvents(const store::RegionKey& r, uint64_t a, uint32_t m) override { return in_->ReadEvents(r, a, m); }
    R<store::RegionHead> ReadRegionHead(const store::RegionKey& r) override { return in_->ReadRegionHead(r); }

private:
    std::unique_ptr<store::IWorldStore> in_;
};

// ---------------------------------------------------------------- harness ------------------------------------------

struct GameServerTestPeer {
    // Puts a player on a monster's position (authoritative position + AOI grid).
    static void PlaceNear(uint32_t sid, uint32_t monsterWire)
    {
        MonsterEntity* m = MonsterManager::GetInstance().GetMonster(monsterWire);
        PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(sid);
        if (!m || !p) return;
        p->x = m->x;
        p->y = m->y;
        gs().aoi.Upsert(mmo::core::MakeKey(mmo::core::EntityKind::Player, sid), p->x, p->y);
    }
    static GameServer& gs() { return GameServer::GetInstance(); }
    static NetworkManager& net() { return NetworkManager::GetInstance(); }

    static bool Start(const std::string& db, uint32_t fixtureDropItem,
                      const std::function<void(GameServer::Options&)>& tweak = nullptr)
    {
        GameServer::Options o;
        o.allowUnpinnedCapsForTest = true;  // suites exercise non-release capability versions
        o.dbPath = db;
        o.kdfIterations = 1000;
        o.monsters = 2;
        o.seed = 7;
        o.nodeId = 1;
        o.bootId = 0x1234;
        o.fixtureDropItem = fixtureDropItem;
        o.testWrapGameStore = [](std::unique_ptr<persist::IGameStore> s) -> std::unique_ptr<persist::IGameStore> {
            return std::make_unique<FaultyGameStore>(std::move(s));
        };
        o.testWrapWorldStore = [](std::unique_ptr<store::IWorldStore> s) -> std::unique_ptr<store::IWorldStore> {
            return std::make_unique<FaultyWorldStore>(std::move(s));
        };
        if (tweak) tweak(o);
        return gs().Initialize(o);
    }
    static void Pump() { gs().PumpIngress(); }
    static void FlushPersistence() { gs().persistence->Flush(); }
    static void FlushWorkers()
    {
        gs().persistence->Flush();
        if (gs().worldSvc) gs().worldSvc->Flush();
    }
    // Inputs applied, every worker request answered and every reply applied (never with an armed blocking gate).
    static void Settle(int rounds = 4)
    {
        for (int i = 0; i < rounds; i++) {
            Pump();
            FlushWorkers();
        }
        Pump();
    }
    static void Tick()
    {
        uint64_t autosave = mmo::platform::NowMs(), heartbeat = mmo::platform::NowMs();
        gs().SimulationTick(mmo::platform::NowMs(), autosave, heartbeat);
    }
    static void Autosave() { gs().AutosaveDirty(); }
    static void ForceSaveRetry() { gs().saves->Retry(mmo::platform::NowMs(), true); }
    static void ForceReloadRetry()
    {
        for (auto& kv : gs().reloads) kv.second.nextTry = 0;
    }
    static bool Held(int64_t c) { return gs().saves->IsHeld(c); }
    static bool HasPendingSave(int64_t c) { return gs().saves->HasPending(c); }
    static bool LeaseLost(int64_t c) { return gs().saves->IsLeaseLost(c); }
    static uint64_t OpReplays() { return gs().persistence->OpReplays(); }
    static uint64_t OpRetries() { return gs().persistence->OpRetries(); }
    static bool WorldGrantBusy(int64_t c) { return gs().WorldGrantBusy(c); }
    static void EnableGateway() { gs().gatewayIngress = true; }
    static bool WorldFailStop() { return gs().worldFailStop; }
    static void RenewWorldNow() { gs().worldSvc->RenewNow(); }
    static bool WorldLeaseLost() { return gs().worldSvc->LeaseLost(); }
    static void Shutdown() { gs().ShutdownGracefully(); }
    // The production main loop with a stop already requested: ShutdownGracefully + exit code (0 / 3 / 4).
    static int RunStopped() { GameServer::RequestStop(); return gs().Run(); }
    // One tick whose heartbeat check is due (the timeout itself is HEARTBEAT_INTERVAL_MS * 6 of the session).
    static void TickHeartbeatCheck()
    {
        uint64_t autosave = mmo::platform::NowMs(), heartbeat = 0;
        gs().SimulationTick(mmo::platform::NowMs(), autosave, heartbeat);
    }
    static void MarkHp(const MonsterEntity& m) { gs().MarkMonsterHpDirty(m); }
    static uint32_t MapId() { return gs().mapContext.mapId; }
    static size_t GroundItems() { return gs().worldItems.Size(); }
    static int ProofAttempts() { return gs().proofAttempts; }
    static bool ProofPublished() { return gs().worldSvc && gs().worldSvc->ProofPublished(); }
    static uint64_t WorldEpoch() { return gs().worldSvc ? gs().worldSvc->CurrentFence().epoch : 0; }
    static GameServer::StandbyTiming StandbyTiming() { return gs().standbyTiming; }
};
using P = GameServerTestPeer;

static PlayerEntity* Player(uint32_t sid) { return PlayerManager::GetInstance().GetPlayer(sid); }

template <typename T>
static T As(const NetEvent& e)
{
    T t{};
    std::memcpy(&t, e.payload.data(), std::min(sizeof(T), e.payload.size()));
    return t;
}
static std::vector<NetEvent> To(const std::vector<NetEvent>& v, uint32_t sid)
{
    std::vector<NetEvent> out;
    for (const auto& e : v)
        if (e.kind == NetEvent::Kind::Packet && e.session == sid) out.push_back(e);
    return out;
}
static int Count(const std::vector<NetEvent>& v, PacketType t)
{
    int n = 0;
    for (const auto& e : v) if (e.kind == NetEvent::Kind::Packet && e.type == t) n++;
    return n;
}
static std::vector<uint32_t> ErrorCodes(const std::vector<NetEvent>& v, uint32_t sid)
{
    std::vector<uint32_t> out;
    for (const auto& e : To(v, sid))
        if (e.type == PacketType::S2C_Error) out.push_back(As<S2C_Error>(e).errorCode);
    return out;
}
static bool Disconnected(const std::vector<NetEvent>& v, uint32_t sid)
{
    for (const auto& e : v) if (e.kind == NetEvent::Kind::Disconnect && e.session == sid) return true;
    return false;
}

static void Inject0(uint32_t sid, PacketType t) { uint8_t zero = 0; P::net().Inject(sid, t, zero); }

// Register + login + create/select; returns the session id. The character's first save is durable afterwards.
static uint32_t Join(const char* user, const char* charName)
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
    mmo::platform::CopyStr(cc.name, charName);
    cc.characterClass = 0;
    P::net().Inject(sid, PacketType::C2S_CreateCharacter, cc);
    P::Settle();
    return sid;
}

// Puts the in-memory character into a known state and makes it durable.
static void Seed(uint32_t sid, uint32_t gold, uint32_t potions)
{
    PlayerEntity* p = Player(sid);
    p->gold = gold;
    for (auto& s : p->inventory) s = InventorySlot();
    if (potions) { p->inventory[0].itemId = 12; p->inventory[0].quantity = potions; }
    p->inventory[1].itemId = 1;  // Rusty Sword (equippable)
    p->inventory[1].quantity = 1;
    P::Autosave();
    P::Settle();
}

static std::unique_ptr<persist::IGameStore> Side(const std::string& db)
{
    std::string err;
    return store::OpenGameStore(db, 1000, err);
}

static void SendUse(uint32_t sid, uint32_t itemId) { C2S_UseItem u{}; u.itemId = itemId; P::net().Inject(sid, PacketType::C2S_UseItem, u); }
static void SendEquip(uint32_t sid, uint32_t itemId) { C2S_EquipItem u{}; u.itemId = itemId; P::net().Inject(sid, PacketType::C2S_EquipItem, u); }
static void SendAttack(uint32_t sid, uint32_t target) { C2S_Attack a{}; a.targetId = target; P::net().Inject(sid, PacketType::C2S_Attack, a); }
static void SendPickup(uint32_t sid, uint32_t wire) { C2S_PickupItem a{}; a.itemEntityId = wire; P::net().Inject(sid, PacketType::C2S_PickupItem, a); }
static void SendMove(uint32_t sid, float x, float y) { C2S_Move m{}; m.x = x; m.y = y; m.direction = 1; P::net().Inject(sid, PacketType::C2S_Move, m); }
static void SendChat(uint32_t sid, const char* text) { C2S_Chat c{}; mmo::platform::CopyStr(c.message, text); P::net().Inject(sid, PacketType::C2S_Chat, c); }
static void SendGuildCreate(uint32_t sid, const char* name) { C2S_GuildCreate c{}; mmo::platform::CopyStr(c.guildName, name); P::net().Inject(sid, PacketType::C2S_GuildCreate, c); }
static void SendGuildJoin(uint32_t sid, uint32_t g) { C2S_GuildJoin j{}; j.guildId = g; P::net().Inject(sid, PacketType::C2S_GuildJoin, j); }
static void SendSetRank(uint32_t sid, uint32_t member, uint8_t rank) { C2S_GuildSetRank r{}; r.memberId = member; r.rank = rank; P::net().Inject(sid, PacketType::C2S_GuildSetRank, r); }
static void SendTransfer(uint32_t sid, uint32_t member) { C2S_GuildTransferLeader r{}; r.newLeaderId = member; P::net().Inject(sid, PacketType::C2S_GuildTransferLeader, r); }

// Places the player on the monster and makes the next hit lethal; the attack cooldown is reset.
static void ReadyKill(uint32_t sid, uint32_t wire)
{
    MonsterEntity* m = MonsterManager::GetInstance().GetMonster(wire);
    PlayerEntity* p = Player(sid);
    p->x = m->x;
    p->y = m->y;
    p->lastAttackTime = 0;
    m->hp = 1;
}

static bool WaitFor(const std::function<bool()>& f, int ms)
{
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < until) {
        if (f()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return f();
}

// ---------------------------------------------------------------- scenarios ----------------------------------------

// 1) Save answered Io after its commit: the worker retries the SAME op id, the store answers AlreadyApplied -> Ok.
//    No hold, no error to the client, the DB holds the snapshot exactly once.
static void Scenario1(const std::string& db)
{
    const uint32_t a = Join("alice", "Alice");
    PlayerEntity* p = Player(a);
    CHECK(p && p->characterCreated && p->characterDbId > 0);
    const int64_t cid = p->characterDbId;
    g_faults.target = cid;
    Seed(a, 777, 2);
    const uint64_t replays0 = P::OpReplays(), retries0 = P::OpRetries();

    g_faults.saveIoAfterCommit = 1;
    const size_t mark = g_net.Mark();
    SendMove(a, p->x + 0.5f, p->y);
    P::Settle();
    p->gold = 1234;
    P::Autosave();
    P::Settle();
    const auto ev = g_net.Since(mark);
    CHECK(g_faults.saveIoAfterCommit.load() == 0);    // the fault fired
    CHECK(P::OpRetries() == retries0 + 1);            // one retry with the same op
    CHECK(P::OpReplays() == replays0 + 1);            // answered as a replay of the lost commit
    CHECK(!P::Held(cid) && !P::HasPendingSave(cid));  // Ok: no hold, nothing left to save
    CHECK(ErrorCodes(ev, a).empty());                 // client sees the normal flow
    auto side = Side(db);
    auto row = side->LoadCharacter(cid);
    CHECK(row && row.value().gold == 1234);
    // Gameplay continues normally: a potion use is applied and answered.
    const size_t m2 = g_net.Mark();
    SendUse(a, 12);
    P::Settle();
    const auto ev2 = To(g_net.Since(m2), a);
    CHECK(ev2.size() == 2 && ev2[0].type == PacketType::S2C_InventoryUpdate && ev2[1].type == PacketType::S2C_PlayerUpdate);
    CHECK(As<S2C_InventoryUpdate>(ev2[0]).quantity == 1);
}

// 2) Outcome stays unknown after the op retries: (a) a plain save keeps being retried (idempotent, no hold);
//    (b) a GuildCreate (paid) holds the character: combat/item/pickup/guild inputs 503, move/chat allowed; the
//    reload restores the DB truth (cost paid once, guild membership).
static void Scenario2(const std::string& db)
{
    const uint32_t a = Join("bob", "Bob");
    const uint32_t w = Join("watcher", "Watcher");
    const int64_t cid = Player(a)->characterDbId;
    g_faults.target = cid;
    Seed(a, 5000, 3);

    // (a) save Io after commit on every attempt (1 + 2 op retries): reply Io, retried later, no hold.
    g_faults.saveIoAfterCommit = 3;
    size_t mark = g_net.Mark();
    Player(a)->gold = 5001;
    P::Autosave();
    P::Settle();
    CHECK(g_faults.saveIoAfterCommit.load() == 0);
    CHECK(P::HasPendingSave(cid) && !P::Held(cid));   // failed save kept for retry; not a reconciliation
    CHECK(ErrorCodes(g_net.Since(mark), a).empty());
    P::ForceSaveRetry();
    P::Settle();
    CHECK(!P::HasPendingSave(cid) && !P::Held(cid));  // the retry rewrote the identical snapshot
    {
        auto row = Side(db)->LoadCharacter(cid);
        CHECK(row && row.value().gold == 5001);
    }

    // (b) GuildCreate committed but answered Io three times.
    g_faults.guildCreateIoAfterCommit = 3;
    g_faults.loadIo = -1;  // keep the reload failing while the hold is inspected
    mark = g_net.Mark();
    SendGuildCreate(a, "Heroes");
    P::Settle();
    auto ev = g_net.Since(mark);
    CHECK(ErrorCodes(ev, a) == std::vector<uint32_t>{ 503 });  // "Server error, resynchronizing character"
    CHECK(P::Held(cid));
    CHECK(Player(a)->gold == 5001 - (uint32_t)GUILD_CREATE_COST);  // never refunded on an unknown outcome
    CHECK(Player(a)->guildId == 0);                                // cache untouched

    // Refused while held: attack, use item, equip, pickup, guild create/join/leave/set rank/transfer -> 503 each.
    mark = g_net.Mark();
    SendAttack(a, 1);
    SendUse(a, 12);
    SendEquip(a, 1);
    SendPickup(a, 1);
    SendGuildCreate(a, "Other");
    SendGuildJoin(a, 1);
    Inject0(a, PacketType::C2S_GuildLeave);
    SendSetRank(a, w, 1);
    SendTransfer(a, w);
    P::Settle();
    ev = g_net.Since(mark);
    CHECK(ErrorCodes(ev, a) == std::vector<uint32_t>(9, 503));
    CHECK(To(ev, a).size() == 9);                       // nothing else: no damage, no inventory change
    CHECK(Player(a)->inventory[0].quantity == 3);
    // Movement and chat continue.
    mark = g_net.Mark();
    const float x0 = Player(a)->x;
    // Full movement credit (MovementRules: 0.25 s of speed); the step stays inside it.
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    SendMove(a, x0 + 0.25f, Player(a)->y);
    SendChat(a, "still here");
    P::Settle();
    P::Tick();
    ev = g_net.Since(mark);
    CHECK(ErrorCodes(ev, a).empty());
    CHECK(Count(To(ev, w), PacketType::S2C_ChatMessage) == 1 && Count(To(ev, a), PacketType::S2C_ChatMessage) == 1);
    CHECK(Count(To(ev, a), PacketType::S2C_PlayerMove) == 1);
    CHECK(Player(a)->x != x0);

    // Reload lands: DB truth (cost paid exactly once, guild leader) replaces the held state.
    g_faults.loadIo = 0;
    P::ForceReloadRetry();
    mark = g_net.Mark();
    P::Settle();
    ev = g_net.Since(mark);
    CHECK(!P::Held(cid));
    auto side = Side(db);
    auto row = side->LoadCharacter(cid);
    CHECK(row && row.value().gold == 5001 - GUILD_CREATE_COST);
    CHECK(Player(a)->gold == 5001u - (uint32_t)GUILD_CREATE_COST);
    auto g = side->FindGuildByCharacter(cid);
    CHECK(g && Player(a)->guildId == (uint32_t)g.value());
    CHECK(Count(To(ev, a), PacketType::S2C_GuildInfo) == 1);
    CHECK(Count(To(ev, a), PacketType::S2C_InventoryUpdate) == MAX_INVENTORY_SLOTS);  // reconciled state
    // Inputs accepted again.
    mark = g_net.Mark();
    SendUse(a, 12);
    P::Settle();
    CHECK(ErrorCodes(g_net.Since(mark), a).empty() && Player(a)->inventory[0].quantity == 2);
}

// 3) Kill grants: deferred until the killer's save is durable (item/equip/pickup 409 meanwhile), death broadcast only
//    after the CommitKill commit, a refused CommitKill keeps the monster alive with no reward.
static void Scenario3(const std::string& db)
{
    const uint32_t a = Join("carol", "Carol");
    const uint32_t w = Join("watcher", "Watcher");
    const int64_t cid = Player(a)->characterDbId;
    g_faults.target = cid;
    Seed(a, 100, 2);

    // Kill 1 -> commit -> a ground potion (fixture drop) to pick up later. The watcher stands next to monster 1:
    // MonsterDie / ItemDrop go to the players near the monster / drop (AOI), not to the whole server.
    P::PlaceNear(w, 1);
    ReadyKill(a, 1);
    size_t mark = g_net.Mark();
    SendAttack(a, 1);
    P::Settle();
    auto ev = g_net.Since(mark);
    CHECK(Count(To(ev, w), PacketType::S2C_MonsterDie) == 1);
    CHECK(Count(To(ev, w), PacketType::S2C_ItemDrop) == 1);
    uint32_t dropWire = 0;
    float dropX = 0, dropY = 0;
    for (const auto& e : To(ev, a))
        if (e.type == PacketType::S2C_ItemDrop) {
            dropWire = As<S2C_ItemDrop>(e).itemEntityId;
            dropX = As<S2C_ItemDrop>(e).x;
            dropY = As<S2C_ItemDrop>(e).y;
        }
    auto toDrop = [&] { Player(a)->x = dropX; Player(a)->y = dropY; };
    CHECK(dropWire != 0);
    CHECK(Player(a)->exp > 0 && Player(a)->gold > 100);
    P::Settle();  // the post-grant save lands
    const uint32_t gold1 = Player(a)->gold, exp1 = Player(a)->exp;

    // Kill 2 while the killer's save is in flight (blocked in the store): deferred, nothing announced.
    // The watcher stands next to monster 2: legacy MonsterDie goes to the players near the monster (AOI), not to all.
    P::PlaceNear(w, 2);
    g_faults.saveGate.Arm();
    Player(a)->gold += 1;  // dirty economy -> the save goes out
    P::Autosave();
    P::Pump();
    CHECK(g_faults.saveGate.WaitEntered());
    ReadyKill(a, 2);
    g_faults.killGate.Arm();
    mark = g_net.Mark();
    SendAttack(a, 2);
    P::Pump();
    CHECK(P::WorldGrantBusy(cid));
    // Item use / equip / pickup refused 409 while the grant is deferred.
    SendUse(a, 12);
    SendEquip(a, 1);
    P::Pump();
    toDrop();
    SendPickup(a, dropWire);
    P::Pump();
    ev = g_net.Since(mark);
    CHECK(ErrorCodes(ev, a) == std::vector<uint32_t>({ 409, 409, 409 }));
    CHECK(Count(ev, PacketType::S2C_MonsterDie) == 0);
    CHECK(g_faults.kills.load() == 1);                   // CommitKill not posted yet
    CHECK(Player(a)->inventory[0].quantity == 2);
    // Save lands -> the kill is posted (and blocked in CommitKill): still busy, still not announced.
    g_faults.saveGate.Open();
    P::FlushPersistence();
    P::Pump();
    CHECK(g_faults.killGate.WaitEntered());
    mark = g_net.Mark();
    SendUse(a, 12);
    P::Pump();
    ev = g_net.Since(mark);
    CHECK(ErrorCodes(ev, a) == std::vector<uint32_t>{ 409 });
    CHECK(Count(ev, PacketType::S2C_MonsterDie) == 0);
    // Commit -> exactly one death broadcast, reward applied once.
    mark = g_net.Mark();
    g_faults.killGate.Open();
    P::Settle();
    ev = g_net.Since(mark);
    CHECK(Count(To(ev, w), PacketType::S2C_MonsterDie) == 1);
    CHECK(Count(To(ev, a), PacketType::S2C_ExpUpdate) == 1);
    CHECK(Player(a)->exp > exp1 && Player(a)->gold > gold1 + 1);
    CHECK(!P::WorldGrantBusy(cid));
    // Now item use is accepted. A pickup in the same loop finds memory ahead of the last snapshot (the use is not
    // saved yet): refused 409 "Busy: try again" and the save is flushed; the retried pickup is granted.
    mark = g_net.Mark();
    toDrop();
    SendUse(a, 12);
    SendPickup(a, dropWire);
    P::Settle();
    ev = g_net.Since(mark);
    CHECK(ErrorCodes(ev, a) == std::vector<uint32_t>{ 409 });
    CHECK(Count(ev, PacketType::S2C_ItemPickup) == 0);
    mark = g_net.Mark();
    SendPickup(a, dropWire);
    P::Settle();
    ev = g_net.Since(mark);
    CHECK(ErrorCodes(ev, a).empty());
    CHECK(Count(To(ev, w), PacketType::S2C_ItemPickup) == 1 && Count(To(ev, a), PacketType::S2C_InventoryUpdate) == 1);
    {
        int potions = 0;
        for (auto& s : Player(a)->inventory) if (s.itemId == 12) potions += (int)s.quantity;
        CHECK(potions == 2);  // 2 - 1 used + 1 picked up
    }

    // Refused CommitKill: monster stays alive, no death broadcast, no reward.
    MonsterEntity* m1 = MonsterManager::GetInstance().GetMonster(1);
    MonsterEntity* m2 = MonsterManager::GetInstance().GetMonster(2);
    CHECK(!m1->isAlive && !m2->isAlive);
    m1->respawnTime = 0;  // respawn monster 1 (committed generation + 1) through the gate
    P::Tick();
    P::Settle();
    CHECK(m1->isAlive);
    P::Settle();
    const uint32_t gold2 = Player(a)->gold, exp2 = Player(a)->exp;
    g_faults.killRefuse = 1;
    ReadyKill(a, 1);
    mark = g_net.Mark();
    SendAttack(a, 1);
    P::Settle();
    ev = g_net.Since(mark);
    CHECK(g_faults.killRefuse.load() == 0);
    CHECK(Count(ev, PacketType::S2C_MonsterDie) == 0);
    CHECK(m1->isAlive && m1->hp >= 1);
    CHECK(Player(a)->gold == gold2 && Player(a)->exp == exp2);
    CHECK(!P::WorldGrantBusy(cid));
    (void)db;
}

// 4) Potion use racing a stale save: the DB row changed (a DB-side grant), the snapshot carrying the use is refused as
//    StaleSnapshot, the character is held and reloaded. Invariants: no potion is created, the DB-side gold is applied
//    exactly once, uses while held are refused, memory == DB afterwards.
static void Scenario4(const std::string& db)
{
    const uint32_t a = Join("dave", "Dave");
    const int64_t cid = Player(a)->characterDbId;
    g_faults.target = cid;
    Seed(a, 300, 3);
    Player(a)->hp = 10;

    auto side = Side(db);
    CHECK(side->AddGold(cid, 50));  // DB-side grant: data_version + 1, this process's copy is now stale

    size_t mark = g_net.Mark();
    SendUse(a, 12);  // applied in memory (3 -> 2)
    P::Pump();
    CHECK(Player(a)->inventory[0].quantity == 2);
    P::Autosave();   // snapshot with the use, old dataVersion
    g_faults.loadIo = -1;
    P::Settle();
    CHECK(P::Held(cid));
    // While held: further uses are refused (no consumption, no refund).
    SendUse(a, 12);
    SendUse(a, 12);
    P::Settle();
    auto ev = g_net.Since(mark);
    CHECK(ErrorCodes(ev, a) == std::vector<uint32_t>({ 503, 503 }));
    CHECK(Player(a)->inventory[0].quantity == 2);
    // Reload: the DB row wins.
    g_faults.loadIo = 0;
    P::ForceReloadRetry();
    P::Settle();
    CHECK(!P::Held(cid));
    auto row = side->LoadCharacter(cid);
    CHECK(row);
    int dbPotions = 0;
    for (const auto& s : row.value().inventory) if (s.itemId == 12) dbPotions += s.count;
    int memPotions = 0;
    for (auto& s : Player(a)->inventory) if (s.itemId == 12) memPotions += (int)s.quantity;
    std::printf("[S4] potions: memory=%d db=%d (before use 3, after use 2); gold memory=%u db=%lld\n", memPotions, dbPotions,
        Player(a)->gold, (long long)row.value().gold);
    CHECK(memPotions == dbPotions);                // memory == DB truth
    CHECK(memPotions <= 3);                        // never more potions than ever existed
    CHECK(Player(a)->gold == 350 && row.value().gold == 350);  // DB-side +50 exactly once, no refund
    CHECK(Player(a)->dataVersion == row.value().dataVersion);
    // A second use after the reconcile goes to the DB normally (fresh dataVersion).
    SendUse(a, 12);
    P::Settle();
    P::Autosave();
    P::Settle();
    auto row2 = side->LoadCharacter(cid);
    int db2 = 0;
    for (const auto& s : row2.value().inventory) if (s.itemId == 12) db2 += s.count;
    CHECK(db2 == memPotions - 1 && !P::Held(cid));
}

// 5) Guild administration: actor held -> 503; a second admin request while one is in flight -> 409 Busy; the
//    former leader after a transfer -> 409.
static void Scenario5(const std::string& db)
{
    const uint32_t a = Join("erin", "Erin");
    const uint32_t b = Join("frank", "Frank");
    const int64_t ca = Player(a)->characterDbId, cb = Player(b)->characterDbId;
    Seed(a, 5000, 0);
    SendGuildCreate(a, "Knights");
    P::Settle();
    const uint32_t gid = Player(a)->guildId;
    CHECK(gid != 0);
    SendGuildJoin(b, gid);
    P::Settle();
    CHECK(Player(b)->guildId == gid);

    // Hold the actor (stale save: DB-side grant) with the reload kept failing.
    g_faults.target = ca;
    auto side = Side(db);
    CHECK(side->AddGold(ca, 1));
    Player(a)->x += 0.25f;
    P::Autosave();
    g_faults.loadIo = -1;
    P::Settle();
    CHECK(P::Held(ca));
    size_t mark = g_net.Mark();
    SendSetRank(a, b, 1);
    SendTransfer(a, b);
    P::Settle();
    auto ev = g_net.Since(mark);
    CHECK(ErrorCodes(ev, a) == std::vector<uint32_t>({ 503, 503 }));
    CHECK(To(ev, b).empty());
    g_faults.loadIo = 0;
    P::ForceReloadRetry();
    P::Settle();
    CHECK(!P::Held(ca));

    // First SetRank blocked in the store; a concurrent second admin request is refused Busy.
    g_faults.guildAdminGate.Arm();
    mark = g_net.Mark();
    SendSetRank(a, b, 1);
    P::Pump();
    CHECK(g_faults.guildAdminGate.WaitEntered());
    SendTransfer(a, b);
    P::Pump();
    ev = g_net.Since(mark);
    CHECK(ErrorCodes(ev, a) == std::vector<uint32_t>{ 409 });
    g_faults.guildAdminGate.Open();
    mark = g_net.Mark();
    P::Settle();
    ev = g_net.Since(mark);
    CHECK(ErrorCodes(ev, a).empty());
    CHECK(Count(To(ev, a), PacketType::S2C_GuildInfo) == 1 && Count(To(ev, b), PacketType::S2C_GuildInfo) == 1);
    {
        auto g = side->LoadGuild(gid);
        bool officer = false, leaderStill = false;
        for (const auto& m : g.value().members) {
            if (m.characterId == cb) officer = m.rank == persist::GuildRank::Officer;
            if (m.characterId == ca) leaderStill = m.rank == persist::GuildRank::Leader;
        }
        CHECK(officer && leaderStill);  // only the first request was applied
    }

    // Transfer to B, then the former leader's SetRank -> 409 (not the leader any more), DB unchanged.
    SendTransfer(a, b);
    P::Settle();
    mark = g_net.Mark();
    SendSetRank(a, b, 0);
    P::Settle();
    ev = g_net.Since(mark);
    CHECK(ErrorCodes(ev, a) == std::vector<uint32_t>{ 409 });
    {
        auto g = side->LoadGuild(gid);
        CHECK(g && g.value().leaderId == cb);
    }
}

// 6) Character lease lost while a request is in flight: 410 + disconnect without a save; the late Ok reply of the
//    request is not delivered to anyone as the requester's answer and does not resurrect the player.
static void Scenario6(const std::string& db)
{
    const uint32_t d = Join("gina", "Gina");
    Seed(d, 5000, 0);
    SendGuildCreate(d, "Owls");
    P::Settle();
    const uint32_t gid = Player(d)->guildId;
    CHECK(gid != 0);

    g_faults.shortLeaseMs = 1500;
    // The target id is known only after create: arm via the character name lookup on the side store.
    const uint32_t c = P::net().Connect();
    {
        C2S_Register reg{};
        mmo::platform::CopyStr(reg.username, "hank");
        mmo::platform::CopyStr(reg.password, "password1");
        P::net().Inject(c, PacketType::C2S_Register, reg);
        P::Settle();
        C2S_Login login{};
        mmo::platform::CopyStr(login.username, "hank");
        mmo::platform::CopyStr(login.password, "password1");
        P::net().Inject(c, PacketType::C2S_Login, login);
        P::Settle();
        // Create the character once (normal lease), log out, and select it again with the short lease.
        C2S_CreateCharacter cc{};
        mmo::platform::CopyStr(cc.name, "Hank");
        P::net().Inject(c, PacketType::C2S_CreateCharacter, cc);
        P::Settle();
    }
    const int64_t ch = Player(c)->characterDbId;
    P::net().InjectDisconnect(c);
    P::Settle();
    g_faults.target = ch;
    const uint32_t c2 = Join("hank", "Hank");  // re-select: AcquireCharacterLease with the short local deadline
    CHECK(Player(c2) && Player(c2)->characterDbId == ch);
    const auto leaseStart = std::chrono::steady_clock::now();

    g_faults.guildJoinGate.Arm();
    size_t mark = g_net.Mark();
    SendGuildJoin(c2, gid);
    P::Pump();
    CHECK(g_faults.guildJoinGate.WaitEntered());
    std::this_thread::sleep_until(leaseStart + std::chrono::milliseconds(1700));
    P::Pump();  // local deadline passed: frozen, 410, disconnected without a save
    auto ev = g_net.Since(mark);
    CHECK(ErrorCodes(ev, c2) == std::vector<uint32_t>{ 410 });
    CHECK(Disconnected(ev, c2));
    CHECK(Player(c2) == nullptr);
    CHECK(P::LeaseLost(ch));
    const int savesBefore = g_faults.fencedSaves.load();

    // Late success: the worker's join commits (the DB lease is still valid) and answers Ok.
    mark = g_net.Mark();
    g_faults.guildJoinGate.Open();
    P::Settle();
    ev = g_net.Since(mark);
    CHECK(To(ev, c2).empty());                         // nothing to the dropped session
    CHECK(Player(c2) == nullptr);                       // not resurrected
    CHECK(g_faults.fencedSaves.load() == savesBefore); // no save of the lost character
    for (const auto& e : To(ev, d))
        if (e.type == PacketType::S2C_GuildMemberUpdate) CHECK(As<S2C_GuildMemberUpdate>(e).memberId == 0);  // offline member
    auto side = Side(db);
    auto g = side->FindGuildByCharacter(ch);
    CHECK(g && (uint32_t)g.value() == gid);  // the DB commit stands
}

// 7) Region lease lost: fail-stop clears the Gateway authority FIRST, then every player gets 503.
static void Scenario7(const std::string& db)
{
    const uint32_t a = Join("ivy", "Ivy");
    const uint32_t b = Join("jack", "Jack");
    P::EnableGateway();
    size_t mark = g_net.Mark();
    P::Pump();
    auto ev = g_net.Since(mark);
    int publishes = 0;
    for (const auto& e : ev) if (e.kind == NetEvent::Kind::GatewayPublish) publishes++;
    CHECK(publishes == 1);

    g_faults.renewNotOwner = true;
    P::RenewWorldNow();
    CHECK(WaitFor([] { return P::WorldLeaseLost(); }, 5000));
    mark = g_net.Mark();
    P::Pump();
    ev = g_net.Since(mark);
    CHECK(P::WorldFailStop());
    CHECK(!ev.empty() && ev.front().kind == NetEvent::Kind::GatewayClear);
    CHECK(ErrorCodes(ev, a) == std::vector<uint32_t>{ 503 } && ErrorCodes(ev, b) == std::vector<uint32_t>{ 503 });
    int clears = 0;
    size_t firstError = ev.size(), clearAt = ev.size();
    for (size_t i = 0; i < ev.size(); i++) {
        if (ev[i].kind == NetEvent::Kind::GatewayClear) { clears++; if (clearAt == ev.size()) clearAt = i; }
        if (ev[i].kind == NetEvent::Kind::Packet && ev[i].type == PacketType::S2C_Error && firstError == ev.size()) firstError = i;
    }
    CHECK(clears >= 1 && clearAt == 0 && clearAt < firstError);  // later loops clear again (idempotent)
    // No more world writes: an attack on a lethal monster is not committed or announced.
    ReadyKill(a, 1);
    const int killsBefore = g_faults.kills.load();
    mark = g_net.Mark();
    SendAttack(a, 1);
    P::Settle();
    ev = g_net.Since(mark);
    CHECK(Count(ev, PacketType::S2C_MonsterDie) == 0 && g_faults.kills.load() == killsBefore);
    (void)db;
}


// Another node (2, 77) tries to take the character lease: Ok = this process released it (or never held it).
static bool LeaseFree(const std::string& db, int64_t cid)
{
    auto side = Side(db);
    auto r = side->AcquireCharacterLease(cid, store::NodeIdentity{ 2, 77 }, 30000);
    if (!r) return false;
    side->ReleaseCharacterLease(persist::CharacterFence{ cid, { 2, 77 }, r.value().epoch });
    return true;
}
static persist::Error LeaseAcquireError(const std::string& db, int64_t cid)
{
    auto r = Side(db)->AcquireCharacterLease(cid, store::NodeIdentity{ 2, 77 }, 30000);
    return r ? Error::Ok : r.error();
}
static int32_t DbCheckpointHp(const std::string& db, uint32_t mapId, uint32_t wire, bool* alive = nullptr)
{
    std::string err;
    auto w = store::OpenWorldStore(db, err);
    if (!w) return -1;
    auto snap = w->LoadRegion(mmo::core::world::RegionOf(mapId));
    if (!std::holds_alternative<store::RegionSnapshot>(snap)) return -1;
    const uint64_t id = mmo::core::world::MonsterEntityId(mapId, wire);
    for (const auto& e : std::get<store::RegionSnapshot>(snap).entities)
        if (e.entityId == id) { if (alive) *alive = e.alive; return e.checkpointHp; }
    return -1;
}

// Durable position checkpoint (schema v11) of a monster + the position of its stored state blob (spawn/respawn).
struct DbPos { bool ok = false, has = false; float x = 0, y = 0, stateX = 0, stateY = 0; };
static DbPos DbCheckpointPos(const std::string& db, uint32_t mapId, uint32_t wire)
{
    DbPos out;
    std::string err;
    auto w = store::OpenWorldStore(db, err);
    if (!w) return out;
    auto snap = w->LoadRegion(mmo::core::world::RegionOf(mapId));
    if (!std::holds_alternative<store::RegionSnapshot>(snap)) return out;
    const uint64_t id = mmo::core::world::MonsterEntityId(mapId, wire);
    for (const auto& e : std::get<store::RegionSnapshot>(snap).entities)
        if (e.entityId == id) {
            out.ok = true;
            out.has = e.hasCheckpointPos;
            out.x = e.checkpointX;
            out.y = e.checkpointY;
            mmo::core::world::MonsterState st;
            if (mmo::core::world::DecodeMonsterState(e.state, st)) { out.stateX = st.x; out.stateY = st.y; }
        }
    return out;
}
static bool Near(float a, float b, float tol) { return std::fabs(a - b) <= tol; }

// 8) Heartbeat timeout: a client silent for longer than HEARTBEAT_INTERVAL_MS * 6 is disconnected by CheckTimeouts,
//    its character saved exactly once and its lease released; a client that keeps heartbeating stays.
static void Scenario8(const std::string& db)
{
    const uint32_t a = Join("kim", "Kim");
    const uint32_t b = Join("lee", "Lee");
    const int64_t ca = Player(a)->characterDbId, cb = Player(b)->characterDbId;
    g_faults.target = ca;
    Seed(a, 100, 1);
    Seed(b, 100, 1);
    Player(a)->gold = 4321;  // dirty: the timeout logout must write it
    const uint64_t stale = mmo::platform::NowMs() - (uint64_t)HEARTBEAT_INTERVAL_MS * 6 - 1000;
    P::net().GetSession(a)->lastHeartbeat = stale;
    P::net().GetSession(b)->lastHeartbeat = stale;  // would time out too ...
    size_t mark = g_net.Mark();
    Inject0(b, PacketType::C2S_Heartbeat);       // ... but its heartbeat arrives first
    P::Pump();
    CHECK(Count(To(g_net.Since(mark), b), PacketType::S2C_HeartbeatAck) == 1);
    const int saves0 = g_faults.targetFencedSaves.load();
    mark = g_net.Mark();
    P::TickHeartbeatCheck();
    P::Settle();
    auto ev = g_net.Since(mark);
    CHECK(Disconnected(ev, a));
    CHECK(Player(a) == nullptr);
    CHECK(!Disconnected(ev, b) && Player(b) != nullptr && Player(b)->characterDbId == cb);
    CHECK(g_faults.targetFencedSaves.load() == saves0 + 1);  // exactly one final save
    {
        auto row = Side(db)->LoadCharacter(ca);
        CHECK(row && row.value().gold == 4321);
    }
    CHECK(LeaseFree(db, ca));                                 // released after the save
    CHECK(LeaseAcquireError(db, cb) == Error::LeaseHeld);     // the live client keeps its lease
    // Later checks: nothing more for the dropped client; the heartbeating one is fresh, not kicked.
    P::TickHeartbeatCheck();
    P::Settle();
    P::TickHeartbeatCheck();
    P::Settle();
    CHECK(g_faults.targetFencedSaves.load() == saves0 + 1);
    CHECK(Player(b) != nullptr);
    CHECK(P::net().GetSession(b) != nullptr && P::net().GetSession(b)->IsLive());
}

// 9) Graceful shutdown with pending work: one save blocked in the store, one character held (stale snapshot, reload
//    kept failing), a dirty monster HP. Exit 3 (quarantine names only ids/reasons for the held character), the in-flight
//    save drained, the saved character's lease released, the HP checkpoint flushed before the region lease release,
//    the Gateway authority cleared first, no world write after the release.
static int g_scenarioExit = -1;  // set when the scenario ran the shutdown itself
static void Scenario9(const std::string& db, const std::string& dir)
{
    const uint32_t a = Join("mona", "Mona");
    const uint32_t b = Join("nick", "Nick");
    const int64_t ca = Player(a)->characterDbId, cb = Player(b)->characterDbId;
    Seed(a, 100, 1);
    Seed(b, 200, 1);
    P::EnableGateway();
    P::Pump();
    // b held: DB-side grant makes its snapshot stale, the reload keeps failing.
    g_faults.target = cb;
    CHECK(Side(db)->AddGold(cb, 5));
    Player(b)->gold = 222;
    P::Autosave();
    g_faults.loadIo = -1;
    P::Settle();
    CHECK(P::Held(cb));
    // a: save in flight, blocked in the store.
    g_faults.saveGateTarget = ca;
    g_faults.saveGate.Arm();
    Player(a)->gold = 999;
    P::Autosave();
    P::Pump();
    CHECK(g_faults.saveGate.WaitEntered());
    CHECK(P::HasPendingSave(ca));
    // Dirty monster HP (alive, damaged): only the shutdown flush can write it in time.
    MonsterEntity* m = MonsterManager::GetInstance().GetMonster(1);
    CHECK(m && m->isAlive);
    m->hp = m->maxHp - 3;
    const int32_t hp = m->hp;
    const int hpCalls0 = g_faults.hpCheckpointCalls.load();
    P::MarkHp(*m);

    std::thread opener([] {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        g_faults.saveGate.Open();
    });
    const size_t mark = g_net.Mark();
    g_scenarioExit = P::RunStopped();
    opener.join();
    auto ev = g_net.Since(mark);
    CHECK(g_scenarioExit == 3);
    CHECK(!ev.empty() && ev.front().kind == NetEvent::Kind::GatewayClear);  // before anything else
    CHECK(g_faults.worldReleased.load());
    CHECK(g_faults.worldWritesAfterRelease.load() == 0);
    CHECK(g_faults.hpCheckpointCalls.load() > hpCalls0);
    CHECK(DbCheckpointHp(db, P::MapId(), 1) == hp);
    {
        auto side = Side(db);
        auto ra = side->LoadCharacter(ca);
        CHECK(ra && ra.value().gold == 999);              // the in-flight save was drained
        auto rb = side->LoadCharacter(cb);
        CHECK(rb && rb.value().gold == 205);              // DB truth of the held character stands
    }
    CHECK(LeaseFree(db, ca));
    const persist::Error heldLease = LeaseAcquireError(db, cb);
    std::printf("[S9] held character lease after shutdown: %s\n", heldLease == Error::Ok ? "released" : persist::ToString(heldLease));
    // SaveCoordinator contract: a held (stale, unreconciled) character's lease is never released; it expires by TTL.
    CHECK(heldLease == Error::LeaseHeld);
    // Quarantine: ids/reasons only for the held character (no name, no snapshot data, no credentials).
    std::string q;
    int files = 0;
    const std::string prefix = std::filesystem::path(db).filename().string() + ".unsaved-";
    for (const auto& e : std::filesystem::directory_iterator(dir)) {
        const std::string f = e.path().filename().string();
        if (f.rfind(prefix, 0) != 0) continue;
        files++;
        std::ifstream in(e.path());
        std::stringstream ss;
        ss << in.rdbuf();
        q = ss.str();
    }
    CHECK(files == 1);
    CHECK(q.find("unresolved-stale character=" + std::to_string(cb)) != std::string::npos);
    CHECK(q.find("Nick") == std::string::npos && q.find("Mona") == std::string::npos);
    CHECK(q.find("password") == std::string::npos);
    size_t dataLines = 0;
    {
        std::istringstream lines(q);
        for (std::string line; std::getline(lines, line);) if (!line.empty() && line[0] != '#') dataLines++;
    }
    CHECK(dataLines == 0);
}

// 10) Registered mode (real SQLite Registry behind a fake registrar): the Registry refuses a heartbeat -> fail-stop:
//     Gateway authority cleared first, every player gets 503, characters saved, exit code 4.
struct TestRegistrar : mmo::core::IMapRegistrar {
    std::string db;
    std::atomic<bool> refuse{false};
    std::atomic<int> heartbeats{0};
    mmo::core::RegResult Register(uint64_t node, uint64_t boot, const mmo::core::RegistrarEndpoint&, uint32_t) override
    {
        mmo::core::RegResult r;
        auto conn = persist::Database::Open(db);
        if (!conn.ok()) { r.status = mmo::core::RegStatus::Refused; r.detail = "db"; return r; }
        store::RegistryStore R(*conn.value(), mmo::persist::kRawHandleForTest);
        using services::ControlRole;
        if (R.SetPolicy(node, ControlRole::Map, true) != WErr::Ok ||
            R.IssueAdmission(node, boot, 600 + node, ControlRole::Map, 0, 60000) != WErr::Ok) {
            r.status = mmo::core::RegStatus::Refused; r.detail = "admission"; return r;
        }
        services::RegisterNode m;
        m.role = ControlRole::Map;
        m.endpoint.family = 4;
        m.endpoint.port = 7600;
        m.endpoint.address = { 10, 0, 0, 1 };
        m.capacity = 100;
        auto res = R.Register(services::AuthenticatedPeer{ node, boot, ControlRole::Map }, services::RegistryRequestId{ node, 1 }, m);
        if (res.status != services::WireStatus::Ok || !res.registrationEpoch) { r.status = mmo::core::RegStatus::Refused; r.detail = "register"; return r; }
        r.status = mmo::core::RegStatus::Ok;
        r.registrationEpoch = *res.registrationEpoch;
        return r;
    }
    mmo::core::RegResult Heartbeat() override
    {
        heartbeats++;
        mmo::core::RegResult r;
        r.status = refuse.load() ? mmo::core::RegStatus::Refused : mmo::core::RegStatus::Ok;
        if (refuse.load()) r.detail = "test: registration refused";
        return r;
    }
};

static std::shared_ptr<TestRegistrar> g_registrar;  // installed by RunScenario(10) before Initialize

static void Scenario10(const std::string& db)
{
    const uint32_t a = Join("olga", "Olga");
    const uint32_t b = Join("pete", "Pete");
    CHECK(Player(a) && Player(b) && Player(a)->characterCreated && Player(b)->characterCreated);
    const int64_t ca = Player(a)->characterDbId, cb = Player(b)->characterDbId;
    Seed(a, 10, 0);
    Player(a)->gold = 11;  // dirty: saved during the fail-stop shutdown
    // Ready (proof published) -> the Gateway authority is published.
    CHECK(WaitFor([&] {
        P::Pump();
        for (const auto& e : g_net.Since(0)) if (e.kind == NetEvent::Kind::GatewayPublish && e.session == 1) return true;
        return false;
    }, 5000));
    CHECK(!P::WorldFailStop());
    g_registrar->refuse = true;
    size_t mark = g_net.Mark();
    CHECK(WaitFor([] { P::Pump(); return P::WorldFailStop(); }, 5000));
    auto ev = g_net.Since(mark);
    size_t clearAt = ev.size(), firstError = ev.size();
    for (size_t i = 0; i < ev.size(); i++) {
        if (ev[i].kind == NetEvent::Kind::GatewayClear && clearAt == ev.size()) clearAt = i;
        if (ev[i].kind == NetEvent::Kind::Packet && ev[i].type == PacketType::S2C_Error && firstError == ev.size()) firstError = i;
    }
    CHECK(clearAt < firstError && firstError < ev.size());
    // Publishes before the refusal is seen are normal (renewals); none after the clear.
    int publishAfterClear = 0;
    for (size_t i = clearAt; i < ev.size(); i++) if (ev[i].kind == NetEvent::Kind::GatewayPublish) publishAfterClear++;
    CHECK(publishAfterClear == 0);
    CHECK(ErrorCodes(ev, a) == std::vector<uint32_t>{ 503 } && ErrorCodes(ev, b) == std::vector<uint32_t>{ 503 });
    // No more world writes: a lethal attack is neither committed nor announced.
    ReadyKill(a, 1);
    const int killsBefore = g_faults.kills.load();
    mark = g_net.Mark();
    SendAttack(a, 1);
    P::Settle();
    CHECK(Count(g_net.Since(mark), PacketType::S2C_MonsterDie) == 0 && g_faults.kills.load() == killsBefore);
    g_scenarioExit = P::RunStopped();
    CHECK(g_scenarioExit == 4);
    {
        auto row = Side(db)->LoadCharacter(ca);
        CHECK(row && row.value().gold == 11);  // characters saved before exit
    }
    CHECK(LeaseFree(db, ca) && LeaseFree(db, cb));
}

// 11) Monster HP checkpoint across restarts (phase 1 here; phases 2 and 3 are fresh child processes on the same DB):
//     a damaged monster's HP is checkpointed within hpFlushMs and restored on restart; a killed monster stays dead.
static void Scenario11(const std::string& db)
{
    const uint32_t a = Join("quin", "Quin");
    Seed(a, 10, 0);
    MonsterEntity* m = MonsterManager::GetInstance().GetMonster(1);
    CHECK(m && m->isAlive && m->hp == m->maxHp);
    Player(a)->x = m->x;
    Player(a)->y = m->y;
    Player(a)->lastAttackTime = 0;
    m->hp = m->maxHp;
    SendAttack(a, 1);
    P::Settle();
    const int32_t hp = m->hp;
    CHECK(m->isAlive && hp > 0 && hp < m->maxHp);
    // Periodic flush (hpFlushMs = 1000), not the shutdown flush: visible in the DB while the server runs.
    CHECK(WaitFor([&] { return DbCheckpointHp(db, P::MapId(), 1) == hp; }, 4000));
    // Movement (schema v11): displace the monster by 3 tiles; the next tick marks it (throttle > 0.5) and the
    // periodic flush writes the position.
    m->x = m->patrolX = m->x + (m->x < 100.f ? 3.f : -3.f);
    m->aggroTarget = 0;                          // no chase back to the player: stays put (next patrol step >= 2 s away)
    m->lastMoveTime = mmo::platform::NowMs();
    P::Tick();  // one simulation tick: MarkMovedMonsters marks it (moved > 0.5 since its last mark)
    P::Settle();
    const float mx = m->x, my = m->y;
    CHECK(WaitFor([&] { const DbPos d = DbCheckpointPos(db, P::MapId(), 1); return d.has && Near(d.x, mx, 0.51f) && Near(d.y, my, 0.51f); }, 4000));
    {
        const DbPos d = DbCheckpointPos(db, P::MapId(), 1);
        CHECK(d.ok && d.has && (!Near(d.x, d.stateX, 1.f) || !Near(d.y, d.stateY, 1.f)));  // differs from the spawn state
    }
    if (FILE* f = std::fopen((db + ".hp").c_str(), "w")) { std::fprintf(f, "%d %.9g %.9g\n", hp, (double)mx, (double)my); std::fclose(f); }
}
static void Scenario11Restored(const std::string& db)
{
    int hp = -1;
    float fx = 0, fy = 0;
    if (FILE* f = std::fopen((db + ".hp").c_str(), "r")) { if (std::fscanf(f, "%d %f %f", &hp, &fx, &fy) != 3) hp = -1; std::fclose(f); }
    MonsterEntity* m = MonsterManager::GetInstance().GetMonster(1);
    std::printf("[S11] restart: monster 1 alive=%d hp=%d (checkpointed %d, max %d)\n", (int)m->isAlive, m->hp, hp, m->maxHp);
    CHECK(hp > 0 && m->isAlive && m->hp == hp);
    // Position (schema v11): restored exactly at the last checkpointed position (no tick ran yet in this process),
    // which is within the 0.5 throttle of phase 1's final position and not the spawn state's position.
    {
        const DbPos d = DbCheckpointPos(db, P::MapId(), 1);
        std::printf("[S11] restart: monster 1 at (%.3f, %.3f), checkpoint (%.3f, %.3f), phase-1 final (%.3f, %.3f)\n",
                    m->x, m->y, d.x, d.y, fx, fy);
        CHECK(d.ok && d.has && Near(m->x, d.x, 1e-4f) && Near(m->y, d.y, 1e-4f));
        CHECK(Near(d.x, fx, 0.51f) && Near(d.y, fy, 0.51f));
        CHECK(!Near(m->x, d.stateX, 1.f) || !Near(m->y, d.stateY, 1.f));
    }
    CHECK(MonsterManager::GetInstance().GetMonster(2)->hp == MonsterManager::GetInstance().GetMonster(2)->maxHp);
    // Kill it now (committed), then the next restart must not resurrect it.
    const uint32_t a = Join("quin", "Quin");
    CHECK(Player(a) != nullptr);
    ReadyKill(a, 1);
    const size_t mark = g_net.Mark();
    SendAttack(a, 1);
    P::Settle();
    // First kill after a restart with the same boot id: committed (not refused with Conflict).
    CHECK(Count(g_net.Since(mark), PacketType::S2C_MonsterDie) >= 1);
    CHECK(!m->isAlive);
    bool alive = true;
    DbCheckpointHp(db, P::MapId(), 1, &alive);
    CHECK(!alive);
}
static void Scenario11Dead(const std::string& db)
{
    MonsterEntity* m = MonsterManager::GetInstance().GetMonster(1);
    std::printf("[S11] restart after kill: monster 1 alive=%d hp=%d\n", (int)m->isAlive, m->hp);
    CHECK(!m->isAlive && m->hp == 0);
    bool alive = true;
    DbCheckpointHp(db, P::MapId(), 1, &alive);
    CHECK(!alive);
}


// 12) Region hot standby takeover. Orchestrator (this process, no GameServer) runs two fresh processes on one DB:
//     121 = owner A (registered node 1): commits kills / a pickup / an HP checkpoint WHILE 122 tails, then dies
//           without releasing anything (std::_Exit: no Stop, no Release, no character saves);
//     122 = standby B (registered node 2, standby mode, short region TTL): Initialize tails A, takes over after A's
//           TTL (DB clock), restores exactly A's monsters / drops / HP, publishes the proof once, then a player enters.
constexpr uint32_t kS12Ttl = 1500, kS12Renew = 500, kS12Margin = 400;
static bool WaitFile(const std::string& path, int ms)
{
    return WaitFor([&] { return std::filesystem::exists(path); }, ms);
}
static void Touch(const std::string& path, const std::string& content = "")
{
    if (FILE* f = std::fopen(path.c_str(), "w")) { std::fputs(content.c_str(), f); std::fclose(f); }
}
static void S12Tweak(GameServer::Options& o, bool standby)
{
    o.monsters = 3;
    o.nodeId = standby ? 2 : 1;
    o.bootId = standby ? 0x5678 : 0x1234;
    o.standby = standby;
    o.standbyPollMs = 50;
    o.registrar = g_registrar;
    o.advertiseIp = "10.0.0.1";
    o.registryWaitMs = 5000;
    o.registryHeartbeatMs = 100;
    o.registryHeartbeatFailMs = 3000;
    o.testRegionTtlMs = kS12Ttl;
    o.testRegionRenewMs = kS12Renew;
    o.testRegionMarginMs = kS12Margin;
}
static void Scenario12Owner(const std::string& db, const std::string& dir)
{
    Touch(db + ".a_ready");
    CHECK(WaitFile(db + ".a_go", 30000));  // the standby is tailing from here on
    const uint32_t a = Join("ava", "Ava");
    CHECK(Player(a) && Player(a)->characterCreated);
    if (!Player(a) || !Player(a)->characterCreated) {  // R-33: a failed Join must fail the test, never crash it
        std::printf("FAIL scenario 12 owner: Join failed, aborting the owner phase\n");
        std::fflush(stdout);
        return;
    }
    const int64_t cid = Player(a)->characterDbId;
    Seed(a, 10, 0);
    // Kill 1 + pick its drop up.
    ReadyKill(a, 1);
    size_t mark = g_net.Mark();
    SendAttack(a, 1);
    P::Settle();
    auto ev = g_net.Since(mark);
    uint32_t drop1 = 0;
    float dx = 0, dy = 0;
    for (const auto& e : To(ev, a))
        if (e.type == PacketType::S2C_ItemDrop) { drop1 = As<S2C_ItemDrop>(e).itemEntityId; dx = As<S2C_ItemDrop>(e).x; dy = As<S2C_ItemDrop>(e).y; }
    CHECK(Count(ev, PacketType::S2C_MonsterDie) == 1 && drop1 != 0);
    Player(a)->x = dx;
    Player(a)->y = dy;
    SendPickup(a, drop1);
    P::Settle();
    int potions = 0;
    for (const auto& sl : Player(a)->inventory) if (sl.itemId == 12) potions += sl.quantity;
    CHECK(potions == 1);
    // Kill 2: its drop stays on the ground.
    ReadyKill(a, 2);
    mark = g_net.Mark();
    SendAttack(a, 2);
    P::Settle();
    CHECK(Count(g_net.Since(mark), PacketType::S2C_MonsterDie) == 1 && P::GroundItems() == 1);
    // Damage monster 3: HP checkpoint lands AFTER the last event (no sequence advance).
    MonsterEntity* m3 = MonsterManager::GetInstance().GetMonster(3);
    Player(a)->x = m3->x;
    Player(a)->y = m3->y;
    Player(a)->lastAttackTime = 0;
    SendAttack(a, 3);
    P::Settle();
    const int32_t hp3 = m3->hp;
    CHECK(m3->isAlive && hp3 > 0 && hp3 < m3->maxHp);
    CHECK(WaitFor([&] { return DbCheckpointHp(db, P::MapId(), 3) == hp3; }, 4000));
    // Movement (schema v11): displace monster 3; its position checkpoint must reach the DB before the owner dies.
    m3->x = m3->patrolX = m3->x + (m3->x < 100.f ? 3.f : -3.f);
    m3->aggroTarget = 0;
    m3->lastMoveTime = mmo::platform::NowMs();
    P::Tick();  // one simulation tick: MarkMovedMonsters marks it (moved > 0.5 since its last mark)
    P::Settle();
    const float m3x = m3->x, m3y = m3->y;
    CHECK(WaitFor([&] { const DbPos d = DbCheckpointPos(db, P::MapId(), 3); return d.has && Near(d.x, m3x, 0.51f) && Near(d.y, m3y, 0.51f); }, 4000));
    P::Autosave();
    P::Settle();  // rewards durable
    const PlayerEntity* p = Player(a);
    // Death: no release of anything (process killed). Expectations for the standby + this phase's result first.
    const uint64_t deathMs = mmo::platform::NowMs();
    char buf[256];
    std::snprintf(buf, sizeof buf, "%lld %u %llu %d %llu %.9g %.9g\n", (long long)cid, p->gold, (unsigned long long)p->exp, hp3,
                  (unsigned long long)deathMs, (double)m3x, (double)m3y);
    Touch(db + ".a_expect", buf);
    std::printf("SCENARIO 121: %d passed, %d failed (owner dies now without release)\n", g_pass, g_fail);
    Touch(dir + "/gs_interleave_121.result", std::to_string(g_pass) + " " + std::to_string(g_fail) + "\n");
    std::_Exit(g_fail == 0 ? 0 : 1);
}
static void Scenario12Standby(const std::string& db)
{
    // Initialize returned: the takeover (tail -> acquire -> catch-up -> restore -> proof) is complete.
    long long cid = 0;
    unsigned gold = 0;
    unsigned long long exp = 0;  // PlayerEntity::exp is uint64_t (EXP64 prep)
    int hp3 = 0;
    unsigned long long deathMs = 0;
    float m3x = 0, m3y = 0;
    bool have = false;
    if (FILE* f = std::fopen((db + ".a_expect").c_str(), "r")) {
        have = std::fscanf(f, "%lld %u %llu %d %llu %f %f", &cid, &gold, &exp, &hp3, &deathMs, &m3x, &m3y) == 7;
        std::fclose(f);
    }
    CHECK(have);
    auto& mm = MonsterManager::GetInstance();
    CHECK(!mm.GetMonster(1)->isAlive && !mm.GetMonster(2)->isAlive);
    CHECK(mm.GetMonster(3)->isAlive && mm.GetMonster(3)->hp == hp3);  // HP checkpoint after the last tailed seq
    {
        // Position checkpoint (schema v11) restored by the takeover's RestoreRegion: exactly the DB value (no tick
        // ran yet), which is the owner's last checkpoint (within the 0.5 throttle of its final position; a later
        // patrol step may have been checkpointed before the owner died, hence 1.5) and not the spawn position.
        const MonsterEntity* m3 = mm.GetMonster(3);
        const DbPos d = DbCheckpointPos(db, P::MapId(), 3);
        std::printf("[S12] takeover: monster 3 at (%.3f, %.3f), checkpoint (%.3f, %.3f), owner final (%.3f, %.3f)\n",
                    m3->x, m3->y, d.x, d.y, m3x, m3y);
        CHECK(d.ok && d.has && Near(m3->x, d.x, 1e-4f) && Near(m3->y, d.y, 1e-4f));
        CHECK(Near(d.x, m3x, 1.5f) && Near(d.y, m3y, 1.5f));
        CHECK(!Near(m3->x, d.stateX, 1.f) || !Near(m3->y, d.stateY, 1.f));
    }
    CHECK(P::GroundItems() == 1);                                     // kill 2's drop; kill 1's was picked up
    CHECK(P::WorldEpoch() == 2 && P::ProofPublished() && P::ProofAttempts() == 1);
    // DB: exactly two kills and one pickup (no lost, no duplicate); A's character got each grant once.
    {
        std::string err;
        auto w = store::OpenWorldStore(db, err);
        int kills = 0, pickups = 0;
        auto evs = w ? w->ReadEvents(mmo::core::world::RegionOf(P::MapId()), 0, 4096) : store::WResult<std::vector<store::Event>>(WErr::Io);
        if (std::holds_alternative<std::vector<store::Event>>(evs))
            for (const auto& e : std::get<std::vector<store::Event>>(evs)) {
                kills += e.type == store::kEventKill;
                pickups += e.type == store::kEventPickup;
            }
        CHECK(kills == 2 && pickups == 1);
        auto row = Side(db)->LoadCharacter(cid);
        int potions = 0;
        if (row) for (const auto& sl : row.value().inventory) if (sl.itemId == 12) potions += sl.count;
        CHECK(row && row.value().gold == (int64_t)gold && row.value().exp == (int64_t)exp && potions == 1);
    }
    const auto t = P::StandbyTiming();
    CHECK(t.expiryObservedMs != 0 && t.acquiredMs >= t.expiryObservedMs && t.caughtUpMs >= t.acquiredMs &&
          t.restoredMs >= t.caughtUpMs && t.proofOkMs >= t.restoredMs && t.listenMs >= t.proofOkMs);
    std::printf("[S12] takeover: ttl_wait_ms=%lld (owner death -> expiry seen; region TTL %u) acquire_ms=%lld catchup_restore_ms=%lld "
                "proof_ms=%lld listen_ms=%lld total_ms=%lld\n",
        (long long)(t.expiryObservedMs - deathMs), kS12Ttl, (long long)(t.acquiredMs - t.expiryObservedMs),
        (long long)(t.restoredMs - t.acquiredMs), (long long)(t.proofOkMs - t.restoredMs), (long long)(t.listenMs - t.proofOkMs),
        (long long)(t.listenMs - deathMs));
    // A player can enter and play on the new owner: the next kill commits under epoch 2.
    const uint32_t b = Join("bea", "Bea");
    CHECK(Player(b) && Player(b)->characterCreated);
    ReadyKill(b, 3);
    const size_t mark = g_net.Mark();
    SendAttack(b, 3);
    P::Settle();
    CHECK(Count(g_net.Since(mark), PacketType::S2C_MonsterDie) == 1 && !mm.GetMonster(3)->isAlive);
}
static int RunChild(const char* self, const std::string& dir, int n);
static const char* g_self = "";
static int Scenario12(const std::string& dir)
{
    const std::string db = dir + "/gs_interleave_12.db";
    for (const char* suffix : { "", "-wal", "-shm", ".a_ready", ".a_go", ".a_expect" }) std::remove((db + suffix).c_str());
    int rcA = -1, rcB = -1;
    std::thread ta([&] { rcA = RunChild(g_self, dir, 121); });
    CHECK(WaitFile(db + ".a_ready", 30000));
    std::thread tb([&] { rcB = RunChild(g_self, dir, 122); });
    // Let B register and start tailing before A writes anything (B never acquires while A renews).
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    Touch(db + ".a_go");
    ta.join();
    tb.join();
    for (int n : { 121, 122 }) {
        int p = 0, f = 0;
        bool have = false;
        if (FILE* fp = std::fopen((dir + "/gs_interleave_" + std::to_string(n) + ".result").c_str(), "r")) {
            have = std::fscanf(fp, "%d %d", &p, &f) == 2;
            std::fclose(fp);
        }
        const int rc = n == 121 ? rcA : rcB;
        if (!have || rc != 0) { std::printf("FAIL scenario 12: phase %d no result / exit %d\n", n, rc); g_fail++; }
        g_pass += p;
        g_fail += f;
    }
    std::printf("SCENARIO 12: %d passed, %d failed\n", g_pass, g_fail);
    Touch(dir + "/gs_interleave_12.result", std::to_string(g_pass) + " " + std::to_string(g_fail) + "\n");
    return g_fail == 0 ? 0 : 1;
}

static int RunScenario(int n, const std::string& dir)
{
    // 111 / 112: restart phases of scenario 11 on its database (not wiped).
    if (n == 12) { std::setvbuf(stdout, nullptr, _IONBF, 0); return Scenario12(dir); }
    const bool phase = n == 111 || n == 112 || n == 121 || n == 122;
    const std::string db = dir + "/gs_interleave_" + std::to_string(phase ? n / 10 : n) + ".db";
    if (!phase) {
        for (const char* suffix : { "", "-wal", "-shm" }) std::remove((db + suffix).c_str());
        std::remove((db + ".hp").c_str());
        const std::string prefix = std::filesystem::path(db).filename().string() + ".unsaved-";
        for (const auto& e : std::filesystem::directory_iterator(dir))
            if (e.path().filename().string().rfind(prefix, 0) == 0) std::filesystem::remove(e.path());
    }
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::function<void(GameServer::Options&)> tweak;
    if (n == 10 || n == 121 || n == 122) {
        g_registrar = std::make_shared<TestRegistrar>();
        g_registrar->db = db;
        tweak = [](GameServer::Options& o) {
            o.registrar = g_registrar;
            o.advertiseIp = "10.0.0.1";
            o.registryWaitMs = 5000;
            o.registryHeartbeatMs = 100;
            o.registryHeartbeatFailMs = 3000;
            o.gatewayIngress = true;
            o.gatewayPeers.push_back({ 9, 9 });
        };
    }
    // A restart with the SAME boot id (standalone --boot-id reused): world RequestIds carry a per-process nonce, so
    // the restarted process never reuses an id stored by the previous one (its first kill must commit).
    if (n == 111 || n == 112) tweak = [](GameServer::Options& o) { o.bootId = 0x1234; };
    if (n == 121) tweak = [](GameServer::Options& o) { S12Tweak(o, false); };
    if (n == 122) tweak = [](GameServer::Options& o) { S12Tweak(o, true); };
    if (!P::Start(db, 12, tweak)) {
        std::printf("FAIL scenario %d: GameServer::Initialize failed\n", n);
        return 1;
    }
    switch (n) {
    case 1: Scenario1(db); break;
    case 2: Scenario2(db); break;
    case 3: Scenario3(db); break;
    case 4: Scenario4(db); break;
    case 5: Scenario5(db); break;
    case 6: Scenario6(db); break;
    case 7: Scenario7(db); break;
    case 8: Scenario8(db); break;
    case 9: Scenario9(db, dir); break;
    case 10: Scenario10(db); break;
    case 11: Scenario11(db); break;
    case 111: Scenario11Restored(db); break;
    case 112: Scenario11Dead(db); break;
    case 121: Scenario12Owner(db, dir); break;
    case 122: Scenario12Standby(db); break;
    default: std::printf("unknown scenario %d\n", n); return 2;
    }
    g_faults.saveGate.Open();
    g_faults.guildAdminGate.Open();
    g_faults.guildJoinGate.Open();
    g_faults.killGate.Open();
    g_faults.renewNotOwner = false;
    if (g_scenarioExit < 0) P::Shutdown();
    // Scenario 11: the restart phases run as fresh processes after this one released its leases.
    if (n == 11 || n == 111) {
        const int next = n == 11 ? 111 : 112;
        const int rc = RunChild(g_self, dir, next);
        int p = 0, f = 0;
        bool have = false;
        if (FILE* fp = std::fopen((dir + "/gs_interleave_" + std::to_string(next) + ".result").c_str(), "r")) {
            have = std::fscanf(fp, "%d %d", &p, &f) == 2;
            std::fclose(fp);
        }
        if (!have || rc != 0) { std::printf("FAIL scenario %d: phase %d no result / exit %d\n", n, next, rc); g_fail++; }
        g_pass += p;
        g_fail += f;
    }
    std::printf("SCENARIO %d: %d passed, %d failed\n", n, g_pass, g_fail);
    if (FILE* f = std::fopen((dir + "/gs_interleave_" + std::to_string(n) + ".result").c_str(), "w")) {
        std::fprintf(f, "%d %d\n", g_pass, g_fail);
        std::fclose(f);
    }
    return g_fail == 0 ? 0 : 1;
}

static int RunChild(const char* self, const std::string& dir, int n)
{
    std::remove((dir + "/gs_interleave_" + std::to_string(n) + ".result").c_str());
    std::string cmd = "\"" + std::string(self) + "\" \"" + dir + "\" " + std::to_string(n);
#ifdef _WIN32
    cmd = "\"" + cmd + "\"";
#endif
    return std::system(cmd.c_str());
}

static const int kScenarios = 12;

int main(int argc, char** argv)
{
    g_self = argv[0];
    if (argc < 2) {
        std::printf("usage: gameserver_interleave_tests <scratch dir> [scenario 1-12]\n");
        return 2;
    }
    const std::string dir = argv[1];
    if (argc >= 3) return RunScenario(std::atoi(argv[2]), dir);
    // Each scenario in its own process: GameServer and the GameData managers are process-wide singletons.
    int pass = 0, fail = 0, failedScenarios = 0;
    for (int n = 1; n <= kScenarios; n++) {
        const std::string result = dir + "/gs_interleave_" + std::to_string(n) + ".result";
        const int rc = RunChild(argv[0], dir, n);
        int p = 0, f = 0;
        bool have = false;
        if (FILE* fp = std::fopen(result.c_str(), "r")) {
            have = std::fscanf(fp, "%d %d", &p, &f) == 2;
            std::fclose(fp);
        }
        if (!have) { f++; std::printf("FAIL scenario %d: no result (exit %d)\n", n, rc); }
        if (rc != 0 || f != 0 || !have) failedScenarios++;
        pass += p;
        fail += f;
    }
    std::printf("gameserver_interleave_tests: %d checks passed, %d failed, %d/%d scenarios failed\n", pass, fail, failedScenarios, kScenarios);
    return failedScenarios == 0 ? 0 : 1;
}
