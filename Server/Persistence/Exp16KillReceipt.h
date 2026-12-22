#pragma once
// Schema16 step D (pure part): the after-values a V16 kill receipt stores in world_kills, computed exactly as the V16
// store will write them, plus the world_kills_after_v16 CHECK predicate. Header-only, no DB, no wiring (the store
// mode flag, the replay comparison and the KillOutcome shape are pending Codex rulings).
//
// Rules (build-reports/schema16-plan/plan.md Rev 1/2, docs/design/exp64-backend-review.md):
//   level_after / exp_after : ExperienceProgressionRules::Normalize on curve 16 (10*L^3, max level 1000), store side.
//   exp_applied             : Normalize appliedAward (award units actually kept).
//   exp_capped              : 1 iff units were discarded at the signed64 storage cap (INT64_MAX).
//   gold_after              : legacy domain, min(gold + goldReward, kMaxCharValue = UINT32_MAX), bound before add.
//   data_version_after      : data_version + 1; refused at INT64_MAX (never wraps).
// Every input is validated first; any refusal yields no receipt (the kill must not commit).

#include "../../Shared/ExperienceProgressionRules.h"

#include <cstdint>
#include <limits>
#include <optional>

namespace Exp16KillReceipt {
namespace EPR = ExperienceProgressionRules;

inline constexpr int64_t kGoldCap = 0xffffffffLL;  // == detail::kMaxCharValue (WorldStoreCommon.h)
inline constexpr int64_t kI64Max = (std::numeric_limits<int64_t>::max)();
inline constexpr int64_t kMaxLevel = 1000;

enum class Status {
    Ok, InvalidCurve, InvalidLevel, InvalidStoredExperience, InvalidAward, InvalidStoredGold, InvalidGoldReward,
    InvalidDataVersion, DataVersionOverflow, ArithmeticOverflow
};

struct PreKill {
    int64_t level = 1, exp = 0, gold = 0, dataVersion = 0;  // the committed characters row, locked FOR UPDATE
};

struct After {
    int64_t levelAfter = 0, expAfter = 0, expApplied = 0;
    int64_t expCapped = 0;  // 0 / 1
    int64_t goldAfter = 0, dataVersionAfter = 0;
};

struct Result {
    Status status = Status::InvalidCurve;
    After after;  // meaningful only when ok
    explicit operator bool() const { return status == Status::Ok; }
};

// curve must be curve 16; callers pass Exp16Migration::BuildNewCurve() / EPR::BuildCubicThresholdCurve(1000).
inline Result Compute(const EPR::Curve& curve, const PreKill& pre, int64_t expReward, int64_t goldReward)
{
    Result out;
    auto refuse = [&](Status s) { out.status = s; return out; };
    if (!curve || curve.MaxLevel() != kMaxLevel) return refuse(Status::InvalidCurve);
    if (pre.level < 1 || pre.level > kMaxLevel) return refuse(Status::InvalidLevel);
    if (pre.exp < 0) return refuse(Status::InvalidStoredExperience);
    if (expReward < 0) return refuse(Status::InvalidAward);
    if (pre.gold < 0 || pre.gold > kGoldCap) return refuse(Status::InvalidStoredGold);
    if (goldReward < 0) return refuse(Status::InvalidGoldReward);
    if (pre.dataVersion < 0) return refuse(Status::InvalidDataVersion);
    if (pre.dataVersion == kI64Max) return refuse(Status::DataVersionOverflow);
    const EPR::Result n = EPR::Normalize(curve, pre.level, pre.exp, expReward);
    switch (n.status) {
    case EPR::Status::Ok: break;
    case EPR::Status::InvalidCurve: return refuse(Status::InvalidCurve);
    case EPR::Status::InvalidLevel: return refuse(Status::InvalidLevel);
    case EPR::Status::InvalidStoredExperience: return refuse(Status::InvalidStoredExperience);
    case EPR::Status::InvalidAward: return refuse(Status::InvalidAward);
    case EPR::Status::ArithmeticOverflow: return refuse(Status::ArithmeticOverflow);
    }
    if (n.newExp > uint64_t(kI64Max) || n.appliedAward > uint64_t(kI64Max) || n.newLevel < pre.level ||
        n.newLevel > kMaxLevel || n.capped != (n.appliedAward != n.intendedAward))
        return refuse(Status::ArithmeticOverflow);  // defensive invariants; unreachable for a valid curve 16
    out.after.levelAfter = n.newLevel;
    out.after.expAfter = int64_t(n.newExp);
    out.after.expApplied = int64_t(n.appliedAward);
    out.after.expCapped = n.capped ? 1 : 0;
    out.after.goldAfter = goldReward > kGoldCap - pre.gold ? kGoldCap : pre.gold + goldReward;  // bound before add
    out.after.dataVersionAfter = pre.dataVersion + 1;
    out.status = Status::Ok;
    return out;
}

// A world_kills row's marker + after-columns as stored (nullopt = SQL NULL).
struct StoredRow {
    std::optional<int64_t> legacyV15;
    std::optional<int64_t> levelAfter, expAfter, expApplied, expCapped, goldAfter, dataVersionAfter;
};

// Exactly the world_kills_after_v16 CHECK (PgWorldStore.cpp kPgMigrations[15]), with SQL semantics resolved: the
// marker column is NOT NULL, so a NULL marker is rejected; CASE ... ELSE FALSE rejects any other marker.
inline bool SatisfiesCheck(const StoredRow& r)
{
    if (!r.legacyV15) return false;
    const auto none = [](const std::optional<int64_t>& v) { return !v.has_value(); };
    if (*r.legacyV15 == 1)
        return none(r.levelAfter) && none(r.expAfter) && none(r.expApplied) && none(r.expCapped) && none(r.goldAfter) &&
               none(r.dataVersionAfter);
    if (*r.legacyV15 != 0) return false;
    if (!r.levelAfter || !r.expAfter || !r.expApplied || !r.expCapped || !r.goldAfter || !r.dataVersionAfter) return false;
    return *r.levelAfter >= 1 && *r.levelAfter <= kMaxLevel && *r.expAfter >= 0 && *r.expApplied >= 0 &&
           (*r.expCapped == 0 || *r.expCapped == 1) && *r.goldAfter >= 0 && *r.goldAfter <= kGoldCap &&
           *r.dataVersionAfter >= 0;
}

inline StoredRow ToStoredRow(const After& a)
{
    return StoredRow{0, a.levelAfter, a.expAfter, a.expApplied, a.expCapped, a.goldAfter, a.dataVersionAfter};
}

}  // namespace Exp16KillReceipt
