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
        CHECK(P::Parties().PartyCount() == 0);
        const auto none = Send(a, PacketType::C2S_PartyLeave, C2S_PartyLeave{ Rid(a), pid });
        CHECK(Code(none, a) == (uint8_t)PartyResultCode::PartyMismatch);
    }
    for (uint32_t x : { a, b, c }) P::net().InjectDisconnect(x);
    P::Settle();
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
    // Disconnect of a member: the remaining six get one Left snapshot.
    {
        const size_t mk = g_net.Mark();
        Disconnect(m[2]);
        const auto ev2 = g_net.Since(mk);
        CheckWire(ev2);
        for (int i = 0; i < 7; i++)
        {
            if (i == 2) continue;
            const auto s = SnapOf(ev2, m[i]);
            CHECK(s.memberCount == 6 && s.reason == (uint8_t)PartySnapshotReason::Left && s.subjectAlias == m[2]);
        }
    }
    // Disconnect of the leader with a pending invite out: invite closed Offline to the invitee, next member leads.
    {
        CHECK(Code(Invite(m[0], m[7]), m[0]) == kOk);
        const size_t mk = g_net.Mark();
        Disconnect(m[0]);
        const auto ev2 = g_net.Since(mk);
        CheckWire(ev2);
        const auto cl = Of(ev2, m[7], PacketType::S2C_PartyInviteClosed);
        CHECK(cl.size() == 1 && As<S2C_PartyInviteClosed>(cl[0]).reason == (uint8_t)PartyInviteCloseReason::Offline);
        const auto s = SnapOf(ev2, m[1]);
        CHECK(s.memberCount == 5 && s.leaderAlias == m[1]);
    }
    for (int i = 1; i < 8; i++) if (i != 2) P::net().InjectDisconnect(m[i]);
    P::Settle();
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
    CHECK(P::Parties().PartyCount() == 0 && P::Parties().InviteCount() == 0);
}

// An invite that expired before any tick purged it, replaced by a new Invite to the same target: the old one
// closes Expired exactly once to both sides, the new one is open.
static void RunExpiredReplace()
{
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
    CHECK(P::Parties().PartyCount() == 0 && P::Parties().InviteCount() == 0);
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
    P::Shutdown();
    std::printf("gameserver_party_wire_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
