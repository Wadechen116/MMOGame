#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <TownRules.h>  // Server/World: safe town map policy (lane p1town)
#include "StoreFactory.h"
#include "DungeonCounterStore.h"  // lane dwire: persisted instance_seq + daily entry counters (profile ON only)
#include "CappedOpen.h"  // schema16 E3: ValidDbInstanceId (Exp16 network gate)
#include "../Platform/Platform.h"
#include <PacketValidation.h>  // S2C_ItemLeave validator (Shared)
#include <HitEventRules.h>    // S2C_HitEvent (1049) validator (Shared)
#include <cstring>
#include <ctime>
#include <fstream>
#include <Protocol.h>
#include <Constants.h>
#include <GameTypes.h>
#include <ItemRules.h>
#include "GameData.h"
// Test seam: gameserver_interleave_tests defines MMO_GAMESERVER_FAKE_NETWORK and provides an in-process
// NetworkSession/NetworkManager (same game-facing API) before including this header. Production never defines it.
#ifndef MMO_GAMESERVER_FAKE_NETWORK
#include "../Network/NetworkManager.h"
#endif
#include "PersistenceService.h"
#include "DeployLock.h"
#include "SaveCoordinator.h"
#include "GuildReconcile.h"
#include "CharacterLease.h"
#include "Backends.h"
#include "RegistrationGate.h"
#include "WorldAuthority.h"
#include "Exp16Runtime.h"  // schema16 E1: Exp16 startup refusal, committed-after apply
#include <Exp16WireDispatch.h>  // schema16 E2: typed 1050/1051/1052 frame preparation (Codex)
static_assert(mmo::core::exp16::kWideBuild == GameplayV2Wire::Build, "Exp16 required build must be the wide wire build");
#include "WorldService.h"
#include "RegionStandby.h"  // StandbyBindRefusal
#include "GuildCache.h"
#include "GuildInviteBook.h"
#include <GuildInviteWire.h>  // guild invitation v1 codecs (Codex)
#include "MapSocialCore.h"
#include "PartyCore.h"
#include "PartyLootCore.h"
#include "PartyRewardFeedbackWire.h"  // S2C 1054 codec (Shared)
#include "PartyAwardCollect.h"  // schema17 lane D2: Mode A (LocalRoster) death-time roster -> per-member awards
#include "PartyVitalsCore.h"
#include <random>
#include "Aoi.h"
#include "MotionCore.h"
#include "VitalsCore.h"
#include <PortalRules.h>  // PortalRules::Valid(S2C_PlayerRespawn)
#include "PortalTable.h"
#include "TransferActor.h"
#include "Crypto.h"  // SHA-256: local ticket single-flight key, connection-bound claim attempt
#include "../Network/IngressSecurity.h"
#include <type_traits>
#include <array>
#include <deque>
#include <map>
#include <set>
#include <PartyRules.h>
#include <ClientReleaseRules.h>
#include <tuple>
#include "TickMetrics.h"
#include "../World/CollisionShadow.h"  // terrain collision shadow mode (diagnostic only)
#include <EdinburghOutskirtsProfile.h>
#include <EdinburghOutskirtsLayout.h>
#include "../World/TownTerrainGate.h"  // lane terrain: authoritative terrain on the town map (town ON only)
#include "../Net/LagCompWiring.h"
#include "../Net/FeatureCapsLatch.h"
#include "../Net/ProbeSendSink.h"
#include "../Net/DungeonRequestState.h"  // dungeon V1 per-connection context + Pending observers (lane dgs; wire OFF)
#include "../Net/DungeonDevProfile.h"    // DevelopmentDungeonV1 profile (lane dadmit; default Disabled)
#include "../Net/DungeonWireCodec.h"     // dungeon V1 byte codec (docs/design/dungeon-wire.md rev4)
#include "../Net/TownDevProfile.h"       // DevelopmentTownV1 profile (lane twire; default Disabled)
#include "../Town/TownWireService.h"     // town NPC / shop service behind DevelopmentTownV1 (lane twire)
#include "../Town/ShopService.h"         // lane catuse: PotionCooldown for catalog potions
#include "../Items/ItemCatalog.h"        // lane sniper: catalog subtype -> class mask on the town equip path
#include "../Town/SharedTownAdapter.h"   // lane catinfo: catalog subtype -> legacy ItemType for S2C 1017 / 1018
#include <CharacterClassMetadata.h>      // lane sniper: Sniper (4) admission
#include "../Town/DbWalletStore.h"       // lane twstore: persisted points + shop receipts (town ON + SQLite)
#include "../Net/TownAdvDevProfile.h"     // lane server6: DevelopmentTownV2 profile (default Disabled)
#include "../Town/TownAdvancedService.h"  // lane server6: Goddess + pets behind DevelopmentTownV2
#include "../Town/TownOutbox.h"          // lane outbox (R-64): Buy / Sell delivery replay at world entry
#include "TownItemStore.h"               // lane twstore: Server/Persistence town item store (own meta table)
#include "../World/NpcRegistry.h"        // --npcs FILE
#include "../World/DungeonCatalog.h"     // --dungeon-catalog FILE (enabled 0|1)
#include <ClientFeatureCapabilities.h>  // C2S 55 body codec (Codex-owned; accepted only with the paired release profile)      // --lag-comp off|probe|on (RTT probe; off = not constructed)
#include <DevelopmentFeatureProfile.h>  // DevelopmentFeaturesV1 paired profile (net.dev_features_v1.enabled, default off)
#include "GmCommands.h"
#include "BenchProfile.h"
#include "TickTimer.h"
#include "DeferredChatFrames.h"
#include <atomic>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <thread>
#include <chrono>
#include <string>
#include <algorithm>
#include <cmath>
#include <cctype>
#include <cstdio>
#include <deque>
#include <variant>
#include <optional>

// S2C_Error text of a pickup refused by the party loot window (WErr::NotLootEligible); code stays 409.
inline constexpr const char* kNotYourLootMessage = "Not your loot yet";

// Party loot decision of one kill (PartyLootCore.h), taken once at kill time from the killer's party as it is then.
// eligible = the killer's party members ONLINE ON THIS MAP SERVER at kill time, in PartyCore Members() order
// (DESIGN CHOICE, conservative: same map is the only test; alive or dead does not matter; no range test; an
// offline or other-map member is excluded). Partyless killer: eligible = {killer}. Immutable afterwards: a member
// leaving between the kill and the drop's appearance keeps the decision taken at kill time.
struct PartyLootPlan {
    uint32_t party = 0;                                 // Map-local PartyId at kill time (0 = solo)
    mmo::core::partyloot::Mode mode = mmo::core::partyloot::Mode::Basic;
    uint64_t dropId = 0;
    std::vector<int64_t> eligible;                      // sanitized, Members() order
    mmo::core::partyloot::Assignment item;              // item owner (Basic: the killer)
    std::vector<std::pair<int64_t, uint64_t>> money;    // equal split, remainder by eligible order, sum == gold
};
constexpr size_t kGameServerMaxLootPlans = 64;
// Outcome of GameServer::ChangePartyLootMode (stable names; a future wire reply maps them 1:1).
enum class PartyLootModeChange : uint8_t {
    Ok,           // mode changed; a state emission (reason ModeChanged) went to every online member
    Unchanged,    // same mode as now: no-op, NOT a change, Sequential cursor kept, nothing emitted
    NotInParty,   // actor id <= 0 or partyless
    StaleParty,   // expectedPartyId != 0 and != the actor's current party (request raced a leave/rejoin)
    NotLeader,    // actor is not PartyCore::Leader of its party (PartyLootCore NotLeader)
    InvalidMode,  // mode value outside Basic/Sequential/Random (raw wire byte)
    CapReached,   // PartyLootCore state cap (Config::maxParties) reached for a new entry
};
enum class PartyLootEmitReason : uint8_t { Snapshot, ModeChanged };

class GameServer
{
public:
    static GameServer& GetInstance()
    {
        static GameServer instance;
        return instance;
    }

    // Player listener with an optional bind address. Transports (and test fakes) without the two-argument
    // Initialize only support the default bind: a non-empty address is refused there instead of being ignored.
    template <typename N>
    static auto InitializeListener(N& n, uint16_t port, const std::string& addr, int)
        -> decltype(n.Initialize(port, addr))
    { return n.Initialize(port, addr); }
    template <typename N>
    static bool InitializeListener(N& n, uint16_t port, const std::string& addr, long)
    { return addr.empty() && n.Initialize(port); }
    template <typename N>
    static bool InitializeListener(N& n, uint16_t port, const std::string& addr) { return InitializeListener(n, port, addr, 0); }
    // Receive-syntax profile of the transport. A transport (or test fake) without the hook has no framer to widen:
    // Disabled is trivially honoured; an enabled profile is still enforced by the ordered dispatcher.
    template <typename N>
    static auto ConfigureDevProfile(N& n, DevelopmentFeatureProfile::Profile p, int)
        -> decltype(bool(n.ConfigureDevelopmentFeatureProfile(p)))
    { return n.ConfigureDevelopmentFeatureProfile(p); }
    template <typename N>
    static bool ConfigureDevProfile(N&, DevelopmentFeatureProfile::Profile, long) { return true; }
    template <typename N>
    static auto ConfigureDungeonFraming(N& n, DungeonDevProfile::Profile p, int)
        -> decltype(bool(n.ConfigureDungeonProfile(p)))
    { return n.ConfigureDungeonProfile(p); }
    template <typename N>
    static bool ConfigureDungeonFraming(N&, DungeonDevProfile::Profile, long) { return true; }
    template <typename N>
    static auto ConfigureTownFraming(N& n, TownDevProfile::Profile p, int)
        -> decltype(bool(n.ConfigureTownProfile(p)))
    { return n.ConfigureTownProfile(p); }
    // A transport without the town hook can only run the profile Disabled.
    template <typename N>
    static bool ConfigureTownFraming(N&, TownDevProfile::Profile p, long) { return !TownDevProfile::Enabled(p); }
    // lane server6: DevelopmentTownV2 receive framing, same pattern.
    template <typename N>
    static auto ConfigureTownAdvFraming(N& n, TownAdvDevProfile::Profile p, int)
        -> decltype(bool(n.ConfigureTownAdvProfile(p)))
    { return n.ConfigureTownAdvProfile(p); }
    template <typename N>
    static bool ConfigureTownAdvFraming(N&, TownAdvDevProfile::Profile p, long) { return !TownAdvDevProfile::Enabled(p); }

    struct Options
    {
        uint16_t port = SERVER_PORT;
        std::string bindAddress;  // player listener: empty = all IPv4 interfaces; else numeric IPv4 (--bind)
        std::string dbPath;
        uint32_t kdfIterations = 600000;
        int monsters = -1;        // -1 = the normal spawn table; N = first N entries of it (0 = none)
        uint32_t seed = 0;        // 0 = time-based; otherwise deterministic spawns and AI randomness
        bool verbose = false;     // per-packet logs
        int mapSize = MAP_WIDTH;
        // Terrain collision (docs/design/terrain-collision.md r2 §8). Off (default): legacy movement code path, untouched.
        // Shadow: every authoritative player move is also evaluated by the Shared fixed-point solver on copies; legacy
        // stays authoritative; counters/logs only ([COLLISION-SHADOW]). Enforce: not implemented (main.cpp refuses it).
        // Shadow refuses to start when mapSize > 4096 (TerrainCollision::kMaxDimension).
        mmo::world::CollisionMode collisionMode = mmo::world::CollisionMode::Off;
        // Placement rule + startup map validation (Server/World/SpawnPlacement.h). Off = legacy (no grid, nothing
        // moved, no validation). Warn (default) = place on standable cells, log violations. Strict = also refuse to
        // start on any violation. Map edge > 4096: no grid (logged, placement skipped) unless Strict (refused).
        enum class MapValidate : uint8_t { Off, Warn, Strict };
        MapValidate mapValidate = MapValidate::Warn;
        uint32_t mapId = 1;       // map content this process serves (D9: one MapService process = one map instance)
        std::string instanceId = "1"; // instance/channel of that map, unique per deployment
        bool spawnRandom = false; // load-test fixture: place players at random positions on the whole map  // square world edge in tiles; > LEGACY_TILE_DUMP_MAX tiles: no full tile dump
        uint64_t nodeId = 1;      // character lease owner node (--node-id, nonzero)
        uint64_t bootId = 0;      // --boot-id; 0 = random (standalone only). ONE boot for region + character leases
        // Registry client (RegistrationGate.h). null = standalone: enforcement OFF. Non-null: bootId != 0 required
        // (exit 2), Register before any authority (Refused -> exit 4, unreachable for registryWaitMs -> exit 5),
        // stores opened with requireRegistration ON, heartbeat worker; heartbeat loss -> fail-stop (exit 4).
        std::shared_ptr<mmo::core::IMapRegistrar> registrar;
        std::string advertiseIp;          // required with a registrar: explicit numeric IP (not 0.0.0.0 / :: / empty)
        uint32_t registryCapacity = 1000; // advertised player capacity
        uint32_t registryWaitMs = 30000;
        uint32_t registryHeartbeatMs = 3000;
        uint32_t registryHeartbeatFailMs = 9000;  // < Registry heartbeatFreshMs (10000): stop before routing drops us
        // Hot standby of the map's region (--standby; registered mode + --boot-id + --map-id, else exit 2): tail the
        // owner read-only, take over when its lease expires by the DB clock, catch up, restore, publish the ready
        // proof, and only then bind the player listener (RegionStandby.h). LeaseHeld at startup = keep tailing.
        bool standby = false;
        uint32_t standbyPollMs = 500;
        uint64_t fixtureMonsterRespawnMs = 0; // test fixture (--fixture-monster-respawn-ms): monster respawn delay; 0 = RESPAWN_TIME_MS
        uint32_t fixtureDropItem = 0; // test fixture (--fixture-drop-item): every kill drops exactly this item; 0 = normal drop policy
        // Map Gateway ingress (mTLS, registered mode only; main.cpp validates). Requires MMO_HAS_GATEWAY_INGRESS.
        bool gatewayIngress = false;
        std::string gatewayCa, gatewayCert, gatewayKey;
        std::vector<std::pair<uint64_t, uint64_t>> gatewayPeers;  // (node, boot)
        // Reliable Map social delivery (MapSocialCore.h). null (or socialWorld 0) = legacy chat only; legacy chat
        // keeps working either way. Game-thread API; GameServer calls Stop() at shutdown / fail-stop.
        std::shared_ptr<mmo::services::IMapSocialBridge> socialBridge;
        uint64_t socialWorld = 0;
        // Motion v1 WorldSnapshot interval in ticks (--motion-snapshot-interval 1..4). MotionReady.tickHz stays the
        // simulation rate; SelfAck stays per tick. See mmo::motion::IsSnapshotTick for the per-observer phase.
        uint32_t motionSnapshotInterval = 1;
        // Lag compensation (docs/design/lag-compensation.md r2). Off (default): LagCompManager is not constructed,
        // no probe is sent, C2S 59 is not dispatched, range checks untouched. Probe: RTT collection only. On: adds
        // RttProbeState::CompensationTiles to player->monster basic attack / skill range checks only. main.cpp:
        // --lag-comp off|probe|on. Wire opcodes are not in the release Protocol yet: the ping sink is a stub.
        RttProbe::LagCompMode lagCompMode = RttProbe::LagCompMode::Off;
        // net.dev_features_v1.enabled (main.cpp --net-dev-features-v1). false (default): framing, Hello and dispatch are
        // byte-identical to before (55/59 unknown opcodes, 1060 never sent). true: Hello additionally accepts EXACTLY
        // (protocol 1, build 3) = DevelopmentFeaturesV1, the transports admit C2S 55/5 B + 59/12 B, and the ordered
        // dispatcher routes 55 to the central FeatureCapsLatch and authorized 59 to LagCompOnPong. Build2 unchanged.
        bool netDevFeaturesV1 = false;
        // Dungeon V1 (lane dgs, main.cpp --dungeon-catalog FILE). Empty (default) or a catalog with "enabled 0": the
        // feature is OFF and nothing changes. A catalog that fails validation refuses startup (code 2). Even when
        // enabled, C2S 56/57/58 are admitted by no framer profile (DevelopmentFeaturesV1 = 55/59 only), so the wire
        // stays OFF; the server-side dispatch is reachable only through the test seam (DungeonProfileAllowsFrame).
        std::string dungeonCatalogPath;
        // DevelopmentDungeonV1 (lane dadmit, main.cpp --net-dev-dungeon-v1; Server/Net/DungeonDevProfile.h). false
        // (default): nothing changes. true: Hello additionally accepts EXACTLY (protocol 1, build 4), the transports
        // admit C2S 55/5 B + 56/24 B, 55 from such a session feeds the central caps latch and 56 reaches the dungeon
        // admission (still requires an enabled catalog + the caps55 DungeonV1 bit). 57/58/64 stay unadmitted.
        bool netDevDungeonV1 = false;
        // DevelopmentTownV1 (lane twire, main.cpp --net-dev-town-v1; Server/Net/TownDevProfile.h). false (default):
        // nothing changes. true: Hello accepts EXACTLY (protocol 1, build 5) and refuses every other tuple with
        // UpdateRequired (required build 5); the transports admit C2S 81/13, 82/21, 83/30, 84/35 B; requires
        // --npcs and --town-catalog (startup refused, code 2, otherwise).
        bool netDevTownV1 = false;
        // DevelopmentTownV2 (lane server6, main.cpp --net-dev-town-v2; Server/Net/TownAdvDevProfile.h). false (default):
        // nothing changes. true (requires netDevTownV1 + --companion-catalog): Hello ALSO accepts exactly (protocol 1,
        // build 6); such a session additionally sees the Goddess / PetShop (1111/1112) and may send C2S 85..88.
        bool netDevTownV2 = false;
        bool edinburghOutskirts = false; // exact build7, map3/600, beginnerfield; requires townV1
        std::string companionCatalogPath;  // --companion-catalog FILE (companion_catalog.txt format)
        std::string npcsPath;         // --npcs FILE: NpcRegistry table; a parse error refuses startup (code 2)
        std::string townCatalogPath;  // --town-catalog FILE: shop catalog (item_catalog_town.txt format)
        // Legacy C2S_Chat (channel Normal = say) delivery. Legacy (default): server-wide broadcast, as before.
        // Aoi: say goes to the sender + its AOI observers on this map only. Other channels keep the legacy path
        // (whisper/guild/world are the social lane). main.cpp: --chat-scope legacy|aoi.
        enum class ChatScope : uint8_t { Legacy, Aoi };
        ChatScope chatScope = ChatScope::Legacy;
        // GM chat commands (GmCommands.h, --gm-commands). OFF (default): every '/' chat message is answered
        // "Unknown command" to its sender only, nobody is a GM. Permission per account comes from gm_accounts.
        bool gmCommands = false;
        // Same-map parties (PartyCore.h, Party v1 wire 35..42 / 1041..1045): pending invite lifetime (clamped 1..600000).
        int64_t partyInviteTtlMs = 30000;
        // R-39 Phase 0 (user decision): disconnect, crash and normal logout keep party membership for this grace
        // (clamped 1..300000 ms, default 5 min); the leader stays leader while offline and hands off only at expiry.
        // A portal exit still leaves the party at once (fixed in P1).
        int64_t partyOfflineGraceMs = 300000;
        // Basic party loot windows of monster drops, measured from the drop's creation (the kill commit, DB clock):
        // before lootOwnerMs only the killer may pick up, then until lootPublicMs the killer or a member of the
        // killer's party AT KILL TIME, afterwards anyone. Enforced by the world store (CommitPickup), persisted as
        // absolute deadlines. USER DECISION (2026-12-24): the killer and its kill-time party share one exclusive
        // window of 30 s, then anyone -> lootOwnerMs = 0 (no killer-only phase), lootPublicMs = 30000.
        // A solo killer's eligible set is the killer alone. Refusal: S2C_Error 409 kNotYourLootMessage.
        // Clamped to 0 <= lootOwnerMs <= lootPublicMs <= mmo::store::kMaxLootWindowMs.
        int64_t lootOwnerMs = 0;
        int64_t lootPublicMs = 30000;
        // Party loot modes (PartyLootCore.h): seed of the Random mode (reproducible; tests inject their own).
        uint64_t partyLootSeed = 0x5EED5EEDull;
        // Party v3 loot-mode wire (C2S 43 / S2C 1047). OFF by default: Sequential/Random owners and the money split
        // are not yet applied in the database (it still credits the killer). Off: offering v3 gets the unsupported-version 400,
        // C2S 43 is ignored, no 1047 is sent. No CLI flag; only this option (or a test seam) turns it on.
        bool enablePartyLootV3 = false;
        // Party HP push decisions (PartyVitalsCore.h, S2C 1046 to Party v2 sessions): min/max push interval
        // and HP change threshold in permille of MaxHP (the core sanitizes: min >= 1, max >= min, permille 1..1000).
        int64_t partyVitalsMinMs = 250;
        int64_t partyVitalsMaxMs = 2000;
        uint32_t partyVitalsHpPermille = 10;
        // Map portals (PortalTable.h, TransferActor.h). portalTablePath non-empty: the table is loaded and validated
        // at startup (any error -> exit 2). Triggers only when portalsEnabled AND the session's ingress is
        // FrontendTlsAttested (nothing sets that today, so a portal never fires in production yet).
        bool portalsEnabled = false;
        std::string portalTablePath;
        // Player death/respawn (VitalsCore.h). autoRespawnMs 0 = off (players respawn with C2S_Respawn);
        // N = a dead player is respawned server-side after max(N, minDeadMs). minDeadMs gates C2S_Respawn too.
        uint64_t autoRespawnMs = 0;
        uint64_t minDeadMs = 3000;
        // Client release gate (Shared/ClientReleaseRules.h). Every connection must send exactly one C2S_ClientHello
        // as its first frame; Ok requires release == kReleaseProtocolVersion AND clientBuild == requiredClientBuild
        // (exact latest build, no minimum-build policy). 0 is an invalid configuration: Initialize fails (exit 2).
        // main.cpp: --required-client-build N.
        uint32_t requiredClientBuild = ClientReleaseRules::kClientBuildId;
        // Schema16 E1: experience profile of this server (default Legacy; main.cpp --exp-profile legacy|exp16).
        // Given to the world store (WorldStore::Open / PgWorldStore::Open validate it; a mismatch refuses startup
        // before any write). Exp16 starts only through the candidate gate (Exp16Runtime.h NetworkStartRefusal).
        mmo::store::ExperienceProfile expProfile = mmo::store::ExperienceProfile::Legacy;
        // Schema16 E3: exact db_instance_id of a schema-16 SQLite database (trusted config; Exp16 + SQLite only:
        // StoreOptions::dbInstanceId). Ignored by Legacy. Required by the Exp16 network gate. main.cpp --db-instance-id.
        std::string dbInstanceId;
        // Schema17 party award (lane D2; main.cpp --party-awards). OFF (default): every kill is the unchanged
        // single-killer CommitKill / CommitKill16 path. ON: requires the Exp16 profile and a SQLite database already
        // upgraded to schema 17 (opened through the explicit V17 path: StoreOptions::party17); anything else refuses
        // startup (exit 2 / store open refusal) before the listener. Each kill then freezes the killer's map-local
        // party roster (PartyAwardCollect.h) and commits every member's award in one CommitKillParty16 transaction.
        bool partyAwards = false;
        // Party reward feedback (C2S 52 / S2C 1054 / S2C 1055; main.cpp --party-reward-feedback). OFF (default): C2S 52 is
        // ignored, no 1054/1055 is ever sent. ON: a capability request answers S2C 1055 Ready (1,17) only when this
        // server runs --party-awards on its validated schema-17 store, else the explicit Unavailable (0,0). Ready
        // sessions then get one private 1054 hint per freshly Committed party award line (never on Replayed).
        bool partyRewardFeedback = false;
        // Guild invitation v1 invite-only policy (main.cpp --guild-invite-only; default OFF). OFF: C2S_GuildJoin is the
        // existing public join. ON: a non-GM C2S_GuildJoin must consume a matching live invite or is refused.
        bool guildInviteOnly = false;
        // Pre-Hello limits. helloDeadlineMs: a connection without a Hello by then gets S2C_Error 408 + drained close
        // (5000 = the frozen contract's default). Heartbeats before the Hello are not acknowledged but are counted in
        // the pre-Hello budget (preHelloMaxFrames / preHelloMaxBytes, header included); over budget: Error 429 + close.
        // helloCloseDrainMs bounds how long a refused connection waits for its queued reply before the hard close.
        uint32_t helloDeadlineMs = 5000;
        uint32_t preHelloMaxFrames = 4;
        uint32_t preHelloMaxBytes = 256;
        uint32_t helloCloseDrainMs = 2000;
#ifdef MMO_GAMESERVER_TEST_SEAM
        // Test seam only (no CLI flag, not compiled into production): capability requests are not pinned to the
        // release profile, so in-process suites can still exercise Party v1/v3 and other non-release versions.
        // The Hello gate itself stays on; loot v3 still needs enablePartyLootV3.
        bool allowUnpinnedCapsForTest = false;
        // Test seam only: fixed clock for the Hello gate (0 = mmo::platform::NowMs()).
        uint64_t testHelloNowMs = 0;
        // Test seam: called by the default OnTransferTicketReady (the secret must not be retained by the callee).
        std::function<void(uint32_t sessionId, const mmo::core::transfer::TransferHandoff&)> testOnTransferTicketReady;
        mmo::core::transfer::Timeouts testPortalTimeouts;
        uint64_t testTransferAdmissionMs = 0;  // 0 = kTransferAdmissionMs (target pre-world deadline)
        // Test seam only (gameserver_interleave_tests): wraps the opened game/world stores (fault injection).
        std::function<std::unique_ptr<mmo::persist::IGameStore>(std::unique_ptr<mmo::persist::IGameStore>)> testWrapGameStore;
        std::function<std::unique_ptr<mmo::store::IWorldStore>(std::unique_ptr<mmo::store::IWorldStore>)> testWrapWorldStore;
        uint32_t testRegionTtlMs = 0, testRegionRenewMs = 0, testRegionMarginMs = 0;  // 0 = production constants
#endif
    };

    bool Initialize(const Options& opt)
    {
        edinburghOutskirtsEnabled = false;
        mmo::world::g_edinburghOutskirtsEnabled = false;
        MonsterManager::edinburghBeginnerMode = false;
        if (opt.edinburghOutskirts && (!opt.netDevTownV1 ||
            !EdinburghOutskirtsLayout::IsExpanded(opt.mapId,opt.mapSize,opt.mapSize) ||
            opt.expProfile != mmo::store::ExperienceProfile::Legacy)) {
            printf("[OUTSKIRTS] requires townV1, map3, map-size600 and legacy EXP profile\n");
            startupFailureCode = 2; return false;
        }
        edinburghOutskirtsEnabled = opt.edinburghOutskirts;
        mmo::world::g_edinburghOutskirtsEnabled = edinburghOutskirtsEnabled;
        MonsterManager::edinburghBeginnerMode = edinburghOutskirtsEnabled;
        const uint16_t port = opt.port;
        dbPath = opt.dbPath;
        const uint32_t kdfIterations = opt.kdfIterations;
        verbose = opt.verbose;
        world::g_width = world::g_height = opt.mapSize;
        if (!InitCollisionShadow(opt)) return false;
        if (!InitPlacementGrid(opt)) { startupFailureCode = 2; return false; }
        spawnRandom = opt.spawnRandom;
        chatScope = opt.chatScope;
        pendingNormalChat.Clear();
        gmCommandsEnabled = opt.gmCommands;
        gmHiddenSessions.clear();
        gmRate.clear();
        gmAudit.clear();
        gmSpawned.clear();
        interest.SetVisibilityFilter([this](mmo::core::EntityKey observer, mmo::core::EntityKey subject) {
            return GmVisibleTo(mmo::core::IdOf(observer), subject);
        });
        interest.SetVisibilityFilterActive(false);
        lootPublicMs = (std::min)((std::max)(opt.lootPublicMs, (int64_t)0), mmo::store::kMaxLootWindowMs);
        lootOwnerMs = (std::min)((std::max)(opt.lootOwnerMs, (int64_t)0), lootPublicMs);
        // Keep the existing public pickup lifetime AFTER the bounded reservation window (default: 30s + 30s).
        groundItems.SetLifetime(uint64_t(lootPublicMs) + uint64_t(ITEM_DESPAWN_TIME_MS));
        {
            mmo::core::party::Config pc;
            pc.inviteTtlMs = opt.partyInviteTtlMs;
            pc.inviteTtlMs = partyInviteTtlMs = (std::min)((std::max)(opt.partyInviteTtlMs, (int64_t)1), (int64_t)PartyRules::MaxInviteTtlMs);
            parties = mmo::core::party::PartyCore(pc);
            partyOfflineGraceMs = (std::min)((std::max)(opt.partyOfflineGraceMs, (int64_t)1), (int64_t)300000);
            partyGraceUntil.clear();
            partyLeaseLostAt.clear();
            partyJoinSeq.clear();
            partyJoinCounter = 0;
            mmo::core::partyloot::Config lc;
            lc.ownerWindowMs = (uint64_t)lootOwnerMs;
            lc.publicAfterMs = (uint64_t)lootPublicMs;
            lc.seed = opt.partyLootSeed;
            partyLoot = mmo::core::partyloot::PartyLootCore(lc);
            partyLootV3Enabled = opt.enablePartyLootV3;
            mmo::core::partyvitals::Config vc;
            vc.minIntervalMs = opt.partyVitalsMinMs;
            vc.maxIntervalMs = opt.partyVitalsMaxMs;
            vc.hpDeltaPermille = opt.partyVitalsHpPermille;
            partyVitals = mmo::core::partyvitals::PartyVitalsCore(vc);
            partyVitalsReleased.clear();
            partyVitalsRecipients.clear();
            partyVitalsStats = PartyVitalsStats{};
        }
        motionSnapshotInterval = (std::min)((std::max)(opt.motionSnapshotInterval, 1u), mmo::motion::MaxSnapshotInterval);
        devProfile = opt.netDevFeaturesV1 ? DevelopmentFeatureProfile::Profile::DevelopmentFeaturesV1
                                          : DevelopmentFeatureProfile::Profile::Disabled;
        devStats = DevFeatureStats{};
        dungeonProfile = opt.netDevDungeonV1 ? DungeonDevProfile::Profile::DevelopmentDungeonV1
                                             : DungeonDevProfile::Profile::Disabled;
        townProfile = opt.netDevTownV1 ? TownDevProfile::Profile::DevelopmentTownV1 : TownDevProfile::Profile::Disabled;
        townAdvProfile = opt.netDevTownV2 ? TownAdvDevProfile::Profile::DevelopmentTownV2 : TownAdvDevProfile::Profile::Disabled;
        InitLagComp(opt.lagCompMode);  // after devProfile: the production 1060 sink is installed only under the profile
        SetSocialBridge(opt.socialBridge, opt.socialWorld);
        mapContext.mapId = opt.mapId;
        // lane terrain: authoritative terrain only for map 3 / 200x200 Edinburgh layout with the town profile ON.
        townTerrainGrid = mmo::world::BuildTownTerrainGrid(TownDevProfile::Enabled(townProfile), opt.mapId, opt.mapSize, opt.mapSize);
        if (townTerrainGrid) printf("[TERRAIN] town map %u: terrain authoritative for player movement (reject)\n", opt.mapId);
        mapContext.instanceId = opt.instanceId;
        printf("[MAP] map_id=%u instance_id=%s\n", mapContext.mapId, mapContext.instanceId.c_str());
        if (!LoadPortals(opt)) { startupFailureCode = 2; return false; }
        if (!InitDungeon(opt)) { startupFailureCode = 2; return false; }  // after LoadPortals: knownMaps include portal maps
        if (!InitTown(opt)) { startupFailureCode = 2; return false; }
        // The respawn anchor was resolved by InitPlacementGrid BEFORE the portal rects existed: re-validate it now.
        if (!RevalidateRespawnAfterPortals()) { startupFailureCode = 2; return false; }
        if (opt.requiredClientBuild == 0)
        {
            printf("[HELLO] invalid configuration: required client build must be nonzero\n");
            startupFailureCode = 2;
            return false;
        }
        requiredClientBuild = edinburghOutskirtsEnabled ? EdinburghOutskirtsProfile::kClientBuild : opt.requiredClientBuild;
        // Schema16 E1 (Codex 055): the Exp16 network server refuses BEFORE registration, any store open, the world
        // authority, the Hello gate or the listener: the wide Build2 wire (1050/1051/1052) is not implemented.
        if (const char* why = mmo::core::exp16::RequiredBuildRefusal(opt.expProfile, opt.requiredClientBuild))
        {
            printf("[EXP16] startup refused: %s\n", why);
            startupFailureCode = 2;
            return false;
        }
        // Schema16 E3 CANDIDATE network gate (Exp16Runtime.h; not release approval): Exp16 needs build 2, SQLite and a
        // valid db_instance_id here; the store open below then checks the exact id, the profile row and the v16 contract.
        const char* networkRefusal = mmo::core::exp16::NetworkStartRefusal(opt.expProfile, opt.requiredClientBuild,
            mmo::persist::ValidDbInstanceId(opt.dbInstanceId),
            mmo::store::ParseBackendUrl(dbPath).kind == mmo::store::BackendKind::Sqlite);
        if (const char* why = networkRefusal)
        {
            printf("[EXP16] startup refused: %s\n", why);
            startupFailureCode = 2;
            return false;
        }
        expProfile = opt.expProfile;
        // Schema17 party award (lane D2): an explicit gate. It requires the Exp16 profile (already through the
        // candidate gate above) and a SQLite or PostgreSQL --db; the store open below then requires a genuine
        // schema-17 database (StoreOptions::party17 -> SQLite OpenCappedAcquire(DbMode::V17) / PostgreSQL
        // OpenCappedPg(DbMode::V17) + party17 validation: a v16 database is refused, nothing written).
        partyAwards = false;
        partyAwardStats = PartyAwardStats{};
        if (opt.partyAwards)
        {
            const char* why = nullptr;
            if (opt.expProfile != mmo::store::ExperienceProfile::Exp16) why = "--party-awards requires --exp-profile exp16";
            else if (const auto kind = mmo::store::ParseBackendUrl(dbPath).kind;
                     kind != mmo::store::BackendKind::Sqlite && kind != mmo::store::BackendKind::Postgres)
                why = "--party-awards requires a SQLite or PostgreSQL schema-17 database";
            if (why)
            {
                printf("[PARTY17] startup refused: %s\n", why);
                startupFailureCode = 2;
                return false;
            }
            partyAwards = true;
            printf("[PARTY17] party awards ON (Mode A LocalRoster, schema 17)\n");
        }
        partyRewardFeedback = opt.partyRewardFeedback;
        guildInviteOnly = opt.guildInviteOnly;
        rewardFeedback.clear();
        rewardFeedbackStats = RewardFeedbackStats{};
        if (partyRewardFeedback)
            printf("[PARTY17] party reward feedback ON (C2S 52 / S2C 1054 / S2C 1055; Ready only with party awards: %s)\n",
                partyAwards ? "yes" : "no");
        helloDeadlineMs = (std::max)(opt.helloDeadlineMs, 1u);
        preHelloMaxFrames = opt.preHelloMaxFrames;
        preHelloMaxBytes = opt.preHelloMaxBytes;
        helloCloseDrainMs = opt.helloCloseDrainMs;
        helloStates.clear();
#ifdef MMO_GAMESERVER_TEST_SEAM
        capsPinned = !opt.allowUnpinnedCapsForTest;
        testHelloNowMs = opt.testHelloNowMs;
#else
        capsPinned = true;
#endif
        respawnCfg = mmo::core::vitals::RespawnConfig{};
        respawnCfg.autoRespawnMs = opt.autoRespawnMs;
        respawnCfg.minDeadMs = opt.minDeadMs;
        MonsterManager::GetInstance().respawnMs = opt.fixtureMonsterRespawnMs ? opt.fixtureMonsterRespawnMs : uint64_t(RESPAWN_TIME_MS);
        hpTracker = mmo::core::vitals::HpChangeTracker{};
        MonsterManager::GetInstance().onPlayerDamaged = [this](uint32_t id, PlayerEntity& p, int32_t damage, uint64_t now, uint32_t monsterId) {
            OnMonsterHitPlayer(id, p, damage, now, monsterId);
        };
        spawnRng.seed(opt.seed ? opt.seed : (uint32_t)time(nullptr));
        aoi = mmo::core::AoiGrid(world::W(), world::H(), AOI_CELL);
        monsterAoi = mmo::core::AoiGrid(world::W(), world::H(), AOI_CELL);  // same cells as `aoi` (Motion v1 only)
        itemAoi = mmo::core::AoiGrid(world::W(), world::H(), AOI_CELL);     // same cells as `aoi` (ground items)
        motionClock = mmo::motion::ServerClock(mmo::platform::NowMs());
        srand(opt.seed ? opt.seed : (unsigned int)time(nullptr));
        printf("[FIXTURE] monsters=%d seed=%u verbose=%d tick_hz=%d map=%dx%d aoi_cell=%.0f spawn_random=%d\n", opt.monsters, opt.seed, (int)opt.verbose, TICK_HZ, opt.mapSize, opt.mapSize, AOI_CELL, (int)opt.spawnRandom);

        // Registration BEFORE any authority (RegistrationGate.h): no store is opened, no lease taken until Ok.
        mmo::core::StartupParams rp;
        rp.node = opt.nodeId;
        rp.bootId = opt.bootId;
        rp.advertised = { opt.advertiseIp, opt.port };  // the player port this process binds below
        rp.capacity = opt.registryCapacity;
        rp.waitMs = opt.registryWaitMs;
        const mmo::core::StartupRegistration reg = mmo::core::RegisterAtStartup(opt.registrar.get(), rp, mmo::core::SteadyGateClock());
        if (reg.exitCode != 0)
        {
            printf("[REGISTRY] FAILED (exit %d) after %d attempt(s): %s\n", reg.exitCode, reg.attempts, reg.detail.c_str());
            startupFailureCode = reg.exitCode;
            return false;
        }
        bootId = reg.boot;
        registrationEpoch = reg.registrationEpoch;
        if (reg.registered)
            printf("[REGISTRY] registered (ready=false) node=%llu boot=%016llx advertise=%s:%u attempts=%d, enforcement ON\n",
                (unsigned long long)opt.nodeId, (unsigned long long)bootId, opt.advertiseIp.c_str(), (unsigned)opt.port, reg.attempts);
        else
            printf("[REGISTRY] standalone, enforcement OFF\n");
        // Heartbeat from now on (worker thread), so a slow startup cannot let the registration go stale.
        if (reg.registered)
        {
            mmo::core::RegistrationHeartbeat::Config hc;
            hc.registrar = opt.registrar;
            hc.initialReferenceMs = reg.freshnessReferenceMs;
            hc.intervalMs = opt.registryHeartbeatMs;
            hc.failAfterMs = opt.registryHeartbeatFailMs;
            registryHeartbeat = mmo::core::RegistrationHeartbeat::Start(hc);
            if (!registryHeartbeat)
            {
                printf("[REGISTRY] FAILED: invalid heartbeat configuration\n");
                startupFailureCode = 2;
                return false;
            }
        }

        if (opt.standby && (!reg.registered || !registryHeartbeat || opt.bootId == 0 || opt.mapId == 0))
        {
            printf("[STANDBY] --standby requires full registered mode, --boot-id and --map-id\n");
            startupFailureCode = 2;
            return false;
        }

        mmo::persist::PersistenceService::Config cfg;
        cfg.dbPath = dbPath;
        cfg.kdfIterations = kdfIterations;
        cfg.expProfile = expProfile;  // schema16 E3: the game store must report the same profile
        // --db accepts a file path, sqlite:<path> or postgres:<conninfo without password> (see StoreFactory.h).
        // Both stores come from the SAME url and the SAME StoreOptions (single call site): a mixed game/world
        // backend or enforcement setting is impossible.
        {
            mmo::store::StoreOptions storeOptions = reg.storeOptions;
            storeOptions.experienceProfile = expProfile;  // both stores are opened only through Open(profile)
            storeOptions.dbInstanceId = opt.dbInstanceId;  // schema16 E3: Exp16 SQLite capped V16 identity
            storeOptions.party17 = partyAwards;            // schema17 lane D2: explicit V17 open path (OFF: unchanged)
            dungeonStoreOptions = storeOptions;            // lane dwire: the counter connection uses the same capped rules
            const mmo::core::BackendOpeners openers = mmo::core::MakeBackendOpeners(dbPath, kdfIterations, storeOptions);
            cfg.opener = openers.game;
            worldOpener = openers.world;
            if (reg.registered) proofOpener = openers.proof;
#ifdef MMO_GAMESERVER_TEST_SEAM
            if (opt.testWrapGameStore)
            {
                auto inner = cfg.opener;
                auto wrap = opt.testWrapGameStore;
                cfg.opener = [inner, wrap](std::string& e) -> std::unique_ptr<mmo::persist::IGameStore> {
                    auto s = inner(e);
                    if (!s) return nullptr;
                    return wrap(std::move(s));
                };
            }
            if (opt.testWrapWorldStore)
            {
                auto inner = worldOpener;
                auto wrap = opt.testWrapWorldStore;
                worldOpener = [inner, wrap](std::string& e) -> std::unique_ptr<mmo::store::IWorldStore> {
                    auto s = inner(e);
                    if (!s) return nullptr;
                    return wrap(std::move(s));
                };
            }
#endif
        }
        // Character leases: one writer process (node, boot) per character, epoch-fenced in the DB.
        cfg.node.node = opt.nodeId;
        cfg.node.boot = bootId;
        cfg.characterLeaseTtlMs = mmo::core::kCharacterLeaseTtlMs;
        printf("[LEASE] node=%llu boot=%016llx character_lease_ttl_ms=%u\n", (unsigned long long)cfg.node.node,
            (unsigned long long)cfg.node.boot, cfg.characterLeaseTtlMs);
        auto svc = mmo::persist::PersistenceService::Start(cfg);
        if (!svc)
        {
            printf("[PERSIST] FAILED to open db=%s error=%s\n", DbForLog().c_str(), mmo::persist::ToString(svc.error()));
            if (svc.error() == mmo::persist::Error::SchemaUpgradeRequired)
            {
                // C3f (R-09): an older schema is never upgraded by a normal start. Nothing was written to the database.
                printf("[PERSIST] the database schema is older than this server's production schema %d; stop every server, "
                       "then run: MMOGameServer --upgrade-schema <db> --backup-dir <private dir>  (PostgreSQL: "
                       "MMOGameServer --upgrade-schema postgres:<conninfo> --confirm-pg-backup-taken)\n",
                    mmo::persist::kProductionSchemaVersion);
            }
            else if (svc.error() == mmo::persist::Error::SchemaTooNew)
            {
                printf("[PERSIST] the database schema is newer than this server build; use a newer server\n");
            }
            return false;
        }
        persistence = std::move(svc.value());
        saves = std::make_unique<mmo::core::SaveCoordinator>(*persistence);
        printf("[PERSIST] ready db=%s schema=%d\n", DbForLog().c_str(), persistence->SchemaVersion());
        AttachDungeonCounters();  // lane dwire: profile OFF -> returns at once (nothing opened, nothing touched)
        // lane twstore: town ON -> the town store MUST attach (refused startup, code 2, otherwise). OFF: nothing opened.
        if (!AttachTownStore()) { startupFailureCode = 2; return false; }
        listenPort = port;

        ItemDatabase::GetInstance().Initialize();
        fixtureDropItem = opt.fixtureDropItem;
        if (fixtureDropItem)
        {
            ItemData probe;
            if (!ItemDatabase::GetInstance().GetItemData(fixtureDropItem, probe))
            {
                printf("[FIXTURE] fixture_drop_item=%u is not a known item\n", fixtureDropItem);
                startupFailureCode = 2;
                return false;
            }
            printf("[FIXTURE] fixture_drop_item=%u (every kill drops this item through CommitKill)\n", fixtureDropItem);
        }
        MonsterManager::wholeMapSafe = mmo::world::town::IsSafeMap(opt.mapId) && !edinburghOutskirtsEnabled;  // lane p1town: safe town map
        if (MonsterManager::wholeMapSafe) printf("[TOWN] map %u is a safe map: no monsters, no PvP\n", opt.mapId);
        MonsterManager::GetInstance().Initialize(opt.monsters);
        if (!ValidateMapPlacement(opt)) { startupFailureCode = 2; return false; }
        // Shared-world authority BEFORE accepting players: region lease + restore/persist monsters and ground items.
        if (!StartWorldAuthority(opt)) return false;

        auto& network = NetworkManager::GetInstance();
        network.onConnect = std::bind(&GameServer::OnConnect, this, std::placeholders::_1);
        network.onReceive = std::bind(&GameServer::OnReceive, this, std::placeholders::_1, std::placeholders::_2, std::placeholders::_3, std::placeholders::_4);
        network.onDisconnect = std::bind(&GameServer::OnDisconnect, this, std::placeholders::_1);

        if (opt.gatewayIngress)
        {
#if defined(MMO_USE_ASIO) && defined(MMO_HAS_GATEWAY_INGRESS)
            mmo::net::GatewayIngressConfig gc;
            gc.localNode = opt.nodeId;
            gc.localBoot = bootId;
            gc.caFile = opt.gatewayCa;
            gc.certificateFile = opt.gatewayCert;
            gc.privateKeyFile = opt.gatewayKey;
            for (const auto& p : opt.gatewayPeers) gc.allowedGateways.push_back({ p.first, p.second });
            if (!opt.registrar || registrationEpoch == 0 || !network.ConfigureGatewayIngress(gc))
            {
                printf("[GATEWAY] FAILED to configure gateway ingress (registered mode, TLS files and peers required)\n");
                startupFailureCode = 2;
                return false;
            }
            gatewayIngress = true;
            printf("[GATEWAY] ingress configured: mTLS, %zu allowed gateway peer(s), no plaintext fallback\n", gc.allowedGateways.size());
#else
            printf("[GATEWAY] this build has no gateway ingress\n");
            startupFailureCode = 2;
            return false;
#endif
        }
        // Standby takeover: the ready proof must be Ok BEFORE the player listener exists (no player can reach a
        // node that has not proven its recovery). Refusal or no Ok -> exit 4.
        if (opt.standby && !PublishStandbyProof()) return false;
        if (!ConfigureDevProfile(network, devProfile, 0))
        {
            printf("[DEVFEAT] transport refused the development feature profile\n");
            startupFailureCode = 2;
            return false;
        }
        if (!ConfigureDungeonFraming(network, dungeonProfile, 0))
        {
            printf("[DUNGEON] transport refused the DevelopmentDungeonV1 profile\n");
            startupFailureCode = 2;
            return false;
        }
        if (!ConfigureTownFraming(network, townProfile, 0))
        {
            printf("[TOWN] transport refused the DevelopmentTownV1 profile\n");
            startupFailureCode = 2;
            return false;
        }
        if (!ConfigureTownAdvFraming(network, townAdvProfile, 0))
        {
            printf("[TOWN] transport refused the DevelopmentTownV2 profile\n");
            startupFailureCode = 2;
            return false;
        }
        if (TownAdvDevProfile::Enabled(townAdvProfile))
            printf("[TOWN] net.dev_town_v2.enabled=true: Hello also accepts protocol %u build %u (exact); C2S 85/21B "
                   "86/27B 87/25B 88/25B; Goddess + PetShop published to build 6 only; pets: points only\n",
                   TownAdvDevProfile::kReleaseProtocolVersion, TownAdvDevProfile::kClientBuild);
        if (TownDevProfile::Enabled(townProfile))
            printf("[TOWN] net.dev_town_v1.enabled=true: Hello accepts ONLY protocol %u build %u (others UpdateRequired); "
                   "C2S 81/13B 82/21B 83/30B 84/35B; npcs=%zu on map %u\n",
                   edinburghOutskirtsEnabled ? EdinburghOutskirtsProfile::kReleaseProtocolVersion : TownDevProfile::kReleaseProtocolVersion,
                   edinburghOutskirtsEnabled ? EdinburghOutskirtsProfile::kClientBuild : TownDevProfile::kClientBuild,
                   townNpcs.OnMap(mapContext.mapId).size(), mapContext.mapId);
        if (DungeonDevProfile::Enabled(dungeonProfile))
            printf("[DUNGEON] net.dev_dungeon_v1.enabled=true: Hello also accepts protocol %u build %u (exact); "
                   "C2S 55/5B, 56/24B; catalog enabled=%d\n", DungeonDevProfile::kReleaseProtocolVersion,
                   DungeonDevProfile::kClientBuild, dungeonEnabled ? 1 : 0);
        if (devProfile != DevelopmentFeatureProfile::Profile::Disabled)
            printf("[DEVFEAT] net.dev_features_v1.enabled=true: Hello also accepts protocol %u build %u (exact); "
                   "C2S 55/5B, 59/12B, S2C 1060/12B\n", DevelopmentFeatureProfile::kReleaseProtocolVersion,
                   DevelopmentFeatureProfile::kClientBuild);
        if (!InitializeListener(network, port, opt.bindAddress))
        {
            printf("[NET] FAILED to listen on %s:%u\n", opt.bindAddress.empty() ? "0.0.0.0" : opt.bindAddress.c_str(), (unsigned)port);
            return false;
        }
        if (opt.standby)
        {
            standbyTiming.listenMs = mmo::platform::NowMs();
            printf("[STANDBY] Serving: listener bound port=%u proof_ms=%llu\n", (unsigned)port,
                (unsigned long long)(standbyTiming.proofOkMs - standbyTiming.restoredMs));
            return true;
        }
        // Ready only after region recovery (StartWorldAuthority) AND the player listener is bound: publish the region
        // ready proof through the DAL (path A). Not routable until it succeeds; definitive refusal -> fail-stop.
        if (registrationEpoch != 0) PostReadyProof();
        return true;
    }

    // Returns the process exit code: 0 when everything is durable, 3 when snapshots had to be quarantined.
    int Run()
    {
        printf("MMO Game Server started on port %u\n", (unsigned)listenPort);
        printf("Press Ctrl+C to stop.\n");

        uint64_t lastHeartbeatCheck = 0;
        uint64_t lastAutosave = mmo::platform::NowMs();
        metrics.Reset(mmo::platform::NowMs());
        // The tick schedule runs on the microsecond steady clock (QueryPerformanceCounter on Windows), not on NowMs:
        // on Windows NowMs is GetTickCount64, which only advances every 15.6 ms. Game logic keeps receiving NowMs.
        mmo::core::HighResTickTimer tickTimer;  // scoped to the game loop: releases its timer / timer period on exit
        printf("[TICK] %d Hz, wait mode: %s\n", TICK_HZ, tickTimer.ModeName());
        uint64_t nextTickUs = mmo::platform::NowUs();

        while (!stopRequested.load())
        {
            // Sleep only until the next tick or until the network has something for us.
            uint64_t nowUs = mmo::platform::NowUs();
            if (nowUs < nextTickUs)
            {
                const uint64_t remainUs = nextTickUs - nowUs;
                const uint64_t marginUs = tickTimer.CoarseWaits() ? tickTimer.CoarseWaitUs() : 0;
                if (remainUs > marginUs + 1000)
                {
                    // Event-driven wait. Its timeout may overshoot by the wait granularity, so with coarse waits it
                    // stops a margin early; the rest is slept precisely below (in short slices between ingress passes).
                    // Rounded down (>= 1 ms here: a 0 ms timeout would return at once and spin); the sub-ms rest is
                    // slept precisely on a later pass.
                    NetworkManager::GetInstance().WaitForEvents((uint32_t)((remainUs - marginUs) / 1000));
                }
                else
                    tickTimer.SleepUs(std::min<uint64_t>(remainUs, PRECISE_SLICE_US));
            }
            const uint64_t ingressStart = mmo::platform::NowUs();
            PumpIngress();
            metrics.Ingress(mmo::platform::NowUs() - ingressStart);

            nowUs = mmo::platform::NowUs();
            if (nowUs < nextTickUs) continue;

            // Fixed-rate simulation tick. If we fell behind by more than a few ticks, drop the backlog instead of
            // running a burst (a burst would add latency for everyone).
            if (nowUs - nextTickUs > TICK_US * 4)
            {
                metrics.DroppedTime((nowUs - nextTickUs) / 1000);
                nextTickUs = nowUs;
            }
            const uint64_t tickStart = mmo::platform::NowUs();
            metrics.Late((nowUs - nextTickUs) / 1000);  // how late this tick started vs its schedule (ms)
            nextTickUs += TICK_US;
            tickIndex++;

            const uint64_t now = mmo::platform::NowMs();
            SimulationTick(now, lastAutosave, lastHeartbeatCheck);

            const uint64_t tickUs = mmo::platform::NowUs() - tickStart;
            metrics.Tick(tickUs, tickUs > TICK_US);
            if (now - metrics.WindowStartMs() >= METRICS_INTERVAL_MS) EmitMetrics(now);
        }

        const int code = ShutdownGracefully();
        if (registryHeartbeat) registryHeartbeat->Stop();  // after the final saves (no further heartbeats needed)
        return worldFailStop ? 4 : code;  // 4: world authority was lost (fail-stop); characters were saved first
    }

    // Exit code for a failed Initialize: 2 = bad configuration (e.g. registrar without --boot-id), 4 = the region lease
    // is held by another live process or the Registry refused this boot, 5 = Registry unreachable, else 1.
    int StartupFailureCode() const { return startupFailureCode; }

    // Safe to call from a console control handler thread.
    static void RequestStop() { stopRequested.store(true); }

    // Thread-safe authority probe for a Map social worker thread (call after a successful Initialize):
    // registration heartbeat healthy (not failed, now < deadline) && !worldFailStop && no stop requested.
    // Reads only atomics / RegistrationHeartbeat::GetHealth(). Valid until Run() returns: ShutdownGracefully's
    // StopSocial joins the worker before the heartbeat stops, and registryHeartbeat is never reset.
    std::function<bool()> SocialAuthorityProbe() const
    {
        const mmo::core::RegistrationHeartbeat* hb = registryHeartbeat.get();
        const std::atomic<bool>* failStop = &worldFailStop;
        return [hb, failStop] {
            if (stopRequested.load() || failStop->load()) return false;
            if (!hb) return true;  // standalone: no registration to lose
            const auto h = hb->GetHealth();
            return !h.failed && mmo::platform::NowMs() < h.deadlineMs;
        };
    }

    // ---- Party loot modes: server API; wire: C2S 43 / S2C 1047, Party v3 only ----
    // Leader-only change of the actor's party loot mode, enforced by PartyLootCore::SetMode: partyless actor or
    // ids <= 0 -> InvalidId; actor not the PartyCore leader -> NotLeader; state cap -> CapReached. Game thread only.
    mmo::core::partyloot::Result SetPartyLootMode(int64_t actor, mmo::core::partyloot::Mode mode)
    {
        const auto pid = actor > 0 ? parties.PartyOf(actor) : 0;
        return partyLoot.SetMode(pid, actor, pid ? parties.Leader(pid) : 0, mode);
    }
    // Full request seam (C2S 43 maps onto it via ApplyPartyLootMode): expectedPartyId 0 = any current party. rawMode is the wire byte.
    // Checks in order: NotInParty, StaleParty, InvalidMode, NotLeader (dead leaders may change it: no alive check),
    // Unchanged, then PartyLootCore::SetMode (CapReached). requestId dedupe belongs to the wire layer: a replay of
    // an applied request answers Unchanged here (idempotent), never a second emission.
    PartyLootModeChange ChangePartyLootMode(int64_t actor, uint32_t expectedPartyId, uint8_t rawMode)
    {
        const PartyLootModeChange r = ApplyPartyLootMode(actor, expectedPartyId, rawMode);
        if (r == PartyLootModeChange::Ok) EmitPartyLootModeChanged(parties.PartyOf(actor));
        return r;
    }
    // ChangePartyLootMode without the emission (the C2S 43 wire path emits after its PartyResult).
    PartyLootModeChange ApplyPartyLootMode(int64_t actor, uint32_t expectedPartyId, uint8_t rawMode)
    {
        namespace pl = mmo::core::partyloot;
        const auto pid = actor > 0 ? parties.PartyOf(actor) : 0;
        if (pid == 0) return PartyLootModeChange::NotInParty;
        if (expectedPartyId != 0 && expectedPartyId != pid) return PartyLootModeChange::StaleParty;
        if (rawMode > (uint8_t)pl::Mode::Random) return PartyLootModeChange::InvalidMode;
        if (parties.Leader(pid) != actor) return PartyLootModeChange::NotLeader;
        const pl::Mode mode = (pl::Mode)rawMode;
        if (partyLoot.ModeOf(pid) == mode) return PartyLootModeChange::Unchanged;
        switch (partyLoot.SetMode(pid, actor, actor, mode))
        {
        case pl::Result::Ok: break;
        case pl::Result::CapReached: return PartyLootModeChange::CapReached;
        case pl::Result::NotLeader: return PartyLootModeChange::NotLeader;
        case pl::Result::InvalidId: return PartyLootModeChange::NotInParty;
        }
        return PartyLootModeChange::Ok;
    }
    // State emission (reason ModeChanged) to every online member of `pid`, in PartyCore Members() order.
    void EmitPartyLootModeChanged(uint32_t pid)
    {
        if (pid == 0) return;
        for (const int64_t c : parties.Members(pid))
        {
            uint32_t sid = 0;
            if (FindOnlineCharacter(c, sid)) EmitPartyLootState(c, pid, PartyLootEmitReason::ModeChanged);
        }
    }
    // S2C 1047 {partyId, mode} to `c` only if its live session negotiated Party v3 (SupportsLoot); v1/v2 sessions
    // get nothing. Called after every PartySnapshot sent to `c` (party 0 = empty snapshot -> cleared state, Basic)
    // and to each online member after an Ok change. The body must pass PartyRules::Valid(state, version).
    void EmitPartyLootState(int64_t c, uint32_t party, PartyLootEmitReason why)
    {
        if (c <= 0) return;
        const mmo::core::partyloot::Mode mode = party ? partyLoot.ModeOf(party) : mmo::core::partyloot::Mode::Basic;
#ifdef MMO_GAMESERVER_TEST_SEAM
        if (testOnPartyLootState) testOnPartyLootState(c, party, mode, why);
#else
        (void)why;
#endif
        if (!partyLootV3Enabled) return;
        uint16_t version = 0;
        auto s = PartyLootV3(c, version);
        if (!s) return;
        const S2C_PartyLootMode pkt{ party, (uint8_t)mode };
        if (!PartyRules::Valid(pkt, version)) return;
        SendPacket(s, PacketType::S2C_PartyLootMode, &pkt, sizeof(pkt));
    }
    // The loot mode of `member`'s party (Basic when partyless or never changed).
    mmo::core::partyloot::Mode PartyLootModeOf(int64_t member) const
    {
        const auto pid = member > 0 ? parties.PartyOf(member) : 0;
        return pid ? partyLoot.ModeOf(pid) : mmo::core::partyloot::Mode::Basic;
    }
    // The loot decision of a kill by `killer` now (see PartyLootPlan). Advances the Sequential cursor: call once
    // per drop (dropId 0 = no item: no assignment, cursor unchanged). Basic / solo: owner = killer, money = {killer: gold}.
    PartyLootPlan PlanPartyLoot(int64_t killer, uint64_t dropId, uint64_t gold, uint64_t nowMs)
    {
        PartyLootPlan plan;
        plan.dropId = dropId;
        plan.party = killer > 0 ? parties.PartyOf(killer) : 0;
        plan.mode = plan.party ? partyLoot.ModeOf(plan.party) : mmo::core::partyloot::Mode::Basic;
        std::vector<int64_t> candidates;
        if (plan.party)
        {
            for (const int64_t c : parties.Members(plan.party))
            {
                uint32_t sid = 0;
                if (!partyGraceUntil.count(c) && FindOnlineCharacter(c, sid)) candidates.push_back(c);  // same map server, alive or not
            }
        }
        plan.eligible = mmo::core::partyloot::PartyLootCore::Sanitize(candidates, killer);
        if (dropId != 0) plan.item = partyLoot.AssignDrop(plan.party, dropId, killer, plan.eligible, nowMs);
        else { plan.item.party = plan.party; plan.item.owner = killer; }  // no item: the cursor does not move
        plan.money = mmo::core::partyloot::PartyLootCore::SplitMoney(gold, killer, plan.eligible);
        return plan;
    }

#ifdef MMO_GAMESERVER_TEST_SEAM
    // Test seam: tests may form parties with PartyCore Invite/Accept directly (bypassing the Party v1 wire).
    mmo::core::party::PartyCore& PartiesForTest() { return parties; }
    // Test seam: party loot modes / plans (see SetPartyLootMode).
    mmo::core::partyloot::Result SetPartyLootModeForTest(int64_t actor, mmo::core::partyloot::Mode mode)
    {
        return SetPartyLootMode(actor, mode);
    }
    mmo::core::partyloot::Mode PartyLootModeForTest(int64_t member) const { return PartyLootModeOf(member); }
    PartyLootPlan PlanPartyLootForTest(int64_t killer, uint64_t dropId, uint64_t gold, uint64_t nowMs)
    {
        return PlanPartyLoot(killer, dropId, gold, nowMs);
    }
    const std::vector<PartyLootPlan>& PartyLootPlansForTest() const { return partyLootPlans; }
    std::function<void(int64_t, uint32_t, mmo::core::partyloot::Mode, PartyLootEmitReason)> testOnPartyLootState;
    // Test seam: Party vitals tracking (partyVitalsReleased holds this tick's sent 1046 bodies).
    const mmo::core::partyvitals::PartyVitalsCore& PartyVitalsForTest() const { return partyVitals; }
    // Test seam (R-39 Phase 0): offline-in-grace members and the grace sweep with an injected clock.
    bool PartyMemberOfflineForTest(int64_t c) const { return partyGraceUntil.count(c) != 0; }
    void PartyGraceTickForTest(int64_t nowMs) { PartyGraceTick(nowMs); }
    // Must-fail mutant: the pre-Phase-0 immediate leave on disconnect/logout (tests require it to be caught).
    bool partyImmediateLeaveMutantForTest = false;
    // rc5blockers: injected party clock (0 = real NowMs) for the reconnect deadline boundary and the lease-loss origin.
    int64_t partyNowOverrideForTest = 0;
    int64_t PartyGraceDeadlineForTest(int64_t c) const { auto it = partyGraceUntil.find(c); return it == partyGraceUntil.end() ? 0 : it->second; }
    // Must-fail mutants: 9b54bce reconnect (keeps an expired grace when entering before the sweep); grace of a
    // lease-lost character from the disconnect instead of the lease loss.
    bool partyEnterIgnoresDeadlineMutantForTest = false;
    bool partyLeaseOriginMutantForTest = false;
#endif

private:
#ifdef MMO_GAMESERVER_TEST_SEAM
    friend struct GameServerTestPeer;  // gameserver_interleave_tests drives PumpIngress/SimulationTick directly
#endif

    // One ingress pass of the game loop: lease deadlines, network input, persistence/world replies, deferred kills,
    // authority checks, stale reconciliation and save retries (in this order).
    void PumpIngress()
    {
        CheckCharacterLeaseDeadlines();  // freeze before any input of this loop is applied
        DisconnectLostLeases();
        NetworkManager::GetInstance().Update();  // inputs are applied on arrival; their broadcast waits for the tick
        PumpHelloGate(HelloNow());  // pre-Hello deadlines and drained closes of refused connections
        ProcessPersistenceReplies();
        PumpPortals(mmo::platform::NowMs());
        PumpTransferAdmissions(mmo::platform::NowMs());
        PumpPortalClosing(mmo::platform::NowMs());
        ProcessWorldReplies();
        RefreshSocialTargets();  // lease renewals extend usableUntilMs; before any delivery of this pass
        PumpSocial();
        PumpDeferredKills(mmo::platform::NowMs());
        CheckWorldLease();
        CheckRegistration();
        CheckReadyProof();
        PublishGatewayAuthority();
        CheckCharacterLeaseDeadlines();
        DisconnectLostLeases();
        ReconcileStale(mmo::platform::NowMs(), false);
        saves->Retry(mmo::platform::NowMs(), false);
        PumpPendingRespawns(mmo::platform::NowMs());  // after the replies / reloads of this pass
    }

    // One fixed-rate simulation tick (monsters, ground item expiry, world sync, autosave, heartbeat timeouts).
    void SimulationTick(uint64_t now, uint64_t& lastAutosave, uint64_t& lastHeartbeatCheck)
    {
        { MMO_BENCH_SCOPE(Monsters); MonsterManager::GetInstance().Update(); }
        if (collisionMode != mmo::world::CollisionMode::Off) CollisionShadowMonsters();  // diagnostic only, reads monsters
        if (dungeonEnabled) DungeonTick();  // dungeon V1: model Tick + Failed transitions + observer expiry
        if (lagComp) LagCompTick();  // --lag-comp probe|on only: monster speed rings + probe pings (stub sink)
        DrainHpNotifications();  // monster hits of this tick: self (and observers for public fields), hp == 0 = death
        PumpPendingRespawns(now);
        AutoRespawnDue(now);
        PartyExpireTick((int64_t)now);  // Party v1: expired invites -> InviteClosed Expired
        PartyGraceTick((int64_t)now);   // R-39 Phase 0: offline members past their grace leave (leader handoff)
        GuildInviteExpireTick(GuildInviteNow());  // Guild invite v1: expired invites -> 1058 Closed reason 2
        { MMO_BENCH_SCOPE(MarkMoved); MarkMovedMonsters(); }
        { MMO_BENCH_SCOPE(GroundItems); ExpireGroundItems(now); }
        motionTick.Advance();
        { MMO_BENCH_SCOPE(ApplyMotion); ApplyMotionInputs(now); }  // Motion v1: one queued MoveInput per session (up to 3 to drain a backlog)
        CheckPortalTriggers(now);  // committed positions of this tick (legacy moves + Motion v1 inputs)
        DrainHpNotifications();  // any other hp/mp change of this tick (handlers already sent theirs: deduped)
        PartyVitalsTick((int64_t)now);  // after every hp change of this tick: Party v2 vitals (1046)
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
    }

    static constexpr uint64_t AUTOSAVE_INTERVAL_MS = 60000;
    static constexpr int TICK_HZ = 30;
    // 33 ms (the former TICK_MS = 1000 / TICK_HZ), deliberately not 33333 us: Motion v1 applies at most one queued
    // MoveInput per tick, so the tick must run slightly faster than clients send (30 Hz) for an input backlog
    // created by network jitter to drain. Measured: 33333 us left standing one-tick queues (input->ack p95 +15 ms).
    static constexpr uint64_t TICK_US = (1000 / TICK_HZ) * 1000;
    static constexpr uint64_t PRECISE_SLICE_US = 2000;  // precise final wait: ingress is pumped at least every 2 ms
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
    // ---- Motion v1 (opt-in per session, C2S_MotionCapabilities after entering the world) ----
    // Non-opted-in sessions keep the exact legacy protocol; every Motion v1 path is skipped while `motion` is empty.
    struct MotionPeer
    {
        mmo::motion::MotionSession input;     // bounded queue (MaxQueuedInputs), monotonic seq
        std::unordered_set<uint32_t> seenMonsters;  // monster ids announced (MonsterSpawn) and inside the AOI
        bool pendingAck = false;              // an input was applied this tick: SelfAck at the flush
        uint32_t ackSeq = 0;
        uint8_t ackFlags = 0;
        // Snapshot interval > 1: players that left this observer's view since its last snapshot. If one is back in
        // view at the next send tick (leave + PlayerEnter in between), that snapshot is a keyframe: the builder's
        // last-sent state for it predates the PlayerEnter and a delta could omit it.
        std::vector<uint32_t> leftSinceSnapshot;
    };
    uint32_t motionSnapshotInterval = 1;  // Options::motionSnapshotInterval
    Options::ChatScope chatScope = Options::ChatScope::Legacy;  // Options::chatScope
    // Same-map parties keyed by characterDbId. A character leaves its party when its session leaves the game
    // (HandleLogout / lease-lost drop) or when it leaves this map by portal (OnCharacterOffline is idempotent).
    mmo::core::party::PartyCore parties;
    // R-39 Phase 0 offline grace: character -> deadline (ms). A member here is still in `parties` (same roster,
    // same leader) but has no alias: snapshots, vitals, chat, loot plans and awards treat it as offline.
    int64_t partyOfflineGraceMs = 300000;
    std::map<int64_t, int64_t> partyGraceUntil;
    // Lease loss time of a character (crash / expired / taken over): its grace runs from there, not from the later
    // disconnect (user rule: a crash gets the 5 min grace from the lease loss; model/DAL s9.3 derived origin).
    std::map<int64_t, int64_t> partyLeaseLostAt;
    std::map<int64_t, uint64_t> partyJoinSeq;  // join order (earliest-joined heir when nobody is online)
    uint64_t partyJoinCounter = 0;
    mmo::core::partyloot::PartyLootCore partyLoot;  // per-party loot mode + Sequential cursor (Basic if untouched)
    std::vector<PartyLootPlan> partyLootPlans;      // last kGameServerMaxLootPlans non-Basic plans (diagnostics)
    int64_t lootOwnerMs = 0, lootPublicMs = 30000;  // Options::lootOwnerMs / lootPublicMs (clamped)
    bool partyLootV3Enabled = false;   // Options::enablePartyLootV3 (off: v3 never negotiated)

    // ---- Client release gate (C2S 44 / S2C 1048, Shared/ClientReleaseRules.h) ----
    // One entry per live connection instance: created AwaitHello at OnConnect (or, fail-closed, at the first frame
    // of an unknown session), erased at OnDisconnect, so a reused session id never inherits acceptance.
    enum class HelloPhase : uint8_t { AwaitHello, Accepted, Closing };
    struct HelloState
    {
        HelloPhase phase = HelloPhase::AwaitHello;
        uint64_t deadlineMs = 0;   // AwaitHello: Hello deadline; Closing: hard-close deadline
        uint32_t frames = 0, bytes = 0;  // pre-Hello budget use
        std::weak_ptr<NetworkSession> session;
        uint32_t acceptedClientBuild = 0;  // the Hello build that was accepted (valid only when phase == Accepted)
        uint32_t acceptedProtocol = 0;     // the Hello release protocol that was accepted (same validity)
    };
    // Local paired-feature profile (Options::netDevFeaturesV1). Disabled = nothing below is reachable.
    DevelopmentFeatureProfile::Profile devProfile = DevelopmentFeatureProfile::Profile::Disabled;
    // DevelopmentDungeonV1 (Options::netDevDungeonV1). Disabled = no dungeon frame is ever admitted outside tests.
    DungeonDevProfile::Profile dungeonProfile = DungeonDevProfile::Profile::Disabled;
    // DevelopmentTownV1 (Options::netDevTownV1). Disabled = no town frame is admitted and nothing below runs.
    TownDevProfile::Profile townProfile = TownDevProfile::Profile::Disabled;
    // lane server6: DevelopmentTownV2 (Options::netDevTownV2). Disabled = nothing of lane server6 runs.
    TownAdvDevProfile::Profile townAdvProfile = TownAdvDevProfile::Profile::Disabled;
    bool edinburghOutskirtsEnabled = false;
    mmo::items::companions::CompanionCatalog townCompanions;  // --companion-catalog (V2 only)
    mmo::town::TownAdvancedService townAdv;
    mmo::world::NpcRegistry townNpcs;          // --npcs (loaded whenever given; published only under the profile)
    mmo::town::SessionWalletStore townWalletStore;  // non-receipt store: only used when no DB store is configured
    // lane twstore: town ON + SQLite -> points + Buy/Sell receipts in TownItemStore on an own capped connection.
    std::unique_ptr<mmo::store::CappedSqliteHandle> townDbConn;
    mmo::persistence::town::TownItemStore townItems;   // borrows townDbConn->Handle()
    mmo::town::DbWalletStore townDbWallet{ nullptr };  // set to &townItems only while attached
    // Lane outbox (R-64): characterDbId -> town op ids whose delivery the in-memory gold + inventory contain but no
    // ACKed snapshot has marked yet. Every snapshot (ToRecord) carries the list; CharacterRepo::Save flips the flags in
    // the snapshot transaction; an Ok save reply removes exactly the ids it carried. Reset from the DB at world entry
    // and after a stale reload (TownOutboxReplay). Bounded: Buy / Sell refused at kTownOutboxMarkCap.
    std::unordered_map<int64_t, std::vector<std::string>> townOutboxMarks;
    static constexpr size_t kTownOutboxMarkCap = 128;  // < persistence::town::kMaxOutboxMarksPerSave (256)
    struct TownOutboxStats { uint64_t applied = 0, voided = 0, blocked = 0, invalid = 0, listErrors = 0,
                             goldShortfall = 0, goldOverflow = 0, acked = 0; } townOutboxStats;
    mmo::town::TownWireService townSvc;
    // Lane catinfo: clears the process-wide catalog stat hook (GameData.h) if this server set it; declared after
    // townSvc so it runs before the owned catalog is destroyed.
    struct TownCatalogHookGuard {
        const mmo::items::Catalog* mine = nullptr;
        ~TownCatalogHookGuard() { if (mine && TownCatalogStatHook() == mine) TownCatalogStatHook() = nullptr; }
    } townCatalogHookGuard;
    struct DevFeatureStats {
        uint64_t helloAccepted = 0;     // Hello accepted through the exact DevelopmentFeaturesV1 tuple
        uint64_t caps55Routed = 0;      // C2S 55 handed to the central latch (accepted paired session)
        uint64_t caps55Refused = 0;     // C2S 55 on a session whose Hello is not the paired profile
        uint64_t pongsDispatched = 0;   // C2S 59 handed to LagCompOnPong
        uint64_t pongsRefused = 0;      // C2S 59 failing any authorization condition
        uint64_t episodeResets = 0;     // RTT state forgotten at a world-episode boundary
    } devStats;
    std::unordered_map<uint32_t, HelloState> helloStates;
    uint32_t requiredClientBuild = ClientReleaseRules::kClientBuildId;
    uint32_t helloDeadlineMs = 5000, preHelloMaxFrames = 4, preHelloMaxBytes = 256, helloCloseDrainMs = 2000;
    // Schema16 E1: set once by Initialize, never per request.
    mmo::store::ExperienceProfile expProfile = mmo::store::ExperienceProfile::Legacy;
    struct Exp16Stats {
        uint64_t applied = 0, reloaded = 0, nothing = 0;
        uint64_t byWhy[32] = {};
        void Count(const mmo::core::exp16::KillApplyDecision& d)
        {
            if (d.action == mmo::core::exp16::KillApply::Apply) ++applied;
            else if (d.action == mmo::core::exp16::KillApply::Reload) ++reloaded;
            else ++nothing;
            const size_t i = (size_t)d.why;
            if (i < 32) ++byWhy[i];
        }
    } exp16Stats;
    // Schema17 party award (lane D2): set once by Initialize (Options::partyAwards), never per request.
    bool partyAwards = false;
    struct PartyAwardStats {
        uint64_t kills = 0;            // kills posted through CommitKillParty16
        uint64_t refusedPlans = 0;     // Collect refused (invalid roster / EXP domain): fail closed, monster alive
        uint64_t committed = 0, historical = 0;  // committed replies: fresh lines / Replayed or mustReload
        uint64_t applied = 0, reloaded = 0, nothing = 0;  // per participant decisions (DecideKillApply)
        uint64_t deathBroadcasts = 0;  // 1051 MonsterDie broadcasts issued by the party path (exactly one per kill)
    } partyAwardStats;
    // Party reward feedback (S2C 1054/1055): set once by Initialize (Options::partyRewardFeedback). Game thread only.
    bool partyRewardFeedback = false;
    // One entry per connection instance that received Ready in its current entered generation. The per-session hint
    // sequence is strictly increasing from 1 and never reused; a request already hinted on this session keeps its
    // exact sequence (bounded memory of the last kRewardFeedbackRemember RequestIds).
    struct RewardFeedbackState {
        std::weak_ptr<NetworkSession> session;
        int64_t characterId = 0;
        uint64_t nextSeq = 1;
        struct CachedHint { mmo::store::RequestId request; PartyRewardFeedbackWire::Bytes bytes; };
        bool sequenceExhausted = false;
        // At most one allocation of UINT64_MAX. Never increment it or reset on Ready.
        bool AllocateSequence(uint64_t& sequence)
        {
            if (sequenceExhausted || nextSeq == 0) return false;
            sequence = nextSeq;
            if (nextSeq == UINT64_MAX) sequenceExhausted = true;
            else ++nextSeq;
            return true;
        }
        std::deque<CachedHint> sent;
    };
    static constexpr size_t kRewardFeedbackRemember = 256;
    std::unordered_map<uint32_t, RewardFeedbackState> rewardFeedback;  // sessionId -> Ready state
    struct RewardFeedbackStats {
        uint64_t requests = 0, ready = 0, unavailable = 0, ignored = 0;
        uint64_t hints = 0, resent = 0, skipped = 0;
    } rewardFeedbackStats;
    bool capsPinned = true;  // production: capability versions pinned to the release profile
    uint64_t testHelloNowMs = 0;  // test seam (Options::testHelloNowMs); always 0 in production
    // The single monotonic clock of the Hello gate (deadline set, receipt check and pump check).
    uint64_t HelloNow() const { return testHelloNowMs ? testHelloNowMs : mmo::platform::NowMs(); }
    int64_t partyInviteTtlMs = 30000;  // Options::partyInviteTtlMs clamped to 1..PartyRules::MaxInviteTtlMs

    // ---- Party v1 wire (docs/design/party-protocol.md) ----
    // Per-connection state, keyed by session id; created by a v1 handshake, erased at logout / session drop.
    // A session without an entry (or capable == false) is never a target and never receives 1041..1045.
    static constexpr size_t kPartyCache = 64;
    static constexpr uint32_t kPartyRate = 5, kPartyBurst = 10;
    struct PartyPeer
    {
        bool capable = false;
        uint16_t version = 0;    // negotiated Party version (1, 2 or 3); never downgraded
        uint32_t highWater = 0;  // strictly increasing requestId high-water mark
        struct Cached { PacketType type; uint8_t size; std::array<char, 12> body; S2C_PartyResult result; };
        std::unordered_map<uint32_t, Cached> cache;  // last kPartyCache completed requests (full body + Result)
        std::deque<uint32_t> order;                  // cache eviction order (oldest first)
        uint32_t milliTokens = kPartyBurst * 1000;   // token bucket: kPartyRate/s, burst kPartyBurst
        uint64_t refillMs = 0;
    };
    std::unordered_map<uint32_t, PartyPeer> partyPeers;

    // The effects of one PartyCore call, fanned out after the requester's PartyResult.
    struct PartyEffects
    {
        mmo::core::party::Outcome out;
        PartySnapshotReason reason = PartySnapshotReason::MembershipChanged;
        uint32_t subjectAlias = 0;
        int64_t exclude = 0;          // character that gets nothing (offline / leaving the map)
        bool offline = false;
        std::map<mmo::core::party::PartyId, std::vector<int64_t>> pre;   // parties' members before the op
        std::map<uint32_t, mmo::core::party::PendingInvite> preInvites;  // all invites before the op, by id
        uint32_t actedInvite = 0;     // Respond: the invite acted on
        PartyInviteCloseReason actedReason = PartyInviteCloseReason::Invalidated;
        uint32_t syncTo = 0;          // Sync: session that gets a Sync snapshot
        uint32_t lootChanged = 0;     // LootMode Ok: party whose online members get S2C 1047 (ModeChanged)
    };

    static uint8_t PartyWireResult(mmo::core::party::Result r)
    {
        using R = mmo::core::party::Result;
        switch (r)
        {
        case R::Ok: return (uint8_t)PartyResultCode::Ok;
        case R::InvalidId: return (uint8_t)PartyResultCode::InvalidTarget;
        case R::SelfTarget: return (uint8_t)PartyResultCode::SelfTarget;
        case R::NotLeader: return (uint8_t)PartyResultCode::NotLeader;
        case R::NotMember: return (uint8_t)PartyResultCode::NotMember;
        case R::TargetInParty: return (uint8_t)PartyResultCode::TargetInParty;
        case R::PartyFull: return (uint8_t)PartyResultCode::PartyFull;
        case R::InvitePending: return (uint8_t)PartyResultCode::InvitePending;
        case R::NoInvite: return (uint8_t)PartyResultCode::NoInvite;
        case R::Expired: return (uint8_t)PartyResultCode::Expired;
        case R::InviteStale: return (uint8_t)PartyResultCode::InviteStale;
        case R::CapReached: return (uint8_t)PartyResultCode::CapReached;
        case R::IdsExhausted: return (uint8_t)PartyResultCode::IdsExhausted;
        case R::InviteMismatch: return (uint8_t)PartyResultCode::InviteMismatch;
        case R::AlreadyInParty: return (uint8_t)PartyResultCode::AlreadyInParty;
        }
        return (uint8_t)PartyResultCode::Unavailable;
    }

    // Session of an online character on this map (any capability), 0 if none. Portal-committed sessions left the map.
    uint32_t PartyAliasOf(int64_t characterDbId)
    {
        uint32_t sid = 0;
        if (characterDbId <= 0 || partyGraceUntil.count(characterDbId) || !FindOnlineCharacter(characterDbId, sid)) return 0;
        return portalCommitted.count(sid) ? 0 : sid;
    }
    // Live, created, Party-v1-capable session still bound to `characterDbId` (re-checked before every send).
    std::shared_ptr<NetworkSession> PartyRecipient(uint32_t sid, int64_t characterDbId)
    {
        if (sid == 0 || characterDbId <= 0 || portalCommitted.count(sid)) return nullptr;
        auto peer = partyPeers.find(sid);
        if (peer == partyPeers.end() || !peer->second.capable) return nullptr;
        const PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(sid);
        if (!p || !p->characterCreated || p->characterDbId != characterDbId) return nullptr;
        auto s = NetworkManager::GetInstance().GetSession(sid);
        return (s && s->IsLive()) ? s : nullptr;
    }
    void SendPartyTo(int64_t characterDbId, PacketType type, const void* body, size_t size)
    {
        if (auto s = PartyRecipient(PartyAliasOf(characterDbId), characterDbId)) SendPacket(s, type, body, size);
    }
    // alias -> characterDbId of a live, created, capable session on this map; 0 = InvalidTarget.
    int64_t ResolvePartyAlias(uint32_t alias)
    {
        const PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(alias);
        if (!p || !p->characterCreated || p->characterDbId <= 0) return 0;
        return PartyRecipient(alias, p->characterDbId) ? p->characterDbId : 0;
    }

    S2C_PartySnapshot BuildPartySnapshot(mmo::core::party::PartyId pid, PartySnapshotReason reason, uint32_t subject)
    {
        S2C_PartySnapshot s{};
        s.reason = (uint8_t)reason;
        s.subjectAlias = reason == PartySnapshotReason::Sync ? 0 : subject;
        if (pid == 0) return s;
        uint8_t n = 0;
        for (const int64_t c : parties.Members(pid))  // [0] = leader, then join order
        {
            const uint32_t sid = PartyAliasOf(c);
            const PlayerEntity* p = sid ? PlayerManager::GetInstance().GetPlayer(sid) : nullptr;
            if (!p || n >= PartyRules::MaxMembers) continue;
            s.members[n].alias = sid;
            mmo::platform::CopyStr(s.members[n].name, p->name);
            n++;
        }
        if (n == 0) return S2C_PartySnapshot{ 0, 0, 0, (uint8_t)reason, s.subjectAlias, {} };
        s.partyId = pid;
        s.leaderAlias = s.members[0].alias;
        s.memberCount = n;
        return s;
    }

    void SendPartyInviteTo(const mmo::core::party::PendingInvite& v, int64_t nowMs)
    {
        if (nowMs >= v.expiresAtMs) return;
        const uint32_t inviterSid = PartyAliasOf(v.inviter);
        const PlayerEntity* inviter = inviterSid ? PlayerManager::GetInstance().GetPlayer(inviterSid) : nullptr;
        if (!inviter) return;
        S2C_PartyInvite pkt{};
        pkt.inviteId = v.inviteId;
        pkt.inviterAlias = inviterSid;
        mmo::platform::CopyStr(pkt.inviterName, inviter->name);
        pkt.partyId = v.party;
        pkt.expiresInMs = (uint32_t)(std::min)(v.expiresAtMs - nowMs, partyInviteTtlMs);
        if (PartyRules::Valid(pkt, (uint32_t)partyInviteTtlMs)) SendPartyTo(v.target, PacketType::S2C_PartyInvite, &pkt, sizeof(pkt));
    }

    void SendPartyInviteClosed(const mmo::core::party::PendingInvite& v, PartyInviteCloseReason reason, int64_t exclude)
    {
        const S2C_PartyInviteClosed pkt{ v.inviteId, (uint8_t)reason };
        if (v.inviter != exclude) SendPartyTo(v.inviter, PacketType::S2C_PartyInviteClosed, &pkt, sizeof(pkt));
        if (v.target != exclude) SendPartyTo(v.target, PacketType::S2C_PartyInviteClosed, &pkt, sizeof(pkt));
    }

    void CapturePartyPre(PartyEffects& fx, mmo::core::party::PartyId pid)
    {
        if (pid != 0 && !fx.pre.count(pid)) fx.pre[pid] = parties.Members(pid);
    }
    void CapturePartyInvites(PartyEffects& fx)
    {
        for (const auto& kv : parties.Invites()) fx.preInvites[kv.second.inviteId] = kv.second;
    }

    // ---- Party vitals (PartyVitalsCore.h, docs/design/party-vitals-proposal.md R1..R5; S2C 1046, Party v2) ----
    // Membership mirrors PartyCore through PartyVitalsMembership (every op outcome, PartyOffline included): OnJoined /
    // OnLeft exactly once per real change. HP/MaxHP are observed by a once-per-tick scan of the tracked members.
    // Collect output goes to a per-RECIPIENT dirty map (subject -> latest vitals, <= MaxMembers, newest wins) kept
    // across ticks; a recipient's dirty subjects are released together as ONE delta only when now - lastDeltaMs >=
    // minIntervalMs (the core's limit is per subject: 7 staggered subjects could reach ~28 deltas/s per recipient).
    // Every PartySnapshot to a v2 recipient (empty one included) makes a Full due: released once per tick after the
    // final Snapshot, built from current values (never from the core's FullSync, so a retry never touches the core),
    // exempt from the budget, clearing the dirty map and restarting the delta timer. Only v2 sessions get 1046; every
    // packet passes PartyRules::Valid or is dropped and counted. Shield: always unavailable (0/0, bit 0 clear).
    mmo::core::partyvitals::PartyVitalsCore partyVitals;
    struct PendingPartyVitals
    {
        mmo::core::party::PartyId party = 0;
        bool full = false;  // true: `slots` is every current member in Snapshot order (empty: partyId 0 Full)
        std::vector<std::pair<int64_t, mmo::core::partyvitals::Vitals>> slots;  // (subject, vitals), <= MaxMembers
        S2C_PartyMemberVitals pkt{};  // the body that was sent
    };
    std::map<int64_t, PendingPartyVitals> partyVitalsReleased;  // recipient -> this tick's single 1046 (cleared per tick)
    struct PartyVitalsRecipient
    {
        mmo::core::party::PartyId party = 0;  // 0: only an empty Full is due
        std::map<int64_t, mmo::core::partyvitals::Vitals> dirty;  // subject -> latest unsent value, <= MaxMembers
        bool fullDue = false;     // a PartySnapshot was sent: a Full (current values) must precede any delta
        bool everDelta = false;
        int64_t lastDeltaMs = 0;  // last delta or Full released to this recipient
    };
    // v2 recipients only: tracked members, plus partyless ones awaiting their empty Full (erased once it is sent).
    std::map<int64_t, PartyVitalsRecipient> partyVitalsRecipients;
    struct PartyVitalsStats { uint64_t fullSkippedInvalid = 0, deltaSkippedInvalid = 0, staleDropped = 0, encodeRejected = 0, sent = 0; } partyVitalsStats;

    // Current authoritative HP/MaxHP of an online character on this map; hpMax 0 = unavailable / invalid.
    mmo::core::partyvitals::Vitals PartyVitalsOf(int64_t characterDbId)
    {
        mmo::core::partyvitals::Vitals v;
        const uint32_t sid = PartyAliasOf(characterDbId);
        const PlayerEntity* p = sid ? PlayerManager::GetInstance().GetPlayer(sid) : nullptr;
        if (!p || p->vitals.maxHp <= 0) return v;
        v.hpMax = (uint32_t)p->vitals.maxHp;
        v.hp = (uint32_t)(std::min)((std::max)(p->vitals.hp, 0), p->vitals.maxHp);
        return v;
    }
    // Live, created session of `c` on this map that negotiated Party v2; null otherwise (re-checked before a send).
    std::shared_ptr<NetworkSession> PartyVitalsV2(int64_t c)
    {
        const uint32_t sid = PartyAliasOf(c);
        auto s = PartyRecipient(sid, c);
        if (!s) return nullptr;
        auto it = partyPeers.find(sid);
        return (it != partyPeers.end() && PartyRules::SupportsVitals(it->second.version)) ? s : nullptr;
    }
    // Live, created session of `c` on this map that negotiated Party v3 (loot modes); null otherwise.
    std::shared_ptr<NetworkSession> PartyLootV3(int64_t c, uint16_t& version)
    {
        const uint32_t sid = PartyAliasOf(c);
        auto s = PartyRecipient(sid, c);
        if (!s) return nullptr;
        auto it = partyPeers.find(sid);
        if (it == partyPeers.end() || !PartyRules::SupportsLoot(it->second.version)) return nullptr;
        version = it->second.version;
        return s;
    }

    // Mirrors one PartyCore outcome into PartyVitalsCore (events in order; Disbanded frees every former member).
    void PartyVitalsMembership(const PartyEffects& fx, int64_t nowMs)
    {
        using EK = mmo::core::party::EventKind;
        for (const auto& e : fx.out.events)
        {
            switch (e.kind)
            {
            case EK::Joined: partyVitals.OnJoined(e.who, e.party, PartyVitalsOf(e.who), nowMs); break;
            case EK::Left:
            case EK::Kicked: partyVitals.OnLeft(e.who); break;
            case EK::Disbanded:
                partyLoot.OnPartyDeleted(e.party);  // PartyIds are never reused; frees the mode/cursor entry
                if (auto it = fx.pre.find(e.party); it != fx.pre.end())
                    for (const int64_t c : it->second)
                        if (const auto* m = partyVitals.Find(c); m && m->party == e.party) partyVitals.OnLeft(c);
                break;
            case EK::LeaderChanged: break;  // Delegate: membership unchanged, tracking kept
            }
        }
        if (!fx.out.events.empty()) PartyVitalsPruneRecipients();
    }
    // Every PartySnapshot sent to `c` (snapParty = its partyId; 0 = empty): a v2 recipient gets a Full due (empty
    // Full for an empty Snapshot), released once after the tick's final Snapshot. Non-v2: no vitals state.
    void PartyVitalsSnapshotSent(int64_t c, mmo::core::party::PartyId snapParty)
    {
        EmitPartyLootState(c, snapParty, PartyLootEmitReason::Snapshot);  // the loot-mode state follows each snapshot
        if (c <= 0) return;
        if (!PartyVitalsV2(c) || (snapParty != 0 && !partyVitals.Find(c))) { partyVitalsRecipients.erase(c); return; }
        auto& st = partyVitalsRecipients[c];
        if (st.party != snapParty) { st = PartyVitalsRecipient{}; st.party = snapParty; }
        st.fullDue = true;
        st.dirty.clear();  // the Full carries current values
    }
    // Recipient state follows membership: a recipient out of its party loses everything (an empty Full follows its
    // empty Snapshot); dirty values about subjects that are no longer co-members are dropped.
    void PartyVitalsPruneRecipients()
    {
        for (auto it = partyVitalsRecipients.begin(); it != partyVitalsRecipients.end();)
        {
            auto& st = it->second;
            if (st.party == 0)
            {
                if (parties.PartyOf(it->first) != 0) it = partyVitalsRecipients.erase(it);
                else ++it;
                continue;
            }
            const auto* m = partyVitals.Find(it->first);
            if (!m || m->party != st.party || parties.PartyOf(it->first) != st.party) { it = partyVitalsRecipients.erase(it); continue; }
            for (auto d = st.dirty.begin(); d != st.dirty.end();)
                d = parties.IsMember(st.party, d->first) ? std::next(d) : st.dirty.erase(d);
            ++it;
        }
    }
    // Encodes `rel` (subjects -> current aliases), checks PartyRules::Valid, sends. False = nothing sent.
    bool SendPartyVitals(const std::shared_ptr<NetworkSession>& s, int64_t r, PendingPartyVitals& rel)
    {
        S2C_PartyMemberVitals pkt{};
        pkt.partyId = rel.party;
        pkt.flags = rel.full ? PartyRules::VitalsFull : 0;
        uint8_t n = 0;
        for (const auto& sl : rel.slots)
        {
            if (n >= PartyRules::MaxMembers) return false;
            auto& m = pkt.members[n++];
            m.alias = PartyAliasOf(sl.first);
            m.hp = (int32_t)(std::min)(sl.second.hp, (uint32_t)INT32_MAX);
            m.hpMax = (int32_t)(std::min)(sl.second.hpMax, (uint32_t)INT32_MAX);
            m.shield = m.shieldMax = 0;  // no authoritative Shield yet: ShieldAvailable clear
            m.fields = 0;
        }
        pkt.count = n;
        if (!PartyRules::Valid(pkt)) { partyVitalsStats.encodeRejected++; return false; }
        SendPacket(s, PacketType::S2C_PartyMemberVitals, &pkt, sizeof(pkt));
        partyVitalsStats.sent++;
        rel.pkt = pkt;
        partyVitalsReleased[r] = rel;
        return true;
    }

    // Once per SimulationTick (after every hp change of the tick): Observe, Collect, due Fulls, budgeted deltas.
    void PartyVitalsTick(int64_t nowMs)
    {
        namespace pv = mmo::core::partyvitals;
        partyVitalsReleased.clear();  // only this tick's releases are held (the dirty maps persist)
        if (partyVitals.TrackedCount() == 0 && partyVitalsRecipients.empty()) return;
        for (const auto& kv : parties.Parties())
            for (const int64_t c : kv.second)
                if (partyVitals.Find(c)) partyVitals.Observe(c, PartyVitalsOf(c), nowMs);
        // Collect drives the subject timers; its FullSync items are not used (Fulls follow every Snapshot).
        const std::vector<pv::Update> ups = partyVitals.Collect(nowMs);
        // Pass 1: due Fulls (exempt from the budget). A member without an alias or a valid hpMax -> nothing this
        // tick, fullDue kept, counted (never a partial Full, R2).
        for (auto it = partyVitalsRecipients.begin(); it != partyVitalsRecipients.end();)
        {
            const int64_t r = it->first;
            auto& st = it->second;
            if (!st.fullDue) { ++it; continue; }
            auto s = PartyVitalsV2(r);
            if (!s || parties.PartyOf(r) != st.party) { partyVitalsStats.staleDropped++; it = partyVitalsRecipients.erase(it); continue; }
            PendingPartyVitals full;
            full.party = st.party;
            full.full = true;
            bool ok = true;
            if (st.party != 0)
                for (const int64_t c : parties.Members(st.party))  // [0] = leader: Snapshot order
                {
                    if (partyGraceUntil.count(c)) continue;  // offline in grace: not in the Snapshot either
                    const pv::Vitals v = PartyVitalsOf(c);
                    if (v.hpMax == 0 || !PartyAliasOf(c) || full.slots.size() >= PartyRules::MaxMembers) { ok = false; break; }
                    full.slots.emplace_back(c, v);
                }
            if (!ok) { partyVitalsStats.fullSkippedInvalid++; ++it; continue; }
            if (!SendPartyVitals(s, r, full)) { ++it; continue; }  // counted; retried next tick
            if (st.party == 0) { it = partyVitalsRecipients.erase(it); continue; }  // empty Full: no state left
            st.fullDue = false;
            st.dirty.clear();
            st.everDelta = true;
            st.lastDeltaMs = nowMs;  // no delta right after a Full
            ++it;
        }
        // Pass 2: broadcasts -> every current v2 co-member's dirty map (newest value wins).
        for (const auto& u : ups)
        {
            if (u.kind != pv::Kind::Broadcast) continue;
            if (!parties.IsMember(u.party, u.subject)) { partyVitalsStats.staleDropped++; continue; }
            if (u.vitals.hpMax == 0) { partyVitalsStats.deltaSkippedInvalid++; continue; }
            for (const int64_t r : parties.Members(u.party))
            {
                if (!partyVitals.Find(r) || !PartyVitalsV2(r)) continue;
                if (auto rel = partyVitalsReleased.find(r); rel != partyVitalsReleased.end() && rel->second.full) continue;
                auto& st = partyVitalsRecipients[r];
                if (st.party != u.party) { st = PartyVitalsRecipient{}; st.party = u.party; }
                if (st.fullDue) continue;  // the Full will carry current values
                if (st.dirty.count(u.subject) || st.dirty.size() < PartyRules::MaxMembers) st.dirty[u.subject] = u.vitals;
            }
        }
        // Pass 3: release (R3 re-check at encode time) at most one delta per recipient per minIntervalMs.
        const int64_t minMs = partyVitals.Cfg().minIntervalMs;
        for (auto it = partyVitalsRecipients.begin(); it != partyVitalsRecipients.end();)
        {
            const int64_t r = it->first;
            auto& st = it->second;
            if (st.party == 0) { ++it; continue; }
            if (!partyVitals.Find(r) || parties.PartyOf(r) != st.party) { it = partyVitalsRecipients.erase(it); continue; }
            ++it;
            if (st.fullDue || st.dirty.empty()) continue;  // no delta before the Full
            if (st.everDelta && nowMs - st.lastDeltaMs < minMs) continue;
            auto s = PartyVitalsV2(r);
            if (!s) continue;
            // The dirty map is a set of subject ids here: encode the CURRENT values (a sample from Collect may be
            // stale). A subject without a valid hpMax stays dirty (retried under the same budget) and is counted.
            PendingPartyVitals delta;
            delta.party = st.party;
            std::map<int64_t, pv::Vitals> keep;
            for (const auto& d : st.dirty)
            {
                if (!parties.IsMember(st.party, d.first) || !PartyAliasOf(d.first)) { partyVitalsStats.staleDropped++; continue; }
                const pv::Vitals cur = PartyVitalsOf(d.first);
                if (cur.hpMax == 0) { partyVitalsStats.deltaSkippedInvalid++; keep.emplace(d.first, d.second); continue; }
                delta.slots.emplace_back(d.first, cur);
            }
            st.dirty = std::move(keep);
            if (delta.slots.empty() || !SendPartyVitals(s, r, delta)) continue;
            st.everDelta = true;
            st.lastDeltaMs = nowMs;
        }
    }

    // Snapshots (one final per affected recipient), then InviteClosed for every invite the op removed.
    void ApplyPartyEffects(const PartyEffects& fx, uint32_t newInvite, int64_t nowMs)
    {
        // GM /hide: party members see a hidden GM (GmVisibleTo); a membership change must rebuild the views.
        if (!gmHiddenSessions.empty()) interest.InvalidateViews();
        PartyGraceMembership(fx);
        PartyVitalsMembership(fx, nowMs);
        if (fx.syncTo)
        {
            const PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(fx.syncTo);
            const int64_t c = p ? p->characterDbId : 0;
            if (auto s = PartyRecipient(fx.syncTo, c))
            {
                const auto snap = BuildPartySnapshot(parties.PartyOf(c), PartySnapshotReason::Sync, 0);
                SendPacket(s, PacketType::S2C_PartySnapshot, &snap, sizeof(snap));
                PartyVitalsSnapshotSent(c, snap.partyId);
            }
        }
        if (!fx.out.events.empty())
        {
            std::set<int64_t> recipients;
            std::set<mmo::core::party::PartyId> disbanded;
            for (const auto& kv : fx.pre) recipients.insert(kv.second.begin(), kv.second.end());
            for (const auto& e : fx.out.events)
            {
                if (e.who > 0) recipients.insert(e.who);
                if (e.kind == mmo::core::party::EventKind::Disbanded) disbanded.insert(e.party);
                for (const int64_t c : parties.Members(e.party)) recipients.insert(c);
            }
            for (const int64_t c : recipients)
            {
                if (c == fx.exclude) continue;
                const auto pid = parties.PartyOf(c);
                PartySnapshotReason reason = fx.reason;
                if (pid == 0)
                    for (const auto& kv : fx.pre)
                        if (disbanded.count(kv.first) &&
                            std::find(kv.second.begin(), kv.second.end(), c) != kv.second.end())
                            reason = PartySnapshotReason::Disbanded;
                const auto snap = BuildPartySnapshot(pid, reason, fx.subjectAlias);
                if (auto s = PartyRecipient(PartyAliasOf(c), c))
                {
                    SendPacket(s, PacketType::S2C_PartySnapshot, &snap, sizeof(snap));
                    PartyVitalsSnapshotSent(c, snap.partyId);
                }
            }
        }
        if (newInvite)
            for (const auto& kv : parties.Invites())
                if (kv.second.inviteId == newInvite) SendPartyInviteTo(kv.second, nowMs);
        std::unordered_set<uint32_t> live;
        for (const auto& kv : parties.Invites()) live.insert(kv.second.inviteId);
        for (const auto& kv : fx.preInvites)
        {
            if (live.count(kv.first)) continue;
            const auto& v = kv.second;
            PartyInviteCloseReason r = PartyInviteCloseReason::Invalidated;
            if (kv.first == fx.actedInvite) r = fx.actedReason;
            else if (nowMs >= v.expiresAtMs) r = PartyInviteCloseReason::Expired;  // dropped after it had expired
            else if (fx.offline && (v.inviter == fx.exclude || v.target == fx.exclude)) r = PartyInviteCloseReason::Offline;
            SendPartyInviteClosed(v, r, fx.exclude);
        }
        if (fx.lootChanged) EmitPartyLootModeChanged(fx.lootChanged);  // after the requester's PartyResult
    }

    // OnCharacterOffline at every leave-the-map hook; remaining members get a Snapshot (Left), invites are closed.
    void PartyOffline(int64_t characterDbId)
    {
        if (characterDbId <= 0) return;
        const int64_t now = (int64_t)mmo::platform::NowMs();
        PartyEffects fx;
        fx.offline = true;
        fx.exclude = characterDbId;
        fx.reason = PartySnapshotReason::Left;
        uint32_t sid = 0;
        if (FindOnlineCharacter(characterDbId, sid)) fx.subjectAlias = sid;  // may already be portal-committed
        CapturePartyPre(fx, parties.PartyOf(characterDbId));
        CapturePartyInvites(fx);
        mmo::core::party::Outcome pre = PartyHandoffBeforeLeave(characterDbId, false);
        fx.out = parties.OnCharacterOffline(characterDbId, now);
        PartyMergeOutcome(pre, fx.out);
        partyGraceUntil.erase(characterDbId);
        ApplyPartyEffects(fx, 0, now);
    }

    // ---- R-39 Phase 0: offline grace (docs/design/cross-map-party-r2.md Phase 0, v15 authority semantics) ----
    // Disconnect / crash / normal logout: the character stays a member (roster order and leadership unchanged, its
    // pending invites as leader stay valid) for partyOfflineGraceMs; the others get a MembershipChanged snapshot
    // without it (the Party v1 wire has no offline flag: build-reports/phase0gs/RESULT.md proposal). Partyless:
    // the old path (its invites are closed Offline).
    void PartyGoOffline(int64_t c)
    {
        if (c <= 0) return;
        const auto pid = parties.PartyOf(c);
#ifdef MMO_GAMESERVER_TEST_SEAM
        if (partyImmediateLeaveMutantForTest) { PartyOffline(c); return; }
#endif
        int64_t origin = PartyNowMs();
        if (auto ll = partyLeaseLostAt.find(c); ll != partyLeaseLostAt.end())
        {
#ifdef MMO_GAMESERVER_TEST_SEAM
            if (!partyLeaseOriginMutantForTest)
#endif
            origin = (std::min)(origin, ll->second);  // lease lost earlier (crash / expiry): grace runs from the loss
            partyLeaseLostAt.erase(ll);
        }
        if (pid == 0) { PartyOffline(c); return; }
        uint32_t sid = 0;
        if (!FindOnlineCharacter(c, sid)) sid = 0;
        partyGraceUntil[c] = origin + partyOfflineGraceMs;
        partyVitals.OnLeft(c);
        partyVitalsRecipients.erase(c);
        PartyVitalsPruneRecipients();
        printf("[PARTY] character %lld offline: kept in party %u for %lld ms\n", (long long)c, pid, (long long)partyOfflineGraceMs);
        PartyRosterRefresh(pid, sid, c);
    }
    // World entry of a character (select or transfer): back within its grace -> same party, same role. The others get
    // a MembershipChanged snapshot; the client gets its Sync snapshot (and the invite it holds) at its Party handshake.
    // Entering at or after the deadline (before the next PartyGraceTick: PumpIngress runs before SimulationTick) is
    // NOT a return within grace: the expiry is applied first (leave, leader handoff or disband, everybody notified)
    // and the character continues partyless (rc5blockers issue 1).
    void PartyCharacterEntered(int64_t c, uint32_t sid)
    {
        partyLeaseLostAt.erase(c);  // a new binding: any earlier loss is history
        auto it = partyGraceUntil.find(c);
        if (it == partyGraceUntil.end()) return;
        const int64_t deadline = it->second;
        const int64_t now = PartyNowMs();
        bool expired = now >= deadline;
#ifdef MMO_GAMESERVER_TEST_SEAM
        if (partyEnterIgnoresDeadlineMutantForTest) expired = false;
#endif
        if (expired)
        {
            PartyGraceTick(now);  // c and every other member already due (never hand off to an expired one)
            printf("[PARTY] character %lld entered after its grace deadline: expired first, now partyless\n", (long long)c);
            return;
        }
        partyGraceUntil.erase(it);
        const auto pid = parties.PartyOf(c);
        if (pid == 0) return;
        partyVitals.OnJoined(c, pid, PartyVitalsOf(c), now);
        printf("[PARTY] character %lld back within grace: party %u kept\n", (long long)c, pid);
        PartyRosterRefresh(pid, sid, c);
    }
    int64_t PartyNowMs() const
    {
#ifdef MMO_GAMESERVER_TEST_SEAM
        if (partyNowOverrideForTest != 0) return partyNowOverrideForTest;
#endif
        return (int64_t)mmo::platform::NowMs();
    }
    // MembershipChanged snapshot (+ vitals Full due) to every online member of `pid` except `skip`.
    void PartyRosterRefresh(mmo::core::party::PartyId pid, uint32_t subject, int64_t skip)
    {
        if (!gmHiddenSessions.empty()) interest.InvalidateViews();
        for (const int64_t m : parties.Members(pid))
        {
            if (m == skip) continue;
            auto s = PartyRecipient(PartyAliasOf(m), m);
            if (!s) continue;
            const auto snap = BuildPartySnapshot(pid, PartySnapshotReason::MembershipChanged, subject);
            SendPacket(s, PacketType::S2C_PartySnapshot, &snap, sizeof(snap));
            PartyVitalsSnapshotSent(m, snap.partyId);
        }
    }
    // Grace expiry: the member leaves. A leader hands off first (v15 order): the first ONLINE member in roster order;
    // nobody online -> the earliest-joined remaining member; nobody left -> the party is deleted. All are notified.
    void PartyGraceTick(int64_t nowMs)
    {
        if (partyGraceUntil.empty()) return;
        std::vector<int64_t> due;
        for (const auto& kv : partyGraceUntil)
            if (nowMs >= kv.second) due.push_back(kv.first);
        for (const int64_t c : due) PartyGraceExpire(c, nowMs);
    }
    // One member's grace expiry (sweep or late world entry): it leaves; a leader hands off first (PartyHandoffBeforeLeave).
    void PartyGraceExpire(int64_t c, int64_t nowMs)
    {
        {
            partyGraceUntil.erase(c);
            const auto pid = parties.PartyOf(c);
            if (pid == 0) return;
            PartyEffects fx;
            fx.offline = true;
            fx.exclude = c;
            fx.reason = PartySnapshotReason::Left;
            CapturePartyPre(fx, pid);
            CapturePartyInvites(fx);
            mmo::core::party::Outcome pre = PartyHandoffBeforeLeave(c, true, nowMs);
            fx.out = parties.OnCharacterOffline(c, nowMs);
            PartyMergeOutcome(pre, fx.out);
            printf("[PARTY] character %lld grace expired: left party %u\n", (long long)c, pid);
            ApplyPartyEffects(fx, 0, nowMs);
        }
    }
    // Leader about to leave a party with others in it: Delegate to the first online member (roster order) unless that
    // is already Members[1]; nobody online -> graceExpiry: earliest joined, else PartyCore's Members[1].
    // graceExpiry fallback: only members whose own grace has not ended at nowMs (an expired, not yet swept member is
    // never the heir; it leaves in the same sweep) - model WithinGraceIn.
    mmo::core::party::Outcome PartyHandoffBeforeLeave(int64_t leaving, bool graceExpiry, int64_t nowMs = 0)
    {
        mmo::core::party::Outcome none;
        const auto pid = parties.PartyOf(leaving);
        if (pid == 0 || parties.Leader(pid) != leaving) return none;
        const auto ms = parties.Members(pid);
        if (ms.size() < 2) return none;
        int64_t heir = 0;
        for (size_t i = 1; i < ms.size() && !heir; i++)
            if (!partyGraceUntil.count(ms[i]) && PartyAliasOf(ms[i])) heir = ms[i];
        if (!heir && graceExpiry)
        {
            uint64_t best = UINT64_MAX;
            for (size_t i = 1; i < ms.size(); i++)
            {
                if (auto g = partyGraceUntil.find(ms[i]); g != partyGraceUntil.end() && nowMs >= g->second) continue;
                auto j = partyJoinSeq.find(ms[i]);
                const uint64_t seq = j != partyJoinSeq.end() ? j->second : UINT64_MAX - 1;
                if (seq < best) { best = seq; heir = ms[i]; }
            }
        }
        if (!heir || heir == ms[1]) return none;
        return parties.Delegate(leaving, heir);
    }
    static void PartyMergeOutcome(const mmo::core::party::Outcome& pre, mmo::core::party::Outcome& out)
    {
        if (pre.events.empty() && pre.droppedInvites.empty()) return;
        out.events.insert(out.events.begin(), pre.events.begin(), pre.events.end());
        out.droppedInvites.insert(out.droppedInvites.end(), pre.droppedInvites.begin(), pre.droppedInvites.end());
    }
    // Join order and grace entries follow membership events.
    void PartyGraceMembership(const PartyEffects& fx)
    {
        using EK = mmo::core::party::EventKind;
        for (const auto& e : fx.out.events)
        {
            if (e.kind == EK::Joined) partyJoinSeq[e.who] = ++partyJoinCounter;
            else if (e.kind == EK::Left || e.kind == EK::Kicked) { partyJoinSeq.erase(e.who); partyGraceUntil.erase(e.who); }
            else if (e.kind == EK::Disbanded)
                if (auto it = fx.pre.find(e.party); it != fx.pre.end())
                    for (const int64_t m : it->second)
                        if (parties.PartyOf(m) == 0) { partyJoinSeq.erase(m); partyGraceUntil.erase(m); }
        }
    }

    // Periodic (SimulationTick): server-side invite expiry -> InviteClosed Expired to inviter and invitee.
    void PartyExpireTick(int64_t nowMs)
    {
        if (parties.InviteCount() == 0) return;
        std::vector<mmo::core::party::PendingInvite> due;
        for (const auto& kv : parties.Invites())
            if (nowMs >= kv.second.expiresAtMs) due.push_back(kv.second);
        if (due.empty()) return;
        parties.PurgeExpired(nowMs);
        for (const auto& v : due) SendPartyInviteClosed(v, PartyInviteCloseReason::Expired, 0);
    }

    // C2S 52 {version:u16 LE = 1}. Feature OFF: ignored (no frame). ON: Ready (1,17) only for the current, live,
    // entered connection instance whose accepted Hello is Build2 AND when party awards run on the validated schema-17
    // store; anything else gets the explicit Unavailable (0,0). A repeated request of the same entered generation
    // re-sends the identical Ready and keeps the sequence state; a new character entry starts a new generation.
    void HandlePartyRewardCapabilities(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        if (!partyRewardFeedback)
        {
            rewardFeedbackStats.ignored++;
            return;
        }
        rewardFeedbackStats.requests++;
        const bool wellFormed = data && size == 2 && (uint8_t)data[0] == PartyRewardFeedbackWire::Version && data[1] == 0;
        const PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        const auto cur = NetworkManager::GetInstance().GetSession(session->sessionId);
        const bool current = cur && cur.get() == session.get() && session->IsLive();
        const bool entered = p && p->characterCreated && p->characterDbId != 0;
        const bool build2 = AcceptedClientBuild(session->sessionId) == GameplayV2Wire::Build &&
            helloStates.find(session->sessionId)->second.session.lock().get() == session.get();
        const auto previous = rewardFeedback.find(session->sessionId);
        const bool exhausted = previous != rewardFeedback.end() &&
            previous->second.session.lock().get() == session.get() && previous->second.sequenceExhausted;
        const bool ready = wellFormed && current && entered && build2 && partyAwards && !exhausted;
        uint8_t body[4] = { 0, 0, 0, 0 };
        if (ready)
        {
            auto& st = rewardFeedback[session->sessionId];
            if (st.session.lock().get() != session.get() || st.characterId != p->characterDbId)
            {
                const uint64_t keepSeq = st.session.lock().get() == session.get() ? st.nextSeq : 1;  // never reuse on this connection
                const bool keepExhausted = st.session.lock().get() == session.get() && st.sequenceExhausted;
                st = RewardFeedbackState{};
                st.session = session;
                st.characterId = p->characterDbId;
                st.nextSeq = keepSeq;
                st.sequenceExhausted = keepExhausted;
            }
            body[0] = 1;   // version 1
            body[2] = 17;  // schema 17
            rewardFeedbackStats.ready++;
        }
        else
        {
            if (auto it = rewardFeedback.find(session->sessionId); it != rewardFeedback.end() && it->second.session.lock().get() == session.get() && !it->second.sequenceExhausted)
                rewardFeedback.erase(it);
            rewardFeedbackStats.unavailable++;
        }
        SendPacket(session, PacketType::S2C_PartyRewardReady, body, sizeof(body));
    }

    // S2C 1054: the private hint of ONE freshly committed party award line (post-cap applied EXP/gold, zero allowed).
    // Sent only to the participant's own posted session when that very connection instance is still current, live,
    // entered as the same character and received Ready. A RequestId already hinted on this session keeps its exact
    // sequence; never called for Replayed / historical outcomes; never a 1051.
    void EmitPartyRewardHint(uint32_t sid, int64_t characterId, const mmo::store::RequestId& request,
        const mmo::store::PartyAwardApplied& line)
    {
        if (!partyRewardFeedback || !partyAwards || !sid) return;
        auto it = rewardFeedback.find(sid);
        if (it == rewardFeedback.end()) return;  // not capable: nothing
        RewardFeedbackState& st = it->second;
        const auto s = st.session.lock();
        const auto cur = NetworkManager::GetInstance().GetSession(sid);
        const PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(sid);
        PartyRewardFeedbackWire::Context c;
        c.acceptedBuild = AcceptedClientBuild(sid);
        c.schema = 17;
        c.negotiatedVersion = PartyRewardFeedbackWire::Version;
        c.current = s && cur && cur.get() == s.get();
        c.live = s && s->IsLive();
        c.entered = p && p->characterCreated && p->characterDbId == characterId && st.characterId == characterId;
        if (!PartyRewardFeedbackWire::Allowed(c))
        {
            rewardFeedbackStats.skipped++;
            return;
        }
        // A retry reuses immutable encoded bytes, even if caller data changed.
        for (const auto& cached : st.sent)
            if (cached.request == request)
            {
                SendPacket(s, PacketType::S2C_PartyRewardHint, cached.bytes.data(), cached.bytes.size());
                rewardFeedbackStats.resent++;
                return;
            }
        if (line.characterId != characterId || line.expApplied < 0 || line.goldApplied < 0 ||
            line.goldApplied > (int64_t)UINT32_MAX)
        {
            rewardFeedbackStats.skipped++;
            return;
        }
        PartyRewardFeedbackWire::Receipt r;
        r.requestHi = request.hi;
        r.requestLo = request.lo;
        r.experience = (uint64_t)line.expApplied;
        r.gold = (uint32_t)line.goldApplied;
        if (line.expApplied < line.expIntended) r.flags |= 1;
        if (line.goldApplied < line.goldIntended) r.flags |= 2;
        // Validate before spending sequence credit. Encode also checks the context.
        r.sequence = st.nextSeq;
        PartyRewardFeedbackWire::Bytes bytes{};
        if (st.sequenceExhausted || !PartyRewardFeedbackWire::Encode(c, r, bytes) ||
            !st.AllocateSequence(r.sequence))
        {
            rewardFeedbackStats.skipped++;
            return;
        }
        st.sent.push_back({request, bytes});
        if (st.sent.size() > kRewardFeedbackRemember) st.sent.pop_front();
        SendPacket(s, PacketType::S2C_PartyRewardHint, bytes.data(), bytes.size());
        rewardFeedbackStats.hints++;
    }

    void HandlePartyCapabilities(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        if (size != sizeof(C2S_PartyCapabilities)) return;
        C2S_PartyCapabilities caps;
        memcpy(&caps, data, sizeof(caps));
        const PlayerEntity* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        // Loot v3 disabled (Options::enablePartyLootV3 false): v3 is an unsupported version, same path as unknown.
        // Release profile: production accepts only ClientReleaseRules::kPartyVersion (same unsupported path).
        if (!PartyRules::Valid(caps) || (capsPinned && !ClientReleaseRules::Pinned(caps)) ||
            (PartyRules::SupportsLoot(caps.version) && !partyLootV3Enabled))
        {
            // Unknown version: one 400, nothing else; an already-negotiated session keeps all its state.
            SendError(session, 400, "Unsupported party protocol version");
            return;
        }
        if (!player || !player->characterCreated || player->characterDbId <= 0 || portalCommitted.count(session->sessionId)) return;
        if (auto pe = partyPeers.find(session->sessionId);
            pe != partyPeers.end() && pe->second.capable && pe->second.version > PartyRules::LegacyVersion && caps.version < pe->second.version)
        {
            // No downgrade: a v2/v3 session asking for a lower version gets one 400 and keeps all its state.
            SendError(session, 400, "Party protocol downgrade refused");
            return;
        }
        auto ins = partyPeers.try_emplace(session->sessionId);
        if (ins.second) ins.first->second.refillMs = mmo::platform::NowMs();
        ins.first->second.capable = true;  // a repeated handshake resends the state and resets nothing
        ins.first->second.version = caps.version;  // upgrades (1 -> 2 -> 3) allowed
        const int64_t c = player->characterDbId;
        const S2C_PartyReady ready{ caps.version, PartyRules::MaxMembers, (uint32_t)partyInviteTtlMs };
        SendPacket(session, PacketType::S2C_PartyReady, &ready, sizeof(ready));
        const auto snap = BuildPartySnapshot(parties.PartyOf(c), PartySnapshotReason::Sync, 0);
        SendPacket(session, PacketType::S2C_PartySnapshot, &snap, sizeof(snap));
        PartyVitalsSnapshotSent(c, snap.partyId);  // repeated handshake / Sync: a fresh Full follows
        if (const auto* inv = parties.InviteFor(c)) SendPartyInviteTo(*inv, (int64_t)mmo::platform::NowMs());
    }

    static uint32_t PartyRespondId(const C2S_PartyRespond& r) { return r.inviteId; }
    template <typename T> static uint32_t PartyRespondId(const T&) { return 0; }

    bool TakePartyToken(PartyPeer& peer, uint64_t now)
    {
        if (now > peer.refillMs)
        {
            const uint64_t add = (now - peer.refillMs) * kPartyRate;  // milli-tokens
            peer.milliTokens = (uint32_t)(std::min)((uint64_t)kPartyBurst * 1000, peer.milliTokens + add);
            peer.refillMs = now;
        }
        if (peer.milliTokens < 1000) return false;
        peer.milliTokens -= 1000;
        return true;
    }

    template <typename T>
    void HandlePartyRequest(std::shared_ptr<NetworkSession> session, PacketType type, PartyOperation op, const char* data, size_t size)
    {
        static_assert(sizeof(T) <= 12, "party request body fits the cache");
        if (size != sizeof(T)) return;
        T req;
        memcpy(&req, data, sizeof(req));
        auto it = partyPeers.find(session->sessionId);
        if (it == partyPeers.end() || !it->second.capable) return;  // not negotiated: no party packets at all
        if (op == PartyOperation::LootMode && (!partyLootV3Enabled || !PartyRules::SupportsLoot(it->second.version))) return;  // off / v1/v2: ignored
        if (!PartyRules::Valid(req)) return;                         // malformed: no requestId to answer
        PlayerEntity* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        if (!player || !player->characterCreated || player->characterDbId <= 0) return;
        PartyPeer& peer = it->second;
        const int64_t actor = player->characterDbId;
        const uint32_t rid = req.requestId;
        S2C_PartyResult res{ rid, (uint8_t)op, (uint8_t)PartyResultCode::Ok, 0, PartyRespondId(req) };
        auto cached = peer.cache.find(rid);
        if (cached != peer.cache.end())
        {
            if (cached->second.type == type && cached->second.size == sizeof(T) &&
                memcmp(cached->second.body.data(), &req, sizeof(T)) == 0)
                res = cached->second.result;  // exact resend: the original Result only
            else
            {
                res.result = (uint8_t)PartyResultCode::RequestConflict;
                res.partyId = parties.PartyOf(actor);
            }
            SendPacket(session, PacketType::S2C_PartyResult, &res, sizeof(res));
            return;
        }
        if (rid <= peer.highWater)
        {
            res.result = (uint8_t)PartyResultCode::RequestExpired;
            res.partyId = parties.PartyOf(actor);
            SendPacket(session, PacketType::S2C_PartyResult, &res, sizeof(res));
            return;
        }
        peer.highWater = rid;  // recorded before the op runs, refusals included
        const uint64_t nowU = mmo::platform::NowMs();
        const int64_t now = (int64_t)nowU;
        PartyEffects fx;
        uint32_t newInvite = 0;
        if (!TakePartyToken(peer, nowU)) res.result = (uint8_t)PartyResultCode::RateLimited;
        else RunPartyOp(session->sessionId, actor, req, res, fx, newInvite, now);
        if (res.operation != (uint8_t)PartyOperation::Invite || res.result != (uint8_t)PartyResultCode::Ok)
            res.inviteId = PartyRespondId(req);
        else res.inviteId = newInvite;
        res.partyId = parties.PartyOf(actor);
        PartyPeer::Cached entry{ type, (uint8_t)sizeof(T), {}, res };
        memcpy(entry.body.data(), &req, sizeof(T));
        peer.cache[rid] = entry;
        peer.order.push_back(rid);
        while (peer.order.size() > kPartyCache) { peer.cache.erase(peer.order.front()); peer.order.pop_front(); }
        SendPacket(session, PacketType::S2C_PartyResult, &res, sizeof(res));
        ApplyPartyEffects(fx, newInvite, now);
    }

    // expectedPartyId mismatch -> PartyMismatch; alias that does not resolve -> InvalidTarget.
    bool PartyExpectOk(int64_t actor, uint32_t expected, S2C_PartyResult& res)
    {
        if (expected == parties.PartyOf(actor)) return true;
        res.result = (uint8_t)PartyResultCode::PartyMismatch;
        return false;
    }
    bool PartyTargetOk(uint32_t alias, int64_t& target, S2C_PartyResult& res)
    {
        target = ResolvePartyAlias(alias);
        if (target > 0) return true;
        res.result = (uint8_t)PartyResultCode::InvalidTarget;
        return false;
    }

    void RunPartyOp(uint32_t sid, int64_t actor, const C2S_PartyInvite& r, S2C_PartyResult& res, PartyEffects& fx, uint32_t& newInvite, int64_t now)
    {
        int64_t target = 0;
        if (!PartyExpectOk(actor, r.expectedPartyId, res) || !PartyTargetOk(r.targetAlias, target, res)) return;
        if (gmHiddenSessions.count(r.targetAlias) && GmLevelOf(sid) == 0 && !GmSameParty(sid, r.targetAlias))
        {
            // GM /hide: a stranger cannot address a hidden GM; same answer as an unknown alias (reveals nothing).
            res.result = (uint8_t)PartyResultCode::InvalidTarget;
            return;
        }
        fx.subjectAlias = sid;
        CapturePartyPre(fx, parties.PartyOf(actor));
        CapturePartyPre(fx, parties.PartyOf(target));
        CapturePartyInvites(fx);
        fx.out = parties.Invite(actor, target, now);
        res.result = PartyWireResult(fx.out.result);
        if (fx.out.result == mmo::core::party::Result::Ok) newInvite = fx.out.inviteId;
    }
    void RunPartyOp(uint32_t sid, int64_t actor, const C2S_PartyRespond& r, S2C_PartyResult& res, PartyEffects& fx, uint32_t&, int64_t now)
    {
        fx.subjectAlias = sid;
        CapturePartyPre(fx, parties.PartyOf(actor));
        if (const auto* inv = parties.InviteFor(actor)) CapturePartyPre(fx, inv->party);
        CapturePartyInvites(fx);
        fx.out = r.accept ? parties.Accept(actor, r.inviteId, now) : parties.Decline(actor, r.inviteId, now);
        fx.actedInvite = r.inviteId;
        using R = mmo::core::party::Result;
        fx.actedReason = fx.out.result == R::Ok ? (r.accept ? PartyInviteCloseReason::Accepted : PartyInviteCloseReason::Declined)
            : fx.out.result == R::Expired ? PartyInviteCloseReason::Expired : PartyInviteCloseReason::Invalidated;
        res.result = PartyWireResult(fx.out.result);
    }
    void RunPartyOp(uint32_t sid, int64_t actor, const C2S_PartyLeave& r, S2C_PartyResult& res, PartyEffects& fx, uint32_t&, int64_t)
    {
        if (!PartyExpectOk(actor, r.expectedPartyId, res)) return;
        fx.reason = PartySnapshotReason::Left;
        fx.subjectAlias = sid;
        CapturePartyPre(fx, parties.PartyOf(actor));
        CapturePartyInvites(fx);
        mmo::core::party::Outcome pre = PartyHandoffBeforeLeave(actor, false);
        fx.out = parties.Leave(actor);
        PartyMergeOutcome(pre, fx.out);
        res.result = PartyWireResult(fx.out.result);
    }
    void RunPartyOp(uint32_t, int64_t actor, const C2S_PartyKick& r, S2C_PartyResult& res, PartyEffects& fx, uint32_t&, int64_t)
    {
        int64_t target = 0;
        if (!PartyExpectOk(actor, r.expectedPartyId, res) || !PartyTargetOk(r.targetAlias, target, res)) return;
        fx.reason = PartySnapshotReason::Kicked;
        fx.subjectAlias = r.targetAlias;
        CapturePartyPre(fx, parties.PartyOf(actor));
        CapturePartyInvites(fx);
        fx.out = parties.Kick(actor, target);
        res.result = PartyWireResult(fx.out.result);
    }
    void RunPartyOp(uint32_t sid, int64_t, const C2S_PartySync&, S2C_PartyResult& res, PartyEffects& fx, uint32_t&, int64_t)
    {
        res.result = (uint8_t)PartyResultCode::Ok;
        fx.syncTo = sid;
    }
    void RunPartyOp(uint32_t sid, int64_t actor, const C2S_PartyCreate&, S2C_PartyResult& res, PartyEffects& fx, uint32_t&, int64_t)
    {
        fx.subjectAlias = sid;
        CapturePartyInvites(fx);
        fx.out = parties.Create(actor);
        res.result = PartyWireResult(fx.out.result);
    }
    void RunPartyOp(uint32_t sid, int64_t actor, const C2S_PartyDelegate& r, S2C_PartyResult& res, PartyEffects& fx, uint32_t&, int64_t)
    {
        int64_t target = 0;
        if (!PartyExpectOk(actor, r.expectedPartyId, res) || !PartyTargetOk(r.targetAlias, target, res)) return;
        fx.subjectAlias = sid;
        CapturePartyPre(fx, parties.PartyOf(actor));
        CapturePartyInvites(fx);
        fx.out = parties.Delegate(actor, target);
        res.result = PartyWireResult(fx.out.result);
    }
    // Party v3 loot mode (C2S 43): ChangePartyLootMode outcomes mapped onto the 14-byte result, operation 8.
    // The ModeChanged emission is deferred to ApplyPartyEffects, after the requester's PartyResult.
    void RunPartyOp(uint32_t, int64_t actor, const C2S_PartyLootMode& r, S2C_PartyResult& res, PartyEffects& fx, uint32_t&, int64_t)
    {
        const PartyLootModeChange ch = ApplyPartyLootMode(actor, r.expectedPartyId, r.mode);
        switch (ch)
        {
        case PartyLootModeChange::Ok: res.result = (uint8_t)PartyResultCode::Ok; fx.lootChanged = parties.PartyOf(actor); break;
        case PartyLootModeChange::Unchanged: res.result = (uint8_t)PartyResultCode::Ok; break;
        case PartyLootModeChange::NotInParty: res.result = (uint8_t)PartyResultCode::NotMember; break;
        case PartyLootModeChange::StaleParty: res.result = (uint8_t)PartyResultCode::PartyMismatch; break;
        case PartyLootModeChange::NotLeader: res.result = (uint8_t)PartyResultCode::NotLeader; break;
        case PartyLootModeChange::InvalidMode: res.result = (uint8_t)PartyResultCode::InvalidTarget; break;
        case PartyLootModeChange::CapReached: res.result = (uint8_t)PartyResultCode::CapReached; break;
        }
    }
    // Ground items in the AOI (all sessions, legacy and v1). itemAoi: ground items on the player cell grid. A session
    // gets an item's S2C_ItemDrop when the item is in its 3x3 cells (at the drop, at login, or when it walks in later:
    // the ground-item AOI enter), and its removal (S2C_ItemPickup) only if it still knows it. Ground-item AOI leave
    // (S2C_ItemLeave): when a seen item leaves the 3x3 view it is dropped from the seen set and
    // OnGroundItemsLeave is called (default: one S2C_ItemLeave per id); walking back re-sends its S2C_ItemDrop once.
    mmo::core::AoiGrid itemAoi{ (float)MAP_WIDTH, (float)MAP_HEIGHT, AOI_CELL };
    struct ItemView { std::unordered_set<uint32_t> seen; int cell = -1; uint64_t version = 0; };
    std::unordered_map<uint32_t, ItemView> itemViews;  // session -> ground items it was sent
    std::unordered_map<uint32_t, MotionPeer> motion;    // session -> Motion v1 state (opted-in sessions only)
    std::unordered_map<uint32_t, uint8_t> motionDir;    // player -> last direction (recorded while `motion` non-empty)
    // Snapshot interval > 1: player -> tick of its last applied move. A player that moved on any tick of the last
    // interval is reported as moving (state 1), so a mover does not flicker idle on send ticks it happened not to move.
    std::unordered_map<uint32_t, mmo::motion::ServerTick> motionLastMove;
    mmo::motion::TickCounter motionTick;
    mmo::motion::ServerClock motionClock{ 0 };
    mmo::motion::SnapshotBuilder snapshots;
    struct MotionPlayerEnt { bool present = false; mmo::motion::SnapshotBuilder::Prepared e{}; };
    std::unordered_map<uint32_t, MotionPlayerEnt> motionPlayerEnts;   // FlushMotion scratch (per tick, ids >= MotionDenseIds)
    static constexpr uint32_t MotionDenseIds = 1u << 16;              // player ids below this use the dense stamped table
    std::vector<MotionPlayerEnt> motionPlayerDense;                    // FlushMotion scratch: id -> entry, valid if stamp matches
    std::vector<uint64_t> motionPlayerStamp;
    uint64_t motionFlushStamp = 0;
    std::unordered_map<uint32_t, mmo::motion::SnapshotBuilder::Prepared> motionMonsterEnts; // FlushMotion scratch (per tick)
    std::vector<mmo::motion::SnapshotBuilder::Prepared> motionEnts;                  // FlushMotion scratch (per observer)
    std::vector<uint64_t> motionCellStamp;                            // FlushMotion scratch: monster-AOI cell -> flush stamp
    std::vector<std::vector<uint32_t>> motionCellMonsters;            // FlushMotion scratch: cell -> sorted near monster ids
    mmo::motion::SnapshotResult motionSnapResult;                     // FlushMotion scratch (parts buffers reused)
    // R-04 H3 shared encoding: observers with the same view group (player-AOI cell + monster-AOI cell, view verified
    // per observer) are served from one SharedFrame per tick; any mismatch falls back to the per-observer builder.
    struct MotionGroup { uint64_t stamp = 0; std::vector<mmo::core::EntityKey> raw; std::vector<mmo::motion::SnapshotBuilder::Prepared> ents; mmo::motion::SharedFrame frame; };
    std::unordered_map<uint64_t, MotionGroup> motionGroups;            // FlushMotion scratch (per tick, keyed by cells)
    std::vector<mmo::motion::SnapshotBuilder::Prepared> motionMonsterList; // FlushMotion scratch (per observer)
    std::vector<mmo::motion::SharedPart> motionSharedParts;           // FlushMotion scratch
    static constexpr bool motionSharedEncoding = true;
    // Monsters on the same cell grid as players, rebuilt per flush while any session is opted in: the monster part
    // of an opted-in observer's AOI (same map, same 3x3 cells). Legacy sessions never use it.
    mmo::core::AoiGrid monsterAoi{ (float)MAP_WIDTH, (float)MAP_HEIGHT, AOI_CELL };
    std::unordered_map<uint32_t, const MonsterEntity*> monsterById;  // per-flush scratch
    uint64_t motionSnapshotErrors = 0;
    bool IsMotion(uint32_t sid) const { return !motion.empty() && motion.count(sid) != 0; }
    struct Outbox { std::shared_ptr<NetworkSession> session; std::vector<char> bytes; bool chatPrefix = false; };
    std::unordered_map<uint32_t, Outbox> outbox;  // per-session frames batched during FlushWorldSync
    bool batching = false;
    using PendingNormalChat = mmo::core::DeferredChatFrames<NetworkSession>;
    PendingNormalChat pendingNormalChat;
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
    // SQLite deployment barrier held SHARED by a --gm-commands server (adopted from main). Declared BEFORE every
    // DB-owning member (persistence, saves, worldSvc, ...) so even plain destruction closes the DB first; the explicit
    // paths (AbortStartup, ShutdownGracefully) release it only after persistence/world are closed and joined.
    std::unique_ptr<mmo::deploy::FileDeployLock> deployLock;
    std::unique_ptr<mmo::persist::PersistenceService> persistence;
    mmo::persist::Ticket nextTicket = 1;
    std::unordered_map<mmo::persist::Ticket, PendingRequest> pending;      // ticket -> requesting session
    // R-31: invite accepts whose durable join is in flight (ticket -> the consumed invite). Closed 0 / Closed 3 is
    // sent from OnGuildReply, after the DB answered, never when the join is posted.
    std::unordered_map<mmo::persist::Ticket, mmo::core::guildinv::Invite> inviteJoinsInflight;
    std::unordered_set<uint32_t> busySessions;                              // one auth/select request per session
    std::unordered_map<int64_t, uint32_t> onlineAccounts;                   // accountDbId -> sessionId
    mmo::core::LocalLeaseTracker characterLeases;                           // online characters' local lease deadlines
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
    mmo::core::GuildAdminInflight guildAdminInflight;  // actor characters with a guild admin request in flight
    std::string dbPath;
    std::string DbForLog() const { return mmo::store::RedactConninfo(dbPath); }

    GameServer() : groundItems(MAX_ITEMS_PER_MAP, ITEM_DESPAWN_TIME_MS) {}

    static bool RefusedWhileReconciling(PacketType type) { return mmo::core::RefusedWhileReconciling(type); }

    // Refuses the connection: the reply already queued is given up to helloCloseDrainMs to leave (PumpHelloGate),
    // then the transport close. Every later frame of this connection is dropped unprocessed.
    void HelloRefuseAndClose(HelloState& hs)
    {
        hs.phase = HelloPhase::Closing;
        hs.deadlineMs = HelloNow() + helloCloseDrainMs;
    }
    void SendHelloResult(const std::shared_ptr<NetworkSession>& session, const S2C_HelloResult& r)
    {
        ClientReleaseRules::ResultBytes bytes{};
        if (ClientReleaseRules::EncodeResult(r, bytes))
            SendPacket(session, PacketType::S2C_HelloResult, bytes.data(), bytes.size());
    }
    // Returns true when the frame may continue to the normal OnReceive handling (connection Accepted).
    bool HelloGate(const std::shared_ptr<NetworkSession>& session, PacketType type, const char* payload, size_t size)
    {
        auto it = helloStates.find(session->sessionId);
        if (it == helloStates.end())
        {
            // No OnConnect seen for this instance: fail closed (fresh AwaitHello, never Accepted).
            HelloState fresh;
            fresh.deadlineMs = HelloNow() + helloDeadlineMs;
            fresh.session = session;
            it = helloStates.emplace(session->sessionId, fresh).first;
        }
        HelloState& hs = it->second;
        // Connection-instance identity: the entry belongs to exactly one NetworkSession object. A frame from any other
        // instance carrying the same session id (a delayed frame of an old connection, or a reused id before its
        // OnConnect) never sees this entry's state: it is dropped and that instance is closed.
        if (hs.session.lock().get() != session.get())
        {
            printf("[NETCLOSE] session %u reason=hello-stale-instance\n", session->sessionId);
            session->Disconnect();
            return false;
        }
        if (hs.phase == HelloPhase::Closing) return false;
        if (hs.phase == HelloPhase::Accepted)
        {
            if (type != PacketType::C2S_ClientHello) return true;
            SendError(session, 400, "Duplicate ClientHello");  // exactly one Hello per connection
            HelloRefuseAndClose(hs);
            return false;
        }
        // AwaitHello. The deadline is enforced at receipt too (same clock as PumpHelloGate): a frame arriving at or
        // after the deadline is a timeout, whatever it is.
        if (HelloNow() >= hs.deadlineMs)
        {
            SendError(session, 408, "ClientHello timeout");
            HelloRefuseAndClose(hs);
            return false;
        }
        if (type == PacketType::C2S_ClientHello)
        {
            C2S_ClientHello hello{};
            S2C_HelloResult r{ uint8_t(ClientHelloResultCode::Malformed), ClientReleaseRules::kReleaseProtocolVersion,
                               requiredClientBuild };
            bool devAccepted = false;
            if (ClientReleaseRules::DecodeHello(payload, size, hello))
            {
                r = ClientReleaseRules::ResultFor(hello, requiredClientBuild);
                // DevelopmentFeaturesV1: one extra EXACT tuple (protocol 1, build 3), only with the local profile on.
                // Never build >=; the production tuple and its result bytes are unchanged.
#ifndef RTTDISP_MUTANT_HELLO_BUILD_GE
                devAccepted = ClientReleaseRules::Valid(hello) &&
                    DevelopmentFeatureProfile::SessionAccepted(devProfile, DevelopmentFeatureProfile::kClientBuild,
                                                               hello.releaseProtocolVersion, hello.clientBuild);
#else
                devAccepted = ClientReleaseRules::Valid(hello) && devProfile != DevelopmentFeatureProfile::Profile::Disabled &&
                    hello.releaseProtocolVersion == DevelopmentFeatureProfile::kReleaseProtocolVersion &&
                    hello.clientBuild >= DevelopmentFeatureProfile::kClientBuild;
#endif
                // DevelopmentDungeonV1: one more EXACT tuple (protocol 1, build 4), only with that profile on.
                const bool dungeonAccepted = ClientReleaseRules::Valid(hello) &&
                    DungeonDevProfile::SessionAccepted(dungeonProfile, hello.releaseProtocolVersion, hello.clientBuild);
                if (dungeonAccepted) devAccepted = true;
                // DevelopmentTownV1: a town-ON realm accepts EXACTLY (protocol 1, build 5); every other valid tuple
                // (production build 2, dev 3, dungeon 4) gets UpdateRequired naming build 5.
                if (TownDevProfile::Enabled(townProfile) && ClientReleaseRules::Valid(hello))
                {
                    devAccepted = TownDevProfile::SessionAccepted(townProfile, hello.releaseProtocolVersion, hello.clientBuild) ||
                        TownAdvDevProfile::SessionAccepted(townAdvProfile, hello.releaseProtocolVersion, hello.clientBuild);
                    if (!devAccepted)
                        r = S2C_HelloResult{ uint8_t(ClientHelloResultCode::UpdateRequired),
                                             TownDevProfile::kReleaseProtocolVersion, TownDevProfile::kClientBuild };
                }
                if (edinburghOutskirtsEnabled && ClientReleaseRules::Valid(hello)) {
                    devAccepted = EdinburghOutskirtsProfile::SessionAccepted(
                        EdinburghOutskirtsProfile::Profile::DevelopmentEdinburghV1,EdinburghOutskirtsProfile::kClientBuild,
                        hello.releaseProtocolVersion,hello.clientBuild);
                    r = S2C_HelloResult{uint8_t(devAccepted ? ClientHelloResultCode::Ok : ClientHelloResultCode::UpdateRequired),
                        EdinburghOutskirtsProfile::kReleaseProtocolVersion,EdinburghOutskirtsProfile::kClientBuild};
                }
                if (devAccepted && r.result != uint8_t(ClientHelloResultCode::Ok))
                    r = S2C_HelloResult{ uint8_t(ClientHelloResultCode::Ok), ClientReleaseRules::kReleaseProtocolVersion,
                                         hello.clientBuild };
            }
            SendHelloResult(session, r);
            if (r.result == uint8_t(ClientHelloResultCode::Ok))
            {
                hs.phase = HelloPhase::Accepted;
                hs.acceptedClientBuild = hello.clientBuild;
                hs.acceptedProtocol = hello.releaseProtocolVersion;
                if (devAccepted) devStats.helloAccepted++;
            }
            else HelloRefuseAndClose(hs);
            return false;  // the Hello itself is never forwarded
        }
        if (type == PacketType::C2S_Heartbeat)
        {
            // Pre-Hello heartbeat: not acknowledged, no state touched; counted in the bounded pre-Hello budget.
            hs.frames++;
            hs.bytes += (uint32_t)(std::min)(size, (size_t)UINT32_MAX / 2) + (uint32_t)sizeof(PacketHeader);
            if (hs.frames > preHelloMaxFrames || hs.bytes > preHelloMaxBytes)
            {
                SendError(session, 429, "Too many frames before ClientHello");
                HelloRefuseAndClose(hs);
            }
            return false;
        }
        // Login/Register/transfer/capabilities/gameplay before the Hello: a legacy or out-of-order client.
        SendError(session, 426, "Update required");
        HelloRefuseAndClose(hs);
        return false;
    }
    template <typename S>
    static auto QueuedBytesImpl(const S& s, int) -> decltype((size_t)s.QueuedSendBytes()) { return (size_t)s.QueuedSendBytes(); }
    template <typename S>
    static size_t QueuedBytesImpl(const S&, long) { return 0; }
    // Pre-Hello deadline, and the drained close of refused connections (queue empty, or the drain bound elapsed).
    void PumpHelloGate(uint64_t now)
    {
        std::vector<std::shared_ptr<NetworkSession>> close;
        for (auto& kv : helloStates)
        {
            HelloState& hs = kv.second;
            auto session = hs.session.lock();
            if (!session || !session->IsLive()) continue;  // closing already; OnDisconnect erases the entry
            if (hs.phase == HelloPhase::AwaitHello && now >= hs.deadlineMs)
            {
                SendError(session, 408, "ClientHello timeout");
                HelloRefuseAndClose(hs);
                continue;  // drained on a later pump
            }
            if (hs.phase == HelloPhase::Closing && (QueuedBytesImpl(*session, 0) == 0 || now >= hs.deadlineMs))
                close.push_back(session);
        }
        for (auto& s : close) { printf("[NETCLOSE] session %u reason=hello-refused-drained\n", s->sessionId); s->Disconnect(); }
    }

    void OnConnect(std::shared_ptr<NetworkSession> session)
    {
        SessionGeneration(session->sessionId);  // fresh, never reused generation for this connection
        HelloState hs;
        hs.deadlineMs = HelloNow() + helloDeadlineMs;
        hs.session = session;
        helloStates[session->sessionId] = hs;  // a new connection instance always starts in AwaitHello
        if (verbose) printf("[CONNECT] Player connected: session %u\n", session->sessionId);
        if (verbose) printf("[CONNECT] Total players online: %zu\n", PlayerManager::GetInstance().GetPlayerCount() + 1);
    }

    void OnReceive(std::shared_ptr<NetworkSession> session, PacketType type, const char* payload, size_t size)
    {
        if (verbose) printf("[RECV] Session %u: PacketType=%u, size=%u\n", session->sessionId, (uint16_t)type, (uint32_t)size);
        if (!HelloGate(session, type, payload, size)) return;  // before ANY Login/Register/transfer/gameplay handling

        // DevelopmentFeaturesV1 (default off: unreachable, 55/59 keep the unknown-opcode path below). Ordered on the
        // game thread right after HelloGate and BEFORE the logged-in / characterCreated / portalFrozen guard, so a
        // coalesced Hello+55+Login declares capabilities before Login. Each handler re-checks its own authorization.
        // DevelopmentDungeonV1: C2S 55 from a session accepted with the exact dungeon tuple feeds the same central
        // latch (profileMatched = that tuple). Other sessions fall through to the DevelopmentFeaturesV1 / legacy path.
        if ((uint16_t)type == ClientFeatureCapabilities::kOpcode && DungeonSessionAccepted(session))
        {
            if (!OnFeatureCaps55(session->sessionId, true, payload, size)) { devStats.caps55Refused++; return; }
            devStats.caps55Routed++;
            return;
        }
        if (devProfile != DevelopmentFeatureProfile::Profile::Disabled)
        {
#ifndef RTTDISP_MUTANT_CAPS_AFTER_GUARDS
            if ((uint16_t)type == ClientFeatureCapabilities::kOpcode) { OnDevCaps55(session, payload, size); return; }
#endif
            if ((uint16_t)type == ServerProbeWire::kPongOpcode) { OnDevProbePong59(session, payload, size); return; }
        }

        // Login creates a session player; entering the world is a separate,
        // one-time transition. Gameplay is unavailable before both transitions.
        if (type != PacketType::C2S_Login && type != PacketType::C2S_Register &&
            type != PacketType::C2S_CreateCharacter && type != PacketType::C2S_Heartbeat &&
            type != PacketType::C2S_Logout && type != PacketType::C2S_PortalCapabilities &&
            type != PacketType::C2S_ClaimTransfer && type != PacketType::C2S_FinalizeTransfer)
        {
            const auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
            if (!player || !player->characterCreated) return;
            if (portalFrozen.count(session->sessionId)) return;  // in a portal transfer: no movement / actions / chat
#ifdef RTTDISP_MUTANT_CAPS_AFTER_GUARDS
            if (devProfile != DevelopmentFeatureProfile::Profile::Disabled &&
                (uint16_t)type == ClientFeatureCapabilities::kOpcode) { OnDevCaps55(session, payload, size); return; }
#endif
            if (RefusedWhileReconciling(type) && saves->IsHeld(player->characterDbId))
            {
                // The in-memory character is stale until the DB row is reloaded: anything touching items, economy or
                // combat rewards would be lost or duplicated by the reload. Movement and chat continue.
                SendError(session, 503, "Character is resynchronizing, try again");
                return;
            }
        }

        // Dungeon V1 (C2S 56/57/58): handled only when the catalog is enabled, the central caps55 latch allows
        // DungeonV1 and the profile admits the frame; otherwise false and the frame falls through exactly as before.
        if (DungeonDispatch(session, (uint16_t)type, payload, size)) return;
        // DevelopmentTownV1 (C2S 81..84): only from an exact (1,5) session with a created character; else the frame
        // falls through to the unknown-opcode path exactly as before.
        if (TownDispatch(session, (uint16_t)type, payload, size)) return;
        // lane server6: DevelopmentTownV2 (C2S 85..88) only from an exact (1,6) session; else falls through as before.
        if (TownAdvDispatch(session, (uint16_t)type, payload, size)) return;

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
        case PacketType::C2S_GuildKick:
            HandleGuildKick(session, payload, size);
            break;
        case PacketType::C2S_GuildSetRank:
            HandleGuildSetRank(session, payload, size);
            break;
        case PacketType::C2S_GuildTransferLeader:
            HandleGuildTransferLeader(session, payload, size);
            break;
        case PacketType::C2S_GuildChat:
            HandleGuildChat(session, payload, size);
            break;
        case PacketType::C2S_GuildCapabilities:
            HandleGuildCapabilities(session, payload, size);
            break;
        case PacketType::C2S_GuildInvite:
            HandleGuildInvite(session, payload, size);
            break;
        case PacketType::C2S_GuildInviteReply:
            HandleGuildInviteReply(session, payload, size);
            break;
        case PacketType::C2S_Leaderboard:
            HandleLeaderboard(session, payload, size);
            break;
        case PacketType::C2S_SocialCapabilities:
            HandleSocialCapabilities(session, payload, size);
            break;
        case PacketType::C2S_SocialReceipt:
            HandleSocialReceipt(session, payload, size);
            break;
        case PacketType::C2S_SocialPublish:
            HandleSocialPublish(session, payload, size);
            break;
        case PacketType::C2S_Heartbeat:
            HandleHeartbeat(session, payload, size);
            break;
        case PacketType::C2S_Logout:
            printf("[NETCLOSE] session %u reason=client-logout\n", session->sessionId);
            HandleLogout(session, payload, size);
            break;
        case PacketType::C2S_MotionCapabilities:
            HandleMotionCapabilities(session, payload, size);
            break;
        case PacketType::C2S_PartyCapabilities:
            HandlePartyCapabilities(session, payload, size);
            break;
        case PacketType::C2S_PartyRewardCapabilities:
            HandlePartyRewardCapabilities(session, payload, size);
            break;
        case PacketType::C2S_PartyInvite:
            HandlePartyRequest<C2S_PartyInvite>(session, type, PartyOperation::Invite, payload, size);
            break;
        case PacketType::C2S_PartyRespond:
            HandlePartyRequest<C2S_PartyRespond>(session, type, PartyOperation::Respond, payload, size);
            break;
        case PacketType::C2S_PartyLeave:
            HandlePartyRequest<C2S_PartyLeave>(session, type, PartyOperation::Leave, payload, size);
            break;
        case PacketType::C2S_PartyKick:
            HandlePartyRequest<C2S_PartyKick>(session, type, PartyOperation::Kick, payload, size);
            break;
        case PacketType::C2S_PartySync:
            HandlePartyRequest<C2S_PartySync>(session, type, PartyOperation::Sync, payload, size);
            break;
        case PacketType::C2S_PartyCreate:
            HandlePartyRequest<C2S_PartyCreate>(session, type, PartyOperation::Create, payload, size);
            break;
        case PacketType::C2S_PartyDelegate:
            HandlePartyRequest<C2S_PartyDelegate>(session, type, PartyOperation::Delegate, payload, size);
            break;
        case PacketType::C2S_PartyLootMode:
            HandlePartyRequest<C2S_PartyLootMode>(session, type, PartyOperation::LootMode, payload, size);
            break;
        case PacketType::C2S_MoveInput:
            HandleMoveInput(session, payload, size);
            break;
        case PacketType::C2S_ActionV1:
            HandleActionV1(session, payload, size);
            break;
        case PacketType::C2S_TimeSync:
            HandleTimeSync(session, payload, size);
            break;
        case PacketType::C2S_Respawn:
            if (size == 0) HandleRespawnRequest(session);  // empty body; anything else is ignored
            break;
        case PacketType::C2S_PortalCapabilities:
            HandlePortalCapabilities(session, payload, size);
            break;
        case PacketType::C2S_UsePortal:
            HandleUsePortal(session, payload, size);
            break;
        case PacketType::C2S_ClaimTransfer:
            HandleClaimTransfer(session, payload, size);
            break;
        case PacketType::C2S_FinalizeTransfer:
            HandleFinalizeTransfer(session, payload, size);
            break;
        default:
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
        DropPickupWaiter(session->sessionId);
        // Only this instance's entry: a stale disconnect never erases a newer connection's state.
        if (auto it = helloStates.find(session->sessionId);
            it != helloStates.end() && (it->second.session.expired() || it->second.session.lock().get() == session.get()))
            helloStates.erase(it);
        if (auto it = rewardFeedback.find(session->sessionId);
            it != rewardFeedback.end() && (it->second.session.expired() || it->second.session.lock().get() == session.get()))
            rewardFeedback.erase(it);
        if (auto it = dungeonConns.find(session->sessionId);
            it != dungeonConns.end() && (it->second.session.expired() || it->second.session.lock().get() == session.get()))
            DungeonContextRetire(session->sessionId);  // connection closed: context + its Pending observer retired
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
        FlushPendingChatFor(session);  // immediate traffic may not overtake earlier normal chat
        QueueOwned(*session, buffer);  // exact-size frame: its allocation moves to the transport (same bytes)
    }

    // Hands `bytes` to the session. A transport with QueueSend(std::vector<char>&&) takes the allocation (accepted:
    // `bytes` becomes empty; rejected: `bytes` is left intact and the transport requests the close itself, exactly as
    // the copying overload does); others (test fakes, older transports) get the copying QueueSend(data, size). The wire
    // bytes are identical either way. The transport charges a moved buffer by its capacity, so a buffer with much
    // more slack than payload is copied instead (the copy is charged by its exact size): the send budget a session can
    // reach never grows beyond what the copy path allowed by more than the slack bound below.
    template <typename S>
    static auto QueueOwnedImpl(S& s, std::vector<char>& bytes, int) -> decltype(s.QueueSend(std::move(bytes)), void())
    {
        if (bytes.capacity() - bytes.size() <= bytes.size() + 4096) s.QueueSend(std::move(bytes));
        else s.QueueSend(bytes.data(), bytes.size());
    }
    template <typename S>
    static void QueueOwnedImpl(S& s, std::vector<char>& bytes, long) { s.QueueSend(bytes.data(), bytes.size()); }
    template <typename S>
    static void QueueOwned(S& s, std::vector<char>& bytes) { QueueOwnedImpl(s, bytes, 0); }

    // H2: only normal chat is deferred. Every immediate transport path is a same-recipient barrier.
    void SendPendingChat(PendingNormalChat::Entry&& entry)
    {
        auto current = NetworkManager::GetInstance().GetSession(entry.session->sessionId);
        if (!current || current.get() != entry.session.get() || !current->IsLive()) return;
        std::vector<char> bytes;
        bytes.reserve(entry.bytes);
        for (const auto& frame : entry.frames) bytes.insert(bytes.end(), frame->begin(), frame->end());
        QueueOwned(*entry.session, bytes);
        metrics.Sends(1);
    }
    void FlushPendingChatFor(const std::shared_ptr<NetworkSession>& session)
    {
        // Nested immediate traffic must not pass chat already merged into the world outbox.
        // Keep the Outbox object itself alive: Motion/H3 may cache its address for this flush.
        if (session) {
            auto it = outbox.find(session->sessionId);
            if (it != outbox.end() && it->second.chatPrefix && it->second.session.get() == session.get()) {
                auto& box = it->second;
                if (!box.bytes.empty() && session->IsLive()) { QueueOwned(*session, box.bytes); metrics.Sends(1); }
                box.bytes.clear(); box.session.reset(); box.chatPrefix = false;
            }
        }
        pendingNormalChat.FlushFor(session, [&](PendingNormalChat::Entry&& entry) { SendPendingChat(std::move(entry)); });
    }
    void QueueNormalChat(const std::shared_ptr<NetworkSession>& session, const PendingNormalChat::Frame& frame)
    {
        if (!session) return;
        auto h = helloStates.find(session->sessionId);
        if (h == helloStates.end() || h->second.phase != HelloPhase::Accepted || h->second.session.lock().get() != session.get()) return;
        pendingNormalChat.Enqueue(session, frame, [&](PendingNormalChat::Entry&& entry) { SendPendingChat(std::move(entry)); });
    }
    void MergePendingChatIntoOutbox()
    {
        pendingNormalChat.FlushAll([&](PendingNormalChat::Entry&& entry) {
            auto current = NetworkManager::GetInstance().GetSession(entry.session->sessionId);
            if (!current || current.get() != entry.session.get() || !current->IsLive()) return;
            auto& box = outbox[entry.session->sessionId];
            if (!box.bytes.empty() && box.session.get() != entry.session.get()) {
                if (box.session && box.session->IsLive()) QueueOwned(*box.session, box.bytes);
                box.bytes.clear(); box.session.reset();
            }
            if (box.bytes.empty()) box.session = entry.session;
            box.chatPrefix = true;
            for (const auto& frame : entry.frames) box.bytes.insert(box.bytes.end(), frame->begin(), frame->end());
        });
    }

    // SendPacket without the temporary frame vector: while batching, the header and payload are appended straight
    // into the session's outbox (same bytes, same metrics). Used by the Motion v1 flush.
    // `box` (optional) is the caller's cached outbox[session->sessionId] for this flush.
    void SendFramed(const std::shared_ptr<NetworkSession>& session, PacketType type, const void* payload, size_t payloadSize,
                    Outbox** box = nullptr)
    {
        if (!batching) { SendPacket(session, type, payload, payloadSize); return; }
        PacketHeader header{};
        header.type = type;
        header.size = (uint32_t)payloadSize;
        metrics.Out(1, sizeof(PacketHeader) + payloadSize);
        Outbox* b = box ? *box : nullptr;
        if (!b) { b = &outbox[session->sessionId]; if (box) *box = b; }
        Outbox& out = *b;
        if (out.bytes.empty()) out.session = session;
        const char* h = reinterpret_cast<const char*>(&header);
        const char* p = static_cast<const char*>(payload);
        out.bytes.insert(out.bytes.end(), h, h + sizeof(PacketHeader));
        out.bytes.insert(out.bytes.end(), p, p + payloadSize);
    }

    // SendFramed for a shared-encoding part (R-04 H3): the per-observer header plus the frame's shared entity runs,
    // appended straight into the outbox (no intermediate part buffer). Same bytes as SendFramed of the joined body.
    void SendFramedShared(const std::shared_ptr<NetworkSession>& session, const mmo::motion::SharedPart& sp, Outbox** box)
    {
        const size_t body = sizeof(sp.header) + sp.an + sp.bn;
        if (!batching)
        {
            std::vector<char> joined(body);
            std::memcpy(joined.data(), &sp.header, sizeof(sp.header));
            if (sp.an) std::memcpy(joined.data() + sizeof(sp.header), sp.a, sp.an);
            if (sp.bn) std::memcpy(joined.data() + sizeof(sp.header) + sp.an, sp.b, sp.bn);
            SendPacket(session, PacketType::S2C_WorldSnapshot, joined.data(), joined.size());
            return;
        }
        PacketHeader header{};
        header.type = PacketType::S2C_WorldSnapshot;
        header.size = (uint32_t)body;
        metrics.Out(1, sizeof(PacketHeader) + body);
        Outbox* b = box ? *box : nullptr;
        if (!b) { b = &outbox[session->sessionId]; if (box) *box = b; }
        Outbox& out = *b;
        if (out.bytes.empty()) out.session = session;
        const size_t at = out.bytes.size();
        out.bytes.resize(at + sizeof(PacketHeader) + body);
        char* w = out.bytes.data() + at;
        std::memcpy(w, &header, sizeof(PacketHeader)); w += sizeof(PacketHeader);
        std::memcpy(w, &sp.header, sizeof(sp.header)); w += sizeof(sp.header);
        if (sp.an) { std::memcpy(w, sp.a, sp.an); w += sp.an; }
        if (sp.bn) std::memcpy(w, sp.b, sp.bn);
    }

    void FlushOutbox()
    {
        size_t sends = 0;
        for (auto& kv : outbox)
        {
            std::vector<char>& bytes = kv.second.bytes;
            if (!bytes.empty() && kv.second.session && kv.second.session->IsLive())
            {
                const size_t n = bytes.size();
                QueueOwned(*kv.second.session, bytes);  // counted as before, whether the transport accepted it or not
                sends++;
                // Moved out: pre-size for the next tick (one allocation, as the copy path made inside the transport).
                if (bytes.capacity() == 0) bytes.reserve(n);
            }
            bytes.clear();  // keep capacity across ticks (a rejected buffer is still intact here)
            kv.second.session.reset();
            kv.second.chatPrefix = false;
        }
        metrics.Sends(sends);
    }

    void BroadcastPacket(PacketType type, const void* payload, size_t payloadSize, uint32_t excludeId = 0, bool deferNormalChat = false)
    {
        std::vector<char> buffer(sizeof(PacketHeader) + payloadSize);
        PacketHeader* header = (PacketHeader*)buffer.data();
        header->type = type;
        header->size = (uint32_t)payloadSize;
        memcpy(buffer.data() + sizeof(PacketHeader), payload, payloadSize);
        // Normal chat is encoded once; recipients and their connection binding are frozen at dispatch.
        const PendingNormalChat::Frame shared = deferNormalChat && type == PacketType::S2C_ChatMessage
            ? std::make_shared<const std::vector<char>>(buffer) : nullptr;
        // Only Hello-accepted connections: a pre-Hello / refused connection never receives gameplay traffic.
        for (const auto& kv : helloStates)
            if (kv.first != excludeId && kv.second.phase == HelloPhase::Accepted) {
                auto to = NetworkManager::GetInstance().GetSession(kv.first);
                if (shared) QueueNormalChat(to, shared);
                else { FlushPendingChatFor(to); NetworkManager::GetInstance().SendTo(kv.first, buffer.data(), buffer.size()); }
            }
        size_t receivers = PlayerManager::GetInstance().GetPlayerCount();  // estimate: logged-in sessions
        if (excludeId && receivers) receivers--;
        metrics.Out(receivers, receivers * buffer.size());
    }

    // Recipient walk of SendToSubjectAndObservers: the live subject session, then its live AOI observers (GM /hide aware).
    template <typename Fn>
    void ForEachSubjectRecipient(uint32_t subjectId, Fn&& fn)
    {
        auto& net = NetworkManager::GetInstance();
        if (auto self = net.GetSession(subjectId); self && self->IsLive()) fn(self, subjectId);
        const auto subjectKey = mmo::core::MakeKey(mmo::core::EntityKind::Player, subjectId);
        const auto* view = interest.ViewOf(subjectKey);
        // GM /hide: views are no longer symmetric. A hidden subject's view lists players that must not see it, and a
        // hidden GM that sees the subject is missing from the subject's view. Nothing changes while nobody hides.
        const bool hiding = !gmHiddenSessions.empty();
        if (view)
            for (auto k : *view)
            {
                if (mmo::core::KindOf(k) != mmo::core::EntityKind::Player) continue;
                if (hiding && !GmVisibleTo(mmo::core::IdOf(k), subjectKey)) continue;
                auto to = net.GetSession(mmo::core::IdOf(k));
                if (!to || !to->IsLive()) continue;
                fn(to, mmo::core::IdOf(k));
            }
        if (hiding)
            for (uint32_t h : gmHiddenSessions)
            {
                if (h == subjectId) continue;
                const auto hk = mmo::core::MakeKey(mmo::core::EntityKind::Player, h);
                if (view && std::binary_search(view->begin(), view->end(), hk)) continue;  // already sent above
                const auto* hv = interest.ViewOf(hk);
                if (!hv || !std::binary_search(hv->begin(), hv->end(), subjectKey)) continue;
                auto to = net.GetSession(h);
                if (to && to->IsLive()) fn(to, h);
            }
    }

    // S2C 1049 HitEvent (hitevent lane, 2026-12-30): floating damage label, a pure presentation event. Recipients: the
    // involved players and their current party members among the combat fan-out of `subjectId`, and only sessions with Build2 payload widths
    // (accepted Build2 or the exact dev3 tuple; never Build1). Zero damage / an invalid event emits nothing. Droppable:
    // skipped when the recipient's send queue is already half full, so a label can never trip the queue cap (close).
    static constexpr size_t kHitEventDropQueuedBytes = NetworkPolicy::MaxQueuedSendBytes / 2;
    void EmitHitEvent(uint32_t subjectId, uint32_t attackerId, HitEntityKind attackerKind, uint32_t targetId,
                      HitEntityKind targetKind, int32_t damage, bool isCritical, bool isSkill)
    {
        if (damage <= 0) return;
        S2C_HitEvent ev{};
        ev.attackerId = attackerId;
        ev.attackerKind = (uint8_t)attackerKind;
        ev.targetId = targetId;
        ev.targetKind = (uint8_t)targetKind;
        ev.damage = damage;
        ev.flags = (uint8_t)((isCritical ? HitEventRules::Critical : 0) | (isSkill ? HitEventRules::Skill : 0));
        if (!HitEventRules::Valid(ev)) return;
        char frame[sizeof(PacketHeader) + sizeof(S2C_HitEvent)];
        PacketHeader header{};
        header.type = PacketType::S2C_HitEvent;
        header.size = (uint32_t)sizeof(S2C_HitEvent);
        std::memcpy(frame, &header, sizeof(header));
        std::memcpy(frame + sizeof(header), &ev, sizeof(ev));
        // hitparty (user rule 2026-12-30): a damage label is private to the players involved (attacker / target
        // player) and their CURRENT party members (PartyCore, authoritative) among the subject's AOI observers.
        // fxobs (Codex contract 2026-12-30): other AOI observers get a Skill hit ONLY, as a visual-only copy:
        // damage 0, flags limited to Critical|Skill, same 15-byte layout. Basic hits: nothing. 1049 carries no HP.
        S2C_HitEvent visual = ev;
#ifndef HITEVENT_MUTANT_STRANGER_REAL_DAMAGE
        visual.damage = 0;
#endif
        visual.flags = (uint8_t)(ev.flags & (HitEventRules::Critical | HitEventRules::Skill));
        char visualFrame[sizeof(frame)];
        std::memcpy(visualFrame, &header, sizeof(header));
        std::memcpy(visualFrame + sizeof(header), &visual, sizeof(visual));
        uint32_t involved[2] = { attackerKind == HitEntityKind::Player ? attackerId : 0u,
                                 targetKind == HitEntityKind::Player ? targetId : 0u };
        uint32_t partyIds[2] = { 0, 0 };
        for (int i = 0; i < 2; ++i)
            if (involved[i])
                if (const PlayerEntity* ip = PlayerManager::GetInstance().GetPlayer(involved[i]); ip && ip->characterDbId > 0)
                    partyIds[i] = parties.PartyOf(ip->characterDbId);
        auto allowed = [&](uint32_t id) {
#ifdef HITEVENT_MUTANT_ALL_OBSERVERS
            (void)id;
            return true;  // mutant: every AOI observer gets the label (tests must FAIL)
#else
            if (id == involved[0] || id == involved[1]) return true;
            if (!partyIds[0] && !partyIds[1]) return false;
            const PlayerEntity* op = PlayerManager::GetInstance().GetPlayer(id);
            if (!op || op->characterDbId <= 0) return false;
            const auto opParty = parties.PartyOf(op->characterDbId);
            return opParty != 0 && (opParty == partyIds[0] || opParty == partyIds[1]);
#endif
        };
        size_t receivers = 0;
        ForEachSubjectRecipient(subjectId, [&](const std::shared_ptr<NetworkSession>& to, uint32_t id) {
            const bool privateDamage = allowed(id);
            if (!privateDamage && !isSkill) return;  // strangers: Skill visuals only
#ifndef HITEVENT_MUTANT_SEND_BUILD1
            if (!UsesBuild2PayloadWidths(id)) return;  // never to Build1
#else
            (void)id;  // mutant: Build1 sessions get 1049 too (tests must FAIL)
#endif
            if (QueuedBytesImpl(*to, 0) > kHitEventDropQueuedBytes) { ++hitEventDrops; return; }
            FlushPendingChatFor(to);
            to->QueueSend(privateDamage ? frame : visualFrame, sizeof(frame));
            ++receivers;
        });
        metrics.Out(receivers, receivers * sizeof(frame));
    }
    uint64_t hitEventDrops = 0;  // presentation labels skipped under send backpressure

    // ---------------- Combat fan-out (AOI) ----------------
    // Combat packets go to the subject player and the players that see it (its AOI view as of the last world-sync
    // tick), never to the whole server. Views are symmetric (same grid, same radius, all recomputed in one Tick), so
    // every observer listed in ViewOf(subject) has already received the subject's PlayerEnter in an earlier flush:
    // a client never gets combat for a player it has not seen enter. Monsters are not in the AOI; every client gets
    // all monster spawns at login / respawn (global), so the target is always known. Sent directly (not via the
    // world-sync outbox) so the order against other immediate packets of the same tick (e.g. MonsterDie) is kept.
    // Optional v1 frame (v1Payload != nullptr): Motion v1 recipients get it instead of the legacy frame.
    void SendToSubjectAndObservers(uint32_t subjectId, PacketType type, const void* payload, size_t payloadSize,
                                   PacketType v1Type = PacketType::C2S_Heartbeat, const void* v1Payload = nullptr, size_t v1Size = 0,
                                   bool deferNormalChat = false)
    {
        auto frame = [](PacketType t, const void* body, size_t n) {
            std::vector<char> buffer(sizeof(PacketHeader) + n);
            PacketHeader* header = (PacketHeader*)buffer.data();
            header->type = t;
            header->size = (uint32_t)n;
            memcpy(buffer.data() + sizeof(PacketHeader), body, n);
            return buffer;
        };
        const std::vector<char> buffer = frame(type, payload, payloadSize);
        const bool split = v1Payload != nullptr && !motion.empty();
        const std::vector<char> v1Buffer = split ? frame(v1Type, v1Payload, v1Size) : std::vector<char>();
        size_t receivers = 0, bytes = 0;
        const PendingNormalChat::Frame shared = deferNormalChat && type == PacketType::S2C_ChatMessage && !v1Payload
            ? std::make_shared<const std::vector<char>>(buffer) : nullptr;
        auto send = [&](const std::shared_ptr<NetworkSession>& to, uint32_t id) {
            const std::vector<char>& b = split && motion.count(id) ? v1Buffer : buffer;
            if (shared) QueueNormalChat(to, shared);
            else { FlushPendingChatFor(to); to->QueueSend(b.data(), b.size()); }
            receivers++;
            bytes += b.size();
        };
        ForEachSubjectRecipient(subjectId, send);
        metrics.Out(receivers, bytes);
    }

    static S2C_PlayerUpdate MakePlayerUpdate(uint32_t playerId, const PlayerEntity& p)
    {
        S2C_PlayerUpdate u{};
        u.playerId = playerId;
        u.level = p.level;
        u.hp = p.hp;
        u.maxHp = p.currentStats.maxHp;
        u.mp = p.mp;
        u.maxMp = p.currentStats.maxMp;
        u.attack = p.currentStats.attack;
        u.defense = p.currentStats.defense;
        return u;
    }
    // Fields other players display (hp bar, level, stats). MP is the owner's own resource.
    static bool SamePublicStats(const S2C_PlayerUpdate& a, const S2C_PlayerUpdate& b)
    {
        return a.level == b.level && a.hp == b.hp && a.maxHp == b.maxHp && a.attack == b.attack && a.defense == b.defense;
    }
    static bool SameStats(const S2C_PlayerUpdate& a, const S2C_PlayerUpdate& b)
    {
        return SamePublicStats(a, b) && a.mp == b.mp && a.maxMp == b.maxMp;
    }
    struct SentStats { S2C_PlayerUpdate self{}, pub{}; bool hasSelf = false, hasPub = false; };
    std::unordered_map<uint32_t, SentStats> sentStats;  // session -> last PlayerUpdate sent (owner / observers)

    // Always sends the owner its full stats (login / reload snapshot) and records them as sent.
    void SendPlayerUpdateSnapshot(const std::shared_ptr<NetworkSession>& session, const PlayerEntity& p)
    {
        const S2C_PlayerUpdate u = MakePlayerUpdate(session->sessionId, p);
        SendPacket(session, PacketType::S2C_PlayerUpdate, &u, sizeof(u));
        auto& s = sentStats[session->sessionId];
        s.self = u;
        s.hasSelf = true;
        hpTracker.MarkSent(session->sessionId, p.vitals);
    }

    // PlayerUpdate only on change: the owner when any field changed since its last one; the owner and its AOI
    // observers when a public field (hp/level/stats) changed since the observers' last one. MP-only -> owner only.
    void SendPlayerUpdateIfChanged(const std::shared_ptr<NetworkSession>& session, const PlayerEntity& p)
    {
        const uint32_t id = session->sessionId;
        const S2C_PlayerUpdate u = MakePlayerUpdate(id, p);
        auto& s = sentStats[id];
        const bool selfChanged = !s.hasSelf || !SameStats(s.self, u);
        const bool pubChanged = !s.hasPub || !SamePublicStats(s.pub, u);
        if (pubChanged)
        {
            SendToSubjectAndObservers(id, PacketType::S2C_PlayerUpdate, &u, sizeof(u));  // includes the owner
            s.pub = u;
            s.hasPub = true;
        }
        else if (selfChanged)
        {
            SendPacket(session, PacketType::S2C_PlayerUpdate, &u, sizeof(u));
        }
        s.self = u;
        s.hasSelf = true;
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
        if (PlayerManager::GetInstance().GetPlayer(session->sessionId) || busySessions.count(session->sessionId) ||
            TransferAdmissionLive(session->sessionId))  // a ticket admission owns this session until it ends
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
            return;
        }
        SetAuthWait(*session, true);  // lane loginpool: the server's KDF queue does not count against the login deadline
    }

    void HandleRegister(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        const C2S_Register* reg = (const C2S_Register*)data;
        if (busySessions.count(session->sessionId) || TransferAdmissionLive(session->sessionId))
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
            return;
        }
        SetAuthWait(*session, true);  // lane loginpool: the server's KDF queue does not count against the login deadline
    }

    // Lane loginpool (R-66): pauses the transport's login deadline while this session waits for the server's own
    // password KDF (Login / Register posted, reply pending). Transports without SetAuthWait (the Legacy one, test
    // fakes) keep the old unpaused deadline.
    template <typename S>
    static auto SetAuthWaitImpl(S& s, bool waiting, int) -> decltype(s.SetAuthWait(waiting), void()) { s.SetAuthWait(waiting); }
    template <typename S>
    static void SetAuthWaitImpl(S&, bool, long) {}
    template <typename S>
    static void SetAuthWait(S& s, bool waiting) { SetAuthWaitImpl(s, waiting, 0); }

    void HandleCreateCharacter(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        const C2S_CreateCharacter* create = (const C2S_CreateCharacter*)data;
        auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        if (!player || player->characterCreated || player->accountDbId == 0 || busySessions.count(session->sessionId) ||
            create->name[0] == '\0' || !SniperCreateAllowed(session, create->characterClass))
            return;
        if (TransferSlotHolding(player->accountDbId, 0))
        {
            // A same-node select would reuse (Keep) the claimed lease epoch and invalidate the ticket.
            SendError(session, 409, "Account already online");
            return;
        }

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
            // Op ids exhausted: the write was refused (nothing written) and no fenced write can succeed any more.
            if (rep.error == mmo::persist::Error::OpIdsExhausted)
                FailStopWorld("persistence CharacterOp ids exhausted");
            if (rep.kind == mmo::persist::Reply::Kind::LookupCharacterByName ||
                rep.kind == mmo::persist::Reply::Kind::LookupCharacterNames)
            {
                OnSocialLookupReply(rep);
                continue;
            }
            if (rep.kind == mmo::persist::Reply::Kind::IssueTransferTicket)
            {
                OnPortalIssueReply(rep);  // wipes rep.transferSecret
                continue;
            }
            if (rep.kind == mmo::persist::Reply::Kind::ClaimTransferTicket ||
                rep.kind == mmo::persist::Reply::Kind::FinalizeTransferClaim)
            {
                OnTransferAdmissionReply(rep);
                continue;
            }
            if (rep.kind == mmo::persist::Reply::Kind::LeaseLost)
            {
                OnCharacterLeaseLost(rep.character.id, rep.error);
                continue;
            }
            if (rep.kind == mmo::persist::Reply::Kind::Release)
            {
                if (rep.error != mmo::persist::Error::Ok)
                    printf("[LEASE] release of character %lld: %s (expires by TTL)\n", (long long)rep.character.id, mmo::persist::ToString(rep.error));
                continue;
            }
            if (rep.kind == mmo::persist::Reply::Kind::Save)
            {
                saves->OnSaveReply(rep, mmo::platform::NowMs());
                if (rep.error == mmo::persist::Error::Ok) TownOutboxAcked(rep.character.id, rep.character.townDeliveredOps);
                continue;
            }
            if (rep.kind == mmo::persist::Reply::Kind::Reload && transferRpc.count(rep.ticket))
            {
                OnTransferAdmissionReply(rep);  // pre-entry read of a finalized transfer (stale reloads use ticket 0)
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
                rep.kind == mmo::persist::Reply::Kind::GuildLeave || rep.kind == mmo::persist::Reply::Kind::GuildSetRank ||
                rep.kind == mmo::persist::Reply::Kind::GuildTransferLeader || rep.kind == mmo::persist::Reply::Kind::GuildKick)
            {
                if (rep.kind == mmo::persist::Reply::Kind::GuildSetRank || rep.kind == mmo::persist::Reply::Kind::GuildTransferLeader ||
                    rep.kind == mmo::persist::Reply::Kind::GuildKick)
                    guildAdminInflight.End(rep.character.id);
                // Lease lost on the fenced GuildCreate: drop snapshots first, so EndFence posts nothing.
                if (mmo::core::IsLeaseLoss(rep.error)) OnCharacterLeaseLost(rep.character.id, rep.error);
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
            if (session && (rep.kind == mmo::persist::Reply::Kind::Login || rep.kind == mmo::persist::Reply::Kind::Register))
                SetAuthWait(*session, false);  // lane loginpool: the server's KDF is done, the login deadline resumes
            if (!session || NetworkManager::GetInstance().GetSession(req.sessionId) != session ||
                !session->IsLive())
            {
                printf("[PERSIST] Dropping reply for closed session %u\n", req.sessionId);
                if (rep.kind == mmo::persist::Reply::Kind::SelectOrCreate && rep.error == mmo::persist::Error::Ok)
                    saves->ReleaseWhenSaved(rep.character.id, rep.account);  // nobody plays it: free the lease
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
        if (saves->AccountHasUnsafeSave(rep.account) || PortalIssuePendingForAccount(rep.account))
        {
            printf("[LOGIN] Session %u: DEFERRED account %lld has an unsaved previous session\n", req.sessionId, (long long)rep.account);
            SendLoginResult(session, PacketType::S2C_LoginResult, false, "Saving previous session, try again shortly");
            return;
        }
        if (onlineAccounts.count(rep.account) || PlayerManager::GetInstance().GetPlayer(req.sessionId) ||
            TransferSlotHolding(rep.account, 0))  // reserved by a map-transfer admission on this node
        {
            printf("[LOGIN] Session %u: FAILED account %lld already online\n", req.sessionId, (long long)rep.account);
            SendLoginResult(session, PacketType::S2C_LoginResult, false, "Account already online");
            return;
        }
        GmForgetSession(req.sessionId);  // a reused session id never inherits GM state
        PlayerEntity* player = PlayerManager::GetInstance().CreatePlayer(req.sessionId, req.sessionId);
        player->accountDbId = rep.account;
        // Permission is keyed by the authenticated permanent account id only (gm_accounts, read with the login).
        player->gmLevel = (uint8_t)((rep.gmLevel >= 1 && rep.gmLevel <= mmo::persist::kMaxGmLevel) ? rep.gmLevel : 0);
        mmo::platform::CopyStr(player->name, req.username);
        onlineAccounts[rep.account] = req.sessionId;
        session->MarkAuthenticated();
        printf("[LOGIN] Session %u: SUCCESS account=%lld\n", req.sessionId, (long long)rep.account);
        SendLoginResult(session, PacketType::S2C_LoginResult, true, "Login successful");
    }

    // ---------------- Stale snapshot reconciliation ----------------
    // A save refused as StaleSnapshot means the DB committed a grant (WorldStore kill/pickup) after the snapshot was
    // taken. The DB row is authoritative: reload it, never retry or overwrite with the stale in-memory state.

    // ---------------- Character leases ----------------
    // A lost lease (taken over / expired / revoked) is final: snapshots dropped, the character is disconnected
    // without a save (DisconnectLostLeases) and the new owner's DB row stands.
    void OnCharacterLeaseLost(int64_t characterDbId, mmo::persist::Error why)
    {
        int64_t accountId = 0;
        uint32_t sid = 0;
        if (PlayerEntity* p = FindOnlineCharacter(characterDbId, sid)) accountId = p->accountDbId;
        printf("[LEASE] LOST character %lld: %s\n", (long long)characterDbId, mmo::persist::ToString(why));
        partyLeaseLostAt.emplace(characterDbId, PartyNowMs());  // first loss wins: grace origin (R-39 Phase 0)
        EndSocialForCharacter(characterDbId);  // no delivery to / publish from a character this process lost
        saves->OnLeaseLost(characterDbId, accountId);
    }

    // Local lease deadline (see CharacterLease.h): independent of the persistence worker. A character past its
    // deadline is frozen now (SaveCoordinator refuses its saves, never written as owner) and disconnected with 410
    // by DisconnectLostLeases; the worker is told to stop renewing it.
    void CheckCharacterLeaseDeadlines()
    {
        std::vector<int64_t> online;
        PlayerManager::GetInstance().ForEachPlayer([&](uint32_t sid, PlayerEntity& p) {
            if (p.characterCreated && p.characterDbId != 0 && characterLeases.Tracks(p.characterDbId) &&
                !portalCommitted.count(sid))  // lease released by the issue transaction
                online.push_back(p.characterDbId);
        });
        auto lookup = [this](int64_t id, mmo::core::LeaseDeadline& d) {
            if (persistence->LeaseDeadlineOf(id, d)) return true;
            // Portal issue in flight: the worker drops the lease right after the (possibly committed) transaction,
            // before its reply is drained. Until the reply decides, the deadline taken at the post stands.
            auto run = portalRuns.find(id);
            if (run != portalRuns.end() && run->second.issuing) { d = run->second.deadlineAtIssue; return true; }
            return false;
        };
        for (int64_t id : characterLeases.Poll(online, lookup, std::chrono::steady_clock::now()))
        {
            persistence->AbandonLease(id, characterLeases.EpochOf(id));
            printf("[LEASE] character %lld passed its local lease deadline: frozen\n", (long long)id);
            OnCharacterLeaseLost(id, mmo::persist::Error::LeaseExpired);
        }
    }

    void DisconnectLostLeases()
    {
        for (int64_t id : saves->TakeLeaseLost())
        {
            reloads.erase(id);
            FinishReconcile(id);  // ends a stale hold / unknown-outcome fence; nothing stale is written
            uint32_t sid = 0;
            const bool online = FindOnlineCharacter(id, sid) != nullptr;
            if (mmo::core::PlanLeaseLost(online) != mmo::core::LeaseLostAction::Disconnect) continue;
            printf("[LEASE] character %lld lost its lease: disconnecting session %u without saving\n", (long long)id, sid);
            if (auto session = NetworkManager::GetInstance().GetSession(sid))
            {
                SendError(session, 410, "character is online on another server");
                HandleLogout(session, nullptr, 0);  // save is dropped (lease lost); player removed: no more commands
            }
            else if (PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(sid))
            {
                if (p->accountDbId != 0) onlineAccounts.erase(p->accountDbId);
                lastSaved.erase(sid);
                sentStats.erase(sid);
                hpTracker.Forget(sid);
                itemViews.erase(sid);
                ForgetMotion(sid);
                ForgetPortalSession(sid);
                partyPeers.erase(sid);
                PartyGoOffline(p->characterDbId);  // R-39 Phase 0: kept for the offline grace
                PlayerManager::GetInstance().RemovePlayer(sid);  // session already gone: just drop the player
            }
        }
    }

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
        RevalidateGuildInvites();  // guild invite v1: the authoritative membership may invalidate pending invites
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
        if (saves->IsLeaseLost(id))
        {
            // This process no longer owns the character: never apply the row or save (DisconnectLostLeases runs).
            reloads.erase(it);
            FinishReconcile(id);
            return;
        }
        mmo::persist::CharacterRecord rec = rep.character;
        if (mmo::core::ReloadApplicable(rep))  // a guild read failure (guildError) is a failed reload: retry
        {
            // Live position and transient combat state stay from memory; everything else comes from the DB row.
            const float x = player->x, y = player->y;
            const int32_t hp = player->hp, mp = player->mp;
            const mmo::core::vitals::Vitals liveVitals = player->vitals;  // dead stays dead, deathMs kept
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
                TownOutboxReplay(*player);  // lane outbox: the DB row lacks every undelivered town delivery
                player->x = x;
                player->y = y;
                player->vitals = liveVitals;  // in-memory hp/mp (may be 0: a dead player stays dead)
                mmo::core::vitals::SetMax(player->vitals, player->currentStats.maxHp, player->currentStats.maxMp);
                MirrorVitals(*player);
                reloads.erase(it);
                FinishReconcile(id);
                SendReconciledState(session, *player);
                ApplyReloadedGuild(session, *player, rep);
                SaveCharacter(sessionId, *player);  // fresh snapshot carrying the DB dataVersion
                printf("[RECONCILE] character %lld '%s' reloaded from DB: level=%u exp=%llu gold=%u dataVersion=%lld\n",
                    (long long)id, player->name, player->level, (unsigned long long)player->exp, player->gold, (long long)player->dataVersion);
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
        SendPlayerUpdateSnapshot(session, player);
        SendExpUpdate(session);
        for (int i = 0; i < MAX_INVENTORY_SLOTS; i++) SendInventorySlot(session, player, i);  // empty slots clear
        for (int i = 0; i < MAX_EQUIP_SLOTS; i++)
        {
            S2C_EquipUpdate eq{};
            eq.playerId = session->sessionId;
            eq.slotIndex = (uint8_t)i;
            eq.itemId = player.equipment[i].itemId;
            ItemData itemData;
            if (eq.itemId != 0 && LookupItemInfo(eq.itemId, itemData))
                mmo::platform::CopyStr(eq.itemName, itemData.name);
            SendPacket(session, PacketType::S2C_EquipUpdate, &eq, sizeof(eq));
        }
    }

    void CompleteSelectOrCreate(const std::shared_ptr<NetworkSession>& session, const mmo::persist::Reply& rep)
    {
        auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        if (!player || player->characterCreated || player->accountDbId != rep.account)
        {
            if (rep.error == mmo::persist::Error::Ok)
            {
                saves->OnLeaseAcquired(rep.character.id);  // the lease just acquired is live: clear any old lost_ mark
                saves->ReleaseWhenSaved(rep.character.id, rep.account);  // unused lease
            }
            return;
        }
        if (rep.error == mmo::persist::Error::Ok)
            if (TransferSlot* ts = TransferSlotHolding(0, rep.character.id))
            {
                // Race: this select's Acquire committed while a transfer claim of the same character was live (Keep
                // on the same node/boot: same epoch, ticket invalidated). The select owns the lease now: the slot
                // must never release it, and its admission ends.
                ts->leaseHeld = false;
                ts->adm.Abort(mmo::core::transfer::Reason::LeaseLost);
                printf("[TRANSFER] session %u: claimed character %lld selected normally meanwhile: admission ended\n",
                    ts->sessionId, (long long)rep.character.id);
                if (auto other = ts->session.lock(); other && other->IsLive())
                {
                    SendTransferResult(other, TransferStatus::Refused, ts->attemptId, nullptr, 0);
                    CloseTransferSession(other);  // `ts` may be gone after this
                }
            }
        if (rep.error != mmo::persist::Error::Ok)
        {
            printf("[CREATE_CHAR] Session %u: FAILED %s\n", session->sessionId, mmo::persist::ToString(rep.error));
            SendError(session, 409, mmo::core::SelectErrorMessage(rep.error));  // LeaseHeld: online on another server
            return;
        }
        // WrongMap: an existing character durably placed on another map must not enter this one (otherwise the next
        // save would silently move it here). mapId 0 = unassigned legacy row; a just-created row is placed here.
        if (!rep.created && rep.character.mapId != 0 && (uint32_t)rep.character.mapId != mapContext.mapId)
        {
            printf("[CREATE_CHAR] Session %u: REFUSED character %lld is on map %d, this server is map %u\n",
                session->sessionId, (long long)rep.character.id, (int)rep.character.mapId, mapContext.mapId);
            SendWrongMapHint(session, (uint32_t)rep.character.mapId);  // authorized owner only; before the 421
            SendError(session, 421, "Character is on another map");
            saves->OnLeaseAcquired(rep.character.id);  // live lease: clear any old lost_ mark so the release happens
            saves->ReleaseWhenSaved(rep.character.id, rep.account);  // unused lease: free it at once
            return;
        }
        saves->OnLeaseAcquired(rep.character.id);  // this process owns the character again
        if (rep.leaseEpoch != 0) characterLeases.OnAcquired(rep.character.id, rep.leaseEpoch);  // new session
        if (!ApplyRecord(*player, rep.character, rep.created))
        {
            printf("[CREATE_CHAR] Session %u: FAILED stored character %lld is invalid\n", session->sessionId, (long long)rep.character.id);
            SendError(session, 500, "Stored character data is invalid");
            saves->ReleaseWhenSaved(rep.character.id, rep.account);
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
        BeginSocialSession(session->sessionId, *player, rep.leaseEpoch);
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
        r.exp = ExpToRecord(p.exp);  // Legacy: v15 DB value, unchanged; Exp16: checked uint64 -> int64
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
        const auto marks = townOutboxMarks.find(p.characterDbId);  // lane outbox: deliveries this snapshot contains
        if (marks != townOutboxMarks.end()) r.townDeliveredOps = marks->second;
        return r;
    }

    static bool SameRecord(const mmo::persist::CharacterRecord& a, const mmo::persist::CharacterRecord& b)
    {
        return a.id == b.id && a.level == b.level && a.exp == b.exp && a.hp == b.hp && a.mp == b.mp &&
            a.gold == b.gold && a.mapId == b.mapId && a.x == b.x && a.y == b.y &&
            a.inventory == b.inventory && a.equipment == b.equipment && a.dataVersion == b.dataVersion;
    }

    // Schema16 E1: in-memory EXP -> signed DB value. Legacy: the unchanged v15 check. Exp16: 0..INT64_MAX, checked
    // (a value above INT64_MAX is a broken invariant: fail loudly, never truncate).
    int64_t ExpToRecord(uint64_t exp) const
    {
        if (expProfile != mmo::store::ExperienceProfile::Exp16) return mmo::exp64::CheckedV15ExpToI64(exp, "MakeRecord");
        int64_t v = 0;
        if (!mmo::core::exp16::ExpToDb(exp, v)) mmo::exp64::ExpNarrowFailure(exp, "MakeRecord.exp16");
        return v;
    }
    // Schema16 E1: stored EXP/level domain of the profile (Legacy unchanged: level 1..65535, exp 0..UINT32_MAX;
    // Exp16: level 1..1000, exp 0..INT64_MAX).
    bool RecordProgressInDomain(const mmo::persist::CharacterRecord& r) const
    {
        if (expProfile == mmo::store::ExperienceProfile::Exp16)
            return r.level >= 1 && r.level <= mmo::core::exp16::kMaxLevel && r.exp >= 0;
        return r.level >= 1 && r.level <= 65535 && r.exp >= 0 && (uint64_t)r.exp <= mmo::exp64::kV15ExpCap;
    }
    // Required EXP of the player's level in this profile (Legacy: the legacy curve; Exp16: curve 16).
    uint64_t RequiredExpOf(const PlayerEntity& p) const
    {
        return expProfile == mmo::store::ExperienceProfile::Exp16 ? mmo::core::exp16::RequiredExp(p.level) : p.GetRequiredExp();
    }

    // Rejects out-of-range stored data instead of loading it.
    bool ApplyRecord(PlayerEntity& p, const mmo::persist::CharacterRecord& r, bool created)
    {
        if (r.classId < 0 || !CharacterClassMetadata::SupportsClass((uint32_t)r.classId, TownDevProfile::Enabled(townProfile)) ||
            !RecordProgressInDomain(r) ||
            r.gold < 0 || r.gold > (int64_t)UINT32_MAX)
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
        p.exp = (uint64_t)r.exp;  // validated above (RecordProgressInDomain): non-negative, within the profile
        p.gold = (uint32_t)r.gold;
        for (int i = 0; i < MAX_INVENTORY_SLOTS; i++) p.inventory[i] = InventorySlot();
        for (int i = 0; i < MAX_EQUIP_SLOTS; i++) p.equipment[i] = EquipSlot();
        for (const auto& s : r.inventory)
        {
            p.inventory[s.slot].itemId = (uint32_t)s.itemId;
            p.inventory[s.slot].quantity = (uint32_t)s.count;
        }
        for (const auto& e : r.equipment) p.equipment[e.equipSlot].itemId = (uint32_t)e.itemId;
        if (created && edinburghOutskirtsEnabled) { p.x = respawnPointX; p.y = respawnPointY; }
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
        // placement rule: start / restored / portal-arrival / random fixture point must be standable and outside every
        // portal source rect. Every outcome is handled inside PlacePlayer: Moved/Fallback/Failed are logged; Failed
        // (no anchor at all) still has to enter the world, so the raw respawn anchor is used and counted (failed).
        const auto placed = PlacePlayer(p);
        if (placed == mmo::world::placement::PlayerPlace::Failed)
            printf("[PLACEMENT] character %lld entered at the unvalidated respawn anchor\n", (long long)p.characterDbId);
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
        // Authoritative vitals from here on (hp > 0 at login: logged-out-dead revives above, as before).
        p.vitals = mmo::core::vitals::Init(p.hp, p.currentStats.maxHp, p.mp, p.currentStats.maxMp,
                                           mmo::platform::NowMs(), p.x, p.y);
        MirrorVitals(p);
        return true;
    }

    void SaveCharacter(uint32_t sessionId, const PlayerEntity& p)
    {
        if (!p.characterCreated || p.characterDbId == 0) return;
        if (PortalBlocksPersistence(sessionId, p.characterDbId)) return;  // the issue transaction is (or was) the save
#ifdef MMO_GAMESERVER_TEST_SEAM
        if (testDropSnapshots) return;  // lane outbox: models a crash before any snapshot (transaction B) is durable
#endif
        mmo::persist::CharacterRecord rec = ToRecord(p);
        lastSaved[sessionId] = rec;
#ifdef MMO_GAMESERVER_TEST_SEAM
        ++testSaveCharacterCalls;  // test seam: lets suites prove a refused command queued no save
#endif
        saves->Save(std::move(rec));
    }
#ifdef MMO_GAMESERVER_TEST_SEAM
    uint64_t testSaveCharacterCalls = 0;
    bool testDropSnapshots = false;  // lane outbox: SaveCharacter queues nothing (crash between A and B)
#endif
#ifdef MMO_GAMESERVER_TEST_SEAM
    uint64_t testMonsterHitCalls = 0;
    uint32_t testLastHitMonsterId = 0;
#endif

    // F1: an autosave never runs while the character has a world grant deferred / in flight, a hold or an
    // authoritative reload pending, or a lost lease. Such a save would carry a pre-grant snapshot (StaleSnapshot
    // race) or be dropped by EndReload while SaveCharacter had already overwritten lastSaved, i.e. the dirty state
    // would be cleared and the intent lost. Deferring touches nothing: lastSaved stays as it was, so the character
    // stays dirty and the next AutosaveDirty retries it (no new queue, no dropped intent).
    bool AutosaveDeferred(int64_t characterDbId) const
    {
        return WorldGrantBusy(characterDbId) || saves->IsHeld(characterDbId) || reloads.count(characterDbId) != 0 ||
            saves->IsLeaseLost(characterDbId) || characterLeases.IsLost(characterDbId);
    }
    struct AutosaveStats { uint64_t queued = 0, deferred = 0; } autosaveStats;
    void AutosaveDirty()
    {
        int saved = 0, deferred = 0;
        PlayerManager::GetInstance().ForEachPlayer([&](uint32_t id, PlayerEntity& p) {
            if (!p.characterCreated || p.characterDbId == 0) return;
            auto it = lastSaved.find(id);
            if (it != lastSaved.end() && SameRecord(it->second, ToRecord(p))) return;
            if (AutosaveDeferred(p.characterDbId)) { deferred++; return; }  // still dirty: retried next autosave
            SaveCharacter(id, p);
            saved++;
        });
        autosaveStats.queued += (uint64_t)saved;
        autosaveStats.deferred += (uint64_t)deferred;
        if (saved || deferred) printf("[AUTOSAVE] queued %d characters, deferred %d (grant / hold / reload)\n", saved, deferred);
    }

    int ShutdownGracefully()
    {
        ClearGatewayAuthority();  // before anything else: no new Gateway routes during shutdown
        pendingNormalChat.FlushAll([&](PendingNormalChat::Entry&& entry) { SendPendingChat(std::move(entry)); });
        printf("[SHUTDOWN] stopping\n");
        StopSocial();  // before the persistence service stops: no delivery during the final saves
        StopWorldAuthority();  // finish queued world writes, apply their replies, release the region lease
        EmitMetrics(mmo::platform::NowMs());  // final window for load reports
        int saved = 0;
        PlayerManager::GetInstance().ForEachPlayer([&](uint32_t id, PlayerEntity& p) {
            if (!p.characterCreated || p.characterDbId == 0) return;
            SaveCharacter(id, p);
            if (!PortalBlocksPersistence(id, p.characterDbId))
                saves->ReleaseWhenSaved(p.characterDbId, p.accountDbId);  // final save first, then the lease
            saved++;
        });
        // Drain until every snapshot is ACKed and every paid transaction answered; bounded retries.
        for (int round = 0; round < 10 && !saves->Idle(); round++)
        {
            if (round > 0) mmo::platform::SleepMs(500);
            saves->Retry(mmo::platform::NowMs(), true);
            persistence->Flush();
            ProcessPersistenceReplies();  // all kinds: guild answers release economy fences
            DisconnectLostLeases();
            ReconcileStale(mmo::platform::NowMs(), true);
            persistence->Flush();
            ProcessPersistenceReplies();  // reload answers post fresh snapshots, drained by the next round
        }
        int exitCode = 0;
        const size_t unsaved = saves->PendingCount();
        const size_t unresolved = saves->HoldCount();  // stale characters never reconciled (their DB row stands)
        if (unresolved != 0)
            printf("[SHUTDOWN] CRITICAL: %zu characters were not reconciled after a stale snapshot\n", unresolved);
        if (saves->LeaseLostCount() != 0)
            printf("[SHUTDOWN] %zu characters lost their lease (not saved by this process; listed in quarantine if written)\n",
                saves->LeaseLostCount());
        if (saves->ReleasingCount() != 0)
            printf("[SHUTDOWN] %zu character leases not released (unsaved); they expire by TTL\n", saves->ReleasingCount());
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
        DetachDungeonCounters();
        DetachTownStore();
        saves.reset();
        persistence.reset();  // closes the DB
        ReleaseDeployLock();  // only now: the DB is closed and its worker joined
        printf("[SHUTDOWN] saved %d characters, %zu unsaved\n", saved - (int)unsaved, unsaved);
        // Network last: everything is already durable (or quarantined) even if socket teardown is slow.
        NetworkManager::GetInstance().Shutdown();
        return exitCode;
    }

public:
    // Takes ownership of the shared deployment lock main acquired for --gm-commands; released only after the DB is
    // closed (ShutdownGracefully / AbortStartup / destruction order).
    void AdoptDeployLock(std::unique_ptr<mmo::deploy::FileDeployLock> lock) { deployLock = std::move(lock); }
    bool HoldsDeployLock() const { return deployLock != nullptr; }
    // Initialize failed (possibly AFTER persistence / world authority were opened): stop the world service, join the
    // persistence worker and close the DB, THEN release the deployment lock. main calls this on every failed start.
    void AbortStartup()
    {
        StopSocial();
        StopWorldAuthority();
        if (persistence) persistence->Flush();
        DetachDungeonCounters();
        DetachTownStore();
        saves.reset();
        persistence.reset();  // joins the worker and closes the DB
        ReleaseDeployLock();
    }
#ifdef MMO_GAMESERVER_TEST_SEAM
    // Test seam: runs just before the deployment lock is released (persistence must already be closed).
    std::function<void()> testBeforeDeployLockRelease;
    bool PersistenceOpenForTest() const { return persistence != nullptr || saves != nullptr || worldSvc != nullptr; }
#endif
private:
    void ReleaseDeployLock()
    {
        if (!deployLock) return;
#ifdef MMO_GAMESERVER_TEST_SEAM
        if (testBeforeDeployLockRelease) testBeforeDeployLockRelease();
#endif
        deployLock.reset();
        printf("[GM] deployment lock released (database closed)\n");
    }

    void EnterWorld(const std::shared_ptr<NetworkSession>& session, PlayerEntity& player)
    {
        player.characterCreated = true;
        LagCompEpisodeReset(session->sessionId);  // F1: world entry retires any probe context from before entry
        if (player.characterDbId > 0) PartyCharacterEntered(player.characterDbId, session->sessionId);
        DungeonContextOpen(session);  // world entry (login select or transfer finalize): a fresh dungeon context
        // Lane outbox (R-64): deliver committed-but-undelivered town Buy / Sell (crash between A and B) BEFORE the town
        // session takes its uid view and before the inventory is sent; the snapshot carries the marks.
        if (TownOutboxReplay(player)) SaveCharacter(session->sessionId, player);
        TownWorldEnter(session, player);  // DevelopmentTownV1: fresh dialog / NPC view / uid state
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
        SendGroundItems(session);     // items existing before this client joined (incl. restored ones)

        // Restore snapshot for the owning client.
        S2C_PlayerMove self{};
        self.playerId = session->sessionId;
        self.x = player.x;
        self.y = player.y;
        SendPacket(session, PacketType::S2C_PlayerMove, &self, sizeof(self));

        SendPlayerUpdateSnapshot(session, player);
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
            if (LookupItemInfo(eq.itemId, itemData))
                mmo::platform::CopyStr(eq.itemName, itemData.name);
            SendPacket(session, PacketType::S2C_EquipUpdate, &eq, sizeof(eq));
        }
        TownEquipmentWorldEnter(session, player);  // lane eqsnap: town ON + (1,5) only: one S2C 1107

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
        if (IsMotion(session->sessionId)) return;  // Motion v1 session: movement only via C2S_MoveInput
        // Dead: refused (hp 0 to MovementRules = position unchanged); the self PlayerMove correction still goes out.
        {
            const TownTerrainSnapshot snap = TownTerrainBegin(*player);
            const bool ok = collisionMode == mmo::world::CollisionMode::Off
                ? MovementRules::Move(player->movement, player->x, player->y, move->x, move->y,
                      mmo::platform::NowMs(), MoveGateHp(*player), mmo::items::MountedMoveSpeed(PLAYER_MOVE_SPEED * player->gmSpeed, player->mount),
                      0.5f, 0.5f, world::W() - 0.5f, world::H() - 0.5f)
                : ShadowMove(session->sessionId, *player, move->x, move->y, mmo::platform::NowMs());  // legacy stays authoritative
            TownTerrainEnd(*player, snap, ok);  // town map only; rejected = unchanged position, self correction below
        }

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
        MergePendingChatIntoOutbox();  // chat queued before this tick precedes its world snapshots
        {
        MMO_BENCH_SCOPE(InterestTick);
        interest.Tick(aoi, [&](mmo::core::EntityKey observer, const mmo::core::InterestManager::Delta& d) {
            auto to = net.GetSession(mmo::core::IdOf(observer));
            if (!to || !to->IsLive()) return;
            const bool v1Observer = IsMotion(mmo::core::IdOf(observer));  // positions come in its WorldSnapshot
            if (v1Observer && motionSnapshotInterval > 1 && !d.leave.empty())
            {
                auto& left = motion[mmo::core::IdOf(observer)].leftSinceSnapshot;
                for (auto k : d.leave) left.push_back(mmo::core::IdOf(k));
            }
            for (auto k : d.leave)
            {
                S2C_PlayerLeave leave{};
                leave.playerId = mmo::core::IdOf(k);
                SendPacket(to, PacketType::S2C_PlayerLeave, &leave, sizeof(leave));
            }
            for (auto k : d.enter)
                if (auto* p = players.GetPlayer(mmo::core::IdOf(k))) SendPlayerEnterTo(to, mmo::core::IdOf(k), *p);
            if (!v1Observer) for (auto k : d.update)
            {
                const uint32_t id = mmo::core::IdOf(k);
                auto* p = players.GetPlayer(id);
                auto mv = movedThisTick.find(id);
                if (p && mv != movedThisTick.end()) SendPlayerMoveTo(to, id, *p, mv->second);
            }
        }, [&](mmo::core::EntityKey observer) {
            // Motion v1 observers ignore Delta::update (positions come in their WorldSnapshot): skip computing it.
            return !IsMotion(mmo::core::IdOf(observer));
        });
        }
        if (!respawnedThisTick.empty())
        {
            for (uint32_t id : respawnedThisTick) ForgetMotionObserversOf(id);  // the view after the respawn jump
            respawnedThisTick.clear();
        }
        { MMO_BENCH_SCOPE(GroundViews); SyncGroundItemViews(); }  // after the player AOI of this tick: items the players walked near
        TownObserveAll();  // DevelopmentTownV1 NPC AOI enter/leave + dialog auto-close (no-op when Disabled)
        {
        MMO_BENCH_SCOPE(MovedLoop);
        for (const auto& mv : movedThisTick)
        {
            auto self = net.GetSession(mv.first);
            auto* p = players.GetPlayer(mv.first);
            if (self && p && self->IsLive() && !IsMotion(mv.first)) SendPlayerMoveTo(self, mv.first, *p, mv.second);  // v1: SelfAck
            if (!motion.empty())
            {
                motionDir[mv.first] = mv.second <= 3 ? mv.second : 0;
                if (motionSnapshotInterval > 1) motionLastMove[mv.first] = motionTick.tick;
            }
            metrics.MoveApplied();
        }
        }
        if (!motion.empty()) FlushMotion();
        size_t pairs = 0;
        players.ForEachPlayer([&](uint32_t id, PlayerEntity& p) {
            if (!p.characterCreated) return;
            if (auto* v = interest.ViewOf(mmo::core::MakeKey(mmo::core::EntityKind::Player, id))) pairs += v->size();
        });
        metrics.World(pairs, dirty);
        movedThisTick.clear();
        batching = false;
        MMO_BENCH_SCOPE(FlushOutbox);
        FlushOutbox();
    }

    // ---------------- Terrain collision shadow mode (mmo::world, CollisionShadow.h) ----------------
    // Game thread only. collisionView/grid exist only in Shadow mode. Counters are cumulative for the process.
    mmo::world::CollisionMode collisionMode = mmo::world::CollisionMode::Off;
    TerrainCollision::CollisionView collisionView;
    std::unique_ptr<mmo::world::TerrainPassability> collisionPass;
    std::unique_ptr<mmo::world::TerrainPathfinder> shadowPathfinder;
    std::vector<mmo::world::Cell> shadowPath;
    mmo::world::CollisionShadowStats collisionShadow;

    bool InitCollisionShadow(const Options& opt)
    {
        collisionMode = opt.collisionMode;
        collisionView = {};
        collisionPass.reset();
        shadowPathfinder.reset();
        collisionShadow.Reset();
        if (collisionMode == mmo::world::CollisionMode::Off) return true;
        if (opt.mapSize > (int)TerrainCollision::kMaxDimension)
        {
            printf("[COLLISION] refused: --collision %s needs --map-size <= %u (got %d)\n", mmo::world::ToString(collisionMode),
                (unsigned)TerrainCollision::kMaxDimension, opt.mapSize);
            return false;
        }
        collisionView.grid = mmo::world::BuildFormulaGrid(opt.mapId, opt.mapSize, opt.mapSize);
        if (!collisionView.grid)
        {
            printf("[COLLISION] refused: cannot build the collision grid (map %u, %dx%d)\n", opt.mapId, opt.mapSize, opt.mapSize);
            return false;
        }
        collisionPass = std::make_unique<mmo::world::TerrainPassability>(collisionView);
        shadowPathfinder = std::make_unique<mmo::world::TerrainPathfinder>();
        shadowPathfinder->ReservePath(shadowPath);
        printf("[COLLISION] mode=%s grid=formula map=%u %dx%d revision=%u (legacy movement stays authoritative)\n",
            mmo::world::ToString(collisionMode), opt.mapId, opt.mapSize, opt.mapSize, collisionView.grid->Revision());
        return true;
    }

    // Shadow mode, both move entrances: solver verdict on copies, then the UNCHANGED legacy call (same arguments as the
    // Off path), then the comparison. Returns the legacy result.
    // ---- lane terrain: town-map terrain gate (Server/World/TownTerrainGate.h) ----
    std::shared_ptr<const TerrainCollision::CollisionGrid> townTerrainGrid;  // null = gate off (every non-town case)
    struct TownTerrainStats { uint64_t checked = 0, rejected = 0; } townTerrainStats;
    struct TownTerrainSnapshot { float x = 0, y = 0; MovementRules::Budget movement; };
    TownTerrainSnapshot TownTerrainBegin(const PlayerEntity& p) const { return { p.x, p.y, p.movement }; }
    // Returns the final verdict. Gate off: returns legacyOk untouched (byte-identical legacy path).
    bool TownTerrainEnd(PlayerEntity& p, const TownTerrainSnapshot& s, bool legacyOk)
    {
        if (!townTerrainGrid || !legacyOk) return legacyOk;
        townTerrainStats.checked++;
        if (mmo::world::TownTerrainMoveAllowed(townTerrainGrid.get(), s.x, s.y, p.x, p.y)) return true;
        townTerrainStats.rejected++;
        p.x = s.x; p.y = s.y; p.movement = s.movement;  // reject: as if the packet never moved the player
        return false;
    }

    bool ShadowMove(uint32_t sid, PlayerEntity& player, float rx, float ry, uint64_t now)
    {
        const float speed = mmo::items::MountedMoveSpeed(PLAYER_MOVE_SPEED * player.gmSpeed, player.mount);
        const int32_t hp = MoveGateHp(player);
        const float maxX = world::W() - 0.5f, maxY = world::H() - 0.5f;
        const float sx = player.x, sy = player.y;
        const auto verdict = mmo::world::EvaluateShadowMove(collisionView, collisionShadow, player.movement, sx, sy, rx, ry,
            now, hp, speed, 0.5f, 0.5f, maxX, maxY);
        const bool ok = MovementRules::Move(player.movement, player.x, player.y, rx, ry, now, hp, speed, 0.5f, 0.5f, maxX, maxY);
        mmo::world::ClassifyShadowMove(collisionShadow, verdict, sid, ok, player.x, player.y, sx, sy);
        return ok;
    }

    // Monster diagnostic (after the unchanged MonsterManager::Update): is each live monster standing on blocked terrain;
    // for chasing monsters, would the straight legacy line cross blocked cells and what would A* answer. Bounded per
    // tick by the pathfinder's PathTickBudget (32 searches, 1024 node expansions). Never writes a monster field.
    void CollisionShadowMonsters()
    {
        if (!collisionPass || !shadowPathfinder) return;
        mmo::world::PathTickBudget budget;
        auto& players = PlayerManager::GetInstance();
        for (const MonsterEntity& m : MonsterManager::GetInstance().GetMonsters())
        {
            if (!m.isAlive) continue;
            collisionShadow.monsterChecks++;
            const mmo::world::Cell mc{ mmo::world::CellOf(m.x), mmo::world::CellOf(m.y) };
            if (!TerrainCollision::CanStand(collisionView,
                    { (int64_t)std::llround((double)m.x * TerrainCollision::kScale), (int64_t)std::llround((double)m.y * TerrainCollision::kScale) },
                    TerrainCollision::kMonster))
                collisionShadow.monsterInBlocked++;
            if (m.aggroTarget == 0) continue;
            const PlayerEntity* p = players.GetPlayer(m.aggroTarget);
            if (!p) continue;
            collisionShadow.monsterChaseChecks++;
            mmo::world::Cell pc{ mmo::world::CellOf(p->x), mmo::world::CellOf(p->y) };
            if (!collisionPass->Walkable(pc.x, pc.y))
            {
                // The player stands on blocked terrain (legacy player movement is not enforced). A path-following
                // monster would target the nearest standable cell next to the player (placement rule), so the
                // diagnostic search does too; the raw case is counted separately (player_goal_blocked).
                collisionShadow.playerGoalBlocked++;
                const auto g = mmo::world::placement::Resolve(collisionView.grid.get(), p->x, p->y, TerrainCollision::kMonster);
                if (g.ok) pc = { mmo::world::CellOf(g.x), mmo::world::CellOf(g.y) };
            }
            if (mmo::world::DirectLineBlocked(*collisionPass, mc, pc)) collisionShadow.directLineBlocked++;
            const auto t0 = std::chrono::steady_clock::now();
            const auto r = shadowPathfinder->FindPath(*collisionPass, mc, pc, budget, shadowPath);
            const auto ns = (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
            collisionShadow.pathStatus[(size_t)r.status % collisionShadow.pathStatus.size()]++;
            collisionShadow.pathNodes += (uint64_t)r.expanded;
            collisionShadow.pathNs += ns;
            if (ns > collisionShadow.pathNsMax) collisionShadow.pathNsMax = ns;
        }
    }

    void EmitMetrics(uint64_t now)
    {
        std::string j = metrics.Json(now, tickIndex, TICK_HZ);
        j.insert(1, "\"map_id\":" + std::to_string(mapContext.mapId) + ",\"instance_id\":\"" + mapContext.instanceId + "\",");
        printf("[METRICS] %s\n", j.c_str());
        if (collisionMode != mmo::world::CollisionMode::Off)
        {
            printf("[COLLISION-SHADOW-METRICS] %s\n", collisionShadow.Json().c_str());
            const auto& ps = mmo::world::placement::g_stats;
            printf("[PLACEMENT-METRICS] {\"resolved\":%llu,\"failed\":%llu,\"step_refused\":%llu,\"step_slid\":%llu,\"in_portal\":%llu}\n",
                (unsigned long long)ps.resolved, (unsigned long long)ps.failed, (unsigned long long)ps.stepRefused,
                (unsigned long long)ps.stepSlid, (unsigned long long)ps.inPortal);
        }
#ifdef MMO_ENABLE_BENCH
        printf("[PROFILE] %s\n", mmo::core::bench::Profile::Get().Json(metrics.SimulatedTicks()).c_str());
        mmo::core::bench::Profile::Get().Reset();
#endif
        if (lagComp)
        {
            printf("[LAGCOMP-METRICS] %s\n", lagComp->Counters().Json(lagComp->Mode(), lagComp->Sessions()).c_str());
            printf("[LAGCOMP-CAPS] {\"accept_c2s55\":%s,\"declared\":%llu,\"duplicates\":%llu,\"conflicts\":%llu}\n",
                AcceptFeatureCaps55() ? "true" : "false", (unsigned long long)featureCaps.GetStats().declared,
                (unsigned long long)featureCaps.GetStats().duplicates, (unsigned long long)featureCaps.GetStats().conflicts);
            lagComp->Counters().Reset();
        }
        if (devProfile != DevelopmentFeatureProfile::Profile::Disabled)
            printf("[DEVFEAT-METRICS] {\"hello_accepted\":%llu,\"caps55_routed\":%llu,\"caps55_refused\":%llu,"
                   "\"pongs_dispatched\":%llu,\"pongs_refused\":%llu,\"episode_resets\":%llu}\n",
                (unsigned long long)devStats.helloAccepted, (unsigned long long)devStats.caps55Routed,
                (unsigned long long)devStats.caps55Refused, (unsigned long long)devStats.pongsDispatched,
                (unsigned long long)devStats.pongsRefused, (unsigned long long)devStats.episodeResets);
        metrics.Reset(now);
    }

    // ---------------- Lag compensation wiring (Server/Net/LagCompWiring.h) ----------------
    // Game thread only. lagComp == nullptr <=> --lag-comp off: every hook below is skipped.
    static constexpr double kLagCompInterpMs = 100.0;  // I_server (design §3.1), server constant, never client-reported
    std::unique_ptr<RttProbe::LagCompManager> lagComp;
    std::unordered_map<uint32_t, RttProbe::SpeedRing> lagCompMonsterSpeed;  // monster id -> 16-tick path ring
    // Outbox hook for S2C ping frames: must return true only on a successful synchronous enqueue. Empty (stub) in
    // production because S2C 1060 / C2S 59 are not in the release Protocol.h (kProbeOpcodesInReleaseProtocol).
    RttProbe::LagCompManager::PingSink lagCompPingSink;
    // Client capability gate: C2S 55 ClientFeatureCapabilities (Shared/ClientFeatureCapabilities.h, Codex-owned, 5 B
    // {u8 version=1, u32 LE features}). ONE central owner per session (Server/Net/FeatureCapsLatch.h) shared by every
    // C2S 55 consumer (RTT probe and Dungeon): FeatureCapsAllows / FeatureCapsForbidden are the only queries.
    // mask 0 = declared, supports nothing (distinct from undeclared). Identical repeat: idempotent, nothing reset.
    // Changed mask/version or a semantically invalid exact-5 B body: soft-disable (no disconnect, no PacketValidation
    // INVALID): RTT pending + filter cancelled, all feature-dependent operations forbidden, counted, logged once
    // (bounded, no payload); repeats never recover; a fresh session (generation) starts undeclared.
    // Admission (exact 5 B AND the matched paired release profile) stays the framer's existing rejection.
    // The ordered dispatcher calls OnFeatureCaps55 only under the local DevelopmentFeaturesV1 profile, and passes
    // profileMatched = the current connection's Hello was accepted with that exact tuple (DevSessionAccepted).
    bool AcceptFeatureCaps55() const { return devProfile != DevelopmentFeatureProfile::Profile::Disabled; }
    static void LogFeatureCapsConflict(uint32_t sid, FeatureCaps::ConflictReason r)
    {
        printf("[FEATURE-CAPS] session=%u c2s55 conflict=%s: feature-dependent operations disabled for this session\n",
               (unsigned)sid, FeatureCaps::ToString(r));
    }
    FeatureCaps::Table featureCaps{ &GameServer::LogFeatureCapsConflict };
    uint64_t FeatureCapsGeneration(uint32_t sid) const
    {
        auto it = sessionGenerations.find(sid);
        return it == sessionGenerations.end() ? 0 : it->second;
    }
    // Single defined feature bit (DungeonV1 / ServerProbeRtt) for the current session generation.
    bool FeatureCapsAllows(uint32_t sid, uint32_t feature) const
    {
        return featureCaps.Allows(sid, FeatureCapsGeneration(sid), feature);
    }
    bool FeatureCapsForbidden(uint32_t sid) const { return featureCaps.Forbidden(sid, FeatureCapsGeneration(sid)); }
    bool LagCompCapable(uint32_t sid) const { return lagComp && FeatureCapsAllows(sid, ClientFeatureCapabilities::ServerProbeRtt); }
    // F1 (followup1): the ONE active-world eligibility predicate for every RTT probe step (Tick issue, the 1060 ping
    // sink, Pong authorization). A logged-in session without an entered character (Hello + cap55 + Login, no
    // CreateCharacter / select) is pre-world and never receives S2C 1060; nor does a session in a portal transfer.
    bool LagCompActiveWorld(uint32_t sid) const
    {
        const PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(sid);
        if (!p || !p->characterCreated || p->characterDbId == 0) return false;
        return !portalFrozen.count(sid) && !portalCommitted.count(sid);
    }
    // C2S 55 ingress. profileMatched / exact size not met: the existing framing rejection applies (returns
    // std::nullopt, latch untouched). Otherwise the latch result; never a disconnect.
    std::optional<FeatureCaps::Ingress> OnFeatureCaps55(uint32_t sid, bool profileMatched, const void* body, size_t size)
    {
        if (!profileMatched || !body || size != ClientFeatureCapabilities::kBodySize) return std::nullopt;
        ClientFeatureCapabilities::Body b{};
        std::memcpy(b.data(), body, b.size());
        const FeatureCaps::Ingress r = featureCaps.OnAdmitted(sid, SessionGeneration(sid), b);
        if (r == FeatureCaps::Ingress::ConflictNow && lagComp) lagComp->Forget(sid);  // RTT pending + filter cancelled
        return r;
    }
    // Back-compat test entry: true unless the latch is (or just became) conflicted.
    bool LagCompOnFeatureCaps(uint32_t sid, const void* body, size_t size)
    {
        const auto r = OnFeatureCaps55(sid, true, body, size);
        return r && (*r == FeatureCaps::Ingress::Committed || *r == FeatureCaps::Ingress::Duplicate);
    }

    // S2C 1060 ServerProbePing sink: true only when the complete frame was synchronously published to the session
    // outbox (TryQueueSend, or the moved-vector contract "empty after QueueSend"). A transport with only a void copying
    // send gives no success signal and is refused (the probe is then cancelled, never armed). Metrics / order / budget
    // are exactly SendPacket's immediate path. Installed only when kProbeOpcodesInReleaseProtocol (false): unused.
    template <typename S>
    bool LagCompSendPingTo(const std::shared_ptr<S>& session, const ServerProbeWire::Bytes& body)
    {
        if (batching || !session || !session->IsLive()) return false;  // never parked in a batch: not synchronous
        // S2C admission: exactly 1060 / 12 B, only under the local profile, only to an accepted paired session.
        if (!DevelopmentFeatureProfile::AllowsServerFrame(devProfile, DevelopmentFeatureProfile::kClientBuild,
                                                          ServerProbeWire::kPingOpcode, body.size()) ||
            !DevSessionAccepted(session))
            return false;
        std::vector<char> frame(sizeof(PacketHeader) + body.size());
        PacketHeader* header = (PacketHeader*)frame.data();
        header->type = static_cast<PacketType>(ServerProbeWire::kPingOpcode);
        header->size = (uint32_t)body.size();
        std::memcpy(frame.data() + sizeof(PacketHeader), body.data(), body.size());
        metrics.Out(1, frame.size());
        FlushPendingChatFor(session);
        return ProbeSendSink::TryQueueOwned(*session, frame);
    }
    bool LagCompSendPing(uint32_t sid, const ServerProbeWire::Bytes& body)
    {
        if (!LagCompActiveWorld(sid)) return false;  // F1: pre-world / transfer -> refused (probe cancelled, never armed)
        return LagCompSendPingTo(NetworkManager::GetInstance().GetSession(sid), body);
    }

    void InitLagComp(RttProbe::LagCompMode mode)
    {
        lagComp.reset();
        lagCompMonsterSpeed.clear();
        featureCaps.Clear();
        if (mode == RttProbe::LagCompMode::Off) return;
        lagCompPingSink = nullptr;
        // Production sink only under the paired profile (the release Protocol.h still has no 1060/59).
        if (RttProbe::kProbeOpcodesInReleaseProtocol || devProfile != DevelopmentFeatureProfile::Profile::Disabled)
            lagCompPingSink = [this](uint32_t sid, const ServerProbeWire::Bytes& body) { return LagCompSendPing(sid, body); };
        auto clock = [] { return (std::uint64_t)mmo::platform::NowMs(); };
        auto rng = [] {
            std::random_device rd;  // MSVC: rand_s (CSPRNG); bounded draws in TryIssuePing
            return ((std::uint64_t)rd() << 32) ^ (std::uint64_t)rd();
        };
        lagComp = std::make_unique<RttProbe::LagCompManager>(mode, clock, rng);
        printf("[LAGCOMP] mode=%s wire=%s\n", RttProbe::ToString(mode),
            RttProbe::kProbeOpcodesInReleaseProtocol ? "release" : "stubbed(1060/59 not in Protocol.h)");
    }

    void LagCompTick()
    {
        if (!lagComp) return;  // off: never constructed (SimulationTick also guards)
        const float maxStep = MonsterManager::MONSTER_CHASE_SPEED / (float)TICK_HZ * 2.0f;  // longer = teleport
        for (const MonsterEntity& m : MonsterManager::GetInstance().GetMonsters())
            lagCompMonsterSpeed[m.id].Observe(m.isAlive, m.x, m.y, maxStep);
        uint64_t unsupported = 0;
        for (const auto& [sid, gen] : sessionGenerations)
        {
#ifndef F1_MUTANT_TICK_IGNORES_ELIGIBILITY
            if (!LagCompActiveWorld(sid)) continue;  // F1: pre-world or in a transfer -> no probe issued
#else
            if (!PlayerManager::GetInstance().GetPlayer(sid)) continue;  // mutant: logged-in pre-world sessions probed
#endif
            if (!LagCompCapable(sid)) { unsupported++; continue; }  // silence from such a client is never "lag"
            if (lagCompPingSink) lagComp->MaybePing(sid, gen, lagCompPingSink);  // stub sink: TryIssuePing not called
        }
        lagComp->Counters().unsupportedSessions = unsupported;
    }

    double LagCompMonsterSpeed(uint32_t monsterId) const
    {
        auto it = lagCompMonsterSpeed.find(monsterId);
        return it == lagCompMonsterSpeed.end() ? 0.0
            : it->second.TilesPerSec(TICK_HZ, (double)MonsterManager::MONSTER_CHASE_SPEED);
    }

    // On mode: extra tiles for a player->monster range check; 0 otherwise (unknown session generation included).
    double LagCompExtra(uint32_t sid, RttProbe::AttackKind kind, uint32_t monsterId)
    {
        if (!lagComp) return 0.0;
        auto it = sessionGenerations.find(sid);
        if (it == sessionGenerations.end()) return 0.0;
        if (!LagCompCapable(sid))
        {
            if (lagComp->Mode() == RttProbe::LagCompMode::On) lagComp->Counters().compUnsupported++;
            return 0.0;
        }
        return lagComp->Compensation(sid, it->second, kind, LagCompMonsterSpeed(monsterId), motionSnapshotInterval,
                                     kLagCompInterpMs);
    }

    // C2S 59 body handler. NOT reachable from the packet dispatcher while kProbeOpcodesInReleaseProtocol is false
    // (59 stays an unknown opcode); tests call it directly.
    RttProbe::PongResult LagCompOnPong(uint32_t sid, const void* body, size_t size)
    {
        if (!lagComp) return RttProbe::PongResult::NoPending;
        auto it = sessionGenerations.find(sid);
        if (it == sessionGenerations.end()) return RttProbe::PongResult::NoPending;
        return lagComp->OnPongBody(sid, it->second, body, size);
    }

    // ---- DevelopmentFeaturesV1 ordered dispatch (game thread; reached only with devProfile enabled) ----
    // The connection instance's Hello was accepted with the exact paired tuple (not merely any accepted Hello).
    bool DevSessionAccepted(const std::shared_ptr<NetworkSession>& session) const
    {
        if (!session) return false;
        const auto it = helloStates.find(session->sessionId);
        return it != helloStates.end() && it->second.phase == HelloPhase::Accepted &&
            it->second.session.lock().get() == session.get() &&
            DevelopmentFeatureProfile::SessionAccepted(devProfile, DevelopmentFeatureProfile::kClientBuild,
                                                       it->second.acceptedProtocol, it->second.acceptedClientBuild);
    }
    // C2S 55 (framer already admitted exactly 5 B). Paired session -> central latch (invalid bodies soft-disable
    // there, never a disconnect). Anything else is dropped and counted; the latch is untouched.
    void OnDevCaps55(const std::shared_ptr<NetworkSession>& session, const char* payload, size_t size)
    {
        if (!OnFeatureCaps55(session->sessionId, DevSessionAccepted(session), payload, size)) { devStats.caps55Refused++; return; }
        devStats.caps55Routed++;
    }
    // C2S 59: LagCompOnPong only when every condition holds; otherwise dropped (no state touched, counted).
    bool DevPongAuthorized(const std::shared_ptr<NetworkSession>& session) const
    {
        const uint32_t sid = session->sessionId;
        if (!DevSessionAccepted(session)) return false;                                   // exact paired Hello
        if (NetworkManager::GetInstance().GetSession(sid).get() != session.get()) return false;  // current instance
        if (!sessionGenerations.count(sid)) return false;                                 // current generation
        if (!LagCompCapable(sid)) return false;                                           // latch allows RTT (+ lagComp)
        if (lagComp->Mode() == RttProbe::LagCompMode::Off) return false;                  // mode collects RTT
#ifndef RTTDISP_MUTANT_PONG_IGNORES_FROZEN
        if (!LagCompActiveWorld(sid)) return false;                                       // F1: active world, no transfer
#else
        const PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(sid);
        if (!p || !p->characterCreated || p->characterDbId == 0) return false;            // mutant: frozen ignored
#endif
        return true;
    }
    void OnDevProbePong59(const std::shared_ptr<NetworkSession>& session, const char* payload, size_t size)
    {
        if (!DevPongAuthorized(session)) { devStats.pongsRefused++; return; }
        devStats.pongsDispatched++;
        LagCompOnPong(session->sessionId, payload, size);  // unknown / expired / duplicate never sampled (OnPongBody)
    }
    // World-episode boundary (transfer start, transfer abort back to play, destination world entry): the pending
    // probe and filter are forgotten, so a 1060 already in the outbox (synchronously enqueued, never parked: the
    // server holds no 1060 of its own to drop) can only come back as NoPending and no sample crosses episodes.
    void LagCompEpisodeReset(uint32_t sid)
    {
#ifndef RTTDISP_MUTANT_NO_EPISODE_FORGET
        if (lagComp && lagComp->Find(sid)) { lagComp->Forget(sid); devStats.episodeResets++; }
#else
        (void)sid;
#endif
    }

    // ---------------- Dungeon V1 (lane dgs 2026-12-30; docs/design/dungeon-wire.md rev4; wire OFF) ----------------
    // OFF unless --dungeon-catalog names a valid catalog with "enabled 1". Game thread only. Even when ON no framer
    // profile admits C2S 56/57/58 (DevelopmentFeaturesV1 is 55/59 only), so production never reaches DungeonDispatch
    // past DungeonProfileAllowsFrame; the tests open it through the MMO_GAMESERVER_TEST_SEAM flag.
    // Not wired yet (fail-closed): the transfer into an Open instance (1063 ServerBusy), the allocation worker
    // (DungeonInstanceReady is its completion entry), C2S 64 (DungeonLockoutsComplete has no caller), entrance range.
    static_assert(DungeonReq::kDungeonV1Feature == ClientFeatureCapabilities::DungeonV1, "caps55 bit0 = DungeonV1");
    struct DungeonPartyView final : mmo::world::dungeon::IPartyView {
        const mmo::core::party::PartyCore* p = nullptr;
        // PartyCore never reuses a party id, so every party has generation 0 (wire expectedPartyGen 0).
        bool IsMember(std::uint64_t party, std::uint64_t gen, std::uint64_t c) const override
        {
            return p && gen == 0 && party != 0 && party <= 0xFFFFFFFFull &&
                p->IsMember((mmo::core::party::PartyId)party, (mmo::core::party::CharId)c);
        }
        bool IsLeader(std::uint64_t party, std::uint64_t gen, std::uint64_t c) const override
        {
            return p && gen == 0 && party != 0 && party <= 0xFFFFFFFFull &&
                p->Leader((mmo::core::party::PartyId)party) == (mmo::core::party::CharId)c;
        }
    };
    struct DungeonConn {
        uint64_t ctxId = 0;                          // opaque ObserverRegistry id, never reused
        std::unique_ptr<DungeonReq::Context> ctx;
        std::weak_ptr<NetworkSession> session;       // the connection instance this context belongs to
        std::deque<int64_t> recent;                  // §3 rate window (56/57/58: 4 per second), bounded by 4
    };
    struct DungeonInstMeta {
        uint32_t revision = 1;                       // §4.6.1 sourceRevision (created = 1, +1 per observed change)
        mmo::world::dungeon::State last = mmo::world::dungeon::State::Allocating;
        uint32_t templateMap = 0;                    // kept for the Failed outcome: the model frees a Failed slot at once
        mmo::world::dungeon::Difficulty difficulty = mmo::world::dungeon::Difficulty::Normal;
    };
    struct DungeonStats {
        uint64_t handled = 0, gateDropped = 0, malformed = 0, rateDropped = 0, contextsOpened = 0, contextsRetired = 0,
                 connectionsClosed = 0, transferUnwired = 0, unmappedStatus = 0;
    } dungeonStats;
    bool dungeonEnabled = false;
    mmo::world::dungeon::DungeonCatalog dungeonCatalog;
    DungeonPartyView dungeonPartyView;
    std::unique_ptr<mmo::world::dungeon::InstanceManager> dungeonMgr;
    std::function<int64_t()> dungeonClock;          // null = server monotonic ms (tests inject)
    std::unordered_map<uint32_t, DungeonConn> dungeonConns;
    std::unordered_map<uint64_t, uint32_t> dungeonCtxSid;
    uint64_t dungeonNextCtx = 1;
    DungeonReq::ObserverRegistry dungeonObservers;
    std::map<uint32_t, DungeonInstMeta> dungeonInst;                   // tracked instance seqs (<= pool cap)
    std::map<std::pair<uint64_t, int64_t>, uint32_t> dungeonByParty;   // (partyId, 0) or (0, solo char) -> seq
    uint32_t dungeonAssignGen = 0;
    // Lane dwire (2026-12-30): persisted counters (Server/Persistence/DungeonCounterStore.h), DevelopmentDungeonV1 only.
    // dungeonCountersRequired = profile ON + catalog enabled; then admission needs an attached store, else it fails
    // closed (ServerBusy). Profile OFF: required stays false and the store / connection are never touched.
    mmo::store::StoreOptions dungeonStoreOptions;
    std::unique_ptr<mmo::store::CappedSqliteHandle> dungeonDbConn;   // own capped connection (game thread only)
    mmo::persistence::dungeon::DungeonCounterStore dungeonCounters;  // borrows dungeonDbConn->Handle()
    bool dungeonCountersRequired = false;
    int64_t dungeonNextPurgeMs = 0;
    std::function<int64_t()> dungeonUtcClock;  // null = system_clock UTC ms (tests inject)
    static constexpr uint32_t kDungeonCounterRetentionDays = 8;
    static constexpr int64_t kDungeonPurgeIntervalMs = 60000;
    struct DungeonCounterStats {
        uint64_t refusedDetached = 0, seqRefused = 0, entryRefused = 0, incrementFailed = 0, purged = 0, purgeFailed = 0;
        uint64_t quotaRefused = 0, clearFailed = 0;  // lane dxfer: persisted daily quota / clears increment
    } dungeonCounterStats;
    // Lane dxfer (2026-12-30), DevelopmentDungeonV1 only: transfer into an Open instance over the portal path
    // (StartPortal: freeze, issue ticket, RTT/dungeon episode resets) and the return to the entrance.
    struct DungeonXferStats {
        uint64_t started = 0, refused = 0, noTarget = 0, failedUndone = 0, returnsStarted = 0, bossKills = 0, clears = 0;
    } dungeonXferStats;
    uint64_t dungeonNextTicket = 1;
    std::unordered_map<int64_t, uint32_t> dungeonInbound;  // character -> instance seq of a started transfer
    struct DungeonPendingXfer { uint32_t sid = 0, seq = 0; int64_t charId = 0; };
    std::vector<DungeonPendingXfer> dungeonPendingXfer;   // started after the 1063 is queued (StartPortal ends the context)
    bool DungeonXferOn() const { return dungeonEnabled && DungeonDevProfile::Enabled(dungeonProfile); }
    const mmo::world::dungeon::CatalogDungeon* DungeonCatalogOf(uint32_t templateMap) const
    {
        for (const auto& d : dungeonCatalog.dungeons)
            if (d.templateMap == templateMap) return &d;
        return nullptr;
    }
#ifdef MMO_GAMESERVER_TEST_SEAM
    bool dungeonTestProfileAllows = false;  // stands in for a future framer profile that admits 56/57/58
#endif

    int64_t DungeonNow() const { return dungeonClock ? dungeonClock() : (int64_t)mmo::platform::NowMs(); }

    int64_t DungeonUtcMs() const
    {
        if (dungeonUtcClock) return dungeonUtcClock();
        return (int64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
    }
    // UTC day index (DungeonCounterStore key); false if the clock is outside the store's range.
    bool DungeonUtcDay(uint32_t& day, int64_t& nowMs) const
    {
        nowMs = DungeonUtcMs();
        if (nowMs < 0) return false;
        const int64_t d = nowMs / 86400000;
        if (d > (int64_t)mmo::persistence::dungeon::kMaxDayIndex) return false;
        day = (uint32_t)d;
        return true;
    }
    bool DungeonCountersReady() const { return dungeonCountersRequired && dungeonCounters.IsOpen(); }
    // Startup, after persistence is ready. Every failure is logged once and leaves the store detached: admission then
    // answers ServerBusy (fail closed); the server keeps running.
    void AttachDungeonCounters()
    {
        DetachDungeonCounters();
        dungeonCountersRequired = dungeonEnabled && DungeonDevProfile::Enabled(dungeonProfile);
        dungeonNextPurgeMs = 0;
        dungeonCounterStats = DungeonCounterStats{};
        if (!dungeonCountersRequired) return;
        const auto kind = mmo::store::ParseBackendUrl(dbPath).kind;
        if (kind != mmo::store::BackendKind::Sqlite)
        {
            printf("[DUNGEON] counters: %s backend has no dungeon counter store yet: dungeon admission disabled (ServerBusy)\n",
                kind == mmo::store::BackendKind::Postgres ? "PostgreSQL" : "this");
            return;
        }
        std::string err;
        dungeonDbConn = mmo::store::OpenCappedSqliteHandle(dbPath, dungeonStoreOptions, err);
        if (!dungeonDbConn)
        {
            printf("[DUNGEON] counters: capped open refused (%s): dungeon admission disabled (ServerBusy)\n", err.c_str());
            return;
        }
        const auto st = dungeonCounters.Attach(dungeonDbConn->Handle());
        uint32_t next = 0;
        const auto ls = st == mmo::persistence::dungeon::DcStatus::Ok ? dungeonCounters.LoadNextSeq(next) : st;
        if (ls != mmo::persistence::dungeon::DcStatus::Ok)
        {
            printf("[DUNGEON] counters: attach refused (%s): dungeon admission disabled (ServerBusy)\n",
                mmo::persistence::dungeon::DcStatusText(ls));
            DetachDungeonCounters();
            return;
        }
        printf("[DUNGEON] counters attached (schema %d, next instance_seq %u)\n",
            mmo::persistence::dungeon::kDungeonCounterSchemaVersion, next);
    }
    void DetachDungeonCounters()
    {
        dungeonCounters.Detach();
        dungeonDbConn.reset();  // closes the connection, then releases its shared lock
    }
    // Bounded cleanup from DungeonTick: at most one batch (<= kMaxPurgeBatch rows) per kDungeonPurgeIntervalMs.
    void DungeonPurgeCounters()
    {
        if (!DungeonCountersReady()) return;
        const int64_t now = DungeonNow();
        if (now < dungeonNextPurgeMs) return;
        dungeonNextPurgeMs = now + kDungeonPurgeIntervalMs;
        uint32_t day = 0;
        int64_t utc = 0;
        if (!DungeonUtcDay(day, utc) || day < kDungeonCounterRetentionDays) return;
        size_t deleted = 0;
        const auto st = dungeonCounters.PurgeBefore(day - kDungeonCounterRetentionDays,
                                                    mmo::persistence::dungeon::kMaxPurgeBatch, deleted);
        if (st == mmo::persistence::dungeon::DcStatus::Ok) dungeonCounterStats.purged += deleted;
        else dungeonCounterStats.purgeFailed++;
    }
    // Admitted characters of a new instance: the whole party (join order) or the solo character.
    std::vector<uint64_t> DungeonAdmitted(mmo::core::party::PartyId pid, int64_t charId) const
    {
        std::vector<uint64_t> out;
        if (pid) for (auto m : parties.Members(pid)) out.push_back((uint64_t)m);
        else out.push_back((uint64_t)charId);
        return out;
    }
    // Pre-check (no write): every admitted character can take one more entry. Lane dxfer: the daily quota is read
    // back from the persisted dungeon_entry_counters row of the UTC day (catalog quota; 0 = unlimited).
    enum class DungeonFit { Fit, DailyLimit, Error };
    DungeonFit DungeonEntriesFit(const std::vector<uint64_t>& who, uint32_t templateMap, mmo::world::dungeon::Difficulty diff,
                                 uint32_t day)
    {
        namespace pd = mmo::persistence::dungeon;
        const uint32_t limit = dungeonCatalog.config.dailyEntries[(size_t)diff % dungeonCatalog.config.dailyEntries.size()];
        for (uint64_t c : who)
        {
            pd::EntryCounterKey k{c, templateMap, (uint8_t)diff, day};
            if (!pd::ValidKey(k)) return DungeonFit::Error;
            pd::EntryCounterRow row;
            bool found = false;
            if (dungeonCounters.LoadCounter(k, row, found) != pd::DcStatus::Ok) return DungeonFit::Error;
            if (found && row.entries >= pd::kMaxCounterValue) return DungeonFit::Error;
#ifndef DXFER_MUTANT_NO_QUOTA_READ
            if (limit != 0 && found && row.entries >= limit) return DungeonFit::DailyLimit;
#endif
        }
        return DungeonFit::Fit;
    }
    // Persisted entries left for one character (wire 255 = unlimited); false = store refused (fail closed).
    bool DungeonPersistedEntriesLeft(uint64_t c, uint32_t templateMap, mmo::world::dungeon::Difficulty diff, uint8_t& left)
    {
        namespace pd = mmo::persistence::dungeon;
        const uint32_t limit = dungeonCatalog.config.dailyEntries[(size_t)diff % dungeonCatalog.config.dailyEntries.size()];
        if (limit == 0) { left = 255; return true; }
        uint32_t day = 0;
        int64_t utc = 0;
        if (!DungeonUtcDay(day, utc)) return false;
        pd::EntryCounterKey k{c, templateMap, (uint8_t)diff, day};
        if (!pd::ValidKey(k)) return false;
        pd::EntryCounterRow row;
        bool found = false;
        if (dungeonCounters.LoadCounter(k, row, found) != pd::DcStatus::Ok) return false;
        const uint32_t used = found ? row.entries : 0;
        left = used >= limit ? 0 : (uint8_t)(limit - used);
        return true;
    }
    void DungeonCountEntries(const std::vector<uint64_t>& who, uint32_t templateMap, mmo::world::dungeon::Difficulty diff,
                             uint32_t day, int64_t utcMs)
    {
        namespace pd = mmo::persistence::dungeon;
        for (uint64_t c : who)
        {
#ifdef DWIRE_MUTANT_NO_INCREMENT
            if (c != 0) continue;  // mutant: no entry is ever counted
#endif
            pd::EntryCounterRow out;
            const auto st = dungeonCounters.Increment(pd::EntryCounterKey{c, templateMap, (uint8_t)diff, day}, 1, 0, utcMs, out);
            if (st != pd::DcStatus::Ok)
            {
                dungeonCounterStats.incrementFailed++;
                printf("[DUNGEON] counters: entry increment refused (%s)\n", pd::DcStatusText(st));
            }
        }
    }

    bool InitDungeon(const Options& opt)
    {
        dungeonCountersRequired = false;  // AttachDungeonCounters (after persistence) decides
        dungeonObservers = DungeonReq::ObserverRegistry{};
        dungeonConns.clear();
        dungeonCtxSid.clear();
        dungeonInst.clear();
        dungeonByParty.clear();
        dungeonMgr.reset();
        dungeonStats = DungeonStats{};
        dungeonEnabled = false;
        dungeonCatalog = mmo::world::dungeon::DungeonCatalog{};
        dungeonPartyView.p = &parties;
        if (opt.dungeonCatalogPath.empty()) return true;
        mmo::world::dungeon::CatalogOptions co;
        co.knownMaps.insert(opt.mapId);
        for (const auto& d : portals.All()) { co.knownMaps.insert(d.srcMap); co.knownMaps.insert(d.map); }
        mmo::world::dungeon::DungeonCatalog cat;
        const auto res = mmo::world::dungeon::LoadCatalogFile(opt.dungeonCatalogPath, co, cat);
        if (!res.ok())
        {
            printf("[DUNGEON] catalog rejected: %s\n", res.Describe().c_str());  // never echoes file contents
            return false;
        }
        dungeonCatalog = std::move(cat);
        dungeonEnabled = dungeonCatalog.enabled;
        if (dungeonEnabled)
            dungeonMgr = std::make_unique<mmo::world::dungeon::InstanceManager>(
                [this] { return DungeonNow(); }, dungeonPartyView, dungeonCatalog.config, 1u);
        printf("[DUNGEON] catalog loaded: %zu dungeon(s), %zu key(s), enabled=%d (wire OFF: no framer profile admits 56-58)\n",
            dungeonCatalog.dungeons.size(), dungeonCatalog.keys.size(), (int)dungeonEnabled);
        return true;
    }

    // ---- per-connection context lifecycle (context = connection instance x world episode) ----
    void DungeonContextOpen(const std::shared_ptr<NetworkSession>& session)
    {
        if (!dungeonEnabled || !session) return;
        const uint32_t sid = session->sessionId;
        DungeonContextRetire(sid);  // a new episode never inherits serials, cache or observers
        DungeonConn c;
        c.ctxId = dungeonNextCtx++;
        c.session = session;
#ifndef DGS_MUTANT_NO_CAPS_GATE
        auto caps = [this](uint32_t id, uint32_t f) { return FeatureCapsAllows(id, f); };
#else
        auto caps = [](uint32_t, uint32_t) { return true; };
#endif
        c.ctx = std::make_unique<DungeonReq::Context>(sid, mapContext.mapId, caps, true);
        dungeonCtxSid[c.ctxId] = sid;
        dungeonConns[sid] = std::move(c);
        dungeonStats.contextsOpened++;
    }
    void DungeonContextRetire(uint32_t sid)
    {
        auto it = dungeonConns.find(sid);
        if (it == dungeonConns.end()) return;
        it->second.ctx->Retire();
        dungeonObservers.DropContext(it->second.ctxId);
        dungeonCtxSid.erase(it->second.ctxId);
        dungeonConns.erase(it);
        dungeonStats.contextsRetired++;
    }
    // ContextRetired / DeliveryStatus::Retired / RetireResult::CloseConnection: retire AND close the connection.
    void DungeonCloseConnection(uint32_t sid)
    {
        std::shared_ptr<NetworkSession> s;
        if (auto it = dungeonConns.find(sid); it != dungeonConns.end()) s = it->second.session.lock();
        DungeonContextRetire(sid);
        if (s) { s->Disconnect(); dungeonStats.connectionsClosed++; }
        printf("[DUNGEON] session %u: context retired on a delivery failure: connection closed\n", sid);
    }
    void DungeonCloseContexts(const std::vector<uint64_t>& ctxs)
    {
        for (uint64_t ctx : ctxs)
        {
            auto it = dungeonCtxSid.find(ctx);
            if (it != dungeonCtxSid.end()) DungeonCloseConnection(it->second);
        }
    }
    // World-episode end (portal freeze). Destination entry opens a fresh context through EnterWorld.
    void DungeonEpisodeEnd(uint32_t sid)
    {
#ifndef DGS_MUTANT_NO_TRANSFER_RETIRE
        DungeonContextRetire(sid);
#else
        (void)sid;
#endif
    }

    // ---- lane sniper: CharacterClass::Sniper (4) admission ----
    // Legacy classes 0..3 are always creatable. Sniper only from an exact DevelopmentTownV1 session (protocol 1,
    // build 5); anything else gets the existing invalid-class treatment (the request is dropped). Loading a stored
    // class-4 record is refused by ApplyRecord when the realm is town OFF, so a Build-2 session never sees class 4:
    // on a town-ON realm the Hello gate admits only (1,5), so every peer that could observe a Sniper is build 5.
    bool SniperCreateAllowed(const std::shared_ptr<NetworkSession>& session, uint8_t rawClass) const
    {
#ifdef SNIPER_MUTANT_ALLOW_BUILD2
        (void)session;
        return CharacterClassMetadata::Valid(rawClass);
#else
        return CharacterClassMetadata::SupportsClass(rawClass, TownSessionAccepted(session));
#endif
    }
    // Lane catinfo: item info for client-facing packets (1017 InventoryUpdate, 1018 EquipUpdate). Legacy database
    // first (town OFF: exactly the old lookup). Town ON + configured: fall back to the town ItemCatalog; the legacy
    // type byte is the catalog subtype mapped through the Shared adapter (TownSharedAdapter::TryMapSubtype; values
    // above Potion..Material are build-5 types, and town ON already requires build 5). Catalog has no rarity -> 0.
    // Enhancement is not reflected (legacy slots carry no item instance).
    bool LookupItemInfo(uint32_t itemId, ItemData& out) const
    {
        if (ItemDatabase::GetInstance().GetItemData(itemId, out)) return true;
#ifdef CATINFO_MUTANT_NO_FALLBACK
        return false;
#else
        if (!TownDevProfile::Enabled(townProfile) || !townSvc.Configured()) return false;
        const mmo::items::Catalog* cat = townSvc.OwnedCatalog();
        const mmo::items::CatalogItem* ci = cat ? cat->Find(itemId) : nullptr;
        if (!ci) return false;
        ItemType type = ItemType::Material;
        WeaponClass weapon = WeaponClass::None;
        if (!TownSharedAdapter::TryMapSubtype(ci->subtype, type, weapon)) return false;
        out = ItemData{};
        out.id = itemId;
        mmo::platform::CopyStr(out.name, ci->name.c_str());
        out.type = (uint8_t)type;
        out.rarity = 0;
        out.attackBonus = ci->atk; out.defenseBonus = ci->def; out.hpBonus = ci->hp; out.mpBonus = ci->mp;
        out.price = ci->buyPrice;
        return true;
#endif
    }
    // Town ON only: a town-catalog item (ids 2001+, unknown to the legacy ItemDatabase) is equipped through the
    // legacy 4-slot path after the EquipLayout class mask allows the player's class (guns: Sniper only).
    // Returns 0 = not a catalog item (legacy path), 1 = refused (handled), 2 = equip with `out`.
    // Lane equipauth: also enforces the catalog levelReq and the EquipLayout two-hand / off-hand rule (design doc
    // §3.1): a 2H weapon auto-unequips the off-hand item (legacy slot 3) into the bag, refused (403, nothing changed)
    // when the bag cannot take it; a shield onto a catalog 2H main hand is refused (403), never swapped.
    // `unequipOffHand` is set when the caller must move slot 3 to the bag after the equip succeeded (bag space and
    // ownership are already proven here, so the equip + move cannot half-apply).
    int TownCatalogEquipCheck(const std::shared_ptr<NetworkSession>& session, const PlayerEntity& player, uint32_t itemId,
                              ItemData& out, bool& unequipOffHand)
    {
        unequipOffHand = false;
        if (!TownDevProfile::Enabled(townProfile) || !townSvc.Configured()) return 0;
        const mmo::items::Catalog* cat = townSvc.OwnedCatalog();
        const mmo::items::CatalogItem* ci = cat ? cat->Find(itemId) : nullptr;
        if (!ci) return 0;
        const uint8_t allowed = mmo::items::AllowedClasses(ci->subtype);
        const auto cls = (uint32_t)player.characterClass;
        if (cls >= (uint32_t)mmo::items::kClassCount ||
            (allowed != 0 && (allowed & mmo::items::ClassBit((mmo::items::ClassId)cls)) == 0))
        {
            SendError(session, 403, "Class cannot equip this item");
            return 1;
        }
        ItemType legacy;
        switch (ci->subtype)
        {
        case mmo::items::ItemSubtype::Shield: legacy = ItemType::Shield; break;
        case mmo::items::ItemSubtype::Helmet: legacy = ItemType::Helmet; break;
        case mmo::items::ItemSubtype::ChestArmor: legacy = ItemType::Armor; break;
        default:
            if (!mmo::items::IsWeapon(ci->subtype)) return 1;  // no legacy slot for it: refused silently
            legacy = ItemType::Weapon;
        }
#ifndef EQUIPAUTH_MUTANT_NO_LEVEL
        if (player.level < ci->levelReq)
        {
            SendError(session, 403, "Level too low for this item");
            return 1;
        }
#endif
        const int source = ItemRules::FindOwned(itemId, player.inventory);
        if (source < 0) return 1;  // not owned: the legacy Equip would refuse silently too
        if (legacy == ItemType::Shield)
        {
            const mmo::items::CatalogItem* main = cat->Find(player.equipment[0].itemId);
            if (main && mmo::items::IsTwoHanded(main->subtype))
            {
                SendError(session, 403, "A two-handed weapon is equipped");
                return 1;
            }
        }
        if (mmo::items::IsTwoHanded(ci->subtype) && player.equipment[3].itemId != 0)
        {
            // Free bag slots needed: one for the off-hand item, plus one for the displaced main-hand weapon unless
            // the equipped stack (quantity 1) frees its own source slot.
            int need = 1;
            if (player.equipment[0].itemId != 0 && player.inventory[source].quantity != 1) need++;
            if (player.inventory[source].quantity == 1 && player.equipment[0].itemId == 0) need--;  // source frees
            int freeSlots = 0;
            for (int i = 0; i < MAX_INVENTORY_SLOTS; i++)
                if (player.inventory[i].itemId == 0 && player.inventory[i].quantity == 0) freeSlots++;
            if (freeSlots < need)
            {
                SendError(session, 403, "Inventory full: cannot unequip the off-hand item");
                return 1;
            }
            unequipOffHand = true;
        }
        out = ItemData{};
        out.id = itemId;
        mmo::platform::CopyStr(out.name, ci->name.c_str());
        out.type = (uint8_t)legacy;
        return 2;
    }

    // ---- DevelopmentTownV1 (lane twire) ----
    bool InitTown(const Options& opt)
    {
        // lane catinfo: a previous town-ON run of this (singleton) server leaves no catalog hook behind.
        if (townCatalogHookGuard.mine && TownCatalogStatHook() == townCatalogHookGuard.mine) TownCatalogStatHook() = nullptr;
        townCatalogHookGuard.mine = nullptr;
        if (!opt.npcsPath.empty())
        {
            mmo::world::NpcRegistry::Config cfg;
            cfg.mapSizes[mapContext.mapId] = { world::W(), world::H() };
            const auto r = townNpcs.LoadFile(opt.npcsPath, cfg);
            if (!r.ok())
            {
                printf("[TOWN] --npcs %s refused: %s\n", opt.npcsPath.c_str(), r.Describe().c_str());
                return false;
            }
            if (edinburghOutskirtsEnabled) for (const auto& npc : townNpcs.All()) {
                if (npc.map == EdinburghOutskirtsLayout::MapId && npc.id >= 1001 && npc.id <= 1012 &&
                    !EdinburghOutskirtsLayout::SafePosition(npc.x,npc.y)) {
                    printf("[OUTSKIRTS] use the translated town_npcs_outskirts.txt table\n"); return false;
                }
            }
            printf("[TOWN] npcs loaded: %zu (map %u: %zu)\n", townNpcs.Size(), mapContext.mapId,
                   townNpcs.OnMap(mapContext.mapId).size());
        }
        if (TownAdvDevProfile::Enabled(townAdvProfile) && !TownDevProfile::Enabled(townProfile))
        {
            printf("[TOWN] --net-dev-town-v2 requires --net-dev-town-v1\n");
            return false;
        }
        if (!TownDevProfile::Enabled(townProfile)) return true;
        if (opt.npcsPath.empty() || opt.townCatalogPath.empty())
        {
            printf("[TOWN] --net-dev-town-v1 requires --npcs FILE and --town-catalog FILE\n");
            return false;
        }
        // lane twstore: town data lives in a SQLite-only store (TownItemStore); there is no PostgreSQL town store.
        // Refused HERE, before any database is opened (nothing is connected or written).
        {
            const auto kind = mmo::store::ParseBackendUrl(opt.dbPath).kind;
            if (kind != mmo::store::BackendKind::Sqlite)
            {
                printf("[TOWN] --net-dev-town-v1 refused: the %s backend has no town store (points / shop receipts); "
                       "use a SQLite --db or start without --net-dev-town-v1\n",
                       kind == mmo::store::BackendKind::Postgres ? "PostgreSQL" : "configured");
                return false;
            }
        }
        std::string err;
        if (!townSvc.LoadCatalog(opt.townCatalogPath, err))
        {
            printf("[TOWN] --town-catalog %s refused: %s\n", opt.townCatalogPath.c_str(), err.c_str());
            return false;
        }
        // The DB wallet is attached after persistence (AttachTownStore); until then Load fails (Unavailable).
        townDbWallet.Reset(nullptr);
        if (!townSvc.Configure(&townNpcs, townSvc.OwnedCatalog(), &townDbWallet, mapContext.mapId, AOI_CELL))
        {
            printf("[TOWN] npc table / catalog not expressible on the DevelopmentTownV1 wire\n");
            return false;
        }
        townCatalogHookGuard.mine = townSvc.OwnedCatalog();  // lane catinfo: equipped catalog items give stats
        TownCatalogStatHook() = townCatalogHookGuard.mine;
        return InitTownAdv(opt);
    }
    // lane server6. V2 needs the V1 town services (it reuses their NPC table, dialogs and store) and a companion catalog.
    bool InitTownAdv(const Options& opt)
    {
        if (!TownAdvDevProfile::Enabled(townAdvProfile)) return true;
        if (opt.companionCatalogPath.empty())
        {
            printf("[TOWN] --net-dev-town-v2 requires --companion-catalog FILE\n");
            return false;
        }
        std::string err;
        mmo::items::companions::CompanionCatalog cat;
        if (!mmo::items::companions::LoadCompanionCatalogFile(opt.companionCatalogPath, cat, err))
        {
            printf("[TOWN] --companion-catalog %s refused: %s\n", opt.companionCatalogPath.c_str(), err.c_str());
            return false;
        }
        townCompanions = std::move(cat);
        return true;
    }
    // lane twstore. Decision: town ON must NOT run without its store, so any failure refuses startup (exit 2) rather
    // than serving a shop whose points / receipts would be lost. Profile OFF: returns true, opens nothing.
    bool AttachTownStore()
    {
        DetachTownStore();
        if (!TownDevProfile::Enabled(townProfile)) return true;
        std::string err;
        townDbConn = mmo::store::OpenCappedSqliteHandle(dbPath, dungeonStoreOptions, err);  // same capped rules
        if (!townDbConn)
        {
            printf("[TOWN] store: capped open refused (%s): startup refused\n", err.c_str());
            return false;
        }
        const auto st = townItems.Attach(townDbConn->Handle());
        if (st != mmo::persistence::town::TwStatus::Ok)
        {
            printf("[TOWN] store: attach refused (%s): startup refused\n", mmo::persistence::town::TwStatusText(st));
            DetachTownStore();
            return false;
        }
        townDbWallet.Reset(&townItems);
        if (TownAdvDevProfile::Enabled(townAdvProfile) &&
            !townAdv.Configure(&townNpcs, &townCompanions, &townItems, mapContext.mapId))
        {
            printf("[TOWN] store: DevelopmentTownV2 services refused: startup refused\n");
            DetachTownStore();
            return false;
        }
        printf("[TOWN] store attached (schema %d): points + shop receipts persisted; gold stays the character row\n",
            mmo::persistence::town::kTownItemsSchemaVersion);
        return true;
    }
    void DetachTownStore()
    {
        townDbWallet.Reset(nullptr);
        townItems.Detach();
        townDbConn.reset();
    }
    bool OutskirtsSessionAccepted(const std::shared_ptr<NetworkSession>& session) const
    {
        if (!edinburghOutskirtsEnabled || !session) return false;
        const auto it = helloStates.find(session->sessionId);
        return it != helloStates.end() && it->second.phase == HelloPhase::Accepted &&
            it->second.session.lock().get() == session.get() &&
            EdinburghOutskirtsProfile::SessionAccepted(EdinburghOutskirtsProfile::Profile::DevelopmentEdinburghV1,
                EdinburghOutskirtsProfile::kClientBuild,it->second.acceptedProtocol,it->second.acceptedClientBuild);
    }
    bool TownSessionAccepted(const std::shared_ptr<NetworkSession>& session) const
    {
        if (!session || !TownDevProfile::Enabled(townProfile)) return false;
        const auto it = helloStates.find(session->sessionId);
        return it != helloStates.end() && it->second.phase == HelloPhase::Accepted &&
            it->second.session.lock().get() == session.get() &&
            (OutskirtsSessionAccepted(session) || TownDevProfile::SessionAccepted(townProfile, it->second.acceptedProtocol, it->second.acceptedClientBuild) ||
             TownAdvDevProfile::SessionAccepted(townAdvProfile, it->second.acceptedProtocol, it->second.acceptedClientBuild));
    }
    // lane server6: the session's Hello was accepted with the exact DevelopmentTownV2 tuple (protocol 1, build 6).
    bool TownAdvSession(const std::shared_ptr<NetworkSession>& session) const
    {
        if (!session || !TownAdvDevProfile::Enabled(townAdvProfile)) return false;
        const auto it = helloStates.find(session->sessionId);
        if (it == helloStates.end() || it->second.phase != HelloPhase::Accepted ||
            it->second.session.lock().get() != session.get()) return false;
#ifdef SERVER6_MUTANT_BUILD5_SEES_GODDESS
        return TownSessionAccepted(session);  // mutant: any town session (build 5 too) is treated as build 6
#else
        return OutskirtsSessionAccepted(session) ||
            TownAdvDevProfile::SessionAccepted(townAdvProfile, it->second.acceptedProtocol, it->second.acceptedClientBuild);
#endif
    }
    static mmo::town::PlayerView TownView(const PlayerEntity& p)
    {
        mmo::town::PlayerView v;
        v.characterId = p.characterDbId;
        v.map = 0;  // set by the caller (this process's map)
        v.x = p.x;
        v.y = p.y;
        v.alive = p.hp > 0;
        return v;
    }
    void SendTownFrames(const std::shared_ptr<NetworkSession>& session, const mmo::town::OutFrames& out)
    {
        if (!session || !session->IsLive()) return;
        const bool adv = TownAdvSession(session);  // lane server6: a build-6 session uses the V2 outbound gate
        for (const auto& f : out)
        {
            // Every emitted frame passes the Shared outbound syntax gate (exact opcode + size).
            if (adv ? !TownAdvDevProfile::AllowsServerFrame(townAdvProfile, f.opcode, f.body.size())
                    : !TownFeatureProfile::AllowsServerFrame(townProfile, TownDevProfile::kClientBuild, f.opcode, f.body.size()))
            {
                townSendRefused++;
                continue;
            }
            SendPacket(session, (PacketType)f.opcode, f.body.data(), f.body.size());
        }
    }
    void TownWorldEnter(const std::shared_ptr<NetworkSession>& session, PlayerEntity& player)
    {
        if (!townSvc.Configured() || !TownSessionAccepted(session)) return;
        auto v = TownView(player);
        v.map = mapContext.mapId;
        mmo::town::ArrayInventoryPort<InventorySlot> inv(player.inventory, MAX_INVENTORY_SLOTS);
        townSvc.Open(session->sessionId, v, player.gold, inv);
        if (TownAdvSession(session) && townAdv.Configured())  // lane server6
        {
            townSvc.SetAdvanced(session->sessionId, true);
            mmo::town::OutFrames out;
            townAdv.Open(session->sessionId, player.characterDbId, TownEpochMs(), out);
            SendTownFrames(session, out);
        }
    }
    // Lane outbox (R-64). Applies, in seq order, every undelivered outbox row of the character to its freshly loaded
    // DB state and resets its mark list to exactly those rows (TownOutbox.h has the exactly-once argument). Precondition:
    // `p` holds the DB row as loaded (world entry / stale reload): login is refused while an earlier snapshot of the
    // account is unsafe, and posted ones precede the load on the serial worker, so the loaded row and the flags agree.
    // Returns true when the mark list is non-empty (the caller queues a snapshot). Town OFF / store closed: no-op.
    bool TownOutboxReplay(PlayerEntity& p)
    {
        if (!TownDevProfile::Enabled(townProfile) || !townItems.IsOpen() || p.characterDbId <= 0) return false;
        townOutboxMarks.erase(p.characterDbId);
        std::vector<mmo::persistence::town::OutboxEntry> rows;
        const auto st = townItems.ListUndeliveredOutbox((uint64_t)p.characterDbId, rows);
        if (st != mmo::persistence::town::TwStatus::Ok)
        {
            townOutboxStats.listErrors++;  // nothing applied, nothing marked: the rows stay for the next entry
            printf("[TOWN] outbox: list for character %lld failed (%s): undelivered rows kept\n",
                (long long)p.characterDbId, mmo::persistence::town::TwStatusText(st));
            return false;
        }
        std::vector<std::string> marks;
        mmo::town::ArrayInventoryPort<InventorySlot> inv(p.inventory, MAX_INVENTORY_SLOTS);
        for (const auto& row : rows)
        {
            if (marks.size() >= kTownOutboxMarkCap) break;  // the rest replays at the next entry
            const auto r = mmo::town::outbox::Apply(inv, p.gold, row.goldDelta, row.delivery);
            switch (r.outcome)
            {
            case mmo::town::outbox::Outcome::Applied: townOutboxStats.applied++; marks.push_back(row.opId); break;
            case mmo::town::outbox::Outcome::Void: townOutboxStats.voided++; marks.push_back(row.opId); break;
            case mmo::town::outbox::Outcome::Blocked: townOutboxStats.blocked++; break;
            default: townOutboxStats.invalid++; break;
            }
            townOutboxStats.goldShortfall += (uint64_t)r.goldShortfall;
            townOutboxStats.goldOverflow += (uint64_t)r.goldOverflow;
            printf("[TOWN] outbox: character %lld op %s seq %lld %s (gold delta %lld, shortfall %lld, overflow %lld)\n",
                (long long)p.characterDbId, row.opId.c_str(), (long long)row.seq, mmo::town::outbox::OutcomeText(r.outcome),
                (long long)row.goldDelta, (long long)r.goldShortfall, (long long)r.goldOverflow);
        }
        if (marks.empty()) return false;
        townOutboxMarks[p.characterDbId] = std::move(marks);
        return true;
    }
    // An Ok save reply: the ids it carried are durably marked (same transaction as its gold + inventory).
    void TownOutboxAcked(int64_t characterDbId, const std::vector<std::string>& ops)
    {
        if (ops.empty()) return;
        auto it = townOutboxMarks.find(characterDbId);
        if (it == townOutboxMarks.end()) return;
        auto& v = it->second;
        for (const auto& id : ops)
        {
            const auto f = std::find(v.begin(), v.end(), id);
            if (f != v.end()) { v.erase(f); townOutboxStats.acked++; }
        }
        if (v.empty()) townOutboxMarks.erase(it);
    }
    void TownEnd(uint32_t sid, TownServicesWire::CloseReason reason)
    {
        townAdv.End(sid);  // lane server6 (no-op when absent)
        if (!townSvc.Has(sid)) return;
        mmo::town::OutFrames out;
        townSvc.End(sid, reason, &out);
        SendTownFrames(NetworkManager::GetInstance().GetSession(sid), out);
    }
    void TownObserveAll()
    {
        if (!townSvc.Configured()) return;
        PlayerManager::GetInstance().ForEachPlayer([&](uint32_t sid, PlayerEntity& p) {
            if (!p.characterCreated || !townSvc.Has(sid) || portalFrozen.count(sid)) return;
            auto v = TownView(p);
            v.map = mapContext.mapId;
            mmo::town::OutFrames out;
            townSvc.Observe(sid, v, out);
            if (townAdv.Has(sid)) townAdv.Tick(sid, TownEpochMs(), out);  // lane server6
            if (!out.empty()) SendTownFrames(NetworkManager::GetInstance().GetSession(sid), out);
        });
    }
    // true = consumed. false = not 81..84, profile off, or not an exact (1,5) session: the legacy path continues.
    bool TownDispatch(const std::shared_ptr<NetworkSession>& session, uint16_t type, const char* payload, size_t size)
    {
        if (type < TownServicesWire::kInteractOpcode || type > TownServicesWire::kSellOpcode) return false;
        if (!townSvc.Configured() || !TownDevProfile::AllowsClientFrame(townProfile, type, size) ||
            !TownSessionAccepted(session))
            return false;
        auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        if (!player || !player->characterCreated || !townSvc.Has(session->sessionId)) return false;
        townSvc.SyncLegacyGold(session->sessionId, player->gold);
        auto v = TownView(*player);
        v.map = mapContext.mapId;
        mmo::town::OutFrames out;
        std::vector<int> changed;
        mmo::town::ArrayInventoryPort<InventorySlot> inv(player->inventory, MAX_INVENTORY_SLOTS);
        switch (type)
        {
        case TownServicesWire::kInteractOpcode:
        {
            const auto r = townSvc.Interact(session->sessionId, v, payload, size, out);
            // lane server6: a fresh PetShop dialog (1112) is followed by the 1110 pet catalog.
            if (r == mmo::town::InteractOutcome::Opened && townAdv.Has(session->sessionId))
                if (const auto* n = townNpcs.ById(townSvc.OpenNpc(session->sessionId));
                    n && n->kind == mmo::world::NpcKind::PetShop)
                    townAdv.AppendCatalog(n->id, townSvc.OpenContext(session->sessionId), out);
            if (r == mmo::town::InteractOutcome::OutOfRange) SendError(session, 403, "NPC out of range");
            else if (r == mmo::town::InteractOutcome::UnknownNpc) SendError(session, 404, "NPC not found");
            else if (r == mmo::town::InteractOutcome::Dead || r == mmo::town::InteractOutcome::NoService)
                SendError(session, 403, "NPC unavailable");
            break;
        }
        case TownServicesWire::kCloseRequestOpcode:
            townSvc.CloseRequest(session->sessionId, payload, size, out);
            break;
        case TownServicesWire::kBuyOpcode:
        case TownServicesWire::kSellOpcode:
            if (saves->IsHeld(player->characterDbId))
            {
                SendError(session, 503, "Character is resynchronizing, try again");
                return true;
            }
            if (RefuseIfWorldGrantBusy(session, *player)) return true;
            {
                // lane outbox: too many deliveries not yet marked by a durable snapshot (saves failing): refuse.
                const auto m = townOutboxMarks.find(player->characterDbId);
                if (m != townOutboxMarks.end() && m->second.size() >= kTownOutboxMarkCap)
                {
                    SendError(session, 503, "Saving, try again");
                    return true;
                }
            }
            (void)townDbWallet.TakeCommittedOp();  // nothing stale
            if (type == TownServicesWire::kBuyOpcode)
                townSvc.Buy(session->sessionId, v, inv, player->gold, payload, size, out, changed);
            else
                townSvc.Sell(session->sessionId, v, inv, player->gold, payload, size, out, changed);
            {
                // lane outbox: the committed op's delivery is now in memory; the snapshot queued below marks it.
                std::string op = townDbWallet.TakeCommittedOp();
                if (!op.empty()) townOutboxMarks[player->characterDbId].push_back(std::move(op));
            }
            break;
        default: return false;
        }
        // lane twstore: a committed Buy / Sell (receipt + points already durable) queues the legacy snapshot at once,
        // shrinking the window in which gold / inventory exist only in memory (RESULT.md: residual crash window).
        if (!changed.empty()) SaveCharacter(session->sessionId, *player);
        SendTownFrames(session, out);
        for (const int slot : changed) SendInventorySlot(session, *player, slot);  // legacy inventory view
        if (!changed.empty()) SendPlayerUpdateIfChanged(session, *player);
        if (!changed.empty()) TownEquipmentSnapshot(session, *player, true);  // lane eqsnap: only if equipment changed
        return true;
    }
    uint64_t townSendRefused = 0;  // outbound frames dropped by the Shared server-frame gate (must stay 0)

    // ---- lane eqsnap: S2C 1107 Equipment (DevelopmentTownV1, town ON + exact (1,5) session only) ----
    // Built from the authoritative legacy slots via TownItemRules::LegacySlotToTown (0 MainHand, 1 Chest, 2 Helmet,
    // 3 OffHand). Legacy 4/5 map to Invalid: never guessed, never encoded (left empty), still preserved in the
    // legacy model. Instance uid: the TownItemStore uid when the stored equipment row has the same item in the same
    // slot; otherwise a session-scoped uid (like TownWireService inventory uids) from a disjoint range (bit 62 set)
    // so it can never collide with store uids or inventory uids. Kept while the same item stays in the slot.
    // quantity 1, enhance / sockets / gems / expiry 0 (legacy slots carry no instance data). Revision: per session,
    // starts at 1, +1 per sent snapshot. Encoded only by the Shared codec (Encode refusal -> nothing sent, counted).
    struct TownEqSnapState
    {
        uint64_t revision = 0;
        std::array<uint32_t, MAX_EQUIP_SLOTS> item{};
        std::array<uint64_t, MAX_EQUIP_SLOTS> uid{};
        TownServicesWire::EquipmentBody last{};
        bool sent = false;
    };
    std::unordered_map<uint32_t, TownEqSnapState> townEqSnap;
    uint64_t townEqNextUid = (1ull << 62);
    uint64_t townEqEncodeRefused = 0;  // must stay 0
    void TownEquipmentWorldEnter(const std::shared_ptr<NetworkSession>& session, PlayerEntity& player)
    {
        if (!session) return;
        townEqSnap.erase(session->sessionId);  // world entry: fresh revision / uid state
        TownEquipmentSnapshot(session, player, false);
    }
    // onlyIfChanged: Buy / Sell (send only when the entries differ from the last sent snapshot).
    void TownEquipmentSnapshot(const std::shared_ptr<NetworkSession>& session, const PlayerEntity& player, bool onlyIfChanged)
    {
        if (!townSvc.Configured() || !TownSessionAccepted(session)) return;  // town OFF / Build-2: never 1107
        auto& st = townEqSnap[session->sessionId];
        mmo::persistence::town::EquipArray stored{};
        bool storedOk = false;
        if (townItems.IsOpen() && player.characterDbId > 0)
            storedOk = townItems.LoadEquipment((uint64_t)player.characterDbId, stored) ==
                mmo::persistence::town::TwStatus::Ok;
        TownServicesWire::Equipment eq{};
        for (int i = 0; i < MAX_EQUIP_SLOTS; i++)
        {
            const uint32_t itemId = player.equipment[i].itemId;
            const EquipSlotId slot = TownItemRules::LegacySlotToTown((uint32_t)i);
            if (itemId == 0 || slot == EquipSlotId::Invalid) { st.item[i] = 0; st.uid[i] = 0; continue; }
            if (st.item[i] != itemId || st.uid[i] == 0)
            {
                const auto& row = stored[(size_t)slot];
                st.uid[i] = (storedOk && row.itemId == itemId && row.uid != 0) ? row.uid : townEqNextUid++;
                st.item[i] = itemId;
            }
            auto& e = eq.entries[(size_t)slot];
            e.instanceUid = st.uid[i];
            e.itemId = itemId;
            e.quantity = 1;
        }
        eq.revision = st.revision + 1;
        TownServicesWire::EquipmentBody body{};
        if (!TownServicesWire::Encode(eq, body)) { townEqEncodeRefused++; return; }
        // Entries compared as encoded bytes after version(1) + revision(8): no struct padding involved.
        if (onlyIfChanged && st.sent && std::equal(body.begin() + 9, body.end(), st.last.begin() + 9)) return;
        st.revision = eq.revision;
        st.last = body;
        st.sent = true;
        mmo::town::OutFrames out;
        mmo::town::OutFrame f;
        f.opcode = TownServicesWire::kEquipmentOpcode;
        f.body.assign(body.begin(), body.end());
        out.push_back(std::move(f));
        SendTownFrames(session, out);  // passes the Shared server-frame gate
    }
    // ---- lane server6: DevelopmentTownV2 C2S 85..88 ----
    // Pet expiry / roster epoch: wall-clock epoch ms (never mixed with the monotonic NowMs()).
    static uint64_t TownEpochMs()
    {
        return (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
    }
    // true = consumed. false = not 85..88, profile off, or not an exact (1,6) session: the legacy path continues.
    bool TownAdvDispatch(const std::shared_ptr<NetworkSession>& session, uint16_t type, const char* payload, size_t size)
    {
        if (type < TownAdvancedWire::kGoddessRestoreOpcode || type > TownAdvancedWire::kPetDismissOpcode) return false;
        if (!townAdv.Configured() || !TownAdvDevProfile::AllowsClientFrame(townAdvProfile, type, size) ||
            !TownAdvSession(session))
            return false;
        auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        if (!player || !player->characterCreated || !townAdv.Has(session->sessionId) || !townSvc.Has(session->sessionId))
            return false;
        const uint32_t sid = session->sessionId;
        const uint64_t epoch = TownEpochMs();
        mmo::town::OutFrames out;
        switch (type)
        {
        case TownAdvancedWire::kGoddessRestoreOpcode:
        {
            mmo::town::GoddessSubject subj;
            subj.characterId = (uint64_t)player->characterDbId;
            subj.map = mapContext.mapId;
            subj.x = player->x; subj.y = player->y;
            subj.alive = player->hp > 0 && !player->vitals.dead;
            const uint64_t now = mmo::platform::NowMs();
            bool aggroed = false;
            for (const MonsterEntity& m : MonsterManager::GetInstance().GetMonsters())
                if (m.isAlive && m.aggroTarget == sid) { aggroed = true; break; }
            subj.aggroed = aggroed;
            subj.hadCombat = player->lastAttackTime != 0;
            subj.lastCombatMs = player->lastAttackTime;
            subj.hp = player->hp; subj.hpMax = player->currentStats.maxHp;
            subj.mp = player->mp; subj.mpMax = player->currentStats.maxMp;
            subj.ailments = 0;  // no server-side ailment state exists yet
            subj.gold = player->gold;
            mmo::town::GoddessOutcome applied;
            townAdv.Restore(sid, subj, townSvc.OpenNpc(sid), townSvc.OpenContext(sid), payload, size, now, out, applied);
            if (applied.result == mmo::town::GoddessResult::Ok)  // authoritative vitals path; 1108 is a notification
            {
                ChangeVitals(sid, *player, (int64_t)applied.hp - player->hp, (int64_t)applied.mp - player->mp,
                             mmo::core::vitals::HpSource::Other);
                SendTownFrames(session, out);
                SendPlayerUpdateIfChanged(session, *player);
                return true;
            }
            break;
        }
        case TownAdvancedWire::kPetBuyOpcode:
        {
            if (saves->IsHeld(player->characterDbId))
            {
                SendError(session, 503, "Character is resynchronizing, try again");
                return true;
            }
            mmo::town::AdvPlayer ap{ mapContext.mapId, player->x, player->y, player->hp > 0 && !player->vitals.dead };
            const uint32_t gold = player->gold;
            townAdv.Buy(sid, ap, townSvc.OpenNpc(sid), townSvc.OpenContext(sid), payload, size, epoch,
                [&](mmo::town::Wallet& w, uint64_t& rev) { return townSvc.ReloadWallet(sid, gold, w, rev); }, out);
            break;
        }
        case TownAdvancedWire::kPetSummonOpcode:
            townAdv.Summon(sid, player->hp > 0 && !player->vitals.dead, payload, size, epoch, out);
            break;
        case TownAdvancedWire::kPetDismissOpcode:
            townAdv.Dismiss(sid, payload, size, epoch, out);
            break;
        default: return false;
        }
        SendTownFrames(session, out);
        return true;
    }

    // ---- dispatch ----
    // The connection instance's Hello was accepted with the exact DevelopmentDungeonV1 tuple.
    bool DungeonSessionAccepted(const std::shared_ptr<NetworkSession>& session) const
    {
        if (!session || !DungeonDevProfile::Enabled(dungeonProfile)) return false;
        const auto it = helloStates.find(session->sessionId);
        return it != helloStates.end() && it->second.phase == HelloPhase::Accepted &&
            it->second.session.lock().get() == session.get() &&
            DungeonDevProfile::SessionAccepted(dungeonProfile, it->second.acceptedProtocol, it->second.acceptedClientBuild);
    }
    bool DungeonProfileAllowsFrame(const std::shared_ptr<NetworkSession>& session, uint16_t type, size_t size) const
    {
#ifdef MMO_GAMESERVER_TEST_SEAM
        if (dungeonTestProfileAllows)
            return (type == DungeonWire::kEnterOpcode && size == DungeonWire::kEnterSize) ||
                ((type == DungeonWire::kResetOpcode || type == DungeonWire::kLeaveOpcode) && size == DungeonWire::kSeqReqSize);
#endif
        // DevelopmentDungeonV1 (default Disabled): C2S 56 exactly 24 B from an exact-tuple session. 57/58: none.
        return DungeonDevProfile::AllowsClientFrame(dungeonProfile, type, size) && type == DungeonWire::kEnterOpcode &&
            DungeonSessionAccepted(session);
    }
    // true = consumed (any reply decided here); false = not a dungeon frame or a gate failed: existing path.
    bool DungeonDispatch(const std::shared_ptr<NetworkSession>& session, uint16_t type, const char* payload, size_t size)
    {
        if (type != DungeonWire::kEnterOpcode && type != DungeonWire::kResetOpcode && type != DungeonWire::kLeaveOpcode)
            return false;
        if (!dungeonEnabled) return false;
        const uint32_t sid = session->sessionId;
#ifndef DGS_MUTANT_NO_CAPS_GATE
        if (!FeatureCapsAllows(sid, ClientFeatureCapabilities::DungeonV1)) { dungeonStats.gateDropped++; return false; }
#endif
        if (!DungeonProfileAllowsFrame(session, type, size)) { dungeonStats.gateDropped++; return false; }
        auto it = dungeonConns.find(sid);
        if (it == dungeonConns.end() || it->second.session.lock().get() != session.get()) { dungeonStats.gateDropped++; return false; }
        PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(sid);
        if (!p || p->characterDbId <= 0) { dungeonStats.gateDropped++; return false; }
        DungeonHandle(it->second, *p, type, (const std::uint8_t*)payload, size);
        return true;
    }
    void DungeonHandle(DungeonConn& c, PlayerEntity& p, uint16_t type, const std::uint8_t* payload, size_t size)
    {
        using namespace DungeonWire;
        DungeonReq::Op op = DungeonReq::Op::Enter;
        EnterReq enter;
        SeqReq seqReq;
        Decode dec;
        uint32_t requestId = 0;
        if (type == kEnterOpcode) { dec = DecodeEnter(payload, size, enter); requestId = enter.requestId; }
        else
        {
            op = type == kResetOpcode ? DungeonReq::Op::Reset : DungeonReq::Op::Leave;
            dec = DecodeSeqReq(payload, size, seqReq);
            requestId = seqReq.requestId;
        }
        if (dec == Decode::Drop) { dungeonStats.malformed++; return; }  // §3: version / id 0 / size: no reply
        const int64_t now = DungeonNow();
        while (!c.recent.empty() && now - c.recent.front() >= 1000) c.recent.pop_front();
        if (c.recent.size() >= 4) { dungeonStats.rateDropped++; return; }  // §3: dropped, H not advanced
        c.recent.push_back(now);
        dungeonStats.handled++;
        const DungeonReq::Bytes body(payload, payload + size);
        Result base;
        base.op = std::uint8_t(op);
        base.requestId = requestId;
        if (type == kEnterOpcode) { base.templateMap = enter.templateMap; base.difficulty = enter.difficulty; }
        else base.instanceSeq = seqReq.instanceSeq;
        auto reply = [&](Status st) {
            Result r = base;
            r.status = st;
            r.retryAfterMs = RetryAfterMs(st);
            return EncodeResult(r);
        };
        const auto ad = c.ctx->OnRequest(op, requestId, body);
        switch (ad.admit)
        {
        case DungeonReq::Admit::Replay: DungeonQueue(c, kResultOpcode, ad.replay); return;  // byte-identical
        case DungeonReq::Admit::ServerBusy: DungeonQueue(c, kResultOpcode, reply(Status::ServerBusy)); return;  // not cached
        case DungeonReq::Admit::Reused: DungeonQueue(c, kResultOpcode, reply(Status::RequestIdReused)); return;  // not cached
        case DungeonReq::Admit::Accepted: break;
        default: return;  // NotAllowed / Retired / Malformed / Exhausted / StaleDrop / Coalesced: no reply
        }
        DungeonWire::Bytes result;
        if (dec == Decode::BadRequest) result = reply(Status::BadRequest);
        else if (type == kEnterOpcode) result = DungeonEnter(c, p, enter, base);
        else result = DungeonSeqOp(p, op, seqReq, base);
        c.ctx->Complete(requestId, result);
        DungeonQueue(c, kResultOpcode, result);
        DungeonRunPendingTransfers();  // `c` may be retired from here on
    }
    static mmo::world::dungeon::Difficulty DungeonDifficulty(std::uint8_t d)
    {
        using D = mmo::world::dungeon::Difficulty;
        switch (d) { case 1: return D::Hard; case 2: return D::Hell; case 3: return D::BossRush; default: return D::Normal; }
    }
    static std::uint8_t DungeonWireDifficulty(mmo::world::dungeon::Difficulty d)
    {
        using D = mmo::world::dungeon::Difficulty;
        switch (d) { case D::Hard: return 1; case D::Hell: return 2; case D::BossRush: return 3; case D::Normal: return 0; }
        return 0;
    }
    DungeonWire::Status DungeonMapStatus(mmo::world::dungeon::Status s)
    {
        const auto w = DungeonWire::FromModel(s);
        if (w == DungeonWire::Status::ServerBusy && s != mmo::world::dungeon::Status::TableFull) dungeonStats.unmappedStatus++;
        return w;
    }
    static bool DungeonActive(mmo::world::dungeon::State s)
    {
        return s == mmo::world::dungeon::State::Allocating || s == mmo::world::dungeon::State::Open;
    }
    // §4.1 order after the wire / requestId steps: (c) AlreadyInside, (d) 1 entrance, 2 catalog, 3 expected context,
    // 4 resolve, 5 Allocating -> Pending + observer, 6 Open -> ticket + transfer (not wired: ServerBusy, fail-closed).
    DungeonWire::Bytes DungeonEnter(DungeonConn& c, PlayerEntity& p, const DungeonWire::EnterReq& q, DungeonWire::Result r)
    {
        using namespace DungeonWire;
        namespace dg = mmo::world::dungeon;
        const int64_t charId = p.characterDbId;
        const dg::Difficulty diff = DungeonDifficulty(q.difficulty);
        auto finish = [&](Status st) { r.status = st; r.retryAfterMs = RetryAfterMs(st); return EncodeResult(r); };
        // Lane dwire: DevelopmentDungeonV1 needs the persisted counters; detached (attach failed / PostgreSQL) -> closed.
        if (dungeonCountersRequired && !dungeonCounters.IsOpen())
        {
            dungeonCounterStats.refusedDetached++;
            return finish(Status::ServerBusy);
        }
        // (c) AlreadyInside: authoritative membership of an active instance (no entrance check: inside != at entrance).
        for (const auto& [seq, meta] : dungeonInst)
        {
            const dg::DungeonInstance* in = dungeonMgr->Find(seq);
            if (!in || !DungeonActive(in->state) || in->FindMember((std::uint64_t)charId) < 0) continue;
            r.instanceSeq = seq;
            if (in->templateMap != q.templateMap || in->difficulty != diff)
            {
                r.templateMap = in->templateMap;
                r.difficulty = DungeonWireDifficulty(in->difficulty);
                return finish(Status::PartyHasInstance);
            }
            r.entriesLeft = dungeonMgr->EntriesLeft((std::uint64_t)charId, q.templateMap, diff);
            DungeonSendState(c, seq, DungeonReq::Event::Snapshot);  // §4.6.3 Q9: extra Snapshot, never cached
            return finish(Status::AlreadyInside);
        }
        // 1. entrance: this map hosts a dungeon entrance and the player's authoritative position is inside that
        // dungeon's entrance zone (catalog "dungeon T E x y r"; no zone = the whole map, lane dgs behaviour).
        const uint32_t here = mapContext.mapId;
        bool entrance = false, inCatalog = false;
        for (const auto& d : dungeonCatalog.dungeons)
        {
            if (d.entranceMap != here) continue;
#ifndef DADMIT_MUTANT_NO_ZONE_CHECK
            if (!d.InEntranceZone(p.x, p.y)) continue;
#endif
            entrance = true;
            if (d.templateMap == q.templateMap) inCatalog = true;
        }
        if (!entrance) return finish(Status::NotAtEntrance);
        // 2. catalog: templateMap of THIS entrance; difficulty enabled.
        if (!inCatalog) return finish(Status::BadRequest);
        if ((dungeonCatalog.config.enabledDifficultyMask & (1u << q.difficulty)) == 0) return finish(Status::DifficultyDisabled);
        r.entriesLeft = dungeonMgr->EntriesLeft((std::uint64_t)charId, q.templateMap, diff);
        if (DungeonCountersReady() && !DungeonPersistedEntriesLeft((uint64_t)charId, q.templateMap, diff, r.entriesLeft))
        {
            dungeonCounterStats.entryRefused++;
            return finish(Status::ServerBusy);  // lane dxfer: the persisted counter is the quota authority; unreadable -> closed
        }
        // 3. expected context (optimistic; identity is always derived server-side).
        const mmo::core::party::PartyId pid = parties.PartyOf(charId);
        if (q.expectedPartyId != (std::uint64_t)pid || q.expectedPartyGen != 0) return finish(Status::ContextChanged);
        // 4. resolve the party's (or solo character's) active instance.
        const auto key = pid ? std::make_pair((uint64_t)pid, (int64_t)0) : std::make_pair((uint64_t)0, charId);
        uint32_t seq = 0;
        if (auto it = dungeonByParty.find(key); it != dungeonByParty.end())
        {
            const dg::DungeonInstance* in = dungeonMgr->Find(it->second);
            if (in && DungeonActive(in->state)) seq = it->second;
            else dungeonByParty.erase(it);
        }
        if (seq)
        {
            const dg::DungeonInstance* in = dungeonMgr->Find(seq);
            r.instanceSeq = seq;
            if (in->templateMap != q.templateMap || in->difficulty != diff)
            {
                r.templateMap = in->templateMap;
                r.difficulty = DungeonWireDifficulty(in->difficulty);
                return finish(Status::PartyHasInstance);
            }
        }
        else
        {
            if (!(q.flags & kFlagCreateIfNone)) return finish(Status::NoSuchInstance);
            if (pid && parties.Leader(pid) != charId) return finish(Status::NoSuchInstance);
            dg::CreateRequest cr;
            cr.accountId = (std::uint64_t)p.accountDbId;
            cr.leaderCharacterId = (std::uint64_t)charId;
            cr.partyId = pid;
            cr.partyGeneration = 0;
            cr.templateMap = q.templateMap;
            cr.difficulty = diff;
            std::vector<uint64_t> admitted;
            uint32_t day = 0;
            int64_t utcMs = 0;
            if (DungeonCountersReady())
            {
                // Lane dwire: overflow pre-check, then the instance id from the persisted allocator (never reused;
                // a seq burned by a refused Create below is simply skipped). Any refusal fails closed.
                namespace pd = mmo::persistence::dungeon;
                admitted = DungeonAdmitted(pid, charId);
                const DungeonFit fit = DungeonUtcDay(day, utcMs) ? DungeonEntriesFit(admitted, q.templateMap, diff, day)
                                                                 : DungeonFit::Error;
                if (fit == DungeonFit::DailyLimit)
                {
                    dungeonCounterStats.quotaRefused++;  // persisted quota of the UTC day: survives a restart
                    r.entriesLeft = 0;
                    return finish(DungeonMapStatus(dg::Status::DailyLimit));
                }
                if (fit != DungeonFit::Fit)
                {
                    dungeonCounterStats.entryRefused++;
                    return finish(Status::ServerBusy);
                }
                uint32_t pseq = 0;
                const pd::DcStatus as = dungeonCounters.AllocateSeq(pseq);
                if (as != pd::DcStatus::Ok || !dungeonMgr->AdoptNextSeq(pseq))
                {
                    dungeonCounterStats.seqRefused++;
                    printf("[DUNGEON] counters: instance_seq allocation refused (%s)\n", pd::DcStatusText(as));
                    return finish(as == pd::DcStatus::Exhausted ? DungeonMapStatus(dg::Status::InstanceExhausted)
                                                                 : Status::ServerBusy);
                }
            }
            cr.assignmentGen = ++dungeonAssignGen;
            const dg::CreateResult res = dungeonMgr->Create(cr);
            if (res.status != dg::Status::Ok) return finish(DungeonMapStatus(res.status));
            if (DungeonCountersReady()) DungeonCountEntries(admitted, q.templateMap, diff, day, utcMs);
            seq = res.instanceSeq;
            DungeonInstMeta meta;
            meta.templateMap = q.templateMap;
            meta.difficulty = diff;
            dungeonInst[seq] = meta;
            dungeonByParty[key] = seq;
            r.instanceSeq = seq;
        }
        const dg::DungeonInstance* in = dungeonMgr->Find(seq);
        if (in->state == dg::State::Allocating)
        {
            // 5. Pending + observer (deadline + 1 s grace; same clock domain as the model). A re-query of the seq this
            // context already observes stays one registration (still exactly one outcome).
            if (dungeonObservers.IsRegistered(c.ctxId, seq)) return finish(Status::Pending);
            const auto reg = dungeonObservers.Add(c.ctxId, seq, in->allocDeadline < 0 ? 0 : (std::uint64_t)in->allocDeadline);
            if (reg != DungeonReq::Register::Registered) return finish(Status::ServerBusy);
            return finish(Status::Pending);
        }
        // 6. Open. Lane dxfer (DevelopmentDungeonV1 only): admission ticket + model Enter, 1064 Entered, then the
        // existing portal path to {world, templateMap, region} at the catalog spawn (started by DungeonHandle once the
        // 1063 is queued, because StartPortal ends this dungeon context). No `instance` row: fail closed as before.
#ifndef DXFER_MUTANT_NO_TRANSFER
        if (DungeonXferOn())
        {
            const auto* cd = DungeonCatalogOf(in->templateMap);
            if (!cd || !cd->hasInstance) { dungeonXferStats.noTarget++; return finish(Status::ServerBusy); }
            const uint64_t ticket = dungeonNextTicket++;
            dg::Status st = dungeonMgr->IssueTicket(seq, (std::uint64_t)charId, ticket);
            if (st == dg::Status::Ok) st = dungeonMgr->Enter(seq, ticket, 1, (std::uint64_t)charId);
            if (st != dg::Status::Ok) return finish(DungeonMapStatus(st));
            DungeonNoteMemberChange(seq);
            dungeonInbound[charId] = seq;
            dungeonPendingXfer.push_back({ c.ctx->Sid(), seq, charId });
            // First delivery of a subscription must be full state (§4.6.1): Entered for an observer of this seq,
            // otherwise a Snapshot that already shows the admission.
            DungeonSendEvent(c, seq, DungeonReq::Event::Entered);
            return finish(Status::Ok);
        }
#endif
        dungeonStats.transferUnwired++;
        printf("[DUNGEON] session %u: instance %u is Open but the instance transfer is not wired: ServerBusy\n",
            c.ctx->Sid(), seq);
        return finish(Status::ServerBusy);
    }
    DungeonWire::Bytes DungeonSeqOp(PlayerEntity& p, DungeonReq::Op op, const DungeonWire::SeqReq& q, DungeonWire::Result r)
    {
        namespace dg = mmo::world::dungeon;
        const std::uint64_t charId = (std::uint64_t)p.characterDbId;
        const dg::Status st = op == DungeonReq::Op::Reset ? dungeonMgr->Reset(q.instanceSeq, charId)
                                                          : dungeonMgr->Leave(q.instanceSeq, charId);
        if (const dg::DungeonInstance* in = dungeonMgr->Find(q.instanceSeq))
        {
            r.templateMap = in->templateMap;
            r.difficulty = DungeonWireDifficulty(in->difficulty);
            r.entriesLeft = dungeonMgr->EntriesLeft(charId, in->templateMap, in->difficulty);
        }
        DungeonNoteChanges();  // Reset -> Closing / Leave -> member change: new sourceRevision
        if (st == dg::Status::Ok && op == DungeonReq::Op::Leave) DungeonNoteMemberChange(q.instanceSeq);
        r.status = DungeonMapStatus(st);
        r.retryAfterMs = DungeonWire::RetryAfterMs(r.status);
        return DungeonWire::EncodeResult(r);
    }

    // ---- S2C ----
    // Synchronous enqueue. false = queue refused / socket gone (observer outcome: the context is then retired).
    bool DungeonQueue(DungeonConn& c, uint16_t type, const DungeonWire::Bytes& body)
    {
        auto s = c.session.lock();
        if (!s || !s->IsLive()) return false;
        if (batching) { SendPacket(s, static_cast<PacketType>(type), body.data(), body.size()); return true; }
        std::vector<char> frame(sizeof(PacketHeader) + body.size());
        PacketHeader* header = (PacketHeader*)frame.data();
        header->type = static_cast<PacketType>(type);
        header->size = (uint32_t)body.size();
        if (!body.empty()) memcpy(frame.data() + sizeof(PacketHeader), body.data(), body.size());
        const size_t bytes = frame.size();
        FlushPendingChatFor(s);
        if (!ProbeSendSink::TryQueueOwned(*s, frame)) return false;
        metrics.Out(1, bytes);
        return true;
    }
    static DungeonReq::InstState DungeonInstState(mmo::world::dungeon::State s)
    {
        using M = mmo::world::dungeon::State;
        switch (s)
        {
        case M::Allocating: return DungeonReq::InstState::Allocating;
        case M::Open: return DungeonReq::InstState::Open;
        case M::Closing: return DungeonReq::InstState::Closing;
        case M::Destroyed: return DungeonReq::InstState::Destroyed;
        case M::Failed: return DungeonReq::InstState::Failed;
        }
        return DungeonReq::InstState::Failed;
    }
    // One 1064 to this context: full current state (never a delta) + §4.6.2 countdowns for an outside receiver.
    bool DungeonSendState(DungeonConn& c, uint32_t seq, DungeonReq::Event ev)
    {
        namespace dg = mmo::world::dungeon;
        const dg::DungeonInstance* in = dungeonMgr ? dungeonMgr->Find(seq) : nullptr;
        const auto meta = dungeonInst.find(seq);
        if (!in)
        {
            // Allocating -> Failed releases the model slot in the same Tick: deliver the terminal state from the meta.
            if (meta == dungeonInst.end() || meta->second.last != dg::State::Failed) return false;
            const auto d = c.ctx->Deliver(seq, meta->second.revision, ev, DungeonReq::InstState::Failed);
            if (d.status != DungeonReq::DeliveryStatus::Ok) return false;
            DungeonWire::State f;
            f.state = DungeonWire::WireState(dg::State::Failed);
            f.closeReason = DungeonWire::WireCloseReason(dg::CloseReason::Failed);
            f.event = std::uint8_t(ev);
            f.instanceSeq = seq;
            f.deliverySerial = d.deliverySerial;
            f.sourceRevision = meta->second.revision;
            f.templateMap = meta->second.templateMap;
            f.difficulty = DungeonWireDifficulty(meta->second.difficulty);
            return DungeonQueue(c, DungeonWire::kStateOpcode, DungeonWire::EncodeState(f));  // countdowns 0xFFFFFFFF
        }
        const uint32_t rev = meta == dungeonInst.end() ? 1u : meta->second.revision;
        const auto d = c.ctx->Deliver(seq, rev, ev, DungeonInstState(in->state));
        if (d.status != DungeonReq::DeliveryStatus::Ok) return false;
        DungeonWire::State s;
        s.state = DungeonWire::WireState(in->state);
        s.closeReason = DungeonWire::WireCloseReason(in->closeReason);
        s.event = std::uint8_t(ev);
        s.instanceSeq = seq;
        s.deliverySerial = d.deliverySerial;
        s.sourceRevision = rev;
        s.templateMap = in->templateMap;
        s.difficulty = DungeonWireDifficulty(in->difficulty);
        s.memberCount = (std::uint8_t)in->memberCount;
        s.cleared = in->clearedAt > 0 ? 1 : 0;
        const int64_t now = DungeonNow();
        const auto& cfg = dungeonCatalog.config;
        if (in->state == dg::State::Open)
        {
            int64_t r = in->openedAt + cfg.lifetimeMs - now;
            if (in->emptySince >= 0) r = (std::min)(r, in->emptySince + cfg.idleCloseMs - now);  // idle only when empty
            s.msUntilClose = DungeonWire::Countdown(r);
        }
        else if (in->state == dg::State::Closing) s.msUntilClose = 0;
        else s.msUntilClose = 0xFFFFFFFFu;  // Allocating / Destroyed / Failed
        s.msUntilEvict = 0xFFFFFFFFu;       // the receiver has no personal return scheduled (observer / outside)
        if (const int idx = in->FindMember((std::uint64_t)PlayerCharacterOf(c.ctx->Sid())); idx >= 0 && in->members[(size_t)idx].evictAt > 0)
            s.msUntilEvict = DungeonWire::Countdown(in->members[(size_t)idx].evictAt - now);
        return DungeonQueue(c, DungeonWire::kStateOpcode, DungeonWire::EncodeState(s));
    }
    static int64_t PlayerCharacterOf(uint32_t sid)
    {
        const PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(sid);
        return p ? p->characterDbId : 0;
    }
    DungeonReq::ObserverRegistry::Enqueue DungeonObserverEnqueue()
    {
        return [this](uint64_t ctx, uint32_t seq, DungeonReq::ObserverOutcome o) {
            const auto it = dungeonCtxSid.find(ctx);
            if (it == dungeonCtxSid.end()) return false;
            const auto c = dungeonConns.find(it->second);
            if (c == dungeonConns.end()) return false;
            const DungeonReq::Event ev = o == DungeonReq::ObserverOutcome::Opened ? DungeonReq::Event::Opened
                : o == DungeonReq::ObserverOutcome::ObserverExpired ? DungeonReq::Event::ObserverExpired
                : DungeonReq::Event::Snapshot;  // Failed: full-state Snapshot with state = Failed
            return DungeonSendState(c->second, seq, ev);
        };
    }
    // Allocation completion (the instance worker's Ready). Open transition and observer retirement in ONE game-thread
    // step (rev4 §4.6.3 single decision point): an observer can never see "Open but Opened not yet queued".
    mmo::world::dungeon::Status DungeonInstanceReady(uint32_t seq)
    {
        namespace dg = mmo::world::dungeon;
        if (!dungeonMgr) return dg::Status::NoSuchInstance;
        const dg::DungeonInstance* in = dungeonMgr->Find(seq);
        if (!in) return dg::Status::NoSuchInstance;
        const dg::Status st = dungeonMgr->MarkReady(seq, in->assignmentGen);
        if (st == dg::Status::Ok)
            if (auto m = dungeonInst.find(seq); m != dungeonInst.end())
            {
                if (m->second.revision < 0xFFFFFFFFu) m->second.revision++;
                m->second.last = dg::State::Open;
            }
#ifndef DGS_MUTANT_OPEN_KEEPS_OBSERVER
        if (st == dg::Status::Ok)
            DungeonCloseContexts(dungeonObservers.OnInstanceTransition(seq, DungeonReq::ObserverOutcome::Opened, DungeonObserverEnqueue()));
#endif
        return st;
    }
    // Observed model changes -> sourceRevision; Open/Failed transitions retire observers in the same step.
    void DungeonNoteChanges()
    {
        namespace dg = mmo::world::dungeon;
        if (!dungeonMgr) return;
        for (auto it = dungeonInst.begin(); it != dungeonInst.end();)
        {
            const dg::DungeonInstance* in = dungeonMgr->Find(it->first);
            if (!in)
            {
                // Slot freed. From Allocating that is the deadline -> Failed (model Tick); observers get Failed now.
                if (it->second.last == dg::State::Allocating)
                {
                    if (it->second.revision < 0xFFFFFFFFu) it->second.revision++;
                    it->second.last = dg::State::Failed;
                    DungeonCloseContexts(dungeonObservers.OnInstanceTransition(it->first, DungeonReq::ObserverOutcome::Failed,
                                                                               DungeonObserverEnqueue()));
                }
                it = dungeonInst.erase(it);
                continue;
            }
            const bool changed = in->state != it->second.last;
            if (changed)
            {
                if (it->second.revision < 0xFFFFFFFFu) it->second.revision++;
                it->second.last = in->state;
                if ((in->state == dg::State::Failed || in->state == dg::State::Open))
                {
                    const auto o = in->state == dg::State::Failed ? DungeonReq::ObserverOutcome::Failed : DungeonReq::ObserverOutcome::Opened;
                    DungeonCloseContexts(dungeonObservers.OnInstanceTransition(it->first, o, DungeonObserverEnqueue()));
                }
            }
            ++it;
        }
    }
    // ---- lane dxfer: transfer in / return / boss kill (DevelopmentDungeonV1 only) ----
    // An event 1064; when it cannot be the first delivery of this subscription (§4.6.1 full state first), a Snapshot
    // (full current state, which already reflects the event) goes instead.
    bool DungeonSendEvent(DungeonConn& c, uint32_t seq, DungeonReq::Event ev)
    {
        return DungeonSendState(c, seq, ev) || DungeonSendState(c, seq, DungeonReq::Event::Snapshot);
    }
    void DungeonNoteMemberChange(uint32_t seq)
    {
        if (auto m = dungeonInst.find(seq); m != dungeonInst.end() && m->second.revision < 0xFFFFFFFFu) m->second.revision++;
    }
    // Undo a model admission whose transfer did not happen (the character is still here).
    void DungeonUndoAdmission(int64_t charId)
    {
        auto it = dungeonInbound.find(charId);
        if (it == dungeonInbound.end()) return;
        const uint32_t seq = it->second;
        dungeonInbound.erase(it);
        if (!dungeonMgr) return;
        if (dungeonMgr->Leave(seq, (std::uint64_t)charId) == mmo::world::dungeon::Status::Ok &&
            dungeonMgr->ReturnCompleted(seq, (std::uint64_t)charId) == mmo::world::dungeon::Status::Ok)
        {
            DungeonNoteMemberChange(seq);
            dungeonXferStats.failedUndone++;
        }
    }
    void DungeonRunPendingTransfers()
    {
        std::vector<DungeonPendingXfer> work;
        work.swap(dungeonPendingXfer);
        for (const auto& x : work)  // bounded: one per accepted 56 of this dispatch
        {
            const auto* in = dungeonMgr ? dungeonMgr->Find(x.seq) : nullptr;
            const auto* cd = in ? DungeonCatalogOf(in->templateMap) : nullptr;
            PortalStart st = PortalStart::Refused;
            if (cd && cd->hasInstance)
            {
                mmo::core::PortalDef def;
                def.id = 0;  // dungeon transfer (no portal table row)
                def.srcMap = mapContext.mapId;
                def.world = cd->world;
                def.map = cd->templateMap;
                def.region = cd->region;
                def.tx = (float)cd->spawnX;
                def.ty = (float)cd->spawnY;
                st = StartPortal(x.sid, def, mmo::platform::NowMs());
            }
            if (st == PortalStart::Started) { dungeonXferStats.started++; continue; }
            dungeonXferStats.refused++;
            printf("[DUNGEON] character %lld: transfer into instance %u not started (%d): admission undone\n",
                (long long)x.charId, x.seq, (int)st);
            DungeonUndoAdmission(x.charId);
            if (auto c = dungeonConns.find(x.sid); c != dungeonConns.end()) DungeonSendEvent(c->second, x.seq, DungeonReq::Event::Returned);
        }
    }
    // Return to the entrance (entrance map, zone centre, static region 1) over the same portal path. Runs for members
    // that are on THIS node: instance Complete (cleared), Expire / Reset (not Open), Leave (returning) or a due evict.
    void DungeonPumpReturns()
    {
        namespace dg = mmo::world::dungeon;
        if (!DungeonXferOn() || !dungeonMgr) return;
        const int64_t now = DungeonNow();
        for (const auto& kv : dungeonInst)  // bounded: <= pool cap instances x kMaxMembers
        {
            const uint32_t seq = kv.first;
            const dg::DungeonInstance* in = dungeonMgr->Find(seq);
            if (!in) continue;
            const auto* cd = DungeonCatalogOf(in->templateMap);
            if (!cd) continue;
            std::vector<uint64_t> due;
            for (int i = 0; i < in->memberCount; ++i)
            {
                const auto& m = in->members[(size_t)i];
                const bool complete = in->clearedAt > 0, expired = in->state != dg::State::Open;
                const bool evict = m.evictAt > 0 && now >= m.evictAt;
                if (complete || expired || m.returning || evict) due.push_back(m.characterId);
            }
            for (uint64_t c : due)
            {
                uint32_t sid = 0;
                if (!FindOnlineCharacter((int64_t)c, sid) || portalCommitted.count(sid) || portalFrozen.count(sid)) continue;
                const dg::Status ls = dungeonMgr->Leave(seq, c);
                if (ls != dg::Status::Ok) continue;
                mmo::core::PortalDef def;
                def.id = 0;
                def.srcMap = mapContext.mapId;
                def.world = cd->hasInstance ? cd->world : 1;
                def.map = cd->entranceMap;
                def.region = 1;  // static region (§2.3)
                def.tx = (float)cd->zoneX;
                def.ty = (float)cd->zoneY;
                if (auto cc = dungeonConns.find(sid); cc != dungeonConns.end())
                    DungeonSendEvent(cc->second, seq, DungeonReq::Event::Returned);
                if (StartPortal(sid, def, mmo::platform::NowMs()) != PortalStart::Started) continue;  // retried next tick
                dungeonMgr->ReturnCompleted(seq, c);  // the source cannot observe the destination finalize
                dungeonInbound.erase((int64_t)c);
                DungeonNoteMemberChange(seq);
                dungeonXferStats.returnsStarted++;
            }
        }
    }
    // Monster death hook: the catalog boss of the killer's Open instance -> BossKilled + clears for members present.
    void DungeonOnMonsterKilled(const PlayerEntity& killer, const MonsterEntity& monster)
    {
        namespace dg = mmo::world::dungeon;
        namespace pd = mmo::persistence::dungeon;
        if (!DungeonXferOn() || !dungeonMgr || killer.characterDbId <= 0) return;
        for (const auto& kv : dungeonInst)
        {
            const dg::DungeonInstance* in = dungeonMgr->Find(kv.first);
            if (!in || in->state != dg::State::Open || in->clearedAt > 0) continue;
            if (in->FindMember((std::uint64_t)killer.characterDbId) < 0) continue;
            const auto* cd = DungeonCatalogOf(in->templateMap);
            if (!cd || !cd->hasInstance || (uint32_t)monster.type != cd->bossType) return;
            std::vector<uint64_t> present;
            for (int i = 0; i < in->memberCount; ++i)
                if (in->members[(size_t)i].online && !in->members[(size_t)i].returning) present.push_back(in->members[(size_t)i].characterId);
            const uint32_t seq = kv.first;
#ifndef DXFER_MUTANT_NO_CLEAR
            if (dungeonMgr->BossKilled(seq) != dg::Status::Ok) return;
#else
            return;
#endif
            dungeonXferStats.bossKills++;
            DungeonNoteMemberChange(seq);
            uint32_t day = 0;
            int64_t utc = 0;
            if (DungeonCountersReady() && DungeonUtcDay(day, utc))
                for (uint64_t c : present)
                {
                    pd::EntryCounterRow out;
                    const auto st = dungeonCounters.Increment(pd::EntryCounterKey{ c, in->templateMap, (uint8_t)in->difficulty, day }, 0, 1, utc, out);
                    if (st == pd::DcStatus::Ok) dungeonXferStats.clears++;
                    else { dungeonCounterStats.clearFailed++; printf("[DUNGEON] counters: clear increment refused (%s)\n", pd::DcStatusText(st)); }
                }
            for (uint64_t c : present)
            {
                uint32_t sid = 0;
                if (FindOnlineCharacter((int64_t)c, sid))
                    if (auto cc = dungeonConns.find(sid); cc != dungeonConns.end()) DungeonSendEvent(cc->second, seq, DungeonReq::Event::Cleared);
            }
            DungeonPumpReturns();  // Complete: everyone present returns to the entrance
            return;
        }
    }
    void DungeonTick()
    {
        if (!dungeonMgr) return;
        dungeonMgr->Tick();
        DungeonNoteChanges();
        DungeonPumpReturns();  // lane dxfer: profile OFF -> returns at once
        DungeonPurgeCounters();
        auto stateOf = [this](uint32_t seq) {
            const auto* in = dungeonMgr->Find(seq);
            return in ? DungeonInstState(in->state) : DungeonReq::InstState::Failed;
        };
        DungeonCloseContexts(dungeonObservers.ExpireDue((std::uint64_t)(std::max)(DungeonNow(), (int64_t)0), stateOf,
                                                        DungeonObserverEnqueue()));
    }
    // §4.7 AllCatalog QueryReply for the character: every fixed catalog key (catalog x enabled difficulties), Complete.
    // No caller in production yet (C2S 64 is reserved, not registered).
    DungeonWire::Bytes DungeonLockoutsComplete(int64_t charId, uint32_t requestId)
    {
        DungeonWire::Lockouts l;
        l.kind = DungeonWire::LockoutKind::QueryReply;
        l.flags = DungeonWire::kLockoutComplete;
        l.requestId = requestId;
        l.snapshotVersion = DungeonReq::LockoutVersion{}.Current();  // no lockout change is wired yet: version 1
        const int64_t period = dungeonCatalog.config.lockoutPeriodMs, now = DungeonNow();
        l.periodEndsInMs = DungeonWire::Countdown(period - (now % period));
        if (!dungeonMgr) return {};
        for (const auto& k : dungeonCatalog.keys)
        {
            DungeonWire::LockoutRow row;
            row.templateMap = k.templateMap;
            row.difficulty = DungeonWireDifficulty(k.difficulty);
            row.entriesLeft = dungeonMgr->EntriesLeft((std::uint64_t)charId, k.templateMap, k.difficulty);
            row.boundSeq = dungeonMgr->BoundInstance((std::uint64_t)charId, k.templateMap, k.difficulty);
#ifdef DGS_MUTANT_COMPLETE_SKIPS_UNTOUCHED
            if (row.boundSeq == 0) continue;
#endif
            l.rows.push_back(row);
        }
        return DungeonWire::EncodeLockouts(l);
    }

    // ---------------- Shared-world authority (WorldService worker + WorldAuthority decisions) ----------------
    // This process holds the region lease of its map and is the only writer of its monsters and ground items.
    // Spawns/respawns, kills and pickups are committed in the DB first (see WorldAuthority.h); rewards, drops and
    // inventory grants are applied only from the committed reply. Lease lost or not renewed in time -> fail-stop.
    std::function<std::unique_ptr<mmo::store::IWorldStore>(std::string&)> worldOpener;  // from MakeBackendOpeners
    std::unique_ptr<mmo::core::WorldService> worldSvc;
    std::unique_ptr<mmo::core::world::WorldLedger> worldLedger;
    mmo::core::world::MonsterMoveThrottle monsterMoveThrottle{0.5f};  // position checkpoint dirty-rate bound (game thread)
    mmo::core::world::WorldItemIndex worldItems;           // ground item wire id <-> DB identity
    mmo::core::world::ExpiryBatcher worldExpiry;           // despawned items -> ExpireGroundItems (one in flight)
    // Kills waiting until the killer's saves are durable (per-character ordering of world grants, see
    // WorldAuthority GateWorldGrant). The monster is dead locally but not announced; nothing is granted.
    struct DeferredKill {
        mmo::core::world::PendingKill k; mmo::store::KillRequest req; uint64_t since = 0;
        mmo::store::KillPartyRequest party;  // schema17 lane D2: used only when k.party (req is then empty)
    };
    std::vector<DeferredKill> deferredKills;
    std::unordered_map<int64_t, int> worldGrantsInFlight;  // characterDbId -> posted, unanswered world grants
    // Local copy of each fresh drop's loot set (owner = killer, kill-time eligible roster), keyed by the drop's DB
    // entityId, so a pickup the world store would certainly refuse (NotLootEligible) is answered 409 BEFORE it claims
    // the item's single in-flight pickup slot: an ineligible request can never block the eligible killer/party.
    // openMs = local clock at BeginKill, which is never later than the DB commit that stamps the windows, so
    // openMs + window <= the DB deadline: a local refusal implies a DB refusal (conservative; in the last moments of a
    // window, or for items restored from the DB / evicted here, the request goes to the store as before).
    struct LocalLootGate { int64_t owner = 0; std::vector<int64_t> eligible; uint64_t openMs = 0; };
    static constexpr size_t kMaxLocalLootGates = 4096;  // overflow evicts the oldest (falls back to the store check)
    std::unordered_map<uint64_t, LocalLootGate> localLootGates;
    std::deque<std::pair<uint64_t, uint64_t>> localLootGateOrder;  // (entityId, openMs) in insertion order
    // Pickup requests that arrived while another pickup of the same item was in flight (item wire -> session ids,
    // FIFO). A request is never dropped for that reason: it waits here (bounded) and is started when the in-flight one
    // is refused by the store, or answered "Item already taken" when it commits. A full queue answers an explicit 409.
    // Invariant: an entry exists only while the item's pickup is pending. Entries leave on disconnect.
    static constexpr size_t kMaxPickupWaiters = 8;
    size_t pickupWaiterCap = kMaxPickupWaiters;  // tests may lower it (GameServerTestPeer)
    std::unordered_map<uint32_t, std::deque<uint32_t>> pickupWaiters;
    uint64_t pickupWaitsTotal = 0;  // requests that had to wait (diagnostics / tests)
    // Set when StopWorldAuthority begins: no pickup is posted any more (the fixed reply drains could miss its reply);
    // waiting requests are answered explicitly instead of being started. Cleared by a fresh ledger (RestoreRegion).
    bool pickupsStopping = false;
    std::atomic<bool> worldFailStop{false};  // game-thread writes; atomic so SocialAuthorityProbe() may read it
    bool worldResyncWanted = false, worldResyncInflight = false;
    uint64_t worldResyncNotBefore = 0;
    int startupFailureCode = 1;
    uint64_t registrationEpoch = 0;  // from Register; 0 = standalone (no ready proof)
    std::function<std::unique_ptr<mmo::store::IReadyProofPublisher>(std::string&)> proofOpener;  // registered only
    uint64_t bootId = 0;  // registered (or standalone) boot of this process: region + character leases
    std::unique_ptr<mmo::core::RegistrationHeartbeat> registryHeartbeat;
    uint32_t fixtureDropItem = 0;  // see Options::fixtureDropItem
    bool gatewayIngress = false;         // ConfigureGatewayIngress succeeded
    bool gatewayPublished = false;       // last snapshot handed to the network (cleared = false)
    mmo::core::world::WorldAuthoritySnapshot gatewayLast;

    // Game thread, each loop: the WorldService snapshot (validUntil = the LeaseUsable deadline, capped by the
    // registration cutoff; never now + TTL) -> network, only when it changed.
    void PublishGatewayAuthority()
    {
        if (!gatewayIngress) return;
        if (!worldSvc || worldFailStop) { ClearGatewayAuthority(); return; }
        const mmo::core::world::WorldAuthoritySnapshot s = worldSvc->GetAuthoritySnapshot();
        if (!s.ready && !worldSvc->LeaseUsableNow()) { ClearGatewayAuthority(); return; }  // lease loss
        if (gatewayPublished && s.region.world == gatewayLast.region.world && s.region.map == gatewayLast.region.map &&
            s.region.region == gatewayLast.region.region && s.ownerNode == gatewayLast.ownerNode &&
            s.ownerBoot == gatewayLast.ownerBoot && s.ownerEpoch == gatewayLast.ownerEpoch &&
            s.validUntilMs == gatewayLast.validUntilMs && s.ready == gatewayLast.ready)
            return;
#if defined(MMO_USE_ASIO) && defined(MMO_HAS_GATEWAY_INGRESS)
        mmo::net::GatewayAuthoritySnapshot g;
        g.region = mmo::services::ControlRegion{ s.region.world, s.region.map, s.region.region };
        g.ownerNode = s.ownerNode;
        g.ownerBoot = s.ownerBoot;
        g.ownerEpoch = s.ownerEpoch;
        g.validUntilMs = s.validUntilMs;
        g.ready = s.ready;
        NetworkManager::GetInstance().PublishGatewayAuthority(g);
#endif
        gatewayLast = s;
        gatewayPublished = true;
    }

    void ClearGatewayAuthority()
    {
        if (!gatewayIngress) return;
#if defined(MMO_USE_ASIO) && defined(MMO_HAS_GATEWAY_INGRESS)
        NetworkManager::GetInstance().ClearGatewayAuthority();
#endif
        gatewayPublished = false;
    }

    bool StartWorldAuthority(const Options& opt)
    {
        namespace w = mmo::core::world;
        auto& monsters = MonsterManager::GetInstance().GetMonsters();
        if (opt.mapId == 0 || opt.mapId > w::kMaxMapId || monsters.size() > w::kMaxMonsterWire)
        {
            printf("[WORLD] FAILED: map id %u or monster count %zu out of range\n", opt.mapId, monsters.size());
            return false;
        }
        mmo::core::WorldService::Config wc;
        wc.opener = worldOpener;
        wc.proofOpener = proofOpener;
        wc.region = w::RegionOf(opt.mapId);
        wc.node = { opt.nodeId, bootId };  // the same (registered) boot as the character leases
        wc.ttlMs = w::kRegionLeaseTtlMs;
        wc.renewMs = w::kRegionRenewMs;
        wc.marginMs = w::kRegionSafetyMarginMs;
#ifdef MMO_GAMESERVER_TEST_SEAM
        if (opt.testRegionTtlMs) wc.ttlMs = opt.testRegionTtlMs;
        if (opt.testRegionRenewMs) wc.renewMs = opt.testRegionRenewMs;
        if (opt.testRegionMarginMs) wc.marginMs = opt.testRegionMarginMs;
#endif
        if (registryHeartbeat)
        {
            // The heartbeat object outlives worldSvc's last snapshot read (both game thread; Stop only joins).
            mmo::core::RegistrationHeartbeat* hb = registryHeartbeat.get();
            wc.registrationHealth = [hb] {
                const auto h = hb->GetHealth();
                return w::RegistrationHealth{ h.failed, h.deadlineMs };
            };
        }
        wc.standby = opt.standby;
        wc.standbyPollMs = opt.standbyPollMs;
        wc.stopRequested = [this] { return stopRequested.load(); };
        if (opt.standby) printf("[STANDBY] tailing map %u region (poll_ms=%u)\n", opt.mapId, opt.standbyPollMs);
        auto st = mmo::core::WorldService::Start(wc);
        if (!st.service && opt.standby)
        {
            printf("[STANDBY] takeover failed for map %u: %s (exit %d)\n", opt.mapId, st.message.c_str(), st.standbyExitCode);
            startupFailureCode = st.standbyExitCode;
            return false;
        }
        if (!st.service)
        {
            printf("[WORLD] FAILED to take world authority for map %u: %s (%s)\n", opt.mapId, mmo::store::ToString(st.error), st.message.c_str());
            if (st.error == mmo::store::WErr::NotOwner && opt.registrar)
            {
                printf("[WORLD] region lease refused: this boot is not (or no longer) the node's active registration (exit 4)\n");
                startupFailureCode = 4;
            }
            if (st.error == mmo::store::WErr::LeaseHeld)
            {
                printf("[WORLD] another live server is the authoritative copy of map %u: refusing to start (exit 4)\n", opt.mapId);
                startupFailureCode = 4;
            }
            return false;
        }
        worldSvc = std::move(st.service);
        if (opt.standby)
        {
            standbyTiming.expiryObservedMs = st.standbyExpiryObservedMs;
            standbyTiming.acquiredMs = st.standbyAcquiredMs;
            standbyTiming.caughtUpMs = st.standbyReadyMs;
        }
        if (!RestoreRegion(opt, wc.node, st.lease, st.snapshot)) return false;
        if (opt.standby)
        {
            standbyTiming.restoredMs = mmo::platform::NowMs();
            printf("[STANDBY] Ready: epoch=%llu tailed_through=%llu catchup_ms=%llu restore_ms=%llu\n",
                (unsigned long long)st.lease.epoch, (unsigned long long)st.standbyTailedThrough,
                (unsigned long long)(standbyTiming.caughtUpMs - standbyTiming.acquiredMs),
                (unsigned long long)(standbyTiming.restoredMs - standbyTiming.caughtUpMs));
        }
        return true;
    }

    // Shared restore path of a fresh owner and a standby takeover: apply the region snapshot (the ONLY authoritative
    // state: monsters incl. HP checkpoints, ground items), persist missing spawn entries, mark the region ready.
    bool RestoreRegion(const Options& opt, const mmo::store::NodeIdentity& node, const mmo::store::Lease& lease,
                       const mmo::store::RegionSnapshot& snapshot)
    {
        namespace w = mmo::core::world;
        auto& monsters = MonsterManager::GetInstance().GetMonsters();
        worldLedger = std::make_unique<w::WorldLedger>(node.boot);
        pickupWaiters.clear();  // a fresh ledger has no pending pickup to wait for
        pickupsStopping = false;
        w::RegionPlan plan = w::PlanRegion(snapshot, opt.mapId, (uint32_t)monsters.size());
        const uint64_t now = mmo::platform::NowMs();
        int restoredDead = 0;
        monsterMoveThrottle.Reset(monsters.size());
        for (size_t i = 0; i < monsters.size(); i++)
        {
            const w::MonsterLife& life = plan.monsters[i];
            MonsterEntity& m = monsters[i];
            const float configuredX = m.x, configuredY = m.y;
            if (life.generation == 0) { monsterMoveThrottle.Note(i, m.x, m.y); continue; }  // new: persisted below
            if (life.hasState && life.state.x > 0 && life.state.y > 0 && life.state.x < world::W() && life.state.y < world::H())
            {
                m.x = m.patrolX = life.state.x;
                m.y = m.patrolY = life.state.y;
            }
            if (life.alive) m.hp = w::RestoredMonsterHp(life, m.maxHp);  // durable HP checkpoint (schema v8)
            float cx = 0, cy = 0;
            if (life.alive && w::RestoredMonsterPos(life, world::W(), world::H(), cx, cy))
            {
                // Durable position checkpoint (schema v11): resume where this life was, patrol anchored there.
                m.x = m.patrolX = cx;
                m.y = m.patrolY = cy;
            }
            if (m.edinburghBeginner) {
                const bool finiteField = std::isfinite(m.x) && std::isfinite(m.y) && m.x >= 0 && m.y >= 0 &&
                    m.x < float(EdinburghOutskirtsLayout::Width) && m.y < float(EdinburghOutskirtsLayout::Height) &&
                    EdinburghOutskirtsLayout::IsBeginnerField(int(std::floor(m.x)),int(std::floor(m.y)));
                if (!finiteField || !mmo::world::StandableHere(m.x,m.y,TerrainCollision::kMonster)) {
                    m.x = m.patrolX = configuredX; m.y = m.patrolY = configuredY;
                }
            }
            if (life.hasState || life.alive)
            {
                // placement rule: a restored anchor on blocked terrain (older map / legacy walk) moves to the nearest
                // standable cell; standable restored positions are kept bit-for-bit.
                const auto pl = mmo::world::PlaceOrKeep(m.x, m.y, TerrainCollision::kMonster,
                    [](float x, float y) { return !MonsterManager::InSafeZone(x, y); });
                if (!pl.ok) mmo::world::placement::LogFailure("restored monster anchor", m.x, m.y, "kept restored position");
                if (pl.moved) { m.x = pl.x; m.y = pl.y; m.patrolX = pl.x; m.patrolY = pl.y; }
                else if (!mmo::world::StandableHere(m.patrolX, m.patrolY, TerrainCollision::kMonster))
                {
                    m.patrolX = m.x;
                    m.patrolY = m.y;
                }
            }
            monsterMoveThrottle.Note(i, m.x, m.y);  // restored position = last mark (no boot-time burst)
            if (!life.alive)
            {
                // Dead in the DB: stays dead until its respawn (generation + 1) is committed. The death time is not
                // stored, so the respawn timer restarts at boot.
                m.isAlive = false;
                m.hp = 0;
                m.respawnTime = now + MonsterManager::GetInstance().respawnMs;
                restoredDead++;
            }
        }
        // Spawn table entries missing in the DB: persist as generation 1 (chunks of the Append limit), synchronously.
        const size_t kChunk = 4096;
        for (size_t at = 0; at < plan.create.size(); at += kChunk)
        {
            std::vector<mmo::store::EntityState> ups;
            for (size_t k = at; k < plan.create.size() && k < at + kChunk; k++)
            {
                const uint32_t wire = plan.create[k];
                const MonsterEntity& m = monsters[wire - 1];
                ups.push_back({ w::MonsterEntityId(opt.mapId, wire), w::kMonsterKind, 1, 1, true,
                                w::EncodeMonsterState({ (uint32_t)m.type, m.x, m.y, m.maxHp }) });
            }
            const std::string ev = "spawn count=" + std::to_string(ups.size());
            if (!worldSvc->PostAppend(0, worldLedger->NextRequest(), { { 0, 0, w::kEventSpawn, ev } }, std::move(ups)))
            {
                printf("[WORLD] FAILED: cannot queue the initial spawn\n");
                return false;
            }
            worldSvc->Flush();
            for (const auto& rep : worldSvc->DrainReplies())
                if (rep.error != mmo::store::WErr::Ok)
                {
                    printf("[WORLD] FAILED to persist initial monsters: %s\n", mmo::store::ToString(rep.error));
                    return false;
                }
        }
        for (uint32_t wire : plan.create)
        {
            plan.monsters[wire - 1].generation = 1;
            plan.monsters[wire - 1].version = 1;
            plan.monsters[wire - 1].alive = true;
        }
        worldLedger->SetMonsters(std::move(plan.monsters));
        // Ground items still on the ground (expired and picked-up items are tombstones the store never returns).
        // Placed at their stored drop position (schema v6); rows without one fall back to the dropping monster's
        // patrol point, then the map center. A restored item gets at least its remaining durable reservation
        // plus the public pickup interval; otherwise a shorter new config could tombstone it before public access.
        size_t restoredItems = 0;
        for (const auto& it : plan.items)
        {
            ItemData d;
            if (it.itemId <= 0 || !ItemDatabase::GetInstance().GetItemData((uint32_t)it.itemId, d)) continue;
            const bool haveMonster = it.monsterWire != 0;
            float x = 0, y = 0;
            w::PlaceRestoredItem(it, world::W(), world::H(), haveMonster,
                haveMonster ? monsters[it.monsterWire - 1].patrolX : 0.f, haveMonster ? monsters[it.monsterWire - 1].patrolY : 0.f, x, y);
            uint64_t restoredLifetime = 0;
            if (!ItemRules::RestoreLifetime(uint64_t(lootPublicMs) + uint64_t(ITEM_DESPAWN_TIME_MS),
                    it.lootOwner ? it.lootPublicAtDbMs : 0, snapshot.lease.dbNowMs,
                    uint64_t(ITEM_DESPAWN_TIME_MS), restoredLifetime))
            {
                printf("[WORLD] FAILED: invalid restored item loot deadline\n");
                return false;
            }
            if (ShowWorldItem(it.entityId, it.generation, (uint32_t)it.itemId, x, y, false, 0, restoredLifetime)) restoredItems++;
        }
        MonsterManager::GetInstance().respawnGate = [this](MonsterEntity& m) { return OnRespawnDue(m); };
        printf("[WORLD] authority for map %u: node=%llu boot=%016llx epoch=%llu seq=%llu monsters=%zu (new %zu, dead %d, ignored %zu) ground_items=%zu/%zu\n",
            opt.mapId, (unsigned long long)node.node, (unsigned long long)node.boot,
            (unsigned long long)lease.epoch, (unsigned long long)worldSvc->CommittedSeq(), monsters.size(),
            plan.create.size(), restoredDead, plan.ignored, restoredItems, plan.items.size());
        worldSvc->MarkRegionReady();  // region recovery applied (monsters + ground items restored)
        return true;
    }

    // Standby takeover timing (platform::NowMs()); printed by the takeover and read by tests.
    struct StandbyTiming { uint64_t expiryObservedMs = 0, acquiredMs = 0, caughtUpMs = 0, restoredMs = 0, proofOkMs = 0, listenMs = 0; };
    StandbyTiming standbyTiming;

    // Standby only (Initialize, before the listener): publish the ready proof synchronously. Only Ok counts.
    bool PublishStandbyProof()
    {
        using mmo::store::WErr;
        for (int attempt = 1; attempt <= kProofMaxAttempts; attempt++)
        {
            if (!worldSvc->PostReadyProof(registrationEpoch, worldSvc->CommittedSeq()))
            {
                printf("[STANDBY] FAILED: cannot queue the ready proof (exit 4)\n");
                break;
            }
            worldSvc->Flush();
            WErr e = WErr::Io;
            for (const auto& rep : worldSvc->DrainReplies())
                if (rep.kind == mmo::core::WorldService::Reply::Kind::Proof) e = rep.error;
            if (e == WErr::Ok)
            {
                standbyTiming.proofOkMs = mmo::platform::NowMs();
                proofAttempts = attempt;
                // A late Ok (after the registration cutoff or the lease usable cutoff, or after stop) must not bind
                // the listener, even if the main loop has not polled yet: recheck everything right here.
                mmo::core::StandbyBindCheck bc;
                bc.stop = stopRequested.load();
                bc.registrationPresent = registryHeartbeat != nullptr;
                if (registryHeartbeat)
                {
                    const auto h = registryHeartbeat->GetHealth();
                    bc.registrationFailed = h.failed;
                    bc.registrationDeadlineMs = h.deadlineMs;
                }
                const mmo::core::world::WorldAuthoritySnapshot as = worldSvc->GetAuthoritySnapshot();
                bc.authorityReady = as.ready;
                bc.validUntilMs = as.validUntilMs;
                bc.nowMs = mmo::platform::NowMs();  // sampled last: every input is at least this old
                if (const char* refusal = mmo::core::StandbyBindRefusal(bc))
                {
                    const std::string why = std::string("ready proof Ok but ") + refusal + "; no listener";
                    printf("[STANDBY] FAIL-STOP: %s (exit 4)\n", why.c_str());
                    FailStopWorld(why.c_str());  // clears the Gateway authority first
                    worldFailStop = true;
                    startupFailureCode = 4;
                    return false;
                }
                printf("[REGISTRY] region ready proof published (registration_epoch=%llu attempt=%d): routable\n",
                    (unsigned long long)registrationEpoch, attempt);
                return true;
            }
            if (e == WErr::NotOwner || e == WErr::StaleEpoch || worldSvc->LeaseLost() || stopRequested.load())
            {
                printf("[STANDBY] FAIL-STOP: ready proof refused: %s (exit 4)\n", mmo::store::ToString(e));
                break;
            }
            printf("[STANDBY] ready proof attempt %d failed: %s; retrying\n", attempt, mmo::store::ToString(e));
            std::this_thread::sleep_for(std::chrono::milliseconds(kProofRetryMs));
        }
        worldFailStop = true;  // never Serving: leave the lease to expire (no release of an unproven takeover)
        startupFailureCode = 4;
        return false;
    }

    void StopWorldAuthority()
    {
        if (!worldSvc) return;
        // First: no new pickup may be posted from here on (a refused in-flight pickup would otherwise start the next
        // FIFO waiter after the last reply drain, and that reply would never be applied). Waiters are answered.
        pickupsStopping = true;
        {
            auto& net = NetworkManager::GetInstance();
            for (const auto& kv : pickupWaiters)
                for (const uint32_t sid : kv.second)
                    if (auto s = net.GetSession(sid)) SendError(s, 503, "Server shutting down");
            pickupWaiters.clear();
        }
        PumpWorldExpiry(mmo::platform::NowMs());  // queued despawns go out before the lease is released
        worldSvc->Flush();
        ProcessWorldReplies();  // committed kills/pickups reach the characters before their final save
        PumpWorldExpiry(mmo::platform::NowMs());  // an Io batch gets one more attempt (same RequestId)
        worldSvc->Flush();
        ProcessWorldReplies();
        if (worldExpiry.HasBatch() || worldExpiry.Queued() != 0)
            printf("[WORLD] UNRESOLVED at shutdown: %zu ground item expiry record(s) not confirmed by the DB (in-flight batch %zu, "
                "queued %zu); the items stay on the ground in the DB and are restored by the next owner\n",
                worldExpiry.Backlog(), worldExpiry.HasBatch() ? worldExpiry.Batch().size() : (size_t)0, worldExpiry.Queued());
        for (const auto& d : deferredKills)
            printf("[WORLD] UNRESOLVED at shutdown: deferred kill of monster %u by character %lld never posted (no reward)\n",
                d.k.monsterWire, (long long)d.k.killerCharacterId);
        deferredKills.clear();
        worldSvc->Stop(!worldFailStop);
        worldSvc.reset();
        MonsterManager::GetInstance().respawnGate = nullptr;
    }

    void FailStopWorld(const char* why)
    {
        if (worldFailStop) return;
        ClearGatewayAuthority();  // first: the Gateway must stop routing here before anything else happens
        worldFailStop = true;
        StopSocial();  // forget every recipient and stop the bridge: no social delivery from a failing node
        printf("[WORLD] FAIL-STOP: %s. No more world writes; saving characters and shutting down (exit 4)\n", why);
        PlayerManager::GetInstance().ForEachPlayer([&](uint32_t sid, PlayerEntity&) {
            if (auto session = NetworkManager::GetInstance().GetSession(sid))
                SendError(session, 503, "World authority lost: server is shutting down");
        });
        RequestStop();
    }

    // Registry heartbeat lost (Refused, or no Ok within registryHeartbeatFailMs): same fail-stop as a lost region lease.
    void CheckRegistration()
    {
        if (!registryHeartbeat || worldFailStop) return;
        std::string why;
        if (registryHeartbeat->ShouldFailStop(why))
        {
            const std::string msg = "registration lost (" + why + ")";
            FailStopWorld(msg.c_str());
        }
    }

    void CheckWorldLease()
    {
        if (!worldSvc || worldFailStop) return;
        if (!worldSvc->LeaseUsableNow())
            FailStopWorld(worldSvc->LeaseLost() ? "region lease lost" : "region lease not renewed within TTL minus safety margin");
        if (worldResyncWanted && !worldResyncInflight && mmo::platform::NowMs() >= worldResyncNotBefore && worldSvc->PostLoad(0))
        {
            worldResyncWanted = false;
            worldResyncInflight = true;
        }
    }

    void RequestWorldResync() { worldResyncWanted = true; }

    // Adds a committed ground item to the view. False if already shown or the view is full.
    // broadcast: send the drop now to the players whose AOI (3x3 cells) contains it, and always to the killer.
    bool ShowWorldItem(uint64_t entityId, uint64_t generation, uint32_t itemId, float x, float y, bool broadcast,
                       uint32_t killerSession = 0, uint64_t lifetimeOverride = 0)
    {
        if (worldItems.KnowsEntity(entityId)) return false;
        const uint64_t now = mmo::platform::NowMs();
        const uint32_t wire = groundItems.Spawn(itemId, x, y, now, lifetimeOverride);
        if (!wire)
        {
            // Never a permanent invisible drop: the committed item is despawned durably right away.
            printf("[WORLD] ground item %llu committed but not shown (view full): expiring it\n", (unsigned long long)entityId);
            QueueWorldExpiry({ entityId, generation });
            return false;
        }
        if (!worldItems.Add(wire, entityId, generation))
        {
            groundItems.Remove(wire);
            return false;
        }
        itemAoi.Upsert(mmo::core::MakeKey(mmo::core::EntityKind::Item, wire), x, y);
        if (broadcast)
        {
            aoi.ForEachNearPoint(x, y, 1, [&](mmo::core::EntityKey k) {
                if (mmo::core::KindOf(k) == mmo::core::EntityKind::Player) SendItemDropTo(mmo::core::IdOf(k), wire);
            });
            if (killerSession) SendItemDropTo(killerSession, wire);
        }
        return true;
    }

    // S2C_ItemDrop of a ground item to one session, once (recorded in its ItemView). False if not sent.
    bool SendItemDropTo(uint32_t sid, uint32_t wire)
    {
        const auto* g = groundItems.Find(wire);
        if (!g) return false;
        auto to = NetworkManager::GetInstance().GetSession(sid);
        const PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(sid);
        if (!to || !to->IsLive() || !p || !p->characterCreated) return false;
        if (!itemViews[sid].seen.insert(wire).second) return false;
        ItemData itemData;
        ItemDatabase::GetInstance().GetItemData(g->itemId, itemData);
        S2C_ItemDrop drop{};
        drop.itemEntityId = wire;
        drop.itemId = g->itemId;
        mmo::platform::CopyStr(drop.itemName, itemData.name);
        drop.rarity = itemData.rarity;
        drop.x = g->x;
        drop.y = g->y;
        SendPacket(to, PacketType::S2C_ItemDrop, &drop, sizeof(drop));
        return true;
    }

    // Ground-item AOI enter: every live player gets the items of its 3x3 cells it was not sent yet. Rescans only
    // when the player changed cell or the item grid changed (no per-tick work otherwise).
    void SyncGroundItemViews()
    {
        if (itemViews.empty() && itemAoi.Size() == 0) return;
        const uint64_t ver = itemAoi.Version();
        std::vector<uint32_t> nearIds, leftIds;
        PlayerManager::GetInstance().ForEachPlayer([&](uint32_t sid, PlayerEntity& p) {
            if (!p.characterCreated) return;
            ItemView& v = itemViews[sid];
            const int cell = itemAoi.CellOf(p.x, p.y);
            if (v.cell == cell && v.version == ver) return;
            v.cell = cell;
            v.version = ver;
            // Leave first (bounded: seen + near items, both <= MAX_ITEMS_PER_MAP; only on a cell / item-grid change).
            nearIds.clear();
            itemAoi.ForEachNearPoint(p.x, p.y, 1, [&](mmo::core::EntityKey k) { nearIds.push_back(mmo::core::IdOf(k)); });
            std::sort(nearIds.begin(), nearIds.end());
            leftIds.clear();
            for (auto it = v.seen.begin(); it != v.seen.end();)
            {
                if (std::binary_search(nearIds.begin(), nearIds.end(), *it)) { ++it; continue; }
                leftIds.push_back(*it);
                it = v.seen.erase(it);
            }
            if (!leftIds.empty())
            {
                std::sort(leftIds.begin(), leftIds.end());
                OnGroundItemsLeave(sid, leftIds);
            }
            for (const uint32_t wire : nearIds) SendItemDropTo(sid, wire);
        });
    }

    // Ground-item AOI leave: itemIds (wire ids, ascending) were known by the session and are no longer in its 3x3
    // view; they are already removed from its seen set (a later re-entry re-sends S2C_ItemDrop). Game thread.
    // Default: one S2C_ItemLeave {itemEntityId} per id to the session (never an ItemPickup).
    virtual void OnGroundItemsLeave(uint32_t sessionId, const std::vector<uint32_t>& itemIds)
    {
#ifdef MMO_GAMESERVER_TEST_SEAM
        if (testOnGroundItemsLeave) testOnGroundItemsLeave(sessionId, itemIds);
#endif
        auto to = NetworkManager::GetInstance().GetSession(sessionId);
        if (!to || !to->IsLive()) return;
        for (const uint32_t wire : itemIds)
        {
            S2C_ItemLeave leave{};
            leave.itemEntityId = wire;
            if (!PacketValidation::ValidItemLeavePayload((const char*)&leave, sizeof(leave))) continue;  // never id 0
            SendPacket(to, PacketType::S2C_ItemLeave, &leave, sizeof(leave));
        }
    }
#ifdef MMO_GAMESERVER_TEST_SEAM
    std::function<void(uint32_t, const std::vector<uint32_t>&)> testOnGroundItemsLeave;  // test seam (set directly)
#endif

    // Removal of a ground item: S2C_ItemPickup to exactly the sessions that were sent its drop.
    void SendItemGone(uint32_t wire, uint32_t playerId)
    {
        itemAoi.Remove(mmo::core::MakeKey(mmo::core::EntityKind::Item, wire));
        S2C_ItemPickup gone{};
        gone.itemEntityId = wire;
        gone.playerId = playerId;
        S2C_ItemPickup anon = gone;
        anon.playerId = 0;  // GM /hide: non-GM recipients never learn a hidden picker's id
        const bool hiddenPicker = playerId != 0 && gmHiddenSessions.count(playerId) != 0;
        auto& net = NetworkManager::GetInstance();
        for (auto& kv : itemViews)
        {
            if (!kv.second.seen.erase(wire)) continue;
            auto to = net.GetSession(kv.first);
            if (!to || !to->IsLive()) continue;
            if (hiddenPicker && kv.first != playerId && !GmLevelOf(kv.first) && !GmSameParty(kv.first, playerId)) SendPacket(to, PacketType::S2C_ItemPickup, &anon, sizeof(anon));
            else SendPacket(to, PacketType::S2C_ItemPickup, &gone, sizeof(gone));
        }
    }

    // Drops the DB identity of a wire id unless a pickup of it is still pending (its reply needs it).
    void ForgetWorldItem(uint32_t wire)
    {
        worldItems.Forget(wire, worldLedger && worldLedger->PickupPending(wire));
    }

    // Removes an item for everyone (taken). playerId 0 = taken elsewhere / unknown.
    void RemoveWorldItem(uint32_t wire, uint32_t playerId)
    {
        if (groundItems.Remove(wire)) SendItemGone(wire, playerId);
        ForgetWorldItem(wire);
    }

    static bool HasRoomFor(const PlayerEntity& p, uint32_t itemId)
    {
        for (int i = 0; i < MAX_INVENTORY_SLOTS; i++)
            if ((p.inventory[i].itemId == 0 && p.inventory[i].quantity == 0) || (p.inventory[i].itemId == itemId && p.inventory[i].quantity > 0))
                return true;
        return false;
    }

    // LevelUp: the player and the players that see it (AOI), never the whole server.
    void SendLevelUp(uint32_t sid, const PlayerEntity& p)
    {
        S2C_LevelUp levelUp;
        levelUp.playerId = sid;
        levelUp.newLevel = p.level;
        levelUp.newMaxHp = p.currentStats.maxHp;
        levelUp.newMaxMp = p.currentStats.maxMp;
        levelUp.newAttack = p.currentStats.attack;
        levelUp.newDefense = p.currentStats.defense;
        SendToSubjectAndObservers(sid, PacketType::S2C_LevelUp, &levelUp, sizeof(levelUp));
    }

    // ---- Schema16 E2: wide Build2 senders (S2C 1050 / 1051 / 1052). Exp16 only; never a Legacy fallback. ----
    // The send context is read from THIS connection right before preparation: the session must still be the
    // network manager's current instance, live, entered, with an accepted Hello whose build supports the wide wire.
    struct Exp16WireStats { uint64_t frames = 0, refused = 0, rankingBatches = 0, rankingRefused = 0; } exp16Wire;
    Exp16WireDispatch::SendContext Exp16Context(const std::shared_ptr<NetworkSession>& s)
    {
        Exp16WireDispatch::SendContext c;
        c.profile = expProfile == mmo::store::ExperienceProfile::Exp16 ? Exp16WireDispatch::Profile::Exp16 : Exp16WireDispatch::Profile::Legacy;
        if (!s) return c;
        const auto cur = NetworkManager::GetInstance().GetSession(s->sessionId);
        c.currentSession = cur && cur.get() == s.get();
        c.live = s->IsLive();
        const PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(s->sessionId);
        c.entered = p && p->characterCreated;
        auto it = helloStates.find(s->sessionId);
        if (it != helloStates.end() && it->second.phase == HelloPhase::Accepted && it->second.session.lock().get() == s.get())
        {
            c.helloAccepted = true;
            // build3 policy: an exact dev3 session privately selects the baseline Build2 widths (width decision only).
            c.acceptedBuild = UsesBuild2PayloadWidths(s->sessionId) ? GameplayV2Wire::Build : it->second.acceptedClientBuild;
        }
        return c;
    }
    template <size_t N> void QueueWideFrame(const std::shared_ptr<NetworkSession>& s, const std::array<uint8_t, N>& bytes)
    {
        FlushPendingChatFor(s);
        s->QueueSend(bytes.data(), bytes.size());  // complete frame (header included): queued once, never via SendPacket
        exp16Wire.frames++;
    }
    // 1051: the same recipients and GM masking as the Legacy MonsterDie; each recipient gets its own checked frame.
    void BroadcastMonsterDeath64(uint32_t wire, uint32_t killerSession, uint64_t exp, uint32_t gold)
    {
        GameplayV2Wire::MonsterDeath v;
        v.monsterId = wire;
        v.killerId = killerSession;
        v.exp = exp;
        v.gold = gold;
        GameplayV2Wire::MonsterDeath masked = v;
        masked.killerId = 0;
        const bool hidden = killerSession && gmHiddenSessions.count(killerSession);
        auto& net = NetworkManager::GetInstance();
        std::unordered_set<uint32_t> sent;
        auto sendTo = [&](uint32_t id) {
            if (!sent.insert(id).second) return;
            auto to = net.GetSession(id);
            if (!to || !to->IsLive()) return;
            const PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(id);
            if (!p || !p->characterCreated) return;
            const bool mask = hidden && id != killerSession && p->gmLevel == 0 && !GmSameParty(id, killerSession);
            Exp16WireDispatch::DeathFrame f;
            if (Exp16WireDispatch::PrepareDeath(Exp16Context(to), mask ? masked : v, f)) QueueWideFrame(to, f.bytes);
            else exp16Wire.refused++;
        };
        if (const MonsterEntity* m = MonsterManager::GetInstance().GetMonster(wire))
            aoi.ForEachNearPoint(m->x, m->y, 1, [&](mmo::core::EntityKey k) {
                if (mmo::core::KindOf(k) == mmo::core::EntityKind::Player && !IsMotion(mmo::core::IdOf(k))) sendTo(mmo::core::IdOf(k));
            });
        if (killerSession && !IsMotion(killerSession)) sendTo(killerSession);
        for (const auto& kv : motion)
            if (kv.second.seenMonsters.count(wire)) sendTo(kv.first);
    }

    void BroadcastMonsterDie(uint32_t wire, uint32_t killerSession, uint64_t exp, uint32_t gold)
    {
        if (killerSession != 0 && DungeonXferOn())  // lane dxfer: every death with a killer passes here (boss -> clear)
        {
            const PlayerEntity* killer = PlayerManager::GetInstance().GetPlayer(killerSession);
            const MonsterEntity* dead = MonsterManager::GetInstance().GetMonster(wire);
            if (killer && dead) DungeonOnMonsterKilled(*killer, *dead);
        }
        if (expProfile == mmo::store::ExperienceProfile::Exp16) { BroadcastMonsterDeath64(wire, killerSession, exp, gold); return; }
        S2C_MonsterDie diePacket;
        diePacket.monsterId = wire;
        diePacket.killerId = killerSession;
        diePacket.expReward = mmo::exp64::CheckedV15ExpU32(exp, "S2C_MonsterDie.expReward");  // Build1 wire u32
        diePacket.goldReward = gold;
        // Legacy sessions: the players near the monster (3x3 AOI cells of its position) and the killer (its reward).
        // Opted-in (v1) sessions: only if the monster is in their AOI (announced and not left).
        std::vector<char> buffer(sizeof(PacketHeader) + sizeof(diePacket));
        PacketHeader* header = (PacketHeader*)buffer.data();
        header->type = PacketType::S2C_MonsterDie;
        header->size = (uint32_t)sizeof(diePacket);
        memcpy(buffer.data() + sizeof(PacketHeader), &diePacket, sizeof(diePacket));
        // GM /hide: a non-GM recipient never learns a hidden killer's id (killerId 0 = unknown killer).
        std::vector<char> masked;
        if (killerSession && gmHiddenSessions.count(killerSession))
        {
            masked = buffer;
            S2C_MonsterDie m = diePacket;
            m.killerId = 0;
            memcpy(masked.data() + sizeof(PacketHeader), &m, sizeof(m));
        }
        auto& net = NetworkManager::GetInstance();
        size_t receivers = 0;
        std::unordered_set<uint32_t> sent;
        auto sendTo = [&](uint32_t id) {
            if (!sent.insert(id).second) return;
            auto to = net.GetSession(id);
            if (!to || !to->IsLive()) return;
            const PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(id);
            if (!p || !p->characterCreated) return;
            FlushPendingChatFor(to);
            if (!masked.empty() && id != killerSession && p->gmLevel == 0 && !GmSameParty(id, killerSession)) { to->QueueSend(masked.data(), masked.size()); receivers++; return; }
            to->QueueSend(buffer.data(), buffer.size());
            receivers++;
        };
        if (const MonsterEntity* m = MonsterManager::GetInstance().GetMonster(wire))
            aoi.ForEachNearPoint(m->x, m->y, 1, [&](mmo::core::EntityKey k) {
                if (mmo::core::KindOf(k) == mmo::core::EntityKind::Player && !IsMotion(mmo::core::IdOf(k))) sendTo(mmo::core::IdOf(k));
            });
        if (killerSession && !IsMotion(killerSession)) sendTo(killerSession);
        for (const auto& kv : motion)
            if (kv.second.seenMonsters.count(wire)) sendTo(kv.first);
        metrics.Out(receivers, receivers * buffer.size());
    }

    // ---- per-character ordering of world grants (WorldAuthority GateWorldGrant) ----
    // A kill reward / pickup is committed against the character's committed DB row (ActorFence::expectedDataVersion,
    // checked in the world transaction). It is posted only when every ordinary save of the character is durable and
    // memory equals the last posted snapshot; while it is deferred or in flight the character's item/economy
    // mutations are refused, so no older snapshot can race it (StaleSnapshot) and roll an item mutation back.
    bool WorldGrantBusy(int64_t characterDbId) const
    {
        auto it = worldGrantsInFlight.find(characterDbId);
        if (it != worldGrantsInFlight.end() && it->second > 0) return true;
        for (const auto& d : deferredKills)
        {
            if (d.k.killerCharacterId == characterDbId) return true;
            for (const auto& m : d.k.participants)  // schema17 lane D2: every frozen party participant (empty otherwise)
                if (m.characterId == characterDbId) return true;
        }
        return false;
    }

    // Refuses an item/economy mutation while a world grant of the character is deferred or in flight.
    bool RefuseIfWorldGrantBusy(const std::shared_ptr<NetworkSession>& session, const PlayerEntity& p)
    {
        if (p.characterDbId == 0 || !WorldGrantBusy(p.characterDbId)) return false;
        SendError(session, 409, "Busy: a reward is being committed, try again");
        return true;
    }

    // Economy part of the character (what a world grant or an item mutation changes) differs from the last
    // posted snapshot.
    bool EconomyDirty(uint32_t sid, const PlayerEntity& p)
    {
        auto it = lastSaved.find(sid);
        if (it == lastSaved.end()) return true;
        const mmo::persist::CharacterRecord r = ToRecord(p);
        const auto& a = it->second;
        return a.id != r.id || a.level != r.level || a.exp != r.exp || a.gold != r.gold || a.inventory != r.inventory ||
            a.equipment != r.equipment || a.dataVersion != r.dataVersion;
    }

    // The ActorFence of the character's held lease (PersistenceService, thread-safe). False: no valid local lease.
    bool ActorFenceOf(const PlayerEntity& p, mmo::store::ActorFence& out)
    {
        const int64_t id = p.characterDbId;
        if (!persistence || !persistence->LeasesEnabled() || !characterLeases.Tracks(id) || characterLeases.IsLost(id)) return false;
        mmo::core::LeaseDeadline d;
        if (!persistence->LeaseDeadlineOf(id, d)) return false;
        const uint64_t epoch = characterLeases.EpochOf(id);
        if (!mmo::core::LocalLeaseUsable(true, d, epoch, std::chrono::steady_clock::now())) return false;
        const mmo::store::NodeIdentity node = persistence->CharacterNode();
        out = { id, node.node, node.boot, epoch, p.dataVersion };
        return true;
    }

    mmo::core::world::GrantGate GateGrant(int64_t characterDbId, uint32_t session, uint64_t waitedMs, uint64_t maxWaitMs, bool selfInFlight)
    {
        mmo::core::world::GrantGateInput in;
        uint32_t sid = 0;
        PlayerEntity* p = FindOnlineCharacter(characterDbId, sid);
        mmo::store::ActorFence f;
        in.online = p != nullptr && sid == session;
        in.leaseLost = saves->IsLeaseLost(characterDbId) || characterLeases.IsLost(characterDbId);
        in.leaseUsable = p && ActorFenceOf(*p, f);
        in.held = saves->IsHeld(characterDbId);
        in.fenced = saves->IsFenced(characterDbId);
        in.reloadInFlight = reloads.count(characterDbId) != 0;
        in.savesPending = saves->HasPending(characterDbId);
        in.economyDirty = p && EconomyDirty(sid, *p);
        auto g = worldGrantsInFlight.find(characterDbId);
        in.grantInFlight = selfInFlight || (g != worldGrantsInFlight.end() && g->second > 0);
        in.waitedMs = waitedMs;
        in.maxWaitMs = maxWaitMs;
        const auto gate = mmo::core::world::GateWorldGrant(in);
        // Flush: a dirty economy state is saved now so the grant can go out once that save is durable.
        if (gate == mmo::core::world::GrantGate::Wait && p && in.economyDirty && !in.held && !in.fenced) SaveCharacter(sid, *p);
        return gate;
    }

    // The monster's life was not ended in the DB (refused / never posted): it stays alive locally (never announced
    // dead without a committed kill), HP from its durable state clamped to >= 1.
    void KeepMonsterAlive(uint32_t wire)
    {
        MonsterEntity* m = MonsterManager::GetInstance().GetMonster(wire);
        if (!m) return;
        int32_t hp = m->maxHp;
        if (worldLedger)
            if (const auto* life = worldLedger->Monster(wire))
                if (life->hasState && life->state.hp > 0) hp = (std::min)(life->state.hp, m->maxHp);
        m->isAlive = true;
        m->hp = (std::max)(1, hp);
        m->respawnTime = 0;
    }

    // A hit left this monster alive (or it moved, see MarkMovedMonsters): record its HP + position for the next
    // durable checkpoint (WorldService batches; never per hit / per step).
    void MarkMonsterHpDirty(const MonsterEntity& m)
    {
        if (!worldSvc || worldFailStop || !worldLedger || !m.isAlive || m.hp <= 0) return;
        const auto* life = worldLedger->Monster(m.id);
        if (!life || life->generation == 0 || !life->alive || life->killPending || life->respawnPending) return;
        worldSvc->MarkMonsterHp(mmo::core::world::MonsterEntityId(mapContext.mapId, m.id), life->generation, m.hp, m.x, m.y);
        if (m.id >= 1) monsterMoveThrottle.Note(m.id - 1, m.x, m.y);
    }

    // Once per tick: alive monsters that moved more than the throttle threshold since their last mark are marked
    // dirty (schema v11 position checkpoint), bounding the dirty rate by distance, not by tick.
    void MarkMovedMonsters()
    {
        if (!worldSvc || worldFailStop || !worldLedger) return;
        for (const MonsterEntity& m : MonsterManager::GetInstance().GetMonsters())
            if (m.isAlive && m.id >= 1 && monsterMoveThrottle.Moved(m.id - 1, m.x, m.y)) MarkMonsterHpDirty(m);
    }

    // True while a kill of this monster's current life is posted/deferred or its outcome is unknown (no die sent yet).
    bool MonsterDeathPending(uint32_t wire) const
    {
        if (!worldLedger) return false;
        const mmo::core::world::MonsterLife* life = worldLedger->Monster(wire);
        return life && life->killPending;
    }

    // Called once when a monster's HP reached 0 in memory. Defers/posts CommitKill; grants and announces nothing yet.
    void OnMonsterKilled(uint32_t killerSession, const PlayerEntity& killer, const MonsterEntity& monster)
    {
        namespace w = mmo::core::world;
        if (gmSpawned.count(monster.id))
        {
            // GM /spawn monster: not in the world ledger, never persisted. Dies for good, grants nothing.
            if (MonsterEntity* m = MonsterManager::GetInstance().GetMonster(monster.id)) m->respawnTime = UINT64_MAX;
            BroadcastMonsterDie(monster.id, killerSession, 0, 0);
            return;
        }
        if (!worldSvc)
        {
            BroadcastMonsterDie(monster.id, killerSession, 0, 0);  // no world authority configured: legacy, no reward
            return;
        }
        w::MonsterLife* life = worldLedger ? worldLedger->Monster(monster.id) : nullptr;
        if (worldFailStop || !life || killer.characterDbId <= 0)
        {
            KeepMonsterAlive(monster.id);
            return;
        }
        w::PendingKill k;
        k.request = worldLedger->NextRequest();
        k.monsterWire = monster.id;
        k.entityId = w::MonsterEntityId(mapContext.mapId, monster.id);
        k.generation = life->generation;
        k.killerCharacterId = killer.characterDbId;
        k.killerSession = killerSession;
        k.exp = mmo::exp64::CheckedV15ExpToI64(monster.expReward, "PendingKill.exp");
        k.gold = monster.goldReward;
        const uint32_t itemId = fixtureDropItem ? fixtureDropItem
            : ItemDatabase::GetInstance().RollDrop(monster);  // RNG resolved here, never re-rolled
        ItemData itemData;
        uint64_t dropId = 0;
        if (itemId && ItemDatabase::GetInstance().GetItemData(itemId, itemData) &&
            w::DropEntityId(mapContext.mapId, monster.id, k.generation, 0, dropId))
        {
            w::DropPlan d;
            d.entityId = dropId;
            d.itemId = (int32_t)itemId;
            d.count = 1;
            d.x = monster.x + ((float)rand() / RAND_MAX - 0.5f) * 2;
            d.y = monster.y + ((float)rand() / RAND_MAX - 0.5f) * 2;
            k.drops.push_back(d);
        }
        mmo::store::KillRequest req;
        req.request = k.request;
        req.entityId = k.entityId;
        req.generation = k.generation;
        req.killerCharacterId = k.killerCharacterId;
        req.expReward = k.exp;
        req.goldReward = k.gold;
        for (const auto& d : k.drops) req.drops.push_back({ d.entityId, 1, d.itemId, d.count, d.x, d.y });  // position stored
        // Loot windows: owner = the killer's permanent CharacterId; eligible = its party members right now
        // (Members order, leader first; the killer alone if partyless). Captured once here, stored with the drops,
        // immutable afterwards: a later joiner is never eligible. The Map-local PartyId is NOT stored (reused after
        // a restart). The store stamps the deadlines with its own clock.
        if (!k.drops.empty())
        {
            const auto pid = parties.PartyOf(k.killerCharacterId);
            if (pid != 0) req.lootEligible = parties.Members(pid);
            if (std::find(req.lootEligible.begin(), req.lootEligible.end(), k.killerCharacterId) == req.lootEligible.end())
                req.lootEligible.push_back(k.killerCharacterId);
            if (req.lootEligible.size() > mmo::store::kMaxLootEligible)
            {
                // Never expected (party cap 7): keep the killer and the first members, the killer first.
                std::vector<int64_t> cut{ k.killerCharacterId };
                for (const int64_t c : req.lootEligible)
                    if (c != k.killerCharacterId && cut.size() < mmo::store::kMaxLootEligible) cut.push_back(c);
                req.lootEligible.swap(cut);
            }
            req.lootOwnerMs = lootOwnerMs;
            req.lootPublicMs = lootPublicMs;
        }
        // Party loot modes / money split: decided here (once, at kill time) but NOT applied yet. The world store
        // persists loot_owner = killerCharacterId and CommitKill credits goldReward to the killer only (under the
        // killer's fence), so another owner or per-member gold needs a Persistence change (KillRequest owner +
        // per-recipient gold credits) outside Server/Core. Until then the request above stays byte-identical in
        // every mode; non-Basic decisions are kept for diagnostics only. Basic parties and solo kills skip this.
        if (const auto lpid = parties.PartyOf(k.killerCharacterId);
            lpid != 0 && partyLoot.ModeOf(lpid) != mmo::core::partyloot::Mode::Basic)
        {
            PartyLootPlan plan = PlanPartyLoot(k.killerCharacterId, k.drops.empty() ? 0 : k.drops.front().entityId,
                (uint64_t)(std::max)(k.gold, (int64_t)0), mmo::platform::NowMs());
            if (verbose)
                printf("[LOOT] party %u mode %u kill by %lld: planned owner %lld, %zu money shares (not applied: store "
                    "owner/gold are killer-only)\n", plan.party, (unsigned)plan.mode, (long long)k.killerCharacterId,
                    (long long)plan.item.owner, plan.money.size());
            if (partyLootPlans.size() >= kGameServerMaxLootPlans) partyLootPlans.erase(partyLootPlans.begin());
            partyLootPlans.push_back(std::move(plan));
        }
        req.finalState = w::EncodeMonsterState({ (uint32_t)monster.type, monster.x, monster.y, 0 });
        req.eventPayload = "kill monster=" + std::to_string(k.entityId) + " gen=" + std::to_string(k.generation) +
            " by=" + std::to_string(k.killerCharacterId);
        mmo::store::KillPartyRequest partyReq;
        if (partyAwards && !FreezePartyAward(killer, monster, k, partyReq))
        {
            KeepMonsterAlive(monster.id);  // fail closed: no reward, nothing written
            return;
        }
        if (!worldLedger->BeginKill(k))
        {
            KeepMonsterAlive(monster.id);
            return;
        }
        const uint64_t now = mmo::platform::NowMs();
        if (!req.lootEligible.empty() && lootPublicMs > 0)
            for (const auto& d : k.drops) RememberLocalLootGate(d.entityId, k.killerCharacterId, req.lootEligible, now);
        if (k.party)
        {
            partyReq.base = std::move(req);
            deferredKills.push_back({ k, mmo::store::KillRequest{}, now, std::move(partyReq) });
        }
        else deferredKills.push_back({ k, std::move(req), now });
        PumpDeferredKills(now);
    }

    // Schema17 party award (lane D2, Mode A LocalRoster): freezes the killer's map-local PartyCore roster at the death
    // (the killer alone if partyless) and computes each eligible member's award with partyaward::Collect (approved
    // 18-tile inclusive circle, alive, online, same map; ComposeApproved EXP floored once; equal gold split, remainder by
    // CharId; nobody eligible -> the killer gets the gold). The plan (eligibleN, lines without fences) is final here: it
    // is never recomputed, so every transport retry carries the same content under the same RequestId. Fences are
    // filled when the kill is posted (PumpDeferredKills). False: invalid roster / EXP domain -> the caller fails closed.
    bool FreezePartyAward(const PlayerEntity& killer, const MonsterEntity& monster, mmo::core::world::PendingKill& k,
        mmo::store::KillPartyRequest& out)
    {
        namespace pa = mmo::core::partyaward;
        // One process serves one map: every online member here is on this map. PartyExperienceRules refuses map 0.
        const uint32_t localMap = mapContext.mapId != 0 ? mapContext.mapId : 1u;
        pa::KillContext kc;
        kc.killer = killer.characterDbId;
        kc.monsterLevel = monster.level;
        kc.baseExp = k.exp;
        kc.gold = monster.goldReward;
        kc.mapId = localMap;
        kc.x = monster.x;
        kc.y = monster.y;
        std::vector<int64_t> roster;
        if (const auto pid = parties.PartyOf(killer.characterDbId); pid != 0) roster = parties.Members(pid);
        if (std::find(roster.begin(), roster.end(), killer.characterDbId) == roster.end()) roster.push_back(killer.characterDbId);
        std::vector<pa::MemberSnapshot> snap;
        std::unordered_map<int64_t, uint32_t> sessionOf;
        for (const int64_t id : roster)
        {
            pa::MemberSnapshot m;
            m.id = id;
            uint32_t sid = 0;
            if (const PlayerEntity* p = FindOnlineCharacter(id, sid))
            {
                m.online = true;
                m.alive = !p->vitals.dead && p->hp > 0;
                m.level = p->level;
                m.mapId = localMap;
                m.x = p->x;
                m.y = p->y;
                sessionOf[id] = sid;
            }
            snap.push_back(m);
        }
        const pa::Result plan = pa::Collect(kc, snap);
        if (!plan)
        {
            partyAwardStats.refusedPlans++;
            printf("[PARTY17] kill of monster %u by character %lld refused: invalid roster or EXP domain (status %d); "
                "no reward, monster stays alive\n", monster.id, (long long)killer.characterDbId, (int)plan.status);
            return false;
        }
        out = mmo::store::KillPartyRequest{};
        out.mode = uint8_t(mmo::store::PartyAwardMode::LocalRoster);
        out.monsterLevel = monster.level;
        k.party = true;
        k.participants.clear();
        bool killerListed = false;
        if (plan.status == pa::Status::Ok)
        {
            out.eligibleN = (uint8_t)plan.n;
            for (const pa::Entry& e : plan.entries)
            {
                mmo::store::PartyAwardLine l;
                l.characterId = e.id;
                for (const auto& m : snap)
                    if (m.id == e.id) l.level = m.level;
                l.expIntended = e.exp;
                l.goldIntended = e.gold;
                out.awards.push_back(l);
                mmo::core::world::PendingKill::Participant m;
                m.characterId = e.id;
                m.session = sessionOf[e.id];
                k.participants.push_back(m);
                if (e.id == killer.characterDbId) killerListed = true;
            }
        }
        else out.eligibleN = 0;  // EmptyEligible: explicit empty set; the store credits the killer the gold
        if (!killerListed)
        {
            mmo::core::world::PendingKill::Participant m;
            m.characterId = killer.characterDbId;
            m.session = sessionOf[killer.characterDbId];
            k.participants.push_back(m);
        }
        std::sort(k.participants.begin(), k.participants.end(),
            [](const auto& a, const auto& b) { return a.characterId < b.characterId; });
        return true;
    }

    // Schema17 lane D2: authoritative reload of every participant of a party kill (or the killer of a plain kill).
    // Offline participants need nothing (their next load reads the DB row); never applies historical values.
    void HoldKillParticipantsForReload(const mmo::core::world::PendingKill& k)
    {
        auto hold = [&](int64_t id) {
            uint32_t sid = 0;
            if (PlayerEntity* p = FindOnlineCharacter(id, sid))
                if (!saves->IsLeaseLost(id) && !characterLeases.IsLost(id) && !saves->IsHeld(id)) saves->HoldForReload(id, p->accountDbId);
        };
        for (const auto& m : k.participants) hold(m.characterId);
    }

    // Posts deferred kills whose killer is ready (saves durable, no other grant in flight); refuses those that
    // waited too long or whose killer left / lost the lease (no reward, monster alive again). Every loop.
    void PumpDeferredKills(uint64_t now)
    {
        namespace w = mmo::core::world;
        if (deferredKills.empty()) return;
        std::vector<DeferredKill> work;
        work.swap(deferredKills);
        std::vector<DeferredKill> keep;
        std::unordered_set<int64_t> postedNow;
        for (auto& d : work)
        {
            const int64_t cid = d.k.killerCharacterId;
            auto abort = [&](const char* why) {
                w::PendingKill undo;
                worldLedger->TakeKill(d.k.request, undo);
                worldLedger->AbortKill(d.k.monsterWire);
                KeepMonsterAlive(d.k.monsterWire);
                printf("[WORLD] kill of monster %u by character %lld not committed (%s): no reward, monster stays alive\n",
                    d.k.monsterWire, (long long)cid, why);
                // Fail closed: the killer's DB row decides its state, the region read confirms the monster's life.
                uint32_t ksid = 0;
                if (PlayerEntity* kp = FindOnlineCharacter(cid, ksid))
                    if (!saves->IsLeaseLost(cid) && !characterLeases.IsLost(cid) && !saves->IsHeld(cid)) saves->HoldForReload(cid, kp->accountDbId);
                if (worldSvc && !worldFailStop) RequestWorldResync();
            };
            if (!worldSvc || worldFailStop)
            {
                abort("world authority stopped");
                continue;
            }
            if (d.k.party)
            {
                // Schema17 lane D2: every participant must be ready (same rule as a single killer); any refusal aborts
                // the whole kill (the frozen roster is never re-planned), any wait keeps it deferred.
                bool wait = false, refuse = false;
                for (const auto& m : d.k.participants)
                {
                    const auto g = GateGrant(m.characterId, m.session, now - d.since, w::kMaxGrantWaitMs, postedNow.count(m.characterId) != 0);
                    if (g == w::GrantGate::Refuse) refuse = true;
                    else if (g == w::GrantGate::Wait) wait = true;
                }
                if (!refuse && wait)
                {
                    keep.push_back(std::move(d));
                    continue;
                }
                std::vector<mmo::store::ActorFence> fences;
                for (const auto& m : d.k.participants)
                {
                    uint32_t msid = 0;
                    PlayerEntity* mp = refuse ? nullptr : FindOnlineCharacter(m.characterId, msid);
                    mmo::store::ActorFence f;
                    if (!mp || msid != m.session || !ActorFenceOf(*mp, f)) { refuse = true; break; }
                    fences.push_back(f);
                }
                if (refuse)
                {
                    abort("a party participant is not ready: offline, lease not usable or saves not durable in time");
                    continue;
                }
                w::PendingKill* pk = worldLedger->FindKill(d.k.request);
                for (size_t i = 0; i < d.k.participants.size(); ++i)
                {
                    const auto& f = fences[i];
                    if (f.characterId == cid) d.party.base.actor = f;
                    for (auto& l : d.party.awards)
                        if (l.characterId == f.characterId) l.fence = f;
                    if (pk && i < pk->participants.size() && pk->participants[i].characterId == f.characterId)
                    {
                        auto& m = pk->participants[i];
                        m.leaseNode = f.node;
                        m.leaseBoot = f.boot;
                        m.leaseEpoch = f.epoch;
                        m.expectedDataVersion = f.expectedDataVersion;
                        if (f.characterId == cid)
                        {
                            pk->leaseEpoch = f.epoch;
                            pk->leaseNode = f.node;
                            pk->leaseBoot = f.boot;
                            pk->expectedDataVersion = f.expectedDataVersion;
                        }
                    }
                }
                if (!worldSvc->PostKillParty(d.k.monsterWire, std::move(d.party)))
                {
                    abort("world queue full");
                    continue;
                }
                partyAwardStats.kills++;
                for (const auto& m : d.k.participants)
                {
                    worldGrantsInFlight[m.characterId]++;
                    postedNow.insert(m.characterId);
                }
                continue;
            }
            const auto gate = GateGrant(cid, d.k.killerSession, now - d.since, w::kMaxGrantWaitMs, postedNow.count(cid) != 0);
            if (gate == w::GrantGate::Wait)
            {
                keep.push_back(std::move(d));
                continue;
            }
            uint32_t sid = 0;
            PlayerEntity* p = FindOnlineCharacter(cid, sid);
            mmo::store::ActorFence fence;
            if (gate == w::GrantGate::Refuse || !p || !ActorFenceOf(*p, fence))
            {
                abort("killer not ready: offline, lease not usable or saves not durable in time");
                continue;
            }
            d.req.actor = fence;
            if (w::PendingKill* pk = worldLedger->FindKill(d.k.request))
            {
                pk->leaseEpoch = fence.epoch;
                pk->leaseNode = fence.node;  // schema16 E1: the whole posted ActorFence (Exp16 apply check)
                pk->leaseBoot = fence.boot;
                pk->expectedDataVersion = fence.expectedDataVersion;
            }
            if (!worldSvc->PostKill(d.k.monsterWire, std::move(d.req)))
            {
                abort("world queue full");
                continue;
            }
            worldGrantsInFlight[cid]++;
            postedNow.insert(cid);
        }
        // Kills deferred while this ran (none today) stay after the ones kept, in order.
        for (auto& d : deferredKills) keep.push_back(std::move(d));
        deferredKills.swap(keep);
    }

    // A world grant reply was taken: the character may get its next grant.
    void EndWorldGrant(int64_t characterDbId)
    {
        auto it = worldGrantsInFlight.find(characterDbId);
        if (it == worldGrantsInFlight.end()) return;
        if (--it->second <= 0) worldGrantsInFlight.erase(it);
    }

    // A committed grant: returns the online player when the delta may be applied in memory (same session, same
    // lease epoch, dataVersion exactly the grant's before-version; the caller then sets dataVersion =
    // expectedBefore + 1). Otherwise holds + reloads the character (the DB row already has the grant) or does nothing
    // (offline / lease lost). Never guesses.
    PlayerEntity* CommittedGrantTarget(int64_t characterDbId, uint32_t postSession, uint64_t postEpoch, int64_t expectedBefore,
        int64_t committedAfter, uint32_t& sid)
    {
        namespace w = mmo::core::world;
        PlayerEntity* p = FindOnlineCharacter(characterDbId, sid);
        w::GrantApplyInput in;
        in.online = p != nullptr;
        in.sameSession = p && sid == postSession;
        in.postedEpoch = postEpoch;
        in.currentEpoch = characterLeases.Tracks(characterDbId) ? characterLeases.EpochOf(characterDbId) : 0;
        in.leaseLost = saves->IsLeaseLost(characterDbId) || characterLeases.IsLost(characterDbId);
        in.held = saves->IsHeld(characterDbId);
        in.reloadInFlight = reloads.count(characterDbId) != 0;
        in.memVersion = p ? p->dataVersion : 0;
        in.expectedBefore = expectedBefore;
        in.committedAfter = committedAfter;
        switch (w::DecideGrantApply(in))
        {
        case w::GrantApply::InMemory: return p;
        case w::GrantApply::Reload:
            saves->HoldForReload(characterDbId, p->accountDbId);  // the DB row is authoritative
            printf("[WORLD] character %lld: committed grant applied through an authoritative reload (session %u/%u, "
                "dataVersion %lld, grant before %lld)\n", (long long)characterDbId, sid, postSession, (long long)p->dataVersion,
                (long long)expectedBefore);
            return nullptr;
        case w::GrantApply::Nothing: return nullptr;
        }
        return nullptr;
    }

    // Every kill/pickup RequestId is issued once by WorldLedger and this is its first reply: a Conflict means the
    // id already exists in world_requests with other content, i.e. a RequestId collision with another process.
    static void LogFirstUseRequestConflict(const char* what, const mmo::store::RequestId& r)
    {
        printf("[WORLD] ERROR: %s request id hi=%016llx lo=%016llx refused with Conflict on FIRST use: RequestId "
               "collision with an earlier process (same boot id + nonce?)\n", what,
               (unsigned long long)r.hi, (unsigned long long)r.lo);
    }
    // Schema16 E1: inputs of exp16::DecideKillApply for a committed Exp16 kill reply (game thread).
    mmo::core::exp16::KillApplyInput Exp16KillApplyInput(const mmo::core::world::PendingKill& k, const mmo::store::KillOutcome& o,
        PlayerEntity*& p, uint32_t& sid)
    {
        namespace e16 = mmo::core::exp16;
        e16::KillApplyInput in;
        in.requestMatched = true;  // the caller took the pending kill by this reply's RequestId (WorldLedger::TakeKill)
        in.pendingCharacterId = k.killerCharacterId;
        p = FindOnlineCharacter(k.killerCharacterId, sid);
        in.online = p != nullptr;
        in.onlineCharacterId = p ? p->characterDbId : 0;
        in.leaseLost = saves->IsLeaseLost(k.killerCharacterId) || characterLeases.IsLost(k.killerCharacterId);
        in.postedSession = k.killerSession;
        in.currentSession = p ? sid : 0;
        mmo::store::ActorFence now;
        in.fenceUsable = p && ActorFenceOf(*p, now);
        if (in.fenceUsable) in.current = { now.node, now.boot, now.epoch };
        in.posted = { k.leaseNode, k.leaseBoot, k.leaseEpoch };
        in.held = saves->IsHeld(k.killerCharacterId);
        in.reloadInFlight = reloads.count(k.killerCharacterId) != 0;
        in.replayed = o.replayed;
        in.mustReload = o.mustReload;
        in.after = o.after;
        in.outcomeDataVersion = o.characterDataVersion;
        in.memVersion = p ? p->dataVersion : 0;
        in.expectedBefore = k.expectedDataVersion;
        // Unserialized EXP change: memory level/exp/gold must equal the last posted snapshot, and that snapshot must
        // be of the version the kill was computed against (expectedBefore). Anything else is not provable: reload.
        in.unserializedExpChange = true;
        if (p)
        {
            auto it = lastSaved.find(sid);
            if (it != lastSaved.end())
            {
                const auto& a = it->second;
                uint64_t savedExp = 0;
                in.unserializedExpChange = !(a.id == p->characterDbId && a.dataVersion == k.expectedDataVersion &&
                    a.level == (int32_t)p->level && e16::ExpFromDb(a.exp, savedExp) && savedExp == p->exp &&
                    a.gold == (int64_t)p->gold);
            }
        }
        return in;
    }

    // Schema16 E1: a committed kill under the Exp16 profile. The store's committed after-values (level, exp, gold,
    // dataVersion) are applied in memory only when exp16::DecideKillApply proves them fresh; never GainExp. Every
    // other case holds + reloads the killer (the DB row is authoritative). The death is shown WITHOUT reward data
    // (killer 0, exp 0, gold 0): the reward presentation is S2C 1051 / the EXP sync S2C 1050 (step E2, not here),
    // and a replay never re-emits a historical reward.
    void OnKillCommittedExp16(const mmo::core::world::PendingKill& k, const mmo::core::WorldService::Reply& rep)
    {
        namespace w = mmo::core::world;
        namespace e16 = mmo::core::exp16;
        worldLedger->ResolveKill(k.monsterWire);
        if (w::MonsterLife* life = worldLedger->Monster(k.monsterWire)) life->version++;
        PlayerEntity* p = nullptr;
        uint32_t sid = 0;
        const e16::KillApplyInput in = Exp16KillApplyInput(k, rep.kill, p, sid);
        const e16::KillApplyDecision d = e16::DecideKillApply(in);
        exp16Stats.Count(d);
        switch (d.action)
        {
        case e16::KillApply::Apply:
        {
            e16::Progress g;
            if (!e16::ToProgress(*rep.kill.after, g)) { saves->HoldForReload(k.killerCharacterId, p->accountDbId); break; }  // unreachable: Decide checked
            const uint16_t previousLevel = p->level;
            const uint32_t goldBefore = p->gold;
            p->level = g.level;
            p->exp = g.exp;
            p->gold = g.gold;
            p->dataVersion = g.dataVersion;
            // 1051 presentation of the committed result: applied EXP / gold actually credited (never the request).
            BroadcastMonsterDie(k.monsterWire, k.killerSession, (uint64_t)rep.kill.after->expApplied,
                g.gold >= goldBefore ? g.gold - goldBefore : 0);
            if (auto session = NetworkManager::GetInstance().GetSession(sid)) SendExpUpdate(session);  // 1050
            if (p->level != previousLevel)
            {
                p->RecalculateStats();
                p->hp = p->currentStats.maxHp;  // as a legacy level-up
                p->mp = p->currentStats.maxMp;
                LevelUpVitals(sid, *p);
                printf("[LEVELUP] Session %u: Level %u -> %u (Exp16 committed)\n", sid, previousLevel, p->level);
                SendLevelUp(sid, *p);
            }
            SaveCharacter(sid, *p);  // memory == the committed row now; persists hp/mp like the Legacy path
            break;
        }
        case e16::KillApply::Reload:
            BroadcastMonsterDie(k.monsterWire, 0, 0, 0);  // non-reward death sync; the reload resends 1050
            printf("[EXP16] character %lld: committed kill not applied in memory (%s): hold + authoritative reload\n",
                (long long)k.killerCharacterId, e16::ToString(d.why));
            saves->HoldForReload(k.killerCharacterId, p->accountDbId);
            break;
        case e16::KillApply::Nothing:
            BroadcastMonsterDie(k.monsterWire, 0, 0, 0);
            break;
        }
        for (const auto& dr : k.drops) ShowWorldItem(dr.entityId, 1, (uint32_t)dr.itemId, dr.x, dr.y, true, k.killerSession);
    }

    // Schema17 lane D2: DecideKillApply inputs for ONE participant of a committed party kill (game thread). Same
    // freshness rules as the single killer (Exp16KillApplyInput), with this participant's own posted session, fence and
    // expected data version, and its own committed line.
    mmo::core::exp16::KillApplyInput PartyMemberApplyInput(const mmo::core::world::PendingKill::Participant& m,
        const mmo::store::PartyAwardApplied& line, PlayerEntity*& p, uint32_t& sid)
    {
        namespace e16 = mmo::core::exp16;
        e16::KillApplyInput in;
        in.requestMatched = true;  // the reply was taken by its RequestId (WorldLedger::TakeKill)
        in.pendingCharacterId = m.characterId;
        p = FindOnlineCharacter(m.characterId, sid);
        in.online = p != nullptr;
        in.onlineCharacterId = p ? p->characterDbId : 0;
        in.leaseLost = saves->IsLeaseLost(m.characterId) || characterLeases.IsLost(m.characterId);
        in.postedSession = m.session;
        in.currentSession = p ? sid : 0;
        mmo::store::ActorFence now;
        in.fenceUsable = p && ActorFenceOf(*p, now);
        if (in.fenceUsable) in.current = { now.node, now.boot, now.epoch };
        in.posted = { m.leaseNode, m.leaseBoot, m.leaseEpoch };
        in.held = saves->IsHeld(m.characterId);
        in.reloadInFlight = reloads.count(m.characterId) != 0;
        in.replayed = false;
        in.mustReload = false;
        in.after = line.after;
        in.outcomeDataVersion = line.after.dataVersionAfter;
        in.memVersion = p ? p->dataVersion : 0;
        in.expectedBefore = m.expectedDataVersion;
        in.unserializedExpChange = true;
        if (p)
        {
            auto it = lastSaved.find(sid);
            if (it != lastSaved.end())
            {
                const auto& a = it->second;
                uint64_t savedExp = 0;
                in.unserializedExpChange = !(a.id == p->characterDbId && a.dataVersion == m.expectedDataVersion &&
                    a.level == (int32_t)p->level && e16::ExpFromDb(a.exp, savedExp) && savedExp == p->exp &&
                    a.gold == (int64_t)p->gold);
            }
        }
        return in;
    }

    // Schema17 lane D2: the reply of a CommitKillParty16 (game thread). Never GainExp; never a historical after-value.
    //   Committed (fresh): per participant DecideKillApply -> Apply: memory = the committed after-values + S2C 1050
    //            (absolute EXP) to that member; otherwise hold + authoritative reload. Then ONE 1051 for the kill with
    //            the killer's own applied EXP/gold (0/0 + killer 0 when the killer's line was not applied in memory).
    //   Replayed / mustReload: every participant is reloaded; one non-reward 1051.
    //   Refused: nothing written, monster alive; an actor refusal reloads every participant.
    //   Unknown (Io): parked for the region read, every participant reloaded (their rows decide).
    void OnPartyKillReply(const mmo::core::world::PendingKill& k, const mmo::core::WorldService::Reply& rep)
    {
        namespace w = mmo::core::world;
        namespace e16 = mmo::core::exp16;
        for (const auto& m : k.participants) EndWorldGrant(m.characterId);
        switch (w::Classify(rep.error))
        {
        case w::WriteClass::Committed:
        {
            worldLedger->ResolveKill(k.monsterWire);
            if (w::MonsterLife* life = worldLedger->Monster(k.monsterWire)) life->version++;
            const bool fresh = rep.isParty && rep.party.status == mmo::store::PartyKillStatus::Committed &&
                !rep.kill.replayed && !rep.kill.mustReload && !rep.party.mustReload;
            if (!fresh)
            {
                partyAwardStats.historical++;
                HoldKillParticipantsForReload(k);  // never the historical receipts
                partyAwardStats.reloaded += k.participants.size();
                BroadcastMonsterDie(k.monsterWire, 0, 0, 0);
                partyAwardStats.deathBroadcasts++;
                printf("[PARTY17] kill of monster %u: replayed/historical outcome, %zu participant(s) reloaded\n",
                    k.monsterWire, k.participants.size());
            }
            else
            {
                partyAwardStats.committed++;
                struct Decided { const w::PendingKill::Participant* m; const mmo::store::PartyAwardApplied* line; PlayerEntity* p; uint32_t sid; e16::KillApplyDecision d; };
                std::vector<Decided> decided;
                uint64_t killerExp = 0;
                uint32_t killerGold = 0;
                bool killerApplied = false;
                for (const auto& m : k.participants)
                {
                    const mmo::store::PartyAwardApplied* line = nullptr;
                    for (const auto& l : rep.party.lines)
                        if (l.characterId == m.characterId) line = &l;
                    Decided x{ &m, line, nullptr, 0, { e16::KillApply::Reload, e16::KillRefusal::NoAfter } };
                    if (line)
                    {
                        const e16::KillApplyInput in = PartyMemberApplyInput(m, *line, x.p, x.sid);
                        x.d = e16::DecideKillApply(in);
                    }
                    else x.p = FindOnlineCharacter(m.characterId, x.sid);  // no committed line: not provable -> reload
                    if (x.d.action == e16::KillApply::Apply && m.characterId == k.killerCharacterId)
                    {
                        killerApplied = true;
                        killerExp = (uint64_t)(std::max)(line->expApplied, (int64_t)0);
                        killerGold = (uint32_t)(std::min)((std::max)(line->goldApplied, (int64_t)0), (int64_t)UINT32_MAX);
                    }
                    decided.push_back(x);
                }
                // 1051 exactly once per kill (never per recipient).
                BroadcastMonsterDie(k.monsterWire, killerApplied ? k.killerSession : 0, killerApplied ? killerExp : 0,
                    killerApplied ? killerGold : 0);
                partyAwardStats.deathBroadcasts++;
                for (auto& x : decided)
                {
                    const int64_t id = x.m->characterId;
                    switch (x.d.action)
                    {
                    case e16::KillApply::Apply:
                    {
                        e16::Progress g;
                        PlayerEntity* p = x.p;
                        if (!e16::ToProgress(x.line->after, g)) { saves->HoldForReload(id, p->accountDbId); partyAwardStats.reloaded++; break; }
                        partyAwardStats.applied++;
                        const uint16_t previousLevel = p->level;
                        p->level = g.level;
                        p->exp = g.exp;   // absolute committed value; never GainExp, never a deduction
                        p->gold = g.gold;
                        p->dataVersion = g.dataVersion;
                        if (auto session = NetworkManager::GetInstance().GetSession(x.sid)) SendExpUpdate(session);  // 1050
                        // Only successful Apply owns a current participant binding and valid after-values.
                        EmitPartyRewardHint(x.sid, id, rep.request, *x.line);
                        if (p->level != previousLevel)
                        {
                            p->RecalculateStats();
                            p->hp = p->currentStats.maxHp;
                            p->mp = p->currentStats.maxMp;
                            LevelUpVitals(x.sid, *p);
                            printf("[LEVELUP] Session %u: Level %u -> %u (party award committed)\n", x.sid, previousLevel, p->level);
                            SendLevelUp(x.sid, *p);
                        }
                        SaveCharacter(x.sid, *p);
                        break;
                    }
                    case e16::KillApply::Reload:
                        partyAwardStats.reloaded++;
                        printf("[PARTY17] character %lld: committed party award not applied in memory (%s): hold + authoritative reload\n",
                            (long long)id, e16::ToString(x.d.why));
                        if (x.p && !saves->IsHeld(id)) saves->HoldForReload(id, x.p->accountDbId);
                        break;
                    case e16::KillApply::Nothing:
                        partyAwardStats.nothing++;
                        break;
                    }
                }
            }
            for (const auto& dr : k.drops) ShowWorldItem(dr.entityId, 1, (uint32_t)dr.itemId, dr.x, dr.y, true, k.killerSession);
            break;
        }
        case w::WriteClass::Refused:
            worldLedger->AbortKill(k.monsterWire);
            KeepMonsterAlive(k.monsterWire);
            if (rep.error == mmo::store::WErr::Conflict) LogFirstUseRequestConflict("party kill", rep.request);
            printf("[WORLD] party kill of monster %u gen %llu refused: %s (failed character %lld; no reward, monster stays alive)\n",
                k.monsterWire, (unsigned long long)k.generation, mmo::store::ToString(rep.error), (long long)rep.party.failedCharacterId);
            if (w::IsActorRefusal(rep.error) || rep.error == mmo::store::WErr::NotFound) HoldKillParticipantsForReload(k);
            RequestWorldResync();
            break;
        case w::WriteClass::Unknown:
            worldLedger->ParkUnknownKill(k);
            HoldKillParticipantsForReload(k);
            printf("[WORLD] party kill of monster %u outcome unknown (Io): reloading %zu participant(s) and the region\n",
                k.monsterWire, k.participants.size());
            RequestWorldResync();
            break;
        case w::WriteClass::LeaseLost:
            FailStopWorld(mmo::store::ToString(rep.error));
            break;
        }
    }

    void OnKillReply(const mmo::core::WorldService::Reply& rep)
    {
        namespace w = mmo::core::world;
        w::PendingKill k;
        if (!worldLedger->TakeKill(rep.request, k)) return;  // duplicate/replayed reply: already handled, grant nothing
        if (k.party)
        {
            OnPartyKillReply(k, rep);  // schema17 lane D2
            return;
        }
        EndWorldGrant(k.killerCharacterId);
        switch (w::Classify(rep.error))
        {
        case w::WriteClass::Committed:
        {
            if (expProfile == mmo::store::ExperienceProfile::Exp16)
            {
                OnKillCommittedExp16(k, rep);
                break;
            }
            worldLedger->ResolveKill(k.monsterWire);
            if (w::MonsterLife* life = worldLedger->Monster(k.monsterWire)) life->version++;
            const uint64_t killExp = mmo::exp64::CheckedV15ExpFromI64(k.exp, "OnKillReply.exp");  // ValidateKill bound
            BroadcastMonsterDie(k.monsterWire, k.killerSession, killExp, (uint32_t)k.gold);
            uint32_t sid = 0;
            if (PlayerEntity* p = CommittedGrantTarget(k.killerCharacterId, k.killerSession, k.leaseEpoch, k.expectedDataVersion,
                    rep.kill.characterDataVersion, sid))
            {
                const uint16_t previousLevel = p->level;
                p->GainExp(killExp);  // same capped sum as the store (not a proof of row equality: see V15CappedRewardSum); writes hp/mp
                if (p->level > previousLevel) LevelUpVitals(sid, *p);
                else MirrorVitals(*p);
                p->gold = (uint32_t)(std::min)((uint64_t)UINT32_MAX, (uint64_t)p->gold + (uint64_t)k.gold);
                p->dataVersion = k.expectedDataVersion + 1;  // CommitKill: data_version = before + 1 (checked)
                auto session = NetworkManager::GetInstance().GetSession(sid);
                if (session) SendExpUpdate(session);
                if (p->level > previousLevel)
                {
                    printf("[LEVELUP] Session %u: Level %u -> %u\n", sid, previousLevel, p->level);
                    SendLevelUp(sid, *p);
                }
                SaveCharacter(sid, *p);
            }
            for (const auto& d : k.drops) ShowWorldItem(d.entityId, 1, (uint32_t)d.itemId, d.x, d.y, true, k.killerSession);
            if (verbose) printf("[WORLD] kill committed monster=%u gen=%llu seq=%llu replayed=%d\n", k.monsterWire,
                (unsigned long long)k.generation, (unsigned long long)rep.kill.seq, (int)rep.kill.replayed);
            break;
        }
        case w::WriteClass::Refused:
        {
            // Nothing was written: no reward, the monster is NOT announced dead (alive again locally; the region
            // read confirms its DB life). An actor refusal (character lease / data_version) also reloads the killer.
            worldLedger->AbortKill(k.monsterWire);
            KeepMonsterAlive(k.monsterWire);
            if (rep.error == mmo::store::WErr::Conflict) LogFirstUseRequestConflict("kill", rep.request);
            printf("[WORLD] kill of monster %u gen %llu refused: %s (no reward, monster stays alive)\n", k.monsterWire,
                (unsigned long long)k.generation, mmo::store::ToString(rep.error));
            if (w::IsActorRefusal(rep.error))
            {
                uint32_t sid = 0;
                if (PlayerEntity* p = FindOnlineCharacter(k.killerCharacterId, sid))
                    if (!saves->IsLeaseLost(k.killerCharacterId)) saves->HoldForReload(k.killerCharacterId, p->accountDbId);
            }
            RequestWorldResync();
            break;
        }
        case w::WriteClass::Unknown:
        {
            // The DB decides: hold + reload the killer, read the region to learn whether the kill and drops exist.
            // The death is announced only if the region read shows the kill committed.
            worldLedger->ParkUnknownKill(k);
            uint32_t sid = 0;
            if (PlayerEntity* p = FindOnlineCharacter(k.killerCharacterId, sid))
                if (!saves->IsLeaseLost(k.killerCharacterId)) saves->HoldForReload(k.killerCharacterId, p->accountDbId);
            printf("[WORLD] kill of monster %u outcome unknown (Io): reloading killer %lld and the region\n", k.monsterWire, (long long)k.killerCharacterId);
            RequestWorldResync();
            break;
        }
        case w::WriteClass::LeaseLost:
            FailStopWorld(mmo::store::ToString(rep.error));
            break;
        }
    }

    void OnPickupReply(const mmo::core::WorldService::Reply& rep)
    {
        namespace w = mmo::core::world;
        w::PendingPickup p;
        if (!worldLedger->TakePickup(rep.request, p)) return;  // duplicate reply: nothing
        const auto action = w::ClassifyPickup(rep.error);
        struct SettleOnExit {  // every outcome but Unknown resolves the slot: answer or start the waiters then
            GameServer& gs; uint32_t wire; bool taken;
            ~SettleOnExit() { if (gs.worldLedger && !gs.worldLedger->PickupPending(wire)) gs.SettlePickupWaiters(wire, taken); }
        } settle{ *this, p.itemWire, action == w::PickupAction::Grant || action == w::PickupAction::Gone };
        EndWorldGrant(p.characterId);
        auto session = NetworkManager::GetInstance().GetSession(p.session);
        switch (w::ClassifyPickup(rep.error))
        {
        case w::PickupAction::Grant:
        {
            worldLedger->ResolvePickup(p.itemWire);
            uint32_t sid = 0;
            PlayerEntity* player = CommittedGrantTarget(p.characterId, p.session, p.leaseEpoch, p.expectedDataVersion,
                rep.pickup.characterDataVersion, sid);
            RemoveWorldItem(p.itemWire, player ? sid : p.session);
            if (player)
            {
                // Same slot as the DB when it is consistent here; otherwise any slot (the next save rewrites the
                // DB inventory from memory, which carries dataVersion + 1).
                int slot = rep.pickup.slot;
                auto fits = [&](int i) {
                    return i >= 0 && i < MAX_INVENTORY_SLOTS && ((player->inventory[i].itemId == 0 && player->inventory[i].quantity == 0) ||
                        (player->inventory[i].itemId == (uint32_t)p.itemId && player->inventory[i].quantity > 0));
                };
                if (!fits(slot))
                {
                    slot = -1;
                    for (int i = 0; i < MAX_INVENTORY_SLOTS && slot < 0; i++)
                        if (fits(i)) slot = i;
                }
                if (slot < 0)
                {
                    saves->HoldForReload(p.characterId, player->accountDbId);  // memory cannot hold it: DB row wins
                    break;
                }
                player->inventory[slot].itemId = (uint32_t)p.itemId;
                player->inventory[slot].quantity += (uint32_t)p.count;
                player->dataVersion = p.expectedDataVersion + 1;  // CommitPickup: data_version = before + 1 (checked)
                if (auto s = NetworkManager::GetInstance().GetSession(sid)) SendInventorySlot(s, *player, slot);
                SaveCharacter(sid, *player);
            }
            break;
        }
        case w::PickupAction::Gone:
            worldLedger->ResolvePickup(p.itemWire);
            RemoveWorldItem(p.itemWire, 0);
            if (session) SendError(session, 409, "Item already taken");
            break;
        case w::PickupAction::InventoryFull:
            worldLedger->ResolvePickup(p.itemWire);
            worldItems.FinalizePickup(p.itemWire, groundItems.Find(p.itemWire) != nullptr);  // expired meanwhile: drop identity
            if (session) SendError(session, 409, "Inventory full");
            break;
        case w::PickupAction::Refused:
            worldLedger->ResolvePickup(p.itemWire);
            worldItems.FinalizePickup(p.itemWire, groundItems.Find(p.itemWire) != nullptr);
            if (rep.error == mmo::store::WErr::NotLootEligible)
            {
                // Loot window (killer + kill-time party) still running for someone else: the item stays, the
                // picker gets a distinct message on the existing 409 path (no new wire code).
                printf("[WORLD] pickup of item %llu refused: %s\n", (unsigned long long)p.entityId, mmo::store::ToString(rep.error));
                if (session) SendError(session, 409, kNotYourLootMessage);
                break;
            }
            if (rep.error == mmo::store::WErr::Conflict) LogFirstUseRequestConflict("pickup", rep.request);
            printf("[WORLD] pickup of item %llu refused: %s\n", (unsigned long long)p.entityId, mmo::store::ToString(rep.error));
            if (w::IsActorRefusal(rep.error))
            {
                uint32_t sid = 0;
                if (PlayerEntity* pl = FindOnlineCharacter(p.characterId, sid))
                    if (!saves->IsLeaseLost(p.characterId)) saves->HoldForReload(p.characterId, pl->accountDbId);
            }
            if (session) SendError(session, 409, "Pickup failed");
            break;
        case w::PickupAction::Unknown:
        {
            worldLedger->ParkUnknownPickup(p);  // item stays pending until the region read decides
            uint32_t sid = 0;
            if (PlayerEntity* pl = FindOnlineCharacter(p.characterId, sid))
                if (!saves->IsLeaseLost(p.characterId)) saves->HoldForReload(p.characterId, pl->accountDbId);
            printf("[WORLD] pickup of item %llu outcome unknown (Io): reloading character %lld and the region\n",
                (unsigned long long)p.entityId, (long long)p.characterId);
            RequestWorldResync();
            break;
        }
        case w::PickupAction::FailStop:
            FailStopWorld(mmo::store::ToString(rep.error));
            break;
        }
    }

    // Respawn timer due: commit the next life first (same entity id, generation + 1).
    bool OnRespawnDue(MonsterEntity& m)
    {
        namespace w = mmo::core::world;
        if (!worldSvc || worldFailStop) return false;
        w::MonsterLife* life = worldLedger->Monster(m.id);
        if (!life || life->killPending || life->respawnPending || life->generation == 0) return false;
        const uint64_t next = life->generation + 1;
        mmo::store::EntityState u{ w::MonsterEntityId(mapContext.mapId, m.id), w::kMonsterKind, next, 1, true,
            w::EncodeMonsterState({ (uint32_t)m.type, m.patrolX, m.patrolY, m.maxHp }) };
        if (!worldSvc->PostAppend(m.id, worldLedger->NextRequest(), { { 0, 0, w::kEventRespawn, "respawn monster=" + std::to_string(u.entityId) } }, { u }))
        {
            m.respawnTime = mmo::platform::NowMs() + 1000;  // queue full: try again later
            return false;
        }
        life->respawnPending = true;
        life->respawnGeneration = next;
        return false;
    }

    void OnRespawnReply(const mmo::core::WorldService::Reply& rep)
    {
        namespace w = mmo::core::world;
        if (rep.tag == 0) return;  // startup spawn batches are consumed by StartWorldAuthority
        w::MonsterLife* life = worldLedger->Monster((uint32_t)rep.tag);
        MonsterEntity* m = MonsterManager::GetInstance().GetMonster((uint32_t)rep.tag);
        if (!life || !m || !life->respawnPending) return;
        life->respawnPending = false;
        switch (w::Classify(rep.error))
        {
        case w::WriteClass::Committed:
            if (life->generation < life->respawnGeneration)
            {
                life->generation = life->respawnGeneration;
                life->version = 1;
                life->alive = true;
                MonsterManager::GetInstance().Respawn(*m);
            }
            break;
        case w::WriteClass::LeaseLost:
            FailStopWorld(mmo::store::ToString(rep.error));
            break;
        default:
            // Refused (e.g. the DB already has that generation after an unknown outcome) or unknown: re-read the
            // region and retry the timer.
            m->respawnTime = mmo::platform::NowMs() + MonsterManager::GetInstance().respawnMs;
            RequestWorldResync();
            break;
        }
    }

    // Region read after an unknown outcome or a refused respawn: the DB state wins.
    void OnWorldLoadReply(const mmo::core::WorldService::Reply& rep)
    {
        namespace w = mmo::core::world;
        worldResyncInflight = false;
        if (rep.error != mmo::store::WErr::Ok)
        {
            worldResyncWanted = true;
            worldResyncNotBefore = mmo::platform::NowMs() + 1000;
            return;
        }
        const auto& snap = rep.snapshot;
        for (const auto& e : snap.entities)
        {
            uint32_t wire = 0;
            if (e.kind != w::kMonsterKind || !w::MonsterWireOf(mapContext.mapId, e.entityId, wire)) continue;
            w::MonsterLife* life = worldLedger->Monster(wire);
            MonsterEntity* m = MonsterManager::GetInstance().GetMonster(wire);
            if (!life || !m || life->respawnPending || life->killPending) continue;
            if (e.generation > life->generation)
            {
                life->generation = e.generation;
                life->version = e.version;
                life->alive = e.alive;
                if (e.alive && !m->isAlive) MonsterManager::GetInstance().Respawn(*m);
            }
            else if (e.generation == life->generation && !e.alive && m->isAlive)
            {
                // This life is dead in the DB (e.g. a refused kill whose life another commit had already ended).
                life->alive = false;
                life->version = e.version;
                m->isAlive = false;
                m->hp = 0;
                m->respawnTime = mmo::platform::NowMs() + MonsterManager::GetInstance().respawnMs;
                BroadcastMonsterDie(wire, 0, 0, 0);
            }
        }
        for (const auto& k : worldLedger->TakeUnknownKills())
        {
            const bool committed = w::KillCommittedIn(snap, k.entityId, k.generation);
            if (committed)
            {
                worldLedger->ResolveKill(k.monsterWire);
                // Reward reaches the killer through its reload. Exp16 (schema16 E1): the non-reward form, killer 0.
                BroadcastMonsterDie(k.monsterWire, expProfile == mmo::store::ExperienceProfile::Exp16 ? 0 : k.killerSession, 0, 0);
                for (const auto& d : k.drops)
                    if (w::ItemOnGroundIn(snap, d.entityId)) ShowWorldItem(d.entityId, 1, (uint32_t)d.itemId, d.x, d.y, true, k.killerSession);
            }
            else
            {
                worldLedger->AbortKill(k.monsterWire);
                KeepMonsterAlive(k.monsterWire);
            }
            printf("[WORLD] unknown kill of monster %u resolved: %s\n", k.monsterWire, committed ? "committed" : "not committed");
        }
        for (const auto& p : worldLedger->TakeUnknownPickups())
        {
            worldLedger->ResolvePickup(p.itemWire);
            const bool onGround = w::ItemOnGroundIn(snap, p.entityId);
            if (!onGround) RemoveWorldItem(p.itemWire, 0);  // taken: the character reload shows whether by us
            else worldItems.FinalizePickup(p.itemWire, groundItems.Find(p.itemWire) != nullptr);  // expired locally meanwhile
            printf("[WORLD] unknown pickup of item %llu resolved: %s\n", (unsigned long long)p.entityId, onGround ? "not taken" : "taken");
            SettlePickupWaiters(p.itemWire, !onGround);
        }
    }

    // ---------------- Ready proof (registered Map only) ----------------
    static constexpr int kProofMaxAttempts = 20;
    static constexpr uint64_t kProofRetryMs = 1000;
    int proofAttempts = 0;
    uint64_t proofRetryAt = 0;  // 0 = no retry pending
    bool proofInflight = false;

    void PostReadyProof()
    {
        if (!worldSvc || worldFailStop || proofInflight) return;
        // replayedThrough = committed sequence after recovery: only this epoch's events can follow it.
        if (worldSvc->PostReadyProof(registrationEpoch, worldSvc->CommittedSeq()))
        {
            proofInflight = true;
            proofAttempts++;
            proofRetryAt = 0;
        }
        else proofRetryAt = mmo::platform::NowMs() + kProofRetryMs;  // queue full: try again
    }

    void OnProofReply(const mmo::core::WorldService::Reply& rep)
    {
        proofInflight = false;
        using mmo::store::WErr;
        if (rep.error == WErr::Ok)
        {
            printf("[REGISTRY] region ready proof published (registration_epoch=%llu attempt=%d): routable\n",
                (unsigned long long)registrationEpoch, proofAttempts);
            return;
        }
        if (rep.error == WErr::NotOwner || rep.error == WErr::StaleEpoch)
        {
            const std::string why = std::string("ready proof refused: ") + mmo::store::ToString(rep.error);
            FailStopWorld(why.c_str());
            return;
        }
        if (proofAttempts >= kProofMaxAttempts)
        {
            printf("[REGISTRY] ready proof NOT published after %d attempts (%s): node stays unroutable\n", proofAttempts,
                mmo::store::ToString(rep.error));
            return;
        }
        printf("[REGISTRY] ready proof attempt %d failed: %s; retrying\n", proofAttempts, mmo::store::ToString(rep.error));
        proofRetryAt = mmo::platform::NowMs() + kProofRetryMs;
    }

    void CheckReadyProof()
    {
        if (!worldSvc || worldFailStop || registrationEpoch == 0) return;
        if (worldSvc->ProofRefused()) { FailStopWorld("ready proof re-publish refused (registration or lease superseded)"); return; }
        if (proofRetryAt != 0 && mmo::platform::NowMs() >= proofRetryAt) PostReadyProof();
    }

    void ProcessWorldReplies()
    {
        if (!worldSvc) return;
        for (auto& rep : worldSvc->DrainReplies())
        {
            if (worldFailStop) continue;  // nothing is applied after fail-stop; committed grants are in the DB rows
            switch (rep.kind)
            {
            case mmo::core::WorldService::Reply::Kind::Append: OnRespawnReply(rep); break;
            case mmo::core::WorldService::Reply::Kind::Kill: OnKillReply(rep); break;
            case mmo::core::WorldService::Reply::Kind::Pickup: OnPickupReply(rep); break;
            case mmo::core::WorldService::Reply::Kind::Load: OnWorldLoadReply(rep); break;
            case mmo::core::WorldService::Reply::Kind::Expire: OnExpireReply(rep); break;
            case mmo::core::WorldService::Reply::Kind::Proof: OnProofReply(rep); break;
            }
        }
    }

    // ---------------- Combat: one set of rules for legacy (C2S_Attack / C2S_UseSkill) and Motion v1 (ActionV1) ----
    // Check* validates without side effects (a rejected input spends nothing); Execute* applies a passed check.
    // Legacy rejects stay silent; ActionV1 replies the exact reason. Check order = the legacy order.
    using ActionCode = mmo::motion::ActionResultCode;
    struct CombatCheck
    {
        ActionCode code = ActionCode::Ok;
        uint32_t cooldownRemainMs = 0;  // reject: time left; Ok: the cooldown just started by Execute
        MonsterEntity* monster = nullptr;
        SkillInfo* skill = nullptr;
        SkillData data{};
        bool damage = false;            // skill deals damage (needs the monster target)
        uint64_t now = 0;
    };

    static uint32_t RemainMs(uint64_t now, uint64_t last, uint64_t cooldown)
    {
        const uint64_t elapsed = now >= last ? now - last : 0;
        return elapsed >= cooldown ? 0u : (uint32_t)(std::min<uint64_t>)(cooldown - elapsed, UINT32_MAX);
    }

    CombatCheck CheckAttack(const PlayerEntity& player, uint32_t targetId)
    {
        CombatCheck c;
        c.now = mmo::platform::NowMs();
        if (Refused(player, mmo::core::vitals::GatedAction::Attack)) { c.code = ActionCode::Dead; return c; }
        if (!player.CanAttack())
        {
            c.code = ActionCode::Cooldown;
            c.cooldownRemainMs = (std::max)(1u, RemainMs(c.now, player.lastAttackTime, (uint64_t)PLAYER_ATTACK_COOLDOWN_MS));
            return c;
        }
        if (edinburghOutskirtsEnabled && EdinburghOutskirtsLayout::SafePosition(player.x,player.y)) {
            c.code = ActionCode::Target; return c;
        }
        c.monster = MonsterManager::GetInstance().GetMonster(targetId);
        if (!c.monster || !c.monster->isAlive) { c.monster = nullptr; c.code = ActionCode::Target; return c; }
        if (edinburghOutskirtsEnabled && EdinburghOutskirtsLayout::SafePosition(c.monster->x,c.monster->y)) {
            c.monster = nullptr; c.code = ActionCode::Target; return c;
        }
        const float dx = c.monster->x - player.x;
        const float dy = c.monster->y - player.y;
        if (!lagComp)
        {
            if (sqrt(dx * dx + dy * dy) > ATTACK_RANGE + 1.0f) { c.code = ActionCode::Range; return c; }
        }
        else if (sqrt(dx * dx + dy * dy) > ATTACK_RANGE + 1.0f +
                 (float)LagCompExtra(player.sessionId, RttProbe::AttackKind::BasicAttack, c.monster->id))
        {
            c.code = ActionCode::Range;
            return c;
        }
        c.cooldownRemainMs = (uint32_t)PLAYER_ATTACK_COOLDOWN_MS;
        return c;
    }

    void ExecuteAttack(const std::shared_ptr<NetworkSession>& session, PlayerEntity& player, uint32_t targetId, const CombatCheck& c)
    {
        MonsterEntity* monster = c.monster;
        player.lastAttackTime = mmo::platform::NowMs();

        bool isCritical;
        int32_t damage = player.CalculateDamage(isCritical);

        if (verbose) printf("[ATTACK] Session %u -> Monster %u: damage=%d, critical=%s\n", session->sessionId, targetId, damage, isCritical ? "YES" : "no");

        const int32_t hpBefore = monster->hp;
        MonsterManager::GetInstance().DamageMonster(targetId, damage, session->sessionId);
        EmitDamage(session->sessionId, targetId, damage, isCritical, false, monster->hp, hpBefore - monster->hp);

        MarkMonsterHpDirty(*monster);
        if (monster->hp <= 0)
        {
            printf("[ATTACK] Session %u: Monster %u killed! EXP=%llu, Gold=%u (pending DB commit)\n", session->sessionId, targetId, (unsigned long long)monster->expReward, monster->goldReward);
            OnMonsterKilled(session->sessionId, player, *monster);  // reward/drops only after CommitKill
        }

        SendPlayerUpdateIfChanged(session, player);
    }

    CombatCheck CheckSkill(PlayerEntity& player, uint32_t skillId, uint32_t targetId)
    {
        CombatCheck c;
        if (Refused(player, mmo::core::vitals::GatedAction::UseSkill)) { c.code = ActionCode::Dead; return c; }
        for (auto& s : player.skills)
            if (s.skillId == skillId) { c.skill = &s; break; }
        if (!c.skill) { c.code = ActionCode::Unknown; return c; }
        bool found = false;
        for (auto& s : ItemDatabase::GetInstance().GetClassSkills(player.characterClass))
            if (s.id == skillId) { c.data = s; found = true; break; }
        if (!found) { c.code = ActionCode::Unknown; return c; }
        if (player.mp < c.data.mpCost) { c.code = ActionCode::Mp; return c; }
        c.now = mmo::platform::NowMs();
        if (c.now - c.skill->lastUsedTime < c.data.cooldown)
        {
            c.code = ActionCode::Cooldown;
            c.cooldownRemainMs = (std::max)(1u, RemainMs(c.now, c.skill->lastUsedTime, c.data.cooldown));
            return c;
        }
        // Validate the target BEFORE spending MP / starting cooldown: a rejected cast (missing/dead target, out of
        // range) must cost nothing.
        c.damage = c.data.type == (uint8_t)SkillType::Attack || c.data.type == (uint8_t)SkillType::Ultimate;
        if (c.damage)
        {
            if (edinburghOutskirtsEnabled && EdinburghOutskirtsLayout::SafePosition(player.x,player.y)) {
                c.code = ActionCode::Target; return c;
            }
            c.monster = MonsterManager::GetInstance().GetMonster(targetId);
            if (!c.monster || !c.monster->isAlive) { c.monster = nullptr; c.code = ActionCode::Target; return c; }
            if (edinburghOutskirtsEnabled && EdinburghOutskirtsLayout::SafePosition(c.monster->x,c.monster->y)) {
                c.monster = nullptr; c.code = ActionCode::Target; return c;
            }
            const float dx = c.monster->x - player.x;
            const float dy = c.monster->y - player.y;
            if (!lagComp)
            {
                if (sqrt(dx * dx + dy * dy) > c.data.range) { c.code = ActionCode::Range; return c; }
            }
            else if (sqrt(dx * dx + dy * dy) > c.data.range +
                     (float)LagCompExtra(player.sessionId, RttProbe::AttackKind::Skill, c.monster->id))
            {
                c.code = ActionCode::Range;
                return c;
            }
        }
        c.cooldownRemainMs = c.data.cooldown;
        return c;
    }

    void ExecuteSkill(const std::shared_ptr<NetworkSession>& session, PlayerEntity& player, uint32_t targetId, const CombatCheck& c)
    {
        const SkillData& skillData = c.data;
        namespace vit = mmo::core::vitals;
        if (!player.gmGod) vit::ApplyMp(player.vitals, -(int64_t)skillData.mpCost);  // GM /god: no MP cost
        NoteVitals(session->sessionId, player, vit::HpSource::Skill);
        c.skill->lastUsedTime = c.now;

        if (c.damage)
        {
            MonsterEntity* monster = c.monster;
            bool isCritical;
            int32_t baseDamage = player.CalculateDamage(isCritical);
            int32_t damage = (int32_t)(baseDamage * skillData.damageMultiplier / 100.0f);

            const int32_t hpBefore = monster->hp;
            MonsterManager::GetInstance().DamageMonster(targetId, damage, session->sessionId);
            EmitDamage(session->sessionId, targetId, damage, isCritical, true, monster->hp, hpBefore - monster->hp);

            MarkMonsterHpDirty(*monster);
            if (monster->hp <= 0)
                OnMonsterKilled(session->sessionId, player, *monster);  // reward/drops only after CommitKill
        }
        else if (skillData.type == (uint8_t)SkillType::Heal)
        {
            ChangeVitals(session->sessionId, player, (int32_t)(player.currentStats.maxHp * 0.3f), 0, vit::HpSource::Skill);
        }
        else if (skillData.type == (uint8_t)SkillType::Buff)
        {
            ChangeVitals(session->sessionId, player, (int32_t)(player.currentStats.maxHp * 0.1f),
                         (int32_t)(player.currentStats.maxMp * 0.1f), vit::HpSource::Skill);
        }

        SendPlayerUpdateIfChanged(session, player);
    }

    // Damage fan-out (AOI): legacy recipients get S2C_DamageResult, Motion v1 recipients S2C_CombatEvent.
    // appliedDamage: HP the monster actually lost (after defense) -> the 1049 label. Called before OnMonsterKilled, so
    // on a lethal hit every recipient's 1049 is queued before S2C_MonsterDie (the client drops a hit on a removed target).
    void EmitDamage(uint32_t attackerId, uint32_t targetId, int32_t damage, bool isCritical, bool isSkill, int32_t targetHp,
                    int32_t appliedDamage)
    {
        S2C_DamageResult dmgResult{};
        dmgResult.attackerId = attackerId;
        dmgResult.targetId = targetId;
        dmgResult.damage = damage;
        dmgResult.isCritical = isCritical;
        dmgResult.isSkill = isSkill;
        S2C_CombatEvent ev{};
        const bool v1 = !motion.empty() &&
            mmo::motion::BuildCombatEvent(motionTick.tick, attackerId, targetId, damage,
                (uint8_t)((isCritical ? mmo::motion::CombatCritical : 0) | (isSkill ? mmo::motion::CombatSkill : 0)), targetHp, ev);
        if (!v1)
            SendToSubjectAndObservers(attackerId, PacketType::S2C_DamageResult, &dmgResult, sizeof(dmgResult));
        else
            SendToSubjectAndObservers(attackerId, PacketType::S2C_DamageResult, &dmgResult, sizeof(dmgResult),
                                      PacketType::S2C_CombatEvent, &ev, sizeof(ev));
        EmitHitEvent(attackerId, attackerId, HitEntityKind::Player, targetId, HitEntityKind::Monster, appliedDamage, isCritical, isSkill);
    }

    void HandleAttack(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        if (size < sizeof(C2S_Attack)) return;
        C2S_Attack attack;
        memcpy(&attack, data, sizeof(attack));
        const uint32_t targetId = attack.targetId;
        auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        if (!player) return;
        const CombatCheck c = CheckAttack(*player, targetId);
        if (c.code != ActionCode::Ok) return;  // legacy: silent
        ExecuteAttack(session, *player, targetId, c);
    }

    void HandleUseSkill(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        if (size < sizeof(C2S_UseSkill)) return;
        C2S_UseSkill skill;
        memcpy(&skill, data, sizeof(skill));
        const uint32_t skillId = skill.skillId, targetId = skill.targetId;
        auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        if (!player) return;
        const CombatCheck c = CheckSkill(*player, skillId, targetId);
        if (c.code != ActionCode::Ok) return;  // legacy: silent
        ExecuteSkill(session, *player, targetId, c);
    }

    // ---------------- Motion v1 handlers ----------------

    // ---------------- Vitals (VitalsCore.h): the only hp/mp mutation path ----------------
    mmo::core::vitals::RespawnConfig respawnCfg;
    mmo::core::vitals::HpChangeTracker hpTracker;
    struct VitalsStats { uint64_t deaths = 0, respawns = 0, autoRespawns = 0, respawnRefused = 0; } vitalsStats;
    // Deferred manual respawns (RespawnBlockedByGrant): at most one per session (deduplicated), bounded overall.
    struct PendingRespawn
    {
        std::weak_ptr<NetworkSession> session;  // this session instance only (never a later one with the same id)
        int64_t characterDbId = 0;
        uint64_t leaseEpoch = 0;
        uint32_t deathGen = 0;                  // vitals::Vitals::deathGen of the death the request was made for
    };
    static constexpr size_t kMaxPendingRespawns = 4096;
    // Codex ruling (E3): one intent per session and at most MAX_PLAYERS sessions, so a full table is unreachable.
    static_assert(kMaxPendingRespawns >= (size_t)MAX_PLAYERS, "pending respawn table must hold one intent per session");
    std::unordered_map<uint32_t, PendingRespawn> pendingRespawns;
    struct RespawnDeferStats { uint64_t deferred = 0, deduped = 0, retried = 0, dropped = 0, autoBlocked = 0; } respawnDefer;

    static void MirrorVitals(PlayerEntity& p) { p.hp = p.vitals.hp; p.mp = p.vitals.mp; }
    static bool Refused(const PlayerEntity& p, mmo::core::vitals::GatedAction a)
    {
        return mmo::core::vitals::CheckAction(p.vitals, a) != mmo::core::vitals::VitalsRefusal::None;
    }
    // MovementRules refuses a move for hp <= 0; the dead gate decides through CheckAction (same outcome as before).
    static int32_t MoveGateHp(const PlayerEntity& p) { return Refused(p, mmo::core::vitals::GatedAction::Move) ? 0 : p.hp; }

    void NoteVitals(uint32_t id, PlayerEntity& p, mmo::core::vitals::HpSource src, bool died = false)
    {
        MirrorVitals(p);
        hpTracker.Note(id, p.vitals, src, died);
        if (died)
        {
            vitalsStats.deaths++;
            if (verbose) printf("[DEATH] Session %u died at (%.1f,%.1f)\n", id, p.x, p.y);
        }
    }
    void ChangeVitals(uint32_t id, PlayerEntity& p, int64_t dHp, int64_t dMp, mmo::core::vitals::HpSource src)
    {
        if (p.gmGod)  // GM /god: hp and mp never decrease (gains still apply)
        {
            dHp = (std::max)(dHp, (int64_t)0);
            dMp = (std::max)(dMp, (int64_t)0);
        }
        const auto d = mmo::core::vitals::ApplyHp(p.vitals, dHp, mmo::platform::NowMs(), p.x, p.y);
        mmo::core::vitals::ApplyMp(p.vitals, dMp);
        NoteVitals(id, p, src, d.died);
    }
    // After RecalculateStats (equip, level): clamp to the new maxima; never kills or revives.
    void SyncMaxVitals(uint32_t id, PlayerEntity& p)
    {
        mmo::core::vitals::SetMax(p.vitals, p.currentStats.maxHp, p.currentStats.maxMp);
        NoteVitals(id, p, mmo::core::vitals::HpSource::Stats);
    }
    // Level-up keeps its full restore, through the vitals (refused while dead: a deferred kill reward does not revive).
    void LevelUpVitals(uint32_t id, PlayerEntity& p)
    {
        mmo::core::vitals::SetMax(p.vitals, p.currentStats.maxHp, p.currentStats.maxMp);
        ChangeVitals(id, p, p.vitals.maxHp, p.vitals.maxMp, mmo::core::vitals::HpSource::Stats);
    }
    void OnMonsterHitPlayer(uint32_t id, PlayerEntity& p, int32_t damage, uint64_t now, uint32_t monsterId)
    {
#ifdef MMO_GAMESERVER_TEST_SEAM
        ++testMonsterHitCalls;  // test seam: proves the attacking monster id reaches this point
        testLastHitMonsterId = monsterId;
#else
        (void)monsterId;  // D-prep: threaded through only; no packet, no rule change
#endif
        if (p.gmGod) return;  // GM /god: the hit lands on nothing (no hp change, no death)
        const auto d = mmo::core::vitals::ApplyDamage(p.vitals, damage, now, p.x, p.y);
        NoteVitals(id, p, mmo::core::vitals::HpSource::MonsterDamage, d.died);
        // 1049: the HP actually removed (0 when refused / already dead -> no label).
        if (d.changed && d.before > d.after)
            EmitHitEvent(id, monsterId, HitEntityKind::Monster, id, HitEntityKind::Player, d.before - d.after, false, false);
    }
    // Self always gets its PlayerUpdate (Motion v1 snapshots exclude self); public fields also go to the observers.
    // hp == 0 is the death signal. SendPlayerUpdateIfChanged dedupes against what the handlers already sent.
    void DrainHpNotifications()
    {
        if (hpTracker.PendingCount() == 0) return;
        auto& net = NetworkManager::GetInstance();
        for (const auto& n : hpTracker.Drain())
        {
            auto session = net.GetSession(n.playerId);
            PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(n.playerId);
            if (!session || !session->IsLive() || !p || !p->characterCreated) continue;
            SendPlayerUpdateIfChanged(session, *p);
        }
    }

    std::vector<uint32_t> respawnedThisTick;  // FlushWorldSync: v1 observers of the new view get a keyframe
    void ForgetMotionObserversOf(uint32_t subject)
    {
        if (motion.empty()) return;
        if (const auto* view = interest.ViewOf(mmo::core::MakeKey(mmo::core::EntityKind::Player, subject)))
            for (auto k : *view)
                if (mmo::core::KindOf(k) == mmo::core::EntityKind::Player && IsMotion(mmo::core::IdOf(k)))
                    snapshots.ForgetObserver(mmo::core::IdOf(k));
    }

    // Configured respawn point (before the placement rule): the safe-zone centre (town), kept inside the map.
    static void ConfiguredRespawnPoint(float& x, float& y)
    {
        const float sx = MonsterManager::edinburghBeginnerMode ? float(EdinburghOutskirtsLayout::Plaza.x) : MonsterManager::SAFE_ZONE_X;
        const float sy = MonsterManager::edinburghBeginnerMode ? float(EdinburghOutskirtsLayout::Plaza.y) : MonsterManager::SAFE_ZONE_Y;
        x = (std::min)((std::max)(sx,0.5f),world::W()-0.5f);
        y = (std::min)((std::max)(sy,0.5f),world::H()-0.5f);
    }
    // Resolved once at startup (InitPlacementGrid); equals the configured point unless that is not standable.
    float respawnPointX = 0.f, respawnPointY = 0.f;

    mmo::core::vitals::MapRespawn MapRespawnPoint() const
    {
        mmo::core::vitals::MapRespawn m;
        m.hasRespawnPoint = true;
        m.respawnX = respawnPointX;
        m.respawnY = respawnPointY;
        m.spawnX = m.respawnX;
        m.spawnY = m.respawnY;
        return m;
    }

    // ---------------- Placement rule + startup map validation (Server/World/SpawnPlacement.h) ----------------
    Options::MapValidate mapValidate = Options::MapValidate::Warn;

    bool InitPlacementGrid(const Options& opt)
    {
        mapValidate = opt.mapValidate;
        mmo::world::g_placementGrid.reset();
        mmo::world::placement::g_stats = {};
        mmo::world::placement::g_portalSourceRects.clear();
        ConfiguredRespawnPoint(respawnPointX, respawnPointY);
        if (mapValidate == Options::MapValidate::Off)
        {
            printf("[MAP-VALIDATE] off: legacy placement (no standable check)\n");
            return true;
        }
        if (opt.mapSize > (int)TerrainCollision::kMaxDimension)
        {
            printf("[MAP-VALIDATE] %s: no placement grid for --map-size %d > %u; placement rule skipped\n",
                mapValidate == Options::MapValidate::Strict ? "REFUSED" : "WARN", opt.mapSize, (unsigned)TerrainCollision::kMaxDimension);
            return mapValidate != Options::MapValidate::Strict;
        }
        // Same formula grid as SendMapData / CollisionShadow (shared immutable grid when shadow is on).
        mmo::world::g_placementGrid = collisionView.grid ? collisionView.grid
                                                         : mmo::world::BuildFormulaGrid(opt.mapId, opt.mapSize, opt.mapSize);
        if (!mmo::world::g_placementGrid)
        {
            printf("[MAP-VALIDATE] REFUSED: cannot build the placement grid (map %u, %dx%d)\n", opt.mapId, opt.mapSize, opt.mapSize);
            return false;
        }
        const auto r = mmo::world::placement::Resolve(mmo::world::g_placementGrid.get(), respawnPointX, respawnPointY, TerrainCollision::kPlayer);
        if (!r.ok)
        {
            printf("[MAP-VALIDATE] REFUSED: respawn point (%.2f,%.2f) has no standable cell within %d\n", respawnPointX,
                respawnPointY, mmo::world::placement::kDefaultMaxRadius);
            return false;  // no safe fallback point exists at all: refuse in every mode
        }
        if (r.moved) printf("[MAP-VALIDATE] respawn point (%.2f,%.2f) not standable -> (%.2f,%.2f)\n", respawnPointX, respawnPointY, r.x, r.y);
        respawnPointX = r.x;
        respawnPointY = r.y;
        return true;
    }

    // Respawn anchor vs portal source rects (spawnres residual 3, Codex review): InitPlacementGrid resolves the respawn
    // point before LoadPortals fills g_portalSourceRects, so a respawn point standing inside a portal rect would be
    // kept. Called right after LoadPortals: the anchor is moved out of every rect; unresolvable refuses to start in
    // every mode (there would be no safe fallback anchor for players at all).
    // No placement grid (--map-validate off) but portal source rects exist (policy nogrid_spawn, 2026-12-30): the anchor
    // must still lie outside every rect. Terrain is unknown here, so only the rects and the map bounds constrain it.
    // Search domain: the cell centres (i + 0.5, j + 0.5), 0 <= i < world::g_width, 0 <= j < world::g_height (the same
    // map bounds as world::W()/H(); the step is one cell, matching the grid search). The anchor itself is kept when it
    // is already outside every rect. Otherwise the candidate with the smallest Euclidean distance wins (ties: smaller
    // y, then smaller x). Square rings of Chebyshev radius r = 0, 1, ... are scanned around the anchor's cell; the loop
    // is bounded by max(width, height) and stops once r exceeds the best distance found. None -> false (startup
    // refusal, code 2).
    bool AvoidRectsWithoutGrid(const std::vector<mmo::world::placement::RectReq>& rects)
    {
        namespace pl = mmo::world::placement;
        const float ax = respawnPointX, ay = respawnPointY;
        if (!pl::InAnyRect(rects, ax, ay)) return true;
        const int w = world::g_width, h = world::g_height;
        if (w <= 0 || h <= 0)
        {
            printf("[MAP-VALIDATE] REFUSED: respawn point (%.2f,%.2f) lies in a portal source rect and the map is empty\n", ax, ay);
            return false;
        }
        const int cx = (std::min)((std::max)((int)std::floor(ax), 0), w - 1);
        const int cy = (std::min)((std::max)((int)std::floor(ay), 0), h - 1);
        bool found = false;
        double bestD = 0;
        float bx = 0, by = 0;
        const int maxR = (std::max)(w, h);
        for (int r = 0; r <= maxR; ++r)
        {
            if (found && (double)(r - 1) > std::sqrt(bestD)) break;  // every cell of ring r is at least r-1 away
            for (int j = cy - r; j <= cy + r; ++j)
            {
                if (j < 0 || j >= h) continue;
                const bool edgeRow = j == cy - r || j == cy + r;
                for (int i = cx - r; i <= cx + r; i += edgeRow ? 1 : 2 * r)
                {
                    if (i >= 0 && i < w)
                    {
                        const float px = (float)i + 0.5f, py = (float)j + 0.5f;
                        if (!pl::InAnyRect(rects, px, py))
                        {
                            const double d = (double)(px - ax) * (px - ax) + (double)(py - ay) * (py - ay);
                            if (!found || d < bestD || (d == bestD && (py < by || (py == by && px < bx))))
                            {
                                found = true; bestD = d; bx = px; by = py;
                            }
                        }
                    }
                    if (r == 0) break;
                }
            }
        }
        if (!found)
        {
            printf("[MAP-VALIDATE] REFUSED: respawn point (%.2f,%.2f) lies in a portal source rect and no %dx%d cell centre is outside every rect (no grid)\n",
                ax, ay, w, h);
            return false;
        }
        printf("[MAP-VALIDATE] respawn point (%.2f,%.2f) lies in a portal source rect -> (%.2f,%.2f) (no grid: bounds-only search)\n",
            ax, ay, bx, by);
        respawnPointX = bx;
        respawnPointY = by;
        return true;
    }

    bool RevalidateRespawnAfterPortals()
    {
        const auto* g = mmo::world::g_placementGrid.get();
        const auto& rects = mmo::world::placement::g_portalSourceRects;
        if (rects.empty()) return true;
        if (!g)
        {
#ifdef SPAWN_NOGRID_MUTANT_SKIP_AVOID
            return true;  // mutant: no grid -> the anchor may stay inside a portal rect (tests must FAIL)
#else
            return AvoidRectsWithoutGrid(rects);
#endif
        }
        const auto r = mmo::world::placement::ResolveAvoiding(g, rects, respawnPointX, respawnPointY);
        if (!r.ok)
        {
            printf("[MAP-VALIDATE] REFUSED: respawn point (%.2f,%.2f) has no standable cell outside the portal source rects within %d\n",
                respawnPointX, respawnPointY, mmo::world::placement::kDefaultMaxRadius);
            return false;
        }
        if (r.moved)
            printf("[MAP-VALIDATE] respawn point (%.2f,%.2f) lies in a portal source rect -> (%.2f,%.2f)\n", respawnPointX,
                respawnPointY, r.x, r.y);
        respawnPointX = r.x;
        respawnPointY = r.y;
        return true;
    }

    // Player placement (ApplyRecord: start / restored / portal arrival / random fixture): the point must be standable
    // and outside every portal source rect of this map; otherwise the nearest such cell; unresolvable -> the validated
    // respawn anchor (explicit Fallback, logged). Failed (no anchor either; only possible with a grid installed after
    // startup validation) keeps the raw anchor and is logged + counted (failed, in_portal).
    mmo::world::placement::PlayerPlace PlacePlayer(PlayerEntity& p)
    {
        namespace pl = mmo::world::placement;
        if (!mmo::world::g_placementGrid) return pl::PlayerPlace::Kept;
        const float ox = p.x, oy = p.y;
        const auto& portalRects = pl::g_portalSourceRects;
#ifdef SPAWN_PLACEMENT_MUTANT_NO_PORTAL_FILTER
        const std::vector<pl::RectReq> noRects;  // mutant: the portal-rect filter is disabled (test must FAIL)
        const auto out = pl::PlacePlayerPoint(mmo::world::g_placementGrid.get(), noRects, p.x, p.y, respawnPointX, respawnPointY);
#else
        const auto out = pl::PlacePlayerPoint(mmo::world::g_placementGrid.get(), portalRects, p.x, p.y, respawnPointX, respawnPointY);
#endif
        p.x = out.x;
        p.y = out.y;
        if (out.kind == pl::PlayerPlace::Moved) pl::g_stats.resolved++;
        if (out.kind == pl::PlayerPlace::Fallback || out.kind == pl::PlayerPlace::Failed) pl::g_stats.failed++;
        if (out.kind != pl::PlayerPlace::Kept)
            printf("[PLACEMENT] player (%.2f,%.2f) not placeable (blocked or in a portal source rect) -> (%.2f,%.2f) [%s]\n",
                ox, oy, p.x, p.y, pl::PlayerPlaceName(out.kind));
        if (pl::InAnyRect(portalRects, p.x, p.y))
        {
            pl::g_stats.inPortal++;  // must stay 0: only the Failed path (or the mutant) can get here
            printf("[PLACEMENT] player placement (%.2f,%.2f) lies inside a portal source rect\n", p.x, p.y);
        }
        return out.kind;
    }

    // Startup validation: respawn/start point, every portal arrival on this map and source rect, every monster spawn
    // (standable or resolvable; connected to its leash area); portals/start must be in the respawn region. Strict
    // refuses to start on any violation; Warn logs them.
    bool ValidateMapPlacement(const Options& opt)
    {
        namespace pl = mmo::world::placement;
        if (!mmo::world::g_placementGrid) return true;
        const auto t0 = std::chrono::steady_clock::now();
        float rx = 0, ry = 0;
        ConfiguredRespawnPoint(rx, ry);
        pl::NamedPoint anchor{ "respawn point", rx, ry, TerrainCollision::kPlayer, false };
        std::vector<pl::NamedPoint> points;
        PlayerEntity fresh;  // a new character's start position
        points.push_back({ "player start", fresh.x, fresh.y, TerrainCollision::kPlayer, true });
        std::vector<pl::RectReq> rects;
        for (const auto& d : portals.All())
        {
            if (d.map == opt.mapId)
                points.push_back({ "portal " + std::to_string(d.id) + " arrival", d.tx, d.ty, TerrainCollision::kPlayer, true });
            if (d.srcMap == opt.mapId)
                rects.push_back({ "portal " + std::to_string(d.id) + " source", d.x0, d.y0, d.x1, d.y1 });
        }
        std::vector<pl::NamedPoint> spawns;
        for (const auto& m : MonsterManager::GetInstance().GetMonsters())
            spawns.push_back({ "monster " + std::to_string(m.id) + " spawn", m.patrolX, m.patrolY, TerrainCollision::kMonster, false });
        const pl::ValidationReport rep = pl::ValidateMap(mmo::world::g_placementGrid.get(), anchor, points, spawns, rects);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        printf("[MAP-VALIDATE] mode=%s map=%u %dx%d points=%u standable=%u resolved=%u unresolvable=%u monster_spawns_moved=%llu"
               " regions=%u walkable=%llu respawn_region=%llu leash_checked=%u leash_violations=%u min_leash_reach=%.2f"
               " region_violations=%u portal_rect_violations=%u portal_target_violations=%u violations=%zu %.1f ms -> %s\n",
            mapValidate == Options::MapValidate::Strict ? "strict" : "warn", opt.mapId, opt.mapSize, opt.mapSize, rep.points,
            rep.standable, rep.resolved, rep.unresolvable, (unsigned long long)pl::g_stats.resolved, rep.components,
            (unsigned long long)rep.walkableCells, (unsigned long long)rep.mainRegionCells, rep.leashChecked, rep.leashViolations,
            rep.minLeashReach, rep.regionViolations, rep.rectViolations, rep.portalTargetViolations, rep.violations.size(), ms, rep.Ok() ? "OK" : "VIOLATIONS");
        size_t shown = 0;
        for (const auto& v : rep.violations)
        {
            if (++shown > 32) { printf("[MAP-VALIDATE] ... %zu more\n", rep.violations.size() - 32); break; }
            printf("[MAP-VALIDATE] violation: %s\n", v.c_str());
        }
        if (!rep.Ok() && mapValidate == Options::MapValidate::Strict)
        {
            printf("[MAP-VALIDATE] REFUSED: strict mode and %zu violation(s)\n", rep.violations.size());
            return false;
        }
        return true;
    }

    // Respawn as a same-map teleport. seq: server-side per-player counter (vitals::NextAutoSeq); C2S_Respawn has no seq.
    bool RespawnPlayer(uint32_t sid, PlayerEntity& p, uint32_t seq, uint64_t now)
    {
        namespace vit = mmo::core::vitals;
        const bool wide = expProfile == mmo::store::ExperienceProfile::Exp16;
        // Legacy: VitalsCore's uint32 penalty API (v15 domain), checked narrowing, unchanged. Exp16: the uint64 API
        // with the curve-16 requirement (schema16 E1).
        const vit::RespawnResult r = wide
            ? vit::TryRespawn64(p.vitals, respawnCfg, MapRespawnPoint(), now, seq, p.exp, RequiredExpOf(p))
            : vit::TryRespawn(p.vitals, respawnCfg, MapRespawnPoint(), now, seq,
                  mmo::exp64::CheckedV15ExpU32(p.exp, "TryRespawn.exp"),
                  mmo::exp64::CheckedV15ExpU32(p.GetRequiredExp(), "TryRespawn.requiredExp"));
        if (!r.ok() || r.duplicate) return false;
        p.exp -= (std::min)(p.exp, wide ? r.xpLoss64 : (uint64_t)r.xpLoss);
        p.x = r.x;
        p.y = r.y;
        p.movement.Reset(now);  // the jump is not a speed violation
        NoteVitals(sid, p, vit::HpSource::Respawn);
        // Observers: S2C_PlayerRespawn to the current view (old position) now; the AOI flush of this tick sends
        // PlayerMove (legacy, still in view) or PlayerLeave/PlayerEnter (far jump), v1 observers see it in the snapshot.
        S2C_PlayerRespawn msg{};
        msg.playerId = sid;
        msg.x = p.x;
        msg.y = p.y;
        msg.hp = p.vitals.hp;
        msg.maxHp = p.vitals.maxHp;
        msg.mp = p.vitals.mp;
        msg.maxMp = p.vitals.maxMp;
        if (PortalRules::Valid(msg)) SendToSubjectAndObservers(sid, PacketType::S2C_PlayerRespawn, &msg, sizeof(msg));
        const auto key = mmo::core::MakeKey(mmo::core::EntityKind::Player, sid);
        aoi.Upsert(key, p.x, p.y);
        interest.MarkDirty(key);
        movedThisTick[sid] = 0;      // legacy self + legacy observers in view: PlayerMove at the flush
        snapshots.ForgetObserver(sid);  // its next WorldSnapshot is a keyframe at the new position
        // Observers: their next WorldSnapshot is a keyframe too (old view now, new view after this tick's AOI pass in
        // FlushWorldSync). S2C_PlayerRespawn is never sent while batching, so it precedes every part of that snapshot
        // in the same ordered stream, and follows every part of the earlier ones (flushed whole by an earlier tick).
        ForgetMotionObserversOf(sid);
        respawnedThisTick.push_back(sid);
        if (auto mp = motion.find(sid); mp != motion.end())
        {
            mp->second.input.DropQueued();   // pre-respawn inputs never apply; the seq is NOT reset (stays monotonic)
            mp->second.pendingAck = false;   // the first SelfAck after respawn is for a post-respawn input (new position)
        }
        if (IsMotion(sid))
            if (auto session = NetworkManager::GetInstance().GetSession(sid); session && session->IsLive())
                SendPlayerMoveTo(session, sid, p, 0);  // v1 self gets no PlayerMove at the flush (SelfAck only)
        if (auto session = NetworkManager::GetInstance().GetSession(sid); session && session->IsLive())
        {
            SendPlayerUpdateIfChanged(session, p);  // hp > 0: alive again (deduped against the tracker drain)
            // Exp16 death loss changes the authoritative EXP; respawn/vitals packets carry no EXP.
            // Reuse the current-session/entered/accepted-Build2 sender for the post-penalty value.
            if (wide) SendExpUpdate(session);
        }
        if (r.needSave) SaveCharacter(sid, p);  // normal SaveCoordinator path
        vitalsStats.respawns++;
        printf("[RESPAWN] Session %u respawned at (%.1f,%.1f) hp=%d\n", sid, p.x, p.y, p.hp);
        return true;
    }

    // C2S_Respawn (34, empty body) -> S2C_PlayerRespawn (1039). Accepted only in game, dead, and after minDeadMs;
    // anything else (alive, too early, repeated) is ignored silently. Idempotent: once respawned, a repeat finds the
    // player alive (NotDead) and changes nothing.
    //
    // Respawn vs world grants (exp-store-memory-fix r3, Codex 047 fix A). RespawnPlayer deducts the EXP penalty and
    // saves WITHOUT bumping dataVersion. If it ran while a kill grant of the character is published, the kill
    // commit bumps the stored dataVersion, the respawn snapshot becomes StaleSnapshot (dropped) and the kill reply
    // reloads: the penalty was silently lost. Defined order instead: the published grant completes first (its reply,
    // and any normalize / authoritative reload it requires), THEN the whole respawn (TryRespawn, seq, penalty from
    // the level/requiredExp at that moment, save) runs against the latest authoritative version, whose save is never
    // stale. Nothing is revived early and the penalty is never queued separately.
    //   - manual (C2S_Respawn): a request refused only because of the grant becomes ONE pending intent per session
    //     (repeats deduplicated), bound to session instance, character, lease epoch and death generation; retried
    //     every ingress pass / tick; dropped (never applied) when any binding changed (disconnect, new session,
    //     lease change, revived, later death).
    //   - auto (AutoRespawnDue): skipped while blocked; its due check simply fires again on a later tick.
    bool RespawnBlockedByGrant(int64_t characterDbId) const
    {
        return characterDbId > 0 && (WorldGrantBusy(characterDbId) || saves->IsHeld(characterDbId) ||
            reloads.count(characterDbId) != 0 || unknownOutcome.count(characterDbId) != 0);
    }
    uint64_t LeaseEpochOf(int64_t characterDbId) const
    {
        return characterLeases.Tracks(characterDbId) ? characterLeases.EpochOf(characterDbId) : 0;
    }

    void HandleRespawnRequest(const std::shared_ptr<NetworkSession>& session)
    {
        PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        if (!p || !p->characterCreated || !p->vitals.dead) { vitalsStats.respawnRefused++; return; }
        const uint64_t now = mmo::platform::NowMs();
        if (RespawnBlockedByGrant(p->characterDbId))
        {
            // Too early is refused exactly as TryRespawn would (no intent for a request that is not yet valid).
            if (now < p->vitals.deathMs || now - p->vitals.deathMs < respawnCfg.minDeadMs) { vitalsStats.respawnRefused++; return; }
            DeferRespawn(session, *p);
            return;
        }
        if (!RespawnPlayer(session->sessionId, *p, mmo::core::vitals::NextAutoSeq(p->vitals), now))
            vitalsStats.respawnRefused++;
    }

    void DeferRespawn(const std::shared_ptr<NetworkSession>& session, const PlayerEntity& p)
    {
        PendingRespawn want;
        want.session = session;
        want.characterDbId = p.characterDbId;
        want.leaseEpoch = LeaseEpochOf(p.characterDbId);
        want.deathGen = p.vitals.deathGen;
        auto it = pendingRespawns.find(session->sessionId);
        if (it != pendingRespawns.end())
        {
            const PendingRespawn& have = it->second;
            if (have.session.lock().get() == session.get() && have.characterDbId == want.characterDbId &&
                have.leaseEpoch == want.leaseEpoch && have.deathGen == want.deathGen)
            {
                respawnDefer.deduped++;  // same intent already pending: one respawn, one penalty
                return;
            }
            respawnDefer.dropped++;  // an older binding can never apply: replaced
            it->second = want;
            respawnDefer.deferred++;
            return;
        }
        if (pendingRespawns.size() >= kMaxPendingRespawns) { vitalsStats.respawnRefused++; return; }  // bounded
        pendingRespawns.emplace(session->sessionId, want);
        respawnDefer.deferred++;
        if (verbose) printf("[RESPAWN] Session %u: respawn deferred until the world grant of character %lld completes\n",
            session->sessionId, (long long)p.characterDbId);
    }

    // Retries the deferred manual respawns whose grant (and reload) completed; drops every intent whose binding no
    // longer holds. Called every ingress pass and every simulation tick.
    void PumpPendingRespawns(uint64_t now)
    {
        for (auto it = pendingRespawns.begin(); it != pendingRespawns.end();)
        {
            const uint32_t sid = it->first;
            const PendingRespawn want = it->second;
            auto session = want.session.lock();
            PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(sid);
            const bool valid = session && session->IsLive() && session->sessionId == sid &&
                NetworkManager::GetInstance().GetSession(sid).get() == session.get() && p && p->characterCreated &&
                p->characterDbId == want.characterDbId && p->vitals.dead && p->vitals.deathGen == want.deathGen &&
                LeaseEpochOf(want.characterDbId) == want.leaseEpoch && !saves->IsLeaseLost(want.characterDbId) &&
                !characterLeases.IsLost(want.characterDbId);
            if (!valid)
            {
                respawnDefer.dropped++;
                it = pendingRespawns.erase(it);
                continue;
            }
            // The intent may predate a portal transfer. Recheck its action freeze at execution time;
            // keep the intent until the transfer cancels or the session/lease binding becomes invalid.
            if (portalFrozen.count(sid) || RespawnBlockedByGrant(want.characterDbId)) { ++it; continue; }
            it = pendingRespawns.erase(it);
            respawnDefer.retried++;
            if (!RespawnPlayer(sid, *p, mmo::core::vitals::NextAutoSeq(p->vitals), now)) vitalsStats.respawnRefused++;
        }
    }

    void AutoRespawnDue(uint64_t now)
    {
        if (respawnCfg.autoRespawnMs == 0) return;
        std::vector<uint32_t> due;
        PlayerManager::GetInstance().ForEachPlayer([&](uint32_t id, PlayerEntity& p) {
            if (p.characterCreated && !portalFrozen.count(id) && mmo::core::vitals::AutoRespawnDue(p.vitals, respawnCfg, now))
                due.push_back(id);
        });
        for (uint32_t id : due)
            if (PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(id))
                if (RespawnBlockedByGrant(p->characterDbId)) respawnDefer.autoBlocked++;  // due again next tick
                else if (RespawnPlayer(id, *p, mmo::core::vitals::NextAutoSeq(p->vitals), now)) vitalsStats.autoRespawns++;
    }

    void HandleMotionCapabilities(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        if (size != sizeof(C2S_MotionCapabilities)) return;
        C2S_MotionCapabilities caps;
        memcpy(&caps, data, sizeof(caps));
        const uint16_t version = caps.version;
        S2C_MotionReady ready{};  // version 0 (all zero) = not supported: the client stays on the legacy protocol
        if (MotionRules::Valid(caps) && version == mmo::motion::ProtocolVersion && (!capsPinned || ClientReleaseRules::Pinned(caps)))
        {
            auto ins = motion.try_emplace(session->sessionId);
            if (ins.second)
            {
                ins.first->second.input.Enable(version);
                snapshots.ForgetObserver(session->sessionId);  // first snapshot is a keyframe
            }
            if (!mmo::motion::BuildMotionReady(motionTick.tick, motionClock.TimeMs(mmo::platform::NowMs()), (uint16_t)TICK_HZ, ready))
                ready = S2C_MotionReady{};
        }
        SendPacket(session, PacketType::S2C_MotionReady, &ready, sizeof(ready));
    }

    void HandleMoveInput(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        if (size != sizeof(C2S_MoveInput)) return;
        auto it = motion.find(session->sessionId);
        if (it == motion.end()) return;  // not opted in
        C2S_MoveInput in;
        memcpy(&in, data, sizeof(in));
        it->second.input.Push(in);  // stale / duplicate / invalid dropped; full queue drops the oldest
    }

    void HandleActionV1(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        if (size != sizeof(C2S_ActionV1)) return;
        if (!IsMotion(session->sessionId)) return;
        C2S_ActionV1 a;
        memcpy(&a, data, sizeof(a));
        const uint32_t castSeq = a.castSeq, skillId = a.skillId, targetId = a.targetId;
        const uint8_t kind = a.kind;
        if (castSeq == 0) return;  // cannot be answered
        auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        if (!player) return;
        CombatCheck c;
        if (!MotionRules::Valid(a)) c.code = ActionCode::Unknown;
        else if (kind == 1) c = CheckAttack(*player, targetId);
        else c = CheckSkill(*player, skillId, targetId);
        S2C_ActionResult res{};
        if (mmo::motion::BuildActionResult(castSeq, c.code, motionTick.tick, c.cooldownRemainMs, res))
            SendPacket(session, PacketType::S2C_ActionResult, &res, sizeof(res));
        if (c.code != ActionCode::Ok) return;
        if (kind == 1) ExecuteAttack(session, *player, targetId, c);
        else ExecuteSkill(session, *player, targetId, c);
    }

    void HandleTimeSync(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        if (size != sizeof(C2S_TimeSync)) return;
        if (!IsMotion(session->sessionId)) return;
        C2S_TimeSync t;
        memcpy(&t, data, sizeof(t));
        const uint32_t clientTimeMs = t.clientTimeMs;
        const S2C_TimeSync r = mmo::motion::BuildTimeSync(clientTimeMs, motionTick.tick, motionClock.TimeMs(mmo::platform::NowMs()));
        SendPacket(session, PacketType::S2C_TimeSync, &r, sizeof(r));
    }

    // Simulation tick: one queued input per opted-in session, or up to MaxCatchUpPerTick when more than one is
    // queued at tick start (backlog after a stall). Every input goes through the same MovementRules budget as C2S_Move (server
    // time only; clientTimeMs never earns movement): extra inputs in one tick share `now`, so they earn no new credit
    // and total distance stays <= speed * (elapsed + the 250 ms MovementRules credit cap). The SelfAck (last applied
    // seq) goes out at the flush.
    void ApplyMotionInputs(uint64_t now)
    {
        if (motion.empty()) return;
        auto& players = PlayerManager::GetInstance();
        for (auto& kv : motion)
        {
            // Steady state (0-1 queued at tick start): exactly one per tick, as before. A backlog: up to the cap.
            const size_t budget = kv.second.input.Queued() > 1 ? mmo::motion::MaxCatchUpPerTick : 1;
            for (size_t applied = 0; applied < budget; ++applied)
            {
                auto popped = kv.second.input.PopForTick();
                if (!popped) break;
                auto* player = players.GetPlayer(kv.first);
                if (!player || !player->characterCreated) break;
                if (portalFrozen.count(kv.first)) break;  // queued before the portal froze the character: dropped
                const C2S_MoveInput in = popped->input;
                const float rx = in.x, ry = in.y;
                const uint8_t dir = in.direction;
                const TownTerrainSnapshot snap = TownTerrainBegin(*player);
                const bool legacyOk = collisionMode == mmo::world::CollisionMode::Off
                    ? MovementRules::Move(player->movement, player->x, player->y, rx, ry,
                          now, MoveGateHp(*player), mmo::items::MountedMoveSpeed(PLAYER_MOVE_SPEED * player->gmSpeed, player->mount), 0.5f, 0.5f, world::W() - 0.5f, world::H() - 0.5f)  // dead: rejected SelfAck
                    : ShadowMove(kv.first, *player, rx, ry, now);  // legacy result stays authoritative
                const bool ok = TownTerrainEnd(*player, snap, legacyOk);  // town map: terrain reject -> SelfAckRejected
                uint8_t flags = 0;
                if (!ok) flags |= mmo::motion::SelfAckRejected;
                else if (player->x != rx || player->y != ry) flags |= mmo::motion::SelfAckClamped;
                kv.second.pendingAck = true;
                kv.second.ackSeq = popped->ackSeq;
                kv.second.ackFlags = flags;
                metrics.MoveReceived(false);
                movedThisTick[kv.first] = dir;
                const auto key = mmo::core::MakeKey(mmo::core::EntityKind::Player, kv.first);
                aoi.Upsert(key, player->x, player->y);
                interest.MarkDirty(key);
            }
        }
    }

    void SendMonsterSpawnTo(const std::shared_ptr<NetworkSession>& to, const MonsterEntity& monster)
    {
        S2C_MonsterSpawn spawn{};
        spawn.monsterId = monster.id;
        spawn.monsterType = (uint8_t)monster.type;
        spawn.x = monster.x;
        spawn.y = monster.y;
        spawn.level = monster.level;
        spawn.hp = monster.hp;
        spawn.maxHp = monster.maxHp;
        SendPacket(to, PacketType::S2C_MonsterSpawn, &spawn, sizeof(spawn));
    }

    // Inside FlushWorldSync (batched, after the AOI enter/leave of this tick): per opted-in session, SelfAck for an
    // applied input, MonsterSpawn for monsters entering its AOI, then its WorldSnapshot parts (players of its AOI view
    // + monsters in the same 3x3 cells). Spawn metadata always precedes the first snapshot mention; a monster leaving
    // the AOI (or dying) forces a keyframe, which removes it (there is no monster leave packet).
    void FlushMotion()
    {
        namespace mc = mmo::core;
        auto& net = NetworkManager::GetInstance();
        auto& players = PlayerManager::GetInstance();
        monsterById.clear();
        {
        MMO_BENCH_SCOPE(MotionMonsterAoi);
        for (const MonsterEntity& m : MonsterManager::GetInstance().GetMonsters())
        {
            const auto key = mc::MakeKey(mc::EntityKind::Monster, m.id);
            if (m.isAlive && m.id != 0)
            {
                monsterAoi.Upsert(key, m.x, m.y);
                monsterById[m.id] = &m;
            }
            else if (m.id != 0 && MonsterDeathPending(m.id))
            {
                // Dead in memory, CommitKill in flight: stays in the observers' AOI (so seenMonsters keeps it and the
                // committed MonsterDie reaches every v1 observer), but is not in monsterById, so it is never announced
                // anew or snapshotted. It leaves the AOI on the first flush after the kill resolves (die sent first).
                monsterAoi.Upsert(key, m.x, m.y);
            }
            else if (monsterAoi.Contains(key)) monsterAoi.Remove(key);
        }
        }
        MMO_BENCH_SCOPE(MotionObservers);
        const mmo::motion::ServerTick tick = motionTick.tick;
        // Per-tick player table (filled lazily, once per player): one lookup per (observer, subject) pair instead of
        // GetPlayer + motionDir + movedThisTick each time. Scratch buffers are members, reused across ticks.
        auto& playerEnts = motionPlayerEnts;
        auto& ents = motionEnts;
        auto& monsterEnts = motionMonsterEnts;
        if (!playerEnts.empty()) playerEnts.clear();
        monsterEnts.clear();
        ++motionFlushStamp;  // invalidates every dense player slot filled by an earlier flush
        for (auto& kv : motion)
        {
            const uint32_t sid = kv.first;
            MotionPeer& peer = kv.second;
            auto to = net.GetSession(sid);
            PlayerEntity* self = players.GetPlayer(sid);
            if (!to || !to->IsLive() || !self || !self->characterCreated) { peer.pendingAck = false; continue; }
            Outbox* box = nullptr;  // outbox[sid], looked up on first send (unordered_map references survive rehash)
            if (peer.pendingAck)
            {
                S2C_SelfAck ack{};
                if (mmo::motion::BuildSelfAck(peer.ackSeq, tick, self->x, self->y, peer.ackFlags, ack))
                    SendFramed(to, PacketType::S2C_SelfAck, &ack, sizeof(ack), &box);
                peer.pendingAck = false;
            }
            // Snapshot interval: SelfAck above goes every tick; spawn metadata + snapshot only on this observer's
            // send ticks (seenMonsters is compared on send ticks only, so a monster leaving on a skipped tick still
            // forces the next sent snapshot to be a keyframe).
            if (!mmo::motion::IsSnapshotTick(tick, sid, motionSnapshotInterval)) continue;
            bool reentered = false;
            if (!peer.leftSinceSnapshot.empty())
            {
                if (const auto* view = interest.ViewOf(mc::MakeKey(mc::EntityKind::Player, sid)))
                    for (uint32_t id : peer.leftSinceSnapshot)
                        if (std::binary_search(view->begin(), view->end(), mc::MakeKey(mc::EntityKind::Player, id))) { reentered = true; break; }
                peer.leftSinceSnapshot.clear();
            }
            // Prepared entry of player `id` for this flush (computed once per player per flush).
            auto playerEnt = [&](uint32_t id) -> MotionPlayerEnt& {
                MotionPlayerEnt* slot;
                bool fresh;
                if (id < MotionDenseIds)
                {
                    if (motionPlayerStamp.size() <= id) { motionPlayerStamp.resize(size_t(id) + 1, 0); motionPlayerDense.resize(size_t(id) + 1); }
                    slot = &motionPlayerDense[id];
                    fresh = motionPlayerStamp[id] != motionFlushStamp;
                    motionPlayerStamp[id] = motionFlushStamp;
                }
                else
                {
                    auto ins = playerEnts.try_emplace(id);
                    slot = &ins.first->second;
                    fresh = ins.second;
                }
                MotionPlayerEnt& pe = *slot;
                if (fresh)
                {
                    const PlayerEntity* p = players.GetPlayer(id);
                    pe.present = p != nullptr;
                    if (p)
                    {
                        auto d = motionDir.find(id);
                        bool moving = movedThisTick.count(id) != 0;
                        if (!moving && motionSnapshotInterval > 1)
                        {
                            auto lm = motionLastMove.find(id);
                            moving = lm != motionLastMove.end() && mmo::motion::TickDiff(tick, lm->second) < (int32_t)motionSnapshotInterval;
                        }
                        const uint8_t state = p->hp <= 0 ? 3 : moving ? 1 : 0;
                        pe.e = mmo::motion::SnapshotBuilder::Prepare({ id, (uint8_t)mc::EntityKind::Player, p->x, p->y, d == motionDir.end() ? (uint8_t)0 : d->second, state });
                    }
                }
                return pe;
            };
            const mc::EntityKey selfKey = mc::MakeKey(mc::EntityKind::Player, sid);
            const auto* view = interest.ViewOf(selfKey);
            // Near-monster list depends only on the observer's cell: computed once per cell per flush.
            const size_t cell = (size_t)monsterAoi.CellOf(self->x, self->y);
            if (motionCellStamp.size() != monsterAoi.CellCount()) { motionCellStamp.assign(monsterAoi.CellCount(), 0); motionCellMonsters.assign(monsterAoi.CellCount(), {}); }
            std::vector<uint32_t>& nearMonsters = motionCellMonsters[cell];
            if (motionCellStamp[cell] != motionFlushStamp)
            {
                motionCellStamp[cell] = motionFlushStamp;
                nearMonsters.clear();
                monsterAoi.ForEachNearPoint(self->x, self->y, 1, [&](mc::EntityKey k) { nearMonsters.push_back(mc::IdOf(k)); });
                std::sort(nearMonsters.begin(), nearMonsters.end());
            }
            bool monsterLeft = false;
            for (auto it = peer.seenMonsters.begin(); it != peer.seenMonsters.end();)
            {
                if (!std::binary_search(nearMonsters.begin(), nearMonsters.end(), *it)) { it = peer.seenMonsters.erase(it); monsterLeft = true; }
                else ++it;
            }
            motionMonsterList.clear();
            for (uint32_t id : nearMonsters)
            {
                auto m = monsterById.find(id);
                if (m == monsterById.end()) continue;
                if (peer.seenMonsters.insert(id).second) SendMonsterSpawnTo(to, *m->second);
                auto mp = monsterEnts.try_emplace(id);
                if (mp.second) mp.first->second = mmo::motion::SnapshotBuilder::Prepare({ id, (uint8_t)mc::EntityKind::Monster, m->second->x, m->second->y, 0, 0 });
                motionMonsterList.push_back(mp.first->second);
            }
            const bool keyframe = monsterLeft || reentered || mmo::motion::IsKeyframeSlot(tick, sid, motionSnapshotInterval);
            MMO_BENCH_SCOPE(MotionBuild);
            // R-04 H3: shared path. The group is keyed by (player-AOI cell, monster-AOI cell); the observer's list is
            // [players in its view] + [monsters near its cell]. The founder's view plus itself defines the group's
            // player keys; every other member is verified (its view == group keys minus itself), else per-observer.
            const int pcell = view ? aoi.CellOfKey(selfKey) : -1;
            if (motionSharedEncoding && pcell >= 0 && !interest.VisibilityFilterActive())
            {
                MotionGroup& g = motionGroups[(uint64_t(uint32_t(pcell)) << 32) | uint64_t(cell)];
                bool member = true;
                if (g.stamp != motionFlushStamp)
                {
                    g.stamp = motionFlushStamp;
                    g.raw.clear();
                    bool inserted = false;
                    for (auto k : *view)
                    {
                        if (mc::KindOf(k) != mc::EntityKind::Player) continue;
                        if (!inserted && selfKey < k) { g.raw.push_back(selfKey); inserted = true; }
                        g.raw.push_back(k);
                    }
                    if (!inserted) g.raw.push_back(selfKey);
                    g.ents.clear();
                    for (auto k : g.raw) { MotionPlayerEnt& pe = playerEnt(mc::IdOf(k)); if (pe.present) g.ents.push_back(pe.e); }
                    g.ents.insert(g.ents.end(), motionMonsterList.begin(), motionMonsterList.end());
                    mmo::motion::SnapshotBuilder::PrepareShared(g.frame, tick, g.ents.data(), g.ents.size());
                }
                else
                {
                    size_t j = 0;
                    for (auto k : *view)
                    {
                        if (mc::KindOf(k) != mc::EntityKind::Player) continue;
                        if (j < g.raw.size() && g.raw[j] == selfKey) ++j;
                        if (j >= g.raw.size() || g.raw[j] != k) { member = false; break; }
                        ++j;
                    }
                    if (member && j < g.raw.size() && g.raw[j] == selfKey) ++j;
                    member = member && j == g.raw.size();
                }
                if (member && g.frame.ok() &&
                    snapshots.BuildFromShared(sid, mmo::motion::SnapshotBuilder::KeyOf((uint8_t)mc::EntityKind::Player, sid), g.frame, keyframe, motionSharedParts))
                {
                    for (const auto& sp : motionSharedParts) SendFramedShared(to, sp, &box);
                    continue;
                }
            }
            ents.clear();
            if (view)
                for (auto k : *view)
                {
                    if (mc::KindOf(k) != mc::EntityKind::Player) continue;
                    MotionPlayerEnt& pe = playerEnt(mc::IdOf(k));
                    if (pe.present) ents.push_back(pe.e);
                }
            ents.insert(ents.end(), motionMonsterList.begin(), motionMonsterList.end());
            mmo::motion::SnapshotResult& res = motionSnapResult;
            snapshots.BuildPreparedInto(sid, tick, ents.data(), ents.size(), keyframe, res);
            if (!res.ok())
            {
                if (motionSnapshotErrors++ < 16)
                    printf("[MOTION] snapshot for session %u failed: %s (%zu entities)\n", sid, mmo::motion::ToString(res.error), ents.size());
                continue;
            }
            for (const auto& part : res.parts) SendFramed(to, PacketType::S2C_WorldSnapshot, part.data(), part.size(), &box);
        }
    }

    void ForgetMotion(uint32_t sid)
    {
        motionDir.erase(sid);
        motionLastMove.erase(sid);
        if (motion.erase(sid)) snapshots.ForgetObserver(sid);
    }

    void HandleUseItem(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        C2S_UseItem* useItem = (C2S_UseItem*)data;
        auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        if (!player || Refused(*player, mmo::core::vitals::GatedAction::UseItem)) return;
        if (RefuseIfWorldGrantBusy(session, *player)) return;

        ItemData itemData;
        if (!ItemDatabase::GetInstance().GetItemData(useItem->itemId, itemData))
        {
            UseTownCatalogItem(session, *player, useItem->itemId);  // no-op when town OFF (legacy: silent return)
            return;
        }
        if (itemData.type != (uint8_t)ItemType::Potion) return;
        const int slot = ItemRules::Consume(useItem->itemId, player->inventory);
        if (slot < 0) return;
        ChangeVitals(session->sessionId, *player, 50, 30, mmo::core::vitals::HpSource::Potion);
        SendInventorySlot(session, *player, slot);

        SendPlayerUpdateIfChanged(session, *player);
    }

    // Lane catuse: town ON only. A town-catalog consumable (ids 2001+, unknown to the legacy ItemDatabase) restores the
    // catalog hp / mp (restore amounts for potions, item_catalog_town.txt) under the shared per-character HP / MP group
    // cooldown (mmo::town::PotionCooldown, kPotionCooldownMs). Order: owned -> potion subtype -> cooldown -> consume,
    // so a refusal (not owned, not a potion, on cooldown; dead is refused earlier by Refused(UseItem)) never consumes.
    // The catalog has no Return Scroll subtype: any non-potion catalog item is refused (nothing consumed).
    mmo::town::PotionCooldown townPotionCd;
    void UseTownCatalogItem(const std::shared_ptr<NetworkSession>& session, PlayerEntity& player, uint32_t itemId)
    {
        if (!TownDevProfile::Enabled(townProfile) || !townSvc.Configured()) return;
        const mmo::items::Catalog* cat = townSvc.OwnedCatalog();
        const mmo::items::CatalogItem* ci = cat ? cat->Find(itemId) : nullptr;
        if (!ci) return;
        if (ci->subtype != mmo::items::ItemSubtype::HpPotion && ci->subtype != mmo::items::ItemSubtype::MpPotion) return;
        if (ItemRules::FindOwned(itemId, player.inventory) < 0) return;
#ifdef CATUSE_MUTANT_CONSUME_ON_COOLDOWN
        const int early = ItemRules::Consume(itemId, player.inventory);
        if (early >= 0) SendInventorySlot(session, player, early);
#endif
        if (townPotionCd.TryUse((uint32_t)player.characterDbId, ci->subtype, mmo::platform::NowMs()) !=
            mmo::town::ShopStatus::Ok) return;
#ifdef CATUSE_MUTANT_CONSUME_ON_COOLDOWN
        const int slot = early;
#else
        const int slot = ItemRules::Consume(itemId, player.inventory);
#endif
        if (slot < 0) return;
        ChangeVitals(session->sessionId, player, ci->hp, ci->mp, mmo::core::vitals::HpSource::Potion);
        SendInventorySlot(session, player, slot);
        SendPlayerUpdateIfChanged(session, player);
    }

    // Lane equipauth: moves the legacy off-hand (slot 3) item to the first free bag slot and publishes both changes
    // (1017 bag slot, 1018 slot 3 now empty). Bag space was proven by TownCatalogEquipCheck before any change.
    void TownAutoUnequipOffHand(const std::shared_ptr<NetworkSession>& session, PlayerEntity& player)
    {
        const uint32_t off = player.equipment[3].itemId;
        if (off == 0) return;
        for (int i = 0; i < MAX_INVENTORY_SLOTS; i++)
        {
            if (player.inventory[i].itemId != 0 || player.inventory[i].quantity != 0) continue;
            player.inventory[i].itemId = off;
            player.inventory[i].quantity = 1;
            player.equipment[3] = EquipSlot();
            SendInventorySlot(session, player, i);
            S2C_EquipUpdate cleared{};
            cleared.playerId = session->sessionId;
            cleared.slotIndex = 3;
            cleared.itemId = 0;
            SendToSubjectAndObservers(session->sessionId, PacketType::S2C_EquipUpdate, &cleared, sizeof(cleared));
            return;
        }
    }

    void HandleEquipItem(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        C2S_EquipItem* equip = (C2S_EquipItem*)data;
        auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        if (!player || Refused(*player, mmo::core::vitals::GatedAction::EquipItem)) return;
        if (RefuseIfWorldGrantBusy(session, *player)) return;

        ItemData itemData;
        bool townUnequipOff = false;
        const int townEquip = TownCatalogEquipCheck(session, *player, equip->itemId, itemData, townUnequipOff);  // 0 when town OFF
        if (townEquip == 1) return;
        if (townEquip == 0 && !ItemDatabase::GetInstance().GetItemData(equip->itemId, itemData)) return;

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
        if (townUnequipOff) TownAutoUnequipOffHand(session, *player);  // lane equipauth (town ON, 2H weapon)
        player->RecalculateStats();
        SyncMaxVitals(session->sessionId, *player);
        SendInventorySlot(session, *player, result.source);
        if (result.returned >= 0 && result.returned != result.source)
            SendInventorySlot(session, *player, result.returned);

        S2C_EquipUpdate equipUpdate{};
        equipUpdate.playerId = session->sessionId;
        equipUpdate.slotIndex = slotIndex;
        equipUpdate.itemId = equip->itemId;
        mmo::platform::CopyStr(equipUpdate.itemName, itemData.name);
        SendToSubjectAndObservers(session->sessionId, PacketType::S2C_EquipUpdate, &equipUpdate, sizeof(equipUpdate));  // AOI only

        SendPlayerUpdateIfChanged(session, *player);
#ifndef EQSNAP_MUTANT_SKIP_AFTER_EQUIP
        TownEquipmentSnapshot(session, *player, false);  // lane eqsnap: S2C 1107 after every equip (town ON only)
#endif
    }

    // Party chat: sender (echo) + every member of its party with a live, created session on THIS map (parties are
    // same-map; AOI distance is ignored). Not in a party (or no character) -> one 403 to the sender, nobody else.
    void SendPartyChat(const std::shared_ptr<NetworkSession>& session, const PlayerEntity& player, const C2S_Chat& chat)
    {
        const mmo::core::party::PartyId pid =
            (player.characterCreated && player.characterDbId > 0) ? parties.PartyOf(player.characterDbId) : 0;
        if (pid == 0)
        {
            SendError(session, 403, "Chat channel not available");
            return;
        }
        const auto members = parties.Members(pid);
        S2C_ChatMessage msg{};
        msg.channel = (uint8_t)::ChatChannel::Party;
        msg.senderId = session->sessionId;
        mmo::platform::CopyStr(msg.senderName, player.name);
        mmo::platform::CopyStr(msg.message, chat.message);
        std::vector<uint32_t> targets;
        PlayerManager::GetInstance().ForEachPlayer([&](uint32_t sid, PlayerEntity& p) {
            if (!p.characterCreated || p.characterDbId <= 0) return;
            if (std::find(members.begin(), members.end(), p.characterDbId) != members.end()) targets.push_back(sid);
        });
        std::sort(targets.begin(), targets.end());
        for (const uint32_t sid : targets)
        {
            auto s = NetworkManager::GetInstance().GetSession(sid);
            if (s && s->IsLive()) SendPacket(s, PacketType::S2C_ChatMessage, &msg, sizeof(msg));
        }
    }


    // ---------------- GM commands (GmCommands.h) ----------------
    // Reply path: S2C_ChatMessage channel System, senderId 0, senderName "[GM]", to the sender only (the existing
    // server-originated system message; C2S chat can never carry System). Announce: same packet, all accepted sessions.
    bool gmCommandsEnabled = false;
    std::set<uint32_t> gmHiddenSessions;                         // sessions with /hide on (memory only)
    std::unordered_map<uint32_t, mmo::core::gm::RateWindow> gmRate;  // per session
    std::deque<std::string> gmAudit;                             // last kAuditKeep audit lines (also printed)
    std::unordered_set<uint32_t> gmSpawned;                      // monster wires created by /spawn
    struct GmResult { bool ok = false; std::string status; std::string message; };

    uint8_t GmLevelOf(uint32_t sid) const
    {
        const PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(sid);
        return p ? p->gmLevel : 0;
    }
    // Interest filter + every observer fan-out: a hidden GM is visible to itself and to GMs only.
    // Hide is world visibility for strangers: party members keep seeing the GM (rosters, vitals, leadership and
    // the world entity are unchanged for them).
    bool GmVisibleTo(uint32_t observer, mmo::core::EntityKey subject) const
    {
        if (mmo::core::KindOf(subject) != mmo::core::EntityKind::Player) return true;
        const uint32_t s = mmo::core::IdOf(subject);
        if (s == observer || !gmHiddenSessions.count(s)) return true;
        return GmLevelOf(observer) > 0 || GmSameParty(observer, s);
    }
    bool GmSameParty(uint32_t a, uint32_t b) const
    {
        const PlayerEntity* pa = PlayerManager::GetInstance().GetPlayer(a);
        const PlayerEntity* pb = PlayerManager::GetInstance().GetPlayer(b);
        if (!pa || !pb || pa->characterDbId <= 0 || pb->characterDbId <= 0) return false;
        const auto pid = parties.PartyOf(pa->characterDbId);
        return pid != 0 && pid == parties.PartyOf(pb->characterDbId);
    }
    // True when `subject` is a hidden GM session and `viewer` is another session without GM level. Used where the
    // server reports ONLINE presence (guild roster/master, leaderboard): the hidden GM is reported as offline.
    bool GmHiddenFromViewer(uint32_t viewer, uint32_t subject) const
    {
        return subject != 0 && subject != viewer && gmHiddenSessions.count(subject) && GmLevelOf(viewer) == 0;
    }
    // Guild presence on a /hide toggle: non-GM online guildmates get "left" (offline) on ON and "online" on OFF.
    void GmGuildPresence(uint32_t sid, const PlayerEntity& p, bool hidden)
    {
        if (p.guildId == 0) return;
        Guild* g = GuildManager::GetInstance().GetGuild(p.guildId);
        if (!g) return;
        uint8_t rank = (uint8_t)GuildRank::Member;
        for (auto& m : g->members)
            if (m.playerId == sid) rank = (uint8_t)m.rank;
        for (auto& m : g->members)
        {
            if (!m.playerId || m.playerId == sid || GmLevelOf(m.playerId) > 0) continue;
            SendGuildMemberUpdate(m.playerId, p.guildId, hidden ? 1 : 0, sid, p.name, rank);
            if (g->masterId == sid)
                if (auto sess = NetworkManager::GetInstance().GetSession(m.playerId)) SendGuildInfo(sess, p.guildId);
        }
    }
    void GmHiddenChanged()
    {
        interest.SetVisibilityFilterActive(!gmHiddenSessions.empty());
        interest.InvalidateViews();  // next Tick rebuilds every view: PlayerLeave / PlayerEnter go out
    }
    // Session end or reuse: hide and rate state are dropped (god / speed / level live in the PlayerEntity).
    void GmForgetSession(uint32_t sid)
    {
        gmRate.erase(sid);
        if (gmHiddenSessions.erase(sid)) GmHiddenChanged();
    }

    void GmReply(const std::shared_ptr<NetworkSession>& session, const std::string& text)
    {
        S2C_ChatMessage msg{};
        msg.channel = (uint8_t)::ChatChannel::System;
        msg.senderId = 0;
        mmo::platform::CopyStr(msg.senderName, mmo::core::gm::kReplySender);
        mmo::platform::CopyStr(msg.message, mmo::core::gm::Sanitize(text.c_str(), sizeof(msg.message) - 1).c_str());
        SendPacket(session, PacketType::S2C_ChatMessage, &msg, sizeof(msg));
    }

    void GmAuditLine(const PlayerEntity& p, uint32_t sid, const char* command, const GmResult& r)
    {
        char line[768];
        snprintf(line, sizeof(line),
            "[GM-AUDIT] time_ms=%llu account=%lld character=%lld name=%s session=%u level=%u cmd=\"%s\" result=%s detail=\"%s\"",
            (unsigned long long)mmo::platform::NowMs(), (long long)p.accountDbId, (long long)p.characterDbId,
            mmo::core::gm::Sanitize(p.name, MAX_NAME_LENGTH).c_str(), sid, (unsigned)p.gmLevel,
            mmo::core::gm::Sanitize(command, 255).c_str(), r.status.c_str(),
            mmo::core::gm::Sanitize(r.message.c_str(), 200).c_str());
        printf("%s\n", line);
        gmAudit.emplace_back(line);
        while (gmAudit.size() > mmo::core::gm::kAuditKeep) gmAudit.pop_front();
    }

    void HandleGmCommand(const std::shared_ptr<NetworkSession>& session, PlayerEntity& p, const char* text)
    {
        namespace gm = mmo::core::gm;
        const uint32_t sid = session->sessionId;
        GmResult r;
        const bool allowed = gmRate[sid].Allow(mmo::platform::NowMs());
        if (!allowed) r = { false, "refused:rate", "Too many commands, slow down" };
        else if (!gmCommandsEnabled) r = { false, "refused:disabled", "Unknown command" };
        else if (p.gmLevel == 0) r = { false, "refused:not-gm", "Unknown command" };
        else r = GmExecute(session, p, text);
        GmAuditLine(p, sid, text, r);
        // The session may have been closed by the command (/kick of oneself is refused, so it is still live).
        if (session->IsLive()) GmReply(session, r.message);
    }

    // Economy / item mutations go through the same guards as gameplay mutations and then the normal save path.
    bool GmMutationBusy(uint32_t sid, const PlayerEntity& p) const
    {
        const int64_t id = p.characterDbId;
        return id <= 0 || WorldGrantBusy(id) || saves->IsHeld(id) || saves->IsFenced(id) || saves->IsLeaseLost(id) ||
            reloads.count(id) != 0 || unknownOutcome.count(id) != 0 || guildAdminInflight.Busy(id) ||
            busySessions.count(sid) != 0 || portalFrozen.count(sid) != 0;
    }

    // Same-map teleport (as a respawn jump): authoritative position, AOI, PlayerMove to self + observers this tick.
    // Placement policy (spawnres residual 2; there is no GM override flag): a target on blocked terrain or inside a
    // portal source rect is resolved by the same routine as player placement (nearest standable cell outside every
    // rect). Unresolvable = refused: returns false and the player is NOT moved (the caller replies to the GM).
    bool GmTeleport(uint32_t sid, PlayerEntity& p, float x, float y)
    {
        {
            namespace pl = mmo::world::placement;
            const auto r = pl::ResolveAvoiding(mmo::world::g_placementGrid.get(), pl::g_portalSourceRects, x, y);
            if (!r.ok)
            {
                pl::g_stats.failed++;
                printf("[PLACEMENT] GM teleport of session %u to (%.2f,%.2f) refused: no standable cell outside portal rects within %d\n",
                    sid, x, y, pl::kDefaultMaxRadius);
                return false;
            }
            if (r.moved)
            {
                pl::g_stats.resolved++;
                printf("[PLACEMENT] GM teleport target (%.2f,%.2f) -> (%.2f,%.2f)\n", x, y, r.x, r.y);
            }
            x = r.x;
            y = r.y;
        }
        p.x = x;
        p.y = y;
        p.movement.Reset(mmo::platform::NowMs());
        const auto key = mmo::core::MakeKey(mmo::core::EntityKind::Player, sid);
        aoi.Upsert(key, x, y);
        interest.MarkDirty(key);
        movedThisTick[sid] = 0;
        respawnedThisTick.push_back(sid);  // v1 observers of the new view get a keyframe
        return true;
    }

    PlayerEntity* GmFindOnlineByName(const std::string& name, uint32_t& outSid)
    {
        PlayerEntity* found = nullptr;
        const std::string want = mmo::core::gm::Lower(name);
        PlayerManager::GetInstance().ForEachPlayer([&](uint32_t id, PlayerEntity& q) {
            if (found || !q.characterCreated) return;
            if (mmo::core::gm::Lower(q.name) == want) { found = &q; outSid = id; }
        });
        return found;
    }

    GmResult GmExecute(const std::shared_ptr<NetworkSession>& session, PlayerEntity& p, const char* text)
    {
        namespace gm = mmo::core::gm;
        namespace vit = mmo::core::vitals;
        const uint32_t sid = session->sessionId;
        const std::string line(text + 1);  // without '/'
        const auto t = gm::Tokenize(line, 8);
        if (t.empty()) return { false, "refused:unknown", "Unknown command (try /help)" };
        const gm::CmdInfo* info = gm::Find(gm::Lower(t[0]));
        if (!info) return { false, "refused:unknown", "Unknown command (try /help)" };
        if (p.gmLevel < info->minLevel) return { false, "refused:level", "Permission denied: /" + std::string(info->name) + " needs GM level " + std::to_string(info->minLevel) };
        if (!p.characterCreated || p.characterDbId <= 0) return { false, "refused:no-character", "Enter the world first" };
        auto usage = [&]() { return GmResult{ false, "refused:usage", std::string("Usage: ") + info->usage }; };
        auto onOff = [&](bool& out) {
            if (t.size() != 2) return false;
            const std::string v = gm::Lower(t[1]);
            if (v == "on") { out = true; return true; }
            if (v == "off") { out = false; return true; }
            return false;
        };
        auto busy = [&]() { return GmResult{ false, "refused:busy", "Character is busy (save or reward in progress), try again" }; };

        switch (info->cmd)
        {
        case gm::Cmd::Help:
        {
            std::string a = "Commands:", b = "Stats for /stat: hp mp exp (saved), attack defense (until next recalculation). /speed: server movement allowance x<N> (client speed unchanged)";
            for (const auto& c : gm::Table())
                if (p.gmLevel >= c.minLevel) a += std::string(" /") + c.name;
            GmReply(session, a);
            return { true, "ok", b };
        }
        case gm::Cmd::God:
        {
            bool on = false;
            if (!onOff(on)) return usage();
            p.gmGod = on;
            return { true, "ok", on ? "God mode on: hp and mp never decrease" : "God mode off" };
        }
        case gm::Cmd::Heal:
        {
            if (Refused(p, vit::GatedAction::UseItem)) return { false, "refused:dead", "You are dead: respawn first" };
            ChangeVitals(sid, p, p.vitals.maxHp, p.vitals.maxMp, vit::HpSource::Stats);
            SendPlayerUpdateIfChanged(session, p);
            return { true, "ok", "Healed: hp " + std::to_string(p.hp) + ", mp " + std::to_string(p.mp) };
        }
        case gm::Cmd::Money:
        {
            if (t.size() != 2) return usage();
            if (gm::IsNegativeNumber(t[1])) return { false, "refused:negative", "Gold cannot be negative" };
            uint64_t v = 0;
            bool clamped = false;
            if (!gm::ParseU64(t[1], UINT64_MAX, v))
            {
                // Digits only but beyond uint64: clamp too; anything else is not a number.
                bool digits = !t[1].empty();
                for (char c : t[1]) digits = digits && c >= '0' && c <= '9';
                if (!digits) return usage();
                v = UINT64_MAX;
            }
            if (v > UINT32_MAX) { v = UINT32_MAX; clamped = true; }
            if (GmMutationBusy(sid, p)) return busy();
            p.gold = (uint32_t)v;
            SaveCharacter(sid, p);
            return { true, clamped ? "ok:clamped" : "ok", "Gold set to " + std::to_string(p.gold) + (clamped ? " (clamped to the maximum)" : "") };
        }
        case gm::Cmd::Level:
        {
            uint64_t v = 0;
            if (t.size() != 2) return usage();
            // Schema16 E2: /level is a Legacy-curve tool (MAX_LEVEL 100); refused under Exp16 (no silent remap).
            if (expProfile == mmo::store::ExperienceProfile::Exp16) return { false, "refused:exp16", "/level is not available in the Exp16 profile" };
            if (gm::IsNegativeNumber(t[1]) || !gm::ParseU64(t[1], UINT64_MAX, v) || v < 1 || v > (uint64_t)MAX_LEVEL)
                return { false, "refused:range", "Level must be 1-" + std::to_string(MAX_LEVEL) };
            if (Refused(p, vit::GatedAction::UseItem)) return { false, "refused:dead", "You are dead: respawn first" };
            if (GmMutationBusy(sid, p)) return busy();
            p.level = (uint16_t)v;
            p.exp = (std::min)(p.exp, p.GetRequiredExp() - 1);
            p.RecalculateStats();
            LevelUpVitals(sid, p);  // new maxima, full restore (as a level-up)
            SendLevelUp(sid, p);
            SendExpUpdate(session);
            SendPlayerUpdateIfChanged(session, p);
            SaveCharacter(sid, p);
            return { true, "ok", "Level set to " + std::to_string(p.level) };
        }
        case gm::Cmd::Stat:
        {
            if (t.size() != 3) return usage();
            const std::string name = gm::Lower(t[1]);
            const bool isMax = gm::Lower(t[2]) == "max";
            if (!isMax && gm::IsNegativeNumber(t[2])) return { false, "refused:negative", "Value cannot be negative" };
            uint64_t v = 0;
            if (!isMax && !gm::ParseU64(t[2], UINT64_MAX, v)) return usage();
            if (Refused(p, vit::GatedAction::UseItem)) return { false, "refused:dead", "You are dead: respawn first" };
            if (name == "hp" || name == "mp")
            {
                const bool hp = name == "hp";
                const int64_t maxV = hp ? p.vitals.maxHp : p.vitals.maxMp;
                if (isMax) v = (uint64_t)maxV;
                // Range-check in the UNSIGNED domain before any signed conversion: a parsed value above INT64_MAX must
                // never become negative and slip past the bound (or overflow the signed delta below).
                if (maxV < 0 || v > (uint64_t)maxV || (hp && v < 1)) return { false, "refused:range", std::string(hp ? "hp" : "mp") + " must be " + (hp ? "1" : "0") + "-" + std::to_string(maxV) };
                if (GmMutationBusy(sid, p)) return busy();
                // Direct set (bypasses /god, which only blocks decreases from gameplay).
                if (hp) vit::ApplyHp(p.vitals, (int64_t)v - p.vitals.hp, mmo::platform::NowMs(), p.x, p.y);
                else vit::ApplyMp(p.vitals, (int64_t)v - p.vitals.mp);
                NoteVitals(sid, p, vit::HpSource::Stats);
                SendPlayerUpdateIfChanged(session, p);
                SaveCharacter(sid, p);
                return { true, "ok", name + " set to " + std::to_string(hp ? p.hp : p.mp) };
            }
            if (name == "exp")
            {
                if (expProfile == mmo::store::ExperienceProfile::Exp16) return { false, "refused:exp16", "/stat exp is not available in the Exp16 profile" };
                const uint64_t maxV = p.GetRequiredExp() - 1;  // threshold >= 1 on the legacy curve
                if (isMax) v = maxV;
                if (v > maxV) return { false, "refused:range", "exp must be 0-" + std::to_string(maxV) + " at this level (use /level)" };
                if (GmMutationBusy(sid, p)) return busy();
                p.exp = v;  // v <= required-1 <= kV15ExpCap-1
                SendExpUpdate(session);
                SaveCharacter(sid, p);
                return { true, "ok", "exp set to " + std::to_string(p.exp) };
            }
            if (name == "attack" || name == "defense")
            {
                if (isMax) v = (uint64_t)gm::kMaxStatValue;
                if (v > (uint64_t)gm::kMaxStatValue) return { false, "refused:range", name + " must be 0-" + std::to_string(gm::kMaxStatValue) };
                (name == "attack" ? p.currentStats.attack : p.currentStats.defense) = (int32_t)v;
                SendPlayerUpdateIfChanged(session, p);
                return { true, "ok", name + " set to " + std::to_string(v) + " (session only, reset by level/equipment changes)" };
            }
            return { false, "refused:unknown-stat", "Unknown stat. Stats: hp mp exp attack defense" };
        }
        case gm::Cmd::Item:
        {
            if (t.size() != 2 && t.size() != 3) return usage();
            uint64_t id = 0, n = 1;
            if (gm::IsNegativeNumber(t[1]) || !gm::ParseU64(t[1], UINT32_MAX, id) || id == 0) return { false, "refused:unknown-item", "Unknown item" };
            ItemData itemData;
            if (!ItemDatabase::GetInstance().GetItemData((uint32_t)id, itemData)) return { false, "refused:unknown-item", "Unknown item" };
            if (t.size() == 3)
            {
                if (gm::IsNegativeNumber(t[2]) || !gm::ParseU64(t[2], UINT64_MAX, n) || n < 1 || n > gm::kMaxItemsPerCommand)
                    return { false, "refused:range", "Count must be 1-" + std::to_string(gm::kMaxItemsPerCommand) };
            }
            uint64_t freeSlots = 0;
            for (int i = 0; i < MAX_INVENTORY_SLOTS; i++)
                if (p.inventory[i].itemId == 0 && p.inventory[i].quantity == 0) freeSlots++;
            if (freeSlots < n) return { false, "refused:inventory-full", "Inventory has " + std::to_string(freeSlots) + " free slots" };
            if (GmMutationBusy(sid, p)) return busy();
            uint64_t given = 0;
            for (int i = 0; i < MAX_INVENTORY_SLOTS && given < n; i++)
            {
                if (p.inventory[i].itemId != 0 || p.inventory[i].quantity != 0) continue;
                p.inventory[i].itemId = (uint32_t)id;
                p.inventory[i].quantity = 1;  // one unit per slot, as a pickup
                SendInventorySlot(session, p, i);
                given++;
            }
            SaveCharacter(sid, p);
            return { true, "ok", "Gave " + std::to_string(given) + " x item " + std::to_string(id) };
        }
        case gm::Cmd::Goto:
        {
            if (t.size() != 4) return usage();
            uint64_t map = 0;
            float x = 0, y = 0;
            if (!gm::ParseU64(t[1], 65535, map) || map == 0) return { false, "refused:unknown-map", "Unknown map" };
            if (!gm::ParseFloat(t[2], x) || !gm::ParseFloat(t[3], y)) return usage();
            if (map != mapContext.mapId)
            {
                // Cross-map: only through the normal portal transfer (ticket, lease handoff, capability, attested
                // ingress, busy gates). The destination is a CONFIGURED portal of this map leading to `map` (lowest
                // id); the GM arrives at that portal's configured exit, x/y are not used across maps (the source
                // server cannot validate another map's geometry). Use /goto again on arrival.
                const mmo::core::PortalDef* via = nullptr;
                if (portalsEnabled)
                    for (const auto& d : portals.All())
                        if (d.srcMap == mapContext.mapId && d.map == map && (!via || d.id < via->id)) via = &d;
                if (!via) return { false, "refused:other-map", "Map " + std::to_string(map) + " is not served here and no enabled portal of map " + std::to_string(mapContext.mapId) + " leads there" };
                if (Refused(p, vit::GatedAction::Move)) return { false, "refused:dead", "You are dead: respawn first" };
                switch (StartPortal(sid, *via, mmo::platform::NowMs()))
                {
                case PortalStart::Started: return { true, "ok:transfer", "Transferring to map " + std::to_string(map) + " via portal " + std::to_string(via->id) + " (arrive at its exit; x/y ignored)" };
                case PortalStart::Ignored:
                case PortalStart::Busy: return busy();
                default: return { false, "refused:transfer", "Transfer refused (portal capability, attested ingress, leases or level)" };
                }
            }
            const float maxX = world::W() - 0.5f, maxY = world::H() - 0.5f;
            if (x < 0.5f || y < 0.5f || x > maxX || y > maxY) return { false, "refused:bounds", "Position outside the map (0.5-" + std::to_string((int)maxX) + ")" };
            if (Refused(p, vit::GatedAction::Move)) return { false, "refused:dead", "You are dead: respawn first" };
            if (portalFrozen.count(sid)) return busy();
            if (!GmTeleport(sid, p, x, y))
                return { false, "refused:placement", "No standable position near (" + std::to_string((int)x) + "," + std::to_string((int)y) + ") outside portal areas: not moved" };
            return { true, "ok", "Moved to map " + std::to_string(map) + " (" + std::to_string((int)p.x) + "," + std::to_string((int)p.y) + ")" };
        }
        case gm::Cmd::Speed:
        {
            float v = 0;
            if (t.size() != 2) return usage();
            if (!gm::ParseFloat(t[1], v)) return usage();
            if (v <= 0) return { false, "refused:range", "Speed must be 1-10" };
            bool clamped = false;
            if (v < gm::kMinSpeed) { v = gm::kMinSpeed; clamped = true; }
            if (v > gm::kMaxSpeed) { v = gm::kMaxSpeed; clamped = true; }
            p.gmSpeed = v;
            p.movement.Reset(mmo::platform::NowMs());
            char buf[128];
            // Only the SERVER movement-validation allowance changes: clients predict at a fixed PLAYER_MOVE_SPEED.
            snprintf(buf, sizeof(buf), "Server movement allowance x%.2f (client speed unchanged)%s", v, clamped ? " (clamped to 1-10)" : "");
            return { true, clamped ? "ok:clamped" : "ok", buf };
        }
        case gm::Cmd::Spawn:
        {
            if (t.size() != 2 && t.size() != 3) return usage();
            uint64_t type = 0, n = 1;
            if (gm::IsNegativeNumber(t[1]) || !gm::ParseU64(t[1], 255, type) || !MonsterManager::KnownType((uint32_t)type))
                return { false, "refused:unknown-monster", "Unknown monster type (0-6)" };
            bool clamped = false;
            if (t.size() == 3)
            {
                if (gm::IsNegativeNumber(t[2])) return { false, "refused:negative", "Count cannot be negative" };
                if (!gm::ParseU64(t[2], UINT64_MAX, n))
                {
                    bool digits = true;
                    for (char c : t[2]) digits = digits && c >= '0' && c <= '9';
                    if (!digits) return usage();
                    n = UINT64_MAX;
                }
                if (n == 0) return { false, "refused:range", "Count must be 1-" + std::to_string(gm::kMaxSpawnPerCommand) };
                if (n > gm::kMaxSpawnPerCommand) { n = gm::kMaxSpawnPerCommand; clamped = true; }
            }
            auto& mm = MonsterManager::GetInstance();
            if (gmSpawned.size() + n > gm::kMaxSpawnedTotal || mm.GetMonsters().size() + n > mmo::core::world::kMaxMonsterWire)
                return { false, "refused:cap", "Spawn cap reached (" + std::to_string(gm::kMaxSpawnedTotal) + " GM monsters per server run)" };
            uint32_t made = 0;
            for (uint64_t i = 0; i < n; i++)
            {
                const float ox = (float)((int)(i % 5) - 2), oy = (float)((int)((i / 5) % 5) - 2) + 1.0f;
                const float x = (std::min)((std::max)(p.x + ox, 0.5f), world::W() - 0.5f);
                const float y = (std::min)((std::max)(p.y + oy, 0.5f), world::H() - 0.5f);
                const uint32_t wire = mm.SpawnExtra((MonsterType)type, x, y);
                if (!wire) break;
                gmSpawned.insert(wire);
                made++;
                // Legacy sessions get monster spawns globally (as at login); Motion v1 sessions via their AOI.
                if (const MonsterEntity* m = mm.GetMonster(wire))
                    PlayerManager::GetInstance().ForEachPlayer([&](uint32_t id, PlayerEntity& q) {
                        if (!q.characterCreated || IsMotion(id)) return;
                        auto to = NetworkManager::GetInstance().GetSession(id);
                        if (to && to->IsLive()) SendMonsterSpawnTo(to, *m);
                    });
            }
            return { true, clamped ? "ok:clamped" : "ok", "Spawned " + std::to_string(made) + " monster(s) of type " + std::to_string(type) + (clamped ? " (count capped)" : "") };
        }
        case gm::Cmd::Kill:
        {
            if (t.size() != 1) return usage();
            MonsterEntity* best = nullptr;
            float bestD = gm::kKillRange * gm::kKillRange + 1e-3f;  // ties: the lowest wire id wins
            for (MonsterEntity& m : MonsterManager::GetInstance().GetMonsters())
            {
                if (!m.isAlive || MonsterDeathPending(m.id)) continue;
                const float dx = m.x - p.x, dy = m.y - p.y, d = dx * dx + dy * dy;
                if (d < bestD) { bestD = d; best = &m; }
            }
            if (!best) return { false, "refused:no-target", "No monster within " + std::to_string((int)gm::kKillRange) + " tiles" };
            const uint32_t id = best->id;
            const int32_t hpBefore = best->hp;
            MonsterManager::GetInstance().DamageMonster(id, best->hp + best->defense, sid);  // defense/2 absorbed
            EmitDamage(sid, id, hpBefore - (std::max)(best->hp, 0), false, false, best->hp, hpBefore - best->hp);
            MarkMonsterHpDirty(*best);
            if (best->hp <= 0) OnMonsterKilled(sid, p, *best);
            return { true, "ok", "Killed monster " + std::to_string(id) };
        }
        case gm::Cmd::Hide:
        {
            bool on = false;
            if (!onOff(on)) return usage();
            if (on)
            {
                p.gmHidden = true;
                if (gmHiddenSessions.insert(sid).second) { GmHiddenChanged(); GmGuildPresence(sid, p, true); }
                return { true, "ok", "Hidden: only GMs can see you; monsters ignore you" };
            }
            p.gmHidden = false;
            if (gmHiddenSessions.erase(sid)) { GmHiddenChanged(); GmGuildPresence(sid, p, false); }
            return { true, "ok", "Visible again" };
        }
        case gm::Cmd::Summon:
        case gm::Cmd::Kick:
        {
            if (t.size() != 2) return usage();
            uint32_t tsid = 0;
            PlayerEntity* target = GmFindOnlineByName(t[1], tsid);
            if (!target) return { false, "refused:unknown-name", "No such character online on this map" };
            if (tsid == sid) return { false, "refused:self", "Not on yourself" };
            if (target->gmLevel > p.gmLevel) return { false, "refused:level", "Target has a higher GM level" };
            const std::string tname = target->name;
            auto tsession = NetworkManager::GetInstance().GetSession(tsid);
            if (info->cmd == gm::Cmd::Summon)
            {
                if (Refused(*target, vit::GatedAction::Move)) return { false, "refused:dead", "Target is dead" };
                if (portalFrozen.count(tsid)) return busy();
                if (!GmTeleport(tsid, *target, p.x, p.y))
                    return { false, "refused:placement", "No standable position near you outside portal areas: " + tname + " not moved" };
                if (tsession && tsession->IsLive()) GmReply(tsession, "You were summoned by a GM");
                return { true, "ok", "Summoned " + tname };
            }
            if (!tsession) return { false, "refused:unknown-name", "No such character online on this map" };
            if (tsession->IsLive()) GmReply(tsession, "You were disconnected by a GM");
            printf("[NETCLOSE] session %u reason=gm-kick\n", tsession->sessionId);
            HandleLogout(tsession, nullptr, 0);  // normal logout: final save, lease release, disconnect
            return { true, "ok", "Kicked " + tname };
        }
        case gm::Cmd::Announce:
        {
            const char* rest = text + 1 + strlen(info->name);
            while (*rest == ' ') rest++;
            const std::string body(rest);
            if (body.empty()) return usage();
            if (body.size() > gm::kMaxAnnounceBytes) return { false, "refused:too-long", "Announcement too long (max " + std::to_string(gm::kMaxAnnounceBytes) + " bytes)" };
            if (!gm::ValidAnnounceText(body)) return { false, "refused:invalid-text", "Announcement must be valid UTF-8 text without control characters" };
            S2C_ChatMessage msg{};
            msg.channel = (uint8_t)::ChatChannel::System;
            msg.senderId = 0;
            mmo::platform::CopyStr(msg.senderName, gm::kAnnounceSender);
            mmo::platform::CopyStr(msg.message, body.c_str());
            BroadcastPacket(PacketType::S2C_ChatMessage, &msg, sizeof(msg));
            return { true, "ok", "Announced (" + std::to_string(body.size()) + " bytes)" };
        }
        }
        return { false, "refused:unknown", "Unknown command (try /help)" };
    }

    void HandleChat(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        C2S_Chat* chat = (C2S_Chat*)data;
        auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        if (!player) return;

        // GM commands: any '/' message, on any channel, is a command attempt and is NEVER relayed to anyone.
        if (chat->message[0] == '/')
        {
            char text[sizeof(chat->message) + 1];
            memcpy(text, chat->message, sizeof(chat->message));
            text[sizeof(chat->message)] = '\0';
            HandleGmCommand(session, *player, text);
            return;
        }

        // Fail-closed: the legacy C2S_Chat carries only ChatChannel::Normal. Guild has C2S_GuildChat / Social scope 2,
        // Whisper has Social scope 1, Party has no membership source yet, and System is server-originated only. Any
        // other channel byte is refused instead of being broadcast map-wide (a party/whisper leak or a spoofed System).
        if (chat->channel == (uint8_t)::ChatChannel::Party)
        {
            SendPartyChat(session, *player, *chat);
            return;
        }
        if (chat->channel != (uint8_t)::ChatChannel::Normal)
        {
            SendError(session, 403, "Chat channel not available");
            return;
        }

        if (verbose) printf("[CHAT] %s (session %u): %s\n", player->name, session->sessionId, chat->message);

        S2C_ChatMessage msg{};
        msg.channel = chat->channel;
        msg.senderId = session->sessionId;
        mmo::platform::CopyStr(msg.senderName, player->name);
        mmo::platform::CopyStr(msg.message, chat->message);

        if (chatScope == Options::ChatScope::Aoi && chat->channel == (uint8_t)::ChatChannel::Normal)
        {
            // Sender (echo, as the legacy broadcast does) + its AOI observers on this map.
            // Only ChatChannel::Normal is AOI-scoped; Guild/Party/Whisper/System keep the routing below. The S2C
            // channel value is the client's, unchanged.
            SendToSubjectAndObservers(session->sessionId, PacketType::S2C_ChatMessage, &msg, sizeof(msg),
                PacketType::C2S_Heartbeat, nullptr, 0, true);
            return;
        }
        BroadcastPacket(PacketType::S2C_ChatMessage, &msg, sizeof(msg), 0, true);
    }


    void PruneLocalLootGates(uint64_t now)
    {
        while (!localLootGateOrder.empty() &&
               (localLootGateOrder.size() > kMaxLocalLootGates || now >= localLootGateOrder.front().second + (uint64_t)lootPublicMs))
        {
            const auto [id, openMs] = localLootGateOrder.front();
            localLootGateOrder.pop_front();
            const auto it = localLootGates.find(id);
            if (it != localLootGates.end() && it->second.openMs == openMs) localLootGates.erase(it);
        }
    }

    void RememberLocalLootGate(uint64_t entityId, int64_t owner, const std::vector<int64_t>& eligible, uint64_t now)
    {
        PruneLocalLootGates(now);
        localLootGates[entityId] = LocalLootGate{ owner, eligible, now };  // a retried kill restamps: later = safer
        localLootGateOrder.emplace_back(entityId, now);
        PruneLocalLootGates(now);
    }

    // True: the store's LootAllows would certainly refuse `picker` now (see LocalLootGate). False: unknown or allowed.
    bool LocalLootRefuses(uint64_t entityId, int64_t picker, uint64_t now)
    {
        PruneLocalLootGates(now);
        const auto it = localLootGates.find(entityId);
        if (it == localLootGates.end()) return false;
        const LocalLootGate& g = it->second;
        if (picker == g.owner || now >= g.openMs + (uint64_t)lootPublicMs) return false;
        const bool eligible = std::find(g.eligible.begin(), g.eligible.end(), picker) != g.eligible.end();
        return !(eligible && now >= g.openMs + (uint64_t)lootOwnerMs);
    }

    void HandlePickupItem(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        const uint32_t wire = ((const C2S_PickupItem*)data)->itemEntityId;
        TryPickup(session, wire);
        if (worldLedger && !worldLedger->PickupPending(wire)) SettlePickupWaiters(wire, false);  // slot free: never strand waiters
    }

    // Answers or starts the requests waiting for `wire` once its in-flight pickup is resolved (no longer pending).
    // taken: the item is gone (committed pickup / already taken) -> every waiter gets 409 "Item already taken".
    // Otherwise the waiters are started in FIFO order until one occupies the slot again (the rest keep waiting).
    void SettlePickupWaiters(uint32_t wire, bool taken)
    {
        auto it = pickupWaiters.find(wire);
        if (it == pickupWaiters.end()) return;
        auto& net = NetworkManager::GetInstance();
        if (pickupsStopping)
        {
            const std::deque<uint32_t> q = std::move(it->second);
            pickupWaiters.erase(it);
            for (const uint32_t sid : q)
                if (auto s = net.GetSession(sid)) SendError(s, 503, "Server shutting down");
            return;
        }
        if (taken || !groundItems.Find(wire))
        {
            const std::deque<uint32_t> q = std::move(it->second);
            pickupWaiters.erase(it);
            for (const uint32_t sid : q)
                if (auto s = net.GetSession(sid)) SendError(s, 409, "Item already taken");
            return;
        }
        while (worldLedger && !worldLedger->PickupPending(wire))
        {
            it = pickupWaiters.find(wire);
            if (it == pickupWaiters.end()) return;
            if (it->second.empty()) { pickupWaiters.erase(it); return; }
            const uint32_t sid = it->second.front();
            it->second.pop_front();
            if (auto s = net.GetSession(sid)) TryPickup(s, wire);
        }
        it = pickupWaiters.find(wire);
        if (it != pickupWaiters.end() && it->second.empty()) pickupWaiters.erase(it);
    }

    void DropPickupWaiter(uint32_t sid)
    {
        for (auto it = pickupWaiters.begin(); it != pickupWaiters.end();)
        {
            auto& q = it->second;
            q.erase(std::remove(q.begin(), q.end(), sid), q.end());
            it = q.empty() ? pickupWaiters.erase(it) : std::next(it);
        }
    }

    // A pickup the client may legitimately send but that changes nothing is ignored without a reply (protocol:
    // stale/far item). Log the reason, capped per process so a spamming client cannot flood the log.
    uint32_t pickupIgnoredLogged = 0;
    void NotePickupIgnored(uint32_t sid, uint32_t wire, const char* why, float px = 0, float py = 0, float ix = 0, float iy = 0)
    {
        if (pickupIgnoredLogged >= 64) return;
        if (++pickupIgnoredLogged == 64) printf("[WORLD] pickup-ignored log cap reached\n");
        printf("[WORLD] pickup of wire %u by session %u ignored: %s (player %.2f,%.2f item %.2f,%.2f)\n", wire, sid, why, px,
            py, ix, iy);
    }

    void TryPickup(const std::shared_ptr<NetworkSession>& session, uint32_t itemWire)
    {
        C2S_PickupItem pickupStorage{};
        pickupStorage.itemEntityId = itemWire;
        const C2S_PickupItem* pickup = &pickupStorage;
        if (pickupsStopping)
        {
            SendError(session, 503, "Server shutting down");
            return;
        }
        auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        if (!player || player->isInDungeon || !player->characterCreated || player->characterDbId == 0)
            return NotePickupIgnored(session->sessionId, itemWire, "no in-world character");
        if (Refused(*player, mmo::core::vitals::GatedAction::PickupItem))
            return NotePickupIgnored(session->sessionId, itemWire, "vitals gate");

        const auto* drop = groundItems.Find(pickup->itemEntityId);
        ItemData itemData;
        if (!drop || !ItemDatabase::GetInstance().GetItemData(drop->itemId, itemData))
            return NotePickupIgnored(session->sessionId, itemWire, "no such ground item");
        const auto* meta = worldItems.Find(pickup->itemEntityId);
        if (!meta || !worldSvc || worldFailStop)
            return NotePickupIgnored(session->sessionId, itemWire, "no world authority for item");
        if (!groundItems.InReach(pickup->itemEntityId, player->x, player->y, player->hp, ATTACK_RANGE, mmo::platform::NowMs()))
        {
            NotePickupIgnored(session->sessionId, itemWire, "out of reach/expired", player->x, player->y, drop->x, drop->y);
            return;
        }
        // Loot window first: an ineligible picker is refused here and never occupies the in-flight slot.
        if (LocalLootRefuses(meta->entityId, player->characterDbId, mmo::platform::NowMs()))
        {
            printf("[WORLD] pickup of item %llu refused locally: loot window\n", (unsigned long long)meta->entityId);
            SendError(session, 409, kNotYourLootMessage);
            return;
        }
        if (RefuseIfWorldGrantBusy(session, *player)) return;  // one world grant per character at a time
        if (worldLedger->PickupPending(pickup->itemEntityId))
        {
            // Another request holds the item's single in-flight slot: wait for its outcome (never dropped).
            auto& q = pickupWaiters[pickup->itemEntityId];
            if (std::find(q.begin(), q.end(), session->sessionId) != q.end()) return;  // already waiting: one answer
            if (q.size() >= pickupWaiterCap)
            {
                SendError(session, 409, "Item is already being picked up");  // queue full: explicit busy
                return;
            }
            q.push_back(session->sessionId);
            pickupWaitsTotal++;
            return;
        }
        if (!HasRoomFor(*player, drop->itemId))
        {
            SendError(session, 409, "Inventory full");
            return;
        }
        // Per-character ordering: saves durable, no other grant in flight, valid character lease (ActorFence).
        mmo::store::ActorFence fence;
        if (GateGrant(player->characterDbId, session->sessionId, 0, 1, false) != mmo::core::world::GrantGate::Post ||
            !ActorFenceOf(*player, fence))
        {
            SendError(session, 409, "Busy: try again");
            return;
        }
        // The DB decides: CAS on the ground item + inventory insert in one transaction. Nothing changes here yet.
        mmo::core::world::PendingPickup p;
        p.request = worldLedger->NextRequest();
        p.itemWire = pickup->itemEntityId;
        p.entityId = meta->entityId;
        p.generation = meta->generation;
        p.characterId = player->characterDbId;
        p.session = session->sessionId;
        p.itemId = (int32_t)drop->itemId;
        p.leaseEpoch = fence.epoch;
        p.expectedDataVersion = fence.expectedDataVersion;
        mmo::store::PickupRequest req;
        req.actor = fence;
        req.request = p.request;
        req.entityId = p.entityId;
        req.generation = p.generation;
        req.characterId = p.characterId;
        req.maxSlots = MAX_INVENTORY_SLOTS;
        req.eventPayload = "pickup item=" + std::to_string(p.entityId) + " by=" + std::to_string(p.characterId);
        if (!worldLedger->BeginPickup(p)) return;
        if (!worldSvc->PostPickup(p.itemWire, std::move(req)))
        {
            mmo::core::world::PendingPickup undo;
            worldLedger->TakePickup(p.request, undo);
            worldLedger->ResolvePickup(p.itemWire);
            SendError(session, 503, "Server busy");
            return;
        }
        worldGrantsInFlight[p.characterId]++;
    }

    void SendInventorySlot(std::shared_ptr<NetworkSession> session, const PlayerEntity& player, int slot)
    {
        if (slot < 0 || slot >= MAX_INVENTORY_SLOTS) return;
        S2C_InventoryUpdate update{};
        update.slotIndex = slot;
        update.itemId = player.inventory[slot].itemId;
        update.quantity = player.inventory[slot].quantity;
        ItemData itemData;
        if (update.itemId != 0 && LookupItemInfo(update.itemId, itemData))
        {
            mmo::platform::CopyStr(update.itemName, itemData.name);
            update.rarity = itemData.rarity;
            update.itemType = itemData.type;
        }
        SendPacket(session, PacketType::S2C_InventoryUpdate, &update, sizeof(update));
    }

    // Despawn: hidden locally at once; the DB tombstone is written by ONE batched ExpireGroundItems request through
    // the world worker (never blocks the tick). Io -> the item stays hidden and the same batch (same RequestId) is
    // posted again later; a pending pickup of the item is ordered before the expiry by the worker queue (whichever
    // commits first wins; the expiry records a taken item as a no-op).
    void ExpireGroundItems(uint64_t now)
    {
        for (const uint32_t entityId : groundItems.Expire(now))
        {
            if (const auto* wi = worldItems.Find(entityId)) QueueWorldExpiry({ wi->entityId, wi->generation });
            ForgetWorldItem(entityId);
            // Existing clients already remove a ground entity on ItemPickup.
            // playerId == 0 means expiry, with no inventory awarded.
            SendItemGone(entityId, 0);
        }
        PumpWorldExpiry(now);
    }

    // Every despawn record reaches the batcher or the authority fail-stops (backlog cap): never silently dropped.
    void QueueWorldExpiry(const mmo::store::ItemKey& k)
    {
        if (worldExpiry.Add(k)) return;
        printf("[WORLD] expiry backlog full (%zu records): item %llu gen %llu not queued\n", worldExpiry.Backlog(),
            (unsigned long long)k.entityId, (unsigned long long)k.generation);
        FailStopWorld("ground item expiry backlog overflow");
    }

    void PumpWorldExpiry(uint64_t now)
    {
        if (!worldSvc || worldFailStop || !worldLedger) return;
        mmo::store::RequestId id;
        std::vector<mmo::store::ItemKey> items;
        if (!worldExpiry.Next(worldSvc->LeaseUsableNow(), now, [this] { return worldLedger->NextRequest(); }, id, items)) return;
        if (worldSvc->PostExpire(0, id, std::move(items))) worldExpiry.Posted();
        else worldExpiry.PostFailed(now);  // world queue full: same batch later
    }

    void OnExpireReply(const mmo::core::WorldService::Reply& rep)
    {
        namespace w = mmo::core::world;
        const size_t n = worldExpiry.Batch().size();
        switch (worldExpiry.OnReply(rep.request, rep.error, mmo::platform::NowMs()))
        {
        case w::ExpireAction::Done:
            if (verbose) printf("[WORLD] %zu ground item(s) expired in the DB, seq=%llu\n", n, (unsigned long long)rep.seq);
            break;
        case w::ExpireAction::Retry:
            printf("[WORLD] expiry of %zu ground item(s) outcome unknown (Io): retrying with the same request\n", n);
            break;
        case w::ExpireAction::Dropped:
            printf("[WORLD] expiry of %zu ground item(s) refused: %s\n", n, mmo::store::ToString(rep.error));
            break;
        case w::ExpireAction::FailStop:
            FailStopWorld(mmo::store::ToString(rep.error));
            break;
        case w::ExpireAction::Stale:
            break;
        }
    }

    // Ground items near a client entering the world (its 3x3 cells, incl. items restored after a restart). Items
    // further away arrive by the ground-item AOI enter (SyncGroundItemViews) when the player walks near them.
    void SendGroundItems(const std::shared_ptr<NetworkSession>& session)
    {
        const PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        itemViews.erase(session->sessionId);  // fresh client state: nothing sent yet
        if (!p) return;
        std::vector<uint32_t> wires;
        itemAoi.ForEachNearPoint(p->x, p->y, 1, [&](mmo::core::EntityKey k) { wires.push_back(mmo::core::IdOf(k)); });
        std::sort(wires.begin(), wires.end());
        int count = 0;
        for (const uint32_t wire : wires)
            if (SendItemDropTo(session->sessionId, wire)) count++;
        ItemView& v = itemViews[session->sessionId];
        v.cell = itemAoi.CellOf(p->x, p->y);
        v.version = itemAoi.Version();
        if (verbose) printf("[NEARBY] Session %u: sending %d ground items\n", session->sessionId, count);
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
        // Hidden GM leader: strangers (non-GMs) see no online master session (treated as offline).
        if (GmHiddenFromViewer(session->sessionId, info.masterId)) info.masterId = 0;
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
        // A hidden GM is offline for non-GM guildmates: no "online" (action 0) upsert reaches them.
        if (action == 0 && GmHiddenFromViewer(toSession, memberSession)) return;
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
        if (RefuseIfWorldGrantBusy(session, *player)) return;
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
        // Invite-only policy (default OFF: the public join below is unchanged). ON: a normal player's join consumes
        // the matching live invite of this connection, rechecked like an accept, or is refused; no public bypass.
        if (guildInviteOnly && player->gmLevel == 0)
        {
            mmo::core::guildinv::Invite v;
            const auto took = guildInvites.TakeForGuild(player->characterDbId, CurrentGenerationOf(session->sessionId),
                join->guildId, GuildInviteNow(), v);
            if (took == mmo::core::guildinv::TakeResult::Expired) SendGuildInviteClosed(v, 2);
            if (took != mmo::core::guildinv::TakeResult::Ok)
            {
                SendError(session, 403, "This guild is invite-only: no live invite from it");
                return;
            }
            AcceptInviteAndJoin(session, *player, v);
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

    // Guild administration: the target session is resolved NOW to its durable character id; the DAL authorizes
    // the actor in-tx (fenced). One request per actor in flight (the wire has no request id): a second one is Busy.
    void PostGuildAdmin(std::shared_ptr<NetworkSession> session, uint32_t targetSession, bool transfer, uint8_t rank)
    {
        auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        if (!player || player->characterDbId == 0) return;
        // Checked BEFORE the per-session request guard: the actor's own in-flight admin request also marks its session
        // busy, and the second request must be answered Busy, not dropped without a reply.
        if (guildAdminInflight.Busy(player->characterDbId))
        {
            SendError(session, 409, "Busy: a guild change is in progress, try again");
            return;
        }
        if (busySessions.count(session->sessionId)) return;
        const mmo::core::GuildAdminTarget pre = mmo::core::PrecheckGuildAdmin(*player, targetSession, transfer, rank);
        if (pre.check != mmo::core::GuildAdminCheck::Ok)
        {
            SendError(session, 409, mmo::core::GuildAdminCheckMessage(pre.check));
            return;
        }
        guildAdminInflight.TryBegin(player->characterDbId);
        mmo::persist::Ticket t = TrackRequest(session);
        const bool posted = transfer
            ? persistence->PostGuildTransferLeader(t, pre.guildId, player->characterDbId, pre.targetCharacter)
            : persistence->PostGuildSetRank(t, pre.guildId, player->characterDbId, pre.targetCharacter,
                  rank == 1 ? mmo::persist::GuildRank::Officer : mmo::persist::GuildRank::Member);
        if (!posted)
        {
            UntrackRequest(t);
            guildAdminInflight.End(player->characterDbId);
            SendError(session, 503, "Server busy, try again");
        }
    }

    // Guild kick: same serialization as PostGuildAdmin (shares guildAdminInflight: one admin request per actor).
    void HandleGuildKick(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        C2S_GuildKick req;
        std::memcpy(&req, data, sizeof(req));  // size validated by InspectClientPacket
        auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        if (!player || player->characterDbId == 0) return;
        if (guildAdminInflight.Busy(player->characterDbId))
        {
            SendError(session, 409, "Busy: a guild change is in progress, try again");
            return;
        }
        if (busySessions.count(session->sessionId)) return;
        const mmo::core::GuildKickTarget pre = mmo::core::PrecheckGuildKick(*player, req.targetId);
        if (pre.check != mmo::core::GuildKickCheck::Ok)
        {
            SendError(session, 409, mmo::core::GuildKickCheckMessage(pre.check));
            return;
        }
        guildAdminInflight.TryBegin(player->characterDbId);
        mmo::persist::Ticket t = TrackRequest(session);
        if (!persistence->PostGuildKick(t, pre.guildId, player->characterDbId, pre.targetCharacter))
        {
            UntrackRequest(t);
            guildAdminInflight.End(player->characterDbId);
            SendError(session, 503, "Server busy, try again");
        }
    }

    // ---------------- Guild invitation v1 (contract: build-reports/guild-invite-wire-20261223/DESIGN.md) ----------------
    // Tick-owned state. guildCaps: connections that sent an accepted C2S53 version 1 in their current generation;
    // Notify / Closed reach only those. guildInvites: the pending-invite book (GuildInviteBook.h).
    struct GuildCap { std::weak_ptr<NetworkSession> session; uint64_t generation = 0; int64_t character = 0; };
    std::unordered_map<uint32_t, GuildCap> guildCaps;
    mmo::core::guildinv::GuildInviteBook guildInvites;
    bool guildInviteOnly = false;        // Options::guildInviteOnly, set once by Initialize
    int64_t guildInviteClockSkewMs = 0;  // tests only move the monotonic clock forward; always 0 in production
    struct GuildInviteStats { uint64_t ready = 0, unavailable = 0, offered = 0, refreshed = 0, refused = 0, accepted = 0,
        declined = 0, expired = 0, invalidated = 0, offline = 0; } guildInviteStats;

    int64_t GuildInviteNow() const { return (int64_t)mmo::platform::NowMs() + guildInviteClockSkewMs; }
    uint64_t CurrentGenerationOf(uint32_t sid) const
    {
        auto it = sessionGenerations.find(sid);
        return it == sessionGenerations.end() ? 0 : it->second;
    }

    // Ready = accepted cap v1 on THIS connection instance, same generation, live, current and entered as `character`.
    bool GuildInviteReady(uint32_t sid, int64_t character) const
    {
        auto it = guildCaps.find(sid);
        if (it == guildCaps.end() || character <= 0) return false;
        auto s = it->second.session.lock();
        auto cur = NetworkManager::GetInstance().GetSession(sid);
        const PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(sid);
        return s && cur && cur.get() == s.get() && s->IsLive() && it->second.generation != 0 &&
               it->second.generation == CurrentGenerationOf(sid) && it->second.character == character &&
               p && p->characterCreated && p->characterDbId == character;
    }

    GuildInviteWire::Context GuildInviteContext(uint32_t sid, int64_t character) const
    {
        GuildInviteWire::Context c;
        const bool ready = GuildInviteReady(sid, character);
        c.negotiatedVersion = ready ? GuildInviteWire::Version : 0;
        c.current = c.live = c.entered = ready;
        return c;
    }

    // C2S53 {version:u16}. Version 1 on an entered connection: Ready (1, 60000, 5) and the capability is recorded
    // (repeated: Ready again, nothing reset, the pending incoming invite re-sent). Anything else: the explicit
    // Unavailable Ready (all zero) and no state of this connection changes.
    void HandleGuildCapabilities(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        uint16_t version = 0;
        const bool decoded = GuildInviteWire::DecodeCapabilities(data, size, version);
        const PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        const auto cur = NetworkManager::GetInstance().GetSession(session->sessionId);
        const bool current = cur && cur.get() == session.get() && session->IsLive();
        const bool entered = p && p->characterCreated && p->characterDbId > 0;
        const uint64_t gen = CurrentGenerationOf(session->sessionId);
        GuildInviteWire::Ready ready{};
        if (decoded && version == GuildInviteWire::Version && current && entered && gen != 0)
        {
            auto& cap = guildCaps[session->sessionId];
            if (cap.session.lock().get() != session.get() || cap.generation != gen || cap.character != p->characterDbId)
            {
                cap.session = session;
                cap.generation = gen;
                cap.character = p->characterDbId;
            }
            ready = { GuildInviteWire::Version, GuildInviteWire::MaxTtlMs, (uint8_t)mmo::core::guildinv::kMaxOutgoing };
            guildInviteStats.ready++;
        }
        else
            guildInviteStats.unavailable++;
        std::array<uint8_t, 7> body{};
        if (!GuildInviteWire::EncodeReady(ready, body)) return;
        SendPacket(session, PacketType::S2C_GuildReady, body.data(), body.size());
        if (ready.version)
            if (const auto* v = guildInvites.IncomingFor(p->characterDbId))
                if (v->targetSid == session->sessionId) SendGuildInviteNotify(*v);
    }

    // S2C1057 to the bound target. False when it could not be encoded (e.g. a name that is not valid UTF-8).
    bool SendGuildInviteNotify(const mmo::core::guildinv::Invite& v)
    {
        const int64_t now = GuildInviteNow();
        if (now >= v.expiresAtMs) return false;
        Guild* g = GuildManager::GetInstance().GetGuild(v.guild);
        const PlayerEntity* inviter = PlayerManager::GetInstance().GetPlayer(v.inviterSid);
        auto sess = NetworkManager::GetInstance().GetSession(v.targetSid);
        if (!g || !inviter || !sess) return false;
        GuildInviteWire::Notify n;
        n.inviteId = v.id;
        n.guildId = v.guild;
        n.inviterAlias = v.inviterSid;
        n.ttlMs = (uint32_t)(std::min)(v.expiresAtMs - now, (int64_t)GuildInviteWire::MaxTtlMs);
        auto copy = [](std::array<char, 32>& dst, const char* src) {  // NUL-terminated + zero padding; never truncates
            dst.fill(0);
            const size_t n = src ? strnlen(src, dst.size()) : 0;
            if (n < dst.size()) std::memcpy(dst.data(), src, n);  // n == 32: left empty, the codec refuses it
        };
        copy(n.guildName, g->name);
        copy(n.inviterName, inviter->name);
        std::array<uint8_t, 80> body{};
        if (!GuildInviteWire::EncodeNotify(GuildInviteContext(v.targetSid, v.target), n, body)) return false;
        SendPacket(sess, PacketType::S2C_GuildInviteNotify, body.data(), body.size());
        return true;
    }

    // S2C1058 to each side whose bound connection is still ready (cap-gated by the codec Context).
    void SendGuildInviteClosed(const mmo::core::guildinv::Invite& v, uint8_t reason, bool toInviter = true, bool toTarget = true)
    {
        switch (reason) {
        case 0: guildInviteStats.accepted++; break;
        case 1: guildInviteStats.declined++; break;
        case 2: guildInviteStats.expired++; break;
        case 3: guildInviteStats.invalidated++; break;
        default: guildInviteStats.offline++; break;
        }
        const GuildInviteWire::Closed c{ v.id, reason };
        auto send = [&](uint32_t sid, int64_t character, uint64_t gen) {
            if (!sid || CurrentGenerationOf(sid) != gen) return;
            std::array<uint8_t, 5> body{};
            if (!GuildInviteWire::EncodeClosed(GuildInviteContext(sid, character), c, body)) return;
            if (auto sess = NetworkManager::GetInstance().GetSession(sid))
                SendPacket(sess, PacketType::S2C_GuildInviteClosed, body.data(), body.size());
        };
        if (toInviter) send(v.inviterSid, v.inviter, v.inviterGen);
        if (toTarget) send(v.targetSid, v.target, v.targetGen);
    }

    // C2S_GuildInvite {targetId = online session alias}. Both ends must be ready; refusals use S2C_Error.
    void HandleGuildInvite(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        C2S_GuildInvite req;
        if (size != sizeof(req)) return;
        std::memcpy(&req, data, sizeof(req));
        auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        if (!player || player->characterDbId <= 0 || busySessions.count(session->sessionId)) return;
        const PlayerEntity* target = PlayerManager::GetInstance().GetPlayer(req.targetId);
        const bool actorReady = GuildInviteReady(session->sessionId, player->characterDbId);
        const bool targetReady = target && GuildInviteReady(req.targetId, target->characterDbId);
        const mmo::core::GuildInviteCheck pre = mmo::core::PrecheckGuildInvite(*player, req.targetId, actorReady, targetReady);
        if (pre != mmo::core::GuildInviteCheck::Ok)
        {
            guildInviteStats.refused++;
            SendError(session, 409, mmo::core::GuildInviteCheckMessage(pre));
            return;
        }
        mmo::core::guildinv::Invite v;
        std::vector<mmo::core::guildinv::Invite> replaced;
        const auto r = guildInvites.Offer(target->characterDbId, CurrentGenerationOf(req.targetId), req.targetId,
            player->characterDbId, CurrentGenerationOf(session->sessionId), session->sessionId, player->guildId,
            GuildInviteNow(), v, &replaced);
        for (const auto& old : replaced) SendGuildInviteClosed(old, 2);
        using OR = mmo::core::guildinv::OfferResult;
        if (r != OR::Created && r != OR::Refreshed)
        {
            guildInviteStats.refused++;
            SendError(session, 409,
                r == OR::TargetBusy ? "Target already has a pending guild invite" :
                r == OR::InviterLimit ? "Too many pending guild invites" :
                r == OR::Exhausted ? "Guild invites are unavailable, try again later" : "Invalid guild invite");
            return;
        }
        if (!SendGuildInviteNotify(v))
        {
            guildInvites.RemoveIf([&](const mmo::core::guildinv::Invite& x) { return x.id == v.id; });
            guildInviteStats.refused++;
            SendError(session, 409, "Guild invite could not be delivered");
            return;
        }
        if (r == OR::Created) guildInviteStats.offered++; else guildInviteStats.refreshed++;
    }

    // Accept path shared by C2S54 accept and the invite-only C2S_GuildJoin: the invite is already taken (consumed).
    // Rechecks on the cache, then the durable fenced join (PostGuildJoin with the inviter -> JoinGuildViaInvite: in-tx
    // inviter rank + capacity + membership). Returns true when the join was posted; Closed is sent on the reply.
    bool AcceptInviteAndJoin(const std::shared_ptr<NetworkSession>& session, PlayerEntity& player, const mmo::core::guildinv::Invite& v)
    {
        const bool binding = v.targetSid == session->sessionId && v.targetGen == CurrentGenerationOf(session->sessionId) &&
                             v.target == player.characterDbId;
        const mmo::core::GuildAcceptCheck chk = mmo::core::RecheckGuildInviteAccept(v, &player, binding);
        if (chk != mmo::core::GuildAcceptCheck::Ok)
        {
            SendGuildInviteClosed(v, 3);
            SendError(session, 409, mmo::core::GuildAcceptCheckMessage(chk));
            return false;
        }
        mmo::persist::Ticket t = TrackRequest(session);
        // R-31: JoinGuildViaInvite rechecks the inviter's rank, the capacity and the target inside the join transaction.
        if (!persistence->PostGuildJoin(t, v.guild, player.characterDbId, MAX_GUILD_MEMBERS, v.inviter))
        {
            UntrackRequest(t);
            SendGuildInviteClosed(v, 3);
            SendError(session, 503, "Server busy, try again");
            return false;
        }
#ifndef MMO_R31_MUTANT_EARLY_CLOSED0
        inviteJoinsInflight[t] = v;  // Closed 0 / 3 after the durable answer (OnGuildReply)
#else
        SendGuildInviteClosed(v, 0);
#endif
        return true;
    }

    // C2S54 {inviteId, accept}. Only the bound target (character + generation) consumes its own invite; a foreign or
    // late id is refused and consumes nothing.
    void HandleGuildInviteReply(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        GuildInviteWire::Reply r;
        if (!GuildInviteWire::DecodeReply(data, size, r)) return;
        auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        if (!player || player->characterDbId <= 0 || busySessions.count(session->sessionId)) return;
        if (!GuildInviteReady(session->sessionId, player->characterDbId)) return;  // uncapped: the feature does not exist
        mmo::core::guildinv::Invite v;
        using TR = mmo::core::guildinv::TakeResult;
        const TR took = guildInvites.Take(r.inviteId, player->characterDbId, CurrentGenerationOf(session->sessionId), GuildInviteNow(), v);
        if (took == TR::Expired)
        {
            SendGuildInviteClosed(v, 2);
            SendError(session, 410, "Guild invite expired");
            return;
        }
        if (took != TR::Ok)
        {
            SendError(session, 404, "Guild invite not found");
            return;
        }
        if (!r.accept)
        {
            SendGuildInviteClosed(v, 1);
            return;
        }
        AcceptInviteAndJoin(session, *player, v);
    }

    // SimulationTick: monotonic expiry -> Closed reason 2 to both sides.
    void GuildInviteExpireTick(int64_t nowMs)
    {
        if (guildInvites.Size() == 0) return;
        for (const auto& v : guildInvites.RemoveExpired(nowMs)) SendGuildInviteClosed(v, 2);
    }

    // After any guild membership / rank change: drops invites whose guild, inviter permission or guildless bound
    // target no longer hold (disband, leave, demotion, kick, target joined elsewhere) -> Closed reason 3.
    void RevalidateGuildInvites()
    {
        if (guildInvites.Size() == 0) return;
        for (const auto& v : guildInvites.RemoveIf([&](const mmo::core::guildinv::Invite& x) {
                 return !mmo::core::GuildInviteStillValid(x) || CurrentGenerationOf(x.targetSid) != x.targetGen ||
                        CurrentGenerationOf(x.inviterSid) != x.inviterGen; }))
            SendGuildInviteClosed(v, 3);
    }

    // Disconnect / replacement of this connection: its capability and every invite its character sent or holds go;
    // the other side (if still ready) gets reason 4.
    void GuildInviteSessionEnded(const std::shared_ptr<NetworkSession>& session, const PlayerEntity* player)
    {
        if (auto it = guildCaps.find(session->sessionId);
            it != guildCaps.end() && (it->second.session.expired() || it->second.session.lock().get() == session.get()))
            guildCaps.erase(it);
        if (!player || player->characterDbId <= 0) return;
        const int64_t c = player->characterDbId;
        const uint32_t sid = session->sessionId;
        for (const auto& v : guildInvites.RemoveIf([&](const mmo::core::guildinv::Invite& x) {
                 return (x.inviter == c && x.inviterSid == sid) || (x.target == c && x.targetSid == sid); }))
            SendGuildInviteClosed(v, 4, v.inviter != c, v.target != c);
    }

    void HandleGuildSetRank(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        C2S_GuildSetRank req;
        std::memcpy(&req, data, sizeof(req));  // size validated by InspectClientPacket
        PostGuildAdmin(session, req.memberId, false, req.rank);
    }

    void HandleGuildTransferLeader(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        C2S_GuildTransferLeader req;
        std::memcpy(&req, data, sizeof(req));
        PostGuildAdmin(session, req.newLeaderId, true, 0);
    }

    // Guild replies update the cache even when the requesting session is gone (the DB already changed).
    void OnGuildReply(const mmo::persist::Reply& rep, const std::shared_ptr<NetworkSession>& session)
    {
        // Guild invite v1: whatever this reply changed (disband, leave, demotion, kick, a target that joined), every
        // pending invite is rechecked against the updated cache on every return path (Closed reason 3).
        struct InviteRevalidate { GameServer* g; ~InviteRevalidate() { g->RevalidateGuildInvites(); } } inviteRevalidate{ this };
        using K = mmo::persist::Reply::Kind;
        const uint32_t guildId = (uint32_t)rep.guildId;
        // R-31: an invite accept's durable answer. Committed -> Closed 0; refused or unknown outcome -> Closed 3, then
        // the error below. Closed goes out before any other reply message for this join.
        bool inviteJoin = false;
        if (rep.kind == K::GuildJoin)
        {
            auto iit = inviteJoinsInflight.find(rep.ticket);
            if (iit != inviteJoinsInflight.end())
            {
                inviteJoin = true;
                SendGuildInviteClosed(iit->second, rep.error == mmo::persist::Error::Ok ? 0 : 3);
                inviteJoinsInflight.erase(iit);
            }
        }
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
        const bool admin = rep.kind == K::GuildSetRank || rep.kind == K::GuildTransferLeader || rep.kind == K::GuildKick;
        if (rep.error != mmo::persist::Error::Ok && admin)
        {
            if (plan.applyGuild) SyncGuild(guildId, rep.guildExists, rep.guild);  // resync cache with the DB
            if (session && !mmo::core::IsLeaseLoss(rep.error))  // lease loss: 410 + disconnect via OnCharacterLeaseLost
                SendError(session, 409, rep.kind == K::GuildKick ? mmo::core::GuildKickErrorMessage(rep.error)
                                                                 : mmo::core::GuildAdminErrorMessage(rep.error));
            return;
        }
        if (rep.error != mmo::persist::Error::Ok)
        {
            if (plan.applyGuild) SyncGuild(guildId, rep.guildExists, rep.guild);  // resync cache with the DB
            if (session)
                SendError(session, 409,
                    (inviteJoin && (rep.error == mmo::persist::Error::NotAuthorized ||
                                    rep.error == mmo::persist::Error::NotInGuild)) ? "The inviter can no longer invite to that guild" :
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
            else if (rep.kind == K::GuildKick)
            {
                // A committed kick is definitive for the target: drop its binding (chat) and tell it now.
                GuildManager::GetInstance().DetachCharacter(rep.target, 0);
                uint32_t sid = 0;
                if (PlayerEntity* p = FindOnlineCharacter(rep.target, sid))
                    if (p->guildId == guildId) { p->guildId = 0; SendGuildCleared(sid); }
            }
            if (session)SendError(session, 503, "Server error, resynchronizing character");
            return;
        }
        // Kick: the target's session and name are read BEFORE the sync drops it from the cached guild.
        uint32_t kickedSession = 0;
        std::string kickedName;
        if (rep.kind == K::GuildKick)
        {
            kickedSession = OnlineSessionOf(rep.target);
            if (Guild* g = GuildManager::GetInstance().GetGuild(guildId))
                for (auto& m : g->members)
                    if (m.characterDbId == rep.target) kickedName = m.name;
            if (kickedName.empty())
                if (auto* p = PlayerManager::GetInstance().GetPlayer(kickedSession)) kickedName = p->name;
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
        case K::GuildKick:
            // Removal reuses S2C_GuildMemberUpdate action 1 (the same "member removed" a leave sends); the kicked
            // player (if online) also gets the guild cleared. The DB row is already gone and the sync above dropped
            // it from the cache and reset its player->guildId.
            printf("[GUILD] %u: character %lld kicked character %lld\n", guildId, (long long)rep.character.id, (long long)rep.target);
            for (uint32_t sid : before)
                SendGuildMemberUpdate(sid, guildId, 1, kickedSession, kickedName.c_str(), (uint8_t)GuildRank::Member);
            if (kickedSession) SendGuildCleared(kickedSession);
            break;
        case K::GuildSetRank:
        case K::GuildTransferLeader:
        {
            // Authoritative snapshot already synced: every online member gets GuildInfo (masterId may have moved)
            // plus upserts for the changed members (target; on transfer also the former leader).
            printf("[GUILD] %u: character %lld %s character %lld\n", guildId, (long long)rep.character.id,
                rep.kind == K::GuildTransferLeader ? "transferred leadership to" : "changed rank of", (long long)rep.target);
            Guild* guild = GuildManager::GetInstance().GetGuild(guildId);
            if (!guild) break;
            for (auto& to : guild->members)
            {
                if (!to.playerId) continue;
                if (auto sess = NetworkManager::GetInstance().GetSession(to.playerId)) SendGuildInfo(sess, guildId);
                for (auto& m : guild->members)
                    if (m.playerId && (m.characterDbId == rep.target ||
                                       (rep.kind == K::GuildTransferLeader && m.characterDbId == rep.character.id)))
                        SendGuildMemberUpdate(to.playerId, guildId, 0, m.playerId, m.name, (uint8_t)m.rank);
            }
            break;
        }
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

        S2C_GuildChat msg{};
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

    // ---------------- Reliable social delivery (MapSocialCore.h, optional IMapSocialBridge) ----------------
    // Game thread only. Legacy C2S_Chat / C2S_GuildChat are untouched and work with or without a bridge.
    std::shared_ptr<mmo::services::IMapSocialBridge> socialBridge;  // null: legacy chat only
    uint64_t socialWorld = 0;
    bool socialStopped = false;
    mmo::core::social::TokenCounter socialTokens;
    std::unordered_map<uint32_t, mmo::core::social::Session> socialSessions;  // sessionId -> entered-world state
    std::unordered_map<int64_t, uint32_t> socialByCharacter;                   // character -> sessionId
    mmo::core::social::NameCache socialNames;
    std::unordered_set<uint64_t> socialNameInflight;  // sender ids with a PostLookupCharacterNames in flight
    std::vector<uint64_t> socialNameWanted;           // sender ids to post at the end of this pass
    std::deque<mmo::services::MapSocialCompletion> socialCarry;  // drained, not yet handled (<= one Drain())
    struct SocialLookup
    {
        bool whisper = false;
        uint32_t sessionId = 0;
        uint64_t token = 0;
        int64_t character = 0;
        std::string text;               // whisper
        std::vector<uint64_t> senders;  // name lookup
    };
    std::unordered_map<mmo::persist::Ticket, SocialLookup> socialLookups;
    static constexpr size_t kSocialNameInflightMax = 1024;

public:
    // Game thread. The client build accepted by this connection's C2S_ClientHello (D-prep record; no reader yet).
    bool HasAcceptedHello(uint32_t sessionId) const
    {
        const auto it = helloStates.find(sessionId);
        return it != helloStates.end() && it->second.phase == HelloPhase::Accepted;
    }
    // 0 when the session has no accepted Hello.
    uint32_t AcceptedClientBuild(uint32_t sessionId) const
    {
        return HasAcceptedHello(sessionId) ? helloStates.find(sessionId)->second.acceptedClientBuild : 0;
    }
    // Policy build3 (2026-12-30): the PAYLOAD WIDTH decision only (wide Build2 1050/1051/1052 via Exp16Context). True for an
    // accepted build 2, or for an EXACT accepted DevelopmentFeaturesV1 tuple (protocol 1 / build 3 with the local
    // profile on). Never `build >= 2`. Party reward (C2S52 -> 1055 Ready, 1054 hint) stays gated on AcceptedClientBuild() == 2 alone.
    bool UsesBuild2PayloadWidths(uint32_t sessionId) const
    {
        if (!HasAcceptedHello(sessionId)) return false;
        const auto& hs = helloStates.find(sessionId)->second;
        if (hs.acceptedClientBuild == GameplayV2Wire::Build) return true;
#ifdef BUILD3_MUTANT_HELPER_IGNORES_DEV3
        return false;  // mutant: dev3 falls back to Build1 widths (tests must FAIL)
#else
        return DevelopmentFeatureProfile::SessionAccepted(devProfile, DevelopmentFeatureProfile::kClientBuild,
                                                          hs.acceptedProtocol, hs.acceptedClientBuild);
#endif
    }

public:
    // Game thread, before Initialize or between passes. world 0 disables the bridge (legacy chat only).
    void SetSocialBridge(std::shared_ptr<mmo::services::IMapSocialBridge> bridge, uint64_t world)
    {
        socialBridge = world != 0 ? std::move(bridge) : nullptr;
        socialWorld = socialBridge ? world : 0;
        socialStopped = false;
    }

private:
    bool SocialOn() const { return socialBridge != nullptr && !socialStopped; }

    bool SocialRegistrationHealthy() const
    {
        if (worldFailStop) return false;
        if (!registryHeartbeat) return true;  // standalone: no registration to lose
        const auto h = registryHeartbeat->GetHealth();
        return !h.failed && mmo::platform::NowMs() < h.deadlineMs;
    }

    // Local lease deadline of (character, epoch) in the platform::NowMs() domain; false if not usable now.
    bool SocialLeaseDeadline(int64_t character, uint64_t epoch, uint64_t& deadlineMs)
    {
        if (!persistence || !saves || epoch == 0 || characterLeases.IsLost(character) || saves->IsLeaseLost(character) ||
            characterLeases.EpochOf(character) != epoch)
            return false;
        mmo::persist::PersistenceService::LeaseDeadline d;
        if (!persistence->LeaseDeadlineOf(character, d) || d.epoch != epoch) return false;
        const uint64_t platformNow = mmo::platform::NowMs();
        const auto steadyNow = std::chrono::steady_clock::now();  // read after platformNow: conservative
        if (d.usableUntil <= steadyNow) return false;
        deadlineMs = platformNow + (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(d.usableUntil - steadyNow).count();
        return deadlineMs > platformNow;
    }

    // After EnterWorld (lease acquired): a new token; TrackRecipient when the bridge is on and the lease is usable.
    void BeginSocialSession(uint32_t sid, const PlayerEntity& player, uint64_t leaseEpoch)
    {
        EndSocialSession(sid);
        if (auto old = socialByCharacter.find(player.characterDbId); old != socialByCharacter.end())
            EndSocialSession(old->second);
        mmo::core::social::Session s;
        s.sessionId = sid;
        s.target.character = (uint64_t)player.characterDbId;
        s.target.leaseEpoch = leaseEpoch;
        s.target.sessionToken = socialTokens.Next();  // 0 = token space exhausted: never tracked (fail closed)
        uint64_t deadline = 0;
        if (s.target.sessionToken != 0 && SocialOn() && SocialLeaseDeadline(player.characterDbId, leaseEpoch, deadline))
        {
            s.target.usableUntilMs = deadline;
            s.tracked = socialBridge->TrackRecipient(s.target);
        }
        socialByCharacter[player.characterDbId] = sid;
        socialSessions[sid] = std::move(s);
    }

    // Logout / disconnect / lease loss: ForgetRecipient with THIS session's token (never a newer one's).
    void EndSocialSession(uint32_t sid)
    {
        auto it = socialSessions.find(sid);
        if (it == socialSessions.end()) return;
        const auto& t = it->second.target;
        if (it->second.tracked && SocialOn()) socialBridge->ForgetRecipient(t.character, t.sessionToken);
        auto c = socialByCharacter.find((int64_t)t.character);
        if (c != socialByCharacter.end() && c->second == sid) socialByCharacter.erase(c);
        socialSessions.erase(it);
    }

    void EndSocialForCharacter(int64_t character)
    {
        auto c = socialByCharacter.find(character);
        if (c != socialByCharacter.end()) EndSocialSession(c->second);
    }

    // Shutdown / fail-stop: forget every recipient, then stop the bridge (idempotent).
    void StopSocial()
    {
        if (!SocialOn()) return;
        for (auto& kv : socialSessions)
        {
            if (kv.second.tracked) socialBridge->ForgetRecipient(kv.second.target.character, kv.second.target.sessionToken);
            kv.second.tracked = false;
            kv.second.pendingName.clear();
        }
        socialBridge->Stop();
        socialStopped = true;
        socialCarry.clear();
        printf("[SOCIAL] bridge stopped\n");
    }

    // Lease renewals move the local deadline: refresh the worker's usableUntilMs (coalesced per character).
    void RefreshSocialTargets()
    {
        if (!SocialOn()) return;
        for (auto& kv : socialSessions)
        {
            auto& s = kv.second;
            if (!s.tracked) continue;
            uint64_t deadline = 0;
            if (!SocialLeaseDeadline((int64_t)s.target.character, s.target.leaseEpoch, deadline)) continue;
            if (deadline < s.target.usableUntilMs + 1000) continue;  // renewals move it by seconds; ignore jitter
            mmo::services::MapSocialTarget next = s.target;
            next.usableUntilMs = deadline;
            if (socialBridge->TrackRecipient(next)) s.target = next;
        }
    }

    // Every check of an offer, run when queued AND again right before network Send.
    mmo::core::social::Session* SocialRecipient(const mmo::services::MapSocialDeliveryEvent& e,
                                                std::shared_ptr<NetworkSession>& out)
    {
        if (!SocialOn() || !mmo::core::social::EventShapeOk(e, socialWorld)) return nullptr;
        auto c = socialByCharacter.find((int64_t)e.target.character);
        if (c == socialByCharacter.end()) return nullptr;
        auto it = socialSessions.find(c->second);
        if (it == socialSessions.end()) return nullptr;
        auto& s = it->second;
        if (!s.tracked || s.capability != mmo::core::social::Capability::V1 || s.target.character != e.target.character ||
            s.target.leaseEpoch != e.target.leaseEpoch || s.target.sessionToken != e.target.sessionToken)
            return nullptr;
        const PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(s.sessionId);
        if (!p || !p->characterCreated || (uint64_t)p->characterDbId != s.target.character) return nullptr;
        auto session = NetworkManager::GetInstance().GetSession(s.sessionId);
        if (!session || !session->IsLive()) return nullptr;
        uint64_t deadline = 0;
        if (!SocialLeaseDeadline(p->characterDbId, s.target.leaseEpoch, deadline) || mmo::platform::NowMs() >= deadline)
            return nullptr;
        if (!SocialRegistrationHealthy()) return nullptr;
        out = std::move(session);
        return &s;
    }

    void OfferSocialDelivery(const mmo::services::MapSocialDeliveryEvent& e, bool queueOnMiss)
    {
        std::shared_ptr<NetworkSession> session;
        mmo::core::social::Session* s = SocialRecipient(e, session);
        if (!s) return;  // stale / not deliverable: dropped (the bridge redelivers unacknowledged messages)
        const std::string* name = socialNames.Find(e.delivery.sender);
        if (!name)
        {
            if (!queueOnMiss || s->pendingName.size() >= mmo::core::social::kPendingPerSession) return;
            const uint64_t sender = e.delivery.sender;
            if (!socialNameInflight.count(sender))
            {
                if (socialNameInflight.size() >= kSocialNameInflightMax) return;
                socialNameInflight.insert(sender);
                socialNameWanted.push_back(sender);
            }
            s->pendingName.push_back(e);
            return;
        }
        S2C_SocialDelivery pkt{};
        if (!mmo::core::social::BuildDelivery(e.delivery, *name, pkt)) return;
        // Recheck immediately before Send (nothing above may have changed it, but the rule is explicit).
        session.reset();
        s = SocialRecipient(e, session);
        if (!s) return;
        SendPacket(session, PacketType::S2C_SocialDelivery, &pkt, sizeof(pkt));
        s->offered.Add({ e.delivery.server.hi, e.delivery.server.lo, e.delivery.recipientSequence });
    }

    void PostSocialNameLookups()
    {
        size_t at = 0;
        while (at < socialNameWanted.size())
        {
            const size_t n = std::min(mmo::core::social::kNameLookupBatch, socialNameWanted.size() - at);
            std::vector<uint64_t> batch(socialNameWanted.begin() + (std::ptrdiff_t)at, socialNameWanted.begin() + (std::ptrdiff_t)(at + n));
            at += n;
            std::vector<mmo::persist::CharacterId> ids(batch.begin(), batch.end());
            const mmo::persist::Ticket t = nextTicket++;
            if (persistence && persistence->PostLookupCharacterNames(t, std::move(ids)))
            {
                SocialLookup l;
                l.senders = std::move(batch);
                socialLookups[t] = std::move(l);
            }
            else
            {
                for (uint64_t id : batch) socialNameInflight.erase(id);  // pending entries are dropped below
                ResolvePendingSocial();
            }
        }
        socialNameWanted.clear();
    }

    // Pending deliveries whose sender name is now known are offered (fully revalidated); those whose lookup ended
    // without a name are dropped; the rest keep waiting.
    void ResolvePendingSocial()
    {
        for (auto& kv : socialSessions)
        {
            auto& q = kv.second.pendingName;
            if (q.empty()) continue;
            std::deque<mmo::services::MapSocialDeliveryEvent> keep, ready;
            for (auto& e : q)
            {
                if (socialNames.Find(e.delivery.sender)) ready.push_back(std::move(e));
                else if (socialNameInflight.count(e.delivery.sender)) keep.push_back(std::move(e));
            }
            q.swap(keep);
            for (const auto& e : ready) OfferSocialDelivery(e, false);
        }
    }

    void PumpSocial()
    {
        if (!SocialOn()) return;
        if (socialCarry.empty())
            for (auto& c : socialBridge->Drain()) socialCarry.push_back(std::move(c));
        for (size_t n = 0; n < mmo::core::social::kDrainPerPump && !socialCarry.empty() && SocialOn(); n++)
        {
            mmo::services::MapSocialCompletion c = std::move(socialCarry.front());
            socialCarry.pop_front();
            if (auto* e = std::get_if<mmo::services::MapSocialDeliveryEvent>(&c))
            {
                OfferSocialDelivery(*e, true);
                continue;
            }
            const auto& pub = std::get<mmo::services::MapSocialPublished>(c);
            if (pub.receipt.status == mmo::services::SocialStatus::Ok) continue;
            auto ch = socialByCharacter.find((int64_t)pub.target.character);
            if (ch == socialByCharacter.end()) continue;
            auto it = socialSessions.find(ch->second);
            if (it == socialSessions.end() || it->second.target.sessionToken != pub.target.sessionToken) continue;
            if (auto session = NetworkManager::GetInstance().GetSession(it->second.sessionId))
                SendError(session, 503, "Message was not delivered");
        }
        PostSocialNameLookups();
    }

    void HandleSocialCapabilities(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        if (size < sizeof(C2S_SocialCapabilities)) return;
        C2S_SocialCapabilities req;
        std::memcpy(&req, data, sizeof(req));
        if (!SocialPlayerRules::Valid(req)) return;
        if (capsPinned && !ClientReleaseRules::Pinned(req)) return;  // release profile: same path as an invalid request
        auto it = socialSessions.find(session->sessionId);
        if (it == socialSessions.end() || it->second.capability != mmo::core::social::Capability::None) return;  // one-shot
        auto& s = it->second;
        S2C_SocialReady ready;
        std::memset(&ready, 0, sizeof(ready));
        if (SocialOn() && s.tracked)
        {
            ready.version = 1;
            ready.world = socialWorld;
            ready.character = s.target.character;
            s.capability = mmo::core::social::Capability::V1;
        }
        else
            s.capability = mmo::core::social::Capability::Legacy;
        SendPacket(session, PacketType::S2C_SocialReady, &ready, sizeof(ready));
    }

    void HandleSocialReceipt(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        if (size < sizeof(C2S_SocialReceipt) || !SocialOn()) return;
        C2S_SocialReceipt req;
        std::memcpy(&req, data, sizeof(req));
        if (!SocialPlayerRules::Valid(req)) return;
        auto it = socialSessions.find(session->sessionId);
        if (it == socialSessions.end()) return;
        auto& s = it->second;
        const PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        uint64_t world = 0, recipient = 0;
        const mmo::core::social::OfferedId id = mmo::core::social::ReceiptId(req, world, recipient);
        if (!p || !s.tracked || s.capability != mmo::core::social::Capability::V1 || world != socialWorld ||
            recipient != s.target.character || (uint64_t)p->characterDbId != recipient)
            return;
        uint64_t deadline = 0;
        if (!SocialLeaseDeadline(p->characterDbId, s.target.leaseEpoch, deadline) || !SocialRegistrationHealthy()) return;
        if (!s.offered.Take(id)) return;  // never offered to this session (or already acknowledged): dropped
        mmo::services::SocialAck ack;
        ack.world = socialWorld;
        ack.recipient = recipient;
        ack.recipientLeaseEpoch = s.target.leaseEpoch;
        ack.server = { id.hi, id.lo };
        ack.recipientSequence = id.seq;
        if (!socialBridge->Acknowledge(s.target, ack)) s.offered.Add(id);  // not queued: a repeated receipt may retry
    }

    void HandleSocialPublish(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        if (size < sizeof(C2S_SocialPublish)) return;
        C2S_SocialPublish req;
        std::memcpy(&req, data, sizeof(req));
        if (!SocialPlayerRules::Valid(req)) return;
        const PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        auto it = socialSessions.find(session->sessionId);
        if (!p || it == socialSessions.end() || !SocialOn() || it->second.capability != mmo::core::social::Capability::V1 ||
            !SocialRegistrationHealthy())
        {
            SendError(session, 503, "Social messaging unavailable");
            return;
        }
        auto& s = it->second;
        const uint16_t textLength = req.textLength;
        std::string text(req.text, textLength);
        if (req.scope == (uint8_t)mmo::services::ChatScope::Guild)
        {
            bool member = false;
            if (p->guildId != 0)
                if (Guild* g = GuildManager::GetInstance().GetGuild(p->guildId))
                    for (const auto& m : g->members) member = member || m.characterDbId == p->characterDbId;
            if (!member)
            {
                SendError(session, 409, "You are not in a guild");
                return;
            }
            if (!socialBridge->Publish(s.target, mmo::services::ChatScope::Guild, (uint64_t)p->guildId, text))
                SendError(session, 503, "Social messaging busy, try again");
            return;
        }
        // Whisper: the name passed SocialPlayerRules::Name (terminated, 2-15 [A-Za-z0-9_]).
        const std::string name(req.targetName);
        bool self = name.size() == std::strlen(p->name);
        for (size_t i = 0; self && i < name.size(); i++)
            self = std::tolower((unsigned char)name[i]) == std::tolower((unsigned char)p->name[i]);
        if (self)
        {
            SendError(session, 400, "You cannot whisper yourself");
            return;
        }
        if (s.lookups >= mmo::core::social::kLookupsPerSession)
        {
            SendError(session, 503, "Social messaging busy, try again");
            return;
        }
        const mmo::persist::Ticket t = nextTicket++;
        if (!persistence->PostLookupCharacterByName(t, name))
        {
            SendError(session, 503, "Social messaging busy, try again");
            return;
        }
        SocialLookup l;
        l.whisper = true;
        l.sessionId = session->sessionId;
        l.token = s.target.sessionToken;
        l.character = p->characterDbId;
        l.text = std::move(text);
        socialLookups[t] = std::move(l);
        s.lookups++;
    }

    void OnSocialLookupReply(const mmo::persist::Reply& rep)
    {
        auto lit = socialLookups.find(rep.ticket);
        if (lit == socialLookups.end()) return;
        SocialLookup l = std::move(lit->second);
        socialLookups.erase(lit);
        if (!l.whisper)
        {
            for (uint64_t id : l.senders) socialNameInflight.erase(id);
            if (rep.error == mmo::persist::Error::Ok)
                for (const auto& n : rep.names) socialNames.Put((uint64_t)n.id, n.name);
            ResolvePendingSocial();
            return;
        }
        // Revalidate the requester: same session, same token, same character, still opted in.
        auto it = socialSessions.find(l.sessionId);
        if (it == socialSessions.end() || it->second.target.sessionToken != l.token) return;
        auto& s = it->second;
        if (s.lookups) s.lookups--;
        const PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(l.sessionId);
        auto session = NetworkManager::GetInstance().GetSession(l.sessionId);
        if (!p || p->characterDbId != l.character || (uint64_t)l.character != s.target.character || !session ||
            !session->IsLive())
            return;
        if (!SocialOn() || s.capability != mmo::core::social::Capability::V1 || !SocialRegistrationHealthy())
        {
            SendError(session, 503, "Social messaging unavailable");
            return;
        }
        if (rep.error != mmo::persist::Error::Ok)
        {
            SendError(session, 503, "Character directory unavailable");
            return;
        }
        if (!rep.lookup.found)
        {
            SendError(session, 404, "Player not found");
            return;
        }
        if (rep.lookup.characterId == l.character)
        {
            SendError(session, 400, "You cannot whisper yourself");
            return;
        }
        if (!socialBridge->Publish(s.target, mmo::services::ChatScope::Whisper, (uint64_t)rep.lookup.characterId, l.text))
            SendError(session, 503, "Social messaging busy, try again");
    }

    void HandleLeaderboard(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        struct PlayerRanking
        {
            uint32_t playerId;
            char name[MAX_NAME_LENGTH];
            uint16_t level;
            uint64_t exp;
            char guildName[MAX_NAME_LENGTH];
        };

        std::vector<PlayerRanking> rankings;

        PlayerManager::GetInstance().ForEachPlayer([&](uint32_t id, PlayerEntity& player) {
            if (GmHiddenFromViewer(session->sessionId, id)) return;  // a hidden GM is not online for non-GMs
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

        if (expProfile == mmo::store::ExperienceProfile::Exp16)
        {
            // Schema16 E2: the whole batch is prepared and validated first (count header + exactly count 1052
            // frames, never mixed with 74-byte entries); any failure sends nothing at all.
            std::vector<GameplayV2Wire::RankingEntry> rows;
            rows.reserve(rankings.size());
            for (const auto& r : rankings)
            {
                GameplayV2Wire::RankingEntry e;
                e.playerId = r.playerId;
                std::memcpy(e.name.data(), r.name, (std::min)(e.name.size(), sizeof(r.name)));
                e.level = r.level;
                e.exp = r.exp;
                std::memcpy(e.guild.data(), r.guildName, (std::min)(e.guild.size(), sizeof(r.guildName)));
                rows.push_back(e);
            }
            Exp16WireDispatch::RankingBatch batch;
            if (Exp16WireDispatch::PrepareRankings(Exp16Context(session), rows, batch))
            {
                FlushPendingChatFor(session);
                session->QueueSend(batch.bytes.data(), batch.bytes.size());
                exp16Wire.rankingBatches++;
            }
            else
            {
                exp16Wire.rankingRefused++;
                printf("[EXP16] leaderboard batch refused for session %u (context or row encoding): nothing sent\n", session->sessionId);
            }
            return;
        }

        S2C_LeaderboardData header{};
        header.entryCount = rankings.size();
        SendPacket(session, PacketType::S2C_LeaderboardData, &header, sizeof(header));

        for (auto& r : rankings)
        {
            LeaderboardEntry entry{};
            entry.playerId = r.playerId;
            mmo::platform::CopyStr(entry.name, r.name);
            entry.level = r.level;
            entry.exp = mmo::exp64::CheckedV15ExpU32(r.exp, "LeaderboardEntry.exp");  // Build1 wire u32
            mmo::platform::CopyStr(entry.guildName, r.guildName);
            SendPacket(session, PacketType::S2C_LeaderboardData, &entry, sizeof(entry));
        }
    }

    // ---------------- Map portals (source side; docs/design/map-transfer.md) ----------------
    // A character whose committed position (after this tick's moves) lies in a portal rect of this map, on a session
    // whose ingress is FrontendTlsAttested, is frozen (no movement / actions / chat; heartbeat and logout still work),
    // waits until its saves are durable, then PostIssueTransferTicket moves it, stores the ticket hash and releases
    // the lease in ONE fenced transaction. Ok: the secret goes ONLY to OnTransferTicketReady and is wiped; the
    // character then leaves this map's AOI and stays frozen until the session ends (no save, no lease: it lives on
    // the destination now). Refused: the character is unfrozen (reason logged). Unknown (Io / fence lost): lease-lost
    // path (disconnect without saving, normal re-authentication). The secret and its hash are never logged.
    //
    // Player wire (portal v1; everything behind portalsEnabled AND FrontendTlsAttested ingress):
    //   C2S32 PortalCapabilities{version 1}: an authenticated session (pre-character or in game) records portal v1.
    //     A session that never sent it is never issued a ticket and never gets a WrongMapHint.
    //   Trigger choice: the server-side trigger (committed position inside a portal rect at the tick) stays, but only
    //     for sessions with the capability; C2S30 UsePortal{portalId} is an explicit request for the same flow, checked
    //     against the committed position (rect + kPortalUseTolerance), VitalsCore EnterPortal, the capability and the
    //     ingress. A refused UsePortal gets S2C_Error 403 (503 while saves / transactions of the character settle).
    //   S2C1036 MapTransfer: built by the default OnTransferTicketReady, validated with PortalRules::Valid, queued,
    //     wiped (volatile); the session closes once its transport queue drained (bounded by kPortalCloseGraceMs).
    //   Target side (TransferSlot below): C2S31 ClaimTransfer / C2S33 FinalizeTransfer -> S2C1038 TransferResult.
    //   S2C1037 WrongMapHint precedes the 421 of a select whose owned character is durably on another map (capable
    //     sessions only: a legacy client never receives an id it does not know).
    struct PortalRun
    {
        uint32_t sessionId = 0;
        int64_t accountId = 0;
        uint32_t portalId = 0;
        mmo::persist::TransferDestination dest;
        float tx = 0, ty = 0;
        bool issuing = false;
        mmo::core::LeaseDeadline deadlineAtIssue{};
    };
    struct PortalOrphan { int64_t characterId = 0; int64_t accountId = 0; uint32_t sessionId = 0; };
    bool portalsEnabled = false;
    mmo::core::PortalTable portals;
    mmo::core::transfer::SourceTransferTable portalActors;
    mmo::core::transfer::Timeouts portalTimeouts;
    std::unordered_map<int64_t, PortalRun> portalRuns;                    // character -> live run (actor in portalActors)
    std::unordered_set<uint32_t> portalFrozen;                            // sessions frozen by a portal
    std::unordered_set<uint32_t> portalCommitted;                         // sessions whose character moved away (no lease)
    std::unordered_map<mmo::persist::Ticket, PortalOrphan> portalOrphans; // issue replies nobody waits for any more
    uint64_t portalAttemptSeq = 0;
    struct PortalStats { uint64_t ingressRefused = 0, started = 0, handed = 0, failed = 0, orphaned = 0; } portalStats;
#ifdef MMO_GAMESERVER_TEST_SEAM
    std::function<void(uint32_t, const mmo::core::transfer::TransferHandoff&)> testOnTransferTicketReady;
#endif

    template <typename S>
    static auto IngressOf(const S& s, int) -> decltype(s.GetIngressSecurity()) { return s.GetIngressSecurity(); }
    // Test transports without the property: never attested.
    template <typename S>
    static mmo::net::IngressSecurity IngressOf(const S&, long) { return mmo::net::IngressSecurity::Unknown; }
    static mmo::net::IngressSecurity SessionIngress(const NetworkSession& s)
    {
#ifndef MMO_GAMESERVER_FAKE_NETWORK
        static_assert(std::is_same<decltype(s.GetIngressSecurity()), mmo::net::IngressSecurity>::value,
            "production NetworkSession must expose GetIngressSecurity()");
#endif
        return IngressOf(s, 0);
    }

    bool LoadPortals(const Options& opt)
    {
#ifdef MMO_GAMESERVER_TEST_SEAM
        testOnTransferTicketReady = opt.testOnTransferTicketReady;
        portalTimeouts = opt.testPortalTimeouts;
        transferAdmissionMs = opt.testTransferAdmissionMs ? opt.testTransferAdmissionMs : kTransferAdmissionMs;
#endif
        portalsEnabled = false;
        if (opt.portalsEnabled && opt.portalTablePath.empty())
        {
            printf("[PORTAL] portals enabled without a portal table (--portals FILE)\n");
            return false;
        }
        if (opt.portalTablePath.empty()) return true;
        mmo::core::PortalTable::Config cfg;
        cfg.mapSizes[opt.mapId] = { (float)opt.mapSize, (float)opt.mapSize };
        const auto res = portals.LoadFile(opt.portalTablePath, cfg);
        if (!res.ok())
        {
            printf("[PORTAL] portal table rejected: %s\n", res.Describe().c_str());  // never echoes file contents
            return false;
        }
        for (const auto& d : portals.All())
            if (d.srcMap == opt.mapId)
                mmo::world::placement::g_portalSourceRects.push_back({ "portal " + std::to_string(d.id) + " source", d.x0, d.y0, d.x1, d.y1 });
        portalsEnabled = opt.portalsEnabled;
        printf("[PORTAL] table loaded: %zu portal(s), enabled=%d (trigger requires FrontendTlsAttested ingress)\n",
            portals.Size(), (int)portalsEnabled);
        return true;
    }

    // Sessions whose character must not be saved / released by the normal paths: the issue transaction is the save
    // and the lease release (in flight, orphaned, or committed).
    bool PortalBlocksPersistence(uint32_t sid, int64_t characterDbId) const
    {
        if (portalCommitted.count(sid)) return true;
        auto run = portalRuns.find(characterDbId);
        if (run != portalRuns.end() && run->second.issuing && run->second.sessionId == sid) return true;
        for (const auto& kv : portalOrphans) if (kv.second.characterId == characterDbId) return true;
        return false;
    }
    bool PortalIssuePendingForAccount(int64_t accountId) const
    {
        for (const auto& kv : portalOrphans) if (kv.second.accountId == accountId) return true;
        for (const auto& kv : portalRuns) if (kv.second.issuing && kv.second.accountId == accountId) return true;
        return false;
    }

    void CheckPortalTriggers(uint64_t now)
    {
        if (!portalsEnabled || portals.Size() == 0 || movedThisTick.empty()) return;
        std::vector<uint32_t> moved;
        moved.reserve(movedThisTick.size());
        for (const auto& kv : movedThisTick) moved.push_back(kv.first);
        for (uint32_t sid : moved) TryEnterPortal(sid, now);
    }

    // Automatic trigger (committed position at the tick): only for sessions that advertised portal v1.
    void TryEnterPortal(uint32_t sid, uint64_t now)
    {
        if (!portalCapable.count(sid)) return;
        PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(sid);
        if (!p || !p->characterCreated || p->characterDbId == 0) return;
        if (portalFrozen.count(sid) || portalCommitted.count(sid)) return;  // already transferring: retry storm ignored
        const mmo::core::PortalDef* d = portals.Find(mapContext.mapId, p->x, p->y);
        if (!d) return;
        StartPortal(sid, *d, now);
    }

    enum class PortalStart { Started, Ignored, Busy, Refused };
    // The shared start of a portal run (automatic trigger and C2S30 UsePortal). Refused: this request cannot start
    // (no capability, dead, ingress, level, leases off); Busy: the character's saves / transactions must settle first
    // (the next committed move or request retries); Ignored: a run already exists.
    PortalStart StartPortal(uint32_t sid, const mmo::core::PortalDef& def, uint64_t now)
    {
        const mmo::core::PortalDef* d = &def;
        PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(sid);
        if (!p || !p->characterCreated || p->characterDbId == 0) return PortalStart::Refused;
        if (portalFrozen.count(sid) || portalCommitted.count(sid)) return PortalStart::Ignored;
        if (!portalCapable.count(sid)) return PortalStart::Refused;  // never a ticket without the advertised capability
        if (Refused(*p, mmo::core::vitals::GatedAction::EnterPortal)) return PortalStart::Refused;
        auto session = NetworkManager::GetInstance().GetSession(sid);
        if (!session || !session->IsLive()) return PortalStart::Refused;
        const mmo::net::IngressSecurity ingress = SessionIngress(*session);
        if (ingress != mmo::net::IngressSecurity::FrontendTlsAttested)
        {
            portalStats.ingressRefused++;
            if (verbose) printf("[PORTAL] session %u: portal %u ignored (ingress not attested)\n", sid, d->id);
            return PortalStart::Refused;
        }
        if (d->minLevel != 0 && p->level < d->minLevel) return PortalStart::Refused;
        const int64_t id = p->characterDbId;
        mmo::store::ActorFence fence;
        if (!persistence->LeasesEnabled() || !ActorFenceOf(*p, fence)) return PortalStart::Refused;
        if (saves->IsLeaseLost(id) || saves->IsHeld(id) || saves->IsFenced(id) || unknownOutcome.count(id) ||
            reloads.count(id) || guildAdminInflight.Busy(id) || busySessions.count(sid))
            return PortalStart::Busy;  // the next committed move inside the rect (or request) retries
        const mmo::core::transfer::ActorKey key{ id, portalAttemptSeq + 1, sid };
        const auto admit = portalActors.Request(key, ingress, now, portalTimeouts);
        if (admit != mmo::core::transfer::SourceTransferTable::Admit::Started)
        {
            if (verbose) printf("[PORTAL] character %lld: portal request not started (admit=%d)\n", (long long)id, (int)admit);
            return PortalStart::Busy;
        }
        portalAttemptSeq++;
        PortalRun run;
        run.sessionId = sid;
        run.accountId = p->accountDbId;
        run.portalId = d->id;
        run.dest = { d->world, d->map, d->region };
        run.tx = d->tx;
        run.ty = d->ty;
        portalRuns[id] = run;
        portalFrozen.insert(sid);
        LagCompEpisodeReset(sid);  // the source world episode ends at the freeze
        DungeonEpisodeEnd(sid);    // ... and with it the dungeon context (observers dropped, late results not sent)
        TownEnd(sid, TownServicesWire::CloseReason::WorldChanged);  // map change: the dialog context dies here
        portalStats.started++;
        printf("[PORTAL] character %lld session %u entered portal %u -> map %u: frozen\n", (long long)id, sid, d->id, d->map);
        PumpPortal(id, now);
        return PortalStart::Started;
    }

    // C2S32: authenticated (logged in, before or after character selection); version 1 only.
    void HandlePortalCapabilities(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        if (size != sizeof(C2S_PortalCapabilities)) return;
        C2S_PortalCapabilities req;
        memcpy(&req, data, sizeof(req));
        if (!PortalRules::Valid(req)) return;
        if (capsPinned && !ClientReleaseRules::Pinned(req)) return;  // release profile: same path as an invalid request
        const auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        if (!player || player->accountDbId == 0) return;  // not authenticated: ignored
        portalCapable.insert(session->sessionId);
    }

    // C2S30: explicit request for the portal the committed position stands in (server-authoritative check).
    void HandleUsePortal(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        if (size != sizeof(C2S_UsePortal)) return;
        C2S_UsePortal req;
        memcpy(&req, data, sizeof(req));
        if (!PortalRules::Valid(req)) return;
        const uint32_t sid = session->sessionId;
        auto refuse = [&](const char* why) {
            printf("[PORTAL] session %u: UsePortal %u refused (%s)\n", sid, req.portalId, why);
            SendError(session, 403, "Portal not available");
        };
        const PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(sid);
        if (!p || !p->characterCreated) return;  // OnReceive already requires both
        if (!portalsEnabled) return refuse("portals disabled");
        if (!portalCapable.count(sid)) return refuse("no portal capability");
        if (SessionIngress(*session) != mmo::net::IngressSecurity::FrontendTlsAttested) return refuse("ingress not attested");
        if (Refused(*p, mmo::core::vitals::GatedAction::EnterPortal)) return refuse("dead");
        const mmo::core::PortalDef* d = portals.ById(req.portalId);
        if (!d || d->srcMap != mapContext.mapId) return refuse("unknown portal");
        const float t = kPortalUseTolerance;
        if (!(p->x >= d->x0 - t && p->x < d->x1 + t && p->y >= d->y0 - t && p->y < d->y1 + t))
            return refuse("not at the portal");
        switch (StartPortal(sid, *d, mmo::platform::NowMs()))
        {
        case PortalStart::Started:
        case PortalStart::Ignored:
            return;
        case PortalStart::Busy:
            SendError(session, 503, "Portal busy, try again");
            return;
        case PortalStart::Refused:
            return refuse("not allowed");
        }
    }

    void PumpPortals(uint64_t now)
    {
        if (portalRuns.empty()) return;
        std::vector<int64_t> ids;
        ids.reserve(portalRuns.size());
        for (const auto& kv : portalRuns) ids.push_back(kv.first);
        for (int64_t id : ids) PumpPortal(id, now);
    }

    void PumpPortal(int64_t id, uint64_t now)
    {
        namespace tr = mmo::core::transfer;
        auto run = portalRuns.find(id);
        tr::SourceTransferActor* a = portalActors.Find(id);
        if (run == portalRuns.end() || !a) return;
        const uint32_t sid = run->second.sessionId;
        if (a->Tick(now)) { FinishPortal(id); return; }
        if (a->state() != tr::State::Requested) return;
        PlayerEntity* p = PlayerManager::GetInstance().GetPlayer(sid);
        auto session = NetworkManager::GetInstance().GetSession(sid);
        if (!p || p->characterDbId != id || !session || !session->IsLive())
        {
            a->Abort(tr::Reason::Disconnected);
            FinishPortal(id);
            return;
        }
        if (SessionIngress(*session) != mmo::net::IngressSecurity::FrontendTlsAttested)
        {
            a->Abort(tr::Reason::IngressNotAttested);
            FinishPortal(id);
            return;
        }
        mmo::store::ActorFence fence;
        if (saves->IsLeaseLost(id) || characterLeases.IsLost(id) || !ActorFenceOf(*p, fence))
        {
            a->Abort(tr::Reason::LeaseLost);
            FinishPortal(id);
            return;
        }
        // Flush first: every earlier snapshot ACKed, no paid transaction / grant / reload of this character pending.
        if (saves->HasPending(id) || saves->IsFenced(id) || saves->IsHeld(id) || WorldGrantBusy(id) ||
            reloads.count(id) || unknownOutcome.count(id) || guildAdminInflight.Busy(id))
            return;
        mmo::core::LeaseDeadline dl;
        if (!persistence->LeaseDeadlineOf(id, dl)) return;  // re-checked by the lease poll
        const mmo::persist::Ticket t = nextTicket++;
        if (!persistence->PostIssueTransferTicket(t, ToRecord(*p), run->second.dest, run->second.tx, run->second.ty))
            return;  // budget full: retried next pass (bounded by the request timeout)
        a->StartIssue(t, now);
        run->second.issuing = true;
        run->second.deadlineAtIssue = dl;
    }

    // The actor reached a terminal state: apply its outcome to the character and forget the run.
    void FinishPortal(int64_t id)
    {
        namespace tr = mmo::core::transfer;
        auto run = portalRuns.find(id);
        tr::SourceTransferActor* a = portalActors.Find(id);
        if (run == portalRuns.end() || !a) { portalRuns.erase(id); portalActors.Erase(id); return; }
        const PortalRun r = run->second;
        const tr::State st = a->state();
        const tr::Reason why = a->reason();
        const mmo::persist::Error err = a->LastError();
        const mmo::persist::Ticket ticket = a->ticket();
        portalRuns.erase(run);
        portalActors.Erase(id);
        if (st == tr::State::Done) return;  // handled by OnPortalIssueReply
        portalStats.failed++;
        printf("[PORTAL] character %lld session %u portal %u: transfer %s reason=%s error=%s\n", (long long)id,
            r.sessionId, r.portalId, tr::StateName(st), tr::ReasonName(why), mmo::persist::ToString(err));
        if (r.issuing && (why == tr::Reason::IssueTimeout || why == tr::Reason::Disconnected))
        {
            // Outcome not known yet: the late reply decides (lease release / reload); the character stays frozen.
            portalOrphans[ticket] = { id, r.accountId, why == tr::Reason::Disconnected ? 0u : r.sessionId };
            portalStats.orphaned++;
            return;
        }
        ApplyPortalFailure(id, r.sessionId, r.accountId, err, why == tr::Reason::IssueUnknown || why == tr::Reason::LeaseLost);
    }

    // A failed / refused issue. leaseGone: unknown outcome or the fence is gone -> lease-lost path (disconnect
    // without saving; the DB row / ticket decide, the player re-authenticates). Otherwise the lease is still held.
    void ApplyPortalFailure(int64_t id, uint32_t sid, int64_t accountId, mmo::persist::Error err, bool leaseGone)
    {
        if (DungeonXferOn()) DungeonUndoAdmission(id);  // lane dxfer: a failed dungeon transfer leaves the instance
        if (err == mmo::persist::Error::NotOwner || err == mmo::persist::Error::LeaseExpired || err == mmo::persist::Error::Io)
            leaseGone = true;
        uint32_t onlineSid = 0;
        PlayerEntity* p = FindOnlineCharacter(id, onlineSid);
        const bool sameSession = p && onlineSid == sid && sid != 0;
        if (leaseGone)
        {
            if (!saves->IsLeaseLost(id)) OnCharacterLeaseLost(id, err == mmo::persist::Error::Ok ? mmo::persist::Error::LeaseExpired : err);
            return;  // DisconnectLostLeases disconnects the session (still frozen until then)
        }
        if (err == mmo::persist::Error::StaleSnapshot && sameSession)
            saves->HoldForReload(id, p->accountDbId);  // a grant committed meanwhile: the DB row wins
        if (sameSession)
        {
            portalFrozen.erase(sid);  // back to normal play; the lease is still ours
            LagCompEpisodeReset(sid);  // a fresh episode: nothing from before the freeze is reusable
            if (auto cur = NetworkManager::GetInstance().GetSession(sid)) DungeonContextOpen(cur);  // new dungeon context
        }
        else if (err != mmo::persist::Error::Ok)
            saves->ReleaseWhenSaved(id, accountId);  // nobody plays it any more: free the still-held lease
    }

    void OnPortalIssueReply(mmo::persist::Reply& rep)
    {
        namespace tr = mmo::core::transfer;
        const uint64_t now = mmo::platform::NowMs();
        const int64_t id = rep.character.id;
        auto orphan = portalOrphans.find(rep.ticket);
        if (orphan != portalOrphans.end())
        {
            const PortalOrphan o = orphan->second;
            portalOrphans.erase(orphan);
            tr::Wipe(rep.transferSecret);  // nobody can receive it any more
            printf("[PORTAL] character %lld: late issue reply %s (actor ended)\n", (long long)o.characterId,
                mmo::persist::ToString(rep.error));
            if (rep.error == mmo::persist::Error::Ok)
            {
                // Committed: the character is on the destination and its lease is released. A still-connected
                // session cannot get the secret: it must re-authenticate (disconnect, no save).
                uint32_t onlineSid = 0;
                if (FindOnlineCharacter(o.characterId, onlineSid) && onlineSid == o.sessionId && o.sessionId != 0)
                {
                    portalCommitted.insert(o.sessionId);
                    if (auto s = NetworkManager::GetInstance().GetSession(o.sessionId))
                    {
                        SendError(s, 410, "Character moved to another map, sign in again");
                        printf("[NETCLOSE] session %u reason=transfer-committed character %lld\n", o.sessionId, (long long)o.characterId);
                        HandleLogout(s, nullptr, 0);
                    }
                }
                return;
            }
            ApplyPortalFailure(o.characterId, o.sessionId, o.accountId, rep.error, false);
            return;
        }
        tr::SourceTransferActor* a = portalActors.Find(id);
        auto run = portalRuns.find(id);
        if (!a || run == portalRuns.end() || a->ticket() != rep.ticket || a->state() != tr::State::Issuing)
        {
            tr::Wipe(rep.transferSecret);
            printf("[PORTAL] character %lld: unexpected issue reply dropped (%s)\n", (long long)id, mmo::persist::ToString(rep.error));
            return;
        }
        run->second.issuing = false;  // the reply decided: no deadline fallback any more
        // Schema16 E1: a replayed op's LastOpApplied version may predate the v16 upgrade (which bumped data_version).
        // Exp16 never adopts it: the outcome is treated as unknown (Io), i.e. lease gone + authoritative reload.
        if (rep.error == mmo::persist::Error::Ok && !mmo::core::exp16::AdoptOpResultVersion(expProfile, rep.transferAlreadyApplied))
        {
            printf("[EXP16] character %lld: replayed transfer issue reports data version %lld (possibly pre-upgrade): "
                "not adopted, treated as unknown -> reload\n", (long long)id, (long long)rep.transferResultVersion);
            rep.error = mmo::persist::Error::Io;
        }
        a->OnIssueReply(rep.ticket, rep.error, rep.transferId, rep.transferSecret, rep.transferResultVersion,
            rep.transferDest, rep.transferX, rep.transferY, now);  // wipes rep.transferSecret
        if (a->state() != tr::State::Issued) { FinishPortal(id); return; }
        const uint32_t sid = run->second.sessionId;
        portalCommitted.insert(sid);  // lease released in the transaction: no more saves / releases / lease polls
        PartyOffline(id);  // parties are same-map: the character left this map (before the hook sees the handoff)
        auto session = NetworkManager::GetInstance().GetSession(sid);
        {
            tr::TransferHandoff h;
            a->TakeHandoff(h, now);  // the actor's slot is wiped here
            if (session && session->IsLive()) OnTransferTicketReady(session, h);
        }  // h wipes its copy
        a->Complete();
        portalStats.handed++;
        printf("[PORTAL] character %lld session %u: ticket issued for map %u (handoff delivered to hook)\n",
            (long long)id, sid, run->second.dest.map);
        portalRuns.erase(run);
        portalActors.Erase(id);
        // Leave this map's world: observers get a PlayerLeave at the next tick; the session stays frozen (heartbeat /
        // logout only) until the hook's close (after MapTransfer is flushed) or until it ends.
        EndSocialForCharacter(id);
        ForgetMotion(sid);
        const auto key = mmo::core::MakeKey(mmo::core::EntityKind::Player, sid);
        aoi.Remove(key);
        interest.RemoveObserver(key);
        movedThisTick.erase(sid);
        lastSaved.erase(sid);
    }

    // The session ends (logout / disconnect / lease-lost kick) while a portal run exists.
    void PortalOnLogout(uint32_t sid, const PlayerEntity& p)
    {
        namespace tr = mmo::core::transfer;
        const int64_t id = p.characterDbId;
        auto run = portalRuns.find(id);
        if (run != portalRuns.end() && run->second.sessionId == sid)
        {
            if (tr::SourceTransferActor* a = portalActors.Find(id)) a->Abort(tr::Reason::Disconnected);
            FinishPortal(id);  // Issuing -> orphan (keeps blocking save / release until the reply)
        }
        portalFrozen.erase(sid);
    }

    void ForgetPortalSession(uint32_t sid)
    {
        portalFrozen.erase(sid);
        portalCommitted.erase(sid);
        portalCapable.erase(sid);
        portalClosing.erase(sid);
        DetachTransferSlot(sid);
        sessionGenerations.erase(sid);
        featureCaps.ResetSession(sid);
        if (lagComp) lagComp->Forget(sid);  // session end: pending probe + filter gone with the generation
    }

    // ---------------- Map transfer admission (target side; docs/design/map-transfer.md) ----------------
    // A fresh FrontendTlsAttested session with no login / character presents C2S31 ClaimTransfer{ticket, attemptId}.
    // One TransferSlot per session (single flight): the DB attempt is derived from (session generation, attemptId),
    // so only this very connection can ever replay it. Another live session presenting the same ticket (same local
    // SHA-256 key; never logged) is Refused without a DB call. Claim results -> S2C1038 TransferResult:
    //   Ok -> Claimed{transferId, attemptId, sessionId}; LeaseHeld / Io / budget full -> RetryLater (500..2000 ms; the
    //   same attempt may then be re-posted on this session); TicketInvalid -> Invalid; TicketExpired -> Expired;
    //   TicketConsumed -> Consumed; disabled / not attested / logged in / second attempt / other socket -> Refused.
    //   The same claim again on this session after Claimed resends the cached Claimed (same sessionId, no DB call).
    // C2S33 FinalizeTransfer{transferId, attemptId} only after Claimed on this session; Ok -> the character enters the
    // world exactly like a normal select (CompleteSelectOrCreate), then TransferResult Complete. Finalize failure ->
    // Refused and the session closes (normal re-authentication). A pre-world deadline from the first claim
    // (kTransferAdmissionMs, never reset by replays) closes the session. A lease obtained by a claim nobody will use
    // (session gone, deadline, refused finalize) is released once, by the slot that owns it.
    static constexpr uint64_t kTransferAdmissionMs = 20000;  // below the DAL's 30 s normal-login override window
    static constexpr size_t kMaxTransferAdmissions = 256;
    static constexpr float kPortalUseTolerance = 0.5f;       // tiles around the rect for an explicit UsePortal
    static constexpr uint64_t kPortalCloseGraceMs = 2000;    // MapTransfer flush bound before the forced close
    struct TransferSlot
    {
        std::weak_ptr<NetworkSession> session;
        uint32_t sessionId = 0;
        uint64_t generation = 0;
        std::array<uint8_t, 32> ticketKey{};  // SHA-256 of the presented ticket: local single-flight key only
        std::array<uint8_t, 16> attemptId{};  // as sent by the client
        mmo::persist::TransferAttempt dbAttempt{};
        mmo::core::transfer::TargetAdmission adm;
        mmo::persist::Ticket inflight = 0;    // posted claim / finalize not answered yet
        bool retryable = false;               // last claim answer was RetryLater: this attempt may be re-posted
        bool leaseHeld = false;               // claim Ok: this process holds the claimed character lease
        bool detached = false;                // the session ended (or was closed): release when the reply arrives
        mmo::persist::Reply claim;            // transferId, account, character record, lease epoch of the claim
    };
    uint64_t nextSessionGeneration = 0;
    std::unordered_map<uint32_t, uint64_t> sessionGenerations;  // live session -> connection generation
    std::unordered_set<uint32_t> portalCapable;                 // sessions that sent C2S32 v1
    std::unordered_map<uint32_t, uint64_t> portalClosing;       // MapTransfer queued: close after flush / deadline
    uint64_t nextTransferSlot = 0;
    std::unordered_map<uint64_t, TransferSlot> transferSlots;    // slot id -> admission (incl. detached ones)
    std::unordered_map<uint32_t, uint64_t> transferSlotOf;       // live session -> its slot
    std::unordered_map<mmo::persist::Ticket, uint64_t> transferRpc;  // posted claim / finalize -> slot
    uint64_t transferAdmissionMs = kTransferAdmissionMs;
    std::mt19937 portalRng{ std::random_device{}() };
    struct TransferStats { uint64_t claims = 0, claimed = 0, entered = 0, refused = 0, released = 0; } transferStats;

    uint64_t SessionGeneration(uint32_t sid)
    {
        auto it = sessionGenerations.find(sid);
        if (it != sessionGenerations.end()) return it->second;
        const uint64_t g = ++nextSessionGeneration;
        sessionGenerations[sid] = g;
        return g;
    }
    bool TransferAdmissionLive(uint32_t sid) const
    {
        auto it = transferSlotOf.find(sid);
        if (it == transferSlotOf.end()) return false;
        auto s = transferSlots.find(it->second);
        return s != transferSlots.end() && !s->second.adm.Terminal();
    }
    mmo::persist::TransferDestination ThisDestination() const
    {
        const mmo::store::RegionKey r = mmo::core::world::RegionOf(mapContext.mapId);
        return { r.world, (uint32_t)r.map, r.region };
    }
    static TransferStatus ClaimStatusOf(mmo::persist::Error e)
    {
        using E = mmo::persist::Error;
        switch (e)
        {
        case E::LeaseHeld:
        case E::Io: return TransferStatus::RetryLater;
        case E::TicketInvalid: return TransferStatus::Invalid;
        case E::TicketExpired: return TransferStatus::Expired;
        case E::TicketConsumed: return TransferStatus::Consumed;
        default: return TransferStatus::Refused;
        }
    }
    // The DB attempt: SHA-256(generation LE64 || attemptId) truncated to 16 bytes (bound to this connection).
    static bool DeriveAttempt(uint64_t generation, const std::array<uint8_t, 16>& attemptId, mmo::persist::TransferAttempt& out)
    {
        uint8_t in[8 + 16];
        for (int i = 0; i < 8; i++) in[i] = (uint8_t)(generation >> (8 * i));
        memcpy(in + 8, attemptId.data(), 16);
        try
        {
            const mmo::persist::crypto::Bytes h = mmo::persist::crypto::Sha256(in, sizeof(in));
            if (h.size() < out.size()) return false;
            memcpy(out.data(), h.data(), out.size());
            return true;
        }
        catch (const mmo::persist::crypto::CryptoError&) { return false; }
    }
    static bool TicketKey(const uint8_t (&ticket)[32], std::array<uint8_t, 32>& out)
    {
        try
        {
            mmo::persist::crypto::Bytes h = mmo::persist::crypto::Sha256(ticket, sizeof(ticket));
            if (h.size() != out.size()) return false;
            memcpy(out.data(), h.data(), out.size());
            mmo::core::transfer::Wipe(h.data(), h.size());
            return true;
        }
        catch (const mmo::persist::crypto::CryptoError&) { return false; }
    }

    void SendTransferResult(const std::shared_ptr<NetworkSession>& session, TransferStatus st,
                            const std::array<uint8_t, 16>& attemptId, const mmo::persist::TransferId* transferId, uint32_t newSession)
    {
        S2C_TransferResult r{};
        r.status = (uint16_t)st;
        memcpy(r.attemptId, attemptId.data(), sizeof(r.attemptId));
        if (transferId) memcpy(r.transferId, transferId->data(), sizeof(r.transferId));
        r.sessionId = newSession;
        if (st == TransferStatus::RetryLater) r.retryAfterMs = std::uniform_int_distribution<uint32_t>(500, 2000)(portalRng);
        if (!PortalRules::Valid(r))
        {
            printf("[TRANSFER] session %u: result status %u not sent (failed validation)\n", session->sessionId, (unsigned)st);
            return;
        }
        if (st == TransferStatus::Refused) transferStats.refused++;
        SendPacket(session, PacketType::S2C_TransferResult, &r, sizeof(r));
    }

    // Owner-controlled release of a claimed lease nobody will play (exactly once per slot), fenced to the claim's
    // own epoch: if the worker holds the character under any other epoch nothing is released. A same-node normal
    // select that reused the epoch (Keep) clears leaseHeld first (CompleteSelectOrCreate), so it is never released.
    void ReleaseClaimLease(TransferSlot& s)
    {
        if (!s.leaseHeld) return;
        s.leaseHeld = false;
        transferStats.released++;
        if (!persistence->PostReleaseFenced(0, s.claim.character.id, s.claim.leaseEpoch))
            printf("[TRANSFER] character %lld: claim lease release not posted (budget): expires by TTL\n",
                (long long)s.claim.character.id);
    }
    // While a slot holds a claimed lease, its account and character are reserved like an online player: a normal
    // login / select of either is refused on this node until the slot ends (entered, released or failed).
    TransferSlot* TransferSlotHolding(int64_t accountId, int64_t characterId)
    {
        for (auto& kv : transferSlots)
            if (kv.second.leaseHeld && ((accountId && kv.second.claim.account == accountId) ||
                                        (characterId && kv.second.claim.character.id == characterId)))
                return &kv.second;
        return nullptr;
    }
    void EraseTransferSlot(uint64_t id)
    {
        auto it = transferSlots.find(id);
        if (it == transferSlots.end()) return;
        auto own = transferSlotOf.find(it->second.sessionId);
        if (own != transferSlotOf.end() && own->second == id) transferSlotOf.erase(own);
        transferSlots.erase(it);
    }
    // Session ended / closed: an answered slot is released now; one with a reply outstanding releases at the reply.
    void DetachTransferSlot(uint32_t sid)
    {
        auto own = transferSlotOf.find(sid);
        if (own == transferSlotOf.end()) return;
        const uint64_t id = own->second;
        transferSlotOf.erase(own);
        auto it = transferSlots.find(id);
        if (it == transferSlots.end()) return;
        TransferSlot& s = it->second;
        s.detached = true;
        s.adm.Abort(mmo::core::transfer::Reason::Disconnected);
        if (s.inflight) return;  // OnTransferAdmissionReply releases / erases
        ReleaseClaimLease(s);
        transferSlots.erase(it);
    }
    void CloseTransferSession(const std::shared_ptr<NetworkSession>& session)
    {
        const uint32_t sid = session->sessionId;
        DetachTransferSlot(sid);
        portalClosing[sid] = mmo::platform::NowMs() + kPortalCloseGraceMs;  // the result frame goes out first
    }

    void HandleClaimTransfer(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        namespace tr = mmo::core::transfer;
        if (size != sizeof(C2S_ClaimTransfer)) return;
        C2S_ClaimTransfer req;
        memcpy(&req, data, sizeof(req));
        struct WipeOnExit { C2S_ClaimTransfer& r; ~WipeOnExit() { tr::Wipe(r.ticket, sizeof(r.ticket)); } } wipe{ req };
        if (!PortalRules::Valid(req)) return;  // zero ticket / attempt: nothing a result could refer to
        std::array<uint8_t, 16> attempt;
        memcpy(attempt.data(), req.attemptId, attempt.size());
        const uint32_t sid = session->sessionId;
        const uint64_t now = mmo::platform::NowMs();
        auto refuse = [&](const char* why) {
            printf("[TRANSFER] session %u: claim refused (%s)\n", sid, why);
            SendTransferResult(session, TransferStatus::Refused, attempt, nullptr, 0);
        };
        transferStats.claims++;
        if (!portalsEnabled) return refuse("portals disabled");
        if (SessionIngress(*session) != mmo::net::IngressSecurity::FrontendTlsAttested) return refuse("ingress not attested");
        if (PlayerManager::GetInstance().GetPlayer(sid) || busySessions.count(sid) || portalClosing.count(sid))
            return refuse("session not fresh");
        std::array<uint8_t, 32> key;
        if (!TicketKey(req.ticket, key)) return refuse("crypto unavailable");
        auto own = transferSlotOf.find(sid);
        if (own != transferSlotOf.end())
        {
            auto it = transferSlots.find(own->second);
            if (it == transferSlots.end()) return refuse("admission ended");
            TransferSlot& s = it->second;
            if (s.attemptId != attempt || s.ticketKey != key || s.adm.Terminal()) return refuse("second attempt on this session");
            switch (s.adm.state())
            {
            case tr::AdmitState::Claimed:
            case tr::AdmitState::Finalizing:
            case tr::AdmitState::Finalized:
                // Cached receipt of THIS admission: same session id, no DB call, never a second session.
                SendTransferResult(session, TransferStatus::Claimed, attempt, &s.claim.transferId, sid);
                return;
            case tr::AdmitState::Claiming:
                if (s.inflight) return;  // the first post is still being answered
                if (!s.retryable) return refuse("claim not retryable");
                s.adm.RepostClaim();
                PostTransferClaim(own->second, req.ticket);
                return;
            default:
                return refuse("admission ended");
            }
        }
        for (const auto& kv : transferSlots)
            if ((!kv.second.adm.Terminal() || kv.second.detached) && kv.second.ticketKey == key)
                return refuse("ticket admitted on another session");
        if (transferSlots.size() >= kMaxTransferAdmissions)
        {
            SendTransferResult(session, TransferStatus::RetryLater, attempt, nullptr, 0);
            return;
        }
        TransferSlot slot;
        slot.session = session;
        slot.sessionId = sid;
        slot.generation = SessionGeneration(sid);
        slot.ticketKey = key;
        slot.attemptId = attempt;
        if (!DeriveAttempt(slot.generation, attempt, slot.dbAttempt)) return refuse("crypto unavailable");
        if (!slot.adm.Begin(tr::ActorKey{ 0, 0, slot.generation }, SessionIngress(*session), now, transferAdmissionMs))
            return refuse("ingress not attested");
        const uint64_t id = ++nextTransferSlot;
        transferSlots.emplace(id, std::move(slot));
        transferSlotOf[sid] = id;
        PostTransferClaim(id, req.ticket);
    }

    void PostTransferClaim(uint64_t id, const uint8_t (&ticket)[32])
    {
        TransferSlot& s = transferSlots.at(id);
        std::array<uint8_t, mmo::persist::kTransferSecretBytes> secret;
        memcpy(secret.data(), ticket, secret.size());
        const mmo::persist::Ticket t = nextTicket++;
        const bool posted = persistence->PostClaimTransferTicket(t, secret, s.dbAttempt, ThisDestination());
        mmo::core::transfer::Wipe(secret.data(), secret.size());
        if (!posted)
        {
            s.retryable = true;  // budget full: nothing was claimed, the same attempt may come again
            if (auto session = s.session.lock()) SendTransferResult(session, TransferStatus::RetryLater, s.attemptId, nullptr, 0);
            return;
        }
        s.inflight = t;
        s.retryable = false;
        transferRpc[t] = id;
    }

    void HandleFinalizeTransfer(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        namespace tr = mmo::core::transfer;
        if (size != sizeof(C2S_FinalizeTransfer)) return;
        C2S_FinalizeTransfer req;
        memcpy(&req, data, sizeof(req));
        if (!PortalRules::Valid(req)) return;
        std::array<uint8_t, 16> attempt;
        memcpy(attempt.data(), req.attemptId, attempt.size());
        mmo::persist::TransferId transferId;
        memcpy(transferId.data(), req.transferId, transferId.size());
        const uint32_t sid = session->sessionId;
        auto own = transferSlotOf.find(sid);
        TransferSlot* s = nullptr;
        if (own != transferSlotOf.end())
        {
            auto it = transferSlots.find(own->second);
            if (it != transferSlots.end()) s = &it->second;
        }
        const bool matches = s && s->attemptId == attempt && s->claim.transferId == transferId;
        if (!portalsEnabled || SessionIngress(*session) != mmo::net::IngressSecurity::FrontendTlsAttested || !matches ||
            PlayerManager::GetInstance().GetPlayer(sid))
        {
            printf("[TRANSFER] session %u: finalize refused (no claimed admission on this session)\n", sid);
            SendTransferResult(session, TransferStatus::Refused, attempt, nullptr, 0);
            return;
        }
        if (s->inflight && (s->adm.state() == tr::AdmitState::Finalizing || s->adm.state() == tr::AdmitState::Finalized))
            return;  // duplicate while the finalize / entry read is in flight
        if (s->adm.state() == tr::AdmitState::Claimed) s->adm.StartFinalize();
        if (s->adm.state() != tr::AdmitState::Finalizing)
        {
            SendTransferResult(session, TransferStatus::Refused, attempt, nullptr, 0);
            return;
        }
        const mmo::persist::Ticket t = nextTicket++;
        if (!persistence->PostFinalizeTransferClaim(t, s->claim.character.id, s->claim.transferId, s->dbAttempt))
        {
            SendTransferResult(session, TransferStatus::RetryLater, attempt, nullptr, 0);  // Finalize may come again
            return;
        }
        s->inflight = t;
        transferRpc[t] = own->second;
    }

    void OnTransferAdmissionReply(mmo::persist::Reply& rep)
    {
        namespace tr = mmo::core::transfer;
        using E = mmo::persist::Error;
        auto r = transferRpc.find(rep.ticket);
        if (r == transferRpc.end()) return;
        const uint64_t id = r->second;
        transferRpc.erase(r);
        auto it = transferSlots.find(id);
        if (it == transferSlots.end()) return;
        TransferSlot& s = it->second;
        s.inflight = 0;
        auto session = s.session.lock();
        const bool live = !s.detached && session && session->IsLive() &&
            NetworkManager::GetInstance().GetSession(s.sessionId) == session &&
            SessionIngress(*session) == mmo::net::IngressSecurity::FrontendTlsAttested;
        const bool claimReply = rep.kind == mmo::persist::Reply::Kind::ClaimTransferTicket;
        if (claimReply && rep.error == E::Ok)
        {
            // The worker granted the lease to this process: from here this slot owns exactly one release.
            s.claim = rep;
            s.leaseHeld = true;
        }
        if (!live)
        {
            if (!claimReply && (rep.error == E::NotOwner || rep.error == E::LeaseExpired)) s.leaseHeld = false;  // dropped
            ReleaseClaimLease(s);
            printf("[TRANSFER] session %u: %s reply %s after the session ended: released\n", s.sessionId,
                claimReply ? "claim" : "finalize", mmo::persist::ToString(rep.error));
            EraseTransferSlot(id);
            return;
        }
        if (claimReply) OnTransferClaimReply(id, s, rep, session);
        else if (rep.kind == mmo::persist::Reply::Kind::Reload) OnTransferEntryReply(id, s, rep, session);
        else OnTransferFinalizeReply(id, s, rep, session);
    }

    void OnTransferClaimReply(uint64_t id, TransferSlot& s, const mmo::persist::Reply& rep, const std::shared_ptr<NetworkSession>& session)
    {
        namespace tr = mmo::core::transfer;
        using E = mmo::persist::Error;
        (void)id;
        if (s.adm.state() != tr::AdmitState::Claiming)
        {
            ReleaseClaimLease(s);  // late reply for an admission that already ended
            return;
        }
        // LeaseHeld: nothing was claimed; like Io the same attempt may be re-posted (RetryLater).
        const E e = rep.error == E::LeaseHeld ? E::Io : rep.error;
        if (s.adm.OnClaimReply(e, rep.transferAlreadyClaimed, rep.transferId, rep.character.id, rep.leaseEpoch))
        {
            transferStats.claimed++;
            printf("[TRANSFER] session %u: claimed character %lld lease epoch %llu (finalize pending)\n", s.sessionId,
                (long long)rep.character.id, (unsigned long long)rep.leaseEpoch);
            SendTransferResult(session, TransferStatus::Claimed, s.attemptId, &s.claim.transferId, s.sessionId);
            return;
        }
        if (rep.error == E::Ok)
        {
            // alreadyClaimed on a first post / another character: the claim belongs to another admission. Never a
            // session from it, and no release here (its fence may be the primary admission's).
            s.leaseHeld = false;
            printf("[TRANSFER] session %u: claim refused (receipt not owned by this admission)\n", s.sessionId);
            SendTransferResult(session, TransferStatus::Refused, s.attemptId, nullptr, 0);
            return;
        }
        if (!s.adm.Terminal())
        {
            s.retryable = true;
            printf("[TRANSFER] session %u: claim %s: retry later\n", s.sessionId, mmo::persist::ToString(rep.error));
            SendTransferResult(session, TransferStatus::RetryLater, s.attemptId, nullptr, 0);
            return;
        }
        printf("[TRANSFER] session %u: claim failed: %s\n", s.sessionId, mmo::persist::ToString(rep.error));
        SendTransferResult(session, ClaimStatusOf(rep.error), s.attemptId, nullptr, 0);
    }

    void OnTransferFinalizeReply(uint64_t id, TransferSlot& s, const mmo::persist::Reply& rep, const std::shared_ptr<NetworkSession>& session)
    {
        using E = mmo::persist::Error;
        const uint32_t sid = s.sessionId;
        if (!s.adm.OnFinalizeReply(rep.error))
        {
            if (rep.error == E::NotOwner || rep.error == E::LeaseExpired) s.leaseHeld = false;  // the worker dropped it
            printf("[TRANSFER] session %u: finalize failed: %s: closing (normal re-authentication)\n", sid,
                mmo::persist::ToString(rep.error));
            SendTransferResult(session, TransferStatus::Refused, s.attemptId, nullptr, 0);
            CloseTransferSession(session);  // releases a still-held lease once
            return;
        }
        // Finalized: read the authoritative row + guild (the claim did not read the guild) so the world entry is the
        // exact normal-select path with a definitive guild state. Nothing of the world is sent before this answers.
        const mmo::persist::Ticket t = nextTicket++;
        if (!persistence->PostReload(t, s.claim.character.id))
        {
            printf("[TRANSFER] session %u: entry read not posted (budget): closing\n", sid);
            SendTransferResult(session, TransferStatus::Refused, s.attemptId, nullptr, 0);
            CloseTransferSession(session);
            return;
        }
        s.inflight = t;
        transferRpc[t] = id;
    }

    void OnTransferEntryReply(uint64_t id, TransferSlot& s, const mmo::persist::Reply& rep, const std::shared_ptr<NetworkSession>& session)
    {
        using E = mmo::persist::Error;
        const uint32_t sid = s.sessionId;
        if (rep.error != E::Ok || rep.character.id != s.claim.character.id || !s.adm.TakeWorldEntry())
        {
            printf("[TRANSFER] session %u: entry read failed: %s: closing (normal re-authentication)\n", sid,
                mmo::persist::ToString(rep.error));
            SendTransferResult(session, TransferStatus::Refused, s.attemptId, nullptr, 0);
            CloseTransferSession(session);  // releases the still-held lease once
            return;
        }
        const mmo::persist::Reply c = s.claim;
        const std::array<uint8_t, 16> attempt = s.attemptId;
        if (onlineAccounts.count(c.account) || PlayerManager::GetInstance().GetPlayer(sid))
        {
            printf("[TRANSFER] session %u: account %lld already online: refused\n", sid, (long long)c.account);
            SendTransferResult(session, TransferStatus::Refused, attempt, nullptr, 0);
            CloseTransferSession(session);
            return;
        }
        // World entry exactly like a normal select, from the authoritative row + guild just read.
        GmForgetSession(sid);
        PlayerEntity* player = PlayerManager::GetInstance().CreatePlayer(sid, sid);
        player->accountDbId = c.account;
        player->gmLevel = (uint8_t)((c.gmLevel >= 1 && c.gmLevel <= mmo::persist::kMaxGmLevel) ? c.gmLevel : 0);
        mmo::platform::CopyStr(player->name, c.character.name.c_str());
        onlineAccounts[c.account] = sid;
        session->MarkAuthenticated();
        s.leaseHeld = false;  // the session owns the lease now: normal logout saves and releases it
        transferSlotOf.erase(sid);
        transferSlots.erase(id);  // `s` is gone from here on
        mmo::persist::Reply sel = rep;  // character + guildId / guildExists / guild (definitive: rep.error == Ok)
        sel.kind = mmo::persist::Reply::Kind::SelectOrCreate;
        sel.ticket = 0;
        sel.error = E::Ok;
        sel.guildError = E::Ok;
        sel.created = false;
        sel.account = c.account;
        sel.leaseEpoch = c.leaseEpoch;
        // Agreed order (Qt contract): TransferResult Complete FIRST, then exactly the packets a normal select sends
        // (CompleteSelectOrCreate unchanged); nothing of the world precedes Complete. The claim already checked the
        // row's map == this map, so a refusal inside (invalid stored row) is the only post-Complete failure: the
        // session is then closed and the client falls back to normal login.
        SendTransferResult(session, TransferStatus::Complete, attempt, &c.transferId, sid);
        CompleteSelectOrCreate(session, sel);
        if (!player->characterCreated)
        {
            printf("[TRANSFER] session %u: world entry refused after finalize: closing\n", sid);
            portalClosing[sid] = mmo::platform::NowMs() + kPortalCloseGraceMs;  // lease already released inside
            return;
        }
        transferStats.entered++;
        LagCompEpisodeReset(sid);  // destination admission starts a new world episode
        printf("[TRANSFER] session %u: character %lld entered the world by transfer\n", sid, (long long)player->characterDbId);
    }

    // Pre-world deadline (from the first claim, never reset): close the session; the lease is released once.
    void PumpTransferAdmissions(uint64_t now)
    {
        if (transferSlots.empty()) return;
        std::vector<uint32_t> expired;
        for (auto& kv : transferSlots)
            if (!kv.second.detached && kv.second.adm.Tick(now)) expired.push_back(kv.second.sessionId);
        for (uint32_t sid : expired)
        {
            auto own = transferSlotOf.find(sid);
            if (own == transferSlotOf.end()) continue;
            auto it = transferSlots.find(own->second);
            if (it == transferSlots.end()) continue;
            const std::array<uint8_t, 16> attempt = it->second.attemptId;
            printf("[TRANSFER] session %u: admission deadline passed before world entry: closing\n", sid);
            if (auto session = NetworkManager::GetInstance().GetSession(sid))
            {
                SendTransferResult(session, TransferStatus::Refused, attempt, nullptr, 0);
                CloseTransferSession(session);
            }
            else
                DetachTransferSlot(sid);
        }
    }

    // S2C1037 before the 421: only to a capable session (the caller already authorized the owned character).
    void SendWrongMapHint(const std::shared_ptr<NetworkSession>& session, uint32_t mapId)
    {
        if (!portalCapable.count(session->sessionId) || mapId == 0) return;
        const mmo::store::RegionKey r = mmo::core::world::RegionOf(mapId);
        S2C_WrongMapHint h{};
        h.world = r.world;
        h.map = (uint32_t)r.map;
        h.region = r.region;
        if (PortalRules::Valid(h)) SendPacket(session, PacketType::S2C_WrongMapHint, &h, sizeof(h));
    }

protected:
    // Delivery of a freshly issued ticket (the ONLY place the secret leaves Core). `h` is wiped right after the call:
    // an override must copy what it sends into the transport buffer and keep nothing else. The default sends S2C1036
    // MapTransfer and closes the session once the frame left the transport queue. Tests may override it (or observe
    // it through the test seam, which runs before the send).
    virtual void OnTransferTicketReady(const std::shared_ptr<NetworkSession>& session, const mmo::core::transfer::TransferHandoff& h)
    {
#ifdef MMO_GAMESERVER_TEST_SEAM
        if (testOnTransferTicketReady) testOnTransferTicketReady(session->sessionId, h);
#endif
        SendMapTransfer(session, h);
    }
private:
    // Builds, validates and queues S2C1036; every local copy of the secret (message, frame) is wiped (volatile) on
    // every path. Not attested at send time / invalid payload: nothing is sent, the session still closes (the character
    // already lives on the destination: normal re-authentication). Never logs the ticket, its hash or the transfer id.
    bool SendMapTransfer(const std::shared_ptr<NetworkSession>& session, const mmo::core::transfer::TransferHandoff& h)
    {
        namespace tr = mmo::core::transfer;
        const uint32_t sid = session->sessionId;
        const uint64_t now = mmo::platform::NowMs();
        bool sent = false;
        if (SessionIngress(*session) != mmo::net::IngressSecurity::FrontendTlsAttested)
            printf("[PORTAL] session %u: MapTransfer aborted (ingress not attested at send time)\n", sid);
        else
        {
            S2C_MapTransfer msg{};
            msg.version = PortalRules::Version;
            memcpy(msg.transferId, h.transferId.data(), sizeof(msg.transferId));
            msg.world = h.destination.world;
            msg.map = h.destination.map;
            msg.region = h.destination.region;
            static_assert(sizeof(msg.ticket) == std::tuple_size<tr::Secret>::value, "ticket size");
            memcpy(msg.ticket, h.secret.data(), sizeof(msg.ticket));
            const uint64_t elapsed = now >= h.issuedAtMs ? now - h.issuedAtMs : 0;
            const uint64_t ttl = mmo::persist::kTransferTicketTtlMs;
            msg.remainingMs = elapsed < ttl ? (uint32_t)(ttl - elapsed) : 0;
            if (!PortalRules::Valid(msg))
                printf("[PORTAL] session %u: MapTransfer aborted (payload failed validation)\n", sid);
            else
            {
                char frame[sizeof(PacketHeader) + sizeof(S2C_MapTransfer)];
                PacketHeader header{};
                header.type = PacketType::S2C_MapTransfer;
                header.size = (uint32_t)sizeof(msg);
                memcpy(frame, &header, sizeof(header));
                memcpy(frame + sizeof(header), &msg, sizeof(msg));
                metrics.Out(1, sizeof(frame));
                FlushPendingChatFor(session);
                session->QueueSend(frame, sizeof(frame));  // copying overload: the transport owns its own copy
                tr::Wipe(reinterpret_cast<uint8_t*>(frame), sizeof(frame));
                sent = true;
            }
            tr::Wipe(reinterpret_cast<uint8_t*>(&msg), sizeof(msg));
        }
        printf("[PORTAL] session %u: MapTransfer %s; closing after the transport queue drains\n", sid, sent ? "queued" : "not sent");
        portalClosing[sid] = now + kPortalCloseGraceMs;
        return sent;
    }

    // Transports that report their queued bytes close as soon as the MapTransfer left; others (test fakes) at once.
    template <typename S>
    static auto QueuedBytesOf(const S& s, int) -> decltype(size_t(s.QueuedSendBytes())) { return s.QueuedSendBytes(); }
    template <typename S>
    static size_t QueuedBytesOf(const S&, long) { return 0; }

    void PumpPortalClosing(uint64_t now)
    {
        if (portalClosing.empty()) return;
        std::vector<uint32_t> due;
        for (auto it = portalClosing.begin(); it != portalClosing.end();)
        {
            auto session = NetworkManager::GetInstance().GetSession(it->first);
            if (!session) { it = portalClosing.erase(it); continue; }
            if (QueuedBytesOf(*session, 0) == 0 || now >= it->second) due.push_back(it->first);
            ++it;
        }
        for (uint32_t sid : due)
        {
            portalClosing.erase(sid);
            if (auto session = NetworkManager::GetInstance().GetSession(sid)) {
                printf("[NETCLOSE] session %u reason=portal-closing-drained\n", sid);
                HandleLogout(session, nullptr, 0);
            }
        }
    }

private:

    void HandleHeartbeat(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        session->lastHeartbeat = mmo::platform::NowMs();
        uint8_t ack = 1;
        SendPacket(session, PacketType::S2C_HeartbeatAck, &ack, sizeof(ack));
    }

    void HandleLogout(std::shared_ptr<NetworkSession> session, const char* data, size_t size)
    {
        FlushPendingChatFor(session);
        pendingNormalChat.Forget(session);
        EndSocialSession(session->sessionId);  // ForgetRecipient with this session's token
        ForgetMotion(session->sessionId);
        partyPeers.erase(session->sessionId);  // Party v1 capability, request cache and limiter end with the session
        TownEnd(session->sessionId, TownServicesWire::CloseReason::Disconnected);
        townEqSnap.erase(session->sessionId);  // lane eqsnap
        auto* player = PlayerManager::GetInstance().GetPlayer(session->sessionId);
        GuildInviteSessionEnded(session, player);  // guild invite v1: capability + every invite sent or held
        if (player)
        {
            printf("[LOGOUT] Player '%s' (session %u) logging out\n", player->name, session->sessionId);

            if (player->guildId > 0)
            {
                GuildManager::GetInstance().SetMemberSession(player->guildId, player->characterDbId, 0);
            }

            // R-39 Phase 0: disconnect / crash / normal logout keep the party for the offline grace; a portal exit
            // (committed: the character is on another map) still leaves at once (P1 fixes portals).
            if (portalCommitted.count(session->sessionId)) PartyOffline(player->characterDbId);
            else PartyGoOffline(player->characterDbId);
            PortalOnLogout(session->sessionId, *player);  // before the save: an in-flight issue keeps the lease
            SaveCharacter(session->sessionId, *player);  // dropped by SaveCoordinator if the lease was lost
            if (player->characterCreated && player->characterDbId != 0 &&
                !PortalBlocksPersistence(session->sessionId, player->characterDbId))
                saves->ReleaseWhenSaved(player->characterDbId, player->accountDbId);  // after the final save is ACKed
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
            sentStats.erase(session->sessionId);
            hpTracker.Forget(session->sessionId);
            itemViews.erase(session->sessionId);
            PlayerManager::GetInstance().RemovePlayer(session->sessionId);
        }
        pendingRespawns.erase(session->sessionId);  // a deferred respawn intent never outlives its session
        GmForgetSession(session->sessionId);  // hide/rate state ends with the session (god/speed died with the entity)
        ForgetPortalSession(session->sessionId);

        session->Disconnect();
    }

    void SendMapData(std::shared_ptr<NetworkSession> session)
    {
        struct MapTileData
        {
            uint8_t tileType;
        };

        const int W = world::g_width, H = world::g_height;
        S2C_MapData mapHeader{};
        mapHeader.mapId = mapContext.mapId;
        mapHeader.width = W;
        mapHeader.height = H;
        // The legacy protocol ships the whole map as one packet. Large load-test worlds would exceed the per-session
        // outbound budget, so they send the header only (tileCount 0); chunked/procedural map transfer is protocol v2.
        const bool expandedDump = edinburghOutskirtsEnabled && OutskirtsSessionAccepted(session) &&
            EdinburghOutskirtsLayout::IsExpanded(mapContext.mapId,W,H);
        const bool dump = expandedDump || (size_t)W * (size_t)H <= LEGACY_TILE_DUMP_MAX;
        mapHeader.tileCount = dump ? W * H : 0;
        SendPacket(session, PacketType::S2C_MapData, &mapHeader, sizeof(mapHeader));
        if (!dump) return;

        std::vector<MapTileData> tiles((size_t)W * H);
        for (int y = 0; y < H; y++)
        {
            for (int x = 0; x < W; x++)
            {
                // lane edin: same per-map tile source as the collision/pathing/spawn grids (map 3 = Edinburgh layout).
                tiles[(size_t)y * W + x].tileType = mmo::world::MapTile(mapContext.mapId, x, y, W, H);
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
                S2C_MonsterSpawn spawn{};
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
        // Schema16 E2: Exp16 always uses S2C 1050 ExpUpdate64 (curve-16 requirement), never the Legacy u32 packet.
        if (expProfile == mmo::store::ExperienceProfile::Exp16)
        {
            GameplayV2Wire::ExpUpdate v;
            v.current = player->exp;
            v.required = RequiredExpOf(*player);
            v.level = player->level;
            Exp16WireDispatch::ExpFrame f;
            if (Exp16WireDispatch::PrepareExp(Exp16Context(session), v, f)) QueueWideFrame(session, f.bytes);
            else exp16Wire.refused++;
            return;
        }

        S2C_ExpUpdate expUpdate{};
        expUpdate.currentExp = mmo::exp64::CheckedV15ExpU32(player->exp, "S2C_ExpUpdate.currentExp");
        expUpdate.requiredExp = mmo::exp64::CheckedV15ExpU32(player->GetRequiredExp(), "S2C_ExpUpdate.requiredExp");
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
