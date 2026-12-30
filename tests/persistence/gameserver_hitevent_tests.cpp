// hitevent lane (2026-12-30, owner: Claude): server emission of S2C_HitEvent (1049), the floating damage label.
// Usage: gameserver_hitevent_tests <b2|b1|chase> <scratch dir>
//   chase: monster chase speed 2.0 between walk 1.5 and run 3.0 (run escapes + deaggro, walk cannot); mutant
//          CHASE_MUTANT_RUN_SPEED (chase 3.0) must FAIL.
//   b2: server requires Build2; player->monster (basic, skill) and monster->player hits emit exactly one 15-byte 1049
//       per recipient (attacker / target / AOI observer) with the right ids, kinds, damage and flags (bit0 critical,
//       bit1 skill), every event HitEventRules::Valid; zero damage / GM-god / far players get none.
//   b1: server requires Build1: the same hits emit no 1049 to anyone (Build1 must never see it); damage still flows.
// Mutant (WILL_FAIL, b1 mode): HITEVENT_MUTANT_SEND_BUILD1 sends 1049 without the Build2-width gate.
// hitparty (2026-12-30): 1049 goes only to the involved players and their current party members in AOI; a near
//   stranger/former member gets no label; player skills retain a zero-value visual. Party members get real values. Mutant (WILL_FAIL, b2 mode):
//   HITEVENT_MUTANT_ALL_OBSERVERS delivers to every AOI observer.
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
#include <HitEventRules.h>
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
#include <variant>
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
static uint32_t g_helloBuild = ClientReleaseRules::kClientBuildId;  // build of the next Connect()'s Hello

class NetworkSession
{
public:
    explicit NetworkSession(uint32_t id) : sessionId(id) {}
    const uint32_t sessionId;
    std::atomic<bool> isConnected{true};
    std::atomic<bool> closeRequested{false};
    std::atomic<uint64_t> lastHeartbeat{0};
    bool authenticated = false;
    size_t queuedSendBytes = 0;  // controlled backpressure, without changing the product transport
    size_t QueuedSendBytes() const { return queuedSendBytes; }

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
        ClientReleaseRules::EncodeHello(ClientReleaseRules::Hello(g_helloBuild), hello);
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

#include "sqlite3.h"

using namespace mmo;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); std::fflush(stdout); } } while (0)

struct GameServerTestPeer {
    static GameServer& gs() { return GameServer::GetInstance(); }
    static NetworkManager& net() { return NetworkManager::GetInstance(); }
    static bool Start(const std::string& db, uint32_t build)
    {
        GameServer::Options o;
        o.allowUnpinnedCapsForTest = true;
        o.dbPath = db;
        o.kdfIterations = 1000;
        o.monsters = 2;
        o.seed = 7;
        o.nodeId = 1;
        o.bootId = 0x5678;
        o.requiredClientBuild = build;
        return gs().Initialize(o);
    }
    static void Pump() { gs().PumpIngress(); }
    static void Settle(int rounds = 4)
    {
        for (int i = 0; i < rounds; i++) { Pump(); gs().persistence->Flush(); }
        Pump();
    }
    static void Shutdown() { gs().ShutdownGracefully(); }
    static void SettleWorld(int rounds = 8)
    {
        for (int i = 0; i < rounds; i++) {
            Pump();
            gs().persistence->Flush();
            if (gs().worldSvc) gs().worldSvc->Flush();
        }
        Pump();
    }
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
    static void FlushWorld() { gs().FlushWorldSync(); }
    static void MonsterHit(uint32_t sid, int32_t damage, uint32_t monsterId)
    { gs().OnMonsterHitPlayer(sid, *PlayerManager::GetInstance().GetPlayer(sid), damage, mmo::platform::NowMs(), monsterId); }
    static bool Build2Widths(uint32_t sid) { return gs().UsesBuild2PayloadWidths(sid); }
    static uint64_t MonsterHits() { return gs().testMonsterHitCalls; }
    static void Present(uint32_t actor, uint32_t target, int32_t damage, bool skill, bool critical = false)
    { gs().EmitHitEvent(actor, actor, HitEntityKind::Player, target, HitEntityKind::Monster, damage, critical, skill); }
    static uint64_t HitDrops() { return gs().hitEventDrops; }
    // hitparty: authoritative same-map party membership (PartyCore), driven directly (no Party wire needed here).
    static bool PartyUp(uint32_t leaderSid, uint32_t memberSid)
    {
        const int64_t l = PlayerManager::GetInstance().GetPlayer(leaderSid)->characterDbId;
        const int64_t m = PlayerManager::GetInstance().GetPlayer(memberSid)->characterDbId;
        const int64_t now = (int64_t)mmo::platform::NowMs();
        const auto inv = gs().parties.Invite(l, m, now);
        gs().parties.Accept(m, inv.inviteId, now);
        return gs().parties.PartyOf(l) != 0 && gs().parties.PartyOf(l) == gs().parties.PartyOf(m);
    }
    static bool PartyLeave(uint32_t sid)
    {
        const int64_t c = PlayerManager::GetInstance().GetPlayer(sid)->characterDbId;
        gs().parties.Leave(c);
        return gs().parties.PartyOf(c) == 0;
    }
};
using P = GameServerTestPeer;

static PlayerEntity* Player(uint32_t sid) { return PlayerManager::GetInstance().GetPlayer(sid); }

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
static void Cast(uint32_t sid, uint32_t skillId, uint32_t target)
{
    C2S_UseSkill u{};
    u.skillId = skillId;
    u.targetId = target;
    P::net().Inject(sid, PacketType::C2S_UseSkill, u);
    P::Pump();
}
static void Attack(uint32_t sid, uint32_t target)
{
    C2S_Attack a{};
    a.targetId = target;
    P::net().Inject(sid, PacketType::C2S_Attack, a);
    P::Pump();
}
static std::vector<NetEvent> Of(const std::vector<NetEvent>& ev, uint32_t sid, PacketType t)
{
    std::vector<NetEvent> out;
    for (const auto& e : ev)
        if (e.kind == NetEvent::Kind::Packet && e.session == sid && e.type == t) out.push_back(e);
    return out;
}
static size_t AnyOf(const std::vector<NetEvent>& ev, PacketType t)
{
    size_t n = 0;
    for (const auto& e : ev) if (e.kind == NetEvent::Kind::Packet && e.type == t) ++n;
    return n;
}
static bool Disconnected(const std::vector<NetEvent>& ev)
{
    for (const auto& e : ev) if (e.kind == NetEvent::Kind::Disconnect) return true;
    return false;
}
template <typename T> static T As(const NetEvent& e) { T v{}; std::memcpy(&v, e.payload.data(), std::min(sizeof(T), e.payload.size())); return v; }

// Exactly one 1049 for `sid`, 15 bytes, Valid; returns it (zeroed on failure).
static S2C_HitEvent One(const std::vector<NetEvent>& ev, uint32_t sid)
{
    const auto h = Of(ev, sid, PacketType::S2C_HitEvent);
    CHECK(h.size() == 1);
    if (h.size() != 1) return S2C_HitEvent{};
    CHECK(h[0].payload.size() == 15);
    const S2C_HitEvent e = As<S2C_HitEvent>(h[0]);
    CHECK(HitEventRules::Valid(e));
    return e;
}
static MonsterEntity* Alive()
{
    for (uint32_t id : { 1u, 2u })
        if (MonsterEntity* m = MonsterManager::GetInstance().GetMonster(id); m && m->isAlive) return m;
    return nullptr;
}

static void RunBuild2()
{
    const uint32_t a = Join("hit_a", "HitA");
    const uint32_t b = Join("hit_b", "HitB");  // near observer: stranger first, later a party member
    const uint32_t c = Join("hit_c", "HitC");  // far player
    CHECK(Player(a) && Player(b) && Player(c));
    if (!Player(a) || !Player(b) || !Player(c)) return;
    CHECK(P::Build2Widths(a) && P::Build2Widths(b) && P::Build2Widths(c));
    MonsterEntity* m = Alive();
    CHECK(m != nullptr);
    if (!m) return;
    PlayerEntity* pa = Player(a);
    const float farX = m->x < 50.0f ? 95.0f : 2.0f, farY = m->y < 50.0f ? 95.0f : 2.0f;
    P::Place(a, m->x, m->y);
    P::Place(b, m->x, m->y);
    P::Place(c, farX, farY);
    P::FlushWorld();

    // 1) Basic attack: the attacker gets one 1049 matching the S2C_DamageResult; the near stranger b (not in a party
    //    with a) and the far player get none (hitparty: strangers never see another player's damage).
    //    Repeated (bounded) until a critical is observed: flags bit0 must follow DamageResult.isCritical every time.
    bool sawCrit = false, sawNormal = false;
    for (int i = 0; i < 400 && !(sawCrit && sawNormal); ++i) {
        m->hp = m->maxHp;
        pa->lastAttackTime = 0;
        const size_t mk = g_net.Mark();
        Attack(a, m->id);
        const auto ev = g_net.Since(mk);
        const auto dr = Of(ev, a, PacketType::S2C_DamageResult);
        CHECK(dr.size() == 1);
        if (dr.size() != 1) break;
        const S2C_DamageResult d = As<S2C_DamageResult>(dr[0]);
        if (d.damage <= 0) { CHECK(AnyOf(ev, PacketType::S2C_HitEvent) == 0); continue; }
        const S2C_HitEvent h = One(ev, a);
        CHECK(h.attackerId == a && h.attackerKind == (uint8_t)HitEntityKind::Player);
        CHECK(h.targetId == m->id && h.targetKind == (uint8_t)HitEntityKind::Monster);
        // The applied result (after the monster's defense), not the pre-defense roll in S2C_DamageResult.
        CHECK(h.damage == m->maxHp - m->hp);
        CHECK(h.damage == (std::max)(1, d.damage - m->defense / 2));
        CHECK((h.flags & HitEventRules::Skill) == 0);
        CHECK(((h.flags & HitEventRules::Critical) != 0) == (d.isCritical != 0));
        CHECK(Of(ev, b, PacketType::S2C_HitEvent).empty());
        CHECK(Of(ev, c, PacketType::S2C_HitEvent).empty());
        CHECK(!Disconnected(ev));
        (d.isCritical ? sawCrit : sawNormal) = true;
    }
    CHECK(sawCrit);
    CHECK(sawNormal);

    // 2) Skill hit: bit1 set.
    {
        m->hp = m->maxHp;
        const int32_t skillHp0 = m->hp;
        pa->mp = pa->currentStats.maxMp;
        pa->vitals.mp = pa->vitals.maxMp;
        for (auto& s : pa->skills) if (s.skillId == 1) s.lastUsedTime = 0;
        const size_t mk = g_net.Mark();
        Cast(a, 1, m->id);
        const auto ev = g_net.Since(mk);
        const auto dr = Of(ev, a, PacketType::S2C_DamageResult);
        CHECK(dr.size() == 1);
        if (dr.size() == 1 && As<S2C_DamageResult>(dr[0]).damage > 0) {
            const S2C_DamageResult d = As<S2C_DamageResult>(dr[0]);
            const S2C_HitEvent h = One(ev, a);
            CHECK(h.attackerId == a && h.targetId == m->id && h.damage == skillHp0 - m->hp);
            CHECK(h.damage == (std::max)(1, (int32_t)d.damage - m->defense / 2));
            CHECK((h.flags & HitEventRules::Skill) != 0);
            CHECK(((h.flags & HitEventRules::Critical) != 0) == (d.isCritical != 0));
            const S2C_HitEvent observer = One(ev, b);
            CHECK(observer.attackerId == h.attackerId && observer.attackerKind == h.attackerKind);
            CHECK(observer.targetId == h.targetId && observer.targetKind == h.targetKind);
            CHECK(observer.damage == 0 && observer.flags == h.flags);
            CHECK(Of(ev, c, PacketType::S2C_HitEvent).empty());
        } else CHECK(false);
    }

    // 2b) Visual-only observer frame uses existing flags and exact 15B syntax. It changes no HP, never
    //     sends beyond AOI, and is droppable under the same backpressure as private damage labels.
    {
        const int32_t hp0 = m->hp;
        size_t mk = g_net.Mark();
        P::Present(a, m->id, 37, true, true);
        auto ev = g_net.Since(mk);
        const S2C_HitEvent privateHit = One(ev, a), visualHit = One(ev, b);
        CHECK(privateHit.damage == 37 && privateHit.flags == (HitEventRules::Critical | HitEventRules::Skill));
        CHECK(visualHit.damage == 0 && visualHit.flags == privateHit.flags);
        CHECK(visualHit.attackerId == a && visualHit.targetId == m->id);
        CHECK(Of(ev, c, PacketType::S2C_HitEvent).empty());
        CHECK(m->hp == hp0);
        CHECK(AnyOf(ev, PacketType::S2C_DamageResult) == 0 && AnyOf(ev, PacketType::S2C_CombatEvent) == 0);

        // fxobs: a basic (non-Skill) hit never reaches a stranger, critical or not; involved still gets it.
        mk = g_net.Mark();
        P::Present(a, m->id, 39, false, true);
        ev = g_net.Since(mk);
        CHECK(One(ev, a).damage == 39 && One(ev, a).flags == HitEventRules::Critical);
        CHECK(Of(ev, b, PacketType::S2C_HitEvent).empty());
        CHECK(Of(ev, c, PacketType::S2C_HitEvent).empty());
        // Non-critical Skill: stranger copy carries exactly the Skill flag, damage 0, and exactly one 1049.
        mk = g_net.Mark();
        P::Present(a, m->id, 40, true, false);
        ev = g_net.Since(mk);
        CHECK(Of(ev, b, PacketType::S2C_HitEvent).size() == 1);
        CHECK(One(ev, b).damage == 0 && One(ev, b).flags == HitEventRules::Skill);
        CHECK(One(ev, a).damage == 40);

        const uint64_t drops0 = P::HitDrops();
        P::net().GetSession(b)->queuedSendBytes = NetworkPolicy::MaxQueuedSendBytes / 2 + 1;
        mk = g_net.Mark();
        P::Present(a, m->id, 38, true);
        ev = g_net.Since(mk);
        CHECK(One(ev, a).damage == 38);
        CHECK(Of(ev, b, PacketType::S2C_HitEvent).empty());
        CHECK(P::HitDrops() == drops0 + 1);
        CHECK(!Disconnected(ev));
        P::net().GetSession(b)->queuedSendBytes = 0;
        mk = g_net.Mark();
        P::Present(a, m->id, 0, true);
        CHECK(AnyOf(g_net.Since(mk), PacketType::S2C_HitEvent) == 0);
    }

    // 3) Monster hits the player (user check (a): my own damage is shown): the target gets exactly one 1049 with
    //    targetKind Player, its own id, attacker the monster, damage = HP actually removed. Stranger b sees nothing.
    {
        PlayerEntity* p = Player(a);
        const int32_t hp0 = p->vitals.hp;
        CHECK(hp0 > 10);
        const size_t mk = g_net.Mark();
        P::MonsterHit(a, 7, m->id);
        const auto ev = g_net.Since(mk);
        const S2C_HitEvent h = One(ev, a);
        CHECK(h.attackerId == m->id && h.attackerKind == (uint8_t)HitEntityKind::Monster);
        CHECK(h.targetId == a && h.targetKind == (uint8_t)HitEntityKind::Player);
        CHECK(h.damage == hp0 - p->vitals.hp && h.damage > 0);
        CHECK(h.flags == 0);
        CHECK(Of(ev, b, PacketType::S2C_HitEvent).empty());
        CHECK(Of(ev, c, PacketType::S2C_HitEvent).empty());
    }

    // 3b) hitparty: a and b form a party (b still near, c far and partyless). b now gets the same 1049 for a's hit on
    //     the monster and for the monster's hit on a; c still none.
    CHECK(P::PartyUp(a, b));
    {
        const size_t mk = g_net.Mark();
        P::Present(a, m->id, 41, true);
        const auto ev = g_net.Since(mk);
        const S2C_HitEvent own = One(ev, a), party = One(ev, b);
        CHECK(own.damage == 41 && own.flags == HitEventRules::Skill);
        CHECK(std::memcmp(&own, &party, sizeof(own)) == 0);
        CHECK(Of(ev, c, PacketType::S2C_HitEvent).empty());
    }
    {
        m->hp = m->maxHp;
        pa->lastAttackTime = 0;
        bool got = false;
        for (int i = 0; i < 50 && !got; ++i) {
            m->hp = m->maxHp;
            pa->lastAttackTime = 0;
            const size_t mk = g_net.Mark();
            Attack(a, m->id);
            const auto ev = g_net.Since(mk);
            const auto dr = Of(ev, a, PacketType::S2C_DamageResult);
            if (dr.size() != 1 || As<S2C_DamageResult>(dr[0]).damage <= 0) continue;
            const S2C_HitEvent h = One(ev, a);
            const S2C_HitEvent hb = One(ev, b);
            CHECK(std::memcmp(&hb, &h, sizeof(h)) == 0);
            CHECK(Of(ev, c, PacketType::S2C_HitEvent).empty());
            got = true;
        }
        CHECK(got);
        const int32_t hp0 = pa->vitals.hp;
        const size_t mk = g_net.Mark();
        P::MonsterHit(a, 7, m->id);
        const auto ev = g_net.Since(mk);
        const S2C_HitEvent h = One(ev, a);
        CHECK(h.targetId == a && h.targetKind == (uint8_t)HitEntityKind::Player && h.damage == hp0 - pa->vitals.hp);
        const S2C_HitEvent hb = One(ev, b);
        CHECK(std::memcmp(&hb, &h, sizeof(h)) == 0);
        CHECK(Of(ev, c, PacketType::S2C_HitEvent).empty());
    }

    // 4) Zero damage: no 1049 to anyone (monster hit of 0; GM /god absorbs the hit).
    {
        size_t mk = g_net.Mark();
        P::MonsterHit(a, 0, m->id);
        CHECK(AnyOf(g_net.Since(mk), PacketType::S2C_HitEvent) == 0);
        PlayerEntity* p = Player(a);
        p->gmGod = true;
        mk = g_net.Mark();
        P::MonsterHit(a, 50, m->id);
        CHECK(AnyOf(g_net.Since(mk), PacketType::S2C_HitEvent) == 0);
        p->gmGod = false;
    }

    // 5) Lethal hit: every recipient's 1049 is queued BEFORE the monster-die frame (the client drops a hit whose
    //    target was already removed); the label carries the applied damage (HP actually removed, after defense).
    {
        m->hp = 1;
        pa->lastAttackTime = 0;
        const uint32_t mid = m->id;
        const size_t mk = g_net.Mark();
        Attack(a, mid);
        P::SettleWorld();
        const auto ev = g_net.Since(mk);
        for (uint32_t who : { a, b }) {
            int hitAt = -1, dieAt = -1;
            for (int i = 0; i < (int)ev.size(); ++i) {
                const auto& e = ev[i];
                if (e.kind != NetEvent::Kind::Packet || e.session != who) continue;
                if (e.type == PacketType::S2C_HitEvent && hitAt < 0) hitAt = i;
                if ((e.type == PacketType::S2C_MonsterDie || e.type == PacketType::S2C_MonsterDie64) && dieAt < 0) dieAt = i;
            }
            std::printf("[ORDER] session %u: 1049 at %d, die at %d\n", who, hitAt, dieAt);
            CHECK(hitAt >= 0 && dieAt >= 0 && hitAt < dieAt);
            const S2C_HitEvent h = One(ev, who);
            CHECK(h.targetId == mid && h.damage >= 1);
        }
    }
    P::Settle();

    // 6) hitparty: after b leaves the party, b (still near) gets no 1049 for a's fights; a still gets its own.
    CHECK(P::PartyLeave(b));
    {
        MonsterEntity* m2 = Alive();
        CHECK(m2 != nullptr);
        if (!m2) return;
        P::Place(a, m2->x, m2->y);
        P::Place(b, m2->x, m2->y);
        P::FlushWorld();
        const int32_t hp0 = pa->vitals.hp;
        size_t mk = g_net.Mark();
        P::MonsterHit(a, 7, m2->id);
        auto ev = g_net.Since(mk);
        CHECK(One(ev, a).damage == hp0 - pa->vitals.hp);
        CHECK(Of(ev, b, PacketType::S2C_HitEvent).empty());
        bool got = false;
        for (int i = 0; i < 50 && !got; ++i) {
            m2->hp = m2->maxHp;
            pa->lastAttackTime = 0;
            mk = g_net.Mark();
            Attack(a, m2->id);
            ev = g_net.Since(mk);
            const auto dr = Of(ev, a, PacketType::S2C_DamageResult);
            if (dr.size() != 1 || As<S2C_DamageResult>(dr[0]).damage <= 0) continue;
            One(ev, a);
            CHECK(Of(ev, b, PacketType::S2C_HitEvent).empty());
            got = true;
        }
        CHECK(got);
        mk = g_net.Mark();
        P::Present(a, m2->id, 43, true);
        ev = g_net.Since(mk);
        CHECK(One(ev, a).damage == 43);
        const S2C_HitEvent formerPartyVisual = One(ev, b);
        CHECK(formerPartyVisual.damage == 0 && formerPartyVisual.flags == HitEventRules::Skill);
        CHECK(formerPartyVisual.attackerId == a && formerPartyVisual.targetId == m2->id);
        CHECK(Of(ev, c, PacketType::S2C_HitEvent).empty());
    }
}

static void RunBuild1()
{
    const uint32_t a = Join("hit1_a", "HitOneA");
    const uint32_t b = Join("hit1_b", "HitOneB");
    CHECK(Player(a) && Player(b));
    if (!Player(a) || !Player(b)) return;
    CHECK(!P::Build2Widths(a) && !P::Build2Widths(b));
    MonsterEntity* m = Alive();
    CHECK(m != nullptr);
    if (!m) return;
    P::Place(a, m->x, m->y);
    P::Place(b, m->x, m->y);
    P::FlushWorld();
    int damaged = 0;
    for (int i = 0; i < 20; ++i) {
        m->hp = m->maxHp;
        Player(a)->lastAttackTime = 0;
        const size_t mk = g_net.Mark();
        Attack(a, m->id);
        const auto ev = g_net.Since(mk);
        const auto dr = Of(ev, a, PacketType::S2C_DamageResult);
        CHECK(dr.size() == 1);
        if (dr.size() == 1 && As<S2C_DamageResult>(dr[0]).damage > 0) ++damaged;
        CHECK(AnyOf(ev, PacketType::S2C_HitEvent) == 0);
    }
    CHECK(damaged > 0);
    {
        const size_t mk = g_net.Mark();
        P::Present(a, m->id, 37, true, true);
        CHECK(AnyOf(g_net.Since(mk), PacketType::S2C_HitEvent) == 0);
    }
    const size_t mk = g_net.Mark();
    P::MonsterHit(a, 7, m->id);
    CHECK(AnyOf(g_net.Since(mk), PacketType::S2C_HitEvent) == 0);
    P::Settle();
}

// ---- chase speed (user rule 2026-12-30): run (3.0) escapes, walk (1.5) cannot ----
// Simulated AI steps (dt 0.1 s) of one aggroed monster starting 2 tiles behind a player who moves straight away.
// GM /god keeps the player alive (each landed attack is still counted by the test seam, before the god check).
static bool Lane(float& x0, float& y)
{
    const float len = 35.0f;  // monster path: run ~26 tiles before deaggro, walk 1.5 * 20 = 30
    float best = 0.0f;
    for (float yy = 2.5f; yy < (float)::world::H() - 2.0f; yy += 1.0f) {
        float runStart = -1.0f;
        for (float xx = 1.5f; xx < (float)::world::W() - 1.0f; xx += 0.1f) {
            const bool ok = mmo::world::StandableHere(xx, yy, TerrainCollision::kMonster) && !MonsterManager::InSafeZone(xx, yy);
            if (!ok) { runStart = -1.0f; continue; }
            if (runStart < 0.0f) runStart = xx;
            best = (std::max)(best, xx - runStart);
            if (xx - runStart >= len) { x0 = runStart; y = yy; return true; }
        }
    }
    std::printf("[CHASE] no %.0f-tile lane (longest %.1f)\n", len, best);
    return false;
}
struct ChaseOut { bool deaggro; float finalDist, maxDist; uint64_t hits; int hitsOutOfRange; float seconds, monsterTravel; };
static ChaseOut Chase(uint32_t sid, MonsterEntity& m, float x0, float y, float speed, float seconds)
{
    PlayerEntity* p = Player(sid);
    m.x = x0; m.y = y; m.patrolX = x0; m.patrolY = y;
    m.aggroTarget = sid;
    m.lastAttackTime = 0;
    p->x = x0 + 2.0f; p->y = y;
    ChaseOut o{ false, 0.0f, 0.0f, 0, 0, 0.0f, 0.0f };
    const float dt = 0.1f;
    const int steps = (int)(seconds / dt + 0.5f);
    for (int i = 0; i < steps; ++i) {
        p->x += speed * dt;
        const float dist = std::hypot(p->x - m.x, p->y - m.y);
        const uint64_t before = P::MonsterHits();
        m.lastAttackTime = 0;  // cooldown is wall-clock: let every in-range step attack
        MonsterManager::GetInstance().StepMonsterAiForTest(m, mmo::platform::NowMs(), dt);
        const uint64_t landed = P::MonsterHits() - before;
        o.hits += landed;
        if (landed && dist > ATTACK_RANGE) ++o.hitsOutOfRange;
        o.seconds = (i + 1) * dt;
        if (m.aggroTarget == 0) { o.deaggro = true; break; }
    }
    o.monsterTravel = m.x - x0;
    o.finalDist = std::hypot(p->x - m.x, p->y - m.y);
    return o;
}
static void RunChase()
{
    const uint32_t a = Join("chase_a", "ChaseA");
    PlayerEntity* p = Player(a);
    CHECK(p != nullptr);
    if (!p) return;
    MonsterEntity* m = Alive();
    CHECK(m != nullptr);
    if (!m) return;
    float x0 = 0, y = 0;
    const bool lane = Lane(x0, y);
    CHECK(lane);
    if (!lane) return;
    std::printf("[CHASE] lane x0=%.1f y=%.1f chase=%.2f\n", x0, y, MonsterManager::MONSTER_CHASE_SPEED);
    p->gmGod = true;
    CHECK(MonsterManager::MONSTER_CHASE_SPEED > 1.5f && MonsterManager::MONSTER_CHASE_SPEED < 3.0f);

    // Run (3.0 u/s): the gap grows ~1 u/s, so within 20 s the player leaves attack range and passes 15 -> deaggro.
    const ChaseOut run = Chase(a, *m, x0, y, 3.0f, 20.0f);
    std::printf("[CHASE] run: deaggro=%d final=%.2f hits=%llu out-of-range-hits=%d\n", run.deaggro, run.finalDist,
                (unsigned long long)run.hits, run.hitsOutOfRange);
    CHECK(run.deaggro);
    CHECK(run.finalDist >= MONSTER_DEAGGRO_RANGE);
    CHECK(run.hitsOutOfRange == 0);
    CHECK(run.hits <= 1);
    // The escape is the speed gap itself, not the terrain: deaggro after ~(15 - 2.3) / (3.0 - chase) s (13 s at 2.0)
    // while the monster is still chasing on the open lane (never blocked at its end).
    std::printf("[CHASE] run: seconds=%.1f monster-travel=%.1f\n", run.seconds, run.monsterTravel);
    CHECK(run.seconds <= 14.5f);
    CHECK(run.monsterTravel < 35.0f - 0.5f);  // only the very first step can still be within ATTACK_RANGE

    // Walk (1.5 u/s): the monster keeps up; never deaggroes, ends within reach and keeps landing attacks.
    const ChaseOut walk = Chase(a, *m, x0, y, 1.5f, 20.0f);
    std::printf("[CHASE] walk: deaggro=%d final=%.2f hits=%llu out-of-range-hits=%d\n", walk.deaggro, walk.finalDist,
                (unsigned long long)walk.hits, walk.hitsOutOfRange);
    CHECK(!walk.deaggro);
    CHECK(m->aggroTarget == a);
    CHECK(walk.finalDist <= ATTACK_RANGE + 1.5f * 0.1f + 1e-3f);
    CHECK(walk.hits >= 10);
    CHECK(walk.hitsOutOfRange == 0);
    m->aggroTarget = 0;
    p->gmGod = false;
}

int main(int argc, char** argv)
{
    if (argc < 3) { std::printf("usage: gameserver_hitevent_tests <b2|b1> <scratch dir>\n"); return 2; }
    const std::string mode = argv[1];
    if (mode != "b2" && mode != "b1" && mode != "chase") { std::printf("bad mode\n"); return 2; }
    const uint32_t build = mode == "b1" ? 1u : 2u;
    g_helloBuild = build;
    const std::string db = std::string(argv[2]) + "/gameserver_hitevent_" + mode + ".db";
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    if (!P::Start(db, build)) { std::printf("FAIL: Initialize failed\n"); return 1; }
    if (mode == "chase") RunChase(); else if (build == 2) RunBuild2(); else RunBuild1();
    P::Shutdown();
    std::printf("gameserver_hitevent_tests %s: %d checks passed, %d failed\n", mode.c_str(), g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
