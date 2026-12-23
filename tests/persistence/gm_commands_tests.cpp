// GM chat commands (owner: Claude). Usage: gm_commands_tests <scratch dir>
// Real GameServer + SQLite with the in-process fake transport of the gameserver_* suites (copied: each test file is
// a standalone executable): permission, --gm-commands switch, audit, every command with edge cases, persistence,
// /hide on every observer path, GM state lifecycle, and the gm_accounts extension on SQLite.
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

#include <algorithm>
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
#ifndef _WIN32
#include <sys/wait.h>
#endif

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
#include "SqliteGameStore.h"
#include <sqlite3.h>

#include <deque>
#include <filesystem>
#include <set>
#include <unordered_set>

using namespace mmo;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); std::fflush(stdout); } } while (0)

static std::string g_db;

struct GameServerTestPeer {
    static GameServer& gs() { return GameServer::GetInstance(); }
    static NetworkManager& net() { return NetworkManager::GetInstance(); }
    static bool Start(const std::string& db)
    {
        GameServer::Options o;
        o.allowUnpinnedCapsForTest = true;
        o.dbPath = db;
        o.kdfIterations = 1000;
        o.monsters = 2;
        o.seed = 7;
        o.nodeId = 1;
        o.bootId = 0x5679;
        o.gmCommands = true;
        return gs().Initialize(o);
    }
    static void Pump() { gs().PumpIngress(); }
    static void Settle(int rounds = 4)
    {
        for (int i = 0; i < rounds; i++) { Pump(); gs().persistence->Flush(); }
        Pump();
    }
    static void Shutdown() { gs().ShutdownGracefully(); }
    static uint64_t SaveCalls() { return gs().testSaveCharacterCalls; }
    static void Place(uint32_t sid, float x, float y)
    {
        auto* p = PlayerManager::GetInstance().GetPlayer(sid);
        if (!p) return;
        p->x = x;
        p->y = y;
        const auto key = mmo::core::MakeKey(mmo::core::EntityKind::Player, sid);
        gs().aoi.Upsert(key, x, y);
        gs().interest.MarkDirty(key);
    }
    // A move as HandleMove records it (PlayerMove to observers at the next flush).
    static void MoveTo(uint32_t sid, float x, float y, uint8_t dir)
    {
        Place(sid, x, y);
        gs().movedThisTick[sid] = dir;
    }
    static void FlushWorld() { gs().FlushWorldSync(); }
    // H2: hand pending normal chat to the transport now, without running a world-sync tick (no AOI side effects).
    static void FlushChat() { gs().pendingNormalChat.FlushAll([](GameServer::PendingNormalChat::Entry&& e) { gs().SendPendingChat(std::move(e)); }); }
    static void MotionFlush() { gs().motionTick.Advance(); gs().FlushWorldSync(); }
    static void SetEnabled(bool on) { gs().gmCommandsEnabled = on; }
    static std::deque<std::string>& Audit() { return gs().gmAudit; }
    static void ResetRate(uint32_t sid) { gs().gmRate.erase(sid); }
    static mmo::core::gm::RateWindow& Rate(uint32_t sid) { return gs().gmRate[sid]; }
    static std::set<uint32_t>& Hidden() { return gs().gmHiddenSessions; }
    static bool FilterActive() { return gs().interest.VisibilityFilterActive(); }
    static bool Sees(uint32_t observer, uint32_t subject)
    {
        const auto* v = gs().interest.ViewOf(mmo::core::MakeKey(mmo::core::EntityKind::Player, observer));
        return v && std::binary_search(v->begin(), v->end(), mmo::core::MakeKey(mmo::core::EntityKind::Player, subject));
    }
    static void MonsterHit(uint32_t sid, int32_t dmg)
    {
        gs().OnMonsterHitPlayer(sid, *PlayerManager::GetInstance().GetPlayer(sid), dmg, mmo::platform::NowMs(),
                                1u);  // fixture monster id 1 (D-prep: id is recorded only)
    }
    static void Vitals(uint32_t sid, int64_t dHp, int64_t dMp)
    {
        gs().ChangeVitals(sid, *PlayerManager::GetInstance().GetPlayer(sid), dHp, dMp, mmo::core::vitals::HpSource::Potion);
    }
    static std::unordered_set<uint32_t>& Spawned() { return gs().gmSpawned; }
    static bool IsMotion(uint32_t sid) { return gs().IsMotion(sid); }
    static uint8_t PartyCreate(uint32_t sid)
    {
        auto* p = PlayerManager::GetInstance().GetPlayer(sid);
        C2S_PartyCreate r{};
        r.requestId = 1;
        S2C_PartyResult res{};
        GameServer::PartyEffects fx;
        uint32_t ni = 0;
        gs().RunPartyOp(sid, p->characterDbId, r, res, fx, ni, (int64_t)mmo::platform::NowMs());
        gs().ApplyPartyEffects(fx, ni, (int64_t)mmo::platform::NowMs());
        return res.result;
    }
    static uint8_t PartyAccept(uint32_t sid)
    {
        auto* p = PlayerManager::GetInstance().GetPlayer(sid);
        const auto* inv = gs().parties.InviteFor(p->characterDbId);
        if (!inv) return 255;
        C2S_PartyRespond r{};
        r.requestId = 3;
        r.inviteId = inv->inviteId;
        r.accept = 1;
        S2C_PartyResult res{};
        GameServer::PartyEffects fx;
        uint32_t ni = 0;
        gs().RunPartyOp(sid, p->characterDbId, r, res, fx, ni, (int64_t)mmo::platform::NowMs());
        gs().ApplyPartyEffects(fx, ni, (int64_t)mmo::platform::NowMs());
        return res.result;
    }
    static void PartyLeave(uint32_t sid)
    {
        auto* p = PlayerManager::GetInstance().GetPlayer(sid);
        C2S_PartyLeave r{};
        r.requestId = 4;
        r.expectedPartyId = gs().parties.PartyOf(p->characterDbId);
        S2C_PartyResult res{};
        GameServer::PartyEffects fx;
        uint32_t ni = 0;
        gs().RunPartyOp(sid, p->characterDbId, r, res, fx, ni, (int64_t)mmo::platform::NowMs());
        gs().ApplyPartyEffects(fx, ni, (int64_t)mmo::platform::NowMs());
    }
    static int64_t PartyLeader(uint32_t sid) { return gs().parties.Leader(PartyOf(sid)); }
    static uint8_t PartyInvite(uint32_t sid, uint32_t alias)
    {
        auto* p = PlayerManager::GetInstance().GetPlayer(sid);
        C2S_PartyInvite r{};
        r.requestId = 2;
        r.expectedPartyId = gs().parties.PartyOf(p->characterDbId);
        r.targetAlias = alias;
        S2C_PartyResult res{};
        GameServer::PartyEffects fx;
        uint32_t ni = 0;
        gs().RunPartyOp(sid, p->characterDbId, r, res, fx, ni, (int64_t)mmo::platform::NowMs());
        gs().ApplyPartyEffects(fx, ni, (int64_t)mmo::platform::NowMs());
        return res.result;
    }
    static uint32_t PartyOf(uint32_t sid) { return gs().parties.PartyOf(PlayerManager::GetInstance().GetPlayer(sid)->characterDbId); }
    static void SendToObservers(uint32_t subject)
    {
        S2C_DamageResult d{};
        d.attackerId = subject;
        d.targetId = 77;
        d.damage = 5;
        gs().SendToSubjectAndObservers(subject, PacketType::S2C_DamageResult, &d, sizeof(d));
    }
    static void MonsterDie(uint32_t wire, uint32_t killer) { gs().BroadcastMonsterDie(wire, killer, 0, 0); }
    static void ItemGone(uint32_t wire, uint32_t picker) { gs().SendItemGone(wire, picker); }
    // The two-arg Initialize shim: this fake has no bind support, so a non-empty bind must FAIL (never be ignored).
    static bool ListenerShim(const std::string& addr) { return GameServer::InitializeListener(net(), 0, addr); }
    static void SeeItem(uint32_t sid, uint32_t wire) { gs().itemViews[sid].seen.insert(wire); }
    static void GuildUpdate(uint32_t to, uint32_t gid, uint8_t action, uint32_t member)
    {
        gs().SendGuildMemberUpdate(to, gid, action, member, "x", (uint8_t)GuildRank::Member);
    }
    static void Leaderboard(uint32_t sid) { gs().HandleLeaderboard(net().GetSession(sid), nullptr, 0); }
};
using P = GameServerTestPeer;

static PlayerEntity* Player(uint32_t sid) { return PlayerManager::GetInstance().GetPlayer(sid); }

static std::vector<NetEvent> Of(const std::vector<NetEvent>& ev, uint32_t sid, PacketType t)
{
    std::vector<NetEvent> out;
    for (const auto& e : ev)
        if (e.kind == NetEvent::Kind::Packet && e.session == sid && e.type == t) out.push_back(e);
    return out;
}
static std::vector<NetEvent> AllOf(const std::vector<NetEvent>& ev, PacketType t)
{
    std::vector<NetEvent> out;
    for (const auto& e : ev)
        if (e.kind == NetEvent::Kind::Packet && e.type == t) out.push_back(e);
    return out;
}
template <typename T> static T As(const NetEvent& e) { T v{}; std::memcpy(&v, e.payload.data(), std::min(sizeof(T), e.payload.size())); return v; }

static int64_t AccountIdOf(const char* user)
{
    auto st = mmo::persist::SqliteGameStore::OpenUncappedForTest(g_db, 1000);
    if (!st) return 0;
    auto r = st.value()->VerifyLogin(user, "password1");
    return r ? r.value() : 0;
}
static void Grant(const char* user, int level)
{
    auto st = mmo::persist::SqliteGameStore::OpenUncappedForTest(g_db, 1000);
    CHECK(st.ok());
    if (!st) return;
    CHECK(st.value()->ProvisionGmExtension().ok());
    const int64_t id = AccountIdOf(user);
    CHECK(id > 0);
    CHECK(st.value()->SetGmLevel(id, level).ok());
}

// Register; optionally grant GM before the login (gm_level is read with the login); login; create.
static uint32_t Join(const char* user, const char* charName, int gmLevel = 0)
{
    const uint32_t sid = P::net().Connect();
    C2S_Register reg{};
    mmo::platform::CopyStr(reg.username, user);
    mmo::platform::CopyStr(reg.password, "password1");
    P::net().Inject(sid, PacketType::C2S_Register, reg);
    P::Settle();
    if (gmLevel) Grant(user, gmLevel);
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
static uint32_t Relogin(const char* user)
{
    const uint32_t sid = P::net().Connect();
    C2S_Login login{};
    mmo::platform::CopyStr(login.username, user);
    mmo::platform::CopyStr(login.password, "password1");
    P::net().Inject(sid, PacketType::C2S_Login, login);
    P::Settle();
    return sid;
}

struct Reply { std::string text; std::vector<NetEvent> events; size_t auditAdded = 0; std::string audit; };
// Sends one chat line and dispatches it; returns the sender's System reply (if any) and the events it caused.
static Reply Say(uint32_t sid, const char* text, bool resetRate = true)
{
    if (resetRate) P::ResetRate(sid);
    const size_t a0 = P::Audit().size();
    const bool full = a0 >= mmo::core::gm::kAuditKeep;
    const std::string last = a0 ? P::Audit().back() : std::string();
    C2S_Chat c{};
    c.channel = (uint8_t)ChatChannel::Normal;
    mmo::platform::CopyStr(c.message, text);
    const size_t mk = g_net.Mark();
    P::net().Inject(sid, PacketType::C2S_Chat, c);
    P::Pump();
    P::FlushChat();  // H2: release deferred normal chat (no world tick) so NothingRelayed stays meaningful
    Reply r;
    r.events = g_net.Since(mk);
    for (const auto& e : Of(r.events, sid, PacketType::S2C_ChatMessage)) {
        const auto m = As<S2C_ChatMessage>(e);
        if (m.channel == (uint8_t)ChatChannel::System && m.senderId == 0 && !std::strcmp(m.senderName, "[GM]")) r.text = m.message;
    }
    r.auditAdded = full ? (P::Audit().back() != last ? 1 : 0) : P::Audit().size() - a0;
    if (!P::Audit().empty()) r.audit = P::Audit().back();
    return r;
}
static bool Has(const std::string& s, const char* sub) { return s.find(sub) != std::string::npos; }
// Exactly one audit line naming the result, the command (sanitized) and the actor's account id.
static bool Audited(const Reply& r, const char* result, uint32_t sid)
{
    const auto* p = Player(sid);
    return r.auditAdded == 1 && Has(r.audit, (std::string("result=") + result).c_str()) &&
        (!p || Has(r.audit, ("account=" + std::to_string(p->accountDbId) + " ").c_str()));
}
// No chat message of any kind reached anyone except the sender.
static bool NothingRelayed(const Reply& r, uint32_t sender)
{
    for (const auto& e : AllOf(r.events, PacketType::S2C_ChatMessage))
        if (e.session != sender) return false;
    return true;
}

// ---------------------------------------------------------------------------------------------------------------
static void StoreTests(const std::string& dir)
{
    using mmo::persist::Error;
    const std::string db = dir + "/gm_store.db";
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    auto st = mmo::persist::SqliteGameStore::OpenUncappedForTest(db, 1000);
    CHECK(st.ok());
    if (!st) return;
    auto& s = *st.value();
    const int schema = s.SchemaVersion();
    auto acc = s.CreateAccount("gmstore", "password1");
    CHECK(acc.ok());
    const int64_t a = acc ? acc.value() : 0;
    // Open never creates the extension: absent -> everyone level 0, writes refused.
    auto count = [&](const char* name) {
        sqlite3_stmt* q = nullptr;
        sqlite3_prepare_v2(s.Db().Handle(), "SELECT count(*) FROM sqlite_master WHERE name = ?1", -1, &q, nullptr);
        sqlite3_bind_text(q, 1, name, -1, SQLITE_TRANSIENT);
        int64_t n = -1;
        if (sqlite3_step(q) == SQLITE_ROW) n = sqlite3_column_int64(q, 0);
        sqlite3_finalize(q);
        return n;
    };
    CHECK(count("gm_accounts") == 0 && count("gm_extension") == 0);
    CHECK(s.LoadGmLevel(a).ok() && s.LoadGmLevel(a).value() == 0);
    CHECK(s.SetGmLevel(a, 1).error() == Error::NotFound);
    CHECK(s.ProvisionGmExtension().ok());
    CHECK(s.ProvisionGmExtension().ok());  // idempotent
    CHECK(count("gm_accounts") == 1 && count("gm_extension") == 1);
    CHECK(s.SchemaVersion() == schema);   // the core schema version is untouched
    CHECK(s.LoadGmLevel(a).value() == 0);
    CHECK(s.SetGmLevel(a + 1000, 1).error() == Error::ForeignKey);
    CHECK(s.SetGmLevel(a, 3).error() == Error::InvalidInput);
    CHECK(s.SetGmLevel(a, -1).error() == Error::InvalidInput);
    CHECK(s.SetGmLevel(0, 1).error() == Error::InvalidInput);
    CHECK(s.SetGmLevel(a, 1).ok() && s.LoadGmLevel(a).value() == 1);
    CHECK(s.SetGmLevel(a, 2).ok() && s.LoadGmLevel(a).value() == 2);
    CHECK(s.SetGmLevel(a, 0).ok() && s.LoadGmLevel(a).value() == 0);  // revoke
    CHECK(s.SetGmLevel(a, 0).ok());                                     // revoke again: no row, still Ok
    CHECK(s.LoadGmLevel(-4).value() == 0);
    // Another extension version: provisioning refuses, reads fail closed.
    CHECK(s.SetGmLevel(a, 2).ok());
    sqlite3_exec(s.Db().Handle(), "UPDATE gm_extension SET version = 99", nullptr, nullptr, nullptr);
    CHECK(s.LoadGmLevel(a).value() == 0);
    CHECK(s.ProvisionGmExtension().error() == Error::InvalidInput);
    CHECK(s.SetGmLevel(a, 1).error() == Error::InvalidInput);
    // An out-of-range stored level (CHECK bypassed) reads as 0.
    sqlite3_exec(s.Db().Handle(), "UPDATE gm_extension SET version = 1", nullptr, nullptr, nullptr);
    CHECK(s.LoadGmLevel(a).value() == 2);
    // Reopen (a server restart) keeps the grant and creates nothing.
    st = mmo::persist::Result<std::unique_ptr<mmo::persist::SqliteGameStore>>(mmo::persist::Error::Io);
    auto again = mmo::persist::SqliteGameStore::OpenUncappedForTest(db, 1000);
    CHECK(again.ok() && again.value()->LoadGmLevel(a).value() == 2);
    // A brand-new database never has the extension.
    const std::string db2 = dir + "/gm_store_fresh.db";
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db2 + sfx).c_str());
    auto fresh = mmo::persist::SqliteGameStore::OpenUncappedForTest(db2, 1000);
    CHECK(fresh.ok());
    if (fresh) {
        sqlite3_stmt* q = nullptr;
        sqlite3_prepare_v2(fresh.value()->Db().Handle(), "SELECT count(*) FROM sqlite_master WHERE name LIKE 'gm_%'", -1, &q, nullptr);
        CHECK(sqlite3_step(q) == SQLITE_ROW && sqlite3_column_int64(q, 0) == 0);
        sqlite3_finalize(q);
    }
}

static void ParseTests()
{
    namespace gm = mmo::core::gm;
    uint64_t v = 0;
    CHECK(gm::ParseU64("0", 10, v) && v == 0);
    CHECK(!gm::ParseU64("11", 10, v));
    CHECK(!gm::ParseU64("-1", 10, v));
    CHECK(!gm::ParseU64("1e3", 10000, v));
    CHECK(!gm::ParseU64("99999999999999999999999", UINT64_MAX, v));
    CHECK(gm::ParseU64("18446744073709551615", UINT64_MAX, v) && v == UINT64_MAX);
    CHECK(!gm::ParseU64("18446744073709551616", UINT64_MAX, v));
    float f = 0;
    CHECK(gm::ParseFloat("12.5", f) && f == 12.5f);
    CHECK(!gm::ParseFloat("nan", f) && !gm::ParseFloat("inf", f) && !gm::ParseFloat("1e9", f) && !gm::ParseFloat("", f));
    CHECK(gm::ValidAnnounceText("Hello \xE4\xBD\xA0\xE5\xA5\xBD"));
    CHECK(!gm::ValidAnnounceText("bad\x01"));
    CHECK(!gm::ValidAnnounceText("\xC0\xAF"));          // overlong
    CHECK(!gm::ValidAnnounceText("\xED\xA0\x80"));      // surrogate
    CHECK(!gm::ValidAnnounceText("\xE4\xBD"));          // truncated
    CHECK(gm::Sanitize("a\"b\\c\n\xE4", 100) == "a?b?c??");
    gm::RateWindow w;
    for (uint32_t i = 0; i < gm::kRatePerWindow; i++) CHECK(w.Allow(1000));
    CHECK(!w.Allow(1500));
    CHECK(w.Allow(2000));
}

static void Run()
{
    const uint32_t alice = Join("gm_alice", "Alice");          // normal player
    const uint32_t bob = Join("gm_bob", "Bob", 1);             // GM level 1
    const uint32_t carol = Join("gm_carol", "Carol", 2);       // GM level 2
    const uint32_t eve = Join("gm_eve", "Eve");                // normal observer
    const uint32_t gina = Join("gm_gina", "Gina");             // normal bystander (unchanged bytes)
    const uint32_t frank = Join("gm_frank", "Frank");          // kicked
    const uint32_t mona = Join("gm_mona", "Mona");             // normal Motion v1 observer
    for (uint32_t s : { alice, bob, carol, eve, gina, frank, mona }) CHECK(Player(s) && Player(s)->characterCreated);
    if (!Player(bob) || !Player(carol) || !Player(alice)) return;
    CHECK(Player(alice)->gmLevel == 0 && Player(bob)->gmLevel == 1 && Player(carol)->gmLevel == 2);

    // ---- non-GM: refused, nothing relayed, audited ----
    {
        auto r = Say(alice, "/god on");
        CHECK(r.text == "Unknown command");
        CHECK(!Player(alice)->gmGod);
        CHECK(NothingRelayed(r, alice));
        CHECK(Audited(r, "refused:not-gm", alice));
        CHECK(Has(r.audit, "cmd=\"/god on\"") && Has(r.audit, "name=Alice"));
        auto r2 = Say(alice, "/money 5");
        CHECK(r2.text == "Unknown command" && Player(alice)->gold == 0 && NothingRelayed(r2, alice));
        // A normal message is still a normal message.
        C2S_Chat c{};
        c.channel = (uint8_t)ChatChannel::Normal;
        mmo::platform::CopyStr(c.message, "hello all");
        const size_t mk = g_net.Mark();
        P::net().Inject(alice, PacketType::C2S_Chat, c);
        P::Pump();
        P::FlushChat();  // H2: normal chat is deferred until the next tick / barrier
        CHECK(!Of(g_net.Since(mk), eve, PacketType::S2C_ChatMessage).empty());
        // '/' on the party channel is also a command attempt, never relayed.
        C2S_Chat pc{};
        pc.channel = (uint8_t)ChatChannel::Party;
        mmo::platform::CopyStr(pc.message, "/god on");
        const size_t mk2 = g_net.Mark();
        P::ResetRate(alice);
        P::net().Inject(alice, PacketType::C2S_Chat, pc);
        P::Pump();
        for (const auto& e : AllOf(g_net.Since(mk2), PacketType::S2C_ChatMessage)) CHECK(e.session == alice);
    }
    // ---- switch off: even a GM is refused ----
    {
        P::SetEnabled(false);
        auto r = Say(bob, "/god on");
        CHECK(r.text == "Unknown command" && !Player(bob)->gmGod && NothingRelayed(r, bob));
        CHECK(Audited(r, "refused:disabled", bob));
        auto r2 = Say(carol, "/announce hi");
        CHECK(r2.text == "Unknown command" && NothingRelayed(r2, carol));
        P::SetEnabled(true);
    }
    // ---- level 1 refused level-2 commands ----
    for (const char* cmd : { "/summon Alice", "/kick Alice", "/announce hello" }) {
        auto r = Say(bob, cmd);
        CHECK(Has(r.text, "Permission denied"));
        CHECK(Audited(r, "refused:level", bob));
        CHECK(NothingRelayed(r, bob));
    }
    CHECK(Player(alice) != nullptr);  // not kicked
    // ---- unknown command / help ----
    {
        auto r = Say(bob, "/fly");
        CHECK(Has(r.text, "Unknown command") && Audited(r, "refused:unknown", bob));
        auto h = Say(bob, "/help");
        CHECK(Audited(h, "ok", bob));
        bool listed = false, noL2 = true;
        for (const auto& e : Of(h.events, bob, PacketType::S2C_ChatMessage)) {
            const auto m = As<S2C_ChatMessage>(e);
            if (Has(m.message, "/god") && Has(m.message, "/hide")) listed = true;
            if (Has(m.message, "/kick")) noL2 = false;
        }
        CHECK(listed && noL2 && Has(h.text, "hp mp exp") && Has(h.text, "client speed unchanged"));
        auto h2 = Say(carol, "/help");
        bool kick = false;
        for (const auto& e : Of(h2.events, carol, PacketType::S2C_ChatMessage)) if (Has(As<S2C_ChatMessage>(e).message, "/kick")) kick = true;
        CHECK(kick);
    }

    PlayerEntity* b = Player(bob);
    // ---- /god ----
    {
        CHECK(Has(Say(bob, "/god").text, "Usage"));
        CHECK(Has(Say(bob, "/god maybe").text, "Usage"));
        auto r = Say(bob, "/god on");
        CHECK(b->gmGod && Audited(r, "ok", bob));
        const int32_t hp0 = b->hp, mp0 = b->mp;
        P::MonsterHit(bob, 40);
        P::Vitals(bob, -30, -20);
        CHECK(b->hp == hp0 && b->mp == mp0);
        CHECK(Has(Say(bob, "/god off").text, "off") && !b->gmGod);
        P::MonsterHit(bob, 40);
        CHECK(b->hp < hp0);
        P::Vitals(bob, 0, -5);
        CHECK(b->mp == mp0 - 5);
    }
    // ---- /heal ----
    {
        auto r = Say(bob, "/heal");
        CHECK(b->hp == b->currentStats.maxHp && b->mp == b->currentStats.maxMp && Audited(r, "ok", bob));
    }
    // ---- /money ----
    {
        auto r = Say(bob, "/money 1000");
        CHECK(b->gold == 1000 && Audited(r, "ok", bob));
        auto n = Say(bob, "/money -5");
        CHECK(b->gold == 1000 && Has(n.text, "negative") && Audited(n, "refused:negative", bob));
        auto o = Say(bob, "/money 99999999999");
        CHECK(b->gold == UINT32_MAX && Audited(o, "ok:clamped", bob));
        auto o2 = Say(bob, "/money 999999999999999999999999999");
        CHECK(b->gold == UINT32_MAX && Audited(o2, "ok:clamped", bob));
        CHECK(Has(Say(bob, "/money abc").text, "Usage"));
        CHECK(Has(Say(bob, "/money").text, "Usage"));
        Say(bob, "/money 123456");
        CHECK(b->gold == 123456);
    }
    // ---- /stat ----
    {
        {
            const uint64_t s0 = GameServerTestPeer::SaveCalls();
            CHECK(Audited(Say(bob, "/stat hp 10"), "ok", bob) && b->hp == 10);
            CHECK(GameServerTestPeer::SaveCalls() == s0 + 1);  // control: the save seam observes an accepted /stat
        }
        CHECK(Audited(Say(bob, "/stat hp 0"), "refused:range", bob) && b->hp == 10);
        CHECK(Audited(Say(bob, "/stat hp 99999999"), "refused:range", bob) && b->hp == 10);
        CHECK(Audited(Say(bob, "/stat hp -3"), "refused:negative", bob));
        // Values at/above the signed 64-bit limit must be refused in the unsigned domain (no wrap to negative).
        for (const char* big : { "9223372036854775807", "9223372036854775808", "18446744073709551615", "18446744073709551614" })
        {
            const int64_t hpBefore = b->hp, mpBefore = b->mp;
            const uint64_t savesBefore = GameServerTestPeer::SaveCalls();
            CHECK(Audited(Say(bob, (std::string("/stat hp ") + big).c_str()), "refused:range", bob) && b->hp == hpBefore);
            CHECK(Audited(Say(bob, (std::string("/stat mp ") + big).c_str()), "refused:range", bob) && b->mp == mpBefore);
            CHECK(GameServerTestPeer::SaveCalls() == savesBefore);  // a refusal queues no SaveCharacter
        }
        CHECK(Audited(Say(bob, "/stat mp 0"), "ok", bob) && b->mp == 0);
        CHECK(Audited(Say(bob, "/stat mp max"), "ok", bob) && b->mp == b->currentStats.maxMp);
        CHECK(Audited(Say(bob, "/stat exp max"), "ok", bob) && b->exp == b->GetRequiredExp() - 1);
        CHECK(Audited(Say(bob, "/stat exp 5"), "ok", bob) && b->exp == 5);
        CHECK(Audited(Say(bob, "/stat exp 4294967296"), "refused:range", bob) && b->exp == 5);
        CHECK(Audited(Say(bob, "/stat attack 500"), "ok", bob) && b->currentStats.attack == 500);
        CHECK(Audited(Say(bob, "/stat defense 2000000"), "refused:range", bob));
        CHECK(Audited(Say(bob, "/stat str 5"), "refused:unknown-stat", bob));
        CHECK(Audited(Say(bob, "/stat hp"), "refused:usage", bob));
        CHECK(Audited(Say(bob, "/stat hp 99999999999999999999999"), "refused:usage", bob));
        Say(bob, "/heal");
        CHECK(b->hp == b->currentStats.maxHp);
        Say(bob, "/stat hp 10");
    }
    // ---- /level ----
    {
        CHECK(Audited(Say(bob, "/level 10"), "ok", bob) && b->level == 10);
        CHECK(b->hp == b->currentStats.maxHp);  // a level change restores like a level-up
        CHECK(Audited(Say(bob, "/level 0"), "refused:range", bob) && b->level == 10);
        CHECK(Audited(Say(bob, "/level 101"), "refused:range", bob) && b->level == 10);
        CHECK(Audited(Say(bob, "/level -1"), "refused:range", bob));
        CHECK(Audited(Say(bob, "/level 99999999999999999999999"), "refused:range", bob));
    }
    // ---- /item ----
    {
        auto countItem = [&](uint32_t id) { int n = 0; for (auto& s : b->inventory) if (s.itemId == id) n += (int)s.quantity; return n; };
        auto r = Say(bob, "/item 1 3");
        CHECK(Audited(r, "ok", bob) && countItem(1) == 3);
        CHECK(Of(r.events, bob, PacketType::S2C_InventoryUpdate).size() == 3);
        CHECK(Audited(Say(bob, "/item 99999"), "refused:unknown-item", bob));
        CHECK(Audited(Say(bob, "/item 0"), "refused:unknown-item", bob));
        CHECK(Audited(Say(bob, "/item -1"), "refused:unknown-item", bob));
        CHECK(Audited(Say(bob, "/item 1 0"), "refused:range", bob));
        CHECK(Audited(Say(bob, "/item 1 51"), "refused:range", bob));
        CHECK(Audited(Say(bob, "/item 1 -2"), "refused:range", bob));
        CHECK(Audited(Say(bob, "/item 6"), "ok", bob) && countItem(6) == 1);
        int freeSlots = 0;
        for (auto& s : b->inventory) if (s.itemId == 0) freeSlots++;
        auto big = Say(bob, ("/item 2 " + std::to_string(freeSlots + 1)).c_str());
        CHECK(Audited(big, "refused:inventory-full", bob) && countItem(2) == 0);  // all or nothing
        CHECK(Audited(Say(bob, ("/item 2 " + std::to_string(freeSlots)).c_str()), "ok", bob) && countItem(2) == freeSlots);
        CHECK(Audited(Say(bob, "/item 1"), "refused:inventory-full", bob) && countItem(1) == 3);
    }
    // ---- persisted through the normal save path: survives a save + load ----
    {
        P::Settle(6);
        auto st = mmo::persist::SqliteGameStore::OpenUncappedForTest(g_db, 1000);
        CHECK(st.ok());
        if (st) {
            auto rec = st.value()->LoadCharacter(b->characterDbId);
            CHECK(rec.ok());
            if (rec) {
                const auto& c = rec.value();
                CHECK(c.gold == 123456 && c.level == 10 && c.exp == 5 && c.hp == b->hp && c.mp == b->mp);
                int n1 = 0, n2 = 0, n6 = 0;
                for (const auto& s : c.inventory) { if (s.itemId == 1) n1 += s.count; if (s.itemId == 2) n2 += s.count; if (s.itemId == 6) n6 += s.count; }
                CHECK(n1 == 3 && n6 == 1 && n2 > 0 && (int)c.inventory.size() == MAX_INVENTORY_SLOTS);
            }
        }
    }
    // ---- /goto ----
    {
        CHECK(Audited(Say(bob, "/goto 1 80 70"), "ok", bob) && b->x == 80.0f && b->y == 70.0f);
        CHECK(Audited(Say(bob, "/goto 2 10 10"), "refused:other-map", bob) && b->x == 80.0f);
        CHECK(Audited(Say(bob, "/goto 0 10 10"), "refused:unknown-map", bob));
        CHECK(Audited(Say(bob, "/goto 70000 10 10"), "refused:unknown-map", bob));
        CHECK(Audited(Say(bob, "/goto 1 500 10"), "refused:bounds", bob) && b->x == 80.0f);
        CHECK(Audited(Say(bob, "/goto 1 -5 10"), "refused:bounds", bob));
        CHECK(Audited(Say(bob, "/goto 1 nan 10"), "refused:usage", bob));
        CHECK(Audited(Say(bob, "/goto 1 10"), "refused:usage", bob));
    }
    // ---- /speed: the server movement validation accepts the multiplier for that GM only ----
    {
        CHECK(Audited(Say(bob, "/speed 0"), "refused:range", bob) && b->gmSpeed == 1.0f);
        CHECK(Audited(Say(bob, "/speed -2"), "refused:range", bob));
        CHECK(Audited(Say(bob, "/speed x"), "refused:usage", bob));
        CHECK(Audited(Say(bob, "/speed 50"), "ok:clamped", bob) && b->gmSpeed == 10.0f);
        CHECK(Audited(Say(bob, "/speed 0.5"), "ok:clamped", bob) && b->gmSpeed == 1.0f);
        {
            auto r = Say(bob, "/speed 10");
            CHECK(Audited(r, "ok", bob) && b->gmSpeed == 10.0f);
            // The reply states the truth: only the server validator's allowance moved; clients predict at a fixed speed.
            CHECK(Has(r.text, "Server movement allowance x10.00") && Has(r.text, "client speed unchanged"));
        }
        auto stride = [&](uint32_t sid) {
            PlayerEntity* p = Player(sid);
            P::Place(sid, 70.0f, 30.0f);
            p->movement.updatedAt = mmo::platform::NowMs() - 300;  // 250 ms of credit (the cap)
            p->movement.distance = 0;
            C2S_Move m{};
            m.x = 70.0f + 20.0f;
            m.y = 30.0f;
            m.direction = 1;
            P::net().Inject(sid, PacketType::C2S_Move, m);
            P::Pump();
            return p->x - 70.0f;
        };
        const float gmStride = stride(bob), normalStride = stride(gina);
        CHECK(normalStride > 0.0f && normalStride <= PLAYER_MOVE_SPEED * 0.25f + 0.01f);
        CHECK(gmStride > PLAYER_MOVE_SPEED * 0.25f * 9.0f && gmStride <= PLAYER_MOVE_SPEED * 2.5f + 0.01f);
        Say(bob, "/speed 1");
        CHECK(b->gmSpeed == 1.0f);
    }
    // ---- /spawn + /kill ----
    {
        auto& mm = MonsterManager::GetInstance();
        P::Place(bob, 80.0f, 80.0f);
        const size_t n0 = mm.GetMonsters().size();
        auto r = Say(bob, "/spawn 0 3");
        CHECK(Audited(r, "ok", bob) && mm.GetMonsters().size() == n0 + 3 && P::Spawned().size() == 3);
        CHECK(!Of(r.events, eve, PacketType::S2C_MonsterSpawn).empty());  // legacy sessions learn the new monsters
        CHECK(Audited(Say(bob, "/spawn 99"), "refused:unknown-monster", bob));
        CHECK(Audited(Say(bob, "/spawn 7"), "refused:unknown-monster", bob));
        CHECK(Audited(Say(bob, "/spawn -1"), "refused:unknown-monster", bob));
        CHECK(Audited(Say(bob, "/spawn 0 0"), "refused:range", bob));
        CHECK(Audited(Say(bob, "/spawn 0 -4"), "refused:negative", bob));
        CHECK(Audited(Say(bob, "/spawn 0 x"), "refused:usage", bob));
        CHECK(Audited(Say(bob, "/spawn 1 99999999999999999999999"), "ok:clamped", bob) && P::Spawned().size() == 53);
        // /kill: nearest alive monster in range; a GM-spawned monster dies for good, grants nothing.
        MonsterEntity* nearest = nullptr;
        float best = 1e9f;
        for (auto& m : mm.GetMonsters()) {
            if (!m.isAlive) continue;
            const float d = (m.x - b->x) * (m.x - b->x) + (m.y - b->y) * (m.y - b->y);
            if (d < best) { best = d; nearest = &m; }
        }
        CHECK(nearest && P::Spawned().count(nearest->id));
        const uint32_t target = nearest ? nearest->id : 0;
        const uint32_t gold0 = b->gold;
        auto k = Say(bob, "/kill");
        CHECK(Audited(k, "ok", bob));
        MonsterEntity* dead = mm.GetMonster(target);
        CHECK(dead && !dead->isAlive && dead->respawnTime == UINT64_MAX);
        CHECK(b->gold == gold0);
        CHECK(!Of(k.events, bob, PacketType::S2C_MonsterDie).empty());
        CHECK(Audited(Say(bob, "/kill now"), "refused:usage", bob));
        // Kill every monster near (80,80) by hand, then /kill finds nothing.
        for (auto& m : mm.GetMonsters())
            if (P::Spawned().count(m.id)) { m.isAlive = false; m.respawnTime = UINT64_MAX; }
        P::Place(bob, 15.0f, 85.0f);
        bool anyNear = false;
        for (auto& m : mm.GetMonsters())
            if (m.isAlive && (m.x - 15.0f) * (m.x - 15.0f) + (m.y - 85.0f) * (m.y - 85.0f) <= 100.0f) anyNear = true;
        if (!anyNear) CHECK(Audited(Say(bob, "/kill"), "refused:no-target", bob));
        // Spawn cap per server run.
        for (int i = 0; i < 10; i++) Say(bob, "/spawn 0 50");
        CHECK(P::Spawned().size() <= mmo::core::gm::kMaxSpawnedTotal);
        CHECK(Audited(Say(bob, "/spawn 0 50"), "refused:cap", bob));
    }
    // ---- /summon /kick (level 2) ----
    {
        PlayerEntity* c = Player(carol);
        P::Place(carol, 60.0f, 75.0f);
        auto r = Say(carol, "/summon alice");  // names are case-insensitive
        CHECK(Audited(r, "ok", carol) && Player(alice)->x == 60.0f && Player(alice)->y == 75.0f);
        CHECK(Audited(Say(carol, "/summon Nobody"), "refused:unknown-name", carol));
        CHECK(Audited(Say(carol, "/summon Carol"), "refused:self", carol));
        CHECK(Audited(Say(carol, "/summon"), "refused:usage", carol));
        (void)c;
        auto k = Say(carol, "/kick Frank");
        CHECK(Audited(k, "ok", carol));
        bool disconnected = false;
        for (const auto& e : k.events) if (e.kind == NetEvent::Kind::Disconnect && e.session == frank) disconnected = true;
        CHECK(disconnected && Player(frank) == nullptr);
        CHECK(Audited(Say(carol, "/kick Frank"), "refused:unknown-name", carol));
        CHECK(Audited(Say(carol, "/kick Carol"), "refused:self", carol));
    }
    // ---- /announce (level 2) ----
    {
        auto r = Say(carol, "/announce Server restart in 5 minutes");
        CHECK(Audited(r, "ok", carol));
        std::set<uint32_t> got;
        for (const auto& e : AllOf(r.events, PacketType::S2C_ChatMessage)) {
            const auto m = As<S2C_ChatMessage>(e);
            if (m.channel == (uint8_t)ChatChannel::System && m.senderId == 0 && !std::strcmp(m.senderName, "[Announcement]") &&
                !std::strcmp(m.message, "Server restart in 5 minutes"))
                got.insert(e.session);
        }
        for (uint32_t s : { alice, bob, carol, eve, gina, mona }) CHECK(got.count(s) == 1);
        const std::string longText = "/announce " + std::string(201, 'x');
        auto t = Say(carol, longText.c_str());
        CHECK(Audited(t, "refused:too-long", carol) && NothingRelayed(t, carol));
        auto e200 = Say(carol, ("/announce " + std::string(200, 'y')).c_str());
        CHECK(Audited(e200, "ok", carol));
        auto bad = Say(carol, "/announce bad\xC0\xAF");
        CHECK(Audited(bad, "refused:invalid-text", carol) && NothingRelayed(bad, carol));
        auto empty = Say(carol, "/announce   ");
        CHECK(Audited(empty, "refused:usage", carol) && NothingRelayed(empty, carol));
    }
    // ---- rate limit: refusals are audited too ----
    // The limiter is a 1000 ms wall-clock fixed window, so a loop that merely counts results can see the
    // window roll over when the host is loaded. Instead: (1) check RateWindow against an explicit clock,
    // and (2) through the server, pin the window start to "now" before each attempt (keeping the count the
    // server itself produced) and only accept an attempt whose own duration provably stayed inside the window.
    {
        using mmo::core::gm::kRatePerWindow;
        using mmo::core::gm::kRateWindowMs;
        mmo::core::gm::RateWindow w;
        const uint64_t t = 5000;
        for (uint32_t i = 0; i < kRatePerWindow; i++) CHECK(w.Allow(t + i));
        CHECK(!w.Allow(t + 10) && !w.Allow(t + kRateWindowMs - 1));  // refusals are counted, window not extended
        CHECK(w.Allow(t + kRateWindowMs));                           // a new window opens exactly at the boundary
        for (uint32_t i = 1; i < kRatePerWindow; i++) CHECK(w.Allow(t + kRateWindowMs));
        CHECK(!w.Allow(t + kRateWindowMs));
        CHECK(w.Allow(t - 1));                                       // clock going backwards restarts the window
    }
    {
        using mmo::core::gm::kRatePerWindow;
        using mmo::core::gm::kRateWindowMs;
        P::ResetRate(bob);
        size_t okCount = 0, limited = 0;
        uint32_t count = 0;  // the server's own count after the previous attempt
        for (uint32_t i = 0; i < kRatePerWindow + 3; i++) {
            Reply r;
            bool inWindow = false;
            for (int tries = 0; tries < 20 && !inWindow; tries++) {
                auto& w = P::Rate(bob);
                const uint64_t t0 = mmo::platform::NowMs();
                w.windowStart = t0;
                w.count = count;
                r = Say(bob, "/god off", false);
                inWindow = mmo::platform::NowMs() - t0 < kRateWindowMs;
            }
            CHECK(inWindow);
            CHECK(r.auditAdded == 1);
            const bool refused = Has(r.audit, "result=refused:rate");
            CHECK(refused == (i >= kRatePerWindow));
            CHECK(P::Rate(bob).count == std::min(i + 1, kRatePerWindow));
            count = P::Rate(bob).count;
            if (refused) limited++;
            else okCount++;
        }
        CHECK(okCount == kRatePerWindow && limited == 3);
        P::ResetRate(bob);
    }
    // ---- the audit never carries raw control bytes or quotes ----
    {
        auto r = Say(bob, "/god \"on\"\x01");
        CHECK(r.auditAdded == 1 && Has(r.audit, "cmd=\"/god ?on??\""));
    }
}

// /hide: every observer path, triplets (normal observer excludes, GM observer includes, other entities' bytes same).
static void RunHide()
{
    uint32_t bob = 0, carol = 0, eve = 0, gina = 0, mona = 0;
    PlayerManager::GetInstance().ForEachPlayer([&](uint32_t id, PlayerEntity& p) {
        if (!std::strcmp(p.name, "Bob")) bob = id;
        if (!std::strcmp(p.name, "Carol")) carol = id;
        if (!std::strcmp(p.name, "Eve")) eve = id;
        if (!std::strcmp(p.name, "Gina")) gina = id;
        if (!std::strcmp(p.name, "Mona")) mona = id;
    });
    CHECK(bob && carol && eve && gina && mona);
    if (!bob || !carol || !eve || !gina || !mona) return;
    // Mona: Motion v1 observer.
    {
        C2S_MotionCapabilities c{};
        c.version = 1;
        P::net().Inject(mona, PacketType::C2S_MotionCapabilities, c);
        P::Pump();
    }
    CHECK(P::IsMotion(mona));
    const float X = 80.0f, Y = 80.0f;
    P::Place(bob, X, Y);
    P::Place(carol, X + 1, Y);
    P::Place(eve, X - 1, Y);
    P::Place(gina, X, Y + 1);
    P::Place(mona, X, Y - 1);
    P::FlushWorld();
    P::FlushWorld();
    CHECK(P::Sees(eve, bob) && P::Sees(carol, bob) && P::Sees(mona, bob));

    // Baseline bytes of Gina (not hidden) to Eve (legacy PlayerMove) and Mona (snapshot entry), Bob visible.
    auto ginaMove = [&](std::vector<char>& toEve, std::vector<char>& toMona, bool& bobToEve, bool& bobToCarol, bool& bobToMona) {
        P::MoveTo(gina, X + 0.5f, Y + 1.5f, 2);
        P::MoveTo(bob, X + 0.25f, Y + 0.25f, 3);
        const size_t mk = g_net.Mark();
        P::MotionFlush();
        const auto ev = g_net.Since(mk);
        toEve.clear();
        toMona.clear();
        bobToEve = bobToCarol = bobToMona = false;
        for (const auto& e : Of(ev, eve, PacketType::S2C_PlayerMove)) {
            const auto m = As<S2C_PlayerMove>(e);
            if (m.playerId == gina) toEve = e.payload;
            if (m.playerId == bob) bobToEve = true;
        }
        for (const auto& e : Of(ev, carol, PacketType::S2C_PlayerMove))
            if (As<S2C_PlayerMove>(e).playerId == bob) bobToCarol = true;
        for (const auto& e : Of(ev, mona, PacketType::S2C_WorldSnapshot)) {
            S2C_WorldSnapshot h{};
            std::memcpy(&h, e.payload.data(), sizeof h);
            for (size_t i = 0; i < h.count; i++) {
                const char* at = e.payload.data() + sizeof h + i * sizeof(MotionEntity);
                MotionEntity me{};
                std::memcpy(&me, at, sizeof me);
                if (me.kind == 1 && me.id == gina) toMona.assign(at, at + sizeof(MotionEntity));
                if (me.kind == 1 && me.id == bob) bobToMona = true;
            }
        }
        // Move them back (positions identical for the second run).
        P::Place(gina, X, Y + 1);
        P::Place(bob, X, Y);
        P::FlushWorld();
    };
    std::vector<char> eve0, mona0, eve1, mona1;
    bool bE = false, bC = false, bM = false;
    ginaMove(eve0, mona0, bE, bC, bM);
    CHECK(!eve0.empty() && !mona0.empty() && bE && bC);

    // ---- hide on ----
    {
        auto r = Say(bob, "/hide on");
        CHECK(Audited(r, "ok", bob) && Player(bob)->gmHidden && P::Hidden().count(bob) && P::FilterActive());
        const size_t mk = g_net.Mark();
        P::FlushWorld();
        const auto ev = g_net.Since(mk);
        bool leftEve = false, leftCarol = false, leftMona = false;
        for (const auto& e : Of(ev, eve, PacketType::S2C_PlayerLeave)) if (As<S2C_PlayerLeave>(e).playerId == bob) leftEve = true;
        for (const auto& e : Of(ev, carol, PacketType::S2C_PlayerLeave)) if (As<S2C_PlayerLeave>(e).playerId == bob) leftCarol = true;
        for (const auto& e : Of(ev, mona, PacketType::S2C_PlayerLeave)) if (As<S2C_PlayerLeave>(e).playerId == bob) leftMona = true;
        CHECK(leftEve && !leftCarol && leftMona);
        int leaves = 0;  // exactly once, and no further leave on later ticks
        P::FlushWorld();
        for (const auto& e : Of(g_net.Since(mk), eve, PacketType::S2C_PlayerLeave)) if (As<S2C_PlayerLeave>(e).playerId == bob) leaves++;
        CHECK(leaves == 1);
        CHECK(!P::Sees(eve, bob) && P::Sees(carol, bob) && !P::Sees(mona, bob));
        CHECK(P::Sees(bob, eve) && P::Sees(bob, gina));  // the hidden GM still sees everyone
    }
    // ---- 1) legacy ENTER/MOVE + 2) Motion snapshots ----
    {
        ginaMove(eve1, mona1, bE, bC, bM);
        CHECK(!bE && bC && !bM);
        CHECK(eve1 == eve0);    // Gina's PlayerMove to Eve: wire-identical
        CHECK(mona1 == mona0);  // Gina's snapshot entry to Mona: wire-identical
        // A normal player entering the area never gets Bob's PlayerEnter; a GM does.
        P::Place(eve, 10.0f, 90.0f);
        P::Place(carol, 10.0f, 91.0f);
        P::FlushWorld();
        P::Place(eve, X - 1, Y);
        P::Place(carol, X + 1, Y);
        const size_t mk = g_net.Mark();
        P::FlushWorld();
        const auto ev = g_net.Since(mk);
        bool enterEve = false, enterCarol = false, ginaEnterEve = false;
        for (const auto& e : Of(ev, eve, PacketType::S2C_PlayerEnter)) {
            if (As<S2C_PlayerEnter>(e).playerId == bob) enterEve = true;
            if (As<S2C_PlayerEnter>(e).playerId == gina) ginaEnterEve = true;
        }
        for (const auto& e : Of(ev, carol, PacketType::S2C_PlayerEnter)) if (As<S2C_PlayerEnter>(e).playerId == bob) enterCarol = true;
        CHECK(!enterEve && enterCarol && ginaEnterEve);
    }
    // ---- 3) observer fan-out (damage / level-up / public stats / AOI chat: SendToSubjectAndObservers) ----
    {
        size_t mk = g_net.Mark();
        P::SendToObservers(bob);
        auto ev = g_net.Since(mk);
        CHECK(Of(ev, eve, PacketType::S2C_DamageResult).empty() && Of(ev, mona, PacketType::S2C_DamageResult).empty() &&
              Of(ev, mona, PacketType::S2C_CombatEvent).empty());
        CHECK(Of(ev, carol, PacketType::S2C_DamageResult).size() == 1 && Of(ev, bob, PacketType::S2C_DamageResult).size() == 1);
        // Gina's events: unchanged for Eve (identical bytes), and the hidden GM still receives them.
        mk = g_net.Mark();
        P::SendToObservers(gina);
        ev = g_net.Since(mk);
        const auto ge = Of(ev, eve, PacketType::S2C_DamageResult);
        CHECK(ge.size() == 1 && Of(ev, bob, PacketType::S2C_DamageResult).size() == 1 && Of(ev, carol, PacketType::S2C_DamageResult).size() == 1);
        if (!ge.empty()) {
            S2C_DamageResult d{};
            d.attackerId = gina;
            d.targetId = 77;
            d.damage = 5;
            CHECK(ge[0].payload.size() == sizeof(d) && std::memcmp(ge[0].payload.data(), &d, sizeof(d)) == 0);
        }
        // Kill credit / pickup: a hidden actor's id is masked for non-GMs only.
        auto& mm = MonsterManager::GetInstance();
        MonsterEntity* m = mm.GetMonster(1);
        CHECK(m != nullptr);
        if (m) {
            const float mx = m->x, my = m->y;
            m->x = X;
            m->y = Y + 2;
            mk = g_net.Mark();
            P::MonsterDie(1, bob);
            ev = g_net.Since(mk);
            const auto de = Of(ev, eve, PacketType::S2C_MonsterDie), dc = Of(ev, carol, PacketType::S2C_MonsterDie), db = Of(ev, bob, PacketType::S2C_MonsterDie);
            CHECK(de.size() == 1 && dc.size() == 1 && db.size() == 1);
            if (de.size() == 1 && dc.size() == 1 && db.size() == 1)
                CHECK(As<S2C_MonsterDie>(de[0]).killerId == 0 && As<S2C_MonsterDie>(dc[0]).killerId == bob && As<S2C_MonsterDie>(db[0]).killerId == bob);
            mk = g_net.Mark();
            P::MonsterDie(1, gina);  // not hidden: bytes as before (killer id kept)
            ev = g_net.Since(mk);
            const auto ge2 = Of(ev, eve, PacketType::S2C_MonsterDie);
            CHECK(ge2.size() == 1 && As<S2C_MonsterDie>(ge2[0]).killerId == gina);
            m->x = mx;
            m->y = my;
        }
        for (uint32_t s : { eve, carol, bob }) P::SeeItem(s, 4242);
        mk = g_net.Mark();
        P::ItemGone(4242, bob);
        ev = g_net.Since(mk);
        const auto pe = Of(ev, eve, PacketType::S2C_ItemPickup), pc = Of(ev, carol, PacketType::S2C_ItemPickup);
        CHECK(pe.size() == 1 && pc.size() == 1);
        if (pe.size() == 1 && pc.size() == 1) CHECK(As<S2C_ItemPickup>(pe[0]).playerId == 0 && As<S2C_ItemPickup>(pc[0]).playerId == bob);
    }
    // ---- 4) party: strangers cannot address a hidden GM; members keep seeing it (roster, leader, entity) ----
    {
        for (uint32_t sid : { bob, gina, eve, carol }) {
            C2S_PartyCapabilities c{ PartyRules::Version };
            P::net().Inject(sid, PacketType::C2S_PartyCapabilities, c);
        }
        P::Pump();
        CHECK(P::PartyInvite(eve, bob) == (uint8_t)PartyResultCode::InvalidTarget);     // same as an unknown alias
        CHECK(P::PartyInvite(eve, 999999) == (uint8_t)PartyResultCode::InvalidTarget);
        // The hidden GM leads a party with Gina: leadership is never shifted, Gina sees Bob, Eve still does not.
        CHECK(P::PartyCreate(bob) == (uint8_t)PartyResultCode::Ok && P::PartyOf(bob) != 0);
        CHECK(P::PartyInvite(bob, gina) == (uint8_t)PartyResultCode::Ok);
        CHECK(P::PartyAccept(gina) == (uint8_t)PartyResultCode::Ok && P::PartyOf(gina) == P::PartyOf(bob));
        CHECK(P::PartyLeader(gina) == Player(bob)->characterDbId);
        size_t mk = g_net.Mark();
        P::FlushWorld();
        bool ginaEnter = false;
        for (const auto& e : Of(g_net.Since(mk), gina, PacketType::S2C_PlayerEnter)) if (As<S2C_PlayerEnter>(e).playerId == bob) ginaEnter = true;
        CHECK(ginaEnter && P::Sees(gina, bob) && !P::Sees(eve, bob) && P::Sees(carol, bob));
        // Party members get the GM's events like before; strangers do not.
        mk = g_net.Mark();
        P::SendToObservers(bob);
        auto ev = g_net.Since(mk);
        CHECK(Of(ev, gina, PacketType::S2C_DamageResult).size() == 1 && Of(ev, eve, PacketType::S2C_DamageResult).empty());
        // Gina leaves: she becomes a stranger and gets a proper PlayerLeave.
        P::PartyLeave(gina);
        CHECK(P::PartyOf(gina) == 0 && P::PartyLeader(bob) == Player(bob)->characterDbId);
        mk = g_net.Mark();
        P::FlushWorld();
        bool ginaLeave = false;
        for (const auto& e : Of(g_net.Since(mk), gina, PacketType::S2C_PlayerLeave)) if (As<S2C_PlayerLeave>(e).playerId == bob) ginaLeave = true;
        CHECK(ginaLeave && !P::Sees(gina, bob));
        P::PartyLeave(bob);
        CHECK(P::PartyOf(bob) == 0);
        P::FlushWorld();
    }
    // ---- 5) monster aggro: never targets a hidden GM ----
    {
        PlayerEntity* p = Player(bob);
        CHECK(!MonsterManager::Targetable(*p));
        auto& mm = MonsterManager::GetInstance();
        MonsterEntity* m = mm.GetMonster(2);
        CHECK(m != nullptr);
        if (m) {
            m->isAlive = true;
            m->hp = m->maxHp;
            m->x = p->x + 1.0f;
            m->y = p->y;
            m->aggroTarget = bob;  // e.g. the GM hit it
            const int32_t hp0 = p->hp;
            mm.Update();
            CHECK(m->aggroTarget == 0 && p->hp == hp0);
            mm.Update();
            CHECK(m->aggroTarget != bob);
        }
    }
    // ---- hide off: visible again ----
    {
        auto r = Say(bob, "/hide off");
        CHECK(Audited(r, "ok", bob) && !Player(bob)->gmHidden && P::Hidden().empty() && !P::FilterActive());
        const size_t mk = g_net.Mark();
        P::FlushWorld();
        P::MotionFlush();
        P::FlushWorld();  // later ticks must not re-send: exactly one PlayerEnter per plain observer
        int enterEve = 0, leaveEve = 0;
        for (const auto& e : Of(g_net.Since(mk), eve, PacketType::S2C_PlayerEnter)) if (As<S2C_PlayerEnter>(e).playerId == bob) enterEve++;
        for (const auto& e : Of(g_net.Since(mk), eve, PacketType::S2C_PlayerLeave)) if (As<S2C_PlayerLeave>(e).playerId == bob) leaveEve++;
        CHECK(enterEve == 1 && leaveEve == 0 && P::Sees(eve, bob) && P::Sees(mona, bob));
        CHECK(Audited(Say(bob, "/hide"), "refused:usage", bob));
    }
}

// Presence (gap c): a hidden GM is offline for non-GM guildmates (roster upserts, GuildInfo master) and absent from
// the leaderboard a non-GM requests; GMs and the GM itself still see it.
static void RunPresence()
{
    uint32_t bob = 0, eve = 0;
    PlayerManager::GetInstance().ForEachPlayer([&](uint32_t id, PlayerEntity& p) {
        if (!std::strcmp(p.name, "Bob")) bob = id;
        if (!std::strcmp(p.name, "Eve")) eve = id;
    });
    CHECK(bob && eve && Player(bob)->gmLevel > 0 && Player(eve)->gmLevel == 0);
    if (!bob || !eve) return;
    const uint32_t gid = 777;
    GuildManager::GetInstance().Upsert(gid, "Hiders", bob,
        { { Player(bob)->characterDbId, "Bob", GuildRank::Master, bob }, { Player(eve)->characterDbId, "Eve", GuildRank::Member, eve } });
    Player(bob)->guildId = gid;
    Player(eve)->guildId = gid;
    auto boardHas = [&](uint32_t requester, uint32_t subject) {
        const size_t mk = g_net.Mark();
        P::Leaderboard(requester);
        bool found = false;
        for (const auto& e : Of(g_net.Since(mk), requester, PacketType::S2C_LeaderboardData))
            if (e.payload.size() == sizeof(LeaderboardEntry)) found = found || As<LeaderboardEntry>(e).playerId == subject;
        return found;
    };
    CHECK(boardHas(eve, bob));
    {
        const size_t mk = g_net.Mark();
        auto r = Say(bob, "/hide on");
        CHECK(Audited(r, "ok", bob));
        const auto ev = g_net.Since(mk);
        bool left = false, masterZero = false;
        for (const auto& e : Of(ev, eve, PacketType::S2C_GuildMemberUpdate)) {
            const auto u = As<S2C_GuildMemberUpdate>(e);
            left = left || (u.action == 1 && u.memberId == bob);
        }
        for (const auto& e : Of(ev, eve, PacketType::S2C_GuildInfo)) masterZero = masterZero || As<S2C_GuildInfo>(e).masterId == 0;
        CHECK(left && masterZero);
    }
    {
        const size_t mk = g_net.Mark();
        P::GuildUpdate(eve, gid, 0, bob);  // an "online" upsert for the hidden GM: dropped for the non-GM
        P::GuildUpdate(bob, gid, 0, bob);    // the GM itself still gets it
        CHECK(Of(g_net.Since(mk), eve, PacketType::S2C_GuildMemberUpdate).empty());
        CHECK(Of(g_net.Since(mk), bob, PacketType::S2C_GuildMemberUpdate).size() == 1);
        CHECK(!boardHas(eve, bob) && boardHas(bob, bob));
    }
    {
        const size_t mk = g_net.Mark();
        CHECK(Audited(Say(bob, "/hide off"), "ok", bob));
        bool online = false;
        for (const auto& e : Of(g_net.Since(mk), eve, PacketType::S2C_GuildMemberUpdate)) {
            const auto u = As<S2C_GuildMemberUpdate>(e);
            online = online || (u.action == 0 && u.memberId == bob);
        }
        CHECK(online && boardHas(eve, bob));
    }
    Player(bob)->guildId = 0;
    Player(eve)->guildId = 0;
    GuildManager::GetInstance().Erase(gid);
    P::FlushWorld();
}

// god / speed / hide are memory-only: cleared on logout, never inherited by a reused session.
static void RunLifecycle()
{
    uint32_t bob = 0;
    PlayerManager::GetInstance().ForEachPlayer([&](uint32_t id, PlayerEntity& p) { if (!std::strcmp(p.name, "Bob")) bob = id; });
    CHECK(bob != 0);
    if (!bob) return;
    Say(bob, "/god on");
    Say(bob, "/speed 7");
    Say(bob, "/hide on");
    CHECK(Player(bob)->gmGod && Player(bob)->gmSpeed == 7.0f && Player(bob)->gmHidden && P::Hidden().count(bob));
    P::net().InjectDisconnect(bob);  // session end -> HandleLogout
    P::Settle(6);
    CHECK(Player(bob) == nullptr && P::Hidden().empty() && !P::FilterActive());
    const uint32_t again = Relogin("gm_bob");
    PlayerEntity* p = Player(again);
    CHECK(p != nullptr);
    if (p) CHECK(!p->gmGod && p->gmSpeed == 1.0f && !p->gmHidden && p->gmLevel == 1);
    // Session reuse: a fresh PlayerEntity for the same session id never inherits GM state.
    PlayerEntity* q = PlayerManager::GetInstance().CreatePlayer(9999, 9999);
    q->gmGod = true; q->gmHidden = true; q->gmSpeed = 5.0f; q->gmLevel = 2;
    q = PlayerManager::GetInstance().CreatePlayer(9999, 9999);
    CHECK(!q->gmGod && !q->gmHidden && q->gmSpeed == 1.0f && q->gmLevel == 0);
    PlayerManager::GetInstance().RemovePlayer(9999);
    // Revoke in the DB: effective at the next login.
    {
        auto st = mmo::persist::SqliteGameStore::OpenUncappedForTest(g_db, 1000);
        CHECK(st.ok() && st.value()->SetGmLevel(AccountIdOf("gm_bob"), 0).ok());
    }
    P::net().InjectDisconnect(again);
    P::Settle(6);
    const uint32_t third = Relogin("gm_bob");
    CHECK(Player(third) && Player(third)->gmLevel == 0);
}

// Separate process (ctest gm_abort_startup_lock_order): Initialize fails AFTER persistence is opened (unknown fixture
// item) while the server owns the SHARED deployment lock. AbortStartup must close the DB / join the worker BEFORE the
// lock goes: at the release point a contender's EXCLUSIVE attempt is still Busy, persistence is gone and SQLite has
// removed -wal (last connection closed); right after, the contender gets EX.
// Contenders: an in-process lock object, and (when the gmctl path is given) a SEPARATE gmctl process
// (`gmctl provision --offline`) launched synchronously from the release hook (Busy, exit 1) and again after
// AbortStartup (exit 0): the cross-process order is checked with a real second process.
static int RunGmctl(const std::string& gmctl, const std::string& db, const std::string& outFile)
{
    std::string cmd = "\"" + gmctl + "\" provision --db \"" + db + "\" --offline > \"" + outFile + "\" 2>&1";
#ifdef _WIN32
    cmd = "\"" + cmd + "\"";  // cmd /c strips one outer quote pair
    return std::system(cmd.c_str());
#else
    const int r = std::system(cmd.c_str());
    return (r != -1 && WIFEXITED(r)) ? WEXITSTATUS(r) : -1;
#endif
}
static std::string ReadAll(const std::string& f)
{
    std::string s;
    if (FILE* fp = std::fopen(f.c_str(), "rb")) {
        char b[512];
        size_t n;
        while ((n = std::fread(b, 1, sizeof(b), fp)) > 0) s.append(b, n);
        std::fclose(fp);
    }
    return s;
}
static int AbortStartupLockOrder(const std::string& dir, const std::string& gmctl)
{
    namespace fs = std::filesystem;
    const std::string db = dir + "/gm_abort_startup.db";
    for (const char* sfx : { "", "-wal", "-shm", "-journal" }) std::remove((db + sfx).c_str());
    auto& gs = GameServer::GetInstance();
    deploy::LockStatus ls = deploy::LockStatus::Error;
    std::string le;
    auto shared = deploy::AcquireShared(db, ls, le);
    CHECK(shared != nullptr);
    if (!shared) return 1;
    gs.AdoptDeployLock(std::move(shared));
    bool hookRan = false, closedAtRelease = false, exBusyAtRelease = false, noWalAtRelease = false;
    bool procBusyAtRelease = gmctl.empty();
    gs.testBeforeDeployLockRelease = [&] {
        hookRan = true;
        closedAtRelease = !gs.PersistenceOpenForTest();
        deploy::LockStatus s = deploy::LockStatus::Error;
        std::string e;
        auto ex = deploy::AcquireExclusive(db, s, e);  // the contender (gmctl provision takes exactly this lock)
        exBusyAtRelease = !ex && s == deploy::LockStatus::Busy;
        std::error_code ec;
        noWalAtRelease = fs::exists(db, ec) && !fs::exists(db + "-wal", ec);
        if (!gmctl.empty()) {  // separate process contender while the server still owns SHARED
            const std::string out = dir + "/gm_abort_startup_gmctl1.txt";
            procBusyAtRelease = RunGmctl(gmctl, db, out) == 1 && ReadAll(out).find("Busy") != std::string::npos;
        }
    };
    GameServer::Options o;
    o.allowUnpinnedCapsForTest = true;
    o.dbPath = db;
    o.kdfIterations = 1000;
    o.monsters = 0;
    o.seed = 7;
    o.nodeId = 1;
    o.bootId = 0x5680;
    o.gmCommands = true;
    o.fixtureDropItem = 4000000000u;  // unknown item: Initialize fails after "[PERSIST] ready"
    CHECK(!gs.Initialize(o));
    CHECK(gs.PersistenceOpenForTest());  // the failure really happened with the DB open
    CHECK(gs.HoldsDeployLock());
    {
        deploy::LockStatus s = deploy::LockStatus::Error;
        std::string e;
        CHECK(!deploy::AcquireExclusive(db, s, e) && s == deploy::LockStatus::Busy);  // contender refused meanwhile
    }
    gs.AbortStartup();
    CHECK(hookRan && closedAtRelease && exBusyAtRelease && noWalAtRelease);
    CHECK(procBusyAtRelease);  // the separate gmctl process was refused (Busy) at the release point
    CHECK(!gs.HoldsDeployLock() && !gs.PersistenceOpenForTest());
    {
        deploy::LockStatus s = deploy::LockStatus::Error;
        std::string e;
        CHECK(deploy::AcquireExclusive(db, s, e) != nullptr);  // contender gets EX only now
    }
    if (!gmctl.empty()) {  // and a separate gmctl process gets EX too (the in-process probe above is released)
        const std::string out = dir + "/gm_abort_startup_gmctl2.txt";
        const int rc = RunGmctl(gmctl, db, out);
        CHECK(rc == 0);
        if (rc != 0) std::printf("gmctl after AbortStartup: rc=%d %s\n", rc, ReadAll(out).c_str());
    }
    gs.testBeforeDeployLockRelease = nullptr;
    std::printf("gm_abort_startup_lock_order: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}

int main(int argc, char** argv)
{
    if (argc < 2) { std::printf("usage: gm_commands_tests <scratch dir> [abort-startup]\n"); return 2; }
    const std::string dir = argv[1];
    if (argc >= 3 && std::string(argv[2]) == "abort-startup") return AbortStartupLockOrder(dir, argc >= 4 ? argv[3] : "");
    ParseTests();
    CHECK(!P::ListenerShim("127.0.0.1"));  // fake transport + non-empty bind -> refused, not silently ignored
    StoreTests(dir);
    g_db = dir + "/gm_commands.db";
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((g_db + sfx).c_str());
    if (!P::Start(g_db)) { std::printf("FAIL: Initialize failed\n"); return 1; }
    Run();
    RunHide();
    RunPresence();
    RunLifecycle();
    P::Shutdown();
    std::printf("gm_commands_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
