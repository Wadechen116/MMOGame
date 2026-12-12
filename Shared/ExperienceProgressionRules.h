#pragma once

#include "UnsignedRatioRules.h"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <vector>

// Pure level/EXP normalization. There is deliberately no live/default curve,
// character mutation, HP/MP/stat calculation, persistence or network action.
namespace ExperienceProgressionRules {
// The public XP representation is uint64; supported persistent values stop at
// signed BIGINT/SQLite INTEGER maximum. This is not a full 2^64 DB promise.
inline constexpr uint64_t ExperienceCap = uint64_t((std::numeric_limits<int64_t>::max)());
inline constexpr uint64_t LegacyExperienceCap = uint64_t((std::numeric_limits<uint32_t>::max)());
inline constexpr std::size_t MaxCurveLevels = (std::numeric_limits<uint16_t>::max)();
inline constexpr uint16_t ApprovedCubicMaxLevel = 1000;

enum class CurveError {
    None, Empty, TooManyLevels, MissingThreshold, InvalidThreshold,
    ThresholdAboveStorageCap, ArithmeticOverflow
};

class Curve {
public:
    // One positive uint64 threshold for every level, including the terminal
    // level. Values above signed64 storage range refuse, never silently cap.
    // Threshold[L-1] advances L to L+1 unless L is max. No monotonicity rule.
    static Curve FromUnsignedThresholds(const std::vector<uint64_t>& thresholds)
    {
        if (thresholds.empty()) return Refused(CurveError::Empty);
        if (thresholds.size() > MaxCurveLevels) return Refused(CurveError::TooManyLevels);
        Curve curve;
        for (const uint64_t threshold : thresholds) {
            if (!threshold) return Refused(CurveError::InvalidThreshold);
            if (threshold > ExperienceCap) return Refused(CurveError::ThresholdAboveStorageCap);
            curve.thresholds_.push_back(threshold);
        }
        curve.error_ = CurveError::None;
        return curve;
    }
    // Signed input wrapper rejects negative thresholds before any conversion.
    static Curve FromThresholds(const std::vector<int64_t>& thresholds)
    {
        if (thresholds.empty()) return Refused(CurveError::Empty);
        if (thresholds.size() > MaxCurveLevels) return Refused(CurveError::TooManyLevels);
        std::vector<uint64_t> values;
        values.reserve(thresholds.size());
        for (const int64_t threshold : thresholds) {
            if (threshold <= 0) return Refused(CurveError::InvalidThreshold);
            values.push_back(static_cast<uint64_t>(threshold));
        }
        return FromUnsignedThresholds(values);
    }
    static Curve FromFunction(std::size_t maxLevel,
                              const std::function<std::optional<int64_t>(uint16_t)>& provider)
    {
        if (!maxLevel) return Refused(CurveError::Empty);
        if (maxLevel > MaxCurveLevels) return Refused(CurveError::TooManyLevels);
        if (!provider) return Refused(CurveError::MissingThreshold);
        std::vector<int64_t> thresholds;
        thresholds.reserve(maxLevel);
        for (std::size_t level = 1; level <= maxLevel; ++level) {
            const auto threshold = provider(static_cast<uint16_t>(level));
            if (!threshold) return Refused(CurveError::MissingThreshold);
            thresholds.push_back(*threshold);
        }
        return FromThresholds(thresholds);
    }
    static Curve FromUnsignedFunction(std::size_t maxLevel,
                                     const std::function<std::optional<uint64_t>(uint16_t)>& provider)
    {
        if (!maxLevel) return Refused(CurveError::Empty);
        if (maxLevel > MaxCurveLevels) return Refused(CurveError::TooManyLevels);
        if (!provider) return Refused(CurveError::MissingThreshold);
        std::vector<uint64_t> thresholds;
        thresholds.reserve(maxLevel);
        for (std::size_t level = 1; level <= maxLevel; ++level) {
            const auto threshold = provider(static_cast<uint16_t>(level));
            if (!threshold) return Refused(CurveError::MissingThreshold);
            thresholds.push_back(*threshold);
        }
        return FromUnsignedThresholds(thresholds);
    }
    explicit operator bool() const { return error_ == CurveError::None; }
    CurveError Error() const { return error_; }
    uint16_t MaxLevel() const { return static_cast<uint16_t>(thresholds_.size()); }
    // Only the explicitly named legacy reference builder caps thresholds.
    bool HasCappedThresholds() const { return cappedThresholds_; }
    std::optional<uint64_t> ThresholdFor(std::size_t level) const
    {
        if (!*this || level < 1 || level > thresholds_.size()) return std::nullopt;
        return thresholds_[level - 1];
    }
private:
    static Curve Refused(CurveError error) { Curve curve; curve.error_ = error; return curve; }
    friend Curve BuildLegacyReferenceCappedCurve(std::size_t maxLevel);
    std::vector<uint64_t> thresholds_;
    CurveError error_ = CurveError::Empty;
    bool cappedThresholds_ = false;
};

// Explicit materialization of 10*L^3, USER-approved with maxLevel=1000.
// No live policy is selected automatically. All 1000 thresholds are exact;
// T1000=10,000,000,000 must NOT be saturated to the old uint32 limit.
inline Curve BuildCubicThresholdCurve(std::size_t maxLevel)
{
    static_assert(uint64_t(MaxCurveLevels) * MaxCurveLevels * MaxCurveLevels <= ExperienceCap / 10,
                  "cubic threshold product must fit signed64 storage");
    return Curve::FromUnsignedFunction(maxLevel,[](uint16_t level) -> std::optional<uint64_t> {
        const uint64_t value = level;
        return 10 * value * value * value;
    });
}

// Old-curve REFERENCE/MIGRATION input only, not a live configuration. Preserve
// exact floor(100*(3/2)^(L-1)) at levels1..44, then the historical uint32 cap.
// This cap is deliberately independent of the new signed64 XP storage bound.
inline Curve BuildLegacyReferenceCappedCurve(std::size_t maxLevel)
{
    if (!maxLevel) return Curve::Refused(CurveError::Empty);
    if (maxLevel > MaxCurveLevels) return Curve::Refused(CurveError::TooManyLevels);
    Curve curve;
    uint64_t whole = 100,remainder = 0,denominator = 1;
    bool capped = false;
    constexpr uint64_t wideMax = (std::numeric_limits<uint64_t>::max)();
    for (std::size_t level = 1; level <= maxLevel; ++level) {
        if (capped) {
            curve.thresholds_.push_back(LegacyExperienceCap);
            curve.cappedThresholds_ = true;
            continue;
        }
        curve.thresholds_.push_back(whole);
        if (level == maxLevel) break;
        if (whole > wideMax / 3 || denominator > wideMax / 4 || remainder >= denominator)
            return Curve::Refused(CurveError::ArithmeticOverflow);
        const uint64_t tripleWhole = whole * 3;
        const uint64_t nextDenominator = denominator * 2;
        const uint64_t fraction = (tripleWhole % 2) * denominator + remainder * 3;
        whole = tripleWhole / 2 + fraction / nextDenominator;
        remainder = fraction % nextDenominator;
        denominator = nextDenominator;
        if (whole > LegacyExperienceCap) capped = true;
    }
    curve.error_ = CurveError::None;
    return curve;
}

enum class Status { Ok, InvalidCurve, InvalidLevel, InvalidStoredExperience, InvalidAward, ArithmeticOverflow };
struct Result {
    Status status = Status::InvalidCurve;
    uint16_t newLevel = 0;
    uint64_t newExp = 0;
    uint16_t levelsGained = 0;
    uint64_t intendedAward = 0;
    uint64_t appliedAward = 0; // Progress units, INCLUDING level costs; not newExp-storedExp.
    bool capped = false;     // Award units discarded at the signed64 terminal storage bound.
    explicit operator bool() const { return status == Status::Ok; }
};

// EXTERNAL PRECONDITION: persisted state belongs to this explicit curve version,
// or has undergone the owner's authorized upgrade. No automatic curve choice,
// character migration or permission decision takes place here.
inline Result NormalizeUnsigned(const Curve& curve,uint64_t storedLevel,uint64_t storedExp,uint64_t intendedAward)
{
    const auto refused = [](Status status) { Result result; result.status = status; return result; };
    if (!curve) return refused(Status::InvalidCurve);
    if (storedLevel < 1 || storedLevel > curve.MaxLevel()) return refused(Status::InvalidLevel);
    if (storedExp > ExperienceCap) return refused(Status::InvalidStoredExperience);
    if (intendedAward > ExperienceCap) return refused(Status::InvalidAward);
    if (intendedAward > (std::numeric_limits<uint64_t>::max)() - storedExp)
        return refused(Status::ArithmeticOverflow);
    uint64_t remaining = storedExp + intendedAward; // Two legal signed64 positives fit uint64.
    auto level = static_cast<uint16_t>(storedLevel);
    while (level < curve.MaxLevel()) {
        const uint64_t threshold = *curve.ThresholdFor(level);
        if (remaining < threshold) break;
        remaining -= threshold;
        ++level;
    }
    const uint64_t finalExp = remaining > ExperienceCap ? ExperienceCap : remaining;
    const uint64_t discarded = remaining - finalExp;
    if (discarded > intendedAward) return refused(Status::ArithmeticOverflow);
    Result result;
    result.status = Status::Ok;
    result.newLevel = level;
    result.newExp = finalExp;
    result.levelsGained = static_cast<uint16_t>(level - storedLevel);
    result.intendedAward = intendedAward;
    result.appliedAward = intendedAward - discarded;
    result.capped = discarded != 0;
    return result;
}

// Explicit signed-boundary wrapper: negative input is rejected before unsigned
// conversion. Native uint64 callers use NormalizeUnsigned without narrowing.
inline Result Normalize(const Curve& curve,int64_t storedLevel,int64_t storedExp,int64_t intendedAward)
{
    const auto refused = [](Status status) { Result result; result.status = status; return result; };
    if (!curve) return refused(Status::InvalidCurve);
    if (storedLevel < 1 || storedLevel > curve.MaxLevel()) return refused(Status::InvalidLevel);
    if (storedExp < 0) return refused(Status::InvalidStoredExperience);
    if (intendedAward < 0) return refused(Status::InvalidAward);
    return NormalizeUnsigned(curve,static_cast<uint64_t>(storedLevel),static_cast<uint64_t>(storedExp),
                             static_cast<uint64_t>(intendedAward));
}

enum class ProgressRatioStatus {
    Ok, InvalidOldCurve, InvalidNewCurve, InvalidLevel,
    InvalidStoredExperience, InvalidLegacyProgress, ArithmeticOverflow
};
struct ProgressRatioResult {
    ProgressRatioStatus status = ProgressRatioStatus::InvalidOldCurve;
    uint16_t newLevel = 0;
    uint64_t oldExp = 0,newExp = 0;
    uint64_t oldThreshold = 0,newThreshold = 0;
    // Exact preview: conceptual oldExp*newThreshold = newExp*oldThreshold +
    // scaledRemainder. The product itself is NOT stored/truncated to uint64.
    uint64_t scaledRemainder = 0;
    bool atFullProgress = false;
    explicit operator bool() const { return status == ProgressRatioStatus::Ok; }
};

// USER085B pure migration arithmetic; caller explicitly verifies upgrade
// authority and old/new curve versions. Never calls Normalize or changes level,
// HP/MP/stats, permissions or DB. >100% legacy progress refuses, not clamps.
// Do NOT automatically chain zero-award Normalize: a permitted 100% result must
// preserve its level during this migration.
inline ProgressRatioResult KeepLevelProgressRatioUnsigned(const Curve& oldCurve,const Curve& newCurve,
                                                          uint64_t storedLevel,uint64_t storedExp)
{
    const auto refused = [](ProgressRatioStatus status) {
        ProgressRatioResult result; result.status = status; return result;
    };
    if (!oldCurve) return refused(ProgressRatioStatus::InvalidOldCurve);
    if (!newCurve) return refused(ProgressRatioStatus::InvalidNewCurve);
    if (storedLevel < 1 || storedLevel > oldCurve.MaxLevel() || storedLevel > newCurve.MaxLevel())
        return refused(ProgressRatioStatus::InvalidLevel);
    if (storedExp > ExperienceCap) return refused(ProgressRatioStatus::InvalidStoredExperience);
    const auto level = static_cast<uint16_t>(storedLevel);
    const uint64_t oldThreshold = *oldCurve.ThresholdFor(level);
    const uint64_t newThreshold = *newCurve.ThresholdFor(level);
    if (storedExp > oldThreshold) return refused(ProgressRatioStatus::InvalidLegacyProgress);
    const auto scaled = UnsignedRatioRules::Scale(storedExp,oldThreshold,newThreshold);
    if (!scaled || scaled.quotient > ExperienceCap) return refused(ProgressRatioStatus::ArithmeticOverflow);
    ProgressRatioResult result;
    result.status = ProgressRatioStatus::Ok;
    result.newLevel = level;
    result.oldExp = storedExp;
    result.newExp = scaled.quotient;
    result.oldThreshold = oldThreshold;
    result.newThreshold = newThreshold;
    result.scaledRemainder = scaled.remainder;
    result.atFullProgress = storedExp == oldThreshold;
    return result;
}

inline ProgressRatioResult KeepLevelProgressRatio(const Curve& oldCurve,const Curve& newCurve,
                                                  int64_t storedLevel,int64_t storedExp)
{
    const auto refused = [](ProgressRatioStatus status) {
        ProgressRatioResult result; result.status = status; return result;
    };
    if (!oldCurve) return refused(ProgressRatioStatus::InvalidOldCurve);
    if (!newCurve) return refused(ProgressRatioStatus::InvalidNewCurve);
    if (storedLevel < 1 || storedLevel > oldCurve.MaxLevel() || storedLevel > newCurve.MaxLevel())
        return refused(ProgressRatioStatus::InvalidLevel);
    if (storedExp < 0) return refused(ProgressRatioStatus::InvalidStoredExperience);
    return KeepLevelProgressRatioUnsigned(oldCurve,newCurve,static_cast<uint64_t>(storedLevel),
                                         static_cast<uint64_t>(storedExp));
}
} // namespace ExperienceProgressionRules
