#pragma once
// Lane p4mount (2026-12-30): mount catalog + per-character mount state machine + movement-speed hook.
// Mechanics follow the classic-MMO genre convention (cast-to-summon, dismount on combat); names and numbers are
// ORIGINAL proposals and all TUNABLE. Pure logic: time is injected (ms), no I/O except the catalog parser.
#include "Currency.h"
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace mmo::items
{
// Currency: Currency.h (single definition, lane twstore).

struct MountDef
{
    uint32_t id = 0;
    std::string name;        // original name, no spaces ('_' shown as space by clients)
    float speedMul = 1.0f;   // 1.0 < m <= 2.0 (catalog enforces)
    uint32_t durationDays = 0;  // 0 = permanent
    uint32_t price = 0;
    Currency currency = Currency::Gold;  // user decision 2026-12-30: gold + points
};

struct MountCatalog
{
    std::map<uint32_t, MountDef> byId;
    const MountDef* Find(uint32_t id) const { auto it = byId.find(id); return it == byId.end() ? nullptr : &it->second; }
};

// Strict line format: `mount <id> <name> <speedMul> <days|perm> <price> <gold|points>`; days must be 7 or 30 (rentals); '#' comments and blank lines ignored.
// Any malformed line, duplicate id, out-of-range value => false with `error` = "line N: reason"; `out` untouched.
bool ParseMountCatalog(const std::string& text, MountCatalog& out, std::string& error);
bool LoadMountCatalogFile(const std::string& path, MountCatalog& out, std::string& error);

// Tunables (proposals).
constexpr uint64_t MOUNT_SUMMON_CAST_MS = 1500;   // cast time
constexpr uint64_t MOUNT_COMBAT_LOCK_MS = 5000;   // no summon within N ms of being hit / attacking
constexpr float MOUNT_CAST_MOVE_EPSILON = 0.05f;  // tiles moved during cast that count as "moved"

enum class MountPhase : uint8_t { None, Casting, Mounted };
enum class MountResult : uint8_t
{
    Ok, NotAllowedHere, UnknownMount, NotOwned, Expired, InCombat, Dead, InDungeon, AlreadyBusy, NotCasting, NotMounted
};
enum class DismountReason : uint8_t
{
    Manual, Damaged, Attacked, SkillUsed, EnteredDungeon, Died, MapTransfer, Expired
};

// One owned mount (inventory-side record). expiresAtMs 0 = permanent.
struct OwnedMount { uint32_t mountId = 0; uint64_t expiresAtMs = 0; };

class MountState
{
public:
    MountPhase Phase() const { return phase_; }
    uint32_t ActiveMountId() const { return mountId_; }
    float SpeedMul() const { return phase_ == MountPhase::Mounted ? speedMul_ : 1.0f; }
    bool Mounted() const { return phase_ == MountPhase::Mounted; }
    uint64_t LastCombatMs() const { return lastCombatMs_; }

    // Grants a mount (purchase). Timed: expires now + days. Re-buying a timed mount extends from max(now, expiry).
    void Grant(const MountDef& def, uint64_t nowMs);
    bool Owns(uint32_t id, uint64_t nowMs) const;
    const std::vector<OwnedMount>& Owned() const { return owned_; }

    // aggroed: any monster currently targets this character (server supplies it).
    MountResult BeginSummon(const MountCatalog& cat, uint32_t id, uint64_t nowMs, bool alive, bool inDungeon,
                            bool aggroed, float x, float y,
                            bool zoneAllowsMounts = true);  // false: map forbids mounts (dungeons always do)
    // Tick: completes the cast, interrupts on movement, dismounts on expiry. Returns true if the phase changed.
    bool Update(uint64_t nowMs, float x, float y);
    MountResult Dismount(DismountReason why);

    // Combat events. Each records combat time; cancels a cast; dismounts if mounted.
    void OnDamaged(uint64_t nowMs);
    void OnAttack(uint64_t nowMs);
    void OnSkillUsed(uint64_t nowMs);
    void OnDied() { Dismount(DismountReason::Died); }
    void OnEnterDungeon() { Dismount(DismountReason::EnteredDungeon); }
    // Policy: a map transfer DISMOUNTS (no auto re-summon) — the cast + combat gate re-apply on the new map.
    void OnMapTransfer() { Dismount(DismountReason::MapTransfer); }

    DismountReason LastReason() const { return lastReason_; }
    int DismountCount() const { return dismounts_; }

private:
    void Combat(uint64_t nowMs, DismountReason why);
    MountPhase phase_ = MountPhase::None;
    uint32_t mountId_ = 0;
    float speedMul_ = 1.0f;
    uint64_t castEndMs_ = 0;
    uint64_t lastCombatMs_ = 0;
    bool hadCombat_ = false;
    float castX_ = 0, castY_ = 0;
    std::vector<OwnedMount> owned_;
    std::map<uint32_t, float> ownedMul_;
    DismountReason lastReason_ = DismountReason::Manual;
    int dismounts_ = 0;
};

// Movement-validation allowance. `base` = run speed x GM multiplier. Mounted => base x mount multiplier,
// otherwise exactly `base` (the dismount takes effect on the very next move packet).
inline float MountedMoveSpeed(float base, const MountState& m)
{
#ifdef P4_MUTANT_SPEED_WHEN_UNMOUNTED
    (void)m; return base * 1.5f;  // mutant: ignores mount state (tests must FAIL)
#else
    return base * m.SpeedMul();
#endif
}
}  // namespace mmo::items
