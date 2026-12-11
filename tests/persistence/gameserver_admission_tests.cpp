// WrongMap admission (owner: Claude). Usage: gameserver_admission_tests <scratch dir> [phase]
#define MMO_GAMESERVER_TEST_SEAM 1
#define MMO_GAMESERVER_FAKE_NETWORK 1
// Compile the Gateway-authority calls of GameServer against the fake transport.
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

using namespace mmo;

// A character durably placed on map M must not enter a server of map N != M (421 "Character is on another map", no
// EnterWorld, lease released at once, row untouched). mapId 0 (legacy, unassigned) and new characters are accepted.
// GameServer is a process-wide singleton: each server lifetime (one map id) runs as a child process on a shared DB.

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); std::fflush(stdout); } } while (0)

struct GameServerTestPeer {
    static GameServer& gs() { return GameServer::GetInstance(); }
    static NetworkManager& net() { return NetworkManager::GetInstance(); }
    static bool Start(const std::string& db, uint32_t mapId)
    {
        GameServer::Options o;
        o.allowUnpinnedCapsForTest = true;  // suites exercise non-release capability versions
        o.dbPath = db;
        o.kdfIterations = 1000;
        o.monsters = 2;
        o.seed = 7;
        o.nodeId = 1;
        o.bootId = 0x5678;
        o.mapId = mapId;
        return gs().Initialize(o);
    }
    static void Settle(int rounds = 4)
    {
        for (int i = 0; i < rounds; i++) { gs().PumpIngress(); gs().persistence->Flush(); }
        gs().PumpIngress();
    }
    static void Shutdown() { gs().ShutdownGracefully(); }
    static uint32_t MapId() { return gs().mapContext.mapId; }
};
using P = GameServerTestPeer;

static PlayerEntity* Player(uint32_t sid) { return PlayerManager::GetInstance().GetPlayer(sid); }

template <typename T>
static T As(const NetEvent& e)
{
    T t{};
    std::memcpy(&t, e.payload.data(), (std::min)(sizeof(T), e.payload.size()));
    return t;
}
static int Count(const std::vector<NetEvent>& v, uint32_t sid, PacketType t)
{
    int n = 0;
    for (const auto& e : v) if (e.kind == NetEvent::Kind::Packet && e.session == sid && e.type == t) n++;
    return n;
}
static std::vector<uint32_t> Errors(const std::vector<NetEvent>& v, uint32_t sid)
{
    std::vector<uint32_t> out;
    for (const auto& e : v)
        if (e.kind == NetEvent::Kind::Packet && e.session == sid && e.type == PacketType::S2C_Error)
            out.push_back(As<S2C_Error>(e).errorCode);
    return out;
}

// Register (UsernameTaken on later phases is fine), login, select-or-create `charName`.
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
static void Leave(uint32_t sid)
{
    P::net().InjectDisconnect(sid);
    P::Settle(8);
}

static std::unique_ptr<persist::IGameStore> Side(const std::string& db)
{
    std::string err;
    return store::OpenGameStore(db, 1000, err);
}
// Another node (2, 77) takes the character lease (TTL 30 s, so Ok means it was RELEASED, not expired), then frees it.
static persist::Error SideAcquire(const std::string& db, int64_t cid)
{
    auto side = Side(db);
    if (!side) return persist::Error::NotFound;
    auto r = side->AcquireCharacterLease(cid, store::NodeIdentity{ 2, 77 }, 30000);
    if (!r) return r.error();
    side->ReleaseCharacterLease(persist::CharacterFence{ cid, { 2, 77 }, r.value().epoch });
    return persist::Error::Ok;
}
static int64_t CharId(const std::string& db, const char* user, const char* name)
{
    auto side = Side(db);
    if (!side) return 0;
    auto acc = side->VerifyLogin(user, "password1");
    if (!acc) return 0;
    auto list = side->ListCharacters(acc.value());
    if (!list) return 0;
    for (const auto& c : list.value()) if (c.name == name) return c.id;
    return 0;
}
static int32_t DbMap(const std::string& db, int64_t cid)
{
    auto side = Side(db);
    if (!side) return -1;
    auto r = side->LoadCharacter(cid);
    return r ? r.value().mapId : -1;
}

// Entered normally: CharacterCreated, no error, player in the world.
static void ExpectEntered(const std::vector<NetEvent>& ev, uint32_t sid)
{
    CHECK(Errors(ev, sid).empty());
    CHECK(Count(ev, sid, PacketType::S2C_CharacterCreated) == 1);
    CHECK(Player(sid) && Player(sid)->characterCreated);
}

// Phase 1 (map 1): alice creates Alice and logs out.
static void Phase1(const std::string& db)
{
    CHECK(P::MapId() == 1);
    size_t mk = g_net.Mark();
    const uint32_t a = Join("alice", "Alice");
    ExpectEntered(g_net.Since(mk), a);
    Leave(a);
}

// Phase 2 (map 2): (a) Alice (map 1) refused; (c) legacy Carol (map 0) accepted; (d) new Bob created on map 2.
static void Phase2(const std::string& db)
{
    CHECK(P::MapId() == 2);
    const int64_t alice = CharId(db, "alice", "Alice");
    CHECK(alice != 0);

    // (a)
    size_t mk = g_net.Mark();
    const uint32_t a = Join("alice", "Alice");
    auto ev = g_net.Since(mk);
    const auto errs = Errors(ev, a);
    CHECK(errs.size() == 1 && errs[0] == 421);
    CHECK(Count(ev, a, PacketType::S2C_CharacterCreated) == 0);
    CHECK(Count(ev, a, PacketType::S2C_MapData) == 0);
    CHECK(!Player(a) || !Player(a)->characterCreated);
    CHECK(SideAcquire(db, alice) == persist::Error::Ok);  // released at once, server still running, no TTL wait
    CHECK(DbMap(db, alice) == 1);
    // A retry on the same session is refused the same way (no state left behind by the first refusal).
    mk = g_net.Mark();
    C2S_CreateCharacter cc{};
    mmo::platform::CopyStr(cc.name, "Alice");
    cc.characterClass = (uint8_t)CharacterClass::Warrior;
    P::net().Inject(a, PacketType::C2S_CreateCharacter, cc);
    P::Settle();
    ev = g_net.Since(mk);
    const auto errs2 = Errors(ev, a);
    CHECK(errs2.size() == 1 && errs2[0] == 421);
    CHECK(Count(ev, a, PacketType::S2C_CharacterCreated) == 0);
    CHECK(SideAcquire(db, alice) == persist::Error::Ok);
    Leave(a);
    CHECK(DbMap(db, alice) == 1);

    // (c) mapId 0 row: accepted, and the next save places it on this map.
    const int64_t carol = CharId(db, "carol", "Carol");
    CHECK(carol != 0 && DbMap(db, carol) == 0);
    mk = g_net.Mark();
    const uint32_t c = Join("carol", "Carol");
    ExpectEntered(g_net.Since(mk), c);
    CHECK(SideAcquire(db, carol) == persist::Error::LeaseHeld);  // online here
    Leave(c);
    CHECK(DbMap(db, carol) == 2);

    // (d) new character on map 2.
    mk = g_net.Mark();
    const uint32_t b = Join("bob", "Bob");
    ExpectEntered(g_net.Since(mk), b);
    const int64_t bob = CharId(db, "bob", "Bob");
    CHECK(bob != 0 && DbMap(db, bob) == 2);  // saved right after creation
    Leave(b);
    CHECK(DbMap(db, bob) == 2);
    CHECK(SideAcquire(db, bob) == persist::Error::Ok);
}

// Phase 3 (map 1): (b) Alice enters normally; Bob (map 2) is refused here.
static void Phase3(const std::string& db)
{
    CHECK(P::MapId() == 1);
    const int64_t alice = CharId(db, "alice", "Alice");
    size_t mk = g_net.Mark();
    const uint32_t a = Join("alice", "Alice");
    ExpectEntered(g_net.Since(mk), a);
    CHECK(SideAcquire(db, alice) == persist::Error::LeaseHeld);
    Leave(a);
    CHECK(DbMap(db, alice) == 1);
    CHECK(SideAcquire(db, alice) == persist::Error::Ok);

    const int64_t bob = CharId(db, "bob", "Bob");
    mk = g_net.Mark();
    const uint32_t b = Join("bob", "Bob");
    auto ev = g_net.Since(mk);
    const auto errs = Errors(ev, b);
    CHECK(errs.size() == 1 && errs[0] == 421);
    CHECK(Count(ev, b, PacketType::S2C_CharacterCreated) == 0);
    CHECK(SideAcquire(db, bob) == persist::Error::Ok);
    Leave(b);
    CHECK(DbMap(db, bob) == 2);
}

static std::string ResultPath(const std::string& dir, int n) { return dir + "/gs_admission_" + std::to_string(n) + ".result"; }

static int RunPhase(int n, const std::string& dir)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string db = dir + "/gameserver_admission.db";
    const uint32_t map = n == 2 ? 2u : 1u;
    if (!P::Start(db, map)) { std::printf("FAIL phase %d: Initialize failed\n", n); return 1; }
    if (n == 1) Phase1(db);
    else if (n == 2) Phase2(db);
    else if (n == 3) Phase3(db);
    P::Shutdown();
    if (FILE* fp = std::fopen(ResultPath(dir, n).c_str(), "w")) { std::fprintf(fp, "%d %d\n", g_pass, g_fail); std::fclose(fp); }
    std::printf("phase %d: %d passed, %d failed\n", n, g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}

static int RunChild(const char* self, const std::string& dir, int n)
{
    std::remove(ResultPath(dir, n).c_str());
    std::string cmd = "\"" + std::string(self) + "\" \"" + dir + "\" " + std::to_string(n);
#ifdef _WIN32
    cmd = "\"" + cmd + "\"";
#endif
    return std::system(cmd.c_str());
}

int main(int argc, char** argv)
{
    if (argc < 2) { std::printf("usage: gameserver_admission_tests <scratch dir> [phase]\n"); return 2; }
    const std::string dir = argv[1];
    if (argc >= 3) return RunPhase(std::atoi(argv[2]), dir);
    const std::string db = dir + "/gameserver_admission.db";
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((db + sfx).c_str());
    int pass = 0, fail = 0;
    for (int n = 1; n <= 3; n++) {
        if (n == 2) {
            // Alice is on map 1 after phase 1. Legacy Carol: a row with map_id 0 written straight to the store.
            const int64_t alice = CharId(db, "alice", "Alice");
            if (alice != 0 && DbMap(db, alice) == 1) pass++; else { fail++; std::printf("FAIL: Alice not saved on map 1\n"); }
            auto side = Side(db);
            bool ok = false;
            if (side) {
                auto acc = side->CreateAccount("carol", "password1");
                auto cid = acc ? side->CreateCharacter(acc.value(), "Carol", (int32_t)CharacterClass::Warrior)
                               : persist::Result<persist::CharacterId>(persist::Error::NotFound);
                if (cid) {
                    auto rec = side->LoadCharacter(cid.value());
                    if (rec) {
                        auto r = rec.value();
                        r.mapId = 0;
                        ok = (bool)side->SaveCharacter(r) && DbMap(db, cid.value()) == 0;
                    }
                }
            }
            if (ok) pass++; else { fail++; std::printf("FAIL: could not write legacy Carol\n"); }
        }
        const int rc = RunChild(argv[0], dir, n);
        int p = 0, f = 0;
        bool have = false;
        if (FILE* fp = std::fopen(ResultPath(dir, n).c_str(), "r")) { have = std::fscanf(fp, "%d %d", &p, &f) == 2; std::fclose(fp); }
        if (!have || rc != 0) { std::printf("FAIL phase %d: no result / exit %d\n", n, rc); f++; }
        pass += p;
        fail += f;
    }
    std::printf("gameserver_admission_tests: %d checks passed, %d failed\n", pass, fail);
    return fail == 0 ? 0 : 1;
}
