#include <cctype>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include "Core/GameServer.h"
#include "Core/GatewayFlags.h"
#include "Core/GameThreadPriority.h"  // lane r67
#include "SchemaUpgrade.h"
#include "DeployLock.h"
#include "StoreFactory.h"
#ifdef MMO_HAS_REGISTRY_CLIENT
#include "Services/RegistryControlClient.h"
#include <asio/ip/address.hpp>
#include <random>
// Numeric IP + player port -> control-wire endpoint (same rules as the registry client).
static bool AdvertisedEndpoint(const std::string& text, uint16_t port, mmo::services::ServiceEndpoint& out)
{
    asio::error_code ec;
    const auto a = asio::ip::make_address(text, ec);
    if (ec || !port) return false;
    mmo::services::ServiceEndpoint e;
    e.port = port;
    if (a.is_v4()) { e.family = 4; const auto b = a.to_v4().to_bytes(); std::copy(b.begin(), b.end(), e.address.begin()); }
    else { e.family = 6; e.address = a.to_v6().to_bytes(); }
    if (!mmo::services::control_codec_detail::ValidEndpoint(e)) return false;
    out = e;
    return true;
}
#endif

#ifdef MMO_HAVE_MAP_SOCIAL_WORKER
#include "Services/MapSocialWorker.h"
#include <functional>
#include <random>
#endif

#ifdef _WIN32
#include <windows.h>
#else
#include <csignal>
#endif

// --bind: strict numeric dotted IPv4 (4 decimal octets 0-255, no leading zeros, no DNS), checked before listening.
static bool IsDottedIPv4(const std::string& t)
{
    int parts = 0;
    size_t i = 0;
    while (i <= t.size()) {
        size_t j = i;
        while (j < t.size() && t[j] >= '0' && t[j] <= '9') j++;
        const size_t n = j - i;
        if (n == 0 || n > 3 || (n > 1 && t[i] == '0') || std::stoi(t.substr(i, n)) > 255) return false;
        parts++;
        if (j == t.size()) break;
        if (t[j] != '.' || parts == 4) return false;
        i = j + 1;
    }
    return parts == 4;
}

// Usage: MMOGameServer [--db PATH] [--port N] [--kdf-iterations N] [--monsters N] [--seed S] [--verbose] [--map-size N] [--spawn-random]
//   --monsters/--seed: deterministic test fixtures; --verbose: per-packet logs
//   --bind            player listener address: numeric IPv4 only (no hostname, no IPv6); default 0.0.0.0
//   --db              SQLite file (default: mmogame.db next to the executable)
//   --port            TCP port (default: SERVER_PORT)
//   --motion-snapshot-interval N  Motion v1 WorldSnapshot every N ticks (1..4, default 1; out of range / malformed:
//                     exit 2). Phased per observer; SelfAck and MotionReady.tickHz stay at the simulation rate.
//   --required-client-build N  exact latest client build accepted by the C2S_ClientHello gate (1..2^32-1, default
//                     ClientReleaseRules::kClientBuildId). 0 / malformed: exit 2. Any other build gets UpdateRequired.
//   --exp-profile legacy|exp16  experience profile of the stores (default legacy). Any other value: exit 2.
//                     exp16 (schema16 E3 CANDIDATE gate, not release approval) starts only with
//                     --required-client-build 2, a SQLite --db and --db-instance-id; otherwise exit 2 before any
//                     store open or listener. A wrong id, a v15 file or a wrong profile row also fails before the listener.
//   --db-instance-id ID  exact db_instance_id of the schema-16 database (8..64 of [A-Za-z0-9_-]; malformed: exit 2).
//                     Trusted operator config; used by the Exp16 store open. Ignored by legacy.
//   --party-awards    schema17 party EXP/gold awards (Mode A LocalRoster, lane D2). Requires --exp-profile exp16 and a
//                     SQLite or PostgreSQL --db already upgraded to schema 17 (opened only through the explicit V17
//                     path); otherwise
//                     startup is refused before the listener. Off (default): the unchanged single-killer kill path.
//   --party-reward-feedback  opt-in party reward hints (C2S 52 -> S2C 1055; S2C 1054 per fresh committed award).
//                     Off (default): C2S 52 ignored. Ready (1,17) only with --party-awards (schema 17), else (0,0).
//   --guild-invite-only      guild invite v1 policy: a non-GM C2S_GuildJoin must consume a matching live invite (default off).
//   --lag-comp off|probe|on  lag compensation (default off = unchanged). probe: RTT probe only; on: also widen
//                player->monster basic attack/skill range by the capped CompensationTiles. Probe opcodes are not in
//                the release Protocol yet, so the ping sink is a stub (no ping on the wire in any mode).
//   --net-dev-features-v1  net.dev_features_v1.enabled (default off): Hello also accepts exactly protocol 1 build 3
//                (DevelopmentFeaturesV1); C2S 55/5B + 59/12B framing, S2C 1060/12B pings to such sessions only.
//   --net-dev-dungeon-v1  net.dev_dungeon_v1.enabled (default off): Hello also accepts exactly protocol 1 build 4
//                (DevelopmentDungeonV1); C2S 55/5B + 56/24B framing; 56 = dungeon admission (needs --dungeon-catalog).
//   --net-dev-town-v1  net.dev_town_v1.enabled (default off): DevelopmentTownV1. Hello accepts ONLY protocol 1 build 5
//                (every other tuple: UpdateRequired, build 5); C2S 81/13B 82/21B 83/30B 84/35B (town NPC / shop).
//                Requires --npcs FILE and --town-catalog FILE (exit 2 otherwise).
//   --net-dev-town-v2  net.dev_town_v2.enabled (default off, lane server6): DevelopmentTownV2. Needs --net-dev-town-v1
//                and --companion-catalog FILE. Hello also accepts exactly protocol 1 build 6; C2S 85..88 (Goddess /
//                pets, points only). Build 5 output unchanged.
//   --npcs FILE  town NPC table (Server/Data/town_npcs.txt format). Any parse error: exit 2.
//   --town-catalog FILE  town shop catalog (Server/Data/item_catalog_town.txt format). Invalid: exit 2.
//   --dungeon-catalog FILE  dungeon V1 catalog (Server/World/DungeonCatalog.h). Unset or "enabled 0": OFF. Invalid: exit 2.
//                C2S 56 is admitted only under --net-dev-dungeon-v1; 57/58/64 by no profile yet.
//   --collision off|shadow  terrain collision (default off). shadow: also evaluate every player move with the Shared
//                     fixed-point solver; legacy movement stays authoritative; counters only ([COLLISION-SHADOW*]).
//                     shadow needs --map-size <= 4096 (else exit 2). enforce is not implemented (usage error).
//   --map-validate off|warn|strict  placement rule (Server/World/SpawnPlacement.h): monsters/players are only placed
//                     on standable cells (blocked configured point -> nearest standable cell). Startup log [MAP-VALIDATE].
//                     warn (default): violations logged; strict: any violation (or no grid, --map-size > 4096) exits 2;
//                     off: legacy placement, no grid, no validation.
//   --chat-scope legacy|aoi  legacy C2S_Chat say delivery: legacy = server-wide (default), aoi = sender + AOI
//                     observers on this map. Any other value: exit 2 (the value is not echoed).
//   --auto-respawn-ms N  server-side respawn of a dead player after N ms (0..600000, default 0 = off: C2S_Respawn only)
//   --respawn-min-dead-ms N  minimum time dead before any respawn (0..600000, default 3000). Malformed / out of
//                     range: exit 2 (the value is not echoed).
//   --fixture-monster-respawn-ms N  test fixture: monster respawn delay (1000..600000 ms; default RESPAWN_TIME_MS 5000)
//   --fixture-drop-item  test fixture: every kill drops exactly this item id (validated at startup, exit 2 if unknown)
//   --node-id         character lease owner node id (default 1, nonzero; must be unique per game server process
//                     sharing one database)
//   --boot-id         boot id of this process start (1..2^63-1) for region AND character leases; default random.
//                     Required once a Registry client is configured (each start needs a fresh, admitted boot id).
//   --standby         hot standby of this map's region (registered mode + --boot-id + --map-id, else exit 2): tail
//                     the owner read-only, take over after its lease expires (DB clock), restore, publish the ready
//                     proof, then bind the player port. Any continuity/epoch fault or registration loss: exit 4.
//   --portals FILE    portal table (Core/PortalTable.h format); validated at startup, any error -> exit 2 (the
//                     message names the line number only, never file contents)
//   --enable-portals  let portals trigger (requires --portals; a trigger additionally requires a FrontendTlsAttested
//                     session, which nothing sets yet, so portals do not fire in this build)
//   --gm-commands     enable GM chat commands ('/...' from accounts listed in the gm_accounts extension; default
//                     OFF: every '/' message gets "Unknown command"). Grant/revoke/provision with tools/gmctl (offline).
//   --kdf-iterations  PBKDF2 work factor for new/upgraded password hashes (default 600000; tests may lower it)
// Stop: Ctrl+C / CTRL_BREAK_EVENT (Windows) or SIGINT / SIGTERM (POSIX) -> saves every online character,
// closes the DB, exits 0 (3 = some snapshots could not be written to the DB and were quarantined to
// <db>.unsaved-<time>.txt). Windows console close waits up to 4.5 s (not verified by tests).
// Exit 5: Registry unreachable for the whole registration wait (only with a Registry client).
// Exit 4: Registry refused this boot / heartbeat refused at runtime, or shared-world authority refused (another live server holds this map's region lease) or lost at runtime
// (fail-stop after saving characters).

#ifdef _WIN32
// Signaled after Run() returned (all characters saved or quarantined).
static HANDLE g_shutdownComplete = nullptr;

static BOOL WINAPI OnConsoleCtrl(DWORD type)
{
    switch (type)
    {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
        GameServer::RequestStop();
        return TRUE;
    case CTRL_CLOSE_EVENT:
    case CTRL_LOGOFF_EVENT:
    case CTRL_SHUTDOWN_EVENT:
        // Windows terminates the process when this handler returns (hard limit ~5 s for close),
        // so wait here for the save to finish instead of returning immediately.
        GameServer::RequestStop();
        if (g_shutdownComplete) WaitForSingleObject(g_shutdownComplete, 4500);
        return TRUE;
    }
    return FALSE;
}

static void InstallStopHandlers()
{
    g_shutdownComplete = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    SetConsoleCtrlHandler(OnConsoleCtrl, TRUE);
}

static void SignalShutdownComplete()
{
    if (g_shutdownComplete) SetEvent(g_shutdownComplete);
}
#else
extern "C" void OnStopSignal(int) { GameServer::RequestStop(); }  // only touches a lock-free atomic

static void InstallStopHandlers()
{
    struct sigaction sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sa_handler = OnStopSignal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    std::signal(SIGPIPE, SIG_IGN);  // a closed peer must not kill the server
}

static void SignalShutdownComplete() {}
#endif

static std::string DefaultDbPath(const char* argv0)
{
    std::error_code ec;
    std::filesystem::path exe = std::filesystem::absolute(argv0 ? argv0 : "", ec);
    if (ec || !exe.has_parent_path()) return "mmogame.db";
    return (exe.parent_path() / "mmogame.db").string();
}

static bool ParseUint(const char* s, unsigned long minV, unsigned long maxV, unsigned long& out)
{
    char* end = nullptr;
    unsigned long v = strtoul(s, &end, 10);
    if (!s[0] || *end || v < minV || v > maxV) return false;
    out = v;
    return true;
}

// Character lease owner node id: decimal, nonzero, below 2^63 (stored bit-cast in signed DB columns).
static bool ParseNodeId(const char* s, unsigned long long& out)
{
    if (!s[0] || !isdigit((unsigned char)s[0])) return false;
    char* end = nullptr;
    errno = 0;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno != 0 || *end || v == 0 || v > 0x7fffffffffffffffULL) return false;
    out = v;
    return true;
}

// Instance ids appear in logs/metrics JSON and later in the registry: keep them to a safe charset.
static bool ValidInstanceId(const char* s)
{
    size_t n = strlen(s);
    if (n == 0 || n > 32) return false;
    for (size_t i = 0; i < n; i++)
        if (!isalnum((unsigned char)s[i]) && s[i] != '_' && s[i] != '-') return false;
    return true;
}

// Strict dotted-quad IPv4 (numeric only, no leading zeros, no host names); the social client needs a literal address.
static bool ParseIpv4(const char* s)
{
    int parts = 0;
    while (true)
    {
        if (!isdigit((unsigned char)*s)) return false;
        unsigned v = 0;
        int digits = 0;
        const char* start = s;
        while (isdigit((unsigned char)*s)) { v = v * 10 + (unsigned)(*s - '0'); s++; if (++digits > 3) return false; }
        if (v > 255 || (digits > 1 && *start == '0')) return false;
        parts++;
        if (*s == 0) return parts == 4;
        if (*s != '.' || parts == 4) return false;
        s++;
    }
}

// Map social worker flags (--social-*): all or none, registered mode only. Values are never echoed.
struct SocialFlags
{
    std::string ip, ca, cert, key;
    unsigned long port = 0;
    unsigned long long node = 0, boot = 0, world = 0;
    int given = 0;  // bitmask of the 8 flags
    static constexpr int kAll = 0xff;
};

int main(int argc, char** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    // C3f (R-09): `--upgrade-schema <db> --backup-dir <dir> [--backup-name N] [--db-instance-id ID]` (SQLite) or
    // `--upgrade-schema postgres:<conninfo> --confirm-pg-backup-taken` (PostgreSQL; the flag is ONLY the operator's
    // statement that a backup exists, nothing verifies it). Runs, then exits (0 ok, 1 refused/failed, 2 usage). A
    // schema gate only: NOT the ownership gate (C3d / C4 remain open).
    if (argc > 1 && !strcmp(argv[1], "--upgrade-schema"))
    {
        if (argc < 3)
        {
            printf("[UPGRADE] usage: --upgrade-schema <db> --backup-dir <dir> | --upgrade-schema postgres:<conninfo> --confirm-pg-backup-taken\n");
            return 2;
        }
        mmo::persist::upgrade::SqliteUpgradeArgs ua;
        ua.db = argv[2];
        bool confirmPg = false;
        for (int i = 3; i < argc; i++)
        {
            const bool hasValue = i + 1 < argc;
            if (!strcmp(argv[i], "--backup-dir") && hasValue) ua.backupDir = argv[++i];
            else if (!strcmp(argv[i], "--backup-name") && hasValue) ua.backupName = argv[++i];
            else if (!strcmp(argv[i], "--db-instance-id") && hasValue) ua.dbInstanceId = argv[++i];
            else if (!strcmp(argv[i], "--confirm-pg-backup-taken")) confirmPg = true;
            else { printf("[UPGRADE] unknown or incomplete option (not echoed)\n"); return 2; }
        }
        const mmo::store::BackendUrl b = mmo::store::ParseBackendUrl(ua.db);
        if (b.kind == mmo::store::BackendKind::Postgres)
        {
            if (!ua.backupDir.empty() || !ua.backupName.empty() || !ua.dbInstanceId.empty())
            {
                printf("[UPGRADE] PostgreSQL takes only --confirm-pg-backup-taken\n");
                return 2;
            }
            return mmo::store::UpgradePgSchemaCli(b.target, confirmPg);
        }
        if (b.kind != mmo::store::BackendKind::Sqlite || confirmPg)
        {
            printf("[UPGRADE] invalid database url or option for SQLite\n");
            return 2;
        }
        ua.db = b.target;
        std::string backupPath, digest;
        return mmo::persist::upgrade::RunSqliteUpgrade(ua, backupPath, digest);
    }
    std::string dbPath = DefaultDbPath(argc > 0 ? argv[0] : nullptr);
    unsigned long port = SERVER_PORT;
    unsigned long kdf = 600000;
    unsigned long monsters = 0, seed = 0, mapSize = MAP_WIDTH, mapId = 1;
    unsigned long long nodeId = 1;
    unsigned long long bootId = 0;  // 0 = random (standalone)
    unsigned long fixtureDropItem = 0;
    unsigned long fixtureMonsterRespawnMs = 0;
    unsigned long motionSnapshotInterval = 1;
    unsigned long requiredClientBuild = ClientReleaseRules::kClientBuildId;
    mmo::store::ExperienceProfile expProfile = mmo::store::ExperienceProfile::Legacy;  // --exp-profile (schema16 E1)
    std::string dbInstanceId;  // --db-instance-id (schema16 E3)
    bool partyAwards = false;  // --party-awards (schema17 lane D2)
    bool partyRewardFeedback = false;  // --party-reward-feedback (C2S 52 / S2C 1054 / S2C 1055; default off)
    bool guildInviteOnly = false;  // --guild-invite-only (guild invite v1 policy; default off = public C2S_GuildJoin)
    GameServer::Options::ChatScope chatScope = GameServer::Options::ChatScope::Legacy;
    mmo::world::CollisionMode collisionMode = mmo::world::CollisionMode::Off;  // --collision off|shadow
    RttProbe::LagCompMode lagCompMode = RttProbe::LagCompMode::Off;            // --lag-comp off|probe|on
    bool netDevDungeonV1 = false;                                               // --net-dev-dungeon-v1
    bool netDevTownV1 = false;                                                  // --net-dev-town-v1
    bool edinburghOutskirts = false; // --edinburgh-outskirts, independent exact build7 realm
    bool netDevTownV2 = false;                                                  // --net-dev-town-v2 (lane server6)
    std::string companionCatalogPath;                                           // --companion-catalog FILE
    std::string npcsPath, townCatalogPath;                                      // --npcs FILE, --town-catalog FILE
    bool netDevFeaturesV1 = false;                                              // --net-dev-features-v1
    GameServer::Options::MapValidate mapValidate = GameServer::Options::MapValidate::Warn;  // --map-validate off|warn|strict
    bool gmCommands = false;
    std::string bindAddress;  // --bind: empty = 0.0.0.0 (unchanged default)
    unsigned long autoRespawnMs = 0, respawnMinDeadMs = 3000;
    // Registered mode (all of --registry, --registry-node-id, TLS files, --boot-id, --advertise-ip).
    std::string registryAddr, registryCa, registryCert, registryKey, advertiseIp;
    unsigned long long registryNodeId = 0;
    unsigned long registryWaitMs = 30000;
    bool anyRegistryFlag = false;
    bool nodeIdGiven = false;
    mmo::core::GatewayFlags gateway;  // Map Gateway ingress (mTLS, pinned Gateway peers); registered mode only
    std::string instanceId = "1";
    bool haveMonsters = false, verbose = false, spawnRandom = false;
    bool standby = false, mapIdGiven = false;
    SocialFlags social;
    std::string portalsPath;
    std::string dungeonCatalogPath;  // --dungeon-catalog FILE (dungeon V1 catalog; unset = OFF)
    bool enablePortals = false;
    mmo::core::GameThreadSchedOptions gameSched;  // lane r67
    for (int i = 1; i < argc; i++)
    {
        bool hasValue = i + 1 < argc;
        if (!strcmp(argv[i], "--db") && hasValue) dbPath = argv[++i];
        else if (!strcmp(argv[i], "--bind") && hasValue && bindAddress.empty() && argv[i + 1][0]) bindAddress = argv[++i];
        else if (!strcmp(argv[i], "--port") && hasValue && ParseUint(argv[i + 1], 1, 65535, port)) i++;
        else if (!strcmp(argv[i], "--kdf-iterations") && hasValue && ParseUint(argv[i + 1], 1000, 2000000, kdf)) i++;
        else if (!strcmp(argv[i], "--monsters") && hasValue && ParseUint(argv[i + 1], 0, 100000, monsters)) { haveMonsters = true; i++; }
        else if (!strcmp(argv[i], "--seed") && hasValue && ParseUint(argv[i + 1], 1, 4294967295ul, seed)) i++;
        else if (!strcmp(argv[i], "--verbose")) verbose = true;
        else if (!strcmp(argv[i], "--gm-commands")) gmCommands = true;
        else if (!strcmp(argv[i], "--portals") && hasValue && argv[i + 1][0]) portalsPath = argv[++i];
        else if (!strcmp(argv[i], "--dungeon-catalog") && hasValue && argv[i + 1][0]) dungeonCatalogPath = argv[++i];
        else if (!strcmp(argv[i], "--enable-portals")) enablePortals = true;
        else if (!strcmp(argv[i], "--spawn-random")) spawnRandom = true;
        else if (!strcmp(argv[i], "--map-id") && hasValue && ParseUint(argv[i + 1], 1, 65535, mapId)) { mapIdGiven = true; i++; }
        else if (!strcmp(argv[i], "--standby")) standby = true;
        else if (!strcmp(argv[i], "--instance-id") && hasValue && ValidInstanceId(argv[i + 1])) instanceId = argv[++i];
        else if (!strcmp(argv[i], "--map-size") && hasValue && ParseUint(argv[i + 1], 100, 8192, mapSize)) i++;
        else if (!strcmp(argv[i], "--node-id") && hasValue && ParseNodeId(argv[i + 1], nodeId)) { nodeIdGiven = true; i++; }
        else if (!strcmp(argv[i], "--gateway-ca") && hasValue) { gateway.caFile = argv[++i]; gateway.any = true; }
        else if (!strcmp(argv[i], "--gateway-cert") && hasValue) { gateway.certificateFile = argv[++i]; gateway.any = true; }
        else if (!strcmp(argv[i], "--gateway-key") && hasValue) { gateway.privateKeyFile = argv[++i]; gateway.any = true; }
        else if (!strcmp(argv[i], "--gateway-peer") && hasValue)
        {
            gateway.any = true;
            if (!mmo::core::AddGatewayPeer(gateway, argv[++i]))
            {
                printf("[GATEWAY] invalid or duplicate --gateway-peer (expected NODE@BOOT, decimal, nonzero, one boot per node)\n");
                return 2;
            }
        }
        else if (!strcmp(argv[i], "--boot-id") && hasValue && ParseNodeId(argv[i + 1], bootId)) i++;
        else if (!strcmp(argv[i], "--registry") && hasValue) { registryAddr = argv[++i]; anyRegistryFlag = true; }
        else if (!strcmp(argv[i], "--registry-node-id") && hasValue && ParseNodeId(argv[i + 1], registryNodeId)) { anyRegistryFlag = true; i++; }
        else if (!strcmp(argv[i], "--registry-ca") && hasValue) { registryCa = argv[++i]; anyRegistryFlag = true; }
        else if (!strcmp(argv[i], "--registry-cert") && hasValue) { registryCert = argv[++i]; anyRegistryFlag = true; }
        else if (!strcmp(argv[i], "--registry-key") && hasValue) { registryKey = argv[++i]; anyRegistryFlag = true; }
        else if (!strcmp(argv[i], "--advertise-ip") && hasValue) { advertiseIp = argv[++i]; anyRegistryFlag = true; }
        else if (!strcmp(argv[i], "--registry-wait-ms") && hasValue && ParseUint(argv[i + 1], 1000, 600000, registryWaitMs)) { anyRegistryFlag = true; i++; }
        else if (!strcmp(argv[i], "--social-ip") && hasValue && ParseIpv4(argv[i + 1])) { social.ip = argv[++i]; social.given |= 1; }
        else if (!strcmp(argv[i], "--social-port") && hasValue && ParseUint(argv[i + 1], 1, 65535, social.port)) { social.given |= 2; i++; }
        else if (!strcmp(argv[i], "--social-node-id") && hasValue && ParseNodeId(argv[i + 1], social.node)) { social.given |= 4; i++; }
        else if (!strcmp(argv[i], "--social-boot-id") && hasValue && ParseNodeId(argv[i + 1], social.boot)) { social.given |= 8; i++; }
        else if (!strcmp(argv[i], "--social-ca") && hasValue && argv[i + 1][0]) { social.ca = argv[++i]; social.given |= 16; }
        else if (!strcmp(argv[i], "--social-cert") && hasValue && argv[i + 1][0]) { social.cert = argv[++i]; social.given |= 32; }
        else if (!strcmp(argv[i], "--social-key") && hasValue && argv[i + 1][0]) { social.key = argv[++i]; social.given |= 64; }
        else if (!strcmp(argv[i], "--social-world-id") && hasValue && ParseNodeId(argv[i + 1], social.world)) { social.given |= 128; i++; }
        else if (!strcmp(argv[i], "--fixture-monster-respawn-ms") && hasValue && isdigit((unsigned char)argv[i + 1][0]) && ParseUint(argv[i + 1], 1000, 600000, fixtureMonsterRespawnMs)) i++;
        else if (!strcmp(argv[i], "--fixture-drop-item") && hasValue && ParseUint(argv[i + 1], 1, 4294967295ul, fixtureDropItem)) i++;
        else if (!strcmp(argv[i], "--auto-respawn-ms") && hasValue && isdigit((unsigned char)argv[i + 1][0]) && ParseUint(argv[i + 1], 0, 600000, autoRespawnMs)) i++;
        else if (!strcmp(argv[i], "--respawn-min-dead-ms") && hasValue && isdigit((unsigned char)argv[i + 1][0]) && ParseUint(argv[i + 1], 0, 600000, respawnMinDeadMs)) i++;
        else if (!strcmp(argv[i], "--required-client-build") && hasValue && isdigit((unsigned char)argv[i + 1][0]) && ParseUint(argv[i + 1], 0, 4294967295ul, requiredClientBuild))
        {
            i++;
            if (requiredClientBuild == 0)
            {
                printf("[HELLO] --required-client-build must be nonzero (1-4294967295)\n");
                return 2;
            }
        }
        else if (!strcmp(argv[i], "--motion-snapshot-interval") && hasValue && isdigit((unsigned char)argv[i + 1][0]) && ParseUint(argv[i + 1], 1, 4, motionSnapshotInterval)) i++;
        else if (!strcmp(argv[i], "--exp-profile") && hasValue && !strcmp(argv[i + 1], "legacy")) { expProfile = mmo::store::ExperienceProfile::Legacy; i++; }
        else if (!strcmp(argv[i], "--exp-profile") && hasValue && !strcmp(argv[i + 1], "exp16")) { expProfile = mmo::store::ExperienceProfile::Exp16; i++; }
        else if (!strcmp(argv[i], "--db-instance-id") && hasValue && mmo::persist::ValidDbInstanceId(argv[i + 1])) dbInstanceId = argv[++i];
        else if (!strcmp(argv[i], "--party-awards")) partyAwards = true;
        else if (!strcmp(argv[i], "--party-reward-feedback")) partyRewardFeedback = true;
        else if (!strcmp(argv[i], "--guild-invite-only")) guildInviteOnly = true;
        else if (!strcmp(argv[i], "--map-validate") && hasValue && !strcmp(argv[i + 1], "off")) { mapValidate = GameServer::Options::MapValidate::Off; i++; }
        else if (!strcmp(argv[i], "--map-validate") && hasValue && !strcmp(argv[i + 1], "warn")) { mapValidate = GameServer::Options::MapValidate::Warn; i++; }
        else if (!strcmp(argv[i], "--map-validate") && hasValue && !strcmp(argv[i + 1], "strict")) { mapValidate = GameServer::Options::MapValidate::Strict; i++; }
        else if (!strcmp(argv[i], "--collision") && hasValue && mmo::world::ParseCollisionMode(argv[i + 1], collisionMode)) i++;
        else if (!strcmp(argv[i], "--net-dev-features-v1")) netDevFeaturesV1 = true;
        else if (!strcmp(argv[i], "--net-dev-dungeon-v1")) netDevDungeonV1 = true;
        else if (!strcmp(argv[i], "--net-dev-town-v1")) netDevTownV1 = true;
        else if (!strcmp(argv[i], "--edinburgh-outskirts")) edinburghOutskirts = true;
        else if (!strcmp(argv[i], "--net-dev-town-v2")) netDevTownV2 = true;
        else if (!strcmp(argv[i], "--companion-catalog") && hasValue && argv[i + 1][0]) companionCatalogPath = argv[++i];
        else if (!strcmp(argv[i], "--npcs") && hasValue && argv[i + 1][0]) npcsPath = argv[++i];
        else if (!strcmp(argv[i], "--town-catalog") && hasValue && argv[i + 1][0]) townCatalogPath = argv[++i];
        else if (!strcmp(argv[i], "--lag-comp") && hasValue && RttProbe::ParseLagCompMode(argv[i + 1], lagCompMode)) i++;
        else if (!strcmp(argv[i], "--chat-scope") && hasValue && !strcmp(argv[i + 1], "legacy")) { chatScope = GameServer::Options::ChatScope::Legacy; i++; }
        else if (!strcmp(argv[i], "--chat-scope") && hasValue && !strcmp(argv[i + 1], "aoi")) { chatScope = GameServer::Options::ChatScope::Aoi; i++; }
        // lane r67 (R-67): opt-in game-thread scheduling; default = no OS call.
        else if (!strcmp(argv[i], "--game-thread-priority") && hasValue && mmo::core::ParseGameThreadPriority(argv[i + 1], gameSched.priority)) { gameSched.priorityGiven = true; i++; }
        else if (!strcmp(argv[i], "--game-thread-affinity") && hasValue && mmo::core::ParseGameThreadAffinity(argv[i + 1], gameSched.affinityCpu)) i++;
        else
        {
            printf("Usage: %s [--db PATH] [--bind IPv4-only a.b.c.d, default 0.0.0.0] [--port 1-65535] [--kdf-iterations 1000-2000000] [--monsters N] [--seed S] [--verbose] [--map-size 100-8192] [--spawn-random] [--map-id 1-65535] [--instance-id [A-Za-z0-9_-]{1,32}] [--node-id 1-9223372036854775807] [--boot-id 1-9223372036854775807] [--fixture-drop-item ITEM_ID] [--fixture-monster-respawn-ms 1000-600000] [--motion-snapshot-interval 1-4] [--required-client-build 1-4294967295] [--chat-scope legacy|aoi] [--game-thread-priority normal|above|high] [--game-thread-affinity 0-63] [--collision off|shadow] [--lag-comp off|probe|on] [--net-dev-features-v1] [--edinburgh-outskirts] [--map-validate off|warn|strict] [--exp-profile legacy|exp16] [--db-instance-id ID] [--party-awards] [--party-reward-feedback] [--guild-invite-only] [--gm-commands] [--auto-respawn-ms 0-600000] [--respawn-min-dead-ms 0-600000] [--portals FILE [--enable-portals]] [--dungeon-catalog FILE] [--standby] [--registry IP:PORT --registry-node-id N --registry-ca F --registry-cert F --registry-key F --advertise-ip IP [--registry-wait-ms 1000-600000]] [--gateway-ca F --gateway-cert F --gateway-key F --gateway-peer NODE@BOOT ...] [--social-ip IPv4 --social-port 1-65535 --social-node-id N --social-boot-id N --social-ca F --social-cert F --social-key F --social-world-id 1-9223372036854775807]\n", argv[0]);
            return 2;
        }
    }
    if (collisionMode != mmo::world::CollisionMode::Off && mapSize > TerrainCollision::kMaxDimension)
    {
        printf("--collision %s needs --map-size <= %u (got %lu)\n", mmo::world::ToString(collisionMode),
            (unsigned)TerrainCollision::kMaxDimension, mapSize);
        return 2;
    }

    InstallStopHandlers();
    auto& server = GameServer::GetInstance();
    GameServer::Options opt;
    opt.port = (uint16_t)port;
    opt.dbPath = dbPath;
    opt.kdfIterations = (uint32_t)kdf;
    opt.monsters = haveMonsters ? (int)monsters : -1;
    opt.seed = (uint32_t)seed;
    opt.verbose = verbose;
    opt.mapSize = (int)mapSize;
    opt.spawnRandom = spawnRandom;
    opt.mapId = (uint32_t)mapId;
    opt.instanceId = instanceId;
    opt.nodeId = (uint64_t)nodeId;
    opt.bootId = (uint64_t)bootId;
    if (social.given)
    {
#ifndef MMO_HAVE_MAP_SOCIAL_WORKER
        printf("[SOCIAL] this build has no Map social worker (MMO_HAVE_MAP_SOCIAL_WORKER); --social-* refused\n");
        return 2;
#else
        if (social.given != SocialFlags::kAll)
        {
            printf("[SOCIAL] --social-* needs all of --social-ip --social-port --social-node-id --social-boot-id --social-ca --social-cert --social-key --social-world-id\n");
            return 2;
        }
        if (!anyRegistryFlag)  // the registry block below rejects partial registered mode with exit 2
        {
            printf("[SOCIAL] --social-* requires full registered mode (--registry ...)\n");
            return 2;
        }
#endif
    }
    if (anyRegistryFlag)
    {
        // Registered mode: every piece is mandatory; partial configuration is a usage error, never a fallback.
        const size_t colon = registryAddr.rfind(':');
        unsigned long registryPort = 0;
        if (registryAddr.empty() || colon == std::string::npos || colon == 0 || !registryNodeId ||
            registryCa.empty() || registryCert.empty() || registryKey.empty() || !bootId ||
            !mmo::core::UsableAdvertiseIp(advertiseIp) ||
            !ParseUint(registryAddr.c_str() + colon + 1, 1, 65535, registryPort))
        {
            printf("[REGISTRY] registered mode needs --registry IP:PORT --registry-node-id --registry-ca --registry-cert --registry-key --boot-id and a numeric --advertise-ip\n");
            return 2;
        }
#ifdef MMO_HAS_REGISTRY_CLIENT
        mmo::services::RegistryControlClient::Config rc;
        rc.tls.localNode = nodeId;
        rc.tls.localBoot = bootId;
        rc.tls.expectedPeerNode = registryNodeId;
        rc.tls.caFile = registryCa;
        rc.tls.certificateFile = registryCert;
        rc.tls.privateKeyFile = registryKey;
        rc.numericAddress = registryAddr.substr(0, colon);
        rc.port = (uint16_t)registryPort;
        rc.registration.role = mmo::services::ControlRole::Map;
        if (!AdvertisedEndpoint(advertiseIp, (uint16_t)port, rc.registration.endpoint))
        {
            printf("[REGISTRY] --advertise-ip %s is not a usable numeric address\n", advertiseIp.c_str());
            return 2;
        }
        rc.registration.capacity = 1000;  // equals GameServer::Options::registryCapacity default
        std::random_device rd;           // request namespace unique to this process start
        rc.requestNamespaceHi = (((uint64_t)rd() << 32) ^ rd() ^ bootId) | 1ull;
        try { opt.registrar = std::make_shared<mmo::services::RegistryControlClient>(rc); }
        catch (const std::exception& e)
        {
            printf("[REGISTRY] invalid registry client configuration: %s\n", e.what());
            return 2;
        }
        opt.advertiseIp = advertiseIp;
        opt.registryWaitMs = (uint32_t)registryWaitMs;
#else
        printf("[REGISTRY] this build has no registry client (MMO_HAS_REGISTRY_CLIENT); registered mode refused\n");
        return 2;
#endif
    }
    if (gateway.any)
    {
#ifndef MMO_HAS_GATEWAY_INGRESS
        printf("[GATEWAY] this build has no gateway ingress\n");
        return 2;
#else
        // Registered mode was fully validated above (any missing piece already exited 2).
        const std::string err = mmo::core::ValidateGatewayFlags(gateway, anyRegistryFlag && nodeIdGiven && bootId != 0);
        if (!err.empty())
        {
            printf("[GATEWAY] %s\n", err.c_str());
            return 2;
        }
        opt.gatewayIngress = true;
        opt.gatewayCa = gateway.caFile;
        opt.gatewayCert = gateway.certificateFile;
        opt.gatewayKey = gateway.privateKeyFile;
        opt.gatewayPeers = gateway.peers;
#endif
    }
    if (standby)
    {
        // Hot standby: only in full registered mode with an explicit boot and map (validated above for registry).
        if (!anyRegistryFlag || !bootId || !mapIdGiven)
        {
            printf("[STANDBY] --standby requires full registered mode, --boot-id and --map-id\n");
            return 2;
        }
        opt.standby = true;
    }
    opt.fixtureDropItem = (uint32_t)fixtureDropItem;
    opt.fixtureMonsterRespawnMs = fixtureMonsterRespawnMs;
    opt.motionSnapshotInterval = (uint32_t)motionSnapshotInterval;
    opt.requiredClientBuild = (uint32_t)requiredClientBuild;
    opt.expProfile = expProfile;  // Exp16: Initialize applies the candidate network gate (exit 2 on refusal)
    opt.dbInstanceId = dbInstanceId;
    opt.partyAwards = partyAwards;  // schema17 lane D2: Initialize refuses without Exp16 + SQLite/PostgreSQL; the store open needs v17
    opt.guildInviteOnly = guildInviteOnly;
    opt.partyRewardFeedback = partyRewardFeedback;  // Ready (1,17) only together with --party-awards on schema 17
    opt.chatScope = chatScope;
    opt.collisionMode = collisionMode;
    opt.lagCompMode = lagCompMode;
    opt.netDevFeaturesV1 = netDevFeaturesV1;
    opt.netDevDungeonV1 = netDevDungeonV1;
    opt.netDevTownV1 = netDevTownV1;
    opt.netDevTownV2 = netDevTownV2;
    opt.edinburghOutskirts = edinburghOutskirts;
    opt.companionCatalogPath = companionCatalogPath;
    opt.npcsPath = npcsPath;
    opt.townCatalogPath = townCatalogPath;
    opt.mapValidate = mapValidate;
    opt.gmCommands = gmCommands;
    if (!bindAddress.empty() && !IsDottedIPv4(bindAddress))
    {
        printf("[NET] --bind: invalid IPv4 address: numeric a.b.c.d IPv4 only (hostnames and IPv6 are refused), e.g. 127.0.0.1\n");
        return 2;
    }
    opt.bindAddress = bindAddress;
    if (gmCommands && (bindAddress.empty() || bindAddress.rfind("127.", 0) != 0))
        printf("[GM] WARNING: ********************************************************************\n"
               "[GM] WARNING: --gm-commands is ON and the player listener is NOT loopback-only (%s).\n"
               "[GM] WARNING: GM accounts are reachable from the network. Use --bind 127.0.0.1 for tests.\n"
               "[GM] WARNING: ********************************************************************\n",
               bindAddress.empty() ? "0.0.0.0" : bindAddress.c_str());
    if (gmCommands) printf("[GM] GM chat commands ENABLED (--gm-commands); permissions from gm_accounts\n");
    // GM-enabled SQLite servers hold the SHARED deployment lock for their lifetime, so gmctl's EXCLUSIVE lock proves
    // they are offline before it writes gm_accounts. Busy (an offline tool holds it) or unsupported -> refuse start.
    // Owned by the GameServer from here on (AdoptDeployLock): it is released only after the DB is closed, on the normal
    // shutdown, on every Initialize failure (AbortStartup) and by member destruction order.
    std::unique_ptr<mmo::deploy::FileDeployLock> gmDeployLock;
    if (gmCommands)
    {
        const auto url = mmo::store::ParseBackendUrl(dbPath);
        if (url.kind == mmo::store::BackendKind::Sqlite)
        {
            mmo::deploy::LockStatus ls = mmo::deploy::LockStatus::Error;
            std::string lerr;
            gmDeployLock = mmo::deploy::AcquireShared(url.target, ls, lerr);
            if (!gmDeployLock)
            {
                printf("[GM] --gm-commands: cannot hold the shared deployment lock (%s): %s\n",
                       mmo::deploy::ToString(ls), lerr.c_str());
                return 2;
            }
            server.AdoptDeployLock(std::move(gmDeployLock));
        }
    }
    opt.autoRespawnMs = autoRespawnMs;
    opt.minDeadMs = respawnMinDeadMs;
    if (enablePortals && portalsPath.empty())
    {
        printf("[PORTAL] --enable-portals requires --portals FILE\n");
        return 2;
    }
    opt.portalTablePath = portalsPath;
    opt.portalsEnabled = enablePortals;
    opt.dungeonCatalogPath = dungeonCatalogPath;  // invalid catalog -> Initialize fails, exit 2
    if (!server.Initialize(opt))
    {
        printf("Failed to initialize server on port %lu\n", port);
        server.AbortStartup();  // close the DB / join workers BEFORE the deployment lock is released
        return server.StartupFailureCode();  // 2 bad config, 4 lease held / registration refused, 5 registry unreachable
    }

#ifdef MMO_HAVE_MAP_SOCIAL_WORKER
    // Built only after Initialize: registration admitted, heartbeat running, region lease ready (or standby takeover
    // done). Injected on this (game) thread before Run(); StopSocial joins it before the heartbeat stops.
    if (social.given == SocialFlags::kAll)
    {
        const std::function<bool()> probe = server.SocialAuthorityProbe();
        if (!probe())
        {
            printf("[SOCIAL] registration not healthy after startup; social bridge not started\n");
        }
        else
        {
            mmo::services::MapSocialClientConfig cc;
            cc.tls.localNode = nodeId;
            cc.tls.localBoot = bootId;  // registered mode requires an explicit --boot-id (validated above)
            cc.tls.expectedPeerNode = social.node;
            cc.tls.caFile = social.ca;
            cc.tls.certificateFile = social.cert;
            cc.tls.privateKeyFile = social.key;
            cc.numericAddress = social.ip;
            cc.port = (uint16_t)social.port;
            cc.expectedPeerBoot = social.boot;
            std::random_device rd;  // request namespace unique to this process start
            cc.requestNamespaceHi = (((uint64_t)rd() << 32) ^ rd() ^ cc.tls.localBoot) | 1ull;
            mmo::services::MapSocialWorkerConfig wc;
            wc.world = social.world;
            wc.authorityUsable = probe;
            wc.makeClient = [cc] { return mmo::services::MakeMapSocialClient(cc); };
            std::shared_ptr<mmo::services::IMapSocialBridge> bridge;
            try { bridge = mmo::services::MakeMapSocialWorker(wc); }
            catch (const std::exception&) { bridge = nullptr; }
            if (!bridge)
            {
                // Paths and keys are never echoed. Fail closed: stop with the normal save path.
                printf("[SOCIAL] invalid Map social worker configuration; stopping\n");
                GameServer::RequestStop();
            }
            else
            {
                server.SetSocialBridge(std::move(bridge), social.world);
                printf("[SOCIAL] Map social bridge started world=%llu\n", (unsigned long long)social.world);
            }
        }
    }
#endif
    {  // lane r67: this is the game/tick thread (Run() below); log the applied setting once.
        std::string schedLog;
        mmo::core::ApplyGameThreadSched(gameSched, schedLog);
        printf("%s\n", schedLog.c_str());
    }
    int code = server.Run();  // returns after a stop request, once all characters are saved (0) or quarantined (3)
    SignalShutdownComplete();
    return code;
}
