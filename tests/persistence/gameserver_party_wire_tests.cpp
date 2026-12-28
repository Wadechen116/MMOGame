// Party v1 wire handlers in GameServer (owner: Claude). Usage: gameserver_party_wire_tests <scratch dir>
// Drives C2S 35..42 through the real OnReceive path (fake in-process transport copied from gameserver_combat_tests;
// each test file is a standalone executable) and checks S2C 1041..1045 order, sizes and Shared PartyRules validity.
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

#include <deque>
#include <filesystem>
#include <set>

using namespace mmo;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); std::fflush(stdout); } } while (0)

static constexpr int64_t kTtl = 20000;
static int64_t g_ttl = kTtl;  // advertised TTL currently in force

struct GameServerTestPeer {
    static GameServer& gs() { return GameServer::GetInstance(); }
    static NetworkManager& net() { return NetworkManager::GetInstance(); }
    static bool Start(const std::string& db)
    {
        GameServer::Options o;
        o.allowUnpinnedCapsForTest = true;  // suites exercise non-release capability versions
        o.dbPath = db;
        o.kdfIterations = 1000;
        o.monsters = 2;
        o.seed = 7;
        o.nodeId = 1;
        o.bootId = 0x5678;
        o.partyInviteTtlMs = kTtl;
        return gs().Initialize(o);
    }
    static void Pump() { gs().PumpIngress(); }
    static void Settle(int rounds = 4)
    {
        for (int i = 0; i < rounds; i++) { Pump(); gs().persistence->Flush(); }
        Pump();
    }
    static void Shutdown() { gs().ShutdownGracefully(); }
    static mmo::core::party::PartyCore& Parties() { return gs().PartiesForTest(); }
    static void ExpireTick(int64_t now) { gs().PartyExpireTick(now); }
    static void Refill(uint32_t sid)
    {
        auto it = gs().partyPeers.find(sid);
        if (it != gs().partyPeers.end()) { it->second.milliTokens = GameServer::kPartyBurst * 1000; it->second.refillMs = mmo::platform::NowMs(); }
    }
    static void Drain(uint32_t sid)
    {
        auto it = gs().partyPeers.find(sid);
        if (it != gs().partyPeers.end()) { it->second.milliTokens = 0; it->second.refillMs = mmo::platform::NowMs() + 3600000; }
    }
    // Swaps in a fresh PartyCore with a short TTL (only while no party / invite exists).
    static void SetTtl(int64_t ms)
    {
        mmo::core::party::Config c;
        c.inviteTtlMs = ms;
        gs().parties = mmo::core::party::PartyCore(c);
        gs().partyInviteTtlMs = ms;
        g_ttl = ms;
    }
    static bool HasPeer(uint32_t sid) { return gs().partyPeers.count(sid) != 0; }
    // R-39 Phase 0 offline grace seams.
    static bool Offline(int64_t c) { return gs().PartyMemberOfflineForTest(c); }
    static void GraceTick(int64_t now) { gs().PartyGraceTickForTest(now); }
    static void ExpireAllGrace() { gs().PartyGraceTickForTest(INT64_MAX / 2); }
    static int64_t GraceMs() { return gs().partyOfflineGraceMs; }
    static void Mutant(bool on) { gs().partyImmediateLeaveMutantForTest = on; }
    // rc5blockers seams: party clock, grace deadline, late-entry / lease-origin mutants, lease loss.
    static void Now(int64_t t) { gs().partyNowOverrideForTest = t; }
    static int64_t Deadline(int64_t c) { return gs().PartyGraceDeadlineForTest(c); }
    static void EnterMutant(bool on) { gs().partyEnterIgnoresDeadlineMutantForTest = on; }
    static void LeaseOriginMutant(bool on) { gs().partyLeaseOriginMutantForTest = on; }
    static void LeaseLost(int64_t c) { gs().OnCharacterLeaseLost(c, mmo::persist::Error::LeaseExpired); }
    static PartyLootPlan Plan(int64_t killer, uint64_t gold) { return gs().PlanPartyLootForTest(killer, 0, gold, mmo::platform::NowMs()); }
    // The schema17 award freeze (EXP + gold lines) of a kill by `killer` at its own position.
    static bool FreezeAward(uint32_t killerSid, mmo::store::KillPartyRequest& out)
    {
        PlayerEntity* k = PlayerManager::GetInstance().GetPlayer(killerSid);
        if (!k) return false;
        MonsterEntity m{};
        m.level = k->level;
        m.goldReward = 70;
        m.x = k->x;
        m.y = k->y;
        mmo::core::world::PendingKill pk;
        pk.killerCharacterId = k->characterDbId;
        pk.exp = 100;
        pk.gold = 70;
        return gs().FreezePartyAward(*k, m, pk, out);
    }
    static const GameServer::PartyPeer& Peer(uint32_t sid) { return gs().partyPeers.at(sid); }
};
using P = GameServerTestPeer;

static PlayerEntity* Player(uint32_t sid) { return PlayerManager::GetInstance().GetPlayer(sid); }
static int64_t CharOf(uint32_t sid) { return Player(sid) ? Player(sid)->characterDbId : 0; }
static uint32_t PartyOf(uint32_t sid) { return P::Parties().PartyOf(CharOf(sid)); }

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
    cc.characterClass = (uint8_t)CharacterClass::Warrior;
    P::net().Inject(sid, PacketType::C2S_CreateCharacter, cc);
    P::Settle();
    return sid;
}

static std::vector<NetEvent> Of(const std::vector<NetEvent>& ev, uint32_t sid, PacketType t)
{
    std::vector<NetEvent> out;
    for (const auto& e : ev)
        if (e.kind == NetEvent::Kind::Packet && e.session == sid && e.type == t) out.push_back(e);
    return out;
}
static std::vector<NetEvent> PartyPackets(const std::vector<NetEvent>& ev, uint32_t sid)
{
    std::vector<NetEvent> out;
    for (const auto& e : ev)
        if (e.kind == NetEvent::Kind::Packet && e.session == sid && (uint16_t)e.type >= 1041 && (uint16_t)e.type <= 1045) out.push_back(e);
    return out;
}
template <typename T> static T As(const NetEvent& e) { T v{}; std::memcpy(&v, e.payload.data(), std::min(sizeof(T), e.payload.size())); return v; }

// Every party S2C in `ev`: byte-exact body size and Shared PartyRules validity.
static void CheckWire(const std::vector<NetEvent>& ev)
{
    for (const auto& e : ev)
    {
        if (e.kind != NetEvent::Kind::Packet) continue;
        switch (e.type)
        {
        case PacketType::S2C_PartyReady: CHECK(e.payload.size() == 7); CHECK(PartyRules::Valid(As<S2C_PartyReady>(e))); break;
        case PacketType::S2C_PartyResult: CHECK(e.payload.size() == 14); CHECK(PartyRules::Valid(As<S2C_PartyResult>(e))); break;
        case PacketType::S2C_PartyInvite: CHECK(e.payload.size() == 48); CHECK(PartyRules::Valid(As<S2C_PartyInvite>(e), (uint32_t)g_ttl)); break;
        case PacketType::S2C_PartySnapshot: CHECK(e.payload.size() == 266); CHECK(PartyRules::Valid(As<S2C_PartySnapshot>(e))); break;
        case PacketType::S2C_PartyInviteClosed: CHECK(e.payload.size() == 5); CHECK(PartyRules::Valid(As<S2C_PartyInviteClosed>(e))); break;
        default: break;
        }
    }
}

static std::map<uint32_t, uint32_t> g_rid;
template <typename T> static std::vector<NetEvent> Send(uint32_t sid, PacketType type, const T& body, bool refill = true)
{
    if (refill) P::Refill(sid);
    const size_t m = g_net.Mark();
    P::net().Inject(sid, type, body);
    P::Pump();
    auto ev = g_net.Since(m);
    CheckWire(ev);
    return ev;
}
static std::vector<NetEvent> Hs(uint32_t sid, uint16_t version = 1)
{
    C2S_PartyCapabilities c{ version };
    return Send(sid, PacketType::C2S_PartyCapabilities, c, false);
}
static S2C_PartyResult ResultOf(const std::vector<NetEvent>& ev, uint32_t sid)
{
    const auto r = Of(ev, sid, PacketType::S2C_PartyResult);
    CHECK(r.size() == 1);
    return r.empty() ? S2C_PartyResult{} : As<S2C_PartyResult>(r[0]);
}
static S2C_PartySnapshot SnapOf(const std::vector<NetEvent>& ev, uint32_t sid)
{
    const auto r = Of(ev, sid, PacketType::S2C_PartySnapshot);
    CHECK(r.size() == 1);  // exactly one final snapshot per recipient
    return r.empty() ? S2C_PartySnapshot{} : As<S2C_PartySnapshot>(r[0]);
}
static uint32_t Rid(uint32_t sid) { return ++g_rid[sid]; }
static std::vector<NetEvent> Create(uint32_t sid) { return Send(sid, PacketType::C2S_PartyCreate, C2S_PartyCreate{ Rid(sid), 0 }); }
static std::vector<NetEvent> Invite(uint32_t sid, uint32_t target)
{ return Send(sid, PacketType::C2S_PartyInvite, C2S_PartyInvite{ Rid(sid), PartyOf(sid), target }); }
static std::vector<NetEvent> Respond(uint32_t sid, uint32_t inviteId, bool accept)
{ return Send(sid, PacketType::C2S_PartyRespond, C2S_PartyRespond{ Rid(sid), inviteId, (uint8_t)(accept ? 1 : 0) }); }
static std::vector<NetEvent> Leave(uint32_t sid) { return Send(sid, PacketType::C2S_PartyLeave, C2S_PartyLeave{ Rid(sid), PartyOf(sid) }); }
static std::vector<NetEvent> Kick(uint32_t sid, uint32_t t) { return Send(sid, PacketType::C2S_PartyKick, C2S_PartyKick{ Rid(sid), PartyOf(sid), t }); }
static std::vector<NetEvent> Delegate(uint32_t sid, uint32_t t) { return Send(sid, PacketType::C2S_PartyDelegate, C2S_PartyDelegate{ Rid(sid), PartyOf(sid), t }); }
static uint8_t Code(const std::vector<NetEvent>& ev, uint32_t sid) { return ResultOf(ev, sid).result; }
static constexpr uint8_t kOk = (uint8_t)PartyResultCode::Ok;

// Invite + accept over the wire; true when `who` ends in `leader`'s party.
static bool FormParty(uint32_t leader, uint32_t who)
{
    const auto ev = Invite(leader, who);
    const auto r = ResultOf(ev, leader);
    if (r.result != kOk) return false;
    const auto ev2 = Respond(who, r.inviteId, true);
    return Code(ev2, who) == kOk && PartyOf(who) == PartyOf(leader);
}

static void Disconnect(uint32_t sid) { P::net().InjectDisconnect(sid); P::Settle(); }

static void RunHandshake()
{
    const uint32_t a = Join("hs_a", "HsA"), legacy = Join("hs_l", "HsL");
    CHECK(Player(a) && Player(legacy));
    // Un-negotiated session, bad version: one 400, no party packet, stays non-capable, connection stays open.
    {
        const auto ev = Hs(legacy, 4);
        CHECK(Of(ev, legacy, PacketType::S2C_Error).size() == 1);
        CHECK(Of(ev, legacy, PacketType::S2C_Error).size() == 1 && As<S2C_Error>(Of(ev, legacy, PacketType::S2C_Error)[0]).errorCode == 400);
        CHECK(PartyPackets(ev, legacy).empty());
        CHECK(!P::HasPeer(legacy));
        CHECK(P::net().GetSession(legacy) && P::net().GetSession(legacy)->IsLive());
    }
    // Requests from a non-capable session: ignored entirely.
    {
        const auto ev = Send(legacy, PacketType::C2S_PartyCreate, C2S_PartyCreate{ 1, 0 });
        CHECK(PartyPackets(ev, legacy).empty());
        CHECK(PartyOf(legacy) == 0);
    }
    // v1: Ready, then the (empty) Sync snapshot.
    {
        const auto ev = Hs(a);
        const auto pk = PartyPackets(ev, a);
        CHECK(pk.size() == 2);
        if (pk.size() == 2)
        {
            CHECK(pk[0].type == PacketType::S2C_PartyReady && pk[1].type == PacketType::S2C_PartySnapshot);
            const auto r = As<S2C_PartyReady>(pk[0]);
            CHECK(r.version == 1 && r.maxMembers == 7 && r.inviteTtlMs == (uint32_t)kTtl);
            const auto s = As<S2C_PartySnapshot>(pk[1]);
            CHECK(s.partyId == 0 && s.memberCount == 0 && s.reason == (uint8_t)PartySnapshotReason::Sync);
        }
    }
    // Legacy cannot be targeted and receives nothing.
    {
        const auto ev = Invite(a, legacy);
        CHECK(Code(ev, a) == (uint8_t)PartyResultCode::InvalidTarget);
        CHECK(ResultOf(ev, a).partyId == 0 && ResultOf(ev, a).inviteId == 0);
        CHECK(PartyPackets(ev, legacy).empty());
        CHECK(PartyOf(a) == 0 && P::Parties().InviteCount() == 0);
    }
    // Create, then a negotiated session sends a bad version: only 400; capability, membership, cache, high-water
    // and limiter untouched.
    {
        const auto ev = Create(a);
        const auto r = ResultOf(ev, a);
        CHECK(r.result == kOk && r.operation == (uint8_t)PartyOperation::Create && r.partyId != 0 && r.inviteId == 0);
        CHECK(r.partyId == PartyOf(a));
        const auto s = SnapOf(ev, a);
        CHECK(s.partyId == r.partyId && s.memberCount == 1 && s.leaderAlias == a && s.members[0].alias == a);
        CHECK(std::strcmp(s.members[0].name, "HsA") == 0);
        CHECK(s.reason == (uint8_t)PartySnapshotReason::MembershipChanged && s.subjectAlias == a);
        // ordering: Result before Snapshot
        const auto pk = PartyPackets(ev, a);
        CHECK(pk.size() == 2 && pk[0].type == PacketType::S2C_PartyResult);
        const auto again = Create(a);
        CHECK(Code(again, a) == (uint8_t)PartyResultCode::AlreadyInParty);
        CHECK(Of(again, a, PacketType::S2C_PartySnapshot).empty());

        const auto& peer = P::Peer(a);
        const uint32_t hw = peer.highWater, tokens = peer.milliTokens;
        const size_t cached = peer.cache.size();
        const uint32_t pid = PartyOf(a);
        const auto bad = Hs(a, 9);
        CHECK(Of(bad, a, PacketType::S2C_Error).size() == 1);
        CHECK(PartyPackets(bad, a).empty());
        const auto& peer2 = P::Peer(a);
        CHECK(peer2.capable && peer2.highWater == hw && peer2.milliTokens == tokens && peer2.cache.size() == cached);
        CHECK(PartyOf(a) == pid);
        CHECK(P::net().GetSession(a) && P::net().GetSession(a)->IsLive());
        // Repeated v1 handshake: resends state (Ready + full snapshot), resets nothing.
        const auto re = Hs(a);
        CHECK(Of(re, a, PacketType::S2C_PartyReady).size() == 1);
        const auto rs = SnapOf(re, a);
        CHECK(rs.partyId == pid && rs.memberCount == 1 && rs.reason == (uint8_t)PartySnapshotReason::Sync && rs.subjectAlias == 0);
        CHECK(P::Peer(a).highWater == hw && P::Peer(a).cache.size() == cached);
        // still usable: a resend of the earlier Create returns the cached Result
        const auto rep = Send(a, PacketType::C2S_PartyCreate, C2S_PartyCreate{ g_rid[a] - 1, 0 });
        CHECK(Code(rep, a) == kOk && PartyPackets(rep, a).size() == 1);
    }
    Disconnect(a);
    Disconnect(legacy);
    P::ExpireAllGrace();  // R-39 Phase 0: disconnected members leave at grace expiry
    CHECK(P::Parties().PartyCount() == 0);
}

static void RunInviteLifecycle()
{
    const uint32_t a = Join("il_a", "IlA"), b = Join("il_b", "IlB"), c = Join("il_c", "IlC");
    for (uint32_t x : { a, b, c }) Hs(x);
    // Partyless invite auto-creates; target gets Invite after the inviter's Result + Snapshot.
    uint32_t inv1 = 0, pid = 0;
    {
        const auto ev = Invite(a, b);
        const auto r = ResultOf(ev, a);
        CHECK(r.result == kOk && r.partyId != 0 && r.inviteId != 0);
        inv1 = r.inviteId;
        pid = r.partyId;
        CHECK(PartyOf(a) == pid);
        const auto s = SnapOf(ev, a);
        CHECK(s.partyId == pid && s.memberCount == 1 && s.reason == (uint8_t)PartySnapshotReason::MembershipChanged);
        const auto iv = Of(ev, b, PacketType::S2C_PartyInvite);
        CHECK(iv.size() == 1);
        if (!iv.empty())
        {
            const auto i = As<S2C_PartyInvite>(iv[0]);
            CHECK(i.inviteId == inv1 && i.inviterAlias == a && i.partyId == pid && std::strcmp(i.inviterName, "IlA") == 0);
            CHECK(i.expiresInMs > 0 && i.expiresInMs <= (uint32_t)kTtl);
        }
        CHECK(Of(ev, b, PacketType::S2C_PartySnapshot).empty());
        CHECK(PartyPackets(ev, c).empty());
    }
    // Handshake again on b: Ready, Snapshot, then the still-valid inbound invite.
    {
        const auto ev = Hs(b);
        const auto pk = PartyPackets(ev, b);
        CHECK(pk.size() == 3 && pk.size() == 3 && pk[2].type == PacketType::S2C_PartyInvite);
    }
    // Decline: solo party kept, InviteClosed Declined to both, no snapshot.
    {
        const auto ev = Respond(b, inv1, false);
        const auto r = ResultOf(ev, b);
        CHECK(r.result == kOk && r.inviteId == inv1 && r.partyId == 0);
        for (uint32_t x : { a, b })
        {
            const auto cl = Of(ev, x, PacketType::S2C_PartyInviteClosed);
            CHECK(cl.size() == 1 && As<S2C_PartyInviteClosed>(cl[0]).inviteId == inv1 &&
                  As<S2C_PartyInviteClosed>(cl[0]).reason == (uint8_t)PartyInviteCloseReason::Declined);
        }
        CHECK(Of(ev, a, PacketType::S2C_PartySnapshot).empty());
        CHECK(PartyOf(a) == pid && P::Parties().Members(pid).size() == 1);
    }
    // Expiry by the server tick: InviteClosed Expired to both; party stays.
    {
        const auto ev = Invite(a, b);
        const uint32_t inv2 = ResultOf(ev, a).inviteId;
        CHECK(inv2 != 0 && inv2 != inv1);
        CHECK(Of(ev, a, PacketType::S2C_PartySnapshot).empty());  // existing party: no membership change
        const size_t m = g_net.Mark();
        P::ExpireTick((int64_t)mmo::platform::NowMs() + kTtl + 1);
        const auto ex = g_net.Since(m);
        CheckWire(ex);
        for (uint32_t x : { a, b })
        {
            const auto cl = Of(ex, x, PacketType::S2C_PartyInviteClosed);
            CHECK(cl.size() == 1 && As<S2C_PartyInviteClosed>(cl[0]).inviteId == inv2 &&
                  As<S2C_PartyInviteClosed>(cl[0]).reason == (uint8_t)PartyInviteCloseReason::Expired);
        }
        CHECK(P::Parties().InviteCount() == 0 && PartyOf(a) == pid);
        // Accepting the expired one now: NoInvite, inviteId echoed.
        const auto late = Respond(b, inv2, true);
        CHECK(Code(late, b) == (uint8_t)PartyResultCode::NoInvite && ResultOf(late, b).inviteId == inv2);
    }
    // Old invite A cannot be accepted once B was issued: InviteMismatch, B kept.
    {
        const auto e3 = Invite(a, b);
        const uint32_t inv3 = ResultOf(e3, a).inviteId;
        const auto bad = Respond(b, inv1, true);
        CHECK(Code(bad, b) == (uint8_t)PartyResultCode::InviteMismatch);
        CHECK(ResultOf(bad, b).inviteId == inv1 && ResultOf(bad, b).partyId == 0);
        CHECK(PartyPackets(bad, a).empty() && Of(bad, b, PacketType::S2C_PartyInviteClosed).empty());
        CHECK(P::Parties().InviteFor(CharOf(b)) && P::Parties().InviteFor(CharOf(b))->inviteId == inv3);
        // Accept B: Accepted to both, one snapshot each (leader first).
        const auto ok = Respond(b, inv3, true);
        CHECK(Code(ok, b) == kOk && ResultOf(ok, b).partyId == pid);
        for (uint32_t x : { a, b })
        {
            const auto s = SnapOf(ok, x);
            CHECK(s.partyId == pid && s.memberCount == 2 && s.leaderAlias == a && s.members[0].alias == a && s.members[1].alias == b);
            CHECK(s.subjectAlias == b && s.reason == (uint8_t)PartySnapshotReason::MembershipChanged);
            const auto cl = Of(ok, x, PacketType::S2C_PartyInviteClosed);
            CHECK(cl.size() == 1 && As<S2C_PartyInviteClosed>(cl[0]).reason == (uint8_t)PartyInviteCloseReason::Accepted);
        }
        // order for b: Result, Snapshot, InviteClosed
        const auto pk = PartyPackets(ok, b);
        CHECK(pk.size() == 3 && pk[0].type == PacketType::S2C_PartyResult && pk[1].type == PacketType::S2C_PartySnapshot &&
              pk[2].type == PacketType::S2C_PartyInviteClosed);
        CHECK(PartyPackets(ok, c).empty());
    }
    // Non-leader invite / kick refused, nothing broadcast.
    {
        const auto ev = Invite(b, c);
        CHECK(Code(ev, b) == (uint8_t)PartyResultCode::NotLeader && ResultOf(ev, b).inviteId == 0);
        CHECK(PartyPackets(ev, a).empty() && PartyPackets(ev, c).empty());
        const auto k = Kick(b, a);
        CHECK(Code(k, b) == (uint8_t)PartyResultCode::NotLeader && PartyPackets(k, a).empty());
        CHECK(PartyOf(a) == pid && PartyOf(b) == pid);
    }
    // expectedPartyId mismatch.
    {
        const auto ev = Send(a, PacketType::C2S_PartyKick, C2S_PartyKick{ Rid(a), pid + 1000, b });
        CHECK(Code(ev, a) == (uint8_t)PartyResultCode::PartyMismatch && ResultOf(ev, a).partyId == pid);
        CHECK(PartyOf(b) == pid && PartyPackets(ev, b).empty());
        const auto iv = Send(c, PacketType::C2S_PartyInvite, C2S_PartyInvite{ Rid(c), pid, a });
        CHECK(Code(iv, c) == (uint8_t)PartyResultCode::PartyMismatch && PartyOf(c) == 0);
        const auto unknown = Send(a, PacketType::C2S_PartyInvite, C2S_PartyInvite{ Rid(a), pid, 99999 });
        CHECK(Code(unknown, a) == (uint8_t)PartyResultCode::InvalidTarget);
    }
    // Delegate: leader first in the snapshot, old leader second.
    {
        CHECK(FormParty(a, c));
        const auto ev = Delegate(a, c);
        CHECK(Code(ev, a) == kOk);
        for (uint32_t x : { a, b, c })
        {
            const auto s = SnapOf(ev, x);
            CHECK(s.leaderAlias == c && s.members[0].alias == c && s.members[1].alias == a && s.members[2].alias == b);
            CHECK(s.memberCount == 3 && s.subjectAlias == a);
        }
        CHECK(P::Parties().Leader(pid) == CharOf(c));
        const auto old = Kick(a, b);
        CHECK(Code(old, a) == (uint8_t)PartyResultCode::NotLeader);
    }
    // Kick: kicked gets the empty snapshot (Kicked, subject), the rest the final one.
    {
        const auto ev = Kick(c, b);
        CHECK(Code(ev, c) == kOk && ResultOf(ev, c).partyId == pid);
        const auto sb = SnapOf(ev, b);
        CHECK(sb.partyId == 0 && sb.memberCount == 0 && sb.leaderAlias == 0 && sb.reason == (uint8_t)PartySnapshotReason::Kicked && sb.subjectAlias == b);
        for (uint32_t x : { a, c })
        {
            const auto s = SnapOf(ev, x);
            CHECK(s.memberCount == 2 && s.leaderAlias == c && s.reason == (uint8_t)PartySnapshotReason::Kicked && s.subjectAlias == b);
        }
        CHECK(PartyOf(b) == 0);
    }
    // Leave until the last member leaves: the party is deleted.
    {
        const auto ev = Leave(c);  // leader leaves: a takes over, solo party stays
        CHECK(Code(ev, c) == kOk && ResultOf(ev, c).partyId == 0);
        CHECK(SnapOf(ev, c).memberCount == 0 && SnapOf(ev, c).reason == (uint8_t)PartySnapshotReason::Left);
        const auto sa = SnapOf(ev, a);
        CHECK(sa.partyId == pid && sa.memberCount == 1 && sa.leaderAlias == a && sa.subjectAlias == c);
        const auto last = Leave(a);
        CHECK(Code(last, a) == kOk && ResultOf(last, a).partyId == 0);
        const auto s = SnapOf(last, a);
        CHECK(s.memberCount == 0 && s.reason == (uint8_t)PartySnapshotReason::Disbanded && s.subjectAlias == a);
        P::ExpireAllGrace();  // R-39 Phase 0: disconnected members leave at grace expiry
        CHECK(P::Parties().PartyCount() == 0);
        const auto none = Send(a, PacketType::C2S_PartyLeave, C2S_PartyLeave{ Rid(a), pid });
        CHECK(Code(none, a) == (uint8_t)PartyResultCode::PartyMismatch);
    }
    for (uint32_t x : { a, b, c }) P::net().InjectDisconnect(x);
    P::Settle();
    P::ExpireAllGrace();  // R-39 Phase 0: disconnected members leave at grace expiry
    CHECK(P::Parties().PartyCount() == 0 && P::Parties().InviteCount() == 0);
}

static void RunCap()
{
    std::vector<uint32_t> m;
    for (int i = 0; i < 8; i++)
    {
        const std::string acc = "cap_" + std::to_string(i), nm = "Cap" + std::to_string(i);
        m.push_back(Join(acc.c_str(), nm.c_str()));
        Hs(m.back());
    }
    for (int i = 1; i < 7; i++) CHECK(FormParty(m[0], m[i]));
    const uint32_t pid = PartyOf(m[0]);
    CHECK(P::Parties().Members(pid).size() == 7);
    const auto ev = Invite(m[0], m[7]);
    CHECK(Code(ev, m[0]) == (uint8_t)PartyResultCode::PartyFull && ResultOf(ev, m[0]).inviteId == 0);
    CHECK(PartyPackets(ev, m[7]).empty() && PartyOf(m[7]) == 0);
    {
        const auto s = Send(m[3], PacketType::C2S_PartySync, C2S_PartySync{ Rid(m[3]) });
        const auto sn = SnapOf(s, m[3]);
        CHECK(Code(s, m[3]) == kOk && ResultOf(s, m[3]).partyId == pid);
        CHECK(sn.memberCount == 7 && sn.reason == (uint8_t)PartySnapshotReason::Sync && sn.subjectAlias == 0);
        bool order = true;
        for (int i = 0; i < 7; i++) order = order && sn.members[i].alias == m[i];
        CHECK(order);
        CHECK(PartyPackets(s, m[0]).empty());
    }
    // R-39 Phase 0: disconnect of a member keeps it in the party (offline grace); the remaining six get one
    // MembershipChanged snapshot without it (no offline flag on the v1 wire).
    {
        const size_t mk = g_net.Mark();
        Disconnect(m[2]);
        const auto ev2 = g_net.Since(mk);
        CheckWire(ev2);
        CHECK(P::Parties().Members(pid).size() == 7);
        for (int i = 0; i < 7; i++)
        {
            if (i == 2) continue;
            const auto s = SnapOf(ev2, m[i]);
            CHECK(s.memberCount == 6 && s.reason == (uint8_t)PartySnapshotReason::MembershipChanged && s.subjectAlias == m[2]);
        }
    }
    // Disconnect of the leader: it stays leader (v15) and the offline m[2] still holds its slot (party full: 7);
    // the v1 wire can only show the online members (members[0] = first online member). (Invites of an offline
    // leader: RunOfflineGrace.)
    {
        const size_t mk = g_net.Mark();
        Disconnect(m[0]);
        const auto ev2 = g_net.Since(mk);
        CheckWire(ev2);
        CHECK(P::Parties().Leader(pid) == CharOf(m[0]) || P::Offline(P::Parties().Leader(pid)));
        CHECK(P::Parties().Members(pid).size() == 7);
        const auto s = SnapOf(ev2, m[1]);
        CHECK(s.memberCount == 5 && s.leaderAlias == m[1]);
        CHECK(Code(Invite(m[1], m[7]), m[1]) == (uint8_t)PartyResultCode::NotLeader);
    }
    for (int i = 1; i < 8; i++) if (i != 2) P::net().InjectDisconnect(m[i]);
    P::Settle();
    P::ExpireAllGrace();
    CHECK(P::Parties().PartyCount() == 0 && P::Parties().InviteCount() == 0);
}

static void RunReplay()
{
    const uint32_t a = Join("rp_a", "RpA"), b = Join("rp_b", "RpB");
    Hs(a);
    Hs(b);
    const C2S_PartyInvite inv{ 100, 0, b };
    const auto first = Send(a, PacketType::C2S_PartyInvite, inv);
    const auto r1 = ResultOf(first, a);
    CHECK(r1.result == kOk);
    const size_t invites = P::Parties().InviteCount(), partiesN = P::Parties().PartyCount();
    // Exact resend: the cached Result only; no state change, no broadcast.
    const auto rep = Send(a, PacketType::C2S_PartyInvite, inv);
    CHECK(PartyPackets(rep, a).size() == 1 && PartyPackets(rep, b).empty());
    CHECK(std::memcmp(&r1, Of(rep, a, PacketType::S2C_PartyResult)[0].payload.data(), sizeof(r1)) == 0);
    CHECK(P::Parties().InviteCount() == invites && P::Parties().PartyCount() == partiesN);
    // Same id, different body: RequestConflict (and different op type too).
    const auto conf = Send(a, PacketType::C2S_PartyInvite, C2S_PartyInvite{ 100, r1.partyId, b });
    CHECK(Code(conf, a) == (uint8_t)PartyResultCode::RequestConflict && PartyPackets(conf, b).empty());
    const auto conf2 = Send(a, PacketType::C2S_PartySync, C2S_PartySync{ 100 });
    CHECK(Code(conf2, a) == (uint8_t)PartyResultCode::RequestConflict && Of(conf2, a, PacketType::S2C_PartySnapshot).empty());
    // Below the high-water mark and not cached: RequestExpired.
    const auto old = Send(a, PacketType::C2S_PartySync, C2S_PartySync{ 50 });
    CHECK(Code(old, a) == (uint8_t)PartyResultCode::RequestExpired && Of(old, a, PacketType::S2C_PartySnapshot).empty());
    // Eviction: 64 newer requests push id 100 out -> RequestExpired.
    for (uint32_t i = 0; i < 64; i++) Send(a, PacketType::C2S_PartySync, C2S_PartySync{ 200 + i });
    const auto ev = Send(a, PacketType::C2S_PartyInvite, inv);
    CHECK(Code(ev, a) == (uint8_t)PartyResultCode::RequestExpired && PartyPackets(ev, b).empty());
    const auto kept = Send(a, PacketType::C2S_PartySync, C2S_PartySync{ 263 });
    CHECK(Code(kept, a) == kOk && Of(kept, a, PacketType::S2C_PartySnapshot).empty());  // cached Sync: no snapshot
    // Rate limit: burst 10, the 11th new request in the same instant is RateLimited and still recorded.
    P::Refill(a);
    uint32_t rid = 1000;
    for (int i = 0; i < 10; i++) CHECK(Code(Send(a, PacketType::C2S_PartySync, C2S_PartySync{ ++rid }, false), a) == kOk);
    P::Drain(a);
    const C2S_PartyLeave lv{ ++rid, PartyOf(a) };
    const auto lim = Send(a, PacketType::C2S_PartyLeave, lv, false);
    CHECK(Code(lim, a) == (uint8_t)PartyResultCode::RateLimited && PartyOf(a) != 0);
    CHECK(Of(lim, a, PacketType::S2C_PartySnapshot).empty());
    P::Refill(a);
    const auto lim2 = Send(a, PacketType::C2S_PartyLeave, lv, false);  // replay of a rate-limited request: cached
    CHECK(Code(lim2, a) == (uint8_t)PartyResultCode::RateLimited && PartyOf(a) != 0);
    CHECK(P::Peer(a).highWater == rid);
    Disconnect(a);
    Disconnect(b);
    P::ExpireAllGrace();  // R-39 Phase 0: disconnected members leave at grace expiry
    CHECK(P::Parties().PartyCount() == 0 && P::Parties().InviteCount() == 0);
}

// An invite that expired before any tick purged it, replaced by a new Invite to the same target: the old one
// closes Expired exactly once to both sides, the new one is open.
static void RunExpiredReplace()
{
    P::ExpireAllGrace();  // R-39 Phase 0: disconnected members leave at grace expiry
    CHECK(P::Parties().PartyCount() == 0 && P::Parties().InviteCount() == 0);
    P::SetTtl(200);
    const uint32_t a = Join("er_a", "ErA"), b = Join("er_b", "ErB");
    Hs(a);
    Hs(b);
    const auto e1 = Invite(a, b);
    const uint32_t old = ResultOf(e1, a).inviteId;
    CHECK(old != 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(400));  // crosses expiresAt; no SimulationTick runs here
    CHECK(P::Parties().InviteCount() == 1);
    const auto e2 = Invite(a, b);
    const auto r2 = ResultOf(e2, a);
    CHECK(r2.result == kOk && r2.inviteId != old);
    for (uint32_t x : { a, b })
    {
        const auto cl = Of(e2, x, PacketType::S2C_PartyInviteClosed);
        CHECK(cl.size() == 1);
        CHECK(!cl.empty() && As<S2C_PartyInviteClosed>(cl[0]).inviteId == old &&
              As<S2C_PartyInviteClosed>(cl[0]).reason == (uint8_t)PartyInviteCloseReason::Expired);
    }
    const auto iv = Of(e2, b, PacketType::S2C_PartyInvite);
    CHECK(iv.size() == 1 && !iv.empty() && As<S2C_PartyInvite>(iv[0]).inviteId == r2.inviteId);
    CHECK(P::Parties().InviteFor(CharOf(b)) && P::Parties().InviteFor(CharOf(b))->inviteId == r2.inviteId);
    Disconnect(a);
    Disconnect(b);
    P::ExpireAllGrace();  // R-39 Phase 0: disconnected members leave at grace expiry
    CHECK(P::Parties().PartyCount() == 0 && P::Parties().InviteCount() == 0);
}


// ---- R-39 Phase 0: disconnect / logout keep the party for the offline grace (user decision 2026-12-28) ----
static bool HasLine(const mmo::store::KillPartyRequest& r, int64_t c)
{
    for (const auto& l : r.awards) if (l.characterId == c) return true;
    return false;
}
static void RunOfflineGrace()
{
    CHECK(P::GraceMs() == 300000);  // default 5 min
    const uint32_t a = Join("og_a", "OgA"), b = Join("og_b", "OgB"), c = Join("og_c", "OgC"), d = Join("og_d", "OgD");
    for (uint32_t x : { a, b, c, d }) Hs(x);
    const int64_t ca = CharOf(a), cb = CharOf(b), cc = CharOf(c), cd = CharOf(d);
    CHECK(FormParty(a, b) && FormParty(a, c));
    const uint32_t pid = PartyOf(a);
    CHECK(pid != 0);
    // (1) Member disconnect: still a member, shown as absent (no Left) to the others.
    {
        const size_t mk = g_net.Mark();
        Disconnect(b);
        const auto ev = g_net.Since(mk);
        CheckWire(ev);
        CHECK(P::Parties().PartyOf(cb) == pid && P::Parties().Members(pid).size() == 3 && P::Offline(cb));
        for (uint32_t x : { a, c })
        {
            const auto s = SnapOf(ev, x);
            CHECK(s.reason == (uint8_t)PartySnapshotReason::MembershipChanged && s.memberCount == 2 && s.leaderAlias == a);
        }
        // Offline member gets no loot share / item turn and no EXP / gold line.
        const auto plan = P::Plan(ca, 90);
        CHECK(std::find(plan.eligible.begin(), plan.eligible.end(), cb) == plan.eligible.end());
        CHECK(std::find(plan.eligible.begin(), plan.eligible.end(), cc) != plan.eligible.end());
        bool bMoney = false;
        for (const auto& mny : plan.money) if (mny.first == cb) bMoney = true;
        CHECK(!bMoney);
        mmo::store::KillPartyRequest award;
        CHECK(P::FreezeAward(a, award));
        CHECK(!HasLine(award, cb) && HasLine(award, ca) && HasLine(award, cc));
    }
    // (2) Reconnect within grace: same party, same leader; the client gets the roster at its handshake.
    uint32_t b2 = 0;
    {
        const size_t mk = g_net.Mark();
        b2 = Join("og_b", "OgB");
        CHECK(CharOf(b2) == cb && !P::Offline(cb) && P::Parties().PartyOf(cb) == pid && P::Parties().Leader(pid) == ca);
        const auto ev = g_net.Since(mk);
        const auto s = SnapOf(ev, a);
        CHECK(s.reason == (uint8_t)PartySnapshotReason::MembershipChanged && s.memberCount == 3);
        const auto h = Hs(b2);
        const auto sn = SnapOf(h, b2);
        CHECK(sn.partyId == pid && sn.memberCount == 3 && sn.leaderAlias == a && sn.reason == (uint8_t)PartySnapshotReason::Sync);
        mmo::store::KillPartyRequest award;
        CHECK(P::FreezeAward(a, award) && HasLine(award, cb));  // back online: shares again
    }
    // (3) Leader offline with an invite out: stays leader; members cannot invite; the invite can still be accepted.
    uint32_t e = Join("og_e", "OgE");
    Hs(e);
    {
        const auto iv = Invite(a, d);
        CHECK(Code(iv, a) == kOk);
        const uint32_t inviteId = ResultOf(iv, a).inviteId;
        const size_t mk = g_net.Mark();
        Disconnect(a);
        const auto ev = g_net.Since(mk);
        CHECK(Of(ev, d, PacketType::S2C_PartyInviteClosed).empty());  // the offline leader's invite stays valid
        CHECK(P::Parties().Leader(pid) == ca && P::Offline(ca));
        CHECK(Code(Invite(b2, e), b2) == (uint8_t)PartyResultCode::NotLeader);
        const auto acc = Respond(d, inviteId, true);
        CHECK(Code(acc, d) == kOk && P::Parties().PartyOf(cd) == pid && P::Parties().Leader(pid) == ca);
        CHECK(P::Parties().Members(pid).size() == 4);
    }
    // (4) Leader back within grace: still leader (leaderAlias = its new session).
    uint32_t a2 = Join("og_a", "OgA");
    {
        CHECK(!P::Offline(ca) && P::Parties().Leader(pid) == ca);
        const auto sn = SnapOf(Hs(a2), a2);
        CHECK(sn.partyId == pid && sn.leaderAlias == a2 && sn.memberCount == 4);
    }
    // (5) Grace expiry of the leader: just before -> nothing; at the deadline -> leaves, first online member leads.
    {
        const int64_t t0 = (int64_t)mmo::platform::NowMs();
        Disconnect(a2);
        CHECK(P::Offline(ca));
        P::GraceTick(t0 + P::GraceMs() - 1000);  // the deadline is >= t0 + grace
        CHECK(P::Parties().PartyOf(ca) == pid && P::Parties().Leader(pid) == ca);
        const size_t mk = g_net.Mark();
        P::GraceTick((int64_t)mmo::platform::NowMs() + P::GraceMs());
        const auto ev = g_net.Since(mk);
        CheckWire(ev);
        CHECK(P::Parties().PartyOf(ca) == 0 && !P::Offline(ca));
        CHECK(P::Parties().Leader(pid) == cb && P::Parties().Members(pid).size() == 3);
        for (uint32_t x : { b2, c, d })
        {
            const auto s = SnapOf(ev, x);
            CHECK(s.reason == (uint8_t)PartySnapshotReason::Left && s.memberCount == 3 && s.leaderAlias == b2);
        }
    }
    // (6) Everyone offline, all graces expire: the party is deleted (heir order: RunOfflineGraceHeirOrder).
    {
        Disconnect(b2);
        Disconnect(c);
        Disconnect(d);
        CHECK(P::Parties().Members(pid).size() == 3 && P::Parties().Leader(pid) == cb);
        P::ExpireAllGrace();
        CHECK(P::Parties().PartyOf(cb) == 0 && P::Parties().PartyOf(cc) == 0 && P::Parties().PartyOf(cd) == 0);
    }
    // (7) Must-fail mutant: the old immediate leave breaks the grace expectations.
    {
        P::Mutant(true);
        const uint32_t x = Join("og_x", "OgX"), y = Join("og_y", "OgY");
        Hs(x);
        Hs(y);
        const int64_t cy = CharOf(y);
        int violations = 0;
        if (FormParty(x, y))
        {
            const uint32_t px = PartyOf(x);
            Disconnect(y);
            if (P::Parties().PartyOf(cy) != px) violations++;
            if (!P::Offline(cy)) violations++;
        }
        else violations = -100;
        P::Mutant(false);
        std::printf("mutant immediate-leave: %d violations (must be > 0)\n", violations);
        CHECK(violations > 0);
        P::net().InjectDisconnect(x);
        P::Settle();
    }
    P::net().InjectDisconnect(e);
    P::Settle();
    P::ExpireAllGrace();
    CHECK(P::Parties().PartyCount() == 0);
}

// Heir choice. Online leader leaving: the first ONLINE member, not an offline Members[1]. Grace expiry of a leader
// with nobody online: the EARLIEST-JOINED remaining member (not roster order, which Delegate reshuffles).
static void RunOfflineGraceHeirOrder()
{
    const uint32_t l = Join("oh_l", "OhL"), a = Join("oh_a", "OhA"), b = Join("oh_b", "OhB"), c = Join("oh_c", "OhC");
    for (uint32_t x : { l, a, b, c }) Hs(x);
    const int64_t cl = CharOf(l), ca = CharOf(a), cb = CharOf(b), cc = CharOf(c);
    CHECK(FormParty(l, a) && FormParty(l, b) && FormParty(l, c));  // join order L < A < B < C
    const uint32_t pid = PartyOf(l);
    // Online leader leaving with an offline Members[1].
    {
        Disconnect(a);  // roster [L, A(offline), B, C]
        CHECK(Code(Leave(l), l) == kOk && P::Parties().Leader(pid) == cb && P::Parties().PartyOf(ca) == pid);
        const auto ms = P::Parties().Members(pid);
        CHECK(ms.size() == 3 && ms[0] == cb);
    }
    const uint32_t a2 = Join("oh_a", "OhA");
    Hs(a2);
    const auto iv = Invite(b, l);
    CHECK(Code(iv, b) == kOk && Code(Respond(l, ResultOf(iv, b).inviteId, true), l) == kOk);
    // Join order now A < B < C < L (L rejoined last). Delegate B -> C: roster [C, B, A, L].
    CHECK(Code(Delegate(b, c), b) == kOk);
    {
        const auto ms = P::Parties().Members(pid);
        CHECK(ms.size() == 4 && ms[0] == cc && ms[1] == cb);
    }
    // Leader C goes offline first, the rest later; only C's grace expires: nobody online -> earliest joined = A
    // (roster order would give B).
    Disconnect(c);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const int64_t tRest = (int64_t)mmo::platform::NowMs();
    Disconnect(a2);
    Disconnect(b);
    Disconnect(l);
    P::GraceTick(tRest + P::GraceMs() - 1);
    CHECK(P::Parties().PartyOf(cc) == 0);
    CHECK(P::Parties().Leader(pid) == ca && P::Parties().Members(pid).size() == 3);
    P::ExpireAllGrace();
    CHECK(P::Parties().PartyOf(ca) == 0 && P::Parties().PartyOf(cb) == 0 && P::Parties().PartyOf(cl) == 0);
    CHECK(P::Parties().PartyCount() == 0);
}

// rc5blockers issue 1: a reconnect at/after the grace deadline but BEFORE the sweep (PumpIngress runs before
// SimulationTick's PartyGraceTick; Join only pumps ingress) must apply the expiry first: the leader leaves, the first
// online member leads, everybody is notified, and the returning character is partyless. D-1 is the in-grace control.
// Returns the number of policy violations (the mutant run must report > 0).
static int LateReconnectCase(int64_t delta, int idx, bool mutant)
{
    int bad = 0;
    auto E = [&](bool ok, int line) { if (!ok) { ++bad; if (!mutant) { ++g_fail; std::printf("FAIL late-reconnect delta %lld: line %d\n", (long long)delta, line); } } else if (!mutant) ++g_pass; };
    char ua[16], ub[16], uc[16], na[16], nb[16], nc[16];
    std::snprintf(ua, sizeof ua, "lr%d_a", idx); std::snprintf(na, sizeof na, "Lr%dA", idx);
    std::snprintf(ub, sizeof ub, "lr%d_b", idx); std::snprintf(nb, sizeof nb, "Lr%dB", idx);
    std::snprintf(uc, sizeof uc, "lr%d_c", idx); std::snprintf(nc, sizeof nc, "Lr%dC", idx);
    const uint32_t a = Join(ua, na), b = Join(ub, nb), c = Join(uc, nc);
    for (uint32_t x : { a, b, c }) Hs(x);
    const int64_t ca = CharOf(a), cb = CharOf(b);
    CHECK(FormParty(a, b) && FormParty(a, c));
    const uint32_t pid = PartyOf(a);
    Disconnect(a);  // leader offline: keeps leadership for the grace
    const int64_t D = P::Deadline(ca);
    CHECK(D > 0 && P::Parties().Leader(pid) == ca);
    P::EnterMutant(mutant);
    P::Now(D + delta);
    const size_t mk = g_net.Mark();
    const uint32_t a2 = Join(ua, na);  // world entry; no SimulationTick / sweep in between
    const auto ev = g_net.Since(mk);
    P::EnterMutant(false);
    if (delta < 0) {
        E(P::Parties().PartyOf(ca) == pid && P::Parties().Leader(pid) == ca && !P::Offline(ca), __LINE__);
        const auto sn = SnapOf(Hs(a2), a2);
        E(sn.partyId == pid && sn.leaderAlias == a2 && sn.memberCount == 3, __LINE__);
    } else {
        E(P::Parties().PartyOf(ca) == 0 && !P::Offline(ca), __LINE__);
        E(P::Parties().Leader(pid) == cb && P::Parties().Members(pid).size() == 2, __LINE__);
        for (uint32_t x : { b, c }) {
            const auto r = Of(ev, x, PacketType::S2C_PartySnapshot);
            bool left = false;
            for (const auto& e : r) {
                const auto s = As<S2C_PartySnapshot>(e);
                if (s.reason == (uint8_t)PartySnapshotReason::Left && s.memberCount == 2 && s.leaderAlias == b) left = true;
            }
            E(left, __LINE__);
        }
        const auto h = Hs(a2);
        bool inParty = false;
        for (const auto& e : Of(h, a2, PacketType::S2C_PartySnapshot)) if (As<S2C_PartySnapshot>(e).partyId != 0) inParty = true;
        E(!inParty && PartyOf(a2) == 0, __LINE__);  // solo
        E(Code(Create(a2), a2) == kOk, __LINE__);  // and free to start a new party
    }
    P::Now(0);
    for (uint32_t x : { a2, b, c }) P::net().InjectDisconnect(x);
    P::Settle();
    P::ExpireAllGrace();
    CHECK(P::Parties().PartyCount() == 0);
    return bad;
}

static void RunLateReconnect()
{
    int idx = 0;
    for (int64_t delta : { int64_t(-1), int64_t(0), int64_t(1) }) CHECK(LateReconnectCase(delta, idx++, false) == 0);
    int mutantBad = 0;
    for (int64_t delta : { int64_t(0), int64_t(1) }) mutantBad += LateReconnectCase(delta, idx++, true);
    std::printf("mutant enter-ignores-deadline (9b54bce): %d violations (must be > 0)\n", mutantBad);
    CHECK(mutantBad > 0);
    // Expired heir is skipped on a late entry: leader A and B offline, A's deadline reached, B's too (not swept):
    // C (online) leads; B leaves in the same pass.
    {
        const uint32_t a = Join("lx_a", "LxA"), b = Join("lx_b", "LxB"), c = Join("lx_c", "LxC");
        for (uint32_t x : { a, b, c }) Hs(x);
        const int64_t ca = CharOf(a), cb = CharOf(b), cc = CharOf(c);
        CHECK(FormParty(a, b) && FormParty(a, c));
        const uint32_t pid = PartyOf(a);
        Disconnect(b);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        Disconnect(a);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        Disconnect(c);
        const int64_t Da = P::Deadline(ca), Db = P::Deadline(cb), Dc = P::Deadline(cc);
        CHECK(Db < Da && Da < Dc);
        P::Now(Da);  // A and B expired, C (offline, in grace) is the only heir
        const uint32_t a2 = Join("lx_a", "LxA");
        CHECK(P::Parties().PartyOf(ca) == 0 && P::Parties().PartyOf(cb) == 0);
        CHECK(P::Parties().Leader(pid) == cc && P::Parties().Members(pid).size() == 1 && P::Offline(cc));
        P::Now(0);
        P::net().InjectDisconnect(a2);
        P::Settle();
        P::ExpireAllGrace();
        CHECK(P::Parties().PartyCount() == 0);
    }
}

// rc5blockers issue 2 (GameServer side): a lease lost at T (crash / expiry) starts the grace at T, not at the later
// disconnect. Mutant: grace from the disconnect.
static int LeaseOriginCase(int idx, bool mutant)
{
    char ua[16], ub[16], na[16], nb[16];
    std::snprintf(ua, sizeof ua, "lo%d_a", idx); std::snprintf(na, sizeof na, "Lo%dA", idx);
    std::snprintf(ub, sizeof ub, "lo%d_b", idx); std::snprintf(nb, sizeof nb, "Lo%dB", idx);
    const uint32_t a = Join(ua, na), b = Join(ub, nb);
    Hs(a);
    Hs(b);
    const int64_t cb = CharOf(b);
    CHECK(FormParty(a, b));
    const int64_t T = (int64_t)mmo::platform::NowMs() + 1000;
    P::LeaseOriginMutant(mutant);
    P::Now(T);
    P::LeaseLost(cb);
    P::Now(T + 7000);       // the session is dropped later (DisconnectLostLeases in the next ingress pump)
    P::Settle();
    const bool stillMember = P::Parties().PartyOf(cb) != 0 && P::Offline(cb);
    const int64_t d = P::Deadline(cb);
    P::LeaseOriginMutant(false);
    P::Now(0);
    int bad = 0;
    if (!stillMember) ++bad;
    if (d != T + P::GraceMs()) ++bad;
    if (!mutant) { CHECK(stillMember); CHECK(d == T + P::GraceMs()); }
    P::net().InjectDisconnect(a);
    P::net().InjectDisconnect(b);
    P::Settle();
    P::ExpireAllGrace();
    CHECK(P::Parties().PartyCount() == 0);
    return bad;
}

static void RunLeaseLostOrigin()
{
    CHECK(LeaseOriginCase(0, false) == 0);
    const int m = LeaseOriginCase(1, true);
    std::printf("mutant lease-origin-at-disconnect: %d violations (must be > 0)\n", m);
    CHECK(m > 0);
}

int main(int argc, char** argv)
{
    if (argc < 2) { std::printf("usage: gameserver_party_wire_tests <scratch dir>\n"); return 2; }
    const std::string db = std::string(argv[1]) + "/gameserver_party_wire.db";
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    if (!P::Start(db)) { std::printf("FAIL: Initialize failed\n"); return 1; }
    RunHandshake();
    RunInviteLifecycle();
    RunCap();
    RunReplay();
    RunExpiredReplace();
    RunOfflineGrace();
    RunOfflineGraceHeirOrder();
    RunLateReconnect();
    RunLeaseLostOrigin();
    P::Shutdown();
    std::printf("gameserver_party_wire_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
