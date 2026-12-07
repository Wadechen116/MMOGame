#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "StoreFactory.h"
#include "../Platform/Platform.h"
#include <cstring>
#include <ctime>
#include <fstream>
#include <Protocol.h>
#include <Constants.h>
#include <GameTypes.h>
#include <ItemRules.h>
#include "GameData.h"
#include "../Network/NetworkManager.h"
#include "PersistenceService.h"
#include "SaveCoordinator.h"
#include "GuildReconcile.h"
#include "GuildCache.h"
#include <random>
#include "Aoi.h"
#include "TickMetrics.h"
#include <atomic>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <string>
#include <algorithm>
#include <cmath>
#include <cstdio>

class GameServer
{
public:
    static GameServer& GetInstance()
    {
        static GameServer instance;
        return instance;
    }

    struct Options
    {
        uint16_t port = SERVER_PORT;
        std::string dbPath;
        uint32_t kdfIterations = 600000;
        int monsters = -1;        // -1 = the normal spawn table; N = first N entries of it (0 = none)
        uint32_t seed = 0;        // 0 = time-based; otherwise deterministic spawns and AI randomness
        bool verbose = false;     // per-packet logs
        int mapSize = MAP_WIDTH;
        uint32_t mapId = 1;       // map content this process serves (D9: one MapService process = one map instance)
        std::string instanceId = "1"; // instance/channel of that map, unique per deployment
        bool spawnRandom = false; // load-test fixture: place players at random positions on the whole map  // square world edge in tiles; > LEGACY_TILE_DUMP_MAX tiles: no full tile dump
    };

    bool Initialize(const Options& opt)
    {
        const uint16_t port = opt.port;
        dbPath = opt.dbPath;
        const uint32_t kdfIterations = opt.kdfIterations;
        verbose = opt.verbose;
        world::g_width = world::g_height = opt.mapSize;
        spawnRandom = opt.spawnRandom;
        mapContext.mapId = opt.mapId;
        mapContext.instanceId = opt.instanceId;
        printf("[MAP] map_id=%u instance_id=%s\n", mapContext.mapId, mapContext.instanceId.c_str());
        spawnRng.seed(opt.seed ? opt.seed : (uint32_t)time(nullptr));
        aoi = mmo::core::AoiGrid(world::W(), world::H(), AOI_CELL);
        srand(opt.seed ? opt.seed : (unsigned int)time(nullptr));
        printf("[FIXTURE] monsters=%d seed=%u verbose=%d tick_hz=%d map=%dx%d aoi_cell=%.0f spawn_random=%d\n", opt.monsters, opt.seed, (int)opt.verbose, TICK_HZ, opt.mapSize, opt.mapSize, AOI_CELL, (int)opt.spawnRandom);

        mmo::persist::PersistenceService::Config cfg;
        cfg.dbPath = dbPath;
        cfg.kdfIterations = kdfIterations;
        // --db accepts a file path, sqlite:<path> or postgres:<conninfo without password> (see StoreFactory.h).
        {
            const std::string url = dbPath;
            const uint32_t kdf = kdfIterations;
            cfg.opener = [url, kdf](std::string& error) { return mmo::store::OpenGameStore(url, kdf, error); };
        }
        auto svc = mmo::persist::PersistenceService::Start(cfg);
        if (!svc)
        {
            printf("[PERSIST] FAILED to open db=%s error=%s\n", DbForLog().c_str(), mmo::persist::ToString(svc.error()));
            return false;
        }
        persistence = std::move(svc.value());
        saves = std::make_unique<mmo::core::SaveCoordinator>(*persistence);
        printf("[PERSIST] ready db=%s schema=%d\n", DbForLog().c_str(), persistence->SchemaVersion());
        listenPort = port;

        ItemDatabase::GetInstance().Initialize();
        MonsterManager::GetInstance().Initialize(opt.monsters);

        auto& network = NetworkManager::GetInstance();
        network.onConnect = std::bind(&GameServer::OnConnect, this, std::placeholders::_1);
        network.onReceive = std::bind(&GameServer::OnReceive, this, std::placeholders::_1, std::placeholders::_2, std::placeholders::_3, std::placeholders::_4);
        network.onDisconnect = std::bind(&GameServer::OnDisconnect, this, std::placeholders::_1);

        return network.Initialize(port);
    }

    // Returns the process exit code: 0 when everything is durable, 3 when snapshots had to be quarantined.
    int Run()
    {
        printf("MMO Game Server started on port %u\n", (unsigned)listenPort);
        printf("Press Ctrl+C to stop.\n");

        uint64_t lastHeartbeatCheck = 0;
        uint64_t lastAutosave = mmo::platform::NowMs();
        uint64_t nextTick = mmo::platform::NowMs();
        metrics.Reset(nextTick);

        while (!stopRequested.load())
        {
            // Sleep only until the next tick or until the network has something for us.
            uint64_t now = mmo::platform::NowMs();
            if (now < nextTick) NetworkManager::GetInstance().WaitForEvents((uint32_t)(nextTick - now));
            const uint64_t ingressStart = mmo::platform::NowUs();
            NetworkManager::GetInstance().Update();  // inputs are applied on arrival; their broadcast waits for the tick
            ProcessPersistenceReplies();
            ReconcileStale(mmo::platform::NowMs(), false);
            saves->Retry(mmo::platform::NowMs(), false);
            metrics.Ingress(mmo::platform::NowUs() - ingressStart);

            now = mmo::platform::NowMs();
            if (now < nextTick) continue;

            // Fixed-rate simulation tick. If we fell behind by more than a few ticks, drop the backlog instead of
            // running a burst (a burst would add latency for everyone).
            if (now - nextTick > TICK_MS * 4)
            {
                metrics.DroppedTime(now - nextTick);
                nextTick = now;
            }
            const uint64_t tickStart = mmo::platform::NowUs();
            metrics.Late(now - nextTick);  // how late this tick started vs its schedule
            nextTick += TICK_MS;
            tickIndex++;

            MonsterManager::GetInstance().Update();
            ExpireGroundItems(now);
            FlushWorldSync();

            if (now - lastAutosave >= AUTOSAVE_INTERVAL_MS)
            {
                AutosaveDirty();
                lastAutosave = now;
            }
            if (now - lastHeartbeatCheck > HEARTBEAT_INTERVAL_MS)
            {
                CheckTimeouts();
                lastHeartbeatCheck = now;
            }

            const uint64_t tickUs = mmo::platform::NowUs() - tickStart;
            metrics.Tick(tickUs, tickUs > TICK_MS * 1000);
            if (now - metrics.WindowStartMs() >= METRICS_INTERVAL_MS) EmitMetrics(now);
        }

        return ShutdownGracefully();
    }

    // Safe to call from a console control handler thread.
    static void RequestStop() { stopRequested.store(true); }

private:
    static constexpr uint64_t AUTOSAVE_INTERVAL_MS = 60000;
    static constexpr int TICK_HZ = 30;
    static constexpr uint64_t TICK_MS = 1000 / TICK_HZ;  // 33 ms
    static constexpr uint64_t METRICS_INTERVAL_MS = 10000;
    static constexpr float AOI_CELL = 16.0f;
    static constexpr size_t LEGACY_TILE_DUMP_MAX = 256 * 256;  // 64 KiB tile packet

    bool verbose = false;
    uint64_t tickIndex = 0;
    mmo::core::TickMetrics metrics;
    // World sync (AOI). Players are keyed by session id. Monsters are not in the AOI yet (legacy protocol has
    // no monster leave/move packet; they move to the AOI with protocol v2).
    mmo::core::AoiGrid aoi{ (float)MAP_WIDTH, (float)MAP_HEIGHT, AOI_CELL };  // rebuilt in Initialize for --map-size
    mmo::core::InterestManager interest{ 1 };
    std::unordered_map<uint32_t, uint8_t> movedThisTick;
    struct Outbox { std::shared_ptr<NetworkSession> session; std::vector<char> bytes; };
    std::unordered_map<uint32_t, Outbox> outbox;  // per-session frames batched during FlushWorldSync
    bool batching = false;
    bool spawnRandom = false;
    std::mt19937 spawnRng;
    struct MapContext { uint32_t mapId = 1; std::string instanceId = "1"; } mapContext;  // session -> last direction; self correction at tick end

    static inline std::atomic<bool> stopRequested{false};

    struct PendingRequest
    {
        std::weak_ptr<NetworkSession> session;
        uint32_t sessionId = 0;
        char username[32] = {};
    };

    ItemRules::GroundItems groundItems;
    uint16_t listenPort = SERVER_PORT;
    std::unique_ptr<mmo::persist::PersistenceService> persistence;
    mmo::persist::Ticket nextTicket = 1;
    std::unordered_map<mmo::persist::Ticket, PendingRequest> pending;      // ticket -> requesting session
    std::unordered_set<uint32_t> busySessions;                              // one auth/select request per session
    std::unordered_map<int64_t, uint32_t> onlineAccounts;                   // accountDbId -> sessionId
    std::unordered_map<uint32_t, mmo::persist::CharacterRecord> lastSaved;  // sessionId -> last posted save
    std::unique_ptr<mmo::core::SaveCoordinator> saves;  // owns all not-yet-durable snapshots + economy fences
    // Stale reconciliation: online characters whose snapshot was refused as StaleSnapshot and that must be
    // reloaded from the DB. SaveCoordinator holds their saves until EndReload.
    struct StaleReload
    {
        uint32_t sessionId = 0;  // session that owned the character when the reload started
        bool inflight = false;
        int failures = 0;
        uint64_t nextTry = 0;
    };
    std::unordered_map<int64_t, StaleReload> reloads;  // characterDbId -> reload state
    // Characters whose paid transaction answered Io (outcome unknown, e.g. a lost COMMIT reply): the economy fence
    // stays until the authoritative reload is applied (or the character went offline).
    std::unordered_set<int64_t> unknownOutcome;
    std::string dbPath;
    std::string DbForLog() const { return mmo::store::RedactConninfo(dbPath); }

    GameServer() : groundItems(MAX_ITEMS_PER_MAP, ITEM_DESPAWN_TIME_MS) {}

    static bool RefusedWhileReconciling(PacketType type) { return mmo::core::RefusedWhileReconciling(type); }

    void OnConnect(std::shared_ptr<NetworkSession> session)
    {
        if (verbose) printf("[CONNECT] Player connected: session %u\n", session->sessionId);
        if (verbose) printf("[CONNECT] Total players online: %zu\n", PlayerManager::GetInstance().GetPlayerCount() + 1);
    }

    void OnReceive(std::shared_ptr<NetworkSession> session, PacketType type, const char* payload, size_t size)
    {
        if (verbose) printf("[RECV] Session %u: PacketType=%u, size=%u\n", session->sessionId, (uint16_t)type, (uint32_t)size);

        // Login creates a session player; entering the world is a separate,
        // one-time transition. Gameplay is unavailable before both transitions.
        if (type != PacketType::C2S_Login && type != PacketType::C2S_Register &&
            type != PacketType::C2S_CreateCharacter && type != PacketType::C2S_Heartbeat &&
            type != PacketType::C2S_Logout)
        {
            const auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
            if (!player || !player->characterCreated) return;
            if (RefusedWhileReconciling(type) && saves->IsHeld(player->characterDbId))
            {
                // The in-memory character is stale until the DB row is reloaded: anything touching items, economy or
                // combat rewards would be lost or duplicated by the reload. Movement and chat continue.
                SendError(session, 503, "Character is resynchronizing, try again");
                return;
            }
        }

        switch (type)
        {
        case PacketType::C2S_Login:
            HandleLogin(session, payload, size);
            break;
        case PacketType::C2S_Register:
            HandleRegister(session, payload, size);
            break;
        case PacketType::C2S_CreateCharacter:
            HandleCreateCharacter(session, payload, size);
            break;
        case PacketType::C2S_Move:
            HandleMove(session, payload, size);
            break;
        case PacketType::C2S_Attack:
            HandleAttack(session, payload, size);
            break;
        case PacketType::C2S_UseSkill:
            HandleUseSkill(session, payload, size);
            break;
        case PacketType::C2S_UseItem:
            HandleUseItem(session, payload, size);
            break;
        case PacketType::C2S_EquipItem:
            HandleEquipItem(session, payload, size);
            break;
        case PacketType::C2S_Chat:
            HandleChat(session, payload, size);
            break;
        case PacketType::C2S_PickupItem:
            HandlePickupItem(session, payload, size);
            break;
        case PacketType::C2S_GuildCreate:
            HandleGuildCreate(session, payload, size);
            break;
        case PacketType::C2S_GuildJoin:
            HandleGuildJoin(session, payload, size);
            break;
        case PacketType::C2S_GuildLeave:
            HandleGuildLeave(session, payload, size);
            break;
        case PacketType::C2S_GuildChat:
            HandleGuildChat(session, payload, size);
            break;
        case PacketType::C2S_Leaderboard:
            HandleLeaderboard(session, payload, size);
            break;
        case PacketType::C2S_Heartbeat:
            HandleHeartbeat(session, payload, size);
            break;
        case PacketType::C2S_Logout:
            HandleLogout(session, payload, size);
            break;
        }
    }

    void OnDisconnect(std::shared_ptr<NetworkSession> session)
    {
        auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        const char* name = player ? player->name : "unknown";
        if (verbose) printf("[DISCONNECT] Player '%s' (session %u) disconnected\n", name, session->sessionId);
        if (verbose) printf("[DISCONNECT] Remaining players: %zu\n", PlayerManager::GetInstance().GetPlayerCount());
        HandleLogout(session, nullptr, 0);
    }

    void SendPacket(std::shared_ptr<NetworkSession> session, PacketType type, const void* payload, size_t payloadSize)
    {
        std::vector<char> buffer(sizeof(PacketHeader) + payloadSize);
        PacketHeader* header = (PacketHeader*)buffer.data();
        header->type = type;
        header->size = (uint32_t)payloadSize;
        memcpy(buffer.data() + sizeof(PacketHeader), payload, payloadSize);
        metrics.Out(1, buffer.size());
        if (batching)
        {
            // Inside a world-sync flush: frames for the same session are concatenated (the wire is a plain
            // stream of framed packets, so this is protocol-identical) and handed to the transport once per tick.
            auto& box = outbox[session->sessionId];
            if (box.bytes.empty()) box.session = session;
            box.bytes.insert(box.bytes.end(), buffer.begin(), buffer.end());
            return;
        }
        session->QueueSend(buffer.data(), buffer.size());
    }

    void FlushOutbox()
    {
        size_t sends = 0;
        for (auto& kv : outbox)
        {
            if (!kv.second.bytes.empty() && kv.second.session && kv.second.session->IsLive())
            {
                kv.second.session->QueueSend(kv.second.bytes.data(), kv.second.bytes.size());
                sends++;
            }
            kv.second.bytes.clear();  // keep capacity across ticks
            kv.second.session.reset();
        }
        metrics.Sends(sends);
    }

    void BroadcastPacket(PacketType type, const void* payload, size_t payloadSize, uint32_t excludeId = 0)
    {
        std::vector<char> buffer(sizeof(PacketHeader) + payloadSize);
        PacketHeader* header = (PacketHeader*)buffer.data();
        header->type = type;
        header->size = (uint32_t)payloadSize;
        memcpy(buffer.data() + sizeof(PacketHeader), payload, payloadSize);
        NetworkManager::GetInstance().Broadcast(buffer.data(), buffer.size(), excludeId);
        size_t receivers = PlayerManager::GetInstance().GetPlayerCount();  // estimate: logged-in sessions
        if (excludeId && receivers) receivers--;
        metrics.Out(receivers, receivers * buffer.size());
    }

    // ---------------- Auth / character selection (async via PersistenceService) ----------------

    mmo::persist::Ticket TrackRequest(const std::shared_ptr<NetworkSession>& session, const char* username = "")
    {
        mmo::persist::Ticket t = nextTicket++;
        PendingRequest req;
        req.session = session;
        req.sessionId = session->sessionId;
        mmo::platform::CopyStr(req.username, username);
        pending[t] = req;
        busySessions.insert(session->sessionId);
        return t;
    }

    void UntrackRequest(mmo::persist::Ticket t)
    {
        auto it = pending.find(t);
        if (it == pending.end()) return;
        busySessions.erase(it->second.sessionId);
        pending.erase(it);
    }

    void SendLoginResult(const std::shared_ptr<NetworkSession>& session, PacketType type, bool ok, const char* message)
    {
        S2C_LoginResult result{};
        result.success = ok ? 1 : 0;
        result.accountId = ok ? session->sessionId : 0;  // legacy: client treats accountId as its session id
        mmo::platform::CopyStr(result.message, message);
        SendPacket(session, type, &result, sizeof(result));
    }

    void SendError(const std::shared_ptr<NetworkSession>& session, uint32_t code, const char* message)
    {
        S2C_Error err{};
        err.errorCode = code;
        mmo::platform::CopyStr(err.message, message);
        SendPacket(session, PacketType::S2C_Error, &err, sizeof(err));
    }

    void HandleLogin(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        const C2S_Login* login = (const C2S_Login*)data;
        if (PlayerManager::GetInstance().GetPlayer(session->sessionId) || busySessions.count(session->sessionId))
        {
            SendLoginResult(session, PacketType::S2C_LoginResult, false, "Session already logged in");
            return;
        }
        printf("[LOGIN] Session %u: username='%s'\n", session->sessionId, login->username);
        // Admission budget: online accounts + snapshots not yet durable. Keeps core save backlog bounded if the
        // DB is failing for a long time (existing unsaved snapshots are never dropped; new logins wait).
        if (onlineAccounts.size() + saves->PendingCount() >= (size_t)MAX_PLAYERS * 2)
        {
            SendLoginResult(session, PacketType::S2C_LoginResult, false, "Server busy, try again");
            return;
        }
        mmo::persist::Ticket t = TrackRequest(session, login->username);
        if (!persistence->PostLogin(t, login->username, login->password))
        {
            UntrackRequest(t);
            SendLoginResult(session, PacketType::S2C_LoginResult, false, "Server busy, try again");
        }
    }

    void HandleRegister(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        const C2S_Register* reg = (const C2S_Register*)data;
        if (busySessions.count(session->sessionId))
        {
            SendLoginResult(session, PacketType::S2C_RegisterResult, false, "Request already in progress");
            return;
        }
        printf("[REGISTER] Session %u: username='%s'\n", session->sessionId, reg->username);
        mmo::persist::Ticket t = TrackRequest(session, reg->username);
        if (!persistence->PostRegister(t, reg->username, reg->password))
        {
            UntrackRequest(t);
            SendLoginResult(session, PacketType::S2C_RegisterResult, false, "Server busy, try again");
        }
    }

    void HandleCreateCharacter(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        const C2S_CreateCharacter* create = (const C2S_CreateCharacter*)data;
        auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        if (!player || player->characterCreated || player->accountDbId == 0 || busySessions.count(session->sessionId) ||
            create->name[0] == '\0' || create->characterClass > (uint8_t)CharacterClass::Assassin)
            return;

        printf("[CREATE_CHAR] Session %u: name='%s', class=%u\n", session->sessionId, create->name, create->characterClass);
        mmo::persist::Ticket t = TrackRequest(session);
        if (!persistence->PostSelectOrCreate(t, player->accountDbId, create->name, create->characterClass))
        {
            UntrackRequest(t);
            SendError(session, 503, "Server busy, try again");
        }
    }

    void ProcessPersistenceReplies()
    {
        for (auto& rep : persistence->DrainReplies())
        {
            if (rep.kind == mmo::persist::Reply::Kind::Save)
            {
                saves->OnSaveReply(rep, mmo::platform::NowMs());
                continue;
            }
            if (rep.kind == mmo::persist::Reply::Kind::Reload)
            {
                OnReloadReply(rep, mmo::platform::NowMs());
                continue;
            }
            if (rep.kind == mmo::persist::Reply::Kind::AddGold)
            {
                if (rep.error != mmo::persist::Error::Ok)
                    printf("[PERSIST] CRITICAL: refund to character %lld failed: %s\n", (long long)rep.character.id, mmo::persist::ToString(rep.error));
                uint32_t sid = 0;
                // Unknown outcome or StaleSnapshot while online meanwhile: its gold must come from the DB.
                if (mmo::core::NeedsHoldAndReload(rep) && FindOnlineCharacter(rep.character.id, sid))
                    HoldUnknownOutcome(rep.character.id, false);
                continue;
            }
            if (rep.kind == mmo::persist::Reply::Kind::GuildCreate || rep.kind == mmo::persist::Reply::Kind::GuildJoin ||
                rep.kind == mmo::persist::Reply::Kind::GuildLeave)
            {
                std::shared_ptr<NetworkSession> live;
                auto pit = pending.find(rep.ticket);
                if (pit != pending.end())
                {
                    auto sess = pit->second.session.lock();
                    if (sess && NetworkManager::GetInstance().GetSession(pit->second.sessionId) == sess &&
                        sess->IsLive())
                        live = sess;
                    UntrackRequest(rep.ticket);
                }
                OnGuildReply(rep, live);
                continue;
            }

            auto it = pending.find(rep.ticket);
            if (it == pending.end()) continue;
            PendingRequest req = it->second;
            UntrackRequest(rep.ticket);
            auto session = req.session.lock();
            if (!session || NetworkManager::GetInstance().GetSession(req.sessionId) != session ||
                !session->IsLive())
            {
                printf("[PERSIST] Dropping reply for closed session %u\n", req.sessionId);
                continue;
            }

            switch (rep.kind)
            {
            case mmo::persist::Reply::Kind::Register:
                if (rep.error == mmo::persist::Error::Ok)
                {
                    printf("[REGISTER] Session %u: SUCCESS account=%lld\n", req.sessionId, (long long)rep.account);
                    SendLoginResult(session, PacketType::S2C_RegisterResult, true, "Registration successful");
                }
                else
                {
                    printf("[REGISTER] Session %u: FAILED %s\n", req.sessionId, mmo::persist::ToString(rep.error));
                    SendLoginResult(session, PacketType::S2C_RegisterResult, false,
                        rep.error == mmo::persist::Error::UsernameTaken ? "Username already taken" :
                        rep.error == mmo::persist::Error::InvalidInput ? "Username 3-31 [A-Za-z0-9_], password 6-31 chars" :
                        "Server error");
                }
                break;
            case mmo::persist::Reply::Kind::Login:
                CompleteLogin(session, req, rep);
                break;
            case mmo::persist::Reply::Kind::SelectOrCreate:
                CompleteSelectOrCreate(session, rep);
                break;
            default:
                break;
            }
        }
    }

    void CompleteLogin(const std::shared_ptr<NetworkSession>& session, const PendingRequest& req, const mmo::persist::Reply& rep)
    {
        if (rep.error != mmo::persist::Error::Ok)
        {
            printf("[LOGIN] Session %u: FAILED %s\n", req.sessionId, mmo::persist::ToString(rep.error));
            SendLoginResult(session, PacketType::S2C_LoginResult, false,
                rep.error == mmo::persist::Error::InvalidCredentials ? "Invalid credentials" : "Server error");
            return;
        }
        if (saves->AccountHasUnsafeSave(rep.account))
        {
            printf("[LOGIN] Session %u: DEFERRED account %lld has an unsaved previous session\n", req.sessionId, (long long)rep.account);
            SendLoginResult(session, PacketType::S2C_LoginResult, false, "Saving previous session, try again shortly");
            return;
        }
        if (onlineAccounts.count(rep.account) || PlayerManager::GetInstance().GetPlayer(req.sessionId))
        {
            printf("[LOGIN] Session %u: FAILED account %lld already online\n", req.sessionId, (long long)rep.account);
            SendLoginResult(session, PacketType::S2C_LoginResult, false, "Account already online");
            return;
        }
        PlayerEntity* player = PlayerManager::GetInstance().CreatePlayer(req.sessionId, req.sessionId);
        player->accountDbId = rep.account;
        mmo::platform::CopyStr(player->name, req.username);
        onlineAccounts[rep.account] = req.sessionId;
        session->MarkAuthenticated();
        printf("[LOGIN] Session %u: SUCCESS account=%lld\n", req.sessionId, (long long)rep.account);
        SendLoginResult(session, PacketType::S2C_LoginResult, true, "Login successful");
    }

    // ---------------- Stale snapshot reconciliation ----------------
    // A save refused as StaleSnapshot means the DB committed a grant (WorldStore kill/pickup) after the snapshot was
    // taken. The DB row is authoritative: reload it, never retry or overwrite with the stale in-memory state.

    PlayerEntity* FindOnlineCharacter(int64_t characterDbId, uint32_t& sessionId)
    {
        PlayerEntity* found = nullptr;
        PlayerManager::GetInstance().ForEachPlayer([&](uint32_t id, PlayerEntity& p) {
            if (!found && p.characterCreated && p.characterDbId == characterDbId)
            {
                found = &p;
                sessionId = id;
            }
        });
        return found;
    }

    // Ends a reconciliation: drops the held (stale) snapshots and releases an economy fence whose outcome was
    // unknown. The reloaded DB row already reflects whatever that transaction really did.
    void FinishReconcile(int64_t id)
    {
        saves->EndReload(id);
        if (unknownOutcome.erase(id)) saves->EndFence(id, true, 0);  // no snapshot is pending: just unfences
    }

    // Holds a character whose DB state is unknown after an Io reply to an economic mutation. No refund, no save:
    // the authoritative reload decides.
    void HoldUnknownOutcome(int64_t characterDbId, bool keepFence)
    {
        int64_t accountId = 0;
        uint32_t sid = 0;
        if (PlayerEntity* p = FindOnlineCharacter(characterDbId, sid)) accountId = p->accountDbId;
        if (keepFence) unknownOutcome.insert(characterDbId);
        saves->HoldForReload(characterDbId, accountId);
        printf("[RECONCILE] character %lld: persistence outcome unknown, holding for reload\n", (long long)characterDbId);
    }

    static bool DefinitiveFailure(mmo::persist::Error e)
    {
        return mmo::core::IsDefinitiveFailure(e);  // StaleSnapshot included: "not written", but see NeedsHoldAndReload
    }

    // Guild membership from the reloaded DB row replaces the cached one for this player. The character's
    // member/session binding is removed from every other cached guild BEFORE the authoritative guild is applied, so
    // guild chat and member updates (computed from the cache) never reach a former member.
    void ApplyReloadedGuild(const std::shared_ptr<NetworkSession>& session, PlayerEntity& player, const mmo::persist::Reply& rep)
    {
        const mmo::core::ReloadedGuildChange c = mmo::core::ApplyReloadedGuildCache(player, rep);
        for (uint32_t gid : c.leftGuilds)  // tell the remaining online members of each old guild
            if (Guild* g = GuildManager::GetInstance().GetGuild(gid))
                for (auto& m : g->members)
                    if (m.playerId && m.playerId != session->sessionId)
                        SendGuildMemberUpdate(m.playerId, gid, 1, session->sessionId, player.name, (uint8_t)GuildRank::Member);
        if (c.newGuildId != 0)
        {
            if (c.newGuildId != c.oldGuildId)
                if (Guild* g = GuildManager::GetInstance().GetGuild(c.newGuildId))
                    for (auto& m : g->members)
                        if (m.playerId && m.playerId != session->sessionId)
                            SendGuildMemberUpdate(m.playerId, c.newGuildId, 0, session->sessionId, player.name, (uint8_t)GuildRank::Member);
            SendGuildSnapshot(session->sessionId, c.newGuildId);
        }
        else if (c.oldGuildId != 0)
            SendGuildCleared(session->sessionId);
    }

    // Consumes SaveCoordinator::TakeStale() and (re)posts reloads that are due. Called every loop iteration.
    void ReconcileStale(uint64_t now, bool ignoreBackoff)
    {
        for (int64_t id : saves->TakeStale())
        {
            if (reloads.count(id)) continue;  // already reconciling
            uint32_t sid = 0;
            if (!FindOnlineCharacter(id, sid))
            {
                // Offline: the DB row is already authoritative; drop the stale snapshot and release the hold.
                printf("[RECONCILE] character %lld is offline: stale snapshot discarded\n", (long long)id);
                FinishReconcile(id);
                continue;
            }
            StaleReload r;
            r.sessionId = sid;
            reloads.emplace(id, r);
        }
        for (auto& kv : reloads)
        {
            StaleReload& r = kv.second;
            // A paid transaction in flight answers first: a failed one refunds in-memory gold, which a reload
            // applied before that answer would double-count (the DB was never charged).
            if (r.inflight || (!ignoreBackoff && now < r.nextTry) ||
                (saves->IsFenced(kv.first) && !unknownOutcome.count(kv.first)))
                continue;
            if (!persistence->PostReload(0, kv.first)) return;  // budget full: try again next loop
            r.inflight = true;
        }
    }

    void OnReloadReply(const mmo::persist::Reply& rep, uint64_t now)
    {
        const int64_t id = rep.character.id;
        auto it = reloads.find(id);
        if (it == reloads.end()) return;
        StaleReload& r = it->second;  // invalid after reloads.erase(it): copy what is needed first
        r.inflight = false;
        const uint32_t sessionId = r.sessionId;
        auto* player = PlayerManager::GetInstance().GetPlayer(sessionId);
        auto session = NetworkManager::GetInstance().GetSession(sessionId);
        if (!player || !player->characterCreated || player->characterDbId != id || !session || !session->IsLive())
        {
            // Went offline before the reply: discard it and the stale logout snapshot (nothing stale is saved).
            printf("[RECONCILE] character %lld went offline during reload: discarded\n", (long long)id);
            reloads.erase(it);
            FinishReconcile(id);
            return;
        }
        // TODO(character lease): once distributed character leases exist, verify here that this process still owns
        // the character lease. If not: disconnect the session and refuse further commands for it (do not apply the
        // row and do not save).
        mmo::persist::CharacterRecord rec = rep.character;
        if (mmo::core::ReloadApplicable(rep))  // a guild read failure (guildError) is a failed reload: retry
        {
            // Live position and transient combat state stay from memory; everything else comes from the DB row.
            const float x = player->x, y = player->y;
            const int32_t hp = player->hp, mp = player->mp;
            rec.x = x;
            rec.y = y;
            rec.hp = (std::max)(1, hp);
            rec.mp = (std::max)(0, mp);
            const bool savedSpawnRandom = spawnRandom;
            spawnRandom = false;  // ApplyRecord must not re-place a live player
            const bool ok = ApplyRecord(*player, rec, false);
            spawnRandom = savedSpawnRandom;
            if (ok)
            {
                player->x = x;
                player->y = y;
                player->hp = (std::min)(hp, player->currentStats.maxHp);  // may be 0: a dead player stays dead
                player->mp = (std::min)((std::max)(0, mp), player->currentStats.maxMp);
                reloads.erase(it);
                FinishReconcile(id);
                SendReconciledState(session, *player);
                ApplyReloadedGuild(session, *player, rep);
                SaveCharacter(sessionId, *player);  // fresh snapshot carrying the DB dataVersion
                printf("[RECONCILE] character %lld '%s' reloaded from DB: level=%u exp=%u gold=%u dataVersion=%lld\n",
                    (long long)id, player->name, player->level, player->exp, player->gold, (long long)player->dataVersion);
                return;
            }
        }
        // Io / invalid row: keep holding saves and retry with backoff. Never fall back to the stale snapshot.
        r.failures++;
        const uint64_t backoff = (std::min)((uint64_t)30000, (uint64_t)1000 << (std::min)(r.failures, 5));
        r.nextTry = now + backoff;
        printf("[RECONCILE] reload of character %lld failed (attempt %d): %s; saves held, retry in %llums\n",
            (long long)id, r.failures,
            rep.error != mmo::persist::Error::Ok ? mmo::persist::ToString(rep.error) :
            rep.guildError != mmo::persist::Error::Ok ? mmo::persist::ToString(rep.guildError) : "invalid stored row",
            (unsigned long long)backoff);
    }

    // Sends the owner the DB-corrected state with existing v1 packets. Gold has no dedicated v1 packet; the client
    // sees the corrected value with the next gold-bearing update.
    void SendReconciledState(const std::shared_ptr<NetworkSession>& session, const PlayerEntity& player)
    {
        S2C_PlayerUpdate update{};
        update.playerId = session->sessionId;
        update.level = player.level;
        update.hp = player.hp;
        update.maxHp = player.currentStats.maxHp;
        update.mp = player.mp;
        update.maxMp = player.currentStats.maxMp;
        update.attack = player.currentStats.attack;
        update.defense = player.currentStats.defense;
        SendPacket(session, PacketType::S2C_PlayerUpdate, &update, sizeof(update));
        SendExpUpdate(session);
        for (int i = 0; i < MAX_INVENTORY_SLOTS; i++) SendInventorySlot(session, player, i);  // empty slots clear
        for (int i = 0; i < MAX_EQUIP_SLOTS; i++)
        {
            S2C_EquipUpdate eq{};
            eq.playerId = session->sessionId;
            eq.slotIndex = (uint8_t)i;
            eq.itemId = player.equipment[i].itemId;
            ItemData itemData;
            if (eq.itemId != 0 && ItemDatabase::GetInstance().GetItemData(eq.itemId, itemData))
                mmo::platform::CopyStr(eq.itemName, itemData.name);
            SendPacket(session, PacketType::S2C_EquipUpdate, &eq, sizeof(eq));
        }
    }

    void CompleteSelectOrCreate(const std::shared_ptr<NetworkSession>& session, const mmo::persist::Reply& rep)
    {
        auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        if (!player || player->characterCreated || player->accountDbId != rep.account) return;
        if (rep.error != mmo::persist::Error::Ok)
        {
            printf("[CREATE_CHAR] Session %u: FAILED %s\n", session->sessionId, mmo::persist::ToString(rep.error));
            SendError(session, 409,
                rep.error == mmo::persist::Error::NameTaken ? "Character name already taken" :
                rep.error == mmo::persist::Error::InvalidInput ? "Name must be 2-15 chars [A-Za-z0-9_]" :
                "Server error");
            return;
        }
        if (!ApplyRecord(*player, rep.character, rep.created))
        {
            printf("[CREATE_CHAR] Session %u: FAILED stored character %lld is invalid\n", session->sessionId, (long long)rep.character.id);
            SendError(session, 500, "Stored character data is invalid");
            return;
        }
        player->characterCreated = true;  // SaveCharacter requires it; EnterWorld sets it as well
        if (rep.created)
            SaveCharacter(session->sessionId, *player);  // persist the server-side starting state right away
        else
            lastSaved[session->sessionId] = ToRecord(*player);
        player->guildId = 0;
        // guildError: membership is UNKNOWN. The player enters the world without guild state (cache untouched, no
        // "not in guild" sent) and is held right after EnterWorld; the reload applies the authoritative guild and
        // guild inputs are refused until then.
        const mmo::core::SelectGuild guildState = mmo::core::PlanSelectGuild(rep);
        if (guildState == mmo::core::SelectGuild::Member)
            SyncGuild((uint32_t)rep.guildId, true, rep.guild);  // player is characterCreated now, so it is marked online
        printf("[CREATE_CHAR] Session %u: %s character %lld '%s' level=%u pos=(%.1f,%.1f)\n", session->sessionId,
            rep.created ? "CREATED" : "SELECTED", (long long)player->characterDbId, player->name, player->level, player->x, player->y);
        EnterWorld(session, *player);
        if (guildState == mmo::core::SelectGuild::Unknown)
        {
            printf("[CREATE_CHAR] Session %u: guild state of character %lld unknown (%s): holding for reload\n",
                session->sessionId, (long long)player->characterDbId, mmo::persist::ToString(rep.guildError));
            HoldUnknownOutcome(player->characterDbId, false);
        }
        if (player->guildId != 0)
        {
            SendGuildSnapshot(session->sessionId, player->guildId);
            // Tell online guildmates this member is back.
            if (Guild* guild = GuildManager::GetInstance().GetGuild(player->guildId))
                for (auto& m : guild->members)
                    if (m.playerId && m.playerId != session->sessionId)
                        SendGuildMemberUpdate(m.playerId, player->guildId, 0, session->sessionId, player->name, (uint8_t)GuildRank::Member);
        }
    }

    // ---------------- PlayerEntity <-> CharacterRecord ----------------

    mmo::persist::CharacterRecord ToRecord(const PlayerEntity& p)
    {
        mmo::persist::CharacterRecord r;
        r.id = p.characterDbId;
        r.accountId = p.accountDbId;
        r.name = p.name;
        r.classId = (int32_t)p.characterClass;
        r.level = p.level;
        r.exp = p.exp;
        r.hp = (std::max)(0, p.hp);
        r.mp = (std::max)(0, p.mp);
        r.gold = p.gold;
        r.mapId = (int32_t)mapContext.mapId;  // the map this process serves
        r.x = p.x;
        r.y = p.y;
        for (int i = 0; i < MAX_INVENTORY_SLOTS; i++)
            if (p.inventory[i].itemId != 0 && p.inventory[i].quantity != 0)
                r.inventory.push_back({ i, (int32_t)p.inventory[i].itemId, (int32_t)p.inventory[i].quantity });
        for (int i = 0; i < MAX_EQUIP_SLOTS; i++)
            if (p.equipment[i].itemId != 0)
                r.equipment.push_back({ i, (int32_t)p.equipment[i].itemId });
        r.dataVersion = p.dataVersion;
        return r;
    }

    static bool SameRecord(const mmo::persist::CharacterRecord& a, const mmo::persist::CharacterRecord& b)
    {
        return a.id == b.id && a.level == b.level && a.exp == b.exp && a.hp == b.hp && a.mp == b.mp &&
            a.gold == b.gold && a.mapId == b.mapId && a.x == b.x && a.y == b.y &&
            a.inventory == b.inventory && a.equipment == b.equipment && a.dataVersion == b.dataVersion;
    }

    // Rejects out-of-range stored data instead of loading it.
    bool ApplyRecord(PlayerEntity& p, const mmo::persist::CharacterRecord& r, bool created)
    {
        if (r.classId < 0 || r.classId > (int32_t)CharacterClass::Assassin || r.level < 1 || r.level > 65535 ||
            r.exp < 0 || r.exp > (int64_t)UINT32_MAX || r.gold < 0 || r.gold > (int64_t)UINT32_MAX)
            return false;
        for (const auto& s : r.inventory)
            if (s.slot < 0 || s.slot >= MAX_INVENTORY_SLOTS) return false;
        for (const auto& e : r.equipment)
            if (e.equipSlot < 0 || e.equipSlot >= MAX_EQUIP_SLOTS) return false;

        p.characterDbId = r.id;
        p.dataVersion = r.dataVersion;
        mmo::platform::CopyStr(p.name, r.name.c_str());
        p.characterClass = (CharacterClass)r.classId;
        p.level = (uint16_t)r.level;
        p.exp = (uint32_t)r.exp;
        p.gold = (uint32_t)r.gold;
        for (int i = 0; i < MAX_INVENTORY_SLOTS; i++) p.inventory[i] = InventorySlot();
        for (int i = 0; i < MAX_EQUIP_SLOTS; i++) p.equipment[i] = EquipSlot();
        for (const auto& s : r.inventory)
        {
            p.inventory[s.slot].itemId = (uint32_t)s.itemId;
            p.inventory[s.slot].quantity = (uint32_t)s.count;
        }
        for (const auto& e : r.equipment) p.equipment[e.equipSlot].itemId = (uint32_t)e.itemId;
        if (!created)
        {
            // Keep restored positions inside the walkable map area.
            p.x = (std::min)((std::max)(r.x, 0.5f), world::W() - 0.5f);
            p.y = (std::min)((std::max)(r.y, 0.5f), world::H() - 0.5f);
        }
        if (spawnRandom)
        {
            // Load-test fixture: every world entry is placed uniformly on the whole map (deterministic with --seed).
            std::uniform_real_distribution<float> ux(1.0f, world::W() - 1.0f), uy(1.0f, world::H() - 1.0f);
            p.x = ux(spawnRng);
            p.y = uy(spawnRng);
        }
        p.RecalculateStats();
        if (created || r.hp <= 0)
        {
            p.hp = p.currentStats.maxHp;  // new character, or logged out dead: revive at full
            p.mp = p.currentStats.maxMp;
        }
        else
        {
            p.hp = (std::min)(r.hp, p.currentStats.maxHp);
            p.mp = (std::min)(r.mp, p.currentStats.maxMp);
        }
        return true;
    }

    void SaveCharacter(uint32_t sessionId, const PlayerEntity& p)
    {
        if (!p.characterCreated || p.characterDbId == 0) return;
        mmo::persist::CharacterRecord rec = ToRecord(p);
        lastSaved[sessionId] = rec;
        saves->Save(std::move(rec));
    }

    void AutosaveDirty()
    {
        int saved = 0;
        PlayerManager::GetInstance().ForEachPlayer([&](uint32_t id, PlayerEntity& p) {
            if (!p.characterCreated || p.characterDbId == 0) return;
            auto it = lastSaved.find(id);
            if (it != lastSaved.end() && SameRecord(it->second, ToRecord(p))) return;
            SaveCharacter(id, p);
            saved++;
        });
        if (saved) printf("[AUTOSAVE] queued %d characters\n", saved);
    }

    int ShutdownGracefully()
    {
        printf("[SHUTDOWN] stopping\n");
        EmitMetrics(mmo::platform::NowMs());  // final window for load reports
        int saved = 0;
        PlayerManager::GetInstance().ForEachPlayer([&](uint32_t id, PlayerEntity& p) {
            if (!p.characterCreated || p.characterDbId == 0) return;
            SaveCharacter(id, p);
            saved++;
        });
        // Drain until every snapshot is ACKed and every paid transaction answered; bounded retries.
        for (int round = 0; round < 10 && !saves->Idle(); round++)
        {
            if (round > 0) mmo::platform::SleepMs(500);
            saves->Retry(mmo::platform::NowMs(), true);
            persistence->Flush();
            ProcessPersistenceReplies();  // all kinds: guild answers release economy fences
            ReconcileStale(mmo::platform::NowMs(), true);
            persistence->Flush();
            ProcessPersistenceReplies();  // reload answers post fresh snapshots, drained by the next round
        }
        int exitCode = 0;
        const size_t unsaved = saves->PendingCount();
        const size_t unresolved = saves->HoldCount();  // stale characters never reconciled (their DB row stands)
        if (unresolved != 0)
            printf("[SHUTDOWN] CRITICAL: %zu characters were not reconciled after a stale snapshot\n", unresolved);
        if (unsaved != 0 || unresolved != 0)
        {
            exitCode = 3;
            // A postgres conninfo is not a file location: quarantine in the working directory instead.
            const auto parsed = mmo::store::ParseBackendUrl(dbPath);
            const std::string base = parsed.kind == mmo::store::BackendKind::Sqlite ? parsed.target : std::string("mmogame-postgres");
            std::string path = base + ".unsaved-" + std::to_string((unsigned long long)time(nullptr)) + ".txt";
            if (saves->WriteQuarantine(path))
                printf("[SHUTDOWN] CRITICAL: %zu snapshots could not be saved; written to %s\n", unsaved, path.c_str());
            else
                printf("[SHUTDOWN] CRITICAL: %zu snapshots unsaved and quarantine file %s could not be written\n", unsaved, path.c_str());
        }
        persistence->Flush();
        saves.reset();
        persistence.reset();  // closes the DB
        printf("[SHUTDOWN] saved %d characters, %zu unsaved\n", saved - (int)unsaved, unsaved);
        // Network last: everything is already durable (or quarantined) even if socket teardown is slow.
        NetworkManager::GetInstance().Shutdown();
        return exitCode;
    }

    void EnterWorld(const std::shared_ptr<NetworkSession>& session, PlayerEntity& player)
    {
        player.characterCreated = true;
        player.movement.Reset(mmo::platform::NowMs());
        player.skills.clear();
        for (auto& skill : ItemDatabase::GetInstance().GetClassSkills(player.characterClass))
        {
            SkillInfo si;
            si.skillId = skill.id;
            player.skills.push_back(si);
        }

        S2C_CharacterCreated created{};
        created.playerId = session->sessionId;
        SendPacket(session, PacketType::S2C_CharacterCreated, &created, sizeof(created));

        SendMapData(session);
        SendNearbyMonsters(session);  // monsters are not in the AOI yet (legacy protocol)

        // Restore snapshot for the owning client.
        S2C_PlayerMove self{};
        self.playerId = session->sessionId;
        self.x = player.x;
        self.y = player.y;
        SendPacket(session, PacketType::S2C_PlayerMove, &self, sizeof(self));

        S2C_PlayerUpdate update{};
        update.playerId = session->sessionId;
        update.level = player.level;
        update.hp = player.hp;
        update.maxHp = player.currentStats.maxHp;
        update.mp = player.mp;
        update.maxMp = player.currentStats.maxMp;
        update.attack = player.currentStats.attack;
        update.defense = player.currentStats.defense;
        SendPacket(session, PacketType::S2C_PlayerUpdate, &update, sizeof(update));
        SendExpUpdate(session);
        for (int i = 0; i < MAX_INVENTORY_SLOTS; i++)
            if (player.inventory[i].itemId != 0) SendInventorySlot(session, player, i);
        for (int i = 0; i < MAX_EQUIP_SLOTS; i++)
        {
            if (player.equipment[i].itemId == 0) continue;
            S2C_EquipUpdate eq{};
            eq.playerId = session->sessionId;
            eq.slotIndex = (uint8_t)i;
            eq.itemId = player.equipment[i].itemId;
            ItemData itemData;
            if (ItemDatabase::GetInstance().GetItemData(eq.itemId, itemData))
                mmo::platform::CopyStr(eq.itemName, itemData.name);
            SendPacket(session, PacketType::S2C_EquipUpdate, &eq, sizeof(eq));
        }

        // The owner gets its own snapshot now; nearby players see it (and it sees them) via the AOI at the next tick.
        SendPlayerEnterTo(session, session->sessionId, player);
        const auto key = mmo::core::MakeKey(mmo::core::EntityKind::Player, session->sessionId);
        aoi.Upsert(key, player.x, player.y);
        interest.AddObserver(key);
    }

    void HandleMove(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        C2S_Move* move = (C2S_Move*)data;
        auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        if (!player) return;
        MovementRules::Move(player->movement, player->x, player->y, move->x, move->y,
            mmo::platform::NowMs(), player->hp, PLAYER_MOVE_SPEED,
            0.5f, 0.5f, world::W() - 0.5f, world::H() - 0.5f);

        // Authoritative position is updated now; observers and the sender get ONE PlayerMove per tick
        // (latest state wins), so a fast mover cannot flood its neighbours.
        metrics.MoveReceived(movedThisTick.count(session->sessionId) != 0);
        movedThisTick[session->sessionId] = move->direction;
        const auto key = mmo::core::MakeKey(mmo::core::EntityKind::Player, session->sessionId);
        aoi.Upsert(key, player->x, player->y);
        interest.MarkDirty(key);
    }

    // ---------------- World sync (AOI) ----------------

    void SendPlayerMoveTo(const std::shared_ptr<NetworkSession>& to, uint32_t playerId, const PlayerEntity& p, uint8_t direction)
    {
        S2C_PlayerMove m{};
        m.playerId = playerId;
        m.x = p.x;
        m.y = p.y;
        m.direction = direction;
        SendPacket(to, PacketType::S2C_PlayerMove, &m, sizeof(m));
    }

    void SendPlayerEnterTo(const std::shared_ptr<NetworkSession>& to, uint32_t playerId, const PlayerEntity& p)
    {
        S2C_PlayerEnter enter{};
        enter.playerId = playerId;
        mmo::platform::CopyStr(enter.name, p.name);
        enter.characterClass = (uint8_t)p.characterClass;
        enter.level = p.level;
        enter.x = p.x;
        enter.y = p.y;
        enter.guildId = p.guildId;
        if (Guild* g = GuildManager::GetInstance().GetGuild(p.guildId)) mmo::platform::CopyStr(enter.guildName, g->name);
        SendPacket(to, PacketType::S2C_PlayerEnter, &enter, sizeof(enter));
    }

    // Once per tick: AOI enter (full snapshot) / leave / latest position for each observer, plus the
    // authoritative self correction for players that moved.
    void FlushWorldSync()
    {
        auto& net = NetworkManager::GetInstance();
        auto& players = PlayerManager::GetInstance();
        size_t dirty = movedThisTick.size();
        batching = true;
        interest.Tick(aoi, [&](mmo::core::EntityKey observer, const mmo::core::InterestManager::Delta& d) {
            auto to = net.GetSession(mmo::core::IdOf(observer));
            if (!to || !to->IsLive()) return;
            for (auto k : d.leave)
            {
                S2C_PlayerLeave leave{};
                leave.playerId = mmo::core::IdOf(k);
                SendPacket(to, PacketType::S2C_PlayerLeave, &leave, sizeof(leave));
            }
            for (auto k : d.enter)
                if (auto* p = players.GetPlayer(mmo::core::IdOf(k))) SendPlayerEnterTo(to, mmo::core::IdOf(k), *p);
            for (auto k : d.update)
            {
                const uint32_t id = mmo::core::IdOf(k);
                auto* p = players.GetPlayer(id);
                auto mv = movedThisTick.find(id);
                if (p && mv != movedThisTick.end()) SendPlayerMoveTo(to, id, *p, mv->second);
            }
        });
        for (const auto& mv : movedThisTick)
        {
            auto self = net.GetSession(mv.first);
            auto* p = players.GetPlayer(mv.first);
            if (self && p && self->IsLive()) SendPlayerMoveTo(self, mv.first, *p, mv.second);
            metrics.MoveApplied();
        }
        size_t pairs = 0;
        players.ForEachPlayer([&](uint32_t id, PlayerEntity& p) {
            if (!p.characterCreated) return;
            if (auto* v = interest.ViewOf(mmo::core::MakeKey(mmo::core::EntityKind::Player, id))) pairs += v->size();
        });
        metrics.World(pairs, dirty);
        movedThisTick.clear();
        batching = false;
        FlushOutbox();
    }

    void EmitMetrics(uint64_t now)
    {
        std::string j = metrics.Json(now, tickIndex, TICK_HZ);
        j.insert(1, "\"map_id\":" + std::to_string(mapContext.mapId) + ",\"instance_id\":\"" + mapContext.instanceId + "\",");
        printf("[METRICS] %s\n", j.c_str());
        metrics.Reset(now);
    }

    void HandleAttack(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        C2S_Attack* attack = (C2S_Attack*)data;
        auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        if (!player || player->hp <= 0 || !player->CanAttack()) return;

        auto* monster = MonsterManager::GetInstance().GetMonster(attack->targetId);
        if (!monster || !monster->isAlive) return;

        float dx = monster->x - player->x;
        float dy = monster->y - player->y;
        float dist = sqrt(dx * dx + dy * dy);
        if (dist > ATTACK_RANGE + 1.0f) return;

        player->lastAttackTime = mmo::platform::NowMs();

        bool isCritical;
        int32_t damage = player->CalculateDamage(isCritical);

        printf("[ATTACK] Session %u -> Monster %u: damage=%d, critical=%s\n", session->sessionId, attack->targetId, damage, isCritical ? "YES" : "no");

        MonsterManager::GetInstance().DamageMonster(attack->targetId, damage, session->sessionId);

        S2C_DamageResult dmgResult;
        dmgResult.attackerId = session->sessionId;
        dmgResult.targetId = attack->targetId;
        dmgResult.damage = damage;
        dmgResult.isCritical = isCritical;
        dmgResult.isSkill = false;
        BroadcastPacket(PacketType::S2C_DamageResult, &dmgResult, sizeof(dmgResult));

        if (monster->hp <= 0)
        {
            printf("[ATTACK] Session %u: Monster %u killed! EXP=%u, Gold=%u\n", session->sessionId, attack->targetId, monster->expReward, monster->goldReward);

            S2C_MonsterDie diePacket;
            diePacket.monsterId = monster->id;
            diePacket.killerId = session->sessionId;
            diePacket.expReward = monster->expReward;
            diePacket.goldReward = monster->goldReward;
            BroadcastPacket(PacketType::S2C_MonsterDie, &diePacket, sizeof(diePacket));

            const uint16_t previousLevel = player->level;
            player->GainExp(monster->expReward);
            player->gold += monster->goldReward;

            SendExpUpdate(session);

            if (player->level > previousLevel)
            {
                S2C_LevelUp levelUp;
                levelUp.playerId = session->sessionId;
                levelUp.newLevel = player->level;
                levelUp.newMaxHp = player->currentStats.maxHp;
                levelUp.newMaxMp = player->currentStats.maxMp;
                levelUp.newAttack = player->currentStats.attack;
                levelUp.newDefense = player->currentStats.defense;
                printf("[LEVELUP] Session %u: Level %u -> %u\n", session->sessionId, previousLevel, player->level);
                BroadcastPacket(PacketType::S2C_LevelUp, &levelUp, sizeof(levelUp));
            }

            SpawnMonsterDrop(*monster);
        }

        S2C_PlayerUpdate update;
        update.playerId = session->sessionId;
        update.level = player->level;
        update.hp = player->hp;
        update.maxHp = player->currentStats.maxHp;
        update.mp = player->mp;
        update.maxMp = player->currentStats.maxMp;
        update.attack = player->currentStats.attack;
        update.defense = player->currentStats.defense;
        BroadcastPacket(PacketType::S2C_PlayerUpdate, &update, sizeof(update));
    }

    void HandleUseSkill(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        C2S_UseSkill* skill = (C2S_UseSkill*)data;
        auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        if (!player || player->hp <= 0) return;

        SkillInfo* playerSkill = nullptr;
        SkillData skillData{};
        bool foundSkillData = false;
        for (auto& s : player->skills)
        {
            if (s.skillId == skill->skillId)
            {
                playerSkill = &s;
                break;
            }
        }

        if (!playerSkill) return;

        auto skills = ItemDatabase::GetInstance().GetClassSkills(player->characterClass);
        for (auto& s : skills)
        {
            if (s.id == skill->skillId)
            {
                skillData = s;
                foundSkillData = true;
                break;
            }
        }

        if (!foundSkillData || player->mp < skillData.mpCost) return;

        uint64_t now = mmo::platform::NowMs();
        if (now - playerSkill->lastUsedTime < skillData.cooldown) return;

        player->mp -= skillData.mpCost;
        playerSkill->lastUsedTime = now;

        if (skillData.type == (uint8_t)SkillType::Attack || skillData.type == (uint8_t)SkillType::Ultimate)
        {
            auto* monster = MonsterManager::GetInstance().GetMonster(skill->targetId);
            if (monster && monster->isAlive)
            {
                float dx = monster->x - player->x;
                float dy = monster->y - player->y;
                float dist = sqrt(dx * dx + dy * dy);
                if (dist <= skillData.range)
                {
                    bool isCritical;
                    int32_t baseDamage = player->CalculateDamage(isCritical);
                    int32_t damage = (int32_t)(baseDamage * skillData.damageMultiplier / 100.0f);

                    MonsterManager::GetInstance().DamageMonster(skill->targetId, damage, session->sessionId);

                    S2C_DamageResult dmgResult;
                    dmgResult.attackerId = session->sessionId;
                    dmgResult.targetId = skill->targetId;
                    dmgResult.damage = damage;
                    dmgResult.isCritical = isCritical;
                    dmgResult.isSkill = true;
                    BroadcastPacket(PacketType::S2C_DamageResult, &dmgResult, sizeof(dmgResult));

                    if (monster->hp <= 0)
                    {
                        S2C_MonsterDie diePacket;
                        diePacket.monsterId = monster->id;
                        diePacket.killerId = session->sessionId;
                        diePacket.expReward = monster->expReward;
                        diePacket.goldReward = monster->goldReward;
                        BroadcastPacket(PacketType::S2C_MonsterDie, &diePacket, sizeof(diePacket));

                        const uint16_t previousLevel = player->level;
                        player->GainExp(monster->expReward);
                        player->gold += monster->goldReward;
                        SendExpUpdate(session);

                        if (player->level > previousLevel)
                        {
                            S2C_LevelUp levelUp;
                            levelUp.playerId = session->sessionId;
                            levelUp.newLevel = player->level;
                            levelUp.newMaxHp = player->currentStats.maxHp;
                            levelUp.newMaxMp = player->currentStats.maxMp;
                            levelUp.newAttack = player->currentStats.attack;
                            levelUp.newDefense = player->currentStats.defense;
                            BroadcastPacket(PacketType::S2C_LevelUp, &levelUp, sizeof(levelUp));
                        }

                        SpawnMonsterDrop(*monster);
                    }
                }
            }
        }
        else if (skillData.type == (uint8_t)SkillType::Heal)
        {
            player->hp = std::min(player->currentStats.maxHp, player->hp + (int32_t)(player->currentStats.maxHp * 0.3f));
        }
        else if (skillData.type == (uint8_t)SkillType::Buff)
        {
            player->hp = std::min(player->currentStats.maxHp, player->hp + (int32_t)(player->currentStats.maxHp * 0.1f));
            player->mp = std::min(player->currentStats.maxMp, player->mp + (int32_t)(player->currentStats.maxMp * 0.1f));
        }

        S2C_PlayerUpdate update;
        update.playerId = session->sessionId;
        update.level = player->level;
        update.hp = player->hp;
        update.maxHp = player->currentStats.maxHp;
        update.mp = player->mp;
        update.maxMp = player->currentStats.maxMp;
        update.attack = player->currentStats.attack;
        update.defense = player->currentStats.defense;
        BroadcastPacket(PacketType::S2C_PlayerUpdate, &update, sizeof(update));
    }

    void HandleUseItem(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        C2S_UseItem* useItem = (C2S_UseItem*)data;
        auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        if (!player || player->hp <= 0) return;

        ItemData itemData;
        if (!ItemDatabase::GetInstance().GetItemData(useItem->itemId, itemData) ||
            itemData.type != (uint8_t)ItemType::Potion) return;
        const int slot = ItemRules::Consume(useItem->itemId, player->inventory);
        if (slot < 0) return;
        player->hp = std::min(player->currentStats.maxHp, player->hp + 50);
        player->mp = std::min(player->currentStats.maxMp, player->mp + 30);
        SendInventorySlot(session, *player, slot);

        S2C_PlayerUpdate update;
        update.playerId = session->sessionId;
        update.level = player->level;
        update.hp = player->hp;
        update.maxHp = player->currentStats.maxHp;
        update.mp = player->mp;
        update.maxMp = player->currentStats.maxMp;
        update.attack = player->currentStats.attack;
        update.defense = player->currentStats.defense;
        SendPacket(session, PacketType::S2C_PlayerUpdate, &update, sizeof(update));
    }

    void HandleEquipItem(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        C2S_EquipItem* equip = (C2S_EquipItem*)data;
        auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        if (!player || player->hp <= 0) return;

        ItemData itemData;
        if (!ItemDatabase::GetInstance().GetItemData(equip->itemId, itemData)) return;

        int8_t slotIndex = -1;
        switch ((ItemType)itemData.type)
        {
        case ItemType::Weapon: slotIndex = 0; break;
        case ItemType::Armor: slotIndex = 1; break;
        case ItemType::Helmet: slotIndex = 2; break;
        case ItemType::Shield: slotIndex = 3; break;
        default: return;
        }

        const auto result = ItemRules::Equip(equip->itemId, slotIndex, player->inventory, player->equipment);
        if (result.source < 0) return;
        player->RecalculateStats();
        SendInventorySlot(session, *player, result.source);
        if (result.returned >= 0 && result.returned != result.source)
            SendInventorySlot(session, *player, result.returned);

        S2C_EquipUpdate equipUpdate{};
        equipUpdate.playerId = session->sessionId;
        equipUpdate.slotIndex = slotIndex;
        equipUpdate.itemId = equip->itemId;
        mmo::platform::CopyStr(equipUpdate.itemName, itemData.name);
        BroadcastPacket(PacketType::S2C_EquipUpdate, &equipUpdate, sizeof(equipUpdate));

        S2C_PlayerUpdate update{};
        update.playerId = session->sessionId;
        update.level = player->level;
        update.hp = player->hp;
        update.maxHp = player->currentStats.maxHp;
        update.mp = player->mp;
        update.maxMp = player->currentStats.maxMp;
        update.attack = player->currentStats.attack;
        update.defense = player->currentStats.defense;
        BroadcastPacket(PacketType::S2C_PlayerUpdate, &update, sizeof(update));
    }

    void HandleChat(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        C2S_Chat* chat = (C2S_Chat*)data;
        auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        if (!player) return;

        if (verbose) printf("[CHAT] %s (session %u): %s\n", player->name, session->sessionId, chat->message);

        S2C_ChatMessage msg;
        msg.channel = chat->channel;
        msg.senderId = session->sessionId;
        mmo::platform::CopyStr(msg.senderName, player->name);
        mmo::platform::CopyStr(msg.message, chat->message);

        BroadcastPacket(PacketType::S2C_ChatMessage, &msg, sizeof(msg));
    }

    void HandlePickupItem(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        C2S_PickupItem* pickup = (C2S_PickupItem*)data;
        auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        if (!player || player->isInDungeon) return;

        const auto* drop = groundItems.Find(pickup->itemEntityId);
        ItemData itemData;
        if (!drop || !ItemDatabase::GetInstance().GetItemData(drop->itemId, itemData)) return;
        const int slot = groundItems.Pickup(pickup->itemEntityId, player->x, player->y,
            player->hp, ATTACK_RANGE, mmo::platform::NowMs(), player->inventory);
        if (slot < 0) return;

        S2C_ItemPickup pickupPacket{};
        pickupPacket.itemEntityId = pickup->itemEntityId;
        pickupPacket.playerId = session->sessionId;
        BroadcastPacket(PacketType::S2C_ItemPickup, &pickupPacket, sizeof(pickupPacket));
        SendInventorySlot(session, *player, slot);
    }

    void SendInventorySlot(std::shared_ptr<NetworkSession> session, const PlayerEntity& player, int slot)
    {
        if (slot < 0 || slot >= MAX_INVENTORY_SLOTS) return;
        S2C_InventoryUpdate update{};
        update.slotIndex = slot;
        update.itemId = player.inventory[slot].itemId;
        update.quantity = player.inventory[slot].quantity;
        ItemData itemData;
        if (update.itemId != 0 && ItemDatabase::GetInstance().GetItemData(update.itemId, itemData))
        {
            mmo::platform::CopyStr(update.itemName, itemData.name);
            update.rarity = itemData.rarity;
            update.itemType = itemData.type;
        }
        SendPacket(session, PacketType::S2C_InventoryUpdate, &update, sizeof(update));
    }

    void ExpireGroundItems(uint64_t now)
    {
        for (const uint32_t entityId : groundItems.Expire(now))
        {
            // Existing clients already remove a ground entity on ItemPickup.
            // playerId == 0 means expiry, with no inventory awarded.
            S2C_ItemPickup expired{};
            expired.itemEntityId = entityId;
            BroadcastPacket(PacketType::S2C_ItemPickup, &expired, sizeof(expired));
        }
    }

    void SpawnMonsterDrop(const MonsterEntity& monster)
    {
        const uint32_t itemId = ItemDatabase::GetInstance().RollDrop(monster);
        ItemData itemData;
        if (!itemId || !ItemDatabase::GetInstance().GetItemData(itemId, itemData)) return;
        const uint64_t now = mmo::platform::NowMs();
        ExpireGroundItems(now);
        const float x = monster.x + ((float)rand() / RAND_MAX - 0.5f) * 2;
        const float y = monster.y + ((float)rand() / RAND_MAX - 0.5f) * 2;
        const uint32_t entityId = groundItems.Spawn(itemId, x, y, now);
        if (!entityId) return;
        S2C_ItemDrop drop{};
        drop.itemEntityId = entityId;
        drop.itemId = itemId;
        mmo::platform::CopyStr(drop.itemName, itemData.name);
        drop.rarity = itemData.rarity;
        drop.x = x;
        drop.y = y;
        BroadcastPacket(PacketType::S2C_ItemDrop, &drop, sizeof(drop));
    }

    // ---------------- Guilds (DB authoritative via PersistenceService; GuildManager is the cache) ----------------

    static uint32_t OnlineSessionOf(int64_t characterDbId) { return mmo::core::OnlineSessionOf(characterDbId); }

    // Applies a definitive post-operation guild snapshot to the cache and to online players' guildId (never call it
    // with a reply whose guildError != Ok). Returns the session ids of online members before the update.
    std::vector<uint32_t> SyncGuild(uint32_t guildId, bool exists, const mmo::persist::GuildRecord& rec)
    {
        return mmo::core::SyncGuildCache(guildId, exists, rec);
    }

    void SendGuildInfo(const std::shared_ptr<NetworkSession>& session, uint32_t guildId)
    {
        Guild* guild = GuildManager::GetInstance().GetGuild(guildId);
        if (!guild) return;
        S2C_GuildInfo info{};
        info.guildId = guild->id;
        mmo::platform::CopyStr(info.guildName, guild->name);
        info.masterId = guild->masterId;
        for (auto& m : guild->members)
            if (m.rank == GuildRank::Master) mmo::platform::CopyStr(info.masterName, m.name);
        info.memberCount = (uint32_t)guild->members.size();
        info.maxMembers = MAX_GUILD_MEMBERS;
        info.level = guild->level;
        info.exp = guild->exp;
        SendPacket(session, PacketType::S2C_GuildInfo, &info, sizeof(info));
    }

    void SendGuildCleared(uint32_t toSession)
    {
        auto sess = NetworkManager::GetInstance().GetSession(toSession);
        if (!sess) return;
        S2C_GuildInfo info{};  // guildId 0 = "you are no longer in a guild"
        SendPacket(sess, PacketType::S2C_GuildInfo, &info, sizeof(info));
    }

    // GuildInfo has no member list: follow it with one MemberUpdate(action 0) per online member.
    void SendGuildSnapshot(uint32_t toSession, uint32_t guildId)
    {
        auto sess = NetworkManager::GetInstance().GetSession(toSession);
        Guild* guild = GuildManager::GetInstance().GetGuild(guildId);
        if (!sess || !guild) return;
        SendGuildInfo(sess, guildId);
        for (auto& m : guild->members)
            if (m.playerId) SendGuildMemberUpdate(toSession, guildId, 0, m.playerId, m.name, (uint8_t)m.rank);
    }

    void SendGuildMemberUpdate(uint32_t toSession, uint32_t guildId, uint8_t action, uint32_t memberSession, const char* name, uint8_t rank)
    {
        auto sess = NetworkManager::GetInstance().GetSession(toSession);
        if (!sess) return;
        S2C_GuildMemberUpdate update{};
        update.guildId = guildId;
        update.action = action;  // 0 = joined, 1 = left (also sent to each member of a disbanded guild)
        update.memberId = memberSession;
        mmo::platform::CopyStr(update.memberName, name);
        update.rank = rank;
        SendPacket(sess, PacketType::S2C_GuildMemberUpdate, &update, sizeof(update));
    }

    void HandleGuildCreate(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        const C2S_GuildCreate* create = (const C2S_GuildCreate*)data;
        auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        if (!player || player->characterDbId == 0 || busySessions.count(session->sessionId)) return;
        if (player->guildId != 0)
        {
            SendError(session, 2, "Already in a guild");
            return;
        }
        if (player->gold < GUILD_CREATE_COST)
        {
            SendError(session, 1, "Not enough gold");
            return;
        }
        // Pay in memory; the cost-paid record and the guild are committed together in ONE transaction.
        // Nothing about the payment reaches the DB before that, and the fence holds every other snapshot of
        // this character until the answer, so neither an older retained snapshot nor a logout/autosave can race it.
        player->gold -= GUILD_CREATE_COST;
        mmo::persist::Ticket t = TrackRequest(session);
        if (!persistence->PostGuildCreate(t, ToRecord(*player), GUILD_CREATE_COST, create->guildName))
        {
            UntrackRequest(t);
            player->gold += GUILD_CREATE_COST;
            SendError(session, 503, "Server busy, try again");
            return;
        }
        saves->BeginFence(player->characterDbId);
    }

    void HandleGuildJoin(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        const C2S_GuildJoin* join = (const C2S_GuildJoin*)data;
        auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        if (!player || player->characterDbId == 0 || busySessions.count(session->sessionId)) return;
        if (player->guildId != 0)
        {
            SendError(session, 2, "Already in a guild");
            return;
        }
        mmo::persist::Ticket t = TrackRequest(session);
        if (!persistence->PostGuildJoin(t, join->guildId, player->characterDbId, MAX_GUILD_MEMBERS))
        {
            UntrackRequest(t);
            SendError(session, 503, "Server busy, try again");
        }
    }

    void HandleGuildLeave(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        if (!player || player->characterDbId == 0 || player->guildId == 0 || busySessions.count(session->sessionId)) return;
        mmo::persist::Ticket t = TrackRequest(session);
        if (!persistence->PostGuildLeave(t, player->guildId, player->characterDbId))
        {
            UntrackRequest(t);
            SendError(session, 503, "Server busy, try again");
        }
    }

    // Guild replies update the cache even when the requesting session is gone (the DB already changed).
    void OnGuildReply(const mmo::persist::Reply& rep, const std::shared_ptr<NetworkSession>& session)
    {
        using K = mmo::persist::Reply::Kind;
        const uint32_t guildId = (uint32_t)rep.guildId;
        const mmo::core::GuildReplyPlan plan = mmo::core::PlanGuildReply(rep, saves->IsFenced(rep.character.id));
        if (plan.unknownOutcome)
        {
            // Io / unknown: the write may have committed (lost COMMIT reply). Never refund, never touch the guild
            // cache; keep the GuildCreate fence and reload the character (gold, inventory and guild membership come
            // from the DB).
            HoldUnknownOutcome(rep.character.id, plan.keepFence);
            if (session) SendError(session, 503, "Server error, resynchronizing character");
            return;
        }
        {
            // Definitive answer: refund + EndFence (GuildCreate), then hold + reload if the in-memory copy is stale
            // (StaleSnapshot) or the guild part could not be read (guildError).
            int64_t accountId = 0;
            uint32_t* gold = nullptr;
            uint32_t sid = 0;
            if (PlayerEntity* p = FindOnlineCharacter(rep.character.id, sid))
            {
                accountId = p->accountDbId;
                gold = &p->gold;
            }
            if (mmo::core::ApplyGuildReplyEconomy(plan, rep, *saves, accountId, gold, unknownOutcome))
                printf("[RECONCILE] character %lld: guild reply %s (guild read %s), holding for reload\n",
                    (long long)rep.character.id, mmo::persist::ToString(rep.error), mmo::persist::ToString(rep.guildError));
        }
        if (rep.kind == K::GuildCreate && rep.error != mmo::persist::Error::Ok)
        {
            if (session)
                SendError(session, 409,
                    rep.error == mmo::persist::Error::NameTaken ? "Guild name already taken" :
                    rep.error == mmo::persist::Error::InvalidInput ? "Guild name must be 2-15 chars [A-Za-z0-9_]" :
                    rep.error == mmo::persist::Error::AlreadyInGuild ? "Already in a guild" : "Server error");
            return;
        }
        if (rep.error != mmo::persist::Error::Ok)
        {
            if (plan.applyGuild) SyncGuild(guildId, rep.guildExists, rep.guild);  // resync cache with the DB
            if (session)
                SendError(session, 409,
                    rep.error == mmo::persist::Error::NotFound ? "Guild not found" :
                    rep.error == mmo::persist::Error::GuildFull ? "Guild is full" :
                    rep.error == mmo::persist::Error::AlreadyInGuild ? "Already in a guild" :
                    rep.error == mmo::persist::Error::NotInGuild ? "Not in that guild" : "Server error");
            return;
        }

        if (!plan.applyGuild)
        {
            // Committed, but the post-operation guild state is unknown: the cache stays as is and the pending reload
            // (the character is held) applies the authoritative guild. A committed leave is itself definitive: the
            // character's binding to that guild is dropped now so its chat stops immediately.
            if (rep.kind == K::GuildLeave)
            {
                GuildManager::GetInstance().DetachCharacter(rep.character.id, 0);
                uint32_t sid = 0;
                if (PlayerEntity* p = FindOnlineCharacter(rep.character.id, sid))
                    if (p->guildId == guildId) p->guildId = 0;
            }
            if (session)SendError(session, 503, "Server error, resynchronizing character");
            return;
        }
        std::vector<uint32_t> before = SyncGuild(guildId, rep.guildExists, rep.guild);
        const uint32_t actor = OnlineSessionOf(rep.character.id);
        std::string actorName = rep.character.name;
        for (const auto& m : rep.guild.members)
            if (m.characterId == rep.character.id) actorName = m.name;
        if (actorName.empty())
            if (auto* p = PlayerManager::GetInstance().GetPlayer(actor)) actorName = p->name;

        switch (rep.kind)
        {
        case K::GuildCreate:
            printf("[GUILD] created %u '%s' by character %lld\n", guildId, rep.guild.name.c_str(), (long long)rep.character.id);
            if (actor) SendGuildSnapshot(actor, guildId);
            break;
        case K::GuildJoin:
            printf("[GUILD] character %lld joined %u\n", (long long)rep.character.id, guildId);
            if (Guild* guild = GuildManager::GetInstance().GetGuild(guildId))
                for (auto& m : guild->members)
                    if (m.playerId && m.playerId != actor) SendGuildMemberUpdate(m.playerId, guildId, 0, actor, actorName.c_str(), (uint8_t)GuildRank::Member);
            if (actor) SendGuildSnapshot(actor, guildId);
            break;
        case K::GuildLeave:
            if (!rep.guildExists)
            {
                printf("[GUILD] %u disbanded (leader left)\n", guildId);
                for (uint32_t sid : before)
                {
                    auto* p = PlayerManager::GetInstance().GetPlayer(sid);
                    SendGuildMemberUpdate(sid, guildId, 1, sid, p ? p->name : "", (uint8_t)GuildRank::Member);
                    SendGuildCleared(sid);
                }
            }
            else
            {
                printf("[GUILD] character %lld left %u\n", (long long)rep.character.id, guildId);
                for (uint32_t sid : before)
                    SendGuildMemberUpdate(sid, guildId, 1, actor, actorName.c_str(), (uint8_t)GuildRank::Member);
                if (actor) SendGuildCleared(actor);
            }
            break;
        default:
            break;
        }
    }

    void HandleGuildChat(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        C2S_GuildChat* chat = (C2S_GuildChat*)data;
        auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        if (!player || player->guildId == 0) return;

        // Recipients come only from the cached members (corrected on every reload); a sender that is not a cached
        // member of its guildId gets no delivery.
        const std::vector<uint32_t> recipients = GuildManager::GetInstance().ChatRecipients(player->guildId, player->characterDbId);
        if (recipients.empty()) return;

        S2C_GuildChat msg;
        msg.senderId = session->sessionId;
        mmo::platform::CopyStr(msg.senderName, player->name);
        mmo::platform::CopyStr(msg.message, chat->message);

        for (uint32_t to : recipients)
        {
            auto sess = NetworkManager::GetInstance().GetSession(to);
            if (sess)
            {
                SendPacket(sess, PacketType::S2C_GuildChat, &msg, sizeof(msg));
            }
        }
    }

    void HandleLeaderboard(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        struct PlayerRanking
        {
            uint32_t playerId;
            char name[MAX_NAME_LENGTH];
            uint16_t level;
            uint32_t exp;
            char guildName[MAX_NAME_LENGTH];
        };

        std::vector<PlayerRanking> rankings;

        PlayerManager::GetInstance().ForEachPlayer([&](uint32_t id, PlayerEntity& player) {
            PlayerRanking r;
            r.playerId = id;
            mmo::platform::CopyStr(r.name, player.name);
            r.level = player.level;
            r.exp = player.exp;
            memset(r.guildName, 0, sizeof(r.guildName));
            if (player.guildId > 0)
            {
                auto* guild = GuildManager::GetInstance().GetGuild(player.guildId);
                if (guild) mmo::platform::CopyStr(r.guildName, guild->name);
            }
            rankings.push_back(r);
        });

        std::sort(rankings.begin(), rankings.end(), [](const PlayerRanking& a, const PlayerRanking& b) {
            return a.level > b.level || (a.level == b.level && a.exp > b.exp);
        });

        if (rankings.size() > LEADERBOARD_MAX_ENTRIES)
            rankings.resize(LEADERBOARD_MAX_ENTRIES);

        S2C_LeaderboardData header;
        header.entryCount = rankings.size();
        SendPacket(session, PacketType::S2C_LeaderboardData, &header, sizeof(header));

        for (auto& r : rankings)
        {
            LeaderboardEntry entry;
            entry.playerId = r.playerId;
            mmo::platform::CopyStr(entry.name, r.name);
            entry.level = r.level;
            entry.exp = r.exp;
            mmo::platform::CopyStr(entry.guildName, r.guildName);
            SendPacket(session, PacketType::S2C_LeaderboardData, &entry, sizeof(entry));
        }
    }

    void HandleHeartbeat(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        session->lastHeartbeat = mmo::platform::NowMs();
        uint8_t ack = 1;
        SendPacket(session, PacketType::S2C_HeartbeatAck, &ack, sizeof(ack));
    }

    void HandleLogout(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        if (player)
        {
            printf("[LOGOUT] Player '%s' (session %u) logging out\n", player->name, session->sessionId);

            if (player->guildId > 0)
            {
                GuildManager::GetInstance().SetMemberSession(player->guildId, player->characterDbId, 0);
            }

            SaveCharacter(session->sessionId, *player);
            lastSaved.erase(session->sessionId);
            if (player->accountDbId != 0) onlineAccounts.erase(player->accountDbId);

            if (player->characterCreated)
            {
                // Observers get an explicit PlayerLeave from the AOI at the next tick.
                const auto key = mmo::core::MakeKey(mmo::core::EntityKind::Player, session->sessionId);
                aoi.Remove(key);
                interest.RemoveObserver(key);
                movedThisTick.erase(session->sessionId);
            }

            outbox.erase(session->sessionId);
            PlayerManager::GetInstance().RemovePlayer(session->sessionId);
        }

        session->Disconnect();
    }

    void SendMapData(std::shared_ptr<NetworkSession> session)
    {
        struct MapTileData
        {
            uint8_t tileType;
        };

        const int W = world::g_width, H = world::g_height;
        S2C_MapData mapHeader;
        mapHeader.mapId = mapContext.mapId;
        mapHeader.width = W;
        mapHeader.height = H;
        // The legacy protocol ships the whole map as one packet. Large load-test worlds would exceed the per-session
        // outbound budget, so they send the header only (tileCount 0); chunked/procedural map transfer is protocol v2.
        const bool dump = (size_t)W * (size_t)H <= LEGACY_TILE_DUMP_MAX;
        mapHeader.tileCount = dump ? W * H : 0;
        SendPacket(session, PacketType::S2C_MapData, &mapHeader, sizeof(mapHeader));
        if (!dump) return;

        std::vector<MapTileData> tiles((size_t)W * H);
        for (int y = 0; y < H; y++)
        {
            for (int x = 0; x < W; x++)
            {
                uint8_t& t = tiles[(size_t)y * W + x].tileType;
                if (x == 0 || y == 0 || x == W - 1 || y == H - 1) t = (uint8_t)TileType::Wall;
                else if (x % 20 == 0 || y % 20 == 0) t = (uint8_t)TileType::Path;
                else if ((x * 7 + y * 13) % 37 == 0) t = (uint8_t)TileType::Tree;
                else if ((x * 11 + y * 17) % 53 == 0) t = (uint8_t)TileType::Rock;
                else if ((x * 3 + y * 5) % 71 == 0) t = (uint8_t)TileType::Water;
                else t = (uint8_t)TileType::Grass;
            }
        }
        if (verbose) printf("[MAPDATA] Session %u: sending %d tiles (%dx%d)\n", session->sessionId, W * H, W, H);
        SendPacket(session, PacketType::S2C_MapData, tiles.data(), tiles.size() * sizeof(MapTileData));
    }

    void SendNearbyMonsters(std::shared_ptr<NetworkSession> session)
    {
        auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        if (!player) return;

        auto& monsters = MonsterManager::GetInstance().GetMonsters();
        int count = 0;
        for (auto& monster : monsters)
        {
            if (!monster.isAlive) continue;

            float dx = monster.x - player->x;
            float dy = monster.y - player->y;
            float dist = sqrt(dx * dx + dy * dy);
            if (dist < 30.0f)
            {
                S2C_MonsterSpawn spawn;
                spawn.monsterId = monster.id;
                spawn.monsterType = (uint8_t)monster.type;
                spawn.x = monster.x;
                spawn.y = monster.y;
                spawn.level = monster.level;
                spawn.hp = monster.hp;
                spawn.maxHp = monster.maxHp;
                SendPacket(session, PacketType::S2C_MonsterSpawn, &spawn, sizeof(spawn));
                count++;
            }
        }
        if (verbose) printf("[NEARBY] Session %u: sending %d nearby monsters\n", session->sessionId, count);
    }

    void SendExpUpdate(std::shared_ptr<NetworkSession> session)
    {
        auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        if (!player) return;

        S2C_ExpUpdate expUpdate;
        expUpdate.currentExp = player->exp;
        expUpdate.requiredExp = player->GetRequiredExp();
        expUpdate.level = player->level;
        SendPacket(session, PacketType::S2C_ExpUpdate, &expUpdate, sizeof(expUpdate));
    }

    void CheckTimeouts()
    {
        uint64_t now = mmo::platform::NowMs();
        std::vector<uint32_t> timeouts;

        PlayerManager::GetInstance().ForEachPlayer([&](uint32_t id, PlayerEntity& player) {
            auto session = NetworkManager::GetInstance().GetSession(id);
            if (session && now - session->lastHeartbeat > HEARTBEAT_INTERVAL_MS * 6)
            {
                timeouts.push_back(id);
            }
        });

        for (auto id : timeouts)
        {
            auto session = NetworkManager::GetInstance().GetSession(id);
            if (session)
            {
                printf("[TIMEOUT] Session %u timed out - kicking\n", id);
                HandleLogout(session, nullptr, 0);
            }
        }
    }
};
