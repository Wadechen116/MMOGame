#pragma once
// Exp16 networkless runtime (schema16 step E1, docs/design/exp64-step-e-wire-decision.md). Owner: Claude lane.
// Pure decisions only (no I/O, no GameServer state), so the GameServer call sites stay thin and every rule is
// testable against real store outcomes (tests/persistence/exp16_runtime_tests.cpp).
//
//   NetworkStartRefusal : the Exp16 network server refuses to start until the wide Build2 wire (1050/1051/1052) is
//                         implemented. Checked before the listener, the Hello gate or any world authority exists.
//   DecideKillApply     : a committed Exp16 kill reply is applied in memory ONLY from the store's committed
//                         after-values, and only when every freshness condition holds; otherwise hold + reload (or
//                         nothing when the character is not here). GainExp is never part of the Exp16 path.
//   ToProgress          : signed DB/receipt values -> in-memory progress, range-checked (never truncates).
//   AdoptOpResultVersion: a replayed op's recorded data version (LastOpApplied) may predate the v16 upgrade
//                         (the upgrade bumps data_version): under Exp16 it is never adopted.
#include "ExperienceProfile.h"
#include "IWorldStore.h"

#include <cstdint>
#include <limits>
#include <optional>

namespace mmo::core::exp16 {

inline constexpr int64_t kMaxLevel = 1000;                                      // curve 16 (10*L^3), Exp16KillReceipt
inline constexpr uint64_t kMaxExp = (uint64_t)(std::numeric_limits<int64_t>::max)();  // signed DB storage
inline constexpr int64_t kMaxGold = 0xffffffffLL;                                // legacy gold domain (u32 in memory)

// True when this build can run the given profile as a NETWORK server. Exp16 needs the full wide Build2 wire
// (S2C 1050 ExpUpdate64, 1051 MonsterDie64, 1052 LeaderboardEntry64), which step E1 does not implement.
// There is deliberately no override parameter: no config or test mode turns this on.
inline bool NetworkWireReady(store::ExperienceProfile profile)
{
    return profile == store::ExperienceProfile::Legacy;
}
inline const char* NetworkStartRefusal(store::ExperienceProfile profile)
{
    return NetworkWireReady(profile) ? nullptr
        : "Exp16 profile refused: the wide Build2 wire (opcodes 1050, 1051, 1052) is not implemented in this server; "
          "Exp16 must not run on the Legacy EXP packets";
}

// Curve 16 requirement of `level` (10*L^3 for 1 <= L <= 1000; equals curve16.ThresholdFor(L) for L < 1000; at the
// max level it is the death-penalty base only). 0 for an out-of-range level (never loaded: ApplyRecord refuses it).
inline uint64_t RequiredExp(int64_t level)
{
    if (level < 1 || level > kMaxLevel) return 0;
    const uint64_t l = (uint64_t)level;
    return 10u * l * l * l;
}

// ---- DB boundary (signed 64-bit storage <-> unsigned in-memory EXP) ----
inline bool ExpFromDb(int64_t v, uint64_t& out)
{
    if (v < 0) return false;
    out = (uint64_t)v;
    return true;
}
inline bool ExpToDb(uint64_t v, int64_t& out)
{
    if (v > kMaxExp) return false;
    out = (int64_t)v;
    return true;
}

struct Progress {
    uint16_t level = 1;
    uint64_t exp = 0;
    uint32_t gold = 0;
    int64_t dataVersion = 0;
};
// Committed after-values -> in-memory progress. False (out untouched) when any value is outside its domain.
inline bool ToProgress(const store::KillAfter& a, Progress& out)
{
    uint64_t e = 0;
    if (a.levelAfter < 1 || a.levelAfter > kMaxLevel || !ExpFromDb(a.expAfter, e) || a.goldAfter < 0 ||
        a.goldAfter > kMaxGold || a.dataVersionAfter < 1 || a.expApplied < 0 || (a.expCapped != 0 && a.expCapped != 1))
        return false;
    out.level = (uint16_t)a.levelAfter;
    out.exp = e;
    out.gold = (uint32_t)a.goldAfter;
    out.dataVersion = a.dataVersionAfter;
    return true;
}

struct FenceId {
    uint64_t node = 0, boot = 0, epoch = 0;
    bool operator==(const FenceId& o) const { return node == o.node && boot == o.boot && epoch == o.epoch; }
    bool Valid() const { return node != 0 && boot != 0 && epoch != 0; }
};

enum class KillApply { Apply, Reload, Nothing };
enum class KillRefusal {
    None,
    Offline,            // character not online here: the DB row is authoritative, nothing in memory to fix
    LeaseLost,          // lease lost: the lease-loss path disconnects; nothing applied
    MustReload,         // store: every Exp16 replay
    Replayed,           // historical outcome
    NoAfter,            // a fresh Exp16 commit always carries after-values; missing = not provable
    RequestMismatch,    // the reply does not belong to the pending request
    OtherCharacter,     // the online character is not the pending killer
    OtherSession,       // the killer reconnected (another session)
    FenceUnusable,      // no usable local lease fence now
    FenceMismatch,      // node / boot / epoch differ from the posted ActorFence
    HeldOrReloading,    // an authoritative reload is pending already
    MemVersion,         // memory dataVersion != the posted expectedDataVersion
    AfterVersion,       // after.dataVersionAfter != expectedBefore + 1
    OutcomeVersion,     // outcome characterDataVersion != after.dataVersionAfter
    UnserializedExp,    // memory level/exp/gold differ from the last serialized snapshot of expectedBefore
    AfterRange,         // an after-value outside the in-memory domain
};
const char* ToString(KillRefusal r);

struct KillApplyInput {
    bool requestMatched = false;          // the reply's RequestId matched the pending kill (WorldLedger::TakeKill)
    int64_t pendingCharacterId = 0;       // PendingKill::killerCharacterId
    bool online = false;
    int64_t onlineCharacterId = 0;
    bool leaseLost = false;
    uint32_t postedSession = 0, currentSession = 0;
    bool fenceUsable = false;             // ActorFenceOf succeeded now
    FenceId posted, current;
    bool held = false, reloadInFlight = false;
    bool replayed = false, mustReload = false;
    std::optional<store::KillAfter> after;
    int64_t outcomeDataVersion = 0;       // KillOutcome::characterDataVersion
    int64_t memVersion = 0, expectedBefore = 0;
    bool unserializedExpChange = true;    // fail closed when the caller does not prove the contrary
};
struct KillApplyDecision {
    KillApply action = KillApply::Reload;
    KillRefusal why = KillRefusal::None;
};

inline KillApplyDecision DecideKillApply(const KillApplyInput& in)
{
    auto reload = [](KillRefusal w) { return KillApplyDecision{KillApply::Reload, w}; };
    if (!in.online) return {KillApply::Nothing, KillRefusal::Offline};
    if (in.leaseLost) return {KillApply::Nothing, KillRefusal::LeaseLost};
    if (in.mustReload) return reload(KillRefusal::MustReload);
    if (in.replayed) return reload(KillRefusal::Replayed);
    if (!in.after) return reload(KillRefusal::NoAfter);
    if (!in.requestMatched) return reload(KillRefusal::RequestMismatch);
    if (in.pendingCharacterId == 0 || in.onlineCharacterId != in.pendingCharacterId) return reload(KillRefusal::OtherCharacter);
    if (in.postedSession == 0 || in.currentSession != in.postedSession) return reload(KillRefusal::OtherSession);
    if (!in.fenceUsable || !in.current.Valid()) return reload(KillRefusal::FenceUnusable);
    if (!in.posted.Valid() || !(in.posted == in.current)) return reload(KillRefusal::FenceMismatch);
    if (in.held || in.reloadInFlight) return reload(KillRefusal::HeldOrReloading);
    if (in.expectedBefore < 0 || in.memVersion != in.expectedBefore) return reload(KillRefusal::MemVersion);
    if (in.expectedBefore == (std::numeric_limits<int64_t>::max)() || in.after->dataVersionAfter != in.expectedBefore + 1)
        return reload(KillRefusal::AfterVersion);
    if (in.outcomeDataVersion != in.after->dataVersionAfter) return reload(KillRefusal::OutcomeVersion);
    if (in.unserializedExpChange) return reload(KillRefusal::UnserializedExp);
    Progress probe;
    if (!ToProgress(*in.after, probe)) return reload(KillRefusal::AfterRange);
    return {KillApply::Apply, KillRefusal::None};
}

inline const char* ToString(KillRefusal r)
{
    switch (r) {
    case KillRefusal::None: return "none";
    case KillRefusal::Offline: return "offline";
    case KillRefusal::LeaseLost: return "lease-lost";
    case KillRefusal::MustReload: return "must-reload";
    case KillRefusal::Replayed: return "replayed";
    case KillRefusal::NoAfter: return "no-after";
    case KillRefusal::RequestMismatch: return "request-mismatch";
    case KillRefusal::OtherCharacter: return "other-character";
    case KillRefusal::OtherSession: return "other-session";
    case KillRefusal::FenceUnusable: return "fence-unusable";
    case KillRefusal::FenceMismatch: return "fence-mismatch";
    case KillRefusal::HeldOrReloading: return "held-or-reloading";
    case KillRefusal::MemVersion: return "mem-version";
    case KillRefusal::AfterVersion: return "after-version";
    case KillRefusal::OutcomeVersion: return "outcome-version";
    case KillRefusal::UnserializedExp: return "unserialized-exp";
    case KillRefusal::AfterRange: return "after-range";
    }
    return "?";
}

// LastOpApplied of a replayed op (alreadyApplied): the recorded data version is the one of the original commit.
// Under Exp16 the v15->v16 upgrade bumped data_version after that record, so the value can be stale: never adopt
// it (the caller treats the outcome as unknown and reloads from the DB). Legacy: unchanged (adopt).
inline bool AdoptOpResultVersion(store::ExperienceProfile profile, bool alreadyApplied)
{
    return !(alreadyApplied && profile != store::ExperienceProfile::Legacy);
}

}  // namespace mmo::core::exp16
