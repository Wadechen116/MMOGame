#pragma once

// Schema16 step A: PURE EXP16 migration planner. No DB access, no runtime
// wiring, no Normalize, no level change. Each row keeps its level and its
// within-level progress ratio: newExp = floor(exp * newT / oldT), via
// ExperienceProgressionRules::KeepLevelProgressRatio (UnsignedRatioRules::Scale).
// Any refused row refuses the whole plan (PlanAll returns no partial result).

#include "../../Shared/ExperienceProgressionRules.h"
#include <cstddef>
#include <cstdint>
#include <vector>

namespace Exp16Migration {
namespace EPR = ExperienceProgressionRules;

inline constexpr std::size_t LegacyMaxLevel = 100;  // old MAX_LEVEL
inline constexpr std::size_t NewMaxLevel = EPR::ApprovedCubicMaxLevel;  // 1000

// The two explicit curves of this migration (callers pass them in; these are
// the only approved builders).
inline EPR::Curve BuildOldCurve() { return EPR::BuildLegacyReferenceCappedCurve(LegacyMaxLevel); }
inline EPR::Curve BuildNewCurve() { return EPR::BuildCubicThresholdCurve(NewMaxLevel); }

enum class Status {
    Ok, InvalidOldCurve, InvalidNewCurve, InvalidLevel,
    InvalidStoredExperience, InvalidLegacyProgress, ArithmeticOverflow
};

struct Row {
    int64_t id = 0;
    int64_t level = 0;
    int64_t exp = 0;  // signed64 as stored (BIGINT / SQLite INTEGER)
};

struct RowPlan {
    int64_t id = 0;
    uint16_t level = 0;      // unchanged
    uint64_t oldExp = 0;
    uint64_t newExp = 0;
    uint64_t oldT = 0;       // legacy threshold of `level`
    uint64_t newT = 0;       // cubic threshold of `level`
    uint64_t remainder = 0;  // oldExp*newT == newExp*oldT + remainder, remainder < oldT
    bool atFull = false;     // oldExp == oldT (=> newExp == newT, level NOT advanced)
};

struct RowResult {
    Status status = Status::InvalidOldCurve;
    RowPlan plan;  // meaningful only when status == Ok
    explicit operator bool() const { return status == Status::Ok; }
};

struct RowError {
    std::size_t index = 0;  // position in the input vector
    int64_t id = 0;
    Status status = Status::InvalidOldCurve;
};

struct PlanAllResult {
    std::vector<RowPlan> plans;    // all rows when ok; EMPTY whenever errors is non-empty
    std::vector<RowError> errors;  // every refused row, in input order
    explicit operator bool() const { return errors.empty(); }
};

inline Status MapStatus(EPR::ProgressRatioStatus s)
{
    switch (s) {
    case EPR::ProgressRatioStatus::Ok: return Status::Ok;
    case EPR::ProgressRatioStatus::InvalidOldCurve: return Status::InvalidOldCurve;
    case EPR::ProgressRatioStatus::InvalidNewCurve: return Status::InvalidNewCurve;
    case EPR::ProgressRatioStatus::InvalidLevel: return Status::InvalidLevel;
    case EPR::ProgressRatioStatus::InvalidStoredExperience: return Status::InvalidStoredExperience;
    case EPR::ProgressRatioStatus::InvalidLegacyProgress: return Status::InvalidLegacyProgress;
    case EPR::ProgressRatioStatus::ArithmeticOverflow: return Status::ArithmeticOverflow;
    }
    return Status::ArithmeticOverflow;  // unreachable; fail closed
}

// Status mapping (first failing check wins): bad curve -> InvalidOld/NewCurve;
// level outside 1..oldCurve.MaxLevel() (1..100) -> InvalidLevel; exp < 0 or
// exp > ExperienceCap -> InvalidStoredExperience; exp > oldT ->
// InvalidLegacyProgress; Scale overflow / newExp > cap -> ArithmeticOverflow.
inline RowResult PlanRow(const Row& row, const EPR::Curve& oldCurve, const EPR::Curve& newCurve)
{
    RowResult out;
    const auto r = EPR::KeepLevelProgressRatio(oldCurve, newCurve, row.level, row.exp);
    out.status = MapStatus(r.status);
    if (out.status != Status::Ok) return out;
    // Defensive invariants of the contract (level kept, 100% stays 100%).
    if (r.newLevel != row.level || r.newExp > r.newThreshold ||
        r.atFullProgress != (r.newExp == r.newThreshold)) {
        out.status = Status::ArithmeticOverflow;
        return out;
    }
    out.plan.id = row.id;
    out.plan.level = r.newLevel;
    out.plan.oldExp = r.oldExp;
    out.plan.newExp = r.newExp;
    out.plan.oldT = r.oldThreshold;
    out.plan.newT = r.newThreshold;
    out.plan.remainder = r.scaledRemainder;
    out.plan.atFull = r.atFullProgress;
    return out;
}

inline PlanAllResult PlanAll(const std::vector<Row>& rows, const EPR::Curve& oldCurve, const EPR::Curve& newCurve)
{
    PlanAllResult out;
    out.plans.reserve(rows.size());
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const RowResult r = PlanRow(rows[i], oldCurve, newCurve);
        if (r) out.plans.push_back(r.plan);
        else out.errors.push_back({i, rows[i].id, r.status});
    }
    if (!out.errors.empty()) out.plans.clear();  // all-or-nothing
    return out;
}

inline const char* StatusName(Status s)
{
    switch (s) {
    case Status::Ok: return "Ok";
    case Status::InvalidOldCurve: return "InvalidOldCurve";
    case Status::InvalidNewCurve: return "InvalidNewCurve";
    case Status::InvalidLevel: return "InvalidLevel";
    case Status::InvalidStoredExperience: return "InvalidStoredExperience";
    case Status::InvalidLegacyProgress: return "InvalidLegacyProgress";
    case Status::ArithmeticOverflow: return "ArithmeticOverflow";
    }
    return "?";
}
} // namespace Exp16Migration
