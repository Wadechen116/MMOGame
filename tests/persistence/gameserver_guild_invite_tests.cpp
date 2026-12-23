// Guild invitation v1 server handlers in GameServer (owner: Claude). Usage: gameserver_guild_invite_tests <scratch dir>
// Drives C2S53 / C2S_GuildInvite / C2S54 / C2S_GuildJoin through the real OnReceive path (fake in-process transport
// copied from gameserver_party_wire_tests) and checks S2C1056..1058 gating, the invite book rules, the accept
// rechecks, invalidation, disconnect and the invite-only policy. Contract: build-reports/guild-invite-wire-20261223.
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
#include <GuildInviteWire.h>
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
    void InjectEmpty(uint32_t id, PacketType type) { inputs_.push_back({ Input::Kind::Packet, id, type, {} }); }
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
#include <deque>
#include <filesystem>
#include <set>


using namespace mmo;
using mmo::core::guildinv::Invite;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); std::fflush(stdout); } } while (0)

struct GameServerTestPeer {
    static GameServer& gs() { return GameServer::GetInstance(); }
    static NetworkManager& net() { return NetworkManager::GetInstance(); }
    static bool Start(const std::string& db)
    {
        GameServer::Options o;
        o.allowUnpinnedCapsForTest = true;
        o.dbPath = db;
        o.kdfIterations = 1000;
        o.monsters = 0;
        o.seed = 7;
        o.nodeId = 1;
        o.bootId = 0x5679;
        return gs().Initialize(o);
    }
    static void Pump() { gs().PumpIngress(); }
    static void Settle(int rounds = 4)
    {
        for (int i = 0; i < rounds; i++) { Pump(); gs().persistence->Flush(); }
        Pump();
    }
    static void Shutdown() { gs().ShutdownGracefully(); }
    static mmo::core::guildinv::GuildInviteBook& Book() { return gs().guildInvites; }
    static void ExpireTick(int64_t now) { gs().GuildInviteExpireTick(now); }
    static int64_t Now() { return gs().GuildInviteNow(); }
    static void Skew(int64_t ms) { gs().guildInviteClockSkewMs = ms; }
    static void InviteOnly(bool on) { gs().guildInviteOnly = on; }
    static bool Capped(uint32_t sid) { return gs().guildCaps.count(sid) != 0; }
};
using P = GameServerTestPeer;

static PlayerEntity* Player(uint32_t sid) { return PlayerManager::GetInstance().GetPlayer(sid); }
static int64_t CharOf(uint32_t sid) { return Player(sid) ? Player(sid)->characterDbId : 0; }
static uint32_t GuildOf(uint32_t sid) { return Player(sid) ? Player(sid)->guildId : 0; }

static int g_users = 0;
static uint32_t Join(const char* tag)
{
    char user[32], name[32];
    std::snprintf(user, sizeof(user), "gi%d_%s", ++g_users, tag);
    std::snprintf(name, sizeof(name), "Gi%d%s", g_users, tag);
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
    mmo::platform::CopyStr(cc.name, name);
    cc.characterClass = (uint8_t)CharacterClass::Warrior;
    P::net().Inject(sid, PacketType::C2S_CreateCharacter, cc);
    P::Settle();
    if (Player(sid)) Player(sid)->gold = 100000;
    return sid;
}

static std::vector<NetEvent> Of(const std::vector<NetEvent>& ev, uint32_t sid, PacketType t)
{
    std::vector<NetEvent> out;
    for (const auto& e : ev)
        if (e.kind == NetEvent::Kind::Packet && e.session == sid && e.type == t) out.push_back(e);
    return out;
}
template <typename T> static T As(const NetEvent& e) { T v{}; std::memcpy(&v, e.payload.data(), std::min(sizeof(T), e.payload.size())); return v; }

static const GuildInviteWire::Context kCtx{ 1, true, true, true };
// Every guild-invite S2C in `ev` decodes byte-exactly with the Codex codecs.
static void CheckWire(const std::vector<NetEvent>& ev)
{
    for (const auto& e : ev)
    {
        if (e.kind != NetEvent::Kind::Packet) continue;
        if (e.type == PacketType::S2C_GuildReady) { GuildInviteWire::Ready r; CHECK(GuildInviteWire::DecodeReady(e.payload.data(), e.payload.size(), r)); }
        if (e.type == PacketType::S2C_GuildInviteNotify) { GuildInviteWire::Notify n; CHECK(GuildInviteWire::DecodeNotify(kCtx, e.payload.data(), e.payload.size(), n)); }
        if (e.type == PacketType::S2C_GuildInviteClosed) { GuildInviteWire::Closed c; CHECK(GuildInviteWire::DecodeClosed(kCtx, e.payload.data(), e.payload.size(), c)); }
    }
}

template <typename T> static std::vector<NetEvent> Send(uint32_t sid, PacketType type, const T& body, bool settle = false)
{
    const size_t m = g_net.Mark();
    P::net().Inject(sid, type, body);
    if (settle) P::Settle(); else P::Pump();
    auto ev = g_net.Since(m);
    CheckWire(ev);
    return ev;
}
static std::vector<NetEvent> Cap(uint32_t sid, uint16_t version = 1)
{
    const auto b = GuildInviteWire::EncodeCapabilities(version);
    C2S_GuildCapabilities c{};
    std::memcpy(&c, b.data(), 2);
    return Send(sid, PacketType::C2S_GuildCapabilities, c);
}
static std::vector<NetEvent> Inv(uint32_t sid, uint32_t target) { return Send(sid, PacketType::C2S_GuildInvite, C2S_GuildInvite{ target }); }
static std::vector<NetEvent> Reply(uint32_t sid, uint32_t id, bool accept)
{
    std::array<uint8_t, 5> b{};
    GuildInviteWire::EncodeReply({ id, (uint8_t)(accept ? 1 : 0) }, b);
    C2S_GuildInviteReply r{};
    std::memcpy(&r, b.data(), 5);
    return Send(sid, PacketType::C2S_GuildInviteReply, r, true);
}
static std::vector<NetEvent> JoinGuild(uint32_t sid, uint32_t gid) { return Send(sid, PacketType::C2S_GuildJoin, C2S_GuildJoin{ gid }, true); }
static std::vector<NetEvent> SetRank(uint32_t sid, uint32_t member, uint8_t rank) { return Send(sid, PacketType::C2S_GuildSetRank, C2S_GuildSetRank{ member, rank }, true); }
static std::vector<NetEvent> Kick(uint32_t sid, uint32_t target) { return Send(sid, PacketType::C2S_GuildKick, C2S_GuildKick{ target }, true); }
static std::vector<NetEvent> Leave(uint32_t sid)
{
    const size_t m = g_net.Mark();
    P::net().InjectEmpty(sid, PacketType::C2S_GuildLeave);
    P::Settle();
    auto ev = g_net.Since(m);
    CheckWire(ev);
    return ev;
}
static uint32_t CreateGuild(uint32_t sid, const char* name)
{
    C2S_GuildCreate c{};
    mmo::platform::CopyStr(c.guildName, name);
    Send(sid, PacketType::C2S_GuildCreate, c, true);
    return GuildOf(sid);
}
static void Disconnect(uint32_t sid) { P::net().InjectDisconnect(sid); P::Settle(); }

static std::vector<uint32_t> Errors(const std::vector<NetEvent>& ev, uint32_t sid)
{
    std::vector<uint32_t> out;
    for (const auto& e : Of(ev, sid, PacketType::S2C_Error)) out.push_back(As<S2C_Error>(e).errorCode);
    return out;
}
static std::string ErrorText(const std::vector<NetEvent>& ev, uint32_t sid)
{
    const auto e = Of(ev, sid, PacketType::S2C_Error);
    return e.empty() ? std::string() : std::string(As<S2C_Error>(e.back()).message);
}
static GuildInviteWire::Notify NotifyOf(const std::vector<NetEvent>& ev, uint32_t sid)
{
    GuildInviteWire::Notify n;
    const auto v = Of(ev, sid, PacketType::S2C_GuildInviteNotify);
    CHECK(v.size() == 1);
    if (v.size() == 1) GuildInviteWire::DecodeNotify(kCtx, v[0].payload.data(), v[0].payload.size(), n);
    return n;
}
// Exactly one Closed{id, reason} to sid.
static bool ClosedIs(const std::vector<NetEvent>& ev, uint32_t sid, uint32_t id, uint8_t reason)
{
    const auto v = Of(ev, sid, PacketType::S2C_GuildInviteClosed);
    if (v.size() != 1) return false;
    GuildInviteWire::Closed c;
    return GuildInviteWire::DecodeClosed(kCtx, v[0].payload.data(), v[0].payload.size(), c) && c.inviteId == id && c.reason == reason;
}
static bool NoInvitePackets(const std::vector<NetEvent>& ev, uint32_t sid)
{
    return Of(ev, sid, PacketType::S2C_GuildInviteNotify).empty() && Of(ev, sid, PacketType::S2C_GuildInviteClosed).empty();
}
// Invite + accept over the wire; true when `who` ends in `leader`'s guild.
static bool Recruit(uint32_t leader, uint32_t who)
{
    const auto ev = Inv(leader, who);
    const auto n = NotifyOf(ev, who);
    if (!n.inviteId) return false;
    Reply(who, n.inviteId, true);
    return GuildOf(who) == GuildOf(leader) && GuildOf(who) != 0;
}

// (1) Capability gating: Ready values, unknown/repeated caps never reset, no Notify/Closed to an uncapped client.
static void RunCapGating()
{
    const uint32_t a = Join("CgA"), b = Join("CgB"), c = Join("CgC");
    const uint32_t gid = CreateGuild(a, "CapGuild");
    CHECK(gid != 0);
    // a uncapped: NotReady refusal, nothing to b
    {
        Cap(b);
        const auto ev = Inv(a, b);
        CHECK(Errors(ev, a).size() == 1 && Errors(ev, a)[0] == 409);
        CHECK(ErrorText(ev, a) == "Guild invites are not available on this connection");
        CHECK(NoInvitePackets(ev, b) && P::Book().Size() == 0);
    }
    // unknown version: explicit Unavailable (all zero), no capability recorded
    {
        const auto ev = Cap(a, 2);
        const auto r = Of(ev, a, PacketType::S2C_GuildReady);
        CHECK(r.size() == 1 && r[0].payload.size() == 7);
        if (r.size() == 1) for (char x : r[0].payload) CHECK(x == 0);
        CHECK(!P::Capped(a));
    }
    // v1: Ready(1, 60000, 5)
    {
        const auto ev = Cap(a);
        const auto r = Of(ev, a, PacketType::S2C_GuildReady);
        CHECK(r.size() == 1);
        GuildInviteWire::Ready rd;
        CHECK(r.size() == 1 && GuildInviteWire::DecodeReady(r[0].payload.data(), 7, rd) && rd.version == 1 && rd.ttlMs == 60000 && rd.maxOutstanding == 5);
        CHECK(P::Capped(a));
    }
    // target c uncapped: refused with the target reason, c receives nothing
    {
        const auto ev = Inv(a, c);
        CHECK(ErrorText(ev, a) == "Target cannot receive guild invites");
        CHECK(NoInvitePackets(ev, c) && P::Book().Size() == 0);
    }
    // capped target: Notify fields
    uint32_t id = 0;
    {
        const auto ev = Inv(a, b);
        CHECK(Errors(ev, a).empty());
        const auto n = NotifyOf(ev, b);
        id = n.inviteId;
        CHECK(n.inviteId != 0 && n.guildId == gid && n.inviterAlias == a && n.ttlMs > 0 && n.ttlMs <= 60000);
        CHECK(std::strcmp(n.guildName.data(), "CapGuild") == 0 && std::strcmp(n.inviterName.data(), Player(a)->name) == 0);
        CHECK(NoInvitePackets(ev, a));
    }
    // repeated v1 on b: Ready again + the pending invite re-sent with the same id; nothing reset
    {
        const auto ev = Cap(b);
        CHECK(Of(ev, b, PacketType::S2C_GuildReady).size() == 1);
        CHECK(NotifyOf(ev, b).inviteId == id && P::Book().Size() == 1);
    }
    // unknown version on a capped b: Unavailable frame, but capability and invite survive
    {
        const auto ev = Cap(b, 7);
        CHECK(Of(ev, b, PacketType::S2C_GuildReady).size() == 1 && NoInvitePackets(ev, b));
        CHECK(P::Capped(b) && P::Book().Size() == 1 && P::Book().IncomingFor(CharOf(b))->id == id);
    }
    // an uncapped client's C2S54 is ignored entirely (c has no invite; and its reply must not touch b's)
    {
        const auto ev = Reply(c, id, true);
        CHECK(Of(ev, c, PacketType::S2C_Error).empty() && NoInvitePackets(ev, c) && P::Book().Size() == 1);
    }
    Disconnect(c);
    Disconnect(b);  // a gets Closed 4 (covered in RunDisconnect)
    Disconnect(a);
    CHECK(P::Book().Size() == 0);
}

// (2) Duplicate refresh, decline (reason 1), accept (reason 0) and the durable join.
static void RunAcceptDecline()
{
    const uint32_t a = Join("AdA"), b = Join("AdB");
    const uint32_t gid = CreateGuild(a, "AdGuild");
    Cap(a); Cap(b);
    const uint32_t id = NotifyOf(Inv(a, b), b).inviteId;
    {
        const auto ev = Inv(a, b);  // duplicate: same live id, new Notify
        CHECK(NotifyOf(ev, b).inviteId == id && P::Book().Size() == 1 && Errors(ev, a).empty());
    }
    {
        const auto ev = Reply(b, id, false);
        CHECK(ClosedIs(ev, a, id, 1) && ClosedIs(ev, b, id, 1));
        CHECK(P::Book().Size() == 0 && GuildOf(b) == 0);
    }
    {
        const auto ev = Reply(b, id, true);  // late: already closed
        CHECK(Errors(ev, b).size() == 1 && Errors(ev, b)[0] == 404 && GuildOf(b) == 0);
    }
    const uint32_t id2 = NotifyOf(Inv(a, b), b).inviteId;
    CHECK(id2 > id);  // never reused
    {
        const auto ev = Reply(b, id2, true);
        CHECK(ClosedIs(ev, a, id2, 0) && ClosedIs(ev, b, id2, 0));
        CHECK(GuildOf(b) == gid && P::Book().Size() == 0);
        CHECK(Of(ev, b, PacketType::S2C_GuildInfo).size() >= 1);
        // the existing join notification reached the leader
        CHECK(Of(ev, a, PacketType::S2C_GuildMemberUpdate).size() == 1);
    }
    // a member (not officer) cannot invite; a guild member cannot be invited
    const uint32_t c = Join("AdC");
    Cap(c);
    {
        const auto ev = Inv(b, c);
        CHECK(ErrorText(ev, b) == "Only the guild leader or an officer can invite" && NoInvitePackets(ev, c));
        const auto ev2 = Inv(c, b);
        CHECK(ErrorText(ev2, c) == "Not in a guild");
        const uint32_t g2 = CreateGuild(c, "AdGuild2");
        CHECK(g2 != 0);
        const auto ev3 = Inv(c, b);
        CHECK(ErrorText(ev3, c) == "Target is already in a guild" && NoInvitePackets(ev3, b));
        const auto ev4 = Inv(c, c);
        CHECK(ErrorText(ev4, c) == "Cannot invite yourself");
    }
    Leave(a);  // disband
    Disconnect(a); Disconnect(b); Disconnect(c);
}

// (3) Foreign / late ids refused without consuming another invite; target busy; outgoing limit; exhaustion.
static void RunBookRules()
{
    const uint32_t a = Join("BrA"), z = Join("BrZ");
    std::vector<uint32_t> t;
    for (int i = 0; i < 6; ++i) { char tag[8]; std::snprintf(tag, sizeof(tag), "BrT%d", i); t.push_back(Join(tag)); }
    CreateGuild(a, "BrGuild");
    CreateGuild(z, "BrOther");
    Cap(a); Cap(z);
    for (uint32_t x : t) Cap(x);
    std::vector<uint32_t> ids;
    for (int i = 0; i < 5; ++i) ids.push_back(NotifyOf(Inv(a, t[i]), t[i]).inviteId);
    {
        const auto ev = Inv(a, t[5]);  // 6th outgoing
        CHECK(ErrorText(ev, a) == "Too many pending guild invites" && NoInvitePackets(ev, t[5]));
    }
    {
        const auto ev = Inv(z, t[0]);  // conflicting guild
        CHECK(ErrorText(ev, z) == "Target already has a pending guild invite" && NoInvitePackets(ev, t[0]));
        CHECK(P::Book().IncomingFor(CharOf(t[0]))->id == ids[0]);
    }
    {
        const auto ev = Reply(t[1], ids[0], true);  // foreign id
        CHECK(Errors(ev, t[1]).size() == 1 && Errors(ev, t[1])[0] == 404);
        CHECK(NoInvitePackets(ev, t[0]) && NoInvitePackets(ev, t[1]) && P::Book().Size() == 5);
        CHECK(GuildOf(t[1]) == 0);
        const auto ev2 = Reply(t[1], 0x7fffffff, false);  // never issued
        CHECK(Errors(ev2, t[1]).size() == 1 && Errors(ev2, t[1])[0] == 404 && P::Book().Size() == 5);
    }
    for (int i = 0; i < 5; ++i) Reply(t[i], ids[i], false);
    CHECK(P::Book().Size() == 0);
    // exhaustion: the last id is issued, then every new invite is refused (refresh still works)
    P::Book() = mmo::core::guildinv::GuildInviteBook(UINT32_MAX, UINT32_MAX);
    {
        const auto n = NotifyOf(Inv(a, t[0]), t[0]);
        CHECK(n.inviteId == UINT32_MAX);
        const auto ev = Inv(a, t[1]);
        CHECK(ErrorText(ev, a) == "Guild invites are unavailable, try again later" && NoInvitePackets(ev, t[1]));
        CHECK(NotifyOf(Inv(a, t[0]), t[0]).inviteId == UINT32_MAX);  // refresh
        Reply(t[0], UINT32_MAX, false);
        const auto ev2 = Inv(a, t[1]);
        CHECK(ErrorText(ev2, a) == "Guild invites are unavailable, try again later" && P::Book().Size() == 0);
    }
    P::Book() = mmo::core::guildinv::GuildInviteBook(1000);  // fresh id space above everything issued so far
    Leave(a); Leave(z);
    for (uint32_t x : t) Disconnect(x);
    Disconnect(a); Disconnect(z);
}

// (4) Monotonic expiry: the tick closes with reason 2; a reply past expiry is refused (410) and closes reason 2.
static void RunExpiry()
{
    const uint32_t a = Join("ExA"), b = Join("ExB"), c = Join("ExC");
    CreateGuild(a, "ExGuild");
    Cap(a); Cap(b); Cap(c);
    const uint32_t id = NotifyOf(Inv(a, b), b).inviteId;
    {
        const size_t m = g_net.Mark();
        P::ExpireTick(P::Now() + 59000);
        P::Pump();
        CHECK(P::Book().Size() == 1 && NoInvitePackets(g_net.Since(m), b));
        P::ExpireTick(P::Now() + 60001);
        P::Pump();
        const auto ev = g_net.Since(m);
        CheckWire(ev);
        CHECK(ClosedIs(ev, a, id, 2) && ClosedIs(ev, b, id, 2) && P::Book().Size() == 0);
    }
    const uint32_t id2 = NotifyOf(Inv(a, c), c).inviteId;
    P::Skew(60001);
    {
        const auto ev = Reply(c, id2, true);
        CHECK(Errors(ev, c).size() == 1 && Errors(ev, c)[0] == 410);
        CHECK(ClosedIs(ev, a, id2, 2) && ClosedIs(ev, c, id2, 2) && GuildOf(c) == 0 && P::Book().Size() == 0);
    }
    P::Skew(0);
    Leave(a);
    Disconnect(a); Disconnect(b); Disconnect(c);
}

// (5) Accept rechecks and invalidation (reason 3): demotion, disband, full guild, leave, kick.
static void RunRechecksAndInvalidation()
{
    const uint32_t l = Join("RvL"), o = Join("RvO"), t = Join("RvT"), u = Join("RvU");
    const uint32_t gid = CreateGuild(l, "RvGuild");
    for (uint32_t x : { l, o, t, u }) Cap(x);
    CHECK(Recruit(l, o));
    SetRank(l, o, 1);  // officer
    // officer invites; leader demotes -> Closed 3 to both, accept is late
    {
        const uint32_t id = NotifyOf(Inv(o, t), t).inviteId;
        CHECK(id != 0);
        const auto ev = SetRank(l, o, 0);
        CHECK(ClosedIs(ev, o, id, 3) && ClosedIs(ev, t, id, 3) && P::Book().Size() == 0);
        const auto ev2 = Reply(t, id, true);
        CHECK(Errors(ev2, t).size() == 1 && Errors(ev2, t)[0] == 404 && GuildOf(t) == 0);
    }
    // the accept-time recheck itself: the cache shows the demotion before any revalidation ran
    SetRank(l, o, 1);
    {
        const uint32_t id = NotifyOf(Inv(o, t), t).inviteId;
        Guild* g = GuildManager::GetInstance().GetGuild(gid);
        for (auto& m : g->members) if (m.characterDbId == CharOf(o)) m.rank = GuildRank::Member;
        const auto ev = Reply(t, id, true);
        CHECK(ErrorText(ev, t) == "The invite is no longer valid");
        CHECK(ClosedIs(ev, o, id, 3) && ClosedIs(ev, t, id, 3) && GuildOf(t) == 0);
        for (auto& m : GuildManager::GetInstance().GetGuild(gid)->members) if (m.characterDbId == CharOf(o)) m.rank = GuildRank::Officer;
    }
    // full guild: invite refused; and an accept when the guild filled meanwhile -> Guild is full + Closed 3
    {
        const uint32_t id = NotifyOf(Inv(l, t), t).inviteId;
        Guild* g = GuildManager::GetInstance().GetGuild(gid);
        const size_t real = g->members.size();
        for (int64_t k = 0; g->members.size() < (size_t)MAX_GUILD_MEMBERS; ++k)
        {
            GuildMember fake{};
            fake.characterDbId = 900000 + k;
            fake.playerId = 0;
            g->members.push_back(fake);
        }
        const auto evInv = Inv(l, u);
        CHECK(ErrorText(evInv, l) == "Guild is full" && NoInvitePackets(evInv, u));
        const auto ev = Reply(t, id, true);
        CHECK(ErrorText(ev, t) == "Guild is full" && ClosedIs(ev, t, id, 3) && ClosedIs(ev, l, id, 3) && GuildOf(t) == 0);
        GuildManager::GetInstance().GetGuild(gid)->members.resize(real);
    }
    // accept recheck: the target joined another guild meanwhile (cache) -> refused
    {
        const uint32_t id = NotifyOf(Inv(l, t), t).inviteId;
        Player(t)->guildId = 424242;
        const auto ev = Reply(t, id, true);
        CHECK(ErrorText(ev, t) == "Already in a guild" && ClosedIs(ev, t, id, 3));
        Player(t)->guildId = 0;
    }
    // officer leaves -> its invite closed 3
    {
        const uint32_t id = NotifyOf(Inv(o, t), t).inviteId;
        const auto ev = Leave(o);
        CHECK(ClosedIs(ev, t, id, 3) && P::Book().Size() == 0 && GuildOf(o) == 0);
    }
    // kick: officer re-recruited, invites, leader kicks the officer -> closed 3; kick notify stays action 1 + cleared
    CHECK(Recruit(l, o));
    SetRank(l, o, 1);
    {
        const uint32_t id = NotifyOf(Inv(o, t), t).inviteId;
        const auto ev = Kick(l, o);
        CHECK(ClosedIs(ev, t, id, 3) && ClosedIs(ev, o, id, 3) && P::Book().Size() == 0);
        const auto mu = Of(ev, l, PacketType::S2C_GuildMemberUpdate);
        CHECK(mu.size() == 1 && As<S2C_GuildMemberUpdate>(mu[0]).action == 1);
        bool cleared = false;
        for (const auto& e : Of(ev, o, PacketType::S2C_GuildInfo)) cleared = cleared || As<S2C_GuildInfo>(e).guildId == 0;
        CHECK(cleared && GuildOf(o) == 0);
    }
    // disband (leader leaves) -> closed 3; accept afterwards is late
    {
        const uint32_t id = NotifyOf(Inv(l, t), t).inviteId;
        const auto ev = Leave(l);
        CHECK(ClosedIs(ev, t, id, 3) && ClosedIs(ev, l, id, 3) && P::Book().Size() == 0);
        const auto ev2 = Reply(t, id, true);
        CHECK(Errors(ev2, t).size() == 1 && Errors(ev2, t)[0] == 404 && GuildOf(t) == 0);
    }
    for (uint32_t x : { l, o, t, u }) Disconnect(x);
}

// (6) Disconnect / replacement: capability and invites cleared; the other side gets reason 4.
static void RunDisconnect()
{
    const uint32_t a = Join("DcA"), b = Join("DcB"), c = Join("DcC");
    CreateGuild(a, "DcGuild");
    for (uint32_t x : { a, b, c }) Cap(x);
    const uint32_t idB = NotifyOf(Inv(a, b), b).inviteId;
    {
        const size_t m = g_net.Mark();
        Disconnect(b);
        const auto ev = g_net.Since(m);
        CheckWire(ev);
        CHECK(ClosedIs(ev, a, idB, 4) && P::Book().Size() == 0 && !P::Capped(b));
    }
    const uint32_t idC = NotifyOf(Inv(a, c), c).inviteId;
    {
        const size_t m = g_net.Mark();
        Disconnect(a);
        const auto ev = g_net.Since(m);
        CheckWire(ev);
        CHECK(ClosedIs(ev, c, idC, 4) && P::Book().Size() == 0 && !P::Capped(a));
    }
    Disconnect(c);
    CHECK(!P::Capped(c));
}

// (7) Invite-only policy flag: OFF = public join unchanged; ON = consume a matching live invite or refuse.
static void RunPolicy()
{
    const uint32_t a = Join("PoA"), b = Join("PoB"), c = Join("PoC"), d = Join("PoD"), gm = Join("PoG");
    const uint32_t gid = CreateGuild(a, "PoGuild");
    P::InviteOnly(false);
    {
        const auto ev = JoinGuild(b, gid);  // uncapped public join
        CHECK(Errors(ev, b).empty() && GuildOf(b) == gid);
    }
    P::InviteOnly(true);
    Cap(a); Cap(c); Cap(d);
    {
        const auto ev = JoinGuild(c, gid);
        CHECK(Errors(ev, c).size() == 1 && Errors(ev, c)[0] == 403 && GuildOf(c) == 0);
    }
    {
        const uint32_t id = NotifyOf(Inv(a, c), c).inviteId;
        const auto ev = JoinGuild(c, gid + 1000);  // another guild: refused, invite kept
        CHECK(Errors(ev, c).size() == 1 && Errors(ev, c)[0] == 403 && P::Book().Size() == 1);
        const auto ev2 = JoinGuild(c, gid);
        CHECK(Errors(ev2, c).empty() && GuildOf(c) == gid);
        CHECK(ClosedIs(ev2, a, id, 0) && ClosedIs(ev2, c, id, 0) && P::Book().Size() == 0);
    }
    {
        // expired invite: refused, closed 2
        const uint32_t id = NotifyOf(Inv(a, d), d).inviteId;
        P::Skew(60001);
        const auto ev = JoinGuild(d, gid);
        CHECK(Errors(ev, d).size() == 1 && Errors(ev, d)[0] == 403 && ClosedIs(ev, d, id, 2) && GuildOf(d) == 0);
        P::Skew(0);
    }
    {
        Player(gm)->gmLevel = 1;  // a GM is not a normal player: public join
        const auto ev = JoinGuild(gm, gid);
        CHECK(Errors(ev, gm).empty() && GuildOf(gm) == gid);
    }
    P::InviteOnly(false);
    Leave(a);
    for (uint32_t x : { a, b, c, d, gm }) Disconnect(x);
}

// (8) R-31: the accept's Closed is sent only after the durable join answered. The DB is changed behind the
// game-thread cache through a second SQLite connection (the cache still shows the old state).
static std::string g_dbPath;
static bool RawExec(const std::string& sql)
{
    sqlite3* h = nullptr;
    if (sqlite3_open(g_dbPath.c_str(), &h) != SQLITE_OK) { sqlite3_close(h); return false; }
    sqlite3_busy_timeout(h, 5000);
    const bool ok = sqlite3_exec(h, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK;
    sqlite3_close(h);
    return ok;
}
// Index of the first packet of `type` to sid in ev (SIZE_MAX if none).
static size_t FirstIdx(const std::vector<NetEvent>& ev, uint32_t sid, PacketType type)
{
    for (size_t i = 0; i < ev.size(); ++i)
        if (ev[i].kind == NetEvent::Kind::Packet && ev[i].session == sid && ev[i].type == type) return i;
    return SIZE_MAX;
}
static void RunDurableAccept()
{
    const uint32_t l = Join("DuL"), o = Join("DuO"), t = Join("DuT");
    const uint32_t gid = CreateGuild(l, "DuGuild");
    for (uint32_t x : { l, o, t }) Cap(x);
    CHECK(gid != 0 && Recruit(l, o));
    SetRank(l, o, 1);  // officer
    const std::string oc = std::to_string(CharOf(o)), gs = std::to_string(gid);
    // (a) success: while the DB write lock is held by another connection, the posted join cannot commit -> no Closed
    // at all yet (in particular no Closed 0); once released, Closed 0 to both ends arrives with the join.
    {
        const uint32_t id = NotifyOf(Inv(o, t), t).inviteId;
        sqlite3* h = nullptr;
        CHECK(sqlite3_open(g_dbPath.c_str(), &h) == SQLITE_OK);
        CHECK(sqlite3_exec(h, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK);
        std::array<uint8_t, 5> b{};
        GuildInviteWire::EncodeReply({ id, 1 }, b);
        C2S_GuildInviteReply r{};
        std::memcpy(&r, b.data(), 5);
        const auto ev1 = Send(t, PacketType::C2S_GuildInviteReply, r, false);  // one pump: posted, not answered
        CHECK(Of(ev1, t, PacketType::S2C_GuildInviteClosed).empty() && Of(ev1, o, PacketType::S2C_GuildInviteClosed).empty());
        CHECK(GuildOf(t) == 0 && P::Book().Size() == 0);  // consumed, join in flight
        sqlite3_exec(h, "ROLLBACK", nullptr, nullptr, nullptr);
        sqlite3_close(h);
        const size_t m = g_net.Mark();
        P::Settle();
        const auto ev2 = g_net.Since(m);
        CheckWire(ev2);
        CHECK(ClosedIs(ev2, t, id, 0) && ClosedIs(ev2, o, id, 0) && GuildOf(t) == gid && Errors(ev2, t).empty());
        Leave(t);
        CHECK(GuildOf(t) == 0);
    }
    // (b) demotion race: the officer was demoted in the DB, the cache still says Officer (the reply of the demotion
    // has not been applied). The cache recheck passes; the durable join refuses -> Closed 3 then the error, never 0.
    {
        const uint32_t id = NotifyOf(Inv(o, t), t).inviteId;
        CHECK(RawExec("UPDATE guild_members SET rank=0 WHERE character_id=" + oc + " AND guild_id=" + gs));
        const auto ev = Reply(t, id, true);
        CHECK(ClosedIs(ev, t, id, 3) && ClosedIs(ev, o, id, 3));
        CHECK(ErrorText(ev, t) == "The inviter can no longer invite to that guild" && Errors(ev, t).size() == 1);
        CHECK(FirstIdx(ev, t, PacketType::S2C_GuildInviteClosed) < FirstIdx(ev, t, PacketType::S2C_Error));
        CHECK(GuildOf(t) == 0);
        CHECK(RawExec("UPDATE guild_members SET rank=1 WHERE character_id=" + oc + " AND guild_id=" + gs));
        for (auto& mm : GuildManager::GetInstance().GetGuild(gid)->members) if (mm.characterDbId == CharOf(o)) mm.rank = GuildRank::Officer;
    }
    // (c) the inviter left in the DB (cache still has it): Closed 3 + the same error, no membership.
    {
        const uint32_t id = NotifyOf(Inv(o, t), t).inviteId;
        CHECK(RawExec("DELETE FROM guild_members WHERE character_id=" + oc + " AND guild_id=" + gs));
        const auto ev = Reply(t, id, true);
        CHECK(ClosedIs(ev, t, id, 3) && ClosedIs(ev, o, id, 3));
        CHECK(ErrorText(ev, t) == "The inviter can no longer invite to that guild");
        CHECK(GuildOf(t) == 0);
    }
    Leave(l);  // disband
    Disconnect(l); Disconnect(o); Disconnect(t);
}

int main(int argc, char** argv)
{
    if (argc < 2) { std::printf("usage: gameserver_guild_invite_tests <scratch dir>\n"); return 2; }
    const std::string db = std::string(argv[1]) + "/gameserver_guild_invite.db";
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    g_dbPath = db;
    if (!P::Start(db)) { std::printf("FAIL: Initialize failed\n"); return 1; }
    RunCapGating();
    RunAcceptDecline();
    RunBookRules();
    RunExpiry();
    RunRechecksAndInvalidation();
    RunDisconnect();
    RunPolicy();
    RunDurableAccept();
    P::Shutdown();
    std::printf("gameserver_guild_invite_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
