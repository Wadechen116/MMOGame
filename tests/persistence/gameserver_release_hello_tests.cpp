// Client release Hello gate in GameServer (owner: Claude). Usage: gameserver_release_hello_tests <scratch dir>
// C2S 44 C2S_ClientHello -> S2C 1048 S2C_HelloResult (Shared/ClientReleaseRules.h). Exactly one Hello per connection
// instance, before Login/Register/transfer/gameplay; refusals are followed by a drained close; production pins the
// capability versions to the release profile. Fake in-process transport copied from gameserver_party_loot_wire_tests
// (no automatic Hello here: every test sends its own).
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

// ---------------------------------------------------------------- store spy ---------------------------------------
// Counts every account/character/lease/guild call that reaches the game store (auth, presence and DB writes).
static std::atomic<int> g_storeCalls{0};
class SpyGameStore final : public persist::IGameStore {
public:
    explicit SpyGameStore(std::unique_ptr<persist::IGameStore> in) : in_(std::move(in)) {}
    using CharacterRecord = persist::CharacterRecord;
    template <typename T> using R = persist::Result<T>;
    int SchemaVersion() const override { return in_->SchemaVersion(); }
    R<persist::AccountId> CreateAccount(const std::string& u, const std::string& p) override { g_storeCalls++; return in_->CreateAccount(u, p); }
    R<persist::AccountId> VerifyLogin(const std::string& u, const std::string& p) override { g_storeCalls++; return in_->VerifyLogin(u, p); }
    R<persist::CharacterId> CreateCharacter(persist::AccountId a, const std::string& n, int32_t c) override { g_storeCalls++; return in_->CreateCharacter(a, n, c); }
    R<persist::CharacterId> CreateCharacterAs(persist::AccountId a, const std::string& n, int32_t c, const store::NodeIdentity& w) override
    { g_storeCalls++; return in_->CreateCharacterAs(a, n, c, w); }
    R<std::vector<CharacterRecord>> ListCharacters(persist::AccountId a) override { g_storeCalls++; return in_->ListCharacters(a); }
    R<CharacterRecord> LoadCharacter(persist::CharacterId id) override { g_storeCalls++; return in_->LoadCharacter(id); }
    R<persist::Unit> SaveCharacter(const CharacterRecord& r) override { g_storeCalls++; return in_->SaveCharacter(r); }
    R<persist::Unit> AddGold(persist::CharacterId id, int64_t d) override { g_storeCalls++; return in_->AddGold(id, d); }
    R<persist::GuildId> CreateGuild(persist::CharacterId l, const std::string& n) override { g_storeCalls++; return in_->CreateGuild(l, n); }
    R<persist::GuildId> SaveCharacterAndCreateGuild(const CharacterRecord& r, const std::string& n) override { g_storeCalls++; return in_->SaveCharacterAndCreateGuild(r, n); }
    R<persist::Unit> AddGuildMember(persist::GuildId g, persist::CharacterId m, size_t mx) override { g_storeCalls++; return in_->AddGuildMember(g, m, mx); }
    R<persist::Unit> RemoveGuildMember(persist::GuildId g, persist::CharacterId m) override { g_storeCalls++; return in_->RemoveGuildMember(g, m); }
    R<persist::Unit> SetGuildRank(persist::GuildId g, persist::CharacterId m, persist::GuildRank k) override { g_storeCalls++; return in_->SetGuildRank(g, m, k); }
    R<persist::Unit> TransferGuildLeader(persist::GuildId g, persist::CharacterId m) override { g_storeCalls++; return in_->TransferGuildLeader(g, m); }
    R<persist::GuildRecord> LoadGuild(persist::GuildId g) override { g_storeCalls++; return in_->LoadGuild(g); }
    R<persist::GuildId> FindGuildByCharacter(persist::CharacterId c) override { g_storeCalls++; return in_->FindGuildByCharacter(c); }
    R<persist::CharacterLease> AcquireCharacterLease(persist::CharacterId id, const store::NodeIdentity& o, uint32_t ttl) override { g_storeCalls++; return in_->AcquireCharacterLease(id, o, ttl); }
    R<persist::CharacterLease> RenewCharacterLease(const persist::CharacterFence& f, uint32_t ttl) override { g_storeCalls++; return in_->RenewCharacterLease(f, ttl); }
    R<persist::Unit> ReleaseCharacterLease(const persist::CharacterFence& f) override { g_storeCalls++; return in_->ReleaseCharacterLease(f); }
    R<persist::Unit> SaveCharacter(const CharacterRecord& r, const persist::CharacterFence& f) override { g_storeCalls++; return in_->SaveCharacter(r, f); }
    R<persist::GuildId> SaveCharacterAndCreateGuild(const CharacterRecord& r, const std::string& n, const persist::CharacterFence& f) override { g_storeCalls++; return in_->SaveCharacterAndCreateGuild(r, n, f); }
    R<persist::Unit> AddGuildMember(persist::GuildId g, persist::CharacterId m, size_t mx, const persist::CharacterFence& f) override { g_storeCalls++; return in_->AddGuildMember(g, m, mx, f); }
    R<persist::Unit> RemoveGuildMember(persist::GuildId g, persist::CharacterId m, const persist::CharacterFence& f) override { g_storeCalls++; return in_->RemoveGuildMember(g, m, f); }
    R<persist::Unit> SetGuildRank(persist::GuildId g, persist::CharacterId m, persist::GuildRank k, const persist::CharacterFence& f) override { g_storeCalls++; return in_->SetGuildRank(g, m, k, f); }
    R<persist::Unit> TransferGuildLeader(persist::GuildId g, persist::CharacterId m, const persist::CharacterFence& f) override { g_storeCalls++; return in_->TransferGuildLeader(g, m, f); }
    R<persist::Unit> KickGuildMember(persist::GuildId g, persist::CharacterId m, const persist::CharacterFence& f) override { g_storeCalls++; return in_->KickGuildMember(g, m, f); }
    bool ArmNextOp(const persist::CharacterOp& op) override { return in_->ArmNextOp(op); }
    persist::OpApplied LastOpApplied() const override { return in_->LastOpApplied(); }
private:
    std::unique_ptr<persist::IGameStore> in_;
};

static constexpr uint32_t kDeadlineMs = 300;

struct GameServerTestPeer {
    static GameServer& gs() { return GameServer::GetInstance(); }
    static NetworkManager& net() { return NetworkManager::GetInstance(); }
    static GameServer::Options Opts(const std::string& db)
    {
        GameServer::Options o;  // production capability pinning (allowUnpinnedCapsForTest stays false)
        o.dbPath = db;
        o.kdfIterations = 1000;
        o.monsters = 0;
        o.seed = 7;
        o.nodeId = 1;
        o.bootId = 0x4e11;
        o.minDeadMs = 0;
        o.helloDeadlineMs = kDeadlineMs;
        o.testWrapGameStore = [](std::unique_ptr<persist::IGameStore> s) -> std::unique_ptr<persist::IGameStore> {
            return std::make_unique<SpyGameStore>(std::move(s));
        };
        return o;
    }
    static bool Start(const std::string& db) { return gs().Initialize(Opts(db)); }
    static void Pump() { gs().PumpIngress(); }
    static void Settle(int rounds = 4)
    {
        for (int i = 0; i < rounds; i++) { Pump(); gs().persistence->Flush(); }
        Pump();
    }
    static void Shutdown() { gs().ShutdownGracefully(); }
    static bool LootV3() { return gs().partyLootV3Enabled; }
    static bool Pinned() { return gs().capsPinned; }
    static uint32_t RequiredBuild() { return gs().requiredClientBuild; }
    static size_t HelloEntries() { return gs().helloStates.size(); }
    static bool Accepted(uint32_t sid)
    {
        auto it = gs().helloStates.find(sid);
        return it != gs().helloStates.end() && it->second.phase == GameServer::HelloPhase::Accepted;
    }
    static size_t OnlineAccounts() { return gs().onlineAccounts.size(); }
    static void OnConnect(std::shared_ptr<NetworkSession> s) { gs().OnConnect(std::move(s)); }
    static void OnDisconnect(std::shared_ptr<NetworkSession> s) { gs().OnDisconnect(std::move(s)); }
    static void OnReceive(std::shared_ptr<NetworkSession> s, PacketType t, const char* p, size_t n) { gs().OnReceive(std::move(s), t, p, n); }
    static void SetClock(uint64_t ms) { gs().testHelloNowMs = ms; }  // 0 = real clock
    static uint64_t DeadlineOf(uint32_t sid) { auto it = gs().helloStates.find(sid); return it == gs().helloStates.end() ? 0 : it->second.deadlineMs; }
};
using P = GameServerTestPeer;

static std::vector<char> HelloRaw(uint32_t magic, uint32_t release, uint32_t build)
{
    std::vector<char> b(12);
    const uint32_t v[3] = { magic, release, build };
    for (int i = 0; i < 3; i++)
        for (int k = 0; k < 4; k++) b[(size_t)(i * 4 + k)] = (char)((v[i] >> (8 * k)) & 255u);
    return b;
}
static std::vector<char> GoodHello() { return HelloRaw(ClientReleaseRules::kHelloMagic, ClientReleaseRules::kReleaseProtocolVersion, ClientReleaseRules::kClientBuildId); }

static std::vector<NetEvent> To(const std::vector<NetEvent>& ev, uint32_t sid)
{
    std::vector<NetEvent> out;
    for (const auto& e : ev) if (e.session == sid) out.push_back(e);
    return out;
}
static std::vector<NetEvent> Of(const std::vector<NetEvent>& ev, uint32_t sid, PacketType t)
{
    std::vector<NetEvent> out;
    for (const auto& e : ev) if (e.kind == NetEvent::Kind::Packet && e.session == sid && e.type == t) out.push_back(e);
    return out;
}
static bool Closed(const std::vector<NetEvent>& ev, uint32_t sid)
{
    for (const auto& e : ev) if (e.kind == NetEvent::Kind::Disconnect && e.session == sid) return true;
    return false;
}
template <typename T> static T As(const NetEvent& e) { T v{}; std::memcpy(&v, e.payload.data(), std::min(sizeof(T), e.payload.size())); return v; }
static bool HelloResultIs(const std::vector<NetEvent>& ev, uint32_t sid, ClientHelloResultCode code)
{
    const auto r = Of(ev, sid, PacketType::S2C_HelloResult);
    if (r.size() != 1 || r[0].payload.size() != 9) return false;
    S2C_HelloResult out{};
    if (!ClientReleaseRules::DecodeResult(r[0].payload.data(), r[0].payload.size(), out)) return false;
    return out.result == uint8_t(code) && out.serverReleaseProtocolVersion == ClientReleaseRules::kReleaseProtocolVersion &&
           out.requiredClientBuild == P::RequiredBuild();
}
static uint32_t ErrorCode(const std::vector<NetEvent>& ev, uint32_t sid)
{
    const auto r = Of(ev, sid, PacketType::S2C_Error);
    return r.size() == 1 ? As<S2C_Error>(r[0]).errorCode : 0;
}
// Connect (OnConnect runs on the first Pump) and send raw bytes as C2S_ClientHello; returns everything sent.
static std::vector<NetEvent> ConnectAndHello(uint32_t& sid, const std::vector<char>& hello)
{
    const size_t m = g_net.Mark();
    sid = P::net().Connect();
    P::net().InjectRaw(sid, PacketType::C2S_ClientHello, hello);
    P::Pump();
    P::Pump();  // the fake transport reports the close one Update later
    return g_net.Since(m);
}
template <typename T> static std::vector<NetEvent> Send(uint32_t sid, PacketType type, const T& body, int pumps = 2)
{
    const size_t m = g_net.Mark();
    P::net().Inject(sid, type, body);
    for (int i = 0; i < pumps; i++) P::Pump();
    return g_net.Since(m);
}
static C2S_Register Reg(const char* user)
{
    C2S_Register r{};
    mmo::platform::CopyStr(r.username, user);
    mmo::platform::CopyStr(r.password, "password1");
    return r;
}
static C2S_Login Login(const char* user)
{
    C2S_Login l{};
    mmo::platform::CopyStr(l.username, user);
    mmo::platform::CopyStr(l.password, "password1");
    return l;
}
// Accepted connection with a created character.
static uint32_t Join(const char* user, const char* charName)
{
    uint32_t sid = 0;
    const auto ev = ConnectAndHello(sid, GoodHello());
    CHECK(HelloResultIs(ev, sid, ClientHelloResultCode::Ok));
    P::net().Inject(sid, PacketType::C2S_Register, Reg(user));
    P::Settle();
    P::net().Inject(sid, PacketType::C2S_Login, Login(user));
    P::Settle();
    C2S_CreateCharacter cc{};
    mmo::platform::CopyStr(cc.name, charName);
    cc.characterClass = (uint8_t)CharacterClass::Warrior;
    P::net().Inject(sid, PacketType::C2S_CreateCharacter, cc);
    P::Settle();
    return sid;
}

static void Run()
{
    using RC = ClientHelloResultCode;
    CHECK(P::Pinned());
    CHECK(P::RequiredBuild() == ClientReleaseRules::kClientBuildId);

    // ---- Ok ----
    {
        uint32_t s = 0;
        const auto ev = ConnectAndHello(s, GoodHello());
        CHECK(HelloResultIs(ev, s, RC::Ok));
        CHECK(!Closed(ev, s));
        CHECK(P::Accepted(s));
        CHECK(To(ev, s).size() == 1);  // the HelloResult only
        P::net().InjectDisconnect(s);
        P::Pump();
    }

    // ---- UpdateRequired: release mismatch, build mismatch (both nonzero) ----
    for (const auto& hb : { HelloRaw(ClientReleaseRules::kHelloMagic, ClientReleaseRules::kReleaseProtocolVersion + 1, ClientReleaseRules::kClientBuildId),
                            HelloRaw(ClientReleaseRules::kHelloMagic, ClientReleaseRules::kReleaseProtocolVersion, ClientReleaseRules::kClientBuildId + 1),
                            HelloRaw(ClientReleaseRules::kHelloMagic, 0xFFFFFFFFu, 0xFFFFFFFFu) })
    {
        uint32_t s = 0;
        const auto ev = ConnectAndHello(s, hb);
        CHECK(HelloResultIs(ev, s, RC::UpdateRequired));
        CHECK(Closed(ev, s));
        CHECK(!P::Accepted(s));
    }

    // ---- Malformed: wrong magic, zero release, zero build, wrong lengths ----
    {
        std::vector<std::vector<char>> bad = {
            HelloRaw(0x314f4d4e, 1, 1), HelloRaw(0, 1, 1), HelloRaw(ClientReleaseRules::kHelloMagic, 0, 1),
            HelloRaw(ClientReleaseRules::kHelloMagic, 1, 0), HelloRaw(ClientReleaseRules::kHelloMagic, 0, 0) };
        auto shortB = GoodHello(); shortB.pop_back(); bad.push_back(shortB);
        auto longB = GoodHello(); longB.push_back(0); bad.push_back(longB);
        bad.push_back({});
        bad.push_back(std::vector<char>(4096, 'x'));
        for (const auto& b : bad)
        {
            uint32_t s = 0;
            const auto ev = ConnectAndHello(s, b);
            CHECK(HelloResultIs(ev, s, RC::Malformed));
            CHECK(Closed(ev, s));
            CHECK(!P::Accepted(s));
            CHECK(Of(ev, s, PacketType::S2C_Error).empty());
        }
    }

    // ---- Duplicate Hello: refused explicitly and closed ----
    {
        uint32_t s = 0;
        { const auto hev = ConnectAndHello(s, GoodHello()); CHECK(HelloResultIs(hev, s, RC::Ok)); }
        const size_t m = g_net.Mark();
        P::net().InjectRaw(s, PacketType::C2S_ClientHello, GoodHello());
        P::net().Inject(s, PacketType::C2S_Register, Reg("dupuser"));  // dropped: the connection is closing
        const int before = g_storeCalls.load();
        P::Settle();
        const auto ev = g_net.Since(m);
        CHECK(ErrorCode(ev, s) == 400);
        CHECK(Of(ev, s, PacketType::S2C_HelloResult).empty());
        CHECK(Of(ev, s, PacketType::S2C_RegisterResult).empty());
        CHECK(Closed(ev, s));
        CHECK(g_storeCalls.load() == before);
    }

    // ---- Gameplay before Hello: Register / Login / CreateCharacter / transfer / capabilities / heartbeat-free ----
    {
        const int before = g_storeCalls.load();
        const size_t accounts = P::OnlineAccounts();
        auto pre = [&](const char* what, std::function<void(uint32_t)> inject) {
            const size_t m = g_net.Mark();
            const uint32_t s = P::net().Connect();
            inject(s);
            P::Settle();
            const auto ev = To(g_net.Since(m), s);
            if (ErrorCode(ev, s) != 426 || !Closed(ev, s) || !Of(ev, s, PacketType::S2C_HelloResult).empty())
                std::printf("pre-Hello case failed: %s\n", what);
            CHECK(ErrorCode(ev, s) == 426);
            CHECK(Closed(ev, s));
            CHECK(ev.size() == 2);  // exactly the 426 and the close: nothing else processed
            CHECK(!PlayerManager::GetInstance().GetPlayer(s));
        };
        pre("login", [](uint32_t s) { P::net().Inject(s, PacketType::C2S_Login, Login("legacy")); });
        pre("register", [](uint32_t s) { P::net().Inject(s, PacketType::C2S_Register, Reg("legacy2")); });
        pre("create", [](uint32_t s) { C2S_CreateCharacter cc{}; mmo::platform::CopyStr(cc.name, "Nope"); P::net().Inject(s, PacketType::C2S_CreateCharacter, cc); });
        pre("claim", [](uint32_t s) { P::net().InjectRaw(s, PacketType::C2S_ClaimTransfer, std::vector<char>(64, 1)); });
        pre("finalize", [](uint32_t s) { P::net().InjectRaw(s, PacketType::C2S_FinalizeTransfer, std::vector<char>(16, 1)); });
        pre("party caps", [](uint32_t s) { P::net().Inject(s, PacketType::C2S_PartyCapabilities, C2S_PartyCapabilities{ 2 }); });
        pre("motion caps", [](uint32_t s) { P::net().Inject(s, PacketType::C2S_MotionCapabilities, C2S_MotionCapabilities{ 1 }); });
        pre("portal caps", [](uint32_t s) { P::net().Inject(s, PacketType::C2S_PortalCapabilities, C2S_PortalCapabilities{ 1 }); });
        pre("move", [](uint32_t s) { P::net().Inject(s, PacketType::C2S_Move, C2S_Move{}); });
        pre("logout", [](uint32_t s) { P::net().InjectRaw(s, PacketType::C2S_Logout, {}); });
        // Legacy Login first followed by a valid Hello: the Hello is dropped after the 426.
        pre("login then hello", [](uint32_t s) {
            P::net().Inject(s, PacketType::C2S_Login, Login("legacy3"));
            P::net().InjectRaw(s, PacketType::C2S_ClientHello, GoodHello());
        });
        CHECK(g_storeCalls.load() == before);  // spy: no auth, account, character, lease or guild call
        CHECK(P::OnlineAccounts() == accounts);
    }

    // ---- Pre-Hello heartbeats: not acknowledged, counted in the budget (4 frames), then a Hello still works ----
    {
        const size_t m = g_net.Mark();
        const uint32_t s = P::net().Connect();
        for (int i = 0; i < 4; i++) P::net().InjectRaw(s, PacketType::C2S_Heartbeat, std::vector<char>(1, 0));
        P::net().InjectRaw(s, PacketType::C2S_ClientHello, GoodHello());
        P::Pump(); P::Pump();
        const auto ev = g_net.Since(m);
        CHECK(Of(ev, s, PacketType::S2C_HeartbeatAck).empty());
        CHECK(HelloResultIs(ev, s, RC::Ok));
        CHECK(!Closed(ev, s));
        P::net().InjectDisconnect(s);
        P::Pump();
    }
    {
        const size_t m = g_net.Mark();
        const uint32_t s = P::net().Connect();
        for (int i = 0; i < 5; i++) P::net().InjectRaw(s, PacketType::C2S_Heartbeat, std::vector<char>(1, 0));
        P::net().InjectRaw(s, PacketType::C2S_ClientHello, GoodHello());
        P::Pump(); P::Pump();
        const auto ev = g_net.Since(m);
        CHECK(ErrorCode(ev, s) == 429);
        CHECK(Of(ev, s, PacketType::S2C_HelloResult).empty());
        CHECK(Closed(ev, s));
    }

    // ---- Deadline: no Hello within helloDeadlineMs -> 408 and close; a Hello just in time is accepted ----
    {
        const size_t m = g_net.Mark();
        const uint32_t late = P::net().Connect();
        const uint32_t ok = P::net().Connect();
        P::Pump();
        std::this_thread::sleep_for(std::chrono::milliseconds(kDeadlineMs / 3));
        P::net().InjectRaw(ok, PacketType::C2S_ClientHello, GoodHello());
        P::Pump();
        CHECK(Of(g_net.Since(m), late, PacketType::S2C_Error).empty());
        std::this_thread::sleep_for(std::chrono::milliseconds(kDeadlineMs + 50));
        P::Pump(); P::Pump(); P::Pump();
        const auto ev = g_net.Since(m);
        CHECK(ErrorCode(ev, late) == 408);
        CHECK(Closed(ev, late));
        CHECK(HelloResultIs(ev, ok, RC::Ok));
        CHECK(!Closed(ev, ok));  // accepted connections are not subject to the Hello deadline
        P::net().InjectDisconnect(ok);
        P::Pump();
    }

    // ---- Deadline enforced at receipt (no Pump in between): a Hello at exactly the deadline is a timeout ----
    {
        const uint64_t t0 = mmo::platform::NowMs();
        P::SetClock(t0);
        const uint32_t ctl = P::net().Connect();
        const uint32_t exact = P::net().Connect();
        P::Pump();  // OnConnect: deadline = t0 + kDeadlineMs for both
        CHECK(P::DeadlineOf(ctl) == t0 + kDeadlineMs && P::DeadlineOf(exact) == t0 + kDeadlineMs);
        // Control: one millisecond before the deadline -> accepted.
        P::SetClock(t0 + kDeadlineMs - 1);
        size_t m = g_net.Mark();
        P::net().InjectRaw(ctl, PacketType::C2S_ClientHello, GoodHello());
        P::Pump();
        auto ev = g_net.Since(m);
        CHECK(HelloResultIs(ev, ctl, ClientHelloResultCode::Ok));
        CHECK(P::Accepted(ctl));
        // Exactly the deadline, the Hello arrives before any Pump could expire it -> 408, not accepted, Login locked.
        P::SetClock(t0 + kDeadlineMs);
        m = g_net.Mark();
        const int before = g_storeCalls.load();
        P::net().InjectRaw(exact, PacketType::C2S_ClientHello, GoodHello());
        P::net().Inject(exact, PacketType::C2S_Login, Login("alice"));
        P::Settle();
        ev = g_net.Since(m);
        CHECK(Of(ev, exact, PacketType::S2C_HelloResult).empty());
        CHECK(ErrorCode(ev, exact) == 408);
        CHECK(Of(ev, exact, PacketType::S2C_LoginResult).empty());
        CHECK(Closed(ev, exact));
        CHECK(!P::Accepted(exact));
        CHECK(g_storeCalls.load() == before);
        CHECK(!Closed(ev, ctl));
        P::SetClock(0);
        P::net().InjectDisconnect(ctl);
        P::Pump();
    }

    // ---- Connection-instance identity: a reused session id never shares Hello state across instances ----
    {
        uint32_t a = 0;
        { const auto hev = ConnectAndHello(a, GoodHello()); CHECK(HelloResultIs(hev, a, ClientHelloResultCode::Ok)); }
        const auto oldA = P::net().GetSession(a);
        CHECK(oldA && P::Accepted(a));
        // A new instance with the same id (reused id) connects while the old object still delivers delayed frames.
        auto fresh = std::make_shared<NetworkSession>(a);
        P::OnConnect(fresh);
        CHECK(!P::Accepted(a));  // the new instance starts in AwaitHello
        const int before = g_storeCalls.load();
        size_t m = g_net.Mark();
        P::OnReceive(oldA, PacketType::C2S_Login, (const char*)nullptr, 0);  // old instance: dropped, closed
        {
            C2S_Login l = Login("alice");
            P::OnReceive(oldA, PacketType::C2S_Login, (const char*)&l, sizeof(l));
        }
        auto ev = g_net.Since(m);
        CHECK(Of(ev, a, PacketType::S2C_LoginResult).empty());
        CHECK(Of(ev, a, PacketType::S2C_Error).empty());
        CHECK(oldA->closeRequested.load());
        CHECK(!fresh->closeRequested.load());
        CHECK(!P::Accepted(a));
        CHECK(g_storeCalls.load() == before);
        // The new instance accepts its own Hello; the old object still cannot use that acceptance.
        m = g_net.Mark();
        const auto hb = GoodHello();
        P::OnReceive(fresh, PacketType::C2S_ClientHello, hb.data(), hb.size());
        CHECK(P::Accepted(a));
        P::OnReceive(oldA, PacketType::C2S_ClientHello, hb.data(), hb.size());
        ev = g_net.Since(m);
        CHECK(Of(ev, a, PacketType::S2C_HelloResult).size() == 1);  // only the fresh instance's Ok
        CHECK(Of(ev, a, PacketType::S2C_Error).empty());
        CHECK(P::Accepted(a));
        // A stale disconnect of the old instance does not erase the new instance's state.
        P::OnDisconnect(oldA);
        CHECK(P::Accepted(a));
        P::OnDisconnect(fresh);
        CHECK(!P::Accepted(a) && P::DeadlineOf(a) == 0);
        P::Pump(); P::Pump();
    }

    // ---- Two consecutive connections: acceptance is never inherited (and the state is erased at disconnect) ----
    {
        const size_t entries = P::HelloEntries();
        uint32_t a = 0;
        { const auto hev = ConnectAndHello(a, GoodHello()); CHECK(HelloResultIs(hev, a, RC::Ok)); }
        CHECK(P::HelloEntries() == entries + 1);
        P::net().InjectDisconnect(a);
        P::Pump();
        CHECK(P::HelloEntries() == entries);
        CHECK(!P::Accepted(a));
        const size_t m = g_net.Mark();
        const uint32_t b = P::net().Connect();
        P::net().Inject(b, PacketType::C2S_Login, Login("legacy"));
        P::Pump(); P::Pump();
        const auto ev = g_net.Since(m);
        CHECK(ErrorCode(ev, b) == 426);
        CHECK(Closed(ev, b));
    }

    // ---- Accepted connection: full login path works and talks to the store ----
    const int beforeJoin = g_storeCalls.load();
    const uint32_t alice = Join("alice", "Alice");
    CHECK(g_storeCalls.load() > beforeJoin);
    CHECK(PlayerManager::GetInstance().GetPlayer(alice) && PlayerManager::GetInstance().GetPlayer(alice)->characterCreated);

    // ---- Pinned capabilities: Party v2 accepted; v1 and v3 refused (400); Motion v1 accepted ----
    {
        auto ev = Send(alice, PacketType::C2S_PartyCapabilities, C2S_PartyCapabilities{ 1 });
        CHECK(ErrorCode(ev, alice) == 400);
        CHECK(Of(ev, alice, PacketType::S2C_PartyReady).empty());
        CHECK(!Closed(ev, alice));
        ev = Send(alice, PacketType::C2S_PartyCapabilities, C2S_PartyCapabilities{ 3 });
        CHECK(ErrorCode(ev, alice) == 400);
        CHECK(Of(ev, alice, PacketType::S2C_PartyReady).empty());
        ev = Send(alice, PacketType::C2S_PartyCapabilities, C2S_PartyCapabilities{ 2 });
        const auto ready = Of(ev, alice, PacketType::S2C_PartyReady);
        CHECK(ready.size() == 1 && As<S2C_PartyReady>(ready[0]).version == 2);
        CHECK(ErrorCode(ev, alice) == 0);
        ev = Send(alice, PacketType::C2S_MotionCapabilities, C2S_MotionCapabilities{ 1 });
        const auto mr = Of(ev, alice, PacketType::S2C_MotionReady);
        CHECK(mr.size() == 1 && As<S2C_MotionReady>(mr[0]).version == 1);
        ev = Send(alice, PacketType::C2S_MotionCapabilities, C2S_MotionCapabilities{ 2 });
        const auto mr2 = Of(ev, alice, PacketType::S2C_MotionReady);
        CHECK(mr2.size() == 1 && As<S2C_MotionReady>(mr2[0]).version == 0);  // unsupported path: version 0
    }

    // ---- Loot v3 stays off: a matched release does not enable it ----
    {
        CHECK(!P::LootV3());
        const auto ev = Send(alice, PacketType::C2S_PartyLootMode, C2S_PartyLootMode{ 1, 0, 1 });
        CHECK(Of(ev, alice, PacketType::S2C_PartyLootMode).empty());
        CHECK(Of(ev, alice, PacketType::S2C_PartyResult).empty());
    }

    // ---- Duplicate Hello on a logged-in session: 400, close, logout ----
    {
        const size_t m = g_net.Mark();
        P::net().InjectRaw(alice, PacketType::C2S_ClientHello, GoodHello());
        P::Settle();
        const auto ev = g_net.Since(m);
        CHECK(ErrorCode(ev, alice) == 400);
        CHECK(Closed(ev, alice));
        CHECK(!PlayerManager::GetInstance().GetPlayer(alice));
    }
}

int main(int argc, char** argv)
{
    if (argc < 2) { std::printf("usage: gameserver_release_hello_tests <scratch dir>\n"); return 2; }
    const std::string db = std::string(argv[1]) + "/gameserver_release_hello.db";
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    {
        // A required client build of 0 is an invalid server configuration: Initialize refuses (exit code 2).
        auto o = P::Opts(db);
        o.requiredClientBuild = 0;
        CHECK(!P::gs().Initialize(o));
        CHECK(P::gs().StartupFailureCode() == 2);
    }
    if (!P::Start(db)) { std::printf("FAIL: Initialize failed\n"); return 1; }
    Run();
    P::Shutdown();
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    std::printf("gameserver_release_hello_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
