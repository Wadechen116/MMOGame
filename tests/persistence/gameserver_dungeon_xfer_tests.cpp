// Lane dxfer (2026-12-30): dungeon transfer into an Open instance, persisted daily quota read-back, boss-kill clears.
// Usage: gameserver_dungeon_xfer_tests <scratch dir>
// Mutants (WILL_FAIL): DXFER_MUTANT_NO_TRANSFER, DXFER_MUTANT_NO_QUOTA_READ, DXFER_MUTANT_NO_CLEAR.
#define MMO_GAMESERVER_TEST_SEAM 1
#include <sqlite3.h>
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
#include "../../Server/Network/DevFeatureIngress.h"
#include "../../Server/Network/IngressSecurity.h"
#include "../../Server/Platform/Platform.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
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
static bool g_tryQueueOk = true;

class NetworkSession
{
public:
    explicit NetworkSession(uint32_t id) : sessionId(id) {}
    const uint32_t sessionId;
    std::atomic<bool> isConnected{true};
    std::atomic<bool> closeRequested{false};
    std::atomic<uint64_t> lastHeartbeat{0};
    bool authenticated = false;
    mmo::net::IngressSecurity ingress = mmo::net::IngressSecurity::Unknown;  // portal path needs attested ingress
    mmo::net::IngressSecurity GetIngressSecurity() const { return ingress; }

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
    // Explicit synchronous enqueue result (ProbeSendSink prefers it): g_tryQueueOk = false models an outbox refusal.
    bool TryQueueSend(std::vector<char>&& data)
    {
        if (!g_tryQueueOk || !IsLive() || data.empty()) return false;
        QueueSend(data.data(), data.size());
        data.clear();
        return true;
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
    uint32_t Connect(uint32_t build = ClientReleaseRules::kClientBuildId, uint32_t protocol = ClientReleaseRules::kReleaseProtocolVersion)
    {
        const uint32_t id = nextId_++;
        auto s = std::make_shared<NetworkSession>(id);
        s->lastHeartbeat = mmo::platform::NowMs();
        sessions_[id] = s;
        inputs_.push_back({ Input::Kind::Connect, id, {}, {} });
        // Release gate: every connection handshakes first (a valid C2S_ClientHello, exact release and build).
        ClientReleaseRules::HelloBytes hello{};
        ClientReleaseRules::EncodeHello(C2S_ClientHello{ ClientReleaseRules::kHelloMagic, protocol, build }, hello);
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
    void InjectRaw(uint32_t id, uint16_t type, const void* body, size_t size)
    {
        Input in{ Input::Kind::Packet, id, (PacketType)type, {} };
        in.payload.assign((const char*)body, (const char*)body + size);
        inputs_.push_back(std::move(in));
    }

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

#include <algorithm>
#include <fstream>

using namespace mmo;
namespace CFC = ClientFeatureCapabilities;
namespace DW = DungeonWire;
namespace dg = mmo::world::dungeon;
namespace pd = mmo::persistence::dungeon;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); std::fflush(stdout); } } while (0)

static int64_t g_dclock = 1000000;
static const int64_t kUtcMs = 1798675200000LL;  // 2027-01-01T00:00:00Z
static const uint32_t kDay = (uint32_t)(kUtcMs / 86400000);
static const uint32_t kBoss = 1;  // MonsterType id of the catalog boss

struct GameServerTestPeer {
    static GameServer& gs() { return GameServer::GetInstance(); }
    static NetworkManager& net() { return NetworkManager::GetInstance(); }
    static bool Start(const std::string& db, const std::string& catalog, const std::string& portals, bool profile)
    {
        GameServer::Options o;
        o.allowUnpinnedCapsForTest = true;
        o.dbPath = db;
        o.kdfIterations = 1000;
        o.monsters = 2;
        o.seed = 11;
        o.nodeId = 1;
        o.bootId = 0x5a73;
        o.mapId = 1;
        o.netDevFeaturesV1 = true;
        o.netDevDungeonV1 = profile;
        o.dungeonCatalogPath = catalog;
        o.portalTablePath = portals;
        o.portalsEnabled = true;
        Clock();
        const bool ok = gs().Initialize(o);
        Clock();
        return ok;
    }
    static void Clock()
    {
        gs().dungeonClock = [] { return g_dclock; };
        gs().dungeonUtcClock = [] { return kUtcMs; };
    }
    static void Settle(int rounds = 4)
    {
        for (int i = 0; i < rounds; i++) { gs().PumpIngress(); gs().persistence->Flush(); }
        gs().PumpIngress();
    }
    static void Pump() { gs().PumpIngress(); }
    static void Shutdown() { gs().ShutdownGracefully(); }
    static bool& ProfileAllows() { return gs().dungeonTestProfileAllows; }
    static bool DirectCaps(uint32_t sid, uint32_t f)
    {
        CFC::Body b{};
        CFC::Encode(CFC::Declaration{ f }, b);
        return gs().LagCompOnFeatureCaps(sid, b.data(), b.size());
    }
    static pd::DungeonCounterStore& Store() { return gs().dungeonCounters; }
    static const GameServer::DungeonCounterStats& CStats() { return gs().dungeonCounterStats; }
    static const GameServer::DungeonXferStats& XStats() { return gs().dungeonXferStats; }
    static uint64_t Unwired() { return gs().dungeonStats.transferUnwired; }
    static uint64_t PortalsStarted() { return gs().portalStats.started; }
    static mmo::core::party::PartyCore& Parties() { return gs().parties; }
    static dg::Status Ready(uint32_t seq) { return gs().DungeonInstanceReady(seq); }
    static const dg::DungeonInstance* Inst(uint32_t seq) { return gs().dungeonMgr->Find(seq); }
    static void Tick() { gs().DungeonTick(); }
    // Model admission without the portal (the character stays on this node, as on the instance host).
    static bool SeamEnter(uint32_t seq, int64_t c)
    {
        const uint64_t t = gs().dungeonNextTicket++;
        return gs().dungeonMgr->IssueTicket(seq, (uint64_t)c, t) == dg::Status::Ok &&
            gs().dungeonMgr->Enter(seq, t, 1, (uint64_t)c) == dg::Status::Ok;
    }
    // The monster death path (GM-spawned monster: OnMonsterKilled -> BroadcastMonsterDie with the killer).
    static bool KillSpawned(uint32_t sid, uint32_t type)
    {
        auto& mm = MonsterManager::GetInstance();
        PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(sid);
        if (!p) return false;
        const uint32_t wire = mm.SpawnExtra((MonsterType)type, p->x, p->y + 1.0f);
        if (!wire) return false;
        gs().gmSpawned.insert(wire);
        MonsterEntity* m = mm.GetMonster(wire);
        if (!m) return false;
        m->type = (MonsterType)type;  // the spawned wire may alias a restored monster id: force the tested type
        m->hp = 0;
        m->isAlive = false;
        gs().OnMonsterKilled(sid, *p, *m);
        return true;
    }
};
using P = GameServerTestPeer;

static PlayerEntity* Player(uint32_t sid) { return PlayerManager::GetInstance().GetPlayer(sid); }
template <typename T>
static void Fill(T& field, const char* s) { mmo::platform::CopyStr(field, s); }

static uint32_t Join(const char* user, uint32_t build, bool portal)
{
    const uint32_t sid = P::net().Connect(build);
    if (portal) P::net().GetSession(sid)->ingress = net::IngressSecurity::FrontendTlsAttested;
    C2S_Register reg{};
    Fill(reg.username, user);
    Fill(reg.password, "password1");
    P::net().Inject(sid, PacketType::C2S_Register, reg);
    P::Settle();
    C2S_Login login{};
    Fill(login.username, user);
    Fill(login.password, "password1");
    P::net().Inject(sid, PacketType::C2S_Login, login);
    P::Settle();
    if (portal) { C2S_PortalCapabilities cap{ PortalRules::Version }; P::net().Inject(sid, PacketType::C2S_PortalCapabilities, cap); }
    C2S_CreateCharacter cc{};
    Fill(cc.name, user);
    cc.characterClass = (uint8_t)CharacterClass::Warrior;
    P::net().Inject(sid, PacketType::C2S_CreateCharacter, cc);
    P::Settle();
    return sid;
}
static std::vector<uint8_t> EnterBody(uint32_t req, uint32_t tmpl, uint64_t party = 0)
{
    std::vector<uint8_t> b(24, 0);
    b[0] = 1; b[1] = DW::kFlagCreateIfNone; b[2] = 0;
    for (int i = 0; i < 4; ++i) { b[4 + i] = uint8_t(tmpl >> (8 * i)); b[8 + i] = uint8_t(req >> (8 * i)); }
    for (int i = 0; i < 8; ++i) b[12 + i] = uint8_t(party >> (8 * i));
    return b;
}
static uint32_t U32(const std::vector<char>& p, size_t at)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) v |= uint32_t(uint8_t(p[at + i])) << (8 * i);
    return v;
}
static uint16_t U16(const std::vector<char>& p, size_t at) { return uint16_t(uint8_t(p[at]) | uint8_t(p[at + 1]) << 8); }

struct Reply {
    bool got = false; uint16_t status = 0xffff; uint32_t seq = 0; uint8_t entriesLeft = 0; bool disconnected = false;
    int states = 0; uint8_t lastState = 0xff, lastEvent = 0xff; uint32_t stateSeq = 0, stateTemplate = 0;
};
static void Collect(Reply& r, uint32_t sid, size_t mark)
{
    for (auto& e : g_net.Since(mark)) {
        if (e.session != sid) continue;
        if (e.kind == NetEvent::Kind::Disconnect) r.disconnected = true;
        if (e.kind != NetEvent::Kind::Packet) continue;
        if ((uint16_t)e.type == DW::kResultOpcode && e.payload.size() == 24 && !r.got) {
            r.got = true;
            r.status = U16(e.payload, 2);
            r.seq = U32(e.payload, 4 + 4);
            r.entriesLeft = uint8_t(e.payload[17]);
        }
        if ((uint16_t)e.type == DW::kStateOpcode) {
            r.states++;
            if (e.payload.size() == 32) {
                r.lastState = uint8_t(e.payload[1]);
                r.lastEvent = uint8_t(e.payload[3]);
                r.stateSeq = U32(e.payload, 4);
                r.stateTemplate = U32(e.payload, 16);
            } else r.lastState = 0xfe;  // wrong size
        }
    }
}
static Reply Send(uint32_t sid, uint32_t req, uint32_t tmpl, uint64_t party = 0)
{
    g_dclock += 1000;
    const size_t mark = g_net.Mark();
    const auto body = EnterBody(req, tmpl, party);
    P::net().InjectRaw(sid, DW::kEnterOpcode, body.data(), body.size());
    P::Pump();  // the request only: StartPortal runs inside the handler (no persistence flush yet)
    Reply r;
    Collect(r, sid, mark);
    return r;
}
static uint32_t JoinOn(const char* user, bool portal = true)
{
    const uint32_t sid = Join(user, DungeonDevProfile::kClientBuild, portal);
    CFC::Body caps{};
    CFC::Encode(CFC::Declaration{ CFC::DungeonV1 }, caps);
    const std::vector<uint8_t> c(caps.begin(), caps.end());
    g_dclock += 1000;
    P::net().InjectRaw(sid, CFC::kOpcode, c.data(), c.size());
    P::Settle();
    return sid;
}
static int64_t CharOf(uint32_t sid) { return Player(sid) ? Player(sid)->characterDbId : 0; }
static pd::EntryCounterRow Row(int64_t ch, uint32_t tmpl)
{
    pd::EntryCounterRow row;
    bool found = false;
    if (P::Store().LoadCounter(pd::EntryCounterKey{ (uint64_t)ch, tmpl, 0, kDay }, row, found) != pd::DcStatus::Ok) row.entries = 9999;
    return row;
}
static void Place(uint32_t sid, float x, float y) { if (auto* p = Player(sid)) { p->x = x; p->y = y; } }
static void DropAll(std::initializer_list<uint32_t> sids)
{
    for (uint32_t s : sids) P::net().InjectDisconnect(s);
    P::Settle();
}
static void WriteFile(const std::string& path, const std::string& text) { std::ofstream f(path, std::ios::binary); f << text; }
static void RemoveDb(const std::string& db) { for (const char* s : { "", "-wal", "-shm" }) std::remove((db + s).c_str()); }
static uint32_t PartyOf2(uint32_t a, uint32_t b)
{
    auto& parties = P::Parties();
    parties.Create((mmo::core::party::CharId)CharOf(a));
    const auto inv = parties.Invite((mmo::core::party::CharId)CharOf(a), (mmo::core::party::CharId)CharOf(b), 1000);
    parties.Accept((mmo::core::party::CharId)CharOf(b), inv.inviteId, 1000);
    return parties.PartyOf((mmo::core::party::CharId)CharOf(a));
}
// 1001: transfer target + boss 1; 1002: quota 1 (normal is the wire difficulty 0); 1003: no `instance` row.
static const char* kCatalog =
    "enabled 1\ndifficulties normal hard\nquota normal 1\nquota hard 3\nquota hell 1\nquota bossrush 1\n"
    "dungeon 1001 1\ndungeon 1002 1\ndungeon 1003 1\ninstance 1001 1 2 7 8 1\ninstance 1002 1 2 7 8 1\n";
static const char* kPortalTable = "portal 1 1 40.2 39 42 41 -> 1 2 1 5 6\n";

// ---- 1. transfer: an admitted party is moved into the Open instance and receives 1064 ----
static void Transfer(const std::string& dir, const std::string& catalog, const std::string& portals)
{
    const std::string db = dir + "/dxfer_t.db";
    RemoveDb(db);
    if (!P::Start(db, catalog, portals, true)) { CHECK(false); return; }
    const uint32_t a = JoinOn("dxlead"), b = JoinOn("dxmemb");
    const uint32_t pid = PartyOf2(a, b);
    CHECK(pid != 0);
    const Reply r0 = Send(a, 1, 1001, pid);
    CHECK(r0.got && r0.status == (uint16_t)DW::Status::Pending && r0.seq != 0);
    const uint32_t seq = r0.seq;
    CHECK(P::Ready(seq) == dg::Status::Ok);
    const uint64_t started = P::PortalsStarted();
    const Reply ra = Send(a, 2, 1001, pid);
    CHECK(ra.got && ra.status == (uint16_t)DW::Status::Ok && ra.seq == seq);
    CHECK(ra.states >= 1 && ra.lastState == 1 /*Open*/ && ra.lastEvent == (uint8_t)DungeonReq::Event::Entered &&
          ra.stateSeq == seq && ra.stateTemplate == 1001);
    const Reply rb = Send(b, 1, 1001, pid);
    CHECK(rb.got && rb.status == (uint16_t)DW::Status::Ok && rb.seq == seq && rb.states >= 1 && rb.lastState == 1 &&
          (rb.lastEvent == (uint8_t)DungeonReq::Event::Entered || rb.lastEvent == (uint8_t)DungeonReq::Event::Snapshot));
    CHECK(P::PortalsStarted() == started + 2 && P::XStats().started == 2);
    const dg::DungeonInstance* in = P::Inst(seq);
    CHECK(in && in->memberCount == 2 && in->FindMember((uint64_t)CharOf(a)) >= 0 && in->FindMember((uint64_t)CharOf(b)) >= 0);
    CHECK(P::Unwired() == 0);
    // a dungeon without an `instance` row stays fail closed
    const uint32_t c = JoinOn("dxnotgt");
    const Reply rc0 = Send(c, 1, 1003);
    CHECK(rc0.got && rc0.status == (uint16_t)DW::Status::Pending);
    CHECK(P::Ready(rc0.seq) == dg::Status::Ok);
    const Reply rc = Send(c, 2, 1003);
    CHECK(rc.got && rc.status == (uint16_t)DW::Status::ServerBusy && P::XStats().noTarget == 1);
    // a session without the portal capability: transfer not started -> admission undone, 1064 Returned
    const uint32_t d = JoinOn("dxnocap", false);
    const Reply rd0 = Send(d, 1, 1001);
    CHECK(P::Ready(rd0.seq) == dg::Status::Ok);
    const Reply rd = Send(d, 2, 1001);
    CHECK(rd.got && rd.status == (uint16_t)DW::Status::Ok && rd.lastEvent == (uint8_t)DungeonReq::Event::Returned);
    CHECK(P::XStats().refused == 1 && P::Inst(rd0.seq) && P::Inst(rd0.seq)->memberCount == 0);
    DropAll({ a, b, c, d });
    P::Shutdown();
    RemoveDb(db);
}

// ---- 2. persisted quota: exhausted is refused, and still refused after a restart ----
static void Quota(const std::string& dir, const std::string& catalog, const std::string& portals)
{
    const std::string db = dir + "/dxfer_q.db";
    RemoveDb(db);
    if (!P::Start(db, catalog, portals, true)) { CHECK(false); return; }
    const uint32_t a = JoinOn("dxquota");
    const int64_t ca = CharOf(a);
    const Reply r1 = Send(a, 1, 1002);
    CHECK(r1.got && r1.status == (uint16_t)DW::Status::Pending && r1.entriesLeft == 1);
    CHECK(Row(ca, 1002).entries == 1);
    g_dclock += 20000;  // allocation deadline passes: Failed, the slot is freed (no active instance)
    P::Tick();
    CHECK(P::Inst(r1.seq) == nullptr);
    const Reply r2 = Send(a, 2, 1002);
    CHECK(r2.got && r2.status == (uint16_t)DW::Status::DailyLimit && r2.entriesLeft == 0);
    CHECK(P::CStats().quotaRefused == 1 && Row(ca, 1002).entries == 1);
    DropAll({ a });
    P::Shutdown();
    if (!P::Start(db, catalog, portals, true)) { CHECK(false); return; }  // the in-memory model starts empty
    // the same account logs back in (login loads its character): a new session, same character
    const uint32_t s2 = P::net().Connect(DungeonDevProfile::kClientBuild);
    C2S_Login login{};
    Fill(login.username, "dxquota");
    Fill(login.password, "password1");
    P::net().Inject(s2, PacketType::C2S_Login, login);
    P::Settle();
    C2S_CreateCharacter cc{};
    Fill(cc.name, "dxquota");
    cc.characterClass = (uint8_t)CharacterClass::Warrior;
    P::net().Inject(s2, PacketType::C2S_CreateCharacter, cc);
    P::Settle();
    CFC::Body caps{};
    CFC::Encode(CFC::Declaration{ CFC::DungeonV1 }, caps);
    P::net().InjectRaw(s2, CFC::kOpcode, caps.data(), caps.size());
    P::Settle();
    CHECK(CharOf(s2) == ca);
    const Reply r3 = Send(s2, 1, 1002);
    CHECK(r3.got && r3.status == (uint16_t)DW::Status::DailyLimit && r3.entriesLeft == 0);
    CHECK(Row(ca, 1002).entries == 1);
    DropAll({ s2 });
    P::Shutdown();
    RemoveDb(db);
}

// ---- 3. boss kill: clears + Complete; members present return to the entrance. Expire also returns. ----
static void Clears(const std::string& dir, const std::string& catalog, const std::string& portals)
{
    const std::string db = dir + "/dxfer_c.db";
    RemoveDb(db);
    if (!P::Start(db, catalog, portals, true)) { CHECK(false); return; }
    const uint32_t a = JoinOn("dxkill"), b = JoinOn("dxkmem");
    const uint32_t pid = PartyOf2(a, b);
    const Reply r0 = Send(a, 1, 1001, pid);
    const uint32_t seq = r0.seq;
    CHECK(r0.status == (uint16_t)DW::Status::Pending && P::Ready(seq) == dg::Status::Ok);
    CHECK(P::SeamEnter(seq, CharOf(a)) && P::SeamEnter(seq, CharOf(b)));
    const uint64_t started = P::PortalsStarted();
    // a non-boss death changes nothing
    CHECK(P::KillSpawned(a, kBoss + 1));
    CHECK(P::Inst(seq)->clearedAt == 0 && Row(CharOf(a), 1001).clears == 0);
    const size_t mark = g_net.Mark();
    CHECK(P::KillSpawned(a, kBoss));
    Reply ka, kb;
    Collect(ka, a, mark);
    Collect(kb, b, mark);
    const dg::DungeonInstance* in = P::Inst(seq);
    CHECK(in && in->clearedAt > 0 && P::XStats().bossKills == 1);
    CHECK(Row(CharOf(a), 1001).clears == 1 && Row(CharOf(b), 1001).clears == 1 && P::XStats().clears == 2);
    CHECK(ka.states >= 2 && kb.states >= 2 && ka.lastEvent == (uint8_t)DungeonReq::Event::Returned);  // Snapshot/Cleared + Returned
    CHECK(P::XStats().returnsStarted == 2 && P::PortalsStarted() == started + 2 && in->memberCount == 0);
    // Expire: lifetime passes while a member is inside -> returned on the tick
    const uint32_t c = JoinOn("dxexpire");
    const Reply rc = Send(c, 1, 1001);
    CHECK(rc.status == (uint16_t)DW::Status::Pending && P::Ready(rc.seq) == dg::Status::Ok && P::SeamEnter(rc.seq, CharOf(c)));
    g_dclock += 3 * 60 * 60 * 1000LL;
    P::Tick();
    CHECK(P::XStats().returnsStarted == 3 && (!P::Inst(rc.seq) || P::Inst(rc.seq)->memberCount == 0));
    DropAll({ a, b, c });
    P::Shutdown();
    RemoveDb(db);
}

// ---- 4. profile OFF: Open still answers ServerBusy, no transfer, no clear hook ----
static void ProfileOff(const std::string& dir, const std::string& catalog, const std::string& portals)
{
    const std::string db = dir + "/dxfer_off.db";
    RemoveDb(db);
    if (!P::Start(db, catalog, portals, false)) { CHECK(false); return; }
    P::ProfileAllows() = true;
    const uint32_t a = Join("dxoff", ClientReleaseRules::kClientBuildId, true);
    CHECK(P::DirectCaps(a, CFC::DungeonV1));
    const Reply r0 = Send(a, 1, 1001);
    CHECK(r0.got && r0.status == (uint16_t)DW::Status::Pending && P::Ready(r0.seq) == dg::Status::Ok);
    const uint64_t started = P::PortalsStarted();
    const Reply r1 = Send(a, 2, 1001);
    CHECK(r1.got && r1.status == (uint16_t)DW::Status::ServerBusy && P::Unwired() == 1 && r1.states == 0);
    CHECK(P::PortalsStarted() == started && P::XStats().started == 0);
    CHECK(P::SeamEnter(r0.seq, CharOf(a)) && P::KillSpawned(a, kBoss));
    CHECK(P::Inst(r0.seq)->clearedAt == 0 && P::XStats().bossKills == 0);
    P::Tick();
    CHECK(P::XStats().returnsStarted == 0 && P::Inst(r0.seq)->memberCount == 1);
    P::ProfileAllows() = false;
    DropAll({ a });
    P::Shutdown();
    RemoveDb(db);
}

int main(int argc, char** argv)
{
    if (argc < 2) { std::printf("usage: gameserver_dungeon_xfer_tests <scratch dir>\n"); return 2; }
    std::setvbuf(stdout, nullptr, _IONBF, 0);
#if defined(DXFER_MUTANT_NO_TRANSFER)
    const std::string dir = std::string(argv[1]) + "/dxfer_m1";
#elif defined(DXFER_MUTANT_NO_QUOTA_READ)
    const std::string dir = std::string(argv[1]) + "/dxfer_m2";
#elif defined(DXFER_MUTANT_NO_CLEAR)
    const std::string dir = std::string(argv[1]) + "/dxfer_m3";
#else
    const std::string dir = std::string(argv[1]) + "/dxfer";
#endif
    std::filesystem::create_directories(dir);
    const std::string catalog = dir + "/catalog.txt", portals = dir + "/portals.txt";
    WriteFile(catalog, kCatalog);
    WriteFile(portals, kPortalTable);
    ProfileOff(dir, catalog, portals);
    Transfer(dir, catalog, portals);
    Quota(dir, catalog, portals);
    Clears(dir, catalog, portals);
    std::remove(catalog.c_str());
    std::remove(portals.c_str());
    std::printf("gameserver_dungeon_xfer_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
