// dgs lane (2026-12-30): dungeon V1 server wiring in the real GameServer (owner: Claude). Wire stays OFF.
// Usage: gameserver_dungeon_tests <scratch dir>
// Proves: --dungeon-catalog failure refuses startup with code 2 (before any store), unset / "enabled 0" = OFF;
// golden bytes (dungeon-wire.md rev4 §8); OFF, production profile (no framer admits 56-58) and missing caps55
// DungeonV1 bit behave exactly like an unknown opcode; Enter -> 1063 (Pending, replay, RequestIdReused, stale drop,
// ContextChanged, BadRequest, DifficultyDisabled, PartyHasInstance, NotAtEntrance, ServerBusy for the unwired
// transfer); the Open transition queues Opened in the same step; 1064 delivery serials per (context x seq) and their
// restart on a new context; context retire on transfer / disconnect drops observers; an enqueue failure closes the
// connection; deadline -> Failed outcome; 1065 Complete carries exactly the catalog key set.
// The dispatch is reached through the test seam flag dungeonTestProfileAllows (no profile admits 56-58 yet).
// Mutants (WILL_FAIL): DGS_MUTANT_NO_CAPS_GATE, _NO_TRANSFER_RETIRE, _COMPLETE_SKIPS_UNTOUCHED, _OPEN_KEEPS_OBSERVER.
// Lane dadmit: the real DevelopmentDungeonV1 profile (seam OFF): exact (1,4) Hello, framer 55/5 + 56/24 only, real
// C2S 55 latch, entrance ZONE (catalog x y r) -> Pending / ServerBusy (Open, transfer unwired) / NotAtEntrance,
// wrong size rejected (framer Invalid, dispatcher unknown path), profile OFF = unknown-opcode path byte-identical.
// Mutant (WILL_FAIL): DADMIT_MUTANT_NO_ZONE_CHECK (entrance zone ignored).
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
#include "../../Server/Network/DevFeatureIngress.h"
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
namespace DFP = DevelopmentFeatureProfile;
namespace CFC = ClientFeatureCapabilities;
namespace DW = DungeonWire;
namespace dg = mmo::world::dungeon;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); std::fflush(stdout); } } while (0)

static int64_t g_dclock = 1000000;  // dungeon model + observer clock (ms)

struct GameServerTestPeer {
    static GameServer& gs() { return GameServer::GetInstance(); }
    static NetworkManager& net() { return NetworkManager::GetInstance(); }
    static GameServer::Options Opts(const std::string& db, const std::string& catalog)
    {
        GameServer::Options o;
        o.allowUnpinnedCapsForTest = true;
        o.dbPath = db;
        o.kdfIterations = 1000;
        o.monsters = 2;
        o.seed = 11;
        o.nodeId = 1;
        o.bootId = 0x5a72;
        o.netDevFeaturesV1 = true;
        o.dungeonCatalogPath = catalog;
        return o;
    }
    static bool Start(const std::string& db, const std::string& catalog) { return gs().Initialize(Opts(db, catalog)); }
    static bool InitDungeonOnly(const std::string& catalog) { return gs().InitDungeon(Opts("unused.db", catalog)); }
    static void Settle(int rounds = 4)
    {
        for (int i = 0; i < rounds; i++) { gs().PumpIngress(); gs().persistence->Flush(); }
        gs().PumpIngress();
    }
    static void Shutdown() { gs().ShutdownGracefully(); }
    static bool& Enabled() { return gs().dungeonEnabled; }
    static bool& ProfileAllows() { return gs().dungeonTestProfileAllows; }
    static DungeonDevProfile::Profile& DungeonProfile() { return gs().dungeonProfile; }
    static bool CapsAllow(uint32_t sid, uint32_t f) { return gs().FeatureCapsAllows(sid, f); }
    static void Clock() { gs().dungeonClock = [] { return g_dclock; }; }
    static bool DirectCaps(uint32_t sid, uint32_t f)
    {
        CFC::Body b{};
        CFC::Encode(CFC::Declaration{ f }, b);
        return gs().LagCompOnFeatureCaps(sid, b.data(), b.size());
    }
    static bool HasCtx(uint32_t sid) { return gs().dungeonConns.count(sid) != 0; }
    static uint64_t CtxId(uint32_t sid) { auto it = gs().dungeonConns.find(sid); return it == gs().dungeonConns.end() ? 0 : it->second.ctxId; }
    static uint32_t High(uint32_t sid) { auto it = gs().dungeonConns.find(sid); return it == gs().dungeonConns.end() ? 0 : it->second.ctx->HighWater(); }
    static bool Observing(uint64_t ctx, uint32_t seq) { return gs().dungeonObservers.IsRegistered(ctx, seq); }
    static size_t Observers() { return gs().dungeonObservers.Size(); }
    static dg::Status Ready(uint32_t seq) { return gs().DungeonInstanceReady(seq); }
    static void Tick() { gs().DungeonTick(); }
    static void EpisodeEnd(uint32_t sid) { gs().DungeonEpisodeEnd(sid); }
    static void Reopen(uint32_t sid) { gs().DungeonContextOpen(net().GetSession(sid)); }
    static const dg::DungeonInstance* Inst(uint32_t seq) { return gs().dungeonMgr->Find(seq); }
    static dg::Status AdmitDirect(uint32_t seq, int64_t ch, uint64_t ticket)  // stands in for the unwired transfer
    {
        const auto s = gs().dungeonMgr->IssueTicket(seq, (uint64_t)ch, ticket);
        if (s != dg::Status::Ok) return s;
        return gs().dungeonMgr->Enter(seq, ticket, 1, (uint64_t)ch);
    }
    static DW::Bytes Complete(int64_t ch, uint32_t req) { return gs().DungeonLockoutsComplete(ch, req); }
    static const dg::DungeonCatalog& Catalog() { return gs().dungeonCatalog; }
    static dg::DungeonCatalog& CatalogMut() { return gs().dungeonCatalog; }
    static const GameServer::DungeonStats& Stats() { return gs().dungeonStats; }
};
using P = GameServerTestPeer;

static PlayerEntity* Player(uint32_t sid) { return PlayerManager::GetInstance().GetPlayer(sid); }
template <typename T>
static void Fill(T& field, const char* s) { mmo::platform::CopyStr(field, s); }

static uint32_t Join(const char* user, uint32_t build = DFP::kClientBuild)
{
    const uint32_t sid = P::net().Connect(build);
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
    C2S_CreateCharacter cc{};
    Fill(cc.name, user);
    cc.characterClass = (uint8_t)CharacterClass::Warrior;
    P::net().Inject(sid, PacketType::C2S_CreateCharacter, cc);
    P::Settle();
    return sid;
}

static std::vector<uint8_t> EnterBody(uint32_t req, uint32_t tmpl, uint8_t diff = 0, uint8_t flags = DW::kFlagCreateIfNone,
                                      uint64_t party = 0, uint32_t gen = 0)
{
    std::vector<uint8_t> b(24, 0);
    b[0] = 1; b[1] = flags; b[2] = diff;
    for (int i = 0; i < 4; ++i) { b[4 + i] = uint8_t(tmpl >> (8 * i)); b[8 + i] = uint8_t(req >> (8 * i)); b[20 + i] = uint8_t(gen >> (8 * i)); }
    for (int i = 0; i < 8; ++i) b[12 + i] = uint8_t(party >> (8 * i));
    return b;
}
static std::vector<uint8_t> SeqBody(uint32_t req, uint32_t seq)
{
    std::vector<uint8_t> b(12, 0);
    b[0] = 1;
    for (int i = 0; i < 4; ++i) { b[4 + i] = uint8_t(seq >> (8 * i)); b[8 + i] = uint8_t(req >> (8 * i)); }
    return b;
}
static uint32_t U32(const std::vector<char>& p, size_t at)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) v |= uint32_t(uint8_t(p[at + i])) << (8 * i);
    return v;
}
static uint16_t U16(const std::vector<char>& p, size_t at) { return uint16_t(uint8_t(p[at]) | uint8_t(p[at + 1]) << 8); }

struct Ev { int kind; uint16_t type; std::vector<char> payload; };
static std::vector<Ev> Send(uint32_t sid, uint16_t op, const std::vector<uint8_t>& body)
{
    const size_t mark = g_net.Mark();
    P::net().InjectRaw(sid, op, body.data(), body.size());
    P::Settle();
    std::vector<Ev> out;
    for (auto& e : g_net.Since(mark))
        if (e.session == sid || e.kind != NetEvent::Kind::Packet) out.push_back({ (int)e.kind, (uint16_t)e.type, e.payload });
    return out;
}
static std::vector<Ev> Since(size_t mark, uint32_t sid)
{
    std::vector<Ev> out;
    for (auto& e : g_net.Since(mark))
        if (e.session == sid) out.push_back({ (int)e.kind, (uint16_t)e.type, e.payload });
    return out;
}
static bool SameEvents(const std::vector<Ev>& a, const std::vector<Ev>& b)
{
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (a[i].kind != b[i].kind || a[i].type != b[i].type || a[i].payload != b[i].payload) return false;
    return true;
}
static const Ev* FindType(const std::vector<Ev>& v, uint16_t type, size_t nth = 0)
{
    for (const Ev& e : v)
        if (e.kind == (int)NetEvent::Kind::Packet && e.type == type && nth-- == 0) return &e;
    return nullptr;
}
static size_t CountType(const std::vector<Ev>& v, uint16_t type)
{
    size_t n = 0;
    for (const Ev& e : v) if (e.kind == (int)NetEvent::Kind::Packet && e.type == type) ++n;
    return n;
}
static bool Disconnected(const std::vector<Ev>& v)
{
    for (const Ev& e : v) if (e.kind == (int)NetEvent::Kind::Disconnect) return true;
    return false;
}

static void WriteFile(const std::string& path, const std::string& text) { std::ofstream f(path, std::ios::binary); f << text; }
static const char* kCatalog =
    "enabled 1\ndifficulties normal hard\nquota normal 0\nquota hard 3\nquota hell 1\nquota bossrush 1\n"
    "dungeon 1001 1\ndungeon 1002 1\n";

// ---- 1. startup: invalid catalog -> refused with code 2 (before any store); enabled 0 / unset -> OFF ----
static void StartupChecks(const std::string& dir)
{
    const std::string db = dir + "/gameserver_dungeon_bad.db";
    const std::string bad = dir + "/dungeon_bad.txt", unk = dir + "/dungeon_unknown_map.txt", off = dir + "/dungeon_off.txt";
    WriteFile(bad, "enabled 1\ndifficulties normal\nquota normal 255\nquota hard 3\nquota hell 1\nquota bossrush 1\ndungeon 1001 1\n");
    WriteFile(unk, "enabled 1\ndifficulties normal\nquota normal 0\nquota hard 3\nquota hell 1\nquota bossrush 1\ndungeon 1001 777\n");
    WriteFile(off, "enabled 0\ndifficulties normal\nquota normal 0\nquota hard 3\nquota hell 1\nquota bossrush 1\ndungeon 1001 1\n");
    CHECK(!P::Start(db, bad));
    CHECK(P::gs().StartupFailureCode() == 2);
    CHECK(!P::Start(db, unk));  // entrance map not among the loaded maps (this map + portal maps)
    CHECK(P::gs().StartupFailureCode() == 2);
    CHECK(!P::Start(db, dir + "/no-such-dungeon-catalog.txt"));
    CHECK(P::gs().StartupFailureCode() == 2);
    CHECK(!std::filesystem::exists(db));
    CHECK(P::InitDungeonOnly(off) && !P::Enabled());
    CHECK(P::InitDungeonOnly("") && !P::Enabled());
    for (const auto& f : { bad, unk, off }) std::remove(f.c_str());
}

// ---- golden bytes from dungeon-wire.md §8 ----
static void Golden()
{
    DW::Result r;
    r.op = 1; r.status = DW::Status::Ok; r.requestId = 7; r.instanceSeq = 5; r.templateMap = 0x1001; r.difficulty = 1; r.entriesLeft = 2;
    const DW::Bytes g1063{ 1, 1, 0, 0, 7, 0, 0, 0, 5, 0, 0, 0, 0x01, 0x10, 0, 0, 1, 2, 0, 0, 0, 0, 0, 0 };
    CHECK(DW::EncodeResult(r) == g1063);
    DW::State s;
    s.state = 1; s.instanceSeq = 5; s.deliverySerial = 1; s.sourceRevision = 12; s.templateMap = 0x1001; s.difficulty = 1; s.memberCount = 2;
    const DW::Bytes g1064{ 1, 1, 0, 0, 5, 0, 0, 0, 1, 0, 0, 0, 0x0c, 0, 0, 0, 0x01, 0x10, 0, 0, 1, 2, 0, 0,
                           0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    CHECK(DW::EncodeState(s) == g1064);
    const DW::Bytes gErr{ 1, 0, 1, 0, 0x01, 0x01, 0, 0, 9, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    CHECK(DW::EncodeLockoutsError(9, DW::Status::BadRequest) == gErr);
    DW::Lockouts push;
    push.snapshotVersion = 42; push.periodEndsInMs = 3600000; push.rows.push_back({ 0x1001, 1, 2, 5 });
    const DW::Bytes gPush{ 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x2a, 0, 0, 0, 0x80, 0xee, 0x36, 0, 0x01, 0x10, 0, 0, 1, 2, 0, 0, 5, 0, 0, 0 };
    CHECK(DW::EncodeLockouts(push) == gPush);
    DW::Lockouts big;
    big.snapshotVersion = 1;
    big.rows.resize(16);
    CHECK(DW::EncodeLockouts(big).size() == DW::kLockoutsMax);
    big.rows.resize(17);
    CHECK(DW::EncodeLockouts(big).empty());
    CHECK(DW::Countdown(-5) == 0 && DW::Countdown(0x1FFFFFFFFLL) == 0xFFFFFFFEu);
}

// ---- 2. OFF / production profile / caps missing: exactly the unknown-opcode path ----
static void GatesDrop()
{
    const uint32_t a = Join("dgsgate");
    CHECK(Player(a) && P::HasCtx(a));
    const std::vector<uint8_t> twelve(12, 1), enter = EnterBody(1, 1001);
    const auto unknown = Send(a, 9999, twelve);
    CHECK(P::DirectCaps(a, CFC::DungeonV1));
    // production: no framer profile admits 56-58 (flag off) -> unknown path even with catalog ON + caps
    P::ProfileAllows() = false;
    CHECK(SameEvents(unknown, Send(a, DW::kEnterOpcode, enter)));
    CHECK(SameEvents(unknown, Send(a, DW::kResetOpcode, SeqBody(2, 1))));
    CHECK(SameEvents(unknown, Send(a, DW::kLeaveOpcode, SeqBody(3, 1))));
    CHECK(P::High(a) == 0);
    // OFF (catalog unset / enabled 0): unknown path even with the profile + caps
    P::ProfileAllows() = true;
    P::Enabled() = false;
    CHECK(SameEvents(unknown, Send(a, DW::kEnterOpcode, enter)));
    CHECK(P::High(a) == 0);
    P::Enabled() = true;
    // caps bit missing: undeclared, then RTT-only declaration
    const uint32_t b = Join("dgsnocaps");
    CHECK(SameEvents(unknown, Send(b, DW::kEnterOpcode, enter)));
    CHECK(P::DirectCaps(b, CFC::ServerProbeRtt));
    CHECK(SameEvents(unknown, Send(b, DW::kEnterOpcode, enter)));
    CHECK(P::High(b) == 0 && P::Observers() == 0);
    for (uint32_t sid : { a, b }) P::net().InjectDisconnect(sid);
    P::Settle();
    CHECK(!P::HasCtx(a) && !P::HasCtx(b));
}

static uint32_t JoinDungeon(const char* user)
{
    const uint32_t sid = Join(user);
    CHECK(P::DirectCaps(sid, CFC::DungeonV1));
    return sid;
}
static const Ev* Result1063(const std::vector<Ev>& v) { return FindType(v, DW::kResultOpcode); }

// ---- 3. request -> 1063 (Pending, replay, reused, errors) + Opened in the SAME step as the Open transition ----
static uint32_t RequestTo1063()
{
    const uint32_t a = JoinDungeon("dgsreq");
    const uint64_t ctx = P::CtxId(a);
    const auto body = EnterBody(10, 1001);
    const auto first = Send(a, DW::kEnterOpcode, body);
    const Ev* r = Result1063(first);
    CHECK(r && r->payload.size() == 24);
    uint32_t seq = 0;
    if (r && r->payload.size() == 24) {
        CHECK(r->payload[0] == 1 && r->payload[1] == 1 && U16(r->payload, 2) == 0x100 && U32(r->payload, 4) == 10);
        seq = U32(r->payload, 8);
        CHECK(seq >= 1 && U32(r->payload, 12) == 1001 && r->payload[16] == 0 && uint8_t(r->payload[17]) == 255);
        CHECK(U16(r->payload, 18) == 0 && U32(r->payload, 20) == 0);
    }
    CHECK(P::Observing(ctx, seq) && P::High(a) == 10);
    // same id + body: byte-identical replay, no new instance
    const auto again = Send(a, DW::kEnterOpcode, body);
    CHECK(r && Result1063(again) && Result1063(again)->payload == r->payload && CountType(again, DW::kResultOpcode) == 1);
    // same id, other body: RequestIdReused (not cached)
    const auto reusedEvents = Send(a, DW::kEnterOpcode, EnterBody(10, 1002));  // keep the events alive: reused points into them
    const Ev* reused = Result1063(reusedEvents);
    CHECK(reused && U16(reused->payload, 2) == 0x102);
    // stale id: dropped
    CHECK(CountType(Send(a, DW::kEnterOpcode, EnterBody(9, 1001)), DW::kResultOpcode) == 0);
    g_dclock += 1000;  // rate window
    auto statusOf = [&](const std::vector<uint8_t>& b) {
        const auto v = Send(a, DW::kEnterOpcode, b);
        const Ev* e = Result1063(v);
        return e ? U16(e->payload, 2) : 0xffff;
    };
    CHECK(statusOf(EnterBody(11, 1001, 0, 1, 77, 0)) == 0x104);  // expected party mismatch -> ContextChanged
    CHECK(statusOf(EnterBody(12, 4242)) == 0x101);              // not in this entrance's catalog -> BadRequest
    CHECK(statusOf(EnterBody(13, 1001, 2)) == 6);               // Hell disabled -> DifficultyDisabled
    CHECK(statusOf(EnterBody(14, 1001, 4)) == 0x101);           // difficulty > 3 -> BadRequest
    g_dclock += 1000;
    CHECK(statusOf(EnterBody(15, 1002)) == 4);                  // active instance has another template -> PartyHasInstance
    {   // entrance on another map -> NotAtEntrance
        auto saved = P::CatalogMut().dungeons;
        for (auto& d : P::CatalogMut().dungeons) d.entranceMap = 2;
        CHECK(statusOf(EnterBody(16, 1001)) == 0x105);
        P::CatalogMut().dungeons = saved;
    }
    CHECK(statusOf(EnterBody(17, 1001)) == 0x100);  // re-query while Allocating: Pending again (same seq)
    // version != 1 / requestId 0: silent drop
    auto v0 = EnterBody(18, 1001);
    v0[0] = 2;
    g_dclock += 1000;
    CHECK(CountType(Send(a, DW::kEnterOpcode, v0), DW::kResultOpcode) == 0);
    CHECK(CountType(Send(a, DW::kEnterOpcode, EnterBody(0, 1001)), DW::kResultOpcode) == 0);

    // Open transition: Opened (1064, serial 1) is queued within the SAME call, observer retired.
    const size_t mark = g_net.Mark();
    CHECK(P::Ready(seq) == dg::Status::Ok);
    const auto ev = Since(mark, a);
    const Ev* st = FindType(ev, DW::kStateOpcode);
    CHECK(st && st->payload.size() == 32);
    if (st && st->payload.size() == 32) {
        CHECK(st->payload[0] == 1 && st->payload[1] == 1 && st->payload[3] == 7);  // Open, event Opened
        CHECK(U32(st->payload, 4) == seq && U32(st->payload, 8) == 1 && U32(st->payload, 12) == 2);  // serial 1, rev 2
        CHECK(U32(st->payload, 16) == 1001 && st->payload[21] == 0);
        CHECK(U32(st->payload, 24) != 0xFFFFFFFFu && U32(st->payload, 24) <= 5u * 60000u);  // empty Open: idle bound
        CHECK(U32(st->payload, 28) == 0xFFFFFFFFu);
    }
    CHECK(!P::Observing(ctx, seq));
    P::Tick();
    CHECK(CountType(Since(mark, a), DW::kStateOpcode) == 1);  // exactly one outcome
    // Open: the transfer into the instance is not wired -> ServerBusy (fail-closed, retryAfter 1000)
    g_dclock += 1000;
    const auto busyEvents = Send(a, DW::kEnterOpcode, EnterBody(20, 1001));  // keep the events alive: busy points into them
    const Ev* busy = Result1063(busyEvents);
    CHECK(busy && U16(busy->payload, 2) == 17 && U32(busy->payload, 20) == 1000 && U32(busy->payload, 8) == seq);
    return a;
}

// ---- 4. delivery serials: per (context x seq) from 1, strictly increasing; a new context restarts at 1 ----
static void DeliverySerials(uint32_t a)
{
    g_dclock += 1000;
    const auto rEvents = Send(a, DW::kEnterOpcode, EnterBody(21, 1001));  // keep the events alive: r points into them
    const Ev* r = Result1063(rEvents);
    CHECK(r != nullptr);
    const uint32_t seq = r ? U32(r->payload, 8) : 0;
    CHECK(P::AdmitDirect(seq, Player(a)->characterDbId, 0xD6501) == dg::Status::Ok);  // stands in for the transfer
    std::vector<uint32_t> serials;
    for (uint32_t id = 22; id < 25; ++id) {
        g_dclock += 1000;
        const auto v = Send(a, DW::kEnterOpcode, EnterBody(id, 1001));
        const Ev* res = Result1063(v);
        const Ev* snap = FindType(v, DW::kStateOpcode);
        CHECK(res && U16(res->payload, 2) == 14);  // AlreadyInside
        CHECK(snap && snap->payload[3] == 0 && U32(snap->payload, 4) == seq);  // Snapshot
        if (snap) serials.push_back(U32(snap->payload, 8));
        if (snap) CHECK(U32(snap->payload, 12) == 2 && snap->payload[21] == 1);  // same sourceRevision, 1 member
    }
    CHECK(serials == (std::vector<uint32_t>{ 2, 3, 4 }));  // Opened was 1
    // replay of an AlreadyInside id: cached 1063 only, no extra Snapshot
    const auto rep = Send(a, DW::kEnterOpcode, EnterBody(24, 1001));
    CHECK(CountType(rep, DW::kResultOpcode) == 1 && CountType(rep, DW::kStateOpcode) == 0);
    // new context (world episode change) -> serial restarts at 1, request ids restart (H = 0)
    P::EpisodeEnd(a);
    P::Reopen(a);
    CHECK(P::High(a) == 0);
    g_dclock += 1000;
    const auto v = Send(a, DW::kEnterOpcode, EnterBody(1, 1001));
    const Ev* snap = FindType(v, DW::kStateOpcode);
    CHECK(snap && U32(snap->payload, 8) == 1);
    P::net().InjectDisconnect(a);
    P::Settle();
}

// ---- 5. context retire: transfer (episode end) and disconnect drop observers; late outcomes go nowhere;
//         enqueue failure closes the connection ----
static void ContextRetire()
{
    const uint32_t t = JoinDungeon("dgstransfer");
    const uint64_t ctx = P::CtxId(t);
    const auto rEvents = Send(t, DW::kEnterOpcode, EnterBody(1, 1001));  // keep the events alive: r points into them
    const Ev* r = Result1063(rEvents);
    const uint32_t seq = r ? U32(r->payload, 8) : 0;
    CHECK(r && U16(r->payload, 2) == 0x100 && P::Observing(ctx, seq));
    P::EpisodeEnd(t);  // portal freeze = world episode end
    CHECK(!P::HasCtx(t) && !P::Observing(ctx, seq));
    size_t mark = g_net.Mark();
    CHECK(P::Ready(seq) == dg::Status::Ok);
    CHECK(CountType(Since(mark, t), DW::kStateOpcode) == 0);  // late outcome: not sent to the old context
    // a frame with no live context (frozen/transfer) is never handled
    CHECK(CountType(Send(t, DW::kEnterOpcode, EnterBody(2, 1001)), DW::kResultOpcode) == 0);
    P::net().InjectDisconnect(t);
    P::Settle();

    // disconnect retires the context and its observer
    const uint32_t d = JoinDungeon("dgsdisc");
    const uint64_t dctx = P::CtxId(d);
    const auto rdEvents = Send(d, DW::kEnterOpcode, EnterBody(1, 1002));  // keep the events alive: rd points into them
    const Ev* rd = Result1063(rdEvents);
    const uint32_t dseq = rd ? U32(rd->payload, 8) : 0;
    CHECK(P::Observing(dctx, dseq));
    P::net().InjectDisconnect(d);
    P::Settle();
    CHECK(!P::HasCtx(d) && !P::Observing(dctx, dseq));

    // enqueue failure of the observer outcome -> context retired AND connection closed
    const uint32_t q = JoinDungeon("dgsqueue");
    const uint64_t qctx = P::CtxId(q);
    const auto rqEvents = Send(q, DW::kEnterOpcode, EnterBody(1, 1001));  // keep the events alive: rq points into them
    const Ev* rq = Result1063(rqEvents);
    const uint32_t qseq = rq ? U32(rq->payload, 8) : 0;
    CHECK(P::Observing(qctx, qseq));
    mark = g_net.Mark();
    g_tryQueueOk = false;
    CHECK(P::Ready(qseq) == dg::Status::Ok);
    g_tryQueueOk = true;
    CHECK(!P::HasCtx(q) && !P::Observing(qctx, qseq) && Disconnected(Since(mark, q)));
    P::Settle();

    // deadline: Allocating past 10 s -> Failed outcome (state 4) via Tick, exactly once
    const uint32_t f = JoinDungeon("dgsfail");
    const uint64_t fctx = P::CtxId(f);
    const auto rfEvents = Send(f, DW::kEnterOpcode, EnterBody(1, 1002));  // keep the events alive: rf points into them
    const Ev* rf = Result1063(rfEvents);
    const uint32_t fseq = rf ? U32(rf->payload, 8) : 0;
    mark = g_net.Mark();
    g_dclock += 10001;
    P::Tick();
    g_dclock += 2000;
    P::Tick();
    const auto fe = Since(mark, f);
    const Ev* fs = FindType(fe, DW::kStateOpcode);
    CHECK(CountType(fe, DW::kStateOpcode) == 1 && fs && fs->payload[1] == 4 && U32(fs->payload, 8) == 1);
    CHECK(!P::Observing(fctx, fseq));
    P::net().InjectDisconnect(f);
    P::Settle();
}

// ---- 6. 1065 Complete: exactly the catalog's fixed key set, in catalog order ----
static void LockoutsComplete()
{
    const auto& keys = P::Catalog().keys;
    CHECK(keys.size() == 4);
    const DW::Bytes b = P::Complete(4242, 77);
    CHECK(b.size() == DW::kLockoutsBase + DW::kLockoutsStride * keys.size());
    if (b.size() != DW::kLockoutsBase + DW::kLockoutsStride * keys.size()) return;
    CHECK(b[0] == 1 && b[1] == keys.size() && b[2] == 1 && b[3] == DW::kLockoutComplete);
    CHECK(b[4] == 0 && b[5] == 0 && b[6] == 0 && b[7] == 0);
    const std::vector<char> c(b.begin(), b.end());
    CHECK(U32(c, 8) == 77 && U32(c, 12) >= 1 && U32(c, 16) <= 24u * 3600u * 1000u);
    for (size_t i = 0; i < keys.size(); ++i) {
        const size_t at = 20 + 12 * i;
        CHECK(U32(c, at) == keys[i].templateMap);
        CHECK(b[at + 1 + 3] == uint8_t(keys[i].difficulty == dg::Difficulty::Hard ? 1 : 0));
        CHECK(b[at + 5] == (keys[i].difficulty == dg::Difficulty::Hard ? 3 : 255));
        CHECK(b[at + 6] == 0 && b[at + 7] == 0 && U32(c, at + 8) == 0);
    }
}

// ---- 7. lane dadmit: DevelopmentDungeonV1 profile, seam OFF ----
static PacketValidation::FrameStatus Frame(uint16_t op, uint32_t bodySize, DFP::Profile dev, DungeonDevProfile::Profile dp)
{
    PacketHeader h{};
    h.type = (PacketType)op;
    h.size = bodySize;
    std::vector<char> bytes(sizeof(PacketHeader) + bodySize, 0);
    std::memcpy(bytes.data(), &h, sizeof(h));
    PacketHeader out{};
    return mmo::net::InspectIngress(bytes.data(), bytes.size(), out, dev, dp);
}
static PacketValidation::FrameStatus Legacy(uint16_t op, uint32_t bodySize)
{
    PacketHeader h{};
    h.type = (PacketType)op;
    h.size = bodySize;
    std::vector<char> bytes(sizeof(PacketHeader) + bodySize, 0);
    std::memcpy(bytes.data(), &h, sizeof(h));
    PacketHeader out{};
    return PacketValidation::InspectClientPacket(bytes.data(), bytes.size(), out);
}
static void FramerProfile()
{
    using FS = PacketValidation::FrameStatus;
    constexpr auto OFF = DungeonDevProfile::Profile::Disabled, ON = DungeonDevProfile::Profile::DevelopmentDungeonV1;
    constexpr auto D0 = DFP::Profile::Disabled;
    // OFF: byte-identical legacy framing for 55/56/57
    for (uint16_t op : { uint16_t(55), uint16_t(56), uint16_t(57) })
        for (uint32_t n : { 5u, 12u, 23u, 24u, 25u }) CHECK(Frame(op, n, D0, OFF) == Legacy(op, n));
    CHECK(Legacy(56, 24) == FS::Invalid);  // release framing never admits 56
    // ON: exactly 56/24 and 55/5; any other size of those is Invalid; 57/58/59 unchanged (legacy)
    CHECK(Frame(56, 24, D0, ON) == FS::Ready);
    CHECK(Frame(55, 5, D0, ON) == FS::Ready);
    for (uint32_t n : { 0u, 12u, 23u, 25u, 0x7fffffffu }) CHECK(Frame(56, n, D0, ON) == FS::Invalid);
    for (uint32_t n : { 4u, 6u }) CHECK(Frame(55, n, D0, ON) == FS::Invalid);
    CHECK(Frame(57, 12, D0, ON) == Legacy(57, 12) && Frame(58, 12, D0, ON) == Legacy(58, 12));
    CHECK(Frame(59, 12, D0, ON) == Legacy(59, 12));
    // header-only 56/24: Incomplete (body awaited), never Ready
    {
        PacketHeader h{}; h.type = (PacketType)56; h.size = 24; PacketHeader out{};
        CHECK(mmo::net::InspectIngress((const char*)&h, sizeof(h), out, D0, ON) == FS::Incomplete);
    }
    CHECK(DungeonDevProfile::SessionAccepted(ON, 1, 4) && !DungeonDevProfile::SessionAccepted(ON, 1, 3) &&
          !DungeonDevProfile::SessionAccepted(ON, 1, 5) && !DungeonDevProfile::SessionAccepted(OFF, 1, 4));
}
static void ProfileAdmission()
{
    P::ProfileAllows() = false;  // the test seam is OFF for this whole scenario
    const std::vector<uint8_t> twelve(12, 1);
    CFC::Body caps{};
    CFC::Encode(CFC::Declaration{ CFC::DungeonV1 }, caps);
    // (a) profile OFF: build-4 Hello refused (no world entry); a build-3 session with the caps bit: unknown path.
    P::DungeonProfile() = DungeonDevProfile::Profile::Disabled;
    const uint32_t off4 = Join("dadmitoff4", DungeonDevProfile::kClientBuild);
    CHECK(!Player(off4) || !Player(off4)->characterCreated);
    const uint32_t off3 = Join("dadmitoff3");
    CHECK(P::DirectCaps(off3, CFC::DungeonV1));
    g_dclock += 1000;
    CHECK(SameEvents(Send(off3, 9999, twelve), Send(off3, DW::kEnterOpcode, EnterBody(1, 1001))));
    CHECK(P::High(off3) == 0);
    // (b) profile ON
    P::DungeonProfile() = DungeonDevProfile::Profile::DevelopmentDungeonV1;
    const uint32_t a = Join("dadmiton", DungeonDevProfile::kClientBuild);
    CHECK(Player(a) && Player(a)->characterCreated && P::HasCtx(a));
    // build-3 session under the dungeon profile: 56 still the unknown path
    g_dclock += 1000;
    CHECK(SameEvents(Send(off3, 9999, twelve), Send(off3, DW::kEnterOpcode, EnterBody(2, 1001))));
    // 56 before any real C2S 55: caps undeclared -> unknown path
    const auto unknown = Send(a, 9999, twelve);
    CHECK(SameEvents(unknown, Send(a, DW::kEnterOpcode, EnterBody(1, 1001))));
    // real C2S 55 through the profile -> central latch
    Send(a, CFC::kOpcode, std::vector<uint8_t>(caps.begin(), caps.end()));
    CHECK(P::CapsAllow(a, CFC::DungeonV1));
    // wrong size at the dispatcher (23 / 25 B): unknown path, no 1063, nothing recorded
    g_dclock += 1000;
    const auto e23 = EnterBody(2, 1001);
    CHECK(SameEvents(unknown, Send(a, DW::kEnterOpcode, std::vector<uint8_t>(e23.begin(), e23.end() - 1))));
    auto e25 = EnterBody(2, 1001); e25.push_back(0);
    CHECK(SameEvents(unknown, Send(a, DW::kEnterOpcode, e25)));
    CHECK(P::High(a) == 0);
    // 57/58 are not in this profile
    CHECK(SameEvents(unknown, Send(a, DW::kResetOpcode, SeqBody(3, 1))));
    CHECK(SameEvents(unknown, Send(a, DW::kLeaveOpcode, SeqBody(3, 1))));
    // entrance zone around the player's authoritative position
    auto saved = P::CatalogMut().dungeons;
    const float px = Player(a) ? Player(a)->x : 0.f, py = Player(a) ? Player(a)->y : 0.f;
    for (auto& d : P::CatalogMut().dungeons) {
        d.hasZone = true; d.zoneX = (uint32_t)std::max(0.f, px); d.zoneY = (uint32_t)std::max(0.f, py); d.zoneRadius = 8;
    }
    auto statusOf = [&](const std::vector<uint8_t>& b) {
        g_dclock += 1000;
        const auto v = Send(a, DW::kEnterOpcode, b);
        const Ev* e = Result1063(v);
        return e ? U16(e->payload, 2) : 0xffff;
    };
    // outside the zone (same map): NotAtEntrance
    Player(a)->x = px + 40.f;
    CHECK(statusOf(EnterBody(4, 1001)) == 0x105);
    Player(a)->x = px;
    // context: expected party mismatch -> ContextChanged
    CHECK(statusOf(EnterBody(5, 1001, 0, 1, 99, 0)) == 0x104);
    // accepted at the entrance: Pending, then Open -> transfer unwired -> ServerBusy (fail-closed)
    g_dclock += 1000;
    const auto pend = Send(a, DW::kEnterOpcode, EnterBody(6, 1001));
    const Ev* pr = Result1063(pend);
    CHECK(pr && U16(pr->payload, 2) == 0x100);
    const uint32_t seq = pr ? U32(pr->payload, 8) : 0;
    CHECK(seq != 0 && P::Ready(seq) == dg::Status::Ok);
    g_dclock += 1000;
    const auto busyEv = Send(a, DW::kEnterOpcode, EnterBody(7, 1001));
    const Ev* busy = Result1063(busyEv);
    CHECK(busy && U16(busy->payload, 2) == 17 && U32(busy->payload, 8) == seq && U32(busy->payload, 20) == 1000);
    CHECK(!Disconnected(busyEv));
    P::CatalogMut().dungeons = saved;
    P::DungeonProfile() = DungeonDevProfile::Profile::Disabled;
    for (uint32_t sid : { off4, off3, a }) P::net().InjectDisconnect(sid);
    P::Settle();
}

static void CatalogZoneParse()
{
    const char* head = "enabled 1\ndifficulties normal\nquota normal 0\nquota hard 3\nquota hell 1\nquota bossrush 1\n";
    dg::DungeonCatalog c;
    CHECK(dg::LoadCatalogText(std::string(head) + "dungeon 1001 1 100 200 8\n", {}, c).ok());
    CHECK(c.dungeons.size() == 1 && c.dungeons[0].hasZone && c.dungeons[0].zoneX == 100 && c.dungeons[0].zoneRadius == 8);
    CHECK(c.dungeons[0].InEntranceZone(108.f, 200.f) && !c.dungeons[0].InEntranceZone(108.1f, 200.f));
    CHECK(!c.dungeons[0].InEntranceZone(std::nanf(""), 200.f));
    for (const char* bad : { "dungeon 1001 1 100 200 0\n", "dungeon 1001 1 100 200 1025\n", "dungeon 1001 1 65536 0 5\n",
                             "dungeon 1001 1 100 200\n", "dungeon 1001 1 -1 0 5\n" })
        CHECK(!dg::LoadCatalogText(std::string(head) + bad, {}, c).ok());
    CHECK(dg::LoadCatalogText(std::string(head) + "dungeon 1001 1\n", {}, c).ok() && !c.dungeons[0].hasZone);
}

int main(int argc, char** argv)
{
    if (argc < 2) { std::printf("usage: gameserver_dungeon_tests <scratch dir>\n"); return 2; }
    std::setvbuf(stdout, nullptr, _IONBF, 0);  // a crash must still leave the progress in the log
    const std::string dir = argv[1];
    std::string tag;
#if defined(DGS_MUTANT_NO_CAPS_GATE)
    tag = "_m1";
#elif defined(DGS_MUTANT_NO_TRANSFER_RETIRE)
    tag = "_m2";
#elif defined(DGS_MUTANT_COMPLETE_SKIPS_UNTOUCHED)
    tag = "_m3";
#elif defined(DGS_MUTANT_OPEN_KEEPS_OBSERVER)
    tag = "_m4";
#elif defined(DADMIT_MUTANT_NO_ZONE_CHECK)
    tag = "_m5";
#endif
    const std::string db = dir + "/gameserver_dungeon" + tag + ".db";
    const std::string catalog = dir + "/gameserver_dungeon" + tag + "_catalog.txt";
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    StartupChecks(dir);
    Golden();
    WriteFile(catalog, kCatalog);
    P::Clock();
    if (!P::Start(db, catalog)) { std::printf("FAIL: Initialize failed\n"); return 1; }
    CHECK(P::Enabled());
    P::Clock();
    P::ProfileAllows() = true;
    GatesDrop();
    const uint32_t a = RequestTo1063();
    DeliverySerials(a);
    ContextRetire();
    LockoutsComplete();
    FramerProfile();
    CatalogZoneParse();
    ProfileAdmission();
    P::Shutdown();
    std::remove(catalog.c_str());
    std::printf("gameserver_dungeon_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
