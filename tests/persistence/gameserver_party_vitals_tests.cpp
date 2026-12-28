// Party vitals tracking in GameServer (owner: Claude). Usage: gameserver_party_vitals_tests <scratch dir>
// PartyVitalsCore wired into GameServer for TRACKING ONLY (S2C 1046 not frozen): parties are formed over the real
// Party v1 wire handlers; the per-recipient pending vitals map is inspected through MMO_GAMESERVER_TEST_SEAM and no
// 1046 may ever be emitted. Fake in-process transport copied from gameserver_party_wire_tests (standalone exe).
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

namespace pv = mmo::core::partyvitals;

struct GameServerTestPeer {
    using Pending_t = GameServer::PendingPartyVitals;
    static GameServer& gs() { return GameServer::GetInstance(); }
    static NetworkManager& net() { return NetworkManager::GetInstance(); }
    static bool Start(const std::string& db)
    {
        GameServer::Options o;
        o.allowUnpinnedCapsForTest = true;  // suites exercise non-release capability versions
        o.dbPath = db;
        o.kdfIterations = 1000;
        o.monsters = 0;
        o.seed = 7;
        o.nodeId = 1;
        o.bootId = 0x5679;
        o.minDeadMs = 0;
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
    static const pv::PartyVitalsCore& Vitals() { return gs().PartyVitalsForTest(); }
    static const auto& Pending() { return gs().partyVitalsReleased; }
    static bool Committed(uint32_t sid) { return gs().portalCommitted.count(sid) != 0; }
    static const auto& Recipients() { return gs().partyVitalsRecipients; }
    static const GameServer::PartyPeer* Peer(uint32_t sid) { auto it = gs().partyPeers.find(sid); return it == gs().partyPeers.end() ? nullptr : &it->second; }
    static const auto& Stats() { return gs().partyVitalsStats; }
    static void VitalsTick(int64_t now) { gs().PartyVitalsTick(now); }
    static void Refill(uint32_t sid)
    {
        auto it = gs().partyPeers.find(sid);
        if (it != gs().partyPeers.end()) { it->second.milliTokens = GameServer::kPartyBurst * 1000; it->second.refillMs = mmo::platform::NowMs(); }
    }
    static PlayerEntity& Pl(uint32_t sid) { return *PlayerManager::GetInstance().GetPlayer(sid); }
    static void Hp(uint32_t sid, int64_t d) { gs().ChangeVitals(sid, Pl(sid), d, 0, mmo::core::vitals::HpSource::Skill); }
    static bool Respawn(uint32_t sid)
    { return gs().RespawnPlayer(sid, Pl(sid), mmo::core::vitals::NextAutoSeq(Pl(sid).vitals), mmo::platform::NowMs() + 60000); }
    static void RaiseMax(uint32_t sid, int32_t by) { Pl(sid).currentStats.maxHp += by; gs().LevelUpVitals(sid, Pl(sid)); }
    static void SetMaxRaw(uint32_t sid, int32_t maxHp) { Pl(sid).vitals.maxHp = maxHp; }
    // The portal exit hook (ApplyIssueReply): commit the session, then PartyOffline before the handoff.
    static void PortalExit(uint32_t sid)
    {
        gs().portalCommitted.insert(sid);
        gs().PartyOffline(Pl(sid).characterDbId);
    }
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

template <typename T> static T As(const NetEvent& e) { T v{}; std::memcpy(&v, e.payload.data(), std::min(sizeof(T), e.payload.size())); return v; }
static std::map<uint32_t, uint32_t> g_rid;
template <typename T> static std::vector<NetEvent> Send(uint32_t sid, PacketType type, const T& body)
{
    P::Refill(sid);
    const size_t m = g_net.Mark();
    P::net().Inject(sid, type, body);
    P::Pump();
    return g_net.Since(m);
}
static uint32_t Rid(uint32_t sid) { return ++g_rid[sid]; }
static S2C_PartyResult ResultOf(const std::vector<NetEvent>& ev, uint32_t sid)
{
    for (const auto& e : ev)
        if (e.kind == NetEvent::Kind::Packet && e.session == sid && e.type == PacketType::S2C_PartyResult) return As<S2C_PartyResult>(e);
    return S2C_PartyResult{};
}
static constexpr uint8_t kOk = (uint8_t)PartyResultCode::Ok;
static std::vector<NetEvent> Hs(uint32_t sid, uint16_t v = 2) { return Send(sid, PacketType::C2S_PartyCapabilities, C2S_PartyCapabilities{ v }); }
static void Sync(uint32_t sid) { Send(sid, PacketType::C2S_PartySync, C2S_PartySync{ Rid(sid) }); }
static bool Create(uint32_t sid) { return ResultOf(Send(sid, PacketType::C2S_PartyCreate, C2S_PartyCreate{ Rid(sid), 0 }), sid).result == kOk; }
static bool Leave(uint32_t sid) { return ResultOf(Send(sid, PacketType::C2S_PartyLeave, C2S_PartyLeave{ Rid(sid), PartyOf(sid) }), sid).result == kOk; }
static bool Kick(uint32_t sid, uint32_t t) { return ResultOf(Send(sid, PacketType::C2S_PartyKick, C2S_PartyKick{ Rid(sid), PartyOf(sid), t }), sid).result == kOk; }
static bool Delegate(uint32_t sid, uint32_t t) { return ResultOf(Send(sid, PacketType::C2S_PartyDelegate, C2S_PartyDelegate{ Rid(sid), PartyOf(sid), t }), sid).result == kOk; }
static bool FormParty(uint32_t leader, uint32_t who)
{
    const auto r = ResultOf(Send(leader, PacketType::C2S_PartyInvite, C2S_PartyInvite{ Rid(leader), PartyOf(leader), who }), leader);
    if (r.result != kOk) return false;
    const auto r2 = ResultOf(Send(who, PacketType::C2S_PartyRespond, C2S_PartyRespond{ Rid(who), r.inviteId, 1 }), who);
    return r2.result == kOk && PartyOf(who) == PartyOf(leader);
}
static void Disconnect(uint32_t sid) { P::net().InjectDisconnect(sid); P::Settle(); }

static std::set<uint32_t> g_v1;  // sessions that negotiated Party v1: must never receive 1046
static std::map<uint32_t, int> g_sent1046;  // session -> 1046 packets seen
// Every 1046 since `mark`: exact 153-byte body, PartyRules::Valid, shield unavailable, never to a v1 session.
static std::vector<NetEvent> Vitals1046(size_t mark)
{
    std::vector<NetEvent> out;
    for (const auto& e : g_net.Since(mark))
    {
        if (e.kind != NetEvent::Kind::Packet || e.type != PacketType::S2C_PartyMemberVitals) continue;
        CHECK(e.payload.size() == 153);
        const auto v = As<S2C_PartyMemberVitals>(e);
        CHECK(PartyRules::Valid(v));
        for (int i = 0; i < v.count && i < 7; i++) CHECK(v.members[i].fields == 0 && v.members[i].shield == 0 && v.members[i].shieldMax == 0);
        CHECK(!g_v1.count(e.session));
        g_sent1046[e.session]++;
        out.push_back(e);
    }
    return out;
}
// Test clock: far ahead of the real clock (OnJoined uses NowMs), advanced explicitly.
static int64_t g_t = 0;
static size_t g_mark = 0;
// One vitals tick at g_t += dt, plus the invariants that hold for every tick.
static const std::map<int64_t, P::Pending_t>& Tick(int64_t dt)
{
    g_t += dt;
    const size_t mark = g_net.Mark();
    P::VitalsTick(g_t);
    const auto sent = Vitals1046(mark);
    CHECK(sent.size() == P::Pending().size());  // every release is exactly one sent 1046
    for (const auto& kv : P::Pending())
    {
        CHECK(kv.second.slots.size() <= PartyRules::MaxMembers);
        CHECK(kv.second.slots.size() >= 1 || (kv.second.full && kv.second.party == 0));
        CHECK(kv.second.pkt.count == kv.second.slots.size() && kv.second.pkt.partyId == kv.second.party);
        CHECK(kv.second.pkt.flags == (kv.second.full ? PartyRules::VitalsFull : 0));
        CHECK(P::Parties().PartyOf(kv.first) == kv.second.party);  // R3: recipient is a current member
        std::set<int64_t> subj;
        for (const auto& s : kv.second.slots)
        {
            CHECK(!s.second.shieldAvailable && s.second.shield == 0 && s.second.shieldMax == 0);
            CHECK(s.second.hpMax > 0 && s.second.hp <= s.second.hpMax);
            CHECK(P::Parties().IsMember(kv.second.party, s.first));
            subj.insert(s.first);
        }
        CHECK(subj.size() == kv.second.slots.size());  // one slot per subject
    }
    // Bounded per-recipient state: tracked members only, <= MaxMembers dirty subjects, all co-members.
    for (const auto& kv : P::Recipients())
    {
        CHECK(kv.second.party == 0 || P::Vitals().Find(kv.first) != nullptr);
        CHECK(kv.second.dirty.size() <= PartyRules::MaxMembers);
        for (const auto& d : kv.second.dirty) CHECK(P::Parties().IsMember(kv.second.party, d.first));
    }
    return P::Pending();
}
static const pv::Vitals* SlotOf(const P::Pending_t& e, int64_t subject)
{
    for (const auto& s : e.slots) if (s.first == subject) return &s.second;
    return nullptr;
}
static bool Mentions(int64_t c)
{
    for (const auto& kv : P::Pending())
    {
        if (kv.first == c && !(kv.second.full && kv.second.party == 0)) return true;
        if (SlotOf(kv.second, c)) return true;
    }
    return false;
}
static void NoVitalsPacket()
{
    // Every 1046 of the run was emitted by a vitals tick (none from handlers directly) and checked there.
    int n = 0;
    for (const auto& e : g_net.Since(g_mark)) if (e.kind == NetEvent::Kind::Packet && e.type == PacketType::S2C_PartyMemberVitals) n++;
    int seen = 0;
    for (const auto& kv : g_sent1046) seen += kv.second;
    CHECK(n == seen && n > 0);
}

static bool IsFull(int64_t r) { return P::Pending().count(r) && P::Pending().at(r).full && P::Pending().at(r).party != 0; }
static bool IsEmptyFull(int64_t r)
{
    if (!P::Pending().count(r)) return false;
    const auto& x = P::Pending().at(r);
    static const S2C_PartyMemberVitals zero{ 0, PartyRules::VitalsFull, 0, {} };
    return x.full && x.party == 0 && x.slots.empty() && std::memcmp(&x.pkt, &zero, sizeof(zero)) == 0;
}
static bool IsDelta(int64_t r) { return P::Pending().count(r) && !P::Pending().at(r).full; }
static void Quiet() { for (int i = 0; i < 4; i++) Tick(2500); CHECK(Tick(2500).empty()); }
static void HealAll(const uint32_t* s)
{
    for (int i = 0; i < 11; i++)
        if (Player(s[i]) && !P::Committed(s[i]) && P::Pl(s[i]).characterCreated)
        {
            if (P::Pl(s[i]).vitals.dead) CHECK(P::Respawn(s[i]));
            P::Hp(s[i], 1000000);
        }
    Quiet();
}

static void Run()
{
    g_mark = g_net.Mark();
    g_t = (int64_t)mmo::platform::NowMs() + 10000000;
    const char* names[11] = { "PvA", "PvB", "PvC", "PvD", "PvE", "PvF", "PvG", "PvH", "PvI", "PvJ", "PvK" };
    const char* users[11] = { "pva", "pvb", "pvc", "pvd", "pve", "pvf", "pvg", "pvh", "pvi", "pvj", "pvk" };
    uint32_t s[11];
    int64_t id[11];
    for (int i = 0; i < 11; i++) { s[i] = Join(users[i], names[i]); id[i] = CharOf(s[i]); CHECK(id[i] > 0); }
    // Negotiation: 4 refused (nothing else); v2 -> Ready 2 + Snapshot + empty Full (no party); 2 then 1 refused.
    {
        const auto ev = Hs(s[0], 4);
        CHECK(ev.size() == 1 && ev[0].type == PacketType::S2C_Error);
        CHECK(!P::Peer(s[0]));
    }
    for (int i = 0; i < 11; i++)
    {
        const uint16_t v = i == 8 ? 1 : 2;
        const auto ev = Hs(s[i], v);
        bool ready = false;
        for (const auto& e : ev)
            if (e.type == PacketType::S2C_PartyReady) { ready = true; CHECK(As<S2C_PartyReady>(e).version == v); }
        CHECK(ready);
        CHECK(P::Peer(s[i]) && P::Peer(s[i])->version == v);
    }
    g_v1.insert(s[8]);
    {
        const auto& p = Tick(100);  // handshake without a party: one empty Full to every v2 session, none to v1
        CHECK(p.size() == 10);
        for (int i = 0; i < 11; i++) CHECK(i == 8 ? !p.count(id[i]) : IsEmptyFull(id[i]));
        CHECK(P::Recipients().empty());
    }
    {
        const auto ev = Hs(s[0], 1);  // downgrade: 400, state kept on v2
        CHECK(ev.size() == 1 && ev[0].type == PacketType::S2C_Error);
        CHECK(P::Peer(s[0]) && P::Peer(s[0])->version == 2);
        CHECK(Tick(100).empty());
        const auto ev3 = Hs(s[0], 4);
        CHECK(ev3.size() == 1 && ev3[0].type == PacketType::S2C_Error && P::Peer(s[0])->version == 2);
    }
    const uint32_t a = s[0], b = s[1], c = s[2], d = s[3], e = s[4];
    const int64_t A = id[0], B = id[1], C = id[2], D = id[3], E = id[4];
    CHECK(P::Vitals().TrackedCount() == 0);
    CHECK(Tick(1000).empty());  // no party: nothing tracked, nothing released

    // Solo Create: exactly one Full (self only), no delta before or with it.
    CHECK(Create(a));
    CHECK(P::Vitals().TrackedCount() == 1);
    { const auto& p = Tick(1000); CHECK(p.size() == 1 && IsFull(A) && p.at(A).slots.size() == 1 && p.at(A).slots[0].first == A); }
    CHECK(Tick(1000).empty());  // the self first-push was absorbed by the Full

    // Join: every member got a Snapshot -> one Full each (all members, self included, PartyCore order).
    CHECK(FormParty(a, b));
    CHECK(P::Vitals().TrackedCount() == 2);
    CHECK(!P::Vitals().Find(B)->cur.shieldAvailable);
    {
        const auto& p = Tick(1000);
        CHECK(p.size() == 2 && IsFull(A) && IsFull(B));
        for (int64_t r : { A, B })
            if (IsFull(r)) { CHECK(p.at(r).slots.size() == 2 && p.at(r).slots[0].first == A && p.at(r).slots[1].first == B); }
    }
    CHECK(FormParty(a, c));
    CHECK(FormParty(a, d));
    CHECK(P::Vitals().TrackedCount() == 4);
    {
        // Two joins (several Snapshots per recipient) in one tick: exactly one Full per recipient, after the last.
        const auto& p = Tick(1000);
        CHECK(p.size() == 4);
        for (int64_t r : { A, B, C, D })
        {
            CHECK(IsFull(r) && p.at(r).slots.size() == 4);
            if (IsFull(r) && p.at(r).slots.size() == 4)
            {
                CHECK(p.at(r).slots[0].first == A && p.at(r).slots[3].first == D);
                const auto* self = SlotOf(p.at(r), r);
                CHECK(self && self->hp == (uint32_t)P::Pl(s[r == A ? 0 : r == B ? 1 : r == C ? 2 : 3]).vitals.hp);
            }
        }
    }
    // No change: nothing, even past maxInterval.
    CHECK(Tick(300).empty());
    CHECK(Tick(5000).empty());

    // Damage to a far-away member (outside every AOI): one delta to every member, then none before min.
    P::Pl(c).x = (float)MAP_WIDTH - 2.f;
    P::Pl(c).y = (float)MAP_HEIGHT - 2.f;
    P::Pl(a).x = P::Pl(a).y = 2.f;
    const int32_t maxC = P::Pl(c).vitals.maxHp;
    P::Hp(c, -(maxC / 4));
    {
        const auto& p = Tick(33);
        CHECK(p.size() == 4);
        for (int64_t r : { A, B, C, D })
        {
            CHECK(IsDelta(r) && p.at(r).slots.size() == 1);
            const auto* v = p.count(r) ? SlotOf(p.at(r), C) : nullptr;
            CHECK(v && v->hp == (uint32_t)(maxC - maxC / 4) && v->hpMax == (uint32_t)maxC);
        }
    }
    P::Hp(c, -(maxC / 4));
    CHECK(Tick(100).empty());
    CHECK(Tick(100).empty());
    { const auto& p = Tick(50); CHECK(p.size() == 4); for (int64_t r : { A, B, C, D }) { const auto* v = p.count(r) ? SlotOf(p.at(r), C) : nullptr; CHECK(v && v->hp == (uint32_t)P::Pl(c).vitals.hp); } }
    P::Hp(c, maxC);
    { const auto& p = Tick(300); CHECK(p.size() == 4 && p.count(A) && SlotOf(p.at(A), C) && SlotOf(p.at(A), C)->hp == (uint32_t)maxC); }

    // Death and respawn.
    P::Hp(c, -10000000);
    CHECK(P::Pl(c).vitals.dead);
    { const auto& p = Tick(300); CHECK(p.size() == 4); for (int64_t r : { A, B, C, D }) { const auto* v = p.count(r) ? SlotOf(p.at(r), C) : nullptr; CHECK(v && v->hp == 0); } }
    CHECK(P::Respawn(c));
    { const auto& p = Tick(300); CHECK(p.size() == 4); for (int64_t r : { A, B, C, D }) { const auto* v = p.count(r) ? SlotOf(p.at(r), C) : nullptr; CHECK(v && v->hp > 0 && v->hp == (uint32_t)P::Pl(c).vitals.hp); } }

    // MaxHP change (level-up path: stats max + LevelUpVitals).
    P::RaiseMax(b, 40);
    { const auto& p = Tick(300); CHECK(p.size() == 4); for (int64_t r : { A, B, C, D }) { const auto* v = p.count(r) ? SlotOf(p.at(r), B) : nullptr; CHECK(v && v->hpMax == (uint32_t)P::Pl(b).vitals.maxHp && v->hp == v->hpMax); } }

    // Several subjects in one tick: one release per recipient carrying all of them.
    P::Hp(b, -(P::Pl(b).vitals.maxHp / 2)); P::Hp(c, -(maxC / 2)); P::Hp(d, -(P::Pl(d).vitals.maxHp / 2));
    { const auto& p = Tick(300); CHECK(p.size() == 4); for (const auto& kv : p) CHECK(kv.second.slots.size() == 3); }
    HealAll(s);

    // Sync: one Full to the requester, no delta before it.
    Sync(b);
    { const auto& p = Tick(300); CHECK(p.size() == 1 && IsFull(B) && p.at(B).slots.size() == 4); }
    // Two Snapshots to one recipient in one tick (Sync + repeated handshake): exactly one Full.
    Sync(c); Hs(c);
    { const auto& p = Tick(300); CHECK(p.size() == 1 && IsFull(C) && p.at(C).slots.size() == 4); }
    CHECK(Tick(300).empty());

    // A Full right after a delta: the next tick has no delta for that recipient.
    P::Hp(d, -(P::Pl(d).vitals.maxHp / 4));
    { const auto& p = Tick(300); CHECK(IsDelta(B)); }
    Sync(b);
    P::Hp(d, -(P::Pl(d).vitals.maxHp / 4));
    { const auto& p = Tick(300); CHECK(IsFull(B) && IsDelta(A)); }  // B's Full carries the new value
    P::Hp(d, -(P::Pl(d).vitals.maxHp / 4));
    { const auto& p = Tick(33); CHECK(!p.count(B)); }  // 33 ms after B's Full: budget not elapsed
    Quiet();

    // Release reads CURRENT values: a change inside the recipient throttle window is carried by the release.
    {
        P::Hp(d, -(P::Pl(d).vitals.maxHp / 4));
        { const auto& p = Tick(300); CHECK(IsDelta(A)); }       // A's budget restarts now
        P::Hp(c, -(maxC / 4));
        Tick(100);                                               // C dirty at A (sampled), A throttled
        CHECK(P::Recipients().count(A) && P::Recipients().at(A).dirty.count(C));
        P::Hp(c, -(maxC / 10));                                  // C's own subject timer has not elapsed
        Tick(100);
        const auto& p = Tick(50);                                // A's budget elapsed: release
        const auto* v = IsDelta(A) ? SlotOf(p.at(A), C) : nullptr;
        CHECK(v && v->hp == (uint32_t)P::Pl(c).vitals.hp);
        HealAll(s);
    }
    // hpMax becomes invalid inside the throttle window: not encoded, kept dirty, counted; sent once valid again.
    {
        P::Hp(d, -(P::Pl(d).vitals.maxHp / 4));
        { const auto& p = Tick(300); CHECK(IsDelta(A)); }
        P::Hp(c, -(maxC / 4));
        Tick(100);
        CHECK(P::Recipients().count(A) && P::Recipients().at(A).dirty.count(C));
        const uint64_t inv = P::Stats().deltaSkippedInvalid;
        P::SetMaxRaw(c, 0);
        { const auto& p = Tick(150); CHECK(!(IsDelta(A) && SlotOf(p.at(A), C))); }
        CHECK(P::Stats().deltaSkippedInvalid > inv);
        CHECK(P::Recipients().count(A) && P::Recipients().at(A).dirty.count(C));
        P::SetMaxRaw(c, maxC);
        bool got = false;
        for (int i = 0; i < 4 && !got; i++) { const auto& p = Tick(300); got = IsDelta(A) && SlotOf(p.at(A), C) && SlotOf(p.at(A), C)->hpMax == (uint32_t)maxC; }
        CHECK(got);
        HealAll(s);
    }

    // Delegate: membership unchanged, tracking kept; every member gets one Full, no delta before it.
    P::Hp(c, -(maxC / 4));
    CHECK(Delegate(a, b));
    CHECK(P::Parties().Leader(PartyOf(a)) == B);
    CHECK(P::Vitals().TrackedCount() == 4);
    {
        const auto& p = Tick(300);
        CHECK(p.size() == 4);
        for (int64_t r : { A, B, C, D }) { CHECK(IsFull(r) && p.at(r).slots[0].first == B); }
    }
    Quiet();

    // Membership change drops a departed subject's dirty value: D's change is dirty (A's budget not elapsed), then D
    // leaves before release.
    P::Hp(c, maxC);
    Tick(300);  // A got a delta now
    P::Hp(d, -(P::Pl(d).vitals.maxHp / 4));
    Tick(33);   // D's value is dirty at A (A's recipient budget: 33 < 250)
    CHECK(P::Recipients().count(A) && P::Recipients().at(A).dirty.count(D));
    CHECK(Leave(d));
    CHECK(P::Vitals().TrackedCount() == 3 && !P::Vitals().Find(D) && P::Recipients().count(D) && P::Recipients().at(D).party == 0 && P::Recipients().at(D).fullDue);
    CHECK(P::Recipients().count(A) && !P::Recipients().at(A).dirty.count(D));
    { const auto& p = Tick(300); CHECK(p.size() == 4 && IsFull(A) && IsFull(B) && IsFull(C) && IsEmptyFull(D) && !Mentions(D)); }
    CHECK(!P::Recipients().count(D));
    CHECK(Tick(300).count(D) == 0);  // the empty Full is sent once

    // Kick: remaining members get exactly one Full; the kicked member's state is cleared (empty Snapshot).
    CHECK(Kick(b, c));
    CHECK(P::Vitals().TrackedCount() == 2 && !P::Vitals().Find(C) && P::Recipients().count(C) && P::Recipients().at(C).party == 0 && P::Recipients().at(C).fullDue);
    { const auto& p = Tick(300); CHECK(p.size() == 3 && IsFull(A) && IsFull(B) && IsEmptyFull(C) && p.at(A).slots.size() == 2 && !Mentions(C)); }
    P::Hp(c, -(maxC / 2)); P::Hp(d, -5000); P::Hp(a, -(P::Pl(a).vitals.maxHp / 2));
    for (int i = 0; i < 3; i++) { Tick(300); CHECK(!Mentions(C) && !Mentions(D)); }

    // Rejoin, then disconnect (c) and portal transfer (d): untracked, never in later ticks.
    CHECK(FormParty(b, c));
    CHECK(FormParty(b, d));
    CHECK(P::Vitals().TrackedCount() == 4);
    { const auto& p = Tick(300); CHECK(IsFull(C) && p.at(C).slots.size() == 4); }
    Disconnect(c);
    CHECK(P::Vitals().TrackedCount() == 3 && !P::Vitals().Find(C) && !P::Recipients().count(C));
    // R-39 Phase 0: C is still a member (offline grace) but untracked; a Full to B omits it, then it expires.
    CHECK(P::Parties().IsMember(PartyOf(b), C) && P::gs().PartyMemberOfflineForTest(C));
    { const auto& p = Tick(300); CHECK(IsFull(B) && !Mentions(C)); }
    P::gs().PartyGraceTickForTest(INT64_MAX / 2);
    CHECK(!P::Parties().IsMember(PartyOf(b), C));
    P::PortalExit(d);
    CHECK(P::Vitals().TrackedCount() == 2 && !P::Vitals().Find(D) && !P::Recipients().count(D));
    P::Hp(d, 1000); P::Hp(b, -(P::Pl(b).vitals.maxHp / 3));
    for (int i = 0; i < 3; i++) { Tick(300); CHECK(!Mentions(C) && !Mentions(D)); }
    Quiet();

    // R2: invalid MaxHP of a member for N ticks while e joins: no (partial) Full, fullDue kept, counted every tick;
    // retries never touch the core (e's subject pushes stay >= min apart, TrackedCount unchanged).
    const int32_t maxA = P::Pl(a).vitals.maxHp;
    P::SetMaxRaw(a, 0);
    CHECK(FormParty(b, e));
    CHECK(P::Vitals().TrackedCount() == 3);
    const uint64_t skipped = P::Stats().fullSkippedInvalid;
    int64_t lastPush = INT64_MIN;
    int pushes = 0;
    const int N = 20;
    for (int i = 0; i < N; i++)
    {
        P::Hp(e, (i % 2) ? 30 : -30);
        const auto& p = Tick(33);
        CHECK(!IsFull(E) && !IsFull(B) && !p.count(E));  // no Full, and no delta before the Full
        CHECK(P::Recipients().count(E) && P::Recipients().at(E).fullDue);
        CHECK(P::Vitals().TrackedCount() == 3 && P::Vitals().PendingSyncCount() == 0);
        const auto* m = P::Vitals().Find(E);
        CHECK(m && m->everSent);
        if (m && m->lastPushMs != lastPush)
        {
            if (lastPush != INT64_MIN) CHECK(m->lastPushMs - lastPush >= 250);
            lastPush = m->lastPushMs;
            pushes++;
        }
    }
    CHECK(pushes <= 1 + (N * 33) / 250);
    CHECK(P::Stats().fullSkippedInvalid >= skipped + (uint64_t)N * 2);  // b and e each tick (a's own Full too)
    P::SetMaxRaw(a, maxA);
    P::Hp(a, 0);
    { const auto& p = Tick(300); CHECK(IsFull(E) && IsFull(B) && IsFull(A) && p.at(E).slots.size() == 3); }
    CHECK(Leave(e));
    Quiet();

    // v1 member (s[8]) next to v2 members: a valid subject, never a 1046 recipient.
    const uint32_t v1 = s[8];
    CHECK(FormParty(b, v1));
    {
        const auto& p = Tick(300);
        CHECK(!p.count(id[8]) && IsFull(A) && SlotOf(p.at(A), id[8]) != nullptr);
    }
    P::Hp(v1, -(P::Pl(v1).vitals.maxHp / 3));
    { const auto& p = Tick(300); CHECK(!p.count(id[8]) && IsDelta(A) && SlotOf(p.at(A), id[8])); }
    HealAll(s);

    // Recipient budget: 7 members, damage staggered every 40 ms: <= 1 release per 250 ms to a recipient, and the
    // last value of every subject arrives.
    const int team[7] = { 0, 1, 8, 5, 6, 7, 9 };
    for (int t : team) if (!P::Parties().IsMember(PartyOf(b), id[t])) CHECK(FormParty(b, s[t]));
    CHECK(P::Parties().Members(PartyOf(b)).size() == 7);
    HealAll(s);
    std::map<int64_t, uint32_t> viewA;  // what A has been released for each subject
    std::vector<int64_t> relTimes;
    for (int k = 0; k < 70; k++)
    {
        const uint32_t who = s[team[k % 7]];
        P::Hp(who, (k / 7) % 2 ? 20 : -20);
        const auto& p = Tick(40);
        CHECK(p.size() <= 6);  // v2 members only
        if (p.count(A))
        {
            CHECK(!p.at(A).full);
            relTimes.push_back(g_t);
            for (const auto& sl : p.at(A).slots) viewA[sl.first] = sl.second.hp;
        }
    }
    for (size_t i = 1; i < relTimes.size(); i++) CHECK(relTimes[i] - relTimes[i - 1] >= 250);
    CHECK(relTimes.size() >= 8 && relTimes.size() <= 1 + (70 * 40) / 250);
    for (int i = 0; i < 4; i++)
    {
        const auto& p = Tick(1000);
        if (p.count(A)) for (const auto& sl : p.at(A).slots) viewA[sl.first] = sl.second.hp;
    }
    for (int t : team) CHECK(viewA.count(id[t]) && viewA[id[t]] == (uint32_t)P::Pl(s[t]).vitals.hp);

    // Everyone leaves: nothing tracked, nothing held.
    for (const int64_t m : P::Parties().Members(PartyOf(a)))
        for (int i = 0; i < 11; i++) if (id[i] == m) CHECK(Leave(s[i]));
    CHECK(P::Parties().PartyCount() == 0);
    CHECK(P::Vitals().TrackedCount() == 0 && P::Vitals().PendingSyncCount() == 0);
    { const auto& p = Tick(300); CHECK(p.size() == 6); for (const auto& kv : p) CHECK(IsEmptyFull(kv.first)); }
    CHECK(P::Recipients().empty());
    CHECK(Tick(300).empty());
    for (const auto& kv : g_sent1046) CHECK(!g_v1.count(kv.first) && kv.second > 0);
    NoVitalsPacket();
}

int main(int argc, char** argv)
{
    if (argc < 2) { std::printf("usage: gameserver_party_vitals_tests <scratch dir>\n"); return 2; }
    const std::string db = std::string(argv[1]) + "/gameserver_party_vitals.db";
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    if (!P::Start(db)) { std::printf("FAIL: Initialize failed\n"); return 1; }
    Run();
    P::Shutdown();
    std::printf("gameserver_party_vitals_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
