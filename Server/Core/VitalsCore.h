// VitalsCore: player HP/MP change coalescing, death and respawn rules. Pure (no I/O, no clock, no globals):
// every function takes the current time in ms and the facts it needs, so GameServer and tests drive it alike.
//
// Pieces
//   Vitals          per-player hp/mp/max + dead flag + death tick/position + last respawn request (idempotency).
//   ApplyHp/ApplyMp the ONLY mutation path for hp/mp. 64-bit arithmetic, clamped to [0, max]; any input
//                   (INT32_MIN/MAX deltas, negative "damage") is safe. hp reaching 0 while alive is the
//                   alive -> dead transition (DeathRules), reported exactly once (Delta::died).
//                   While dead every hp/mp change is refused (no heal-from-dead via potion/regen/skill).
//   CheckAction     deterministic refusal while dead for every gated action (VitalsRefusal::Dead).
//   TryRespawn      allowed only when dead AND now - deathMs >= minDeadMs; idempotent per request seq.
//   AutoRespawnDue  optional server-side respawn after autoRespawnMs (0 = off; bots/tests).
//   HpChangeTracker collects changes from any source during a tick, emits at most one notification per
//                   player per tick, and only when the values differ from the last one sent ("dirty").
//
// Invariant (property-tested): 0 <= hp <= maxHp, 0 <= mp <= maxMp, and dead <=> hp == 0.
// (A player created with hp 0 must go through Init(), which marks it dead; see Persistence below.)
//
// Respawn hp/mp restore (RespawnConfig::hpFraction/mpFraction). Genre options, for later tuning:
//   - full restore at a town/map respawn point (current default: 1.0 / 1.0);
//   - partial restore (e.g. 30-50%) at the respawn point, full only if revived by another player/item;
//   - "revive in place" at the death position with a resurrection item, at reduced hp;
//   - XP loss on death as a permille of the level requirement (xpPenaltyPermille, default 0), never
//     de-levelling; often waived in PvP zones/arenas or below a newbie level (xpPenaltyHook decides).
//
// Persistence interaction (design; the save calls live in GameServer, not here):
//   - Logout while dead: the record is saved with hp = 0 (ToRecord already writes max(0, hp)).
//   - Login: the existing GameServer behaviour (ApplyRecord: created || r.hp <= 0 -> hp = maxHp) is KEPT;
//     a player who logged out dead comes back alive at full hp at the saved position. Documented, not changed.
//     Init() therefore sees hp > 0 at login; an hp-0 Init (e.g. reload of a live dead player) yields dead.
//   - Live reload (ReloadApplicable path) keeps the in-memory hp, which may be 0: still dead, deathMs is kept
//     because Vitals lives in memory next to PlayerEntity.
//   - Respawn: RespawnResult::needSave = true; GameServer marks the character dirty with the new position,
//     hp, mp and (if any) reduced exp, through the normal SaveCoordinator path (not a sync write).
#pragma once

#include <cstdint>
#include <functional>
#include <unordered_map>
#include <vector>

namespace mmo::core::vitals {

// Why a request was refused. Values are stable: a future wire packet may carry them as uint8.
enum class VitalsRefusal : uint8_t
{
    None = 0,
    Dead = 1,            // the action is not allowed while dead
    NotDead = 2,         // respawn requested while alive
    TooEarly = 3,        // respawn before minDeadMs
    StaleRequest = 4,    // respawn seq older than the last accepted one
    // Schema16 E3 (review V4): TryRespawn64 with a legacy xpPenaltyHook but no xpPenaltyHook64. Refused for EVERY
    // value (never a value-dependent fallback to the default loss); nothing changed. Appended.
    PenaltyHook64Missing = 5,
};
const char* VitalsRefusalText(VitalsRefusal r);

// Everything a player can ask for that must be refused while dead. Chat/logout/time-sync stay allowed.
enum class GatedAction : uint8_t
{
    Move = 0, Attack, UseSkill, UseItem, EquipItem, UnequipItem, PickupItem, DropItem, EnterPortal, Trade,
    Count
};
const char* GatedActionText(GatedAction a);

enum class HpSource : uint8_t { MonsterDamage = 1, Skill = 2, Regen = 4, Potion = 8, Respawn = 16, Stats = 32, Other = 64 };

struct Vitals
{
    int32_t hp = 0, maxHp = 1, mp = 0, maxMp = 0;
    bool dead = false;
    uint64_t deathMs = 0;
    float deathX = 0.f, deathY = 0.f;
    bool hasRespawnSeq = false;
    uint32_t lastRespawnSeq = 0;
    float lastRespawnX = 0.f, lastRespawnY = 0.f;   // cached accepted outcome for duplicate requests
    // Death generation: +1 on every alive -> dead transition (ApplyHp, and Init of a dead row). A deferred respawn
    // intent is bound to the generation it was made for and never applies to a later death.
    uint32_t deathGen = 0;
};

// Builds a consistent Vitals (max >= 1 for hp, >= 0 for mp; values clamped). hp == 0 -> dead at nowMs/(x,y).
Vitals Init(int64_t hp, int64_t maxHp, int64_t mp, int64_t maxMp, uint64_t nowMs = 0, float x = 0.f, float y = 0.f);

struct Delta
{
    VitalsRefusal refusal = VitalsRefusal::None;
    int32_t before = 0, after = 0;
    bool changed = false;
    bool died = false;   // this call performed the alive -> dead transition (exactly once per life)
};

// delta < 0 = damage, > 0 = heal. Refused (no change) while dead.
Delta ApplyHp(Vitals& v, int64_t delta, uint64_t nowMs, float x, float y);
Delta ApplyMp(Vitals& v, int64_t delta);
// Convenience: damage >= 0 expected; negative damage is treated as 0 (never heals).
Delta ApplyDamage(Vitals& v, int64_t damage, uint64_t nowMs, float x, float y);
// Stat recalculation (level up, equip). Clamps hp/mp; never kills or revives.
void SetMax(Vitals& v, int64_t maxHp, int64_t maxMp);

VitalsRefusal CheckAction(const Vitals& v, GatedAction a);

struct RespawnConfig
{
    uint64_t minDeadMs = 3000;
    uint64_t autoRespawnMs = 0;     // 0 = off
    double hpFraction = 1.0;        // of maxHp, clamped to (0, 1]; at least 1 hp
    double mpFraction = 1.0;        // of maxMp, clamped to [0, 1]
    uint32_t xpPenaltyPermille = 0; // of the level requirement; never more than the current exp
    // Optional override (zone rules, newbie protection): (exp, requiredExp, defaultLoss) -> loss.
    std::function<uint32_t(uint32_t exp, uint32_t requiredExp, uint32_t defaultLoss)> xpPenaltyHook;
    // Wide (Exp16, schema16 E1) override used only by TryRespawn64. Schema16 E3 (review V4): when xpPenaltyHook is set,
    // TryRespawn64 REQUIRES this hook; without it the respawn is refused (PenaltyHook64Missing) for every value, before
    // any state change. With neither hook the default loss applies.
    std::function<uint64_t(uint64_t exp, uint64_t requiredExp, uint64_t defaultLoss)> xpPenaltyHook64;
};

struct MapRespawn
{
    bool hasRespawnPoint = false;
    float respawnX = 0.f, respawnY = 0.f;   // configured respawn point (town/graveyard)
    float spawnX = 0.f, spawnY = 0.f;       // map spawn (fallback)
};
void ChooseRespawnPoint(const MapRespawn& m, float& x, float& y);

struct RespawnResult
{
    VitalsRefusal refusal = VitalsRefusal::None;
    bool duplicate = false;   // same seq as the accepted request: same outcome, no state change, no save
    float x = 0.f, y = 0.f;
    uint32_t xpLoss = 0;
    uint64_t xpLoss64 = 0;    // TryRespawn64 only (TryRespawn leaves it equal to xpLoss)
    bool needSave = false;    // true only for the request that actually respawned
    bool ok() const { return refusal == VitalsRefusal::None; }
};
// exp/requiredExp: the player's current exp and level requirement (for the penalty). seq: client request
// sequence (monotonic per player); auto-respawn uses the next seq after the last accepted one.
RespawnResult TryRespawn(Vitals& v, const RespawnConfig& cfg, const MapRespawn& map, uint64_t nowMs, uint32_t seq,
                         uint32_t exp, uint32_t requiredExp);
// Exp16 (schema16 E1): same state machine and loss rule on uint64 EXP (0..INT64_MAX domain is the caller's).
// loss = min(floor(requiredExp * permille / 1000), exp), computed without overflow for any uint64 input; the
// result is in xpLoss64 (xpLoss = 0). For inputs <= UINT32_MAX the loss equals TryRespawn's.
RespawnResult TryRespawn64(Vitals& v, const RespawnConfig& cfg, const MapRespawn& map, uint64_t nowMs, uint32_t seq,
                           uint64_t exp, uint64_t requiredExp);
// floor(a * permille / 1000) exactly for every uint64 a and uint32 permille; saturates at UINT64_MAX when the exact
// value does not fit (only possible with permille > 1000).
uint64_t PenaltyMulDiv(uint64_t a, uint32_t permille);
bool AutoRespawnDue(const Vitals& v, const RespawnConfig& cfg, uint64_t nowMs);
uint32_t NextAutoSeq(const Vitals& v);

// Per-tick coalescing of HP/MP notifications.
class HpChangeTracker
{
public:
    struct Notification
    {
        uint32_t playerId = 0;
        int32_t hp = 0, maxHp = 0, mp = 0, maxMp = 0;
        uint8_t sources = 0;   // OR of HpSource seen this tick
        bool died = false;     // a death happened this tick
        bool respawned = false;
    };
    // Record the player's vitals after a change (any number of times per tick).
    void Note(uint32_t playerId, const Vitals& v, HpSource src, bool died = false);
    // Ends the tick: one notification per noted player whose values differ from the last sent one
    // (a death/respawn is always emitted). Sorted by playerId (deterministic). Clears the pending set.
    std::vector<Notification> Drain();
    // A full snapshot was sent out of band (login/reload): remember it as last sent.
    void MarkSent(uint32_t playerId, const Vitals& v);
    void Forget(uint32_t playerId);   // logout / map leave
    size_t PendingCount() const { return pending.size(); }

private:
    struct Values { int32_t hp, maxHp, mp, maxMp; };
    struct Pending { Values v; uint8_t sources; bool died, respawned; };
    std::unordered_map<uint32_t, Pending> pending;
    std::unordered_map<uint32_t, Values> lastSent;
};

}  // namespace mmo::core::vitals

/* =====================================================================================================
   INTEGRATION PLAN (GameServer.h / GameData.h). WIRED 2026-12-08: PlayerEntity::vitals, MonsterManager::onPlayerDamaged,
   DrainHpNotifications, RespawnPlayer / HandleRespawnRequest (C2S 34 -> S2C 1039), --auto-respawn-ms / --respawn-min-dead-ms.
   -----------------------------------------------------------------------------------------------------
   0. Ownership. Add `std::unordered_map<uint32_t, vitals::Vitals> vitalsBySession` (or a Vitals member in
      PlayerEntity) and keep PlayerEntity::hp/mp as the mirrored values that MakePlayerUpdate/ToRecord read.
      Add VitalsCore.cpp to mmo_core in Server/Core/CMakeLists.txt (the test currently compiles it directly).
      One `vitals::HpChangeTracker hpTracker` in GameServer.

   1. Call sites to hook (all hp/mp writes go through ApplyHp/ApplyMp/SetMax, then hpTracker.Note):
      a. GameData.h UpdateMonsterAI (~559) `player->hp = max(0, hp - damage)`  -> ApplyDamage(..., now, p.x, p.y),
         Note(id, v, MonsterDamage, d.died). Needs a hook since GameData is a singleton: add
         `std::function<void(PlayerEntity&, int32_t damage, uint64_t now)> onPlayerDamaged` to MonsterManager,
         set by GameServer (same pattern as respawnGate). Default (unset) keeps today's behaviour.
      b. Skill self-heal (GameServer ~3018/3022) -> ApplyHp(+heal), Source Skill.
      c. HandleUseItem potion (~3346) -> ApplyHp(+50), Source Potion; the existing `hp <= 0 return` becomes
         CheckAction(UseItem).
      d. Level-up / equip RecalculateStats -> SetMax (Source Stats).
      e. Login ApplyRecord (~1489..1496): keep the revive-at-login; then v = Init(hp, max, mp, maxMp) and
         hpTracker.MarkSent after SendPlayerUpdateSnapshot. Reload (~1301): keep v (dead stays dead).
      f. Gates: ExecuteAttack/ExecuteSkill already return ActionCode::Dead (~2923/2965) -> map to
         CheckAction(Attack/UseSkill). HandleMove/HandleMoveInput (MovementRules gets hp; keep, add CheckAction
         Move before it), HandleEquipItem (~3357), HandlePickupItem (~3418, InReach takes hp), drop, trade,
         portal enter (the portal agent's handler: CheckAction(EnterPortal) before PortalTable::Find).
      g. Logout / map leave: hpTracker.Forget(id).

   2. Emission. At the end of the game tick, after MonsterManager::Update (~427) and before the snapshot
      send: for each n in hpTracker.Drain(): SendPlayerUpdateIfChanged(session, player). That function already
      does the AOI split: public fields (hp/maxHp/level/...) changed -> SendToSubjectAndObservers (self AND
      AOI observers); MP-only -> owner only. Combat handlers that call SendPlayerUpdateIfChanged directly
      may keep doing so; the tracker's lastSent and sentStats both dedupe, so a double path costs nothing
      on the wire. Self is the key fix: snapshots exclude self, so today a Motion v1 client never sees its own
      hp drop.

   3. Death signal until Codex adds S2C_PlayerDie / S2C_Respawn in Shared/Protocol.h:
      - self: S2C_PlayerUpdate with hp == 0 (emitted by step 2 on the death tick, n.died == true);
        clients treat hp == 0 as dead and show the respawn UI.
      - observers: snapshot entity state 3 (already derived from p->hp <= 0 at ~3282) plus the hp == 0
        PlayerUpdate they get via SendToSubjectAndObservers.
      - Refusals: until a wire carries VitalsRefusal, refused requests are dropped silently (as today).
      Future wire proposal for Codex: S2C_PlayerDie{playerId, x, y, killerKind, killerId, minDeadMs},
      C2S_Respawn{seq}, S2C_Respawn{playerId, seq, x, y, hp, mp, refusal(uint8 VitalsRefusal)}.
      Interim respawn trigger: autoRespawnMs (server option) or an admin/test command; C2S_Respawn later.

   4. Respawn as a teleport (same as the portal same-map case):
      r = TryRespawn(v, cfg, mapRespawn, now, seq, p.exp, p.GetRequiredExp()); if (!r.ok() || r.duplicate) stop.
      Then: p.x/p.y = r.x/r.y; p.exp -= r.xpLoss; mirror hp/mp; reset p.movement budget (MovementRules) so the
      jump is not treated as a speed violation; aoi.Move/re-insert the entity; snapshots.ForgetObserver(id)
      so the respawned player's next snapshot is a keyframe; observers that lose/gain it get the normal AOI
      leave/enter (enter forces their keyframe, as for `reentered`). Send S2C_PlayerMove/teleport to self
      the way the portal same-map branch does, then Note(id, v, Respawn) -> PlayerUpdate (hp restored).
      If r.needSave: mark the character dirty (SaveCoordinator) with the new position/hp/mp/exp.
      Auto-respawn: in the tick, for dead players with AutoRespawnDue(v, cfg, now): TryRespawn with
      NextAutoSeq(v).
   ===================================================================================================== */
