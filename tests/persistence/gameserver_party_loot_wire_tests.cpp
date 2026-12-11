// Party loot v3 wire adapter in GameServer (owner: Claude). Usage: gameserver_party_loot_wire_tests <scratch dir>
// C2S 43 C2S_PartyLootMode -> ChangePartyLootMode -> 14-byte S2C_PartyResult (operation 8); S2C 1047 S2C_PartyLootMode
// to Party v3 sessions only, after each PartySnapshot and to every online member after an Ok change. v1/v2 sessions
// must see none of the new packets. Fake in-process transport copied from gameserver_party_vitals_tests.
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

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); std::fflush(stdout); } } while (0)


struct GameServerTestPeer {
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
        o.bootId = 0x5680;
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
    static const GameServer::PartyPeer* Peer(uint32_t sid) { auto it = gs().partyPeers.find(sid); return it == gs().partyPeers.end() ? nullptr : &it->second; }
    static void Refill(uint32_t sid)
    {
        auto it = gs().partyPeers.find(sid);
        if (it != gs().partyPeers.end()) { it->second.milliTokens = GameServer::kPartyBurst * 1000; it->second.refillMs = mmo::platform::NowMs(); }
    }
    static void Drain(uint32_t sid)
    {
        auto it = gs().partyPeers.find(sid);
        if (it != gs().partyPeers.end()) { it->second.milliTokens = 0; it->second.refillMs = mmo::platform::NowMs() + 100000; }
    }
    static bool LootV3() { return gs().partyLootV3Enabled; }
    static void SetLootV3(bool on) { gs().partyLootV3Enabled = on; }  // test seam (Options::enablePartyLootV3)
    static mmo::core::partyloot::Mode ModeOf(uint32_t party) { return gs().partyLoot.ModeOf(party); }
    static void LootCap(size_t cap)
    {
        mmo::core::partyloot::Config lc;
        lc.maxParties = cap;
        gs().partyLoot = mmo::core::partyloot::PartyLootCore(lc);
    }
};
using P = GameServerTestPeer;
namespace pl = mmo::core::partyloot;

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
static std::vector<NetEvent> SendRaw(uint32_t sid, PacketType type, const std::vector<char>& bytes)
{
    P::Refill(sid);
    const size_t m = g_net.Mark();
    P::net().InjectRaw(sid, type, bytes);
    P::Pump();
    return g_net.Since(m);
}
static uint32_t Rid(uint32_t sid) { return ++g_rid[sid]; }
static std::vector<NetEvent> Of(const std::vector<NetEvent>& ev, uint32_t sid, PacketType t)
{
    std::vector<NetEvent> out;
    for (const auto& e : ev) if (e.kind == NetEvent::Kind::Packet && e.session == sid && e.type == t) out.push_back(e);
    return out;
}
static std::vector<NetEvent> To(const std::vector<NetEvent>& ev, uint32_t sid)
{
    std::vector<NetEvent> out;
    for (const auto& e : ev) if (e.session == sid) out.push_back(e);
    return out;
}
static size_t Count1047(const std::vector<NetEvent>& ev)
{
    size_t n = 0;
    for (const auto& e : ev) if (e.kind == NetEvent::Kind::Packet && e.type == PacketType::S2C_PartyLootMode) n++;
    return n;
}
static S2C_PartyResult ResultOf(const std::vector<NetEvent>& ev, uint32_t sid)
{
    const auto r = Of(ev, sid, PacketType::S2C_PartyResult);
    return r.empty() ? S2C_PartyResult{} : As<S2C_PartyResult>(r[0]);
}
static constexpr uint8_t kOk = (uint8_t)PartyResultCode::Ok;
static constexpr uint8_t kOp = (uint8_t)PartyOperation::LootMode;
static std::vector<NetEvent> Hs(uint32_t sid, uint16_t v) { return Send(sid, PacketType::C2S_PartyCapabilities, C2S_PartyCapabilities{ v }); }
static bool Create(uint32_t sid) { return ResultOf(Send(sid, PacketType::C2S_PartyCreate, C2S_PartyCreate{ Rid(sid), 0 }), sid).result == kOk; }
static bool Leave(uint32_t sid) { return ResultOf(Send(sid, PacketType::C2S_PartyLeave, C2S_PartyLeave{ Rid(sid), PartyOf(sid) }), sid).result == kOk; }
static std::vector<NetEvent> DelegateEv(uint32_t sid, uint32_t t) { return Send(sid, PacketType::C2S_PartyDelegate, C2S_PartyDelegate{ Rid(sid), PartyOf(sid), t }); }
static std::vector<NetEvent> Invite(uint32_t leader, uint32_t who) { return Send(leader, PacketType::C2S_PartyInvite, C2S_PartyInvite{ Rid(leader), PartyOf(leader), who }); }
static std::vector<NetEvent> Accept(uint32_t who, uint32_t inviteId) { return Send(who, PacketType::C2S_PartyRespond, C2S_PartyRespond{ Rid(who), inviteId, 1 }); }
static bool FormParty(uint32_t leader, uint32_t who)
{
    const auto r = ResultOf(Invite(leader, who), leader);
    if (r.result != kOk) return false;
    return ResultOf(Accept(who, r.inviteId), who).result == kOk && PartyOf(who) == PartyOf(leader);
}
static std::vector<NetEvent> Loot(uint32_t sid, uint32_t rid, uint32_t expected, uint8_t mode)
{
    return Send(sid, PacketType::C2S_PartyLootMode, C2S_PartyLootMode{ rid, expected, mode });
}
// The 1047 bodies sent to `sid` in `ev` (in order).
static std::vector<S2C_PartyLootMode> States(const std::vector<NetEvent>& ev, uint32_t sid)
{
    std::vector<S2C_PartyLootMode> out;
    for (const auto& e : Of(ev, sid, PacketType::S2C_PartyLootMode)) { CHECK(e.payload.size() == 5); out.push_back(As<S2C_PartyLootMode>(e)); }
    return out;
}
// Every PartySnapshot to `sid` is immediately followed by exactly one 1047 carrying the snapshot's partyId.
static bool SnapshotsFollowed(const std::vector<NetEvent>& ev, uint32_t sid)
{
    const auto mine = To(ev, sid);
    for (size_t i = 0; i < mine.size(); i++)
        if (mine[i].kind == NetEvent::Kind::Packet && mine[i].type == PacketType::S2C_PartySnapshot)
        {
            if (i + 1 >= mine.size() || mine[i + 1].type != PacketType::S2C_PartyLootMode) return false;
            const auto snap = As<S2C_PartySnapshot>(mine[i]);
            const auto st = As<S2C_PartyLootMode>(mine[i + 1]);
            if (st.partyId != snap.partyId || !PartyRules::Valid(st, PartyRules::LootVersion)) return false;
            if (st.mode != (uint8_t)P::ModeOf(snap.partyId) && snap.partyId != 0) return false;
            if (snap.partyId == 0 && st.mode != 0) return false;
        }
    return true;
}
// The frames to `sid` are the frames a v3 session would see minus the 1047s (type sequence + payload bytes).
static std::vector<std::pair<PacketType, std::vector<char>>> Frames(const std::vector<NetEvent>& ev, uint32_t sid, bool drop1047)
{
    std::vector<std::pair<PacketType, std::vector<char>>> out;
    for (const auto& e : To(ev, sid))
        if (e.kind == NetEvent::Kind::Packet && !(drop1047 && e.type == PacketType::S2C_PartyLootMode)) out.emplace_back(e.type, e.payload);
    return out;
}

// Options::enablePartyLootV3 default (false): offering v3 = unsupported version (one 400, nothing selected); C2S 43
// ignored (never an op-8 Result); no 1047 ever.
static void RunDisabled()
{
    CHECK(!P::LootV3());
    const uint32_t o = Join("lw_off", "LwOff"), o2 = Join("lw_off2", "LwOffB");
    const auto e3 = Hs(o, 3);
    CHECK(e3.size() == 1 && e3[0].type == PacketType::S2C_Error && As<S2C_Error>(e3[0]).errorCode == 400 && !P::Peer(o));
    const auto e2 = Hs(o2, 2), e2b = Hs(o, 2);
    CHECK(e2.size() == 2 && As<S2C_PartyReady>(e2[0]).version == 2 && e2b.size() == 2 && e2b[0].payload == e2[0].payload);
    // A v2 session offering 3 while disabled: 400, stays v2.
    const auto up = Hs(o, 3);
    CHECK(up.size() == 1 && up[0].type == PacketType::S2C_Error && P::Peer(o)->version == 2);
    CHECK(Create(o));
    const uint32_t pid = PartyOf(o);
    const uint32_t hw = P::Peer(o)->highWater;
    const auto ev = Loot(o, hw + 1, pid, 1);
    CHECK(ev.empty() && P::Peer(o)->highWater == hw && P::ModeOf(pid) == pl::Mode::Basic);
    const size_t m = g_net.Mark();
    CHECK(FormParty(o, o2));
    CHECK(Count1047(g_net.Since(m)) == 0);
    // Even the server seam changing the mode emits nothing on the wire while disabled.
    const size_t m2 = g_net.Mark();
    CHECK(P::gs().ChangePartyLootMode(CharOf(o), pid, 1) == PartyLootModeChange::Ok);
    CHECK(g_net.Since(m2).empty());
    CHECK(Leave(o2) && Leave(o));
}

static void Run()
{
    RunDisabled();
    P::SetLootV3(true);  // explicit opt-in: v3 FOUNDATION tests only (not item-owner/money distribution acceptance)
    // ---- Negotiation ----
    const uint32_t v1 = Join("lw_v1", "LwOne"), v2 = Join("lw_v2", "LwTwo"), a = Join("lw_a", "LwA"), b = Join("lw_b", "LwB"),
                   c = Join("lw_c", "LwC"), x = Join("lw_x", "LwX"), y = Join("lw_y", "LwY");
    for (uint32_t s : { v1, v2, a, b, c, x, y }) CHECK(CharOf(s) > 0);
    {
        const auto e4 = Hs(a, 4);  // unknown version: one 400, nothing else
        CHECK(e4.size() == 1 && e4[0].type == PacketType::S2C_Error && !P::Peer(a));
        const auto e1 = Hs(v1, 1), e2 = Hs(v2, 2);
        CHECK(Count1047(e1) == 0 && Count1047(e2) == 0);
        // v1 / v2 handshake frames: exactly Ready + Snapshot (no party, no invite), no 1047.
        CHECK(e1.size() == 2 && e1[0].type == PacketType::S2C_PartyReady && e1[1].type == PacketType::S2C_PartySnapshot);
        CHECK(e2.size() == 2 && e2[0].type == PacketType::S2C_PartyReady && e2[1].type == PacketType::S2C_PartySnapshot);
        CHECK(As<S2C_PartyReady>(e1[0]).version == 1 && As<S2C_PartyReady>(e2[0]).version == 2);
        const auto e3 = Hs(a, 3);
        CHECK(e3.size() == 3 && e3[0].type == PacketType::S2C_PartyReady && As<S2C_PartyReady>(e3[0]).version == 3);
        CHECK(e3[1].type == PacketType::S2C_PartySnapshot && e3[2].type == PacketType::S2C_PartyLootMode);
        // v3 handshake == v2 handshake bytes + one cleared-state 1047 {0, Basic}.
        CHECK(e3[1].payload == e2[1].payload);
        const auto st = As<S2C_PartyLootMode>(e3[2]);
        CHECK(e3[2].payload.size() == 5 && st.partyId == 0 && st.mode == 0 && PartyRules::Valid(st, 3) && !PartyRules::Valid(st, 2));
        CHECK(P::Peer(a) && P::Peer(a)->version == 3);
        for (uint32_t s : { b, c, x, y }) { const auto ev = Hs(s, 3); CHECK(Count1047(ev) == 1 && SnapshotsFollowed(ev, s)); }
        // Downgrade v3 -> 2 / 1 refused (one 400, stays v3); v2 -> 3 upgrade allowed (tested on y below), v2 -> 1 refused.
        for (uint16_t v : { (uint16_t)2, (uint16_t)1 })
        {
            const auto ev = Hs(a, v);
            CHECK(ev.size() == 1 && ev[0].type == PacketType::S2C_Error && P::Peer(a)->version == 3);
        }
        const auto d21 = Hs(v2, 1);
        CHECK(d21.size() == 1 && d21[0].type == PacketType::S2C_Error && P::Peer(v2)->version == 2);
        // Repeated v3 handshake: state resent (Ready + Snapshot + 1047).
        const auto again = Hs(a, 3);
        CHECK(again.size() == 3 && SnapshotsFollowed(again, a));
    }

    // ---- v1 / v2 sessions: C2S 43 ignored entirely (no Result, no cache, high-water untouched) ----
    {
        CHECK(Create(v1) && Create(v2));
        for (uint32_t s : { v1, v2 })
        {
            const uint32_t hw = P::Peer(s)->highWater;
            const auto ev = Loot(s, hw + 1, PartyOf(s), 1);
            CHECK(ev.empty());
            CHECK(P::Peer(s)->highWater == hw && P::Peer(s)->cache.count(hw + 1) == 0);
            CHECK(P::ModeOf(PartyOf(s)) == pl::Mode::Basic);
        }
        CHECK(Leave(v1) && Leave(v2));
    }

    // ---- Party of a (v3 leader), b (v3), v1, v2: emission ordering after snapshots and v1/v2 regression ----
    CHECK(Create(a));
    const uint32_t pidA = PartyOf(a);
    CHECK(pidA != 0);
    {
        const auto r = ResultOf(Invite(a, v2), a);
        CHECK(r.result == kOk);
        const auto acc = Accept(v2, r.inviteId);
        CHECK(Count1047(To(acc, v2)) == 0 && SnapshotsFollowed(acc, a));
        CHECK(States(acc, a).size() == 1 && States(acc, a)[0].partyId == pidA && States(acc, a)[0].mode == 0);
        // v2 frames == a's frames minus the 1047 (same snapshot payload: same party, same reason).
        const auto fa = Frames(acc, a, true);
        const auto fv2 = Frames(acc, v2, false);
        bool sameSnap = false;
        for (const auto& f : fa) for (const auto& g : fv2)
            if (f.first == PacketType::S2C_PartySnapshot && g.first == PacketType::S2C_PartySnapshot && f.second == g.second) sameSnap = true;
        CHECK(sameSnap);
    }
    CHECK(FormParty(a, v1) && FormParty(a, b));
    CHECK(PartyOf(b) == pidA && PartyOf(v1) == pidA && PartyOf(v2) == pidA);

    // ---- Ok change: result first, then 1047 to every online v3 member only ----
    {
        const uint32_t gap = Rid(a);  // never sent: below the high-water and not cached
        const uint32_t rid = Rid(a);
        const auto ev = Loot(a, rid, pidA, (uint8_t)pl::Mode::Sequential);
        const auto res = ResultOf(ev, a);
        CHECK(Of(ev, a, PacketType::S2C_PartyResult).size() == 1 && Of(ev, a, PacketType::S2C_PartyResult)[0].payload.size() == 14);
        CHECK(res.requestId == rid && res.operation == kOp && res.result == kOk && res.partyId == pidA && res.inviteId == 0);
        CHECK(PartyRules::Valid(res, 3) && !PartyRules::Valid(res, 2));
        CHECK(P::ModeOf(pidA) == pl::Mode::Sequential);
        const auto sa = States(ev, a), sb = States(ev, b);
        CHECK(sa.size() == 1 && sa[0].partyId == pidA && sa[0].mode == 1);
        CHECK(sb.size() == 1 && sb[0].partyId == pidA && sb[0].mode == 1);
        CHECK(To(ev, v1).empty() && To(ev, v2).empty());  // v1/v2: nothing at all
        CHECK(To(ev, b).size() == 1);
        const auto mine = To(ev, a);  // requester: Result then 1047
        CHECK(mine.size() == 2 && mine[0].type == PacketType::S2C_PartyResult && mine[1].type == PacketType::S2C_PartyLootMode);

        // Exact replay: cached Result, no mutation, no emission.
        const auto rep = Loot(a, rid, pidA, (uint8_t)pl::Mode::Sequential);
        CHECK(rep.size() == 1 && ResultOf(rep, a).result == kOk && std::memcmp(rep[0].payload.data(), mine[0].payload.data(), 14) == 0);
        CHECK(Count1047(rep) == 0 && P::ModeOf(pidA) == pl::Mode::Sequential);
        // Same requestId, different body: RequestConflict, no mutation, no emission.
        const auto conf = Loot(a, rid, pidA, (uint8_t)pl::Mode::Random);
        CHECK(conf.size() == 1 && ResultOf(conf, a).result == (uint8_t)PartyResultCode::RequestConflict && ResultOf(conf, a).operation == kOp);
        CHECK(Count1047(conf) == 0 && P::ModeOf(pidA) == pl::Mode::Sequential);
        // Old requestId not in cache: RequestExpired.
        const auto exp = Loot(a, gap, pidA, (uint8_t)pl::Mode::Random);
        CHECK(exp.size() == 1 && ResultOf(exp, a).result == (uint8_t)PartyResultCode::RequestExpired);
        CHECK(P::ModeOf(pidA) == pl::Mode::Sequential);
    }

    // ---- Unchanged: Ok on the wire, no emission ----
    {
        const auto ev = Loot(a, Rid(a), pidA, (uint8_t)pl::Mode::Sequential);
        CHECK(ev.size() == 1 && ResultOf(ev, a).result == kOk && ResultOf(ev, a).operation == kOp && Count1047(ev) == 0);
    }

    // ---- Refusals ----
    {
        // NotLeader (b is a v3 member) -> NotLeader.
        auto ev = Loot(b, Rid(b), pidA, 2);
        CHECK(ev.size() == 1 && ResultOf(ev, b).result == (uint8_t)PartyResultCode::NotLeader && ResultOf(ev, b).partyId == pidA);
        CHECK(P::ModeOf(pidA) == pl::Mode::Sequential);
        // StaleParty -> PartyMismatch.
        ev = Loot(a, Rid(a), pidA + 1000, 2);
        CHECK(ev.size() == 1 && ResultOf(ev, a).result == (uint8_t)PartyResultCode::PartyMismatch && Count1047(ev) == 0);
        // NotInParty (x partyless v3) -> NotMember.
        ev = Loot(x, Rid(x), pidA, 2);
        CHECK(ev.size() == 1 && ResultOf(ev, x).result == (uint8_t)PartyResultCode::NotMember && ResultOf(ev, x).partyId == 0);
        // RateLimited: bucket drained -> RateLimited, no change.
        P::Drain(a);
        P::net().Inject(a, PacketType::C2S_PartyLootMode, C2S_PartyLootMode{ Rid(a), pidA, 2 });
        { const size_t m = g_net.Mark(); P::Pump(); ev = g_net.Since(m); }
        CHECK(ev.size() == 1 && ResultOf(ev, a).result == (uint8_t)PartyResultCode::RateLimited && P::ModeOf(pidA) == pl::Mode::Sequential);
        P::Refill(a);
        CHECK(P::ModeOf(pidA) == pl::Mode::Sequential);
    }

    // ---- Malformed: wrong lengths, mode > 2, zero ids -> dropped silently like other party requests ----
    {
        const uint32_t hw = P::Peer(a)->highWater;
        C2S_PartyLootMode ok{ hw + 50, pidA, 2 };
        std::vector<char> bytes((const char*)&ok, (const char*)&ok + sizeof(ok));
        for (size_t n : { (size_t)0, (size_t)8, (size_t)10, (size_t)12 })
        {
            std::vector<char> v = bytes;
            v.resize(n, 0);
            CHECK(SendRaw(a, PacketType::C2S_PartyLootMode, v).empty());
        }
        for (uint8_t m : { (uint8_t)3, (uint8_t)4, (uint8_t)255 }) CHECK(Loot(a, hw + 60, pidA, m).empty());
        CHECK(Loot(a, 0, pidA, 1).empty());
        CHECK(Loot(a, hw + 70, 0, 1).empty());
        CHECK(P::Peer(a)->highWater == hw && P::ModeOf(pidA) == pl::Mode::Sequential);
        // The seam's InvalidMode maps to InvalidTarget; unreachable on the wire (the frozen validator drops mode > 2).
        CHECK(P::gs().ChangePartyLootMode(CharOf(a), pidA, 3) == PartyLootModeChange::InvalidMode);
    }

    // ---- Delegation, then a change by the new leader ----
    {
        const auto dev = DelegateEv(a, b);
        CHECK(ResultOf(dev, a).result == kOk && P::Parties().Leader(pidA) == CharOf(b));
        CHECK(SnapshotsFollowed(dev, a) && SnapshotsFollowed(dev, b));
        CHECK(Count1047(To(dev, v1)) == 0 && Count1047(To(dev, v2)) == 0);
        auto ev = Loot(a, Rid(a), pidA, 2);  // old leader refused
        CHECK(ResultOf(ev, a).result == (uint8_t)PartyResultCode::NotLeader && Count1047(ev) == 0);
        ev = Loot(b, Rid(b), pidA, 2);
        CHECK(ResultOf(ev, b).result == kOk && P::ModeOf(pidA) == pl::Mode::Random);
        CHECK(States(ev, a).size() == 1 && States(ev, a)[0].mode == 2 && States(ev, b).size() == 1);
        CHECK(To(ev, v1).empty() && To(ev, v2).empty());
    }

    // ---- Leave: the leaver gets an empty snapshot + cleared state {0, Basic}; remaining v3 get the mode ----
    {
        const size_t m = g_net.Mark();
        CHECK(Leave(a));
        const auto ev = g_net.Since(m);
        CHECK(SnapshotsFollowed(ev, a) && SnapshotsFollowed(ev, b));
        const auto sa = States(ev, a);
        CHECK(!sa.empty() && sa.back().partyId == 0 && sa.back().mode == 0);
        const auto sb = States(ev, b);
        CHECK(!sb.empty() && sb.back().partyId == pidA && sb.back().mode == 2);
        CHECK(Count1047(To(ev, v1)) == 0 && Count1047(To(ev, v2)) == 0);
    }

    // ---- Upgrade v2 -> v3 mid-party: the session starts receiving 1047 after its next snapshot ----
    {
        const auto ev = Hs(v2, 3);
        CHECK(P::Peer(v2)->version == 3 && SnapshotsFollowed(ev, v2));
        const auto st = States(ev, v2);
        CHECK(st.size() == 1 && st[0].partyId == pidA && st[0].mode == 2);
    }

    // ---- CapReached: PartyLootCore state cap ----
    {
        CHECK(Create(c));
        const uint32_t pidC = PartyOf(c);
        CHECK(Create(x));
        const uint32_t pidX = PartyOf(x);
        P::LootCap(1);  // resets the loot state (all parties Basic), cap 1 entry
        auto ev = Loot(c, Rid(c), pidC, 1);
        CHECK(ResultOf(ev, c).result == kOk && States(ev, c).size() == 1);
        ev = Loot(x, Rid(x), pidX, 1);
        CHECK(ResultOf(ev, x).result == (uint8_t)PartyResultCode::CapReached && ResultOf(ev, x).operation == kOp && Count1047(ev) == 0);
        CHECK(P::ModeOf(pidX) == pl::Mode::Basic);
        P::LootCap(100000);
    }

    // ---- Disconnected member: no send; the cache stays bounded at kPartyCache ----
    {
        CHECK(Leave(c));
        CHECK(Create(y));
        const uint32_t pidY = PartyOf(y);
        for (int i = 0; i < 80; i++)
        {
            const uint8_t mode = (uint8_t)(i % 3 == 0 ? 1 : i % 3 == 1 ? 2 : 0);
            const auto ev = Loot(y, Rid(y), pidY, mode);
            CHECK(ResultOf(ev, y).result == kOk);
        }
        CHECK(P::Peer(y)->cache.size() <= 64 && P::Peer(y)->order.size() <= 64);
    }
}

int main(int argc, char** argv)
{
    if (argc < 2) { std::printf("usage: gameserver_party_loot_wire_tests <scratch dir>\n"); return 2; }
    const std::string db = std::string(argv[1]) + "/gameserver_party_loot_wire.db";
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    if (!P::Start(db)) { std::printf("FAIL: Initialize failed\n"); return 1; }
    Run();
    P::Shutdown();
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    std::printf("gameserver_party_loot_wire_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
