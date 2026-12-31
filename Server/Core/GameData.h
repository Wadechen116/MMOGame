#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "../Items/Mounts.h"
#include "../Items/ItemCatalog.h"  // lane catinfo: town catalog stat fallback (town ON only)
#include "../Platform/Platform.h"
#include <cstring>
#include <Protocol.h>
#include <GameTypes.h>
#include <Constants.h>
#include <MovementRules.h>
#include <EdinburghOutskirtsLayout.h>
#include <ExperienceProgressionRules.h>
#include "VitalsCore.h"
#include <SpawnPlacement.h>  // Server/World: shared standable-placement rule (lane spawn-placement)
#include <string>
#include <vector>
#include <unordered_map>
#include <mutex>
#include <memory>
#include <functional>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <limits>

// ---- EXP64 preparation (type-only; docs/design/exp64-backend-review.md) ----
// Server EXP values are uint64 internally, but the live profile is still schema v15 / Build1: the effective
// EXP domain is [0, kV15ExpCap] = [0, UINT32_MAX], the curve is the legacy one and MAX_LEVEL stays 100. Every
// conversion back to a uint32 wire/DB-facing field goes through CheckedV15ExpU32, which can never fail while the
// cap is UINT32_MAX; if the cap is ever raised without Build2/schema16 it fails loudly instead of truncating.
namespace mmo::exp64 {
inline constexpr uint64_t kV15ExpCap = ExperienceProgressionRules::LegacyExperienceCap;
static_assert(kV15ExpCap == (uint64_t)(std::numeric_limits<uint32_t>::max)(),
              "v15/Build1 EXP cap must stay UINT32_MAX until schema16+Build2 (narrowing below relies on it)");
static_assert(kV15ExpCap <= (uint64_t)(std::numeric_limits<int64_t>::max)(), "v15 cap must fit signed DB storage");

[[noreturn]] inline void ExpNarrowFailure(uint64_t v, const char* site)
{
    std::fprintf(stderr, "[FATAL] EXP %llu exceeds the v15/Build1 uint32 domain at %s; refusing to truncate\n",
                 (unsigned long long)v, site);
    std::fflush(stderr);
    std::abort();
}
// Checked narrowing to a uint32 wire/legacy field. Never saturates, never truncates.
inline uint32_t CheckedV15ExpU32(uint64_t v, const char* site)
{
    if (v > kV15ExpCap) ExpNarrowFailure(v, site);
    return (uint32_t)v;
}
// Checked widening from a signed in-process/DB value (PendingKill::exp, CharacterRecord::exp).
inline uint64_t CheckedV15ExpFromI64(int64_t v, const char* site)
{
    if (v < 0 || (uint64_t)v > kV15ExpCap) ExpNarrowFailure((uint64_t)v, site);
    return (uint64_t)v;
}
inline int64_t CheckedV15ExpToI64(uint64_t v, const char* site)
{
    if (v > kV15ExpCap) ExpNarrowFailure(v, site);
    return (int64_t)v;
}
// Legacy threshold for `level`: floor(100*1.5^(level-1)) for levels 1..44 (bit-identical to the historical
// (uint32_t)(EXP_BASE*pow(EXP_MULTIPLIER, level-1)), proven in exp64_prep_cases.h), and the historical uint32 cap
// from level 45 on, where the old double->uint32 conversion was undefined behaviour. This is the explicit legacy
// reference curve of ExperienceProgressionRules, not the approved cubic curve.
inline uint64_t LegacyRequiredExp(uint32_t level)
{
    static_assert(EXP_BASE == 100, "legacy reference curve is floor(100*1.5^(L-1)); EXP_MULTIPLIER==1.5 is checked by exp64_prep_cases.h");
    static const ExperienceProgressionRules::Curve curve =
        ExperienceProgressionRules::BuildLegacyReferenceCappedCurve((std::size_t)MAX_LEVEL);
    if (level == 0) return 66;  // historical value of (uint32_t)(100*1.5^-1); level 0 is never loaded (ApplyRecord)
    if (level > (uint32_t)MAX_LEVEL) return kV15ExpCap;  // old formula: UB above level 44; v15 cap
    const auto t = curve.ThresholdFor(level);
    if (!t || *t > kV15ExpCap) ExpNarrowFailure(t ? *t : 0, "LegacyRequiredExp");
    return *t;
}
// Kill-reward addition, identical to the world store's committed sum (exp-store-memory-fix): CommitKill writes
// characters.exp = min(cap, cur + reward) (WorldStoreCommon.h CheckedCappedRewardSum, bound-before-add), and
// OnKillReply applies the same reward in memory (DecideGrantApply InMemory). This is the SAME capped sum, never
// the historical uint32 wrap (which made memory, and then the save, disagree with the committed row: L1, exp
// UINT32_MAX-5, +10 gave exp 4 in memory while the DB held UINT32_MAX). Scope: this fixes the arithmetic only.
// It does NOT make memory equal the committed row in general: memVersion == expectedBefore does not prove memory
// still holds the row CommitKill summed (RespawnPlayer deducts exp and saves without bumping dataVersion, and the
// respawn path had no WorldGrantBusy refusal). That race is fixed by ordering (r3, Codex 047 fix A): a respawn waits
// until the published grant and its reload complete (GameServer RespawnBlockedByGrant; gameserver_combat_tests
// RunRespawnRace, hard-checked).
// Inputs outside the v15 domain are refused loudly (never capped), like the store refuses out-of-profile rows.
inline uint64_t V15CappedRewardSum(uint64_t current, uint64_t amount)
{
    if (current > kV15ExpCap) ExpNarrowFailure(current, "V15CappedRewardSum.current");
    if (amount > kV15ExpCap) ExpNarrowFailure(amount, "V15CappedRewardSum.amount");
    return amount > kV15ExpCap - current ? kV15ExpCap : current + amount;
}
} // namespace mmo::exp64

struct ItemData;
bool GetItemData(uint32_t itemId, ItemData& out);

struct PlayerStats
{
    int32_t maxHp;
    int32_t maxMp;
    int32_t attack;
    int32_t defense;
    float critChance;
    float critDamage;

    PlayerStats()
        : maxHp(100), maxMp(50), attack(10), defense(5)
        , critChance(CRIT_CHANCE_BASE), critDamage(CRIT_DAMAGE_MULTIPLIER)
    {}
};

struct InventorySlot
{
    uint32_t itemId;
    uint32_t quantity;

    InventorySlot() : itemId(0), quantity(0) {}
};

struct EquipSlot
{
    uint32_t itemId;

    EquipSlot() : itemId(0) {}
};

struct SkillInfo
{
    uint32_t skillId;
    uint64_t lastUsedTime;
    uint32_t level;

    SkillInfo() : skillId(0), lastUsedTime(0), level(1) {}
};

struct PlayerEntity
{
    uint32_t sessionId;
    uint32_t accountId;      // legacy in-memory id (unused for persistence)
    int64_t accountDbId = 0;   // persistent account id (Persistence)
    int64_t dataVersion = 0;    // characters.data_version of the loaded/last-merged DB state
    int64_t characterDbId = 0; // persistent character id, 0 until selected/created
    char name[MAX_NAME_LENGTH];
    CharacterClass characterClass;
    uint16_t level;
    uint64_t exp;   // EXP64 prep: uint64 type, v15 domain [0, UINT32_MAX] (mmo::exp64)
    uint32_t gold;
    float x;
    float y;
    int32_t hp;
    int32_t mp;
    PlayerStats baseStats;
    PlayerStats currentStats;
    InventorySlot inventory[MAX_INVENTORY_SLOTS];
    EquipSlot equipment[MAX_EQUIP_SLOTS];
    std::vector<SkillInfo> skills;
    uint32_t guildId;
    uint64_t lastAttackTime;
    MovementRules::Budget movement;
    // Authoritative hp/mp/dead state (VitalsCore.h). hp/mp above are mirrors that the wire/save code reads; GameServer
    // writes them only from `vitals` (vitals::Init at login, ApplyHp/ApplyMp/SetMax/TryRespawn afterwards).
    mmo::core::vitals::Vitals vitals;
    bool characterCreated;
    bool isInDungeon;
    uint8_t dungeonType;
    // GM state (GmCommands). gmLevel: from gm_accounts at login (0 = not a GM). The rest is memory-only and dies
    // with this entity (logout / session end; CreatePlayer assigns a fresh PlayerEntity on any reuse).
    uint8_t gmLevel = 0;
    bool gmGod = false;      // hp/mp never decrease
    bool gmHidden = false;   // invisible to non-GM observers, never targeted by monsters
    float gmSpeed = 1.0f;    // movement validation multiplier (1..10)
    mmo::items::MountState mount;  // lane p4mount: mount state; movement allowance via MountedMoveSpeed

    PlayerEntity()
        : sessionId(0), accountId(0), characterClass(CharacterClass::Warrior)
        , level(1), exp(0), gold(0), x(50), y(50)
        , guildId(0), lastAttackTime(0), characterCreated(false), isInDungeon(false), dungeonType(0)
    {
        std::memset(name, 0, sizeof(name));
        hp = baseStats.maxHp;
        mp = baseStats.maxMp;
    }

    uint64_t GetRequiredExp() const
    {
        return mmo::exp64::LegacyRequiredExp(level);
    }

    void RecalculateStats()
    {
        currentStats = baseStats;
        currentStats.maxHp = baseStats.maxHp + (level - 1) * HP_PER_LEVEL;
        currentStats.maxMp = baseStats.maxMp + (level - 1) * MP_PER_LEVEL;
        currentStats.attack = baseStats.attack + (level - 1) * ATK_PER_LEVEL;
        currentStats.defense = baseStats.defense + (level - 1) * DEF_PER_LEVEL;

        for (int i = 0; i < MAX_EQUIP_SLOTS; i++)
        {
            if (equipment[i].itemId > 0)
            {
                ApplyItemBonus(equipment[i].itemId);
            }
        }

        if (hp > currentStats.maxHp) hp = currentStats.maxHp;
        if (mp > currentStats.maxMp) mp = currentStats.maxMp;
    }

    void ApplyItemBonus(uint32_t itemId);

    bool CanAttack() const
    {
        return (mmo::platform::NowMs() - lastAttackTime) >= PLAYER_ATTACK_COOLDOWN_MS;
    }

    int32_t CalculateDamage(bool& isCritical)
    {
        isCritical = ((float)rand() / RAND_MAX) < currentStats.critChance;
        float multiplier = isCritical ? currentStats.critDamage : 1.0f;
        float variance = 0.9f + ((float)rand() / RAND_MAX) * 0.2f;
        return (int32_t)(currentStats.attack * multiplier * variance);
    }

    void GainExp(uint64_t amount)
    {
        // The store's committed sum (no wrap); the legacy level-up loop below is unchanged.
        exp = mmo::exp64::V15CappedRewardSum(exp, amount);
        while (exp >= GetRequiredExp() && level < MAX_LEVEL)
        {
            exp -= GetRequiredExp();
            level++;
            RecalculateStats();
            hp = currentStats.maxHp;
            mp = currentStats.maxMp;
        }
    }

    int FindEmptyInventorySlot() const
    {
        for (int i = 0; i < MAX_INVENTORY_SLOTS; i++)
        {
            if (inventory[i].itemId == 0)
                return i;
        }
        return -1;
    }
};

struct MonsterEntity
{
    uint32_t id;
    MonsterType type;
    float x;
    float y;
    uint16_t level;
    int32_t hp;
    int32_t maxHp;
    int32_t attack;
    int32_t defense;
    uint64_t expReward;  // EXP64 prep: uint64 type, values unchanged (spawn table)
    uint32_t goldReward;
    bool isAlive;
    uint64_t lastAttackTime;
    uint64_t respawnTime;
    uint32_t aggroTarget;
    float aggroX;
    float aggroY;
    float patrolX;
    float patrolY;
    uint64_t lastMoveTime;
    // Only explicit Edinburgh field spawns use this policy; GM/legacy monsters
    // keep their existing AI even when the expanded map is enabled.
    bool edinburghBeginner = false;

    MonsterEntity()
        : id(0), type(MonsterType::Slime), x(0), y(0), level(1)
        , hp(50), maxHp(50), attack(5), defense(2)
        , expReward(10), goldReward(5), isAlive(true)
        , lastAttackTime(0), respawnTime(0), aggroTarget(0)
        , aggroX(0), aggroY(0), patrolX(0), patrolY(0)
        , lastMoveTime(0)
    {}

    bool CanAttack() const
    {
        return !edinburghBeginner && (mmo::platform::NowMs() - lastAttackTime) >= MONSTER_ATTACK_COOLDOWN_MS;
    }

    void Reset(uint32_t newId)
    {
        id = newId;
        hp = maxHp;
        isAlive = true;
        lastAttackTime = 0;
        respawnTime = 0;
        aggroTarget = 0;
    }
};

struct DroppedItem
{
    uint32_t id;
    uint32_t itemId;
    float x;
    float y;
    uint64_t dropTime;
    bool isPicked;

    DroppedItem() : id(0), itemId(0), x(0), y(0), dropTime(0), isPicked(false) {}
};

struct GuildMember
{
    int64_t characterDbId = 0;  // persistent identity
    uint32_t playerId;          // session id while online, 0 when offline
    char name[MAX_NAME_LENGTH];
    GuildRank rank;
    uint16_t level;
    bool isOnline;

    GuildMember() : playerId(0), rank(GuildRank::Member), level(1), isOnline(false)
    {
        std::memset(name, 0, sizeof(name));
    }
};

struct Guild
{
    uint32_t id;
    char name[MAX_NAME_LENGTH];
    uint32_t masterId;
    std::vector<GuildMember> members;
    uint16_t level;
    uint32_t exp;
    uint64_t createTime;

    Guild() : id(0), masterId(0), level(1), exp(0), createTime(0)
    {
        std::memset(name, 0, sizeof(name));
    }

    bool IsFull() const { return members.size() >= MAX_GUILD_MEMBERS; }

    bool AddMember(const GuildMember& member)
    {
        if (IsFull()) return false;
        members.push_back(member);
        return true;
    }

    void RemoveMember(uint32_t playerId)
    {
        members.erase(
            std::remove_if(members.begin(), members.end(),
                [playerId](const GuildMember& m) { return m.playerId == playerId; }),
            members.end());
    }

    GuildMember* FindMember(uint32_t playerId)
    {
        for (auto& m : members)
        {
            if (m.playerId == playerId) return &m;
        }
        return nullptr;
    }
};

class PlayerManager
{
public:
    static PlayerManager& GetInstance()
    {
        static PlayerManager instance;
        return instance;
    }

    PlayerEntity* GetPlayer(uint32_t sessionId)
    {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        auto it = players.find(sessionId);
        if (it != players.end())
            return &it->second;
        return nullptr;
    }

    PlayerEntity* CreatePlayer(uint32_t sessionId, uint32_t accountId)
    {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        players[sessionId] = PlayerEntity();
        players[sessionId].sessionId = sessionId;
        players[sessionId].accountId = accountId;
        return &players[sessionId];
    }

    void RemovePlayer(uint32_t sessionId)
    {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        players.erase(sessionId);
    }

    void ForEachPlayer(std::function<void(uint32_t, PlayerEntity&)> callback)
    {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        for (auto& pair : players)
        {
            callback(pair.first, pair.second);
        }
    }

    size_t GetPlayerCount()
    {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        return players.size();
    }

    void ForEachPlayerInRange(float x, float y, float range,
        std::function<void(uint32_t, PlayerEntity&)> callback, uint32_t excludeId = 0)
    {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        for (auto& pair : players)
        {
            if (pair.first == excludeId) continue;
            float dx = pair.second.x - x;
            float dy = pair.second.y - y;
            if (dx * dx + dy * dy <= range * range)
            {
                callback(pair.first, pair.second);
            }
        }
    }

private:
    std::unordered_map<uint32_t, PlayerEntity> players;
    std::recursive_mutex mutex;

    PlayerManager() {}
};

// Runtime world size (server side). Defaults to the legacy client map (MAP_WIDTH x MAP_HEIGHT); load tests
// may enlarge it with --map-size. Set once at startup before any entity exists; read-only afterwards.
namespace world {
inline int g_width = MAP_WIDTH;
inline int g_height = MAP_HEIGHT;
inline float W() { return (float)g_width; }
inline float H() { return (float)g_height; }
}

class MonsterManager
{
public:
    static MonsterManager& GetInstance()
    {
        static MonsterManager instance;
        return instance;
    }
    // Monster respawn delay. Product: RESPAWN_TIME_MS (5 s). Only the test-fixture flag --fixture-monster-respawn-ms
    // changes it (R-30: lets an acceptance harness hold a dead life deterministically on a slow host).
    uint64_t respawnMs = RESPAWN_TIME_MS;

    // maxMonsters < 0: full spawn table; otherwise at most that many (test fixtures, e.g. 0 = no monsters).
    // Lane p1town: set (before Initialize) when this process serves a safe map (mmo::world::town::IsSafeMap): no
    // monster spawns, and every player on the map is untargetable (no aggro, chase or monster attack).
    static inline bool wholeMapSafe = false;
    // Explicit startup opt-in only. GameServer binds this to town/map3/600x600.
    static inline bool edinburghBeginnerMode = false;
    static constexpr std::size_t EdinburghBeginnerCount = 512;
    static bool CanAggro(const MonsterEntity& monster)
    { return !wholeMapSafe && !monster.edinburghBeginner; }

    void Initialize(int maxMonsters = -1)
    {
        nextMonsterId = 1;
#ifndef TOWN_MUTANT_SPAWN_MONSTERS
        if (wholeMapSafe) maxMonsters = 0;  // safe map: never any monster, whatever --monsters says
#endif
        SpawnInitialMonsters(maxMonsters);
        printf("[MONSTER] Spawned %zu initial monsters\n", monsters.size());
    }

    // Spawn safe zone: monsters never aggro on, chase into, or attack players inside it, and never walk into it.
    static constexpr float SAFE_ZONE_X = 50.0f, SAFE_ZONE_Y = 50.0f, SAFE_ZONE_RADIUS = 10.0f;
    // Speeds in tiles per second (scaled by the real elapsed time, not by tick count).
    // Chase (user rule 2026-12-30): slower than a running player (3.0, escapes) but faster than a walking one (1.5,
    // cannot escape). Server-only; the client's run/walk speeds are ClientQt PLAYER_MOVE_SPEED 3.0 / 1.5.
#ifdef CHASE_MUTANT_RUN_SPEED
    static constexpr float MONSTER_CHASE_SPEED = 3.0f, MONSTER_PATROL_SPEED = 1.5f;  // mutant: old run speed (tests must FAIL)
#else
    static constexpr float MONSTER_CHASE_SPEED = 2.0f, MONSTER_PATROL_SPEED = 1.5f;
#endif

    static bool InSafeZone(float x, float y)
    {
        if (edinburghBeginnerMode)
            return wholeMapSafe || EdinburghOutskirtsLayout::SafePosition(x, y);
        float dx = x - SAFE_ZONE_X, dy = y - SAFE_ZONE_Y;
        return dx * dx + dy * dy < SAFE_ZONE_RADIUS * SAFE_ZONE_RADIUS;
    }

    // Only players that are in the world, alive, not in a dungeon and outside the safe zone can be targeted.
    static bool Targetable(const PlayerEntity& p)
    {
        return !wholeMapSafe && p.characterCreated && p.hp > 0 && !p.isInDungeon && !p.gmHidden && !InSafeZone(p.x, p.y);
    }

    // GM /spawn: appends one monster of the spawn-table type at (x, y) with a new wire id (after every table
    // monster). Not persisted, not in the world ledger: it never respawns and its kill grants nothing.
    // Returns the new wire id, 0 if the type is unknown.
    uint32_t SpawnExtra(MonsterType type, float x, float y)
    {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        for (const auto& s : SpawnTable())
        {
            if (s.type != type) continue;
            MonsterEntity monster;
            monster.id = nextMonsterId++;
            monster.type = s.type;
            monster.level = s.level;
            monster.maxHp = s.hp;
            monster.hp = s.hp;
            monster.attack = s.attack;
            monster.defense = s.defense;
            monster.expReward = s.exp;
            monster.goldReward = s.gold;
            // placement rule: a blocked (x, y) is moved to the nearest standable cell (unresolvable: kept, counted)
            const auto pl = mmo::world::PlaceOrKeep(x, y, TerrainCollision::kMonster);
            if (!pl.ok) mmo::world::placement::LogFailure("monster spawn", x, y, "kept configured point");
            monster.x = pl.x;
            monster.y = pl.y;
            monster.patrolX = pl.x;
            monster.patrolY = pl.y;
            monsters.push_back(monster);
            return monster.id;
        }
        return 0;
    }
    static bool KnownType(uint32_t type)
    {
        for (const auto& s : SpawnTable()) if ((uint32_t)s.type == type) return true;
        return false;
    }

    struct MonsterSpawnInfo
    {
        MonsterType type;
        uint16_t level;
        int32_t hp;
        int32_t attack;
        int32_t defense;
        uint64_t exp;
        uint32_t gold;
        int count;
    };
    static const std::vector<MonsterSpawnInfo>& SpawnTable()
    {
        static const std::vector<MonsterSpawnInfo> spawns = {
            { MonsterType::Slime, 1, 50, 5, 2, 10, 5, 20 },
            { MonsterType::Goblin, 5, 100, 12, 6, 30, 15, 15 },
            { MonsterType::Skeleton, 10, 200, 25, 12, 80, 40, 12 },
            { MonsterType::Orc, 20, 500, 50, 25, 200, 100, 10 },
            { MonsterType::Demon, 40, 1500, 120, 60, 800, 400, 8 },
            { MonsterType::Dragon, 60, 5000, 300, 150, 3000, 1500, 5 },
            { MonsterType::Boss, 80, 20000, 800, 400, 10000, 5000, 2 }
        };
        return spawns;
    }

    struct BeginnerSpawnAnchor { float x, y; };
    // Deterministic, bounded field anchors. The first16 form small clusters
    // beyond the four peaceful bridge approaches; the rest sample the whole
    // 600x600 field evenly. No random draw or replacement inside the city.
    static std::vector<BeginnerSpawnAnchor> BeginnerSpawnAnchors()
    {
        namespace layout = EdinburghOutskirtsLayout;
        std::vector<BeginnerSpawnAnchor> anchors;
        anchors.reserve(EdinburghBeginnerCount);
        const auto eligible = [](float x, float y) {
            if (!std::isfinite(x) || !std::isfinite(y) || x < 0 || y < 0 ||
                x >= float(layout::Width) || y >= float(layout::Height)) return false;
            return layout::IsBeginnerField(int(std::floor(x)), int(std::floor(y))) &&
                mmo::world::StandableHere(x, y, TerrainCollision::kMonster);
        };
        const auto add = [&](float x, float y) {
            if (!eligible(x, y)) return;
            for (const auto& point : anchors) if (point.x == x && point.y == y) return;
            anchors.push_back({x, y});
        };
        for (const int offset : {-6, -2, 2, 6})
            {
                constexpr int depth = 4;
                add(float(layout::SafeArea.left - depth) + 0.5f, float(layout::Plaza.y + offset) + 0.5f);
                add(float(layout::SafeArea.right + depth) + 0.5f, float(layout::Plaza.y + offset) + 0.5f);
                add(float(layout::Plaza.x + offset) + 0.5f, float(layout::SafeArea.top - depth) + 0.5f);
                add(float(layout::Plaza.x + offset) + 0.5f, float(layout::SafeArea.bottom + depth) + 0.5f);
            }
        std::vector<BeginnerSpawnAnchor> candidates;
        for (int y = 0; y < 30; ++y)
            for (int x = 0; x < 30; ++x)
            {
                const float px = 9.5f + 20.0f * float(x), py = 9.5f + 20.0f * float(y);
                if (eligible(px, py)) candidates.push_back({px, py});
            }
        const std::size_t remaining = EdinburghBeginnerCount - anchors.size();
        const std::size_t count = (std::min)(remaining, candidates.size());
        for (std::size_t i = 0; i < count; ++i)
        {
            const auto& point = candidates[i * candidates.size() / count];
            add(point.x, point.y);
        }
        return anchors;
    }

    void Update()
    {
        uint64_t now = mmo::platform::NowMs();
        std::lock_guard<std::recursive_mutex> lock(mutex);
        // Elapsed seconds since the last AI step, clamped so a stall cannot teleport monsters.
        float dt = lastAiTick == 0 ? 0.1f : (float)(now - lastAiTick) / 1000.0f;
        dt = (std::min)((std::max)(dt, 0.0f), 0.25f);
        lastAiTick = now;

        for (auto& monster : monsters)
        {
            if (!monster.isAlive)
            {
                // World authority: a respawn is a new DB life (generation + 1). The gate posts it and returns false;
                // the monster comes back only through Respawn() once the DB committed it.
                if (now >= monster.respawnTime && (!respawnGate || respawnGate(monster)))
                    Respawn(monster);
                continue;
            }

            UpdateMonsterAI(monster, now, dt);
        }
    }

    MonsterEntity* GetMonster(uint32_t monsterId)
    {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        for (auto& monster : monsters)
        {
            if (monster.id == monsterId)
                return &monster;
        }
        return nullptr;
    }

    std::vector<MonsterEntity>& GetMonsters() { return monsters; }

    // Optional (set by the world authority): called when a dead monster's respawn timer is due. Returning false keeps
    // it dead (the caller respawns it later with Respawn()).
    std::function<bool(MonsterEntity&)> respawnGate;
    // Optional (set by GameServer): a monster hit on a player goes through the player's vitals (VitalsCore) and the
    // per-tick HP notification tracker. Unset: the hp is lowered directly (legacy behaviour, standalone tools).
    // monsterId: the attacking monster (D-prep: threaded through, not yet used by any packet or rule).
    std::function<void(uint32_t playerId, PlayerEntity& player, int32_t damage, uint64_t now, uint32_t monsterId)> onPlayerDamaged;

    void Respawn(MonsterEntity& monster)
    {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        monster.Reset(monster.id);
        // placement rule (patrol points are already standable; this also covers restored / legacy anchors)
        const auto pl = mmo::world::PlaceOrKeep(monster.patrolX, monster.patrolY, TerrainCollision::kMonster,
            [](float x, float y) { return !InSafeZone(x, y); });
        if (!pl.ok) mmo::world::placement::LogFailure("monster respawn anchor", monster.patrolX, monster.patrolY, "kept anchor");
        monster.x = monster.patrolX = pl.x;
        monster.y = monster.patrolY = pl.y;
    }

    void DamageMonster(uint32_t monsterId, int32_t damage, uint32_t attackerId)
    {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        for (auto& monster : monsters)
        {
            if (monster.id == monsterId && monster.isAlive)
            {
                int32_t actualDamage = std::max(1, damage - monster.defense / 2);
                monster.hp -= actualDamage;
                monster.aggroTarget = CanAggro(monster) ? attackerId : 0;

                if (monster.hp <= 0)
                {
                    monster.isAlive = false;
                    monster.respawnTime = mmo::platform::NowMs() + respawnMs;
                }
                break;
            }
        }
    }

private:
    std::vector<MonsterEntity> monsters;
    uint32_t nextMonsterId;
    uint64_t lastAiTick = 0;
    std::recursive_mutex mutex;

    // Moves toward (tx, ty) by at most step tiles; refuses steps that would enter the safe zone.
    // Placement rule (lane spawn-placement): the end point must be standable for the monster mask; otherwise the x-only
    // and then the y-only part of the step is tried (axis slide), else the monster stays. A monster that already stands
    // on blocked terrain (legacy state) may step anywhere standable. No RNG.
    static void StepToward(MonsterEntity& m, float tx, float ty, float step)
    {
        float dx = tx - m.x, dy = ty - m.y;
        float dist = sqrt(dx * dx + dy * dy);
        if (dist <= 0.01f) return;
        float s = (std::min)(step, dist);
        float nx = m.x + dx / dist * s, ny = m.y + dy / dist * s;
        if (InSafeZone(nx, ny)) return;
        constexpr std::uint8_t kMask = TerrainCollision::kMonster;
        if (!mmo::world::StandableHere(nx, ny, kMask))
        {
            if (!InSafeZone(nx, m.y) && nx != m.x && mmo::world::StandableHere(nx, m.y, kMask)) ny = m.y;
            else if (!InSafeZone(m.x, ny) && ny != m.y && mmo::world::StandableHere(m.x, ny, kMask)) nx = m.x;
            else { mmo::world::placement::g_stats.stepRefused++; return; }
            mmo::world::placement::g_stats.stepSlid++;
        }
        m.x = nx;
        m.y = ny;
    }

    void SpawnInitialMonsters(int maxMonsters)
    {
        if (edinburghBeginnerMode)
        {
            const auto& weakest = SpawnTable().front();
            for (const auto& point : BeginnerSpawnAnchors())
            {
                if (maxMonsters >= 0 && (int)monsters.size() >= maxMonsters) return;
                MonsterEntity monster;
                monster.id = nextMonsterId++;
                monster.type = weakest.type; monster.level = weakest.level;
                monster.hp = monster.maxHp = weakest.hp;
                monster.attack = weakest.attack; monster.defense = weakest.defense;
                monster.expReward = weakest.exp; monster.goldReward = weakest.gold;
                monster.x = monster.patrolX = point.x;
                monster.y = monster.patrolY = point.y;
                monster.edinburghBeginner = true;
                monsters.push_back(monster);
            }
            return;
        }
        for (auto& spawn : SpawnTable())
        {
            for (int i = 0; i < spawn.count; i++)
            {
                if (maxMonsters >= 0 && (int)monsters.size() >= maxMonsters) return;
                MonsterEntity monster;
                monster.id = nextMonsterId++;
                monster.type = spawn.type;
                monster.level = spawn.level;
                monster.maxHp = spawn.hp;
                monster.hp = spawn.hp;
                monster.attack = spawn.attack;
                monster.defense = spawn.defense;
                monster.expReward = spawn.exp;
                monster.goldReward = spawn.gold;

                do  // never spawn inside the safe zone
                {
                    monster.x = 10.0f + ((float)rand() / RAND_MAX) * (world::W() - 20);
                    monster.y = 10.0f + ((float)rand() / RAND_MAX) * (world::H() - 20);
                } while (InSafeZone(monster.x, monster.y));
                // placement rule: same rand() consumption as before; only a blocked draw is moved (deterministic)
                const auto pl = mmo::world::PlaceOrKeep(monster.x, monster.y, TerrainCollision::kMonster,
                    [](float x, float y) { return !InSafeZone(x, y); });
                if (!pl.ok) mmo::world::placement::LogFailure("monster random spawn", monster.x, monster.y, "kept draw");
                monster.x = pl.x;
                monster.y = pl.y;
                monster.patrolX = monster.x;
                monster.patrolY = monster.y;

                monsters.push_back(monster);
            }
        }
    }

#ifdef MMO_GAMESERVER_TEST_SEAM
public:
    void StepMonsterAiForTest(MonsterEntity& monster, uint64_t now, float dt) { UpdateMonsterAI(monster, now, dt); }
private:
#endif
    void UpdateMonsterAI(MonsterEntity& monster, uint64_t now, float dt)
    {
        if (monster.edinburghBeginner)
        {
            // Stationary beginner targets never acquire, follow or attack a
            // player, even when an external combat path forced a target ID.
            monster.aggroTarget = 0;
            return;
        }
        if (monster.aggroTarget > 0)
        {
            auto player = PlayerManager::GetInstance().GetPlayer(monster.aggroTarget);
            if (player && Targetable(*player))
            {
                float dx = player->x - monster.x;
                float dy = player->y - monster.y;
                float dist = sqrt(dx * dx + dy * dy);

                if (dist <= ATTACK_RANGE)
                {
                    if (monster.CanAttack())
                    {
                        monster.lastAttackTime = now;
                        int32_t damage = std::max(1, monster.attack - player->currentStats.defense / 2);
                        if (onPlayerDamaged) onPlayerDamaged(monster.aggroTarget, *player, damage, now, monster.id);
                        else player->hp = std::max(0, player->hp - damage);
                    }
                }
                else if (dist < MONSTER_DEAGGRO_RANGE)
                {
                    StepToward(monster, player->x, player->y, MONSTER_CHASE_SPEED * dt);
                }
                else
                {
                    monster.aggroTarget = 0;
                    // leash: anchor at the current position, made standable (placement rule)
                    const auto pl = mmo::world::PlaceOrKeep(monster.x, monster.y, TerrainCollision::kMonster,
                        [](float x, float y) { return !InSafeZone(x, y); });
                    if (pl.ok) { monster.patrolX = pl.x; monster.patrolY = pl.y; }
                    else mmo::world::placement::LogFailure("monster leash anchor", monster.x, monster.y, "kept previous anchor");
                }
            }
            else
            {
                monster.aggroTarget = 0;  // gone, dead, in a dungeon, or reached the safe zone
            }
        }
        else
        {
            if (now - monster.lastMoveTime > 2000)
            {
                monster.lastMoveTime = now;
                const float prevPatrolX = monster.patrolX, prevPatrolY = monster.patrolY;
                float offsetX = ((float)rand() / RAND_MAX - 0.5f) * 5;
                float offsetY = ((float)rand() / RAND_MAX - 0.5f) * 5;
                monster.patrolX = std::max(1.0f, std::min(world::W() - 1, monster.patrolX + offsetX));
                monster.patrolY = std::max(1.0f, std::min(world::H() - 1, monster.patrolY + offsetY));
                // wander target: same two rand() draws as before; a blocked target becomes the nearest standable cell
                const auto pl = mmo::world::PlaceOrKeep(monster.patrolX, monster.patrolY, TerrainCollision::kMonster,
                    [](float x, float y) { return !InSafeZone(x, y); });
                if (pl.ok) { monster.patrolX = pl.x; monster.patrolY = pl.y; }
                else
                {
                    mmo::world::placement::LogFailure("monster wander target", monster.patrolX, monster.patrolY, "kept previous anchor");
                    monster.patrolX = prevPatrolX;
                    monster.patrolY = prevPatrolY;
                }
            }

            StepToward(monster, monster.patrolX, monster.patrolY, MONSTER_PATROL_SPEED * dt);

            auto& playerMgr = PlayerManager::GetInstance();
            playerMgr.ForEachPlayerInRange(monster.x, monster.y, MONSTER_AGGRO_RANGE,
                [&](uint32_t id, PlayerEntity& player) {
                    if (monster.aggroTarget == 0 && Targetable(player))
                    {
                        monster.aggroTarget = id;
                    }
                });
        }
    }
};

class GuildManager
{
public:
    static GuildManager& GetInstance()
    {
        static GuildManager instance;
        return instance;
    }

    // Cache of guilds loaded from the database (Persistence is authoritative; the game thread owns this cache).
    // members: (characterDbId, name, rank, sessionId or 0 if offline).
    struct CachedMember { int64_t characterDbId; std::string name; GuildRank rank; uint32_t sessionId; };

    void Upsert(uint32_t guildId, const char* name, uint32_t masterSessionId, const std::vector<CachedMember>& members)
    {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        Guild& guild = guilds[guildId];
        guild.id = guildId;
        std::memset(guild.name, 0, sizeof(guild.name));
        mmo::platform::CopyStr(guild.name, name);
        guild.masterId = masterSessionId;
        guild.members.clear();
        for (const auto& m : members)
        {
            GuildMember gm;
            gm.characterDbId = m.characterDbId;
            gm.playerId = m.sessionId;
            mmo::platform::CopyStr(gm.name, m.name.c_str());
            gm.rank = m.rank;
            gm.isOnline = m.sessionId != 0;
            guild.members.push_back(gm);
        }
    }

    void Erase(uint32_t guildId)
    {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        guilds.erase(guildId);
    }

    Guild* GetGuild(uint32_t guildId)
    {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        auto it = guilds.find(guildId);
        if (it != guilds.end())
            return &it->second;
        return nullptr;
    }

    // Marks a member online (sessionId) or offline (0) in its cached guild.
    void SetMemberSession(uint32_t guildId, int64_t characterDbId, uint32_t sessionId)
    {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        auto it = guilds.find(guildId);
        if (it == guilds.end()) return;
        for (auto& m : it->second.members)
        {
            if (m.characterDbId != characterDbId) continue;
            m.playerId = sessionId;
            m.isOnline = sessionId != 0;
            if (m.rank == GuildRank::Master) it->second.masterId = sessionId;
        }
    }

    // Removes the character's member entry (and so its session binding) from every cached guild except
    // keepGuildId (0 = from all). Used when the DB says the character belongs elsewhere or nowhere: a stale entry
    // would keep delivering that guild's chat and member updates to a former member.
    // Returns the ids of the guilds it was removed from.
    std::vector<uint32_t> DetachCharacter(int64_t characterDbId, uint32_t keepGuildId)
    {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        std::vector<uint32_t> left;
        for (auto& pair : guilds)
        {
            if (pair.first == keepGuildId) continue;
            Guild& g = pair.second;
            auto it = std::find_if(g.members.begin(), g.members.end(),
                [&](const GuildMember& m) { return m.characterDbId == characterDbId; });
            if (it == g.members.end()) continue;
            if (it->rank == GuildRank::Master) g.masterId = 0;
            g.members.erase(it);
            left.push_back(pair.first);
        }
        return left;
    }

    // Online sessions that receive guild chat from `senderCharacterDbId`, computed only from the cache. Empty if the
    // guild is not cached or the sender is not one of its cached members (no delivery on a stale player.guildId).
    std::vector<uint32_t> ChatRecipients(uint32_t guildId, int64_t senderCharacterDbId)
    {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        std::vector<uint32_t> out;
        auto it = guilds.find(guildId);
        if (it == guilds.end()) return out;
        bool senderIsMember = false;
        for (const auto& m : it->second.members)
            senderIsMember = senderIsMember || m.characterDbId == senderCharacterDbId;
        if (!senderIsMember) return out;
        for (const auto& m : it->second.members)
            if (m.playerId) out.push_back(m.playerId);
        return out;
    }

    void ForEachGuild(std::function<void(Guild&)> callback)
    {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        for (auto& pair : guilds)
        {
            callback(pair.second);
        }
    }

    std::vector<Guild*> GetGuildsForLeaderboard()
    {
        std::lock_guard<std::recursive_mutex> lock(mutex);
        std::vector<Guild*> result;
        for (auto& pair : guilds)
        {
            result.push_back(&pair.second);
        }
        std::sort(result.begin(), result.end(), [](Guild* a, Guild* b) {
            return a->level > b->level || (a->level == b->level && a->exp > b->exp);
        });
        return result;
    }

private:
    std::unordered_map<uint32_t, Guild> guilds;
    uint32_t nextGuildId;
    std::recursive_mutex mutex;

    GuildManager() : nextGuildId(1) {}
};

class ItemDatabase
{
public:
    static ItemDatabase& GetInstance()
    {
        static ItemDatabase instance;
        return instance;
    }

    void Initialize()
    {
        ItemData items[] = {
            { 1, "Rusty Sword", (uint8_t)ItemType::Weapon, (uint8_t)ItemRarity::Common, 5, 0, 0, 0, 50 },
            { 2, "Iron Sword", (uint8_t)ItemType::Weapon, (uint8_t)ItemRarity::Uncommon, 12, 0, 0, 0, 150 },
            { 3, "Steel Blade", (uint8_t)ItemType::Weapon, (uint8_t)ItemRarity::Rare, 25, 0, 0, 0, 500 },
            { 4, "Flame Sword", (uint8_t)ItemType::Weapon, (uint8_t)ItemRarity::Epic, 50, 0, 20, 0, 2000 },
            { 5, "Dragon Slayer", (uint8_t)ItemType::Weapon, (uint8_t)ItemRarity::Legendary, 100, 0, 50, 20, 10000 },
            { 6, "Leather Armor", (uint8_t)ItemType::Armor, (uint8_t)ItemRarity::Common, 0, 5, 10, 0, 80 },
            { 7, "Chain Mail", (uint8_t)ItemType::Armor, (uint8_t)ItemRarity::Uncommon, 0, 12, 25, 0, 250 },
            { 8, "Plate Armor", (uint8_t)ItemType::Armor, (uint8_t)ItemRarity::Rare, 0, 25, 60, 0, 800 },
            { 9, "Dragon Scale", (uint8_t)ItemType::Armor, (uint8_t)ItemRarity::Legendary, 0, 60, 200, 50, 15000 },
            { 10, "Wooden Shield", (uint8_t)ItemType::Shield, (uint8_t)ItemRarity::Common, 0, 3, 5, 0, 40 },
            { 11, "Iron Shield", (uint8_t)ItemType::Shield, (uint8_t)ItemRarity::Uncommon, 0, 8, 15, 0, 120 },
            { 12, "Healing Potion", (uint8_t)ItemType::Potion, (uint8_t)ItemRarity::Common, 0, 0, 0, 0, 20 },
            { 13, "Greater Heal Potion", (uint8_t)ItemType::Potion, (uint8_t)ItemRarity::Uncommon, 0, 0, 0, 0, 80 },
            { 14, "Mana Potion", (uint8_t)ItemType::Potion, (uint8_t)ItemRarity::Common, 0, 0, 0, 0, 30 },
            { 15, "Scroll of Power", (uint8_t)ItemType::Scroll, (uint8_t)ItemRarity::Rare, 10, 0, 0, 0, 300 },
        };

        for (auto& item : items)
        {
            const uint32_t id = item.id;  // ItemData is packed: copy the key instead of binding a misaligned reference
            itemDatabase[id] = item;
        }

        SkillData warriorSkills[] = {
            { 1, "Slash", (uint8_t)SkillType::Attack, 5, 1000, 120, 2.0f },
            { 2, "Whirlwind", (uint8_t)SkillType::Attack, 15, 5000, 180, 3.0f },
            { 3, "War Cry", (uint8_t)SkillType::Buff, 20, 10000, 0, 0 },
            { 4, "Execute", (uint8_t)SkillType::Ultimate, 50, 30000, 350, 2.5f },
        };

        SkillData mageSkills[] = {
            { 5, "Fireball", (uint8_t)SkillType::Attack, 10, 1500, 150, 5.0f },
            { 6, "Ice Storm", (uint8_t)SkillType::Attack, 25, 8000, 200, 6.0f },
            { 7, "Heal", (uint8_t)SkillType::Heal, 15, 3000, 0, 0 },
            { 8, "Meteor", (uint8_t)SkillType::Ultimate, 80, 45000, 500, 8.0f },
        };

        SkillData archerSkills[] = {
            { 9, "Arrow Shot", (uint8_t)SkillType::Attack, 5, 800, 110, 6.0f },
            { 10, "Multi Shot", (uint8_t)SkillType::Attack, 15, 4000, 150, 6.0f },
            { 11, "Eagle Eye", (uint8_t)SkillType::Buff, 10, 15000, 0, 0 },
            { 12, "Rain of Arrows", (uint8_t)SkillType::Ultimate, 40, 25000, 300, 10.0f },
        };

        SkillData assassinSkills[] = {
            { 13, "Backstab", (uint8_t)SkillType::Attack, 8, 1200, 180, 1.5f },
            { 14, "Shadow Step", (uint8_t)SkillType::Buff, 15, 8000, 0, 0 },
            { 15, "Poison Blade", (uint8_t)SkillType::Debuff, 12, 6000, 100, 1.5f },
            { 16, "Death Mark", (uint8_t)SkillType::Ultimate, 60, 40000, 400, 2.0f },
        };

        for (auto& skill : warriorSkills) classSkills[(uint8_t)CharacterClass::Warrior].push_back(skill);
        for (auto& skill : mageSkills) classSkills[(uint8_t)CharacterClass::Mage].push_back(skill);
        for (auto& skill : archerSkills) classSkills[(uint8_t)CharacterClass::Archer].push_back(skill);
        for (auto& skill : assassinSkills) classSkills[(uint8_t)CharacterClass::Assassin].push_back(skill);
    }

    bool GetItemData(uint32_t itemId, ItemData& out) const
    {
        auto it = itemDatabase.find(itemId);
        if (it != itemDatabase.end())
        {
            out = it->second;
            return true;
        }
        return false;
    }

    std::vector<SkillData> GetClassSkills(CharacterClass charClass) const
    {
        auto it = classSkills.find((uint8_t)charClass);
        if (it != classSkills.end())
            return it->second;
        return {};
    }

    uint32_t RollDrop(const MonsterEntity& monster)
    {
        (void)monster;  // the existing drop table does not scale by monster type

        float roll = (float)rand() / RAND_MAX;
        float dropChance = 0.3f;

        if (roll < dropChance)
        {
            std::vector<uint32_t> possibleItems;
            for (auto& pair : itemDatabase)
            {
                if (pair.second.rarity <= (uint8_t)ItemRarity::Rare)
                    possibleItems.push_back(pair.first);
            }
            if (!possibleItems.empty())
                return possibleItems[rand() % possibleItems.size()];
        }
        return 0;
    }

private:
    std::unordered_map<uint32_t, ItemData> itemDatabase;
    std::unordered_map<uint8_t, std::vector<SkillData>> classSkills;

    ItemDatabase() {}
};

bool GetItemData(uint32_t itemId, ItemData& out)
{
    return ItemDatabase::GetInstance().GetItemData(itemId, out);
}

// Lane catinfo: the town ItemCatalog of the running GameServer, set ONLY when the town profile is ON and configured
// (GameServer::ConfigureTown), cleared when that server is destroyed. nullptr (town OFF) = legacy behaviour only.
inline const mmo::items::Catalog*& TownCatalogStatHook()
{
    static const mmo::items::Catalog* catalog = nullptr;
    return catalog;
}

inline void PlayerEntity::ApplyItemBonus(uint32_t itemId)
{
    ItemData itemData;
    if (GetItemData(itemId, itemData))
    {
        currentStats.maxHp += itemData.hpBonus;
        currentStats.maxMp += itemData.mpBonus;
        currentStats.attack += itemData.attackBonus;
        currentStats.defense += itemData.defenseBonus;
        return;
    }
#ifndef CATINFO_MUTANT_NO_FALLBACK
    // Town catalog item (ids unknown to the legacy database). Enhancement scaling is NOT applied: legacy equipment
    // slots hold only an itemId, not a TownItemStore instance (whose enhanceLevel is persisted), so there is no
    // level to scale by yet.
    if (const mmo::items::Catalog* cat = TownCatalogStatHook())
        if (const mmo::items::CatalogItem* ci = cat->Find(itemId))
        {
            currentStats.maxHp += ci->hp;
            currentStats.maxMp += ci->mp;
            currentStats.attack += ci->atk;
            currentStats.defense += ci->def;
        }
#endif
}
