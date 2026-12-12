#pragma once

#include "PartyExperienceRules.h"

#include <cstddef>
#include <cstdint>
#include <limits>

// Pure per-recipient reward arithmetic. Levels and eligible count come from
// the trusted death-time snapshot; this helper grants nothing and changes no
// character, roster, persistence or wire state.
namespace LevelDifferenceExpRules {

enum class Status {
    Ok, InvalidBaseExperience, InvalidEligibleCount, InvalidLevel,
    InvalidMinimumPolicy, Overflow
};

// LiteralFarLowerOnly is retained for reference comparisons only: it can yield
// 0 at d=-14 but 1 at d=-15 for small rewards. Live callers use ComposeApproved.
// The approved policy raises every eligible positive-base, sub-one result to 1;
// a zero-base NoReward monster still grants zero.
enum class MinimumPolicy { LiteralFarLowerOnly, MinOneForAllPositive };
inline constexpr MinimumPolicy kApprovedMinimumPolicy = MinimumPolicy::MinOneForAllPositive;

struct Rate {
    Status status = Status::InvalidLevel;
    int32_t difference = 0; // monster level - this recipient's OWN level
    uint32_t percent = 0;  // 0 when forcedOne; never interpret it as a zero award
    bool forcedOne = false;
    explicit operator bool() const { return status == Status::Ok; }
};

inline Rate Resolve(int64_t monsterLevel,int64_t recipientLevel)
{
    constexpr int64_t maxLevel = (std::numeric_limits<uint16_t>::max)();
    if (monsterLevel < 1 || monsterLevel > maxLevel || recipientLevel < 1 || recipientLevel > maxLevel)
        return {};
    Rate rate;
    rate.status = Status::Ok;
    rate.difference = static_cast<int32_t>(monsterLevel - recipientLevel);
    const int32_t d = rate.difference;
    if (d <= -15) rate.forcedOne = true;
    else if (d < -5) rate.percent = static_cast<uint32_t>(150 + 10 * d);
    else if (d <= 0) rate.percent = 100;
    else if (d < 10) rate.percent = 105;
    else if (d < 20) rate.percent = 110;
    else if (d < 30) rate.percent = 120;
    else if (d < 40) rate.percent = 130;
    else if (d < 50) rate.percent = 140;
    else rate.percent = 150;
    return rate;
}

struct Award {
    Status status = Status::InvalidBaseExperience;
    Rate rate;
    uint32_t partyBasisPoints = 0;
    int64_t experience = 0;
    explicit operator bool() const { return status == Status::Ok; }
};

// One final floor(base * partyBps * levelPercent / 1,000,000).
// Do NOT pass an already-rounded PartyExperienceRules::Plan share as base.
// eligibleN is the eligible-recipient count, not the full party population.
// Both policies honor the explicit d<=-15 override: positive base => exactly1,
// zero base =>0 (a NoReward monster never acquires a reward from a minimum).
// Levels are validated as positive uint16-domain values, independently of a
// live character cap. Unknown minimum policies fail even for zero base.
// No aggregate/pool, saturation, compiler extensions or floating math is used.
inline Award Compose(int64_t baseExperience,std::size_t eligibleN,int64_t monsterLevel,
                     int64_t recipientLevel,MinimumPolicy minimumPolicy)
{
    const auto refused = [](Status status) { Award award; award.status = status; return award; };
    if (minimumPolicy != MinimumPolicy::LiteralFarLowerOnly &&
        minimumPolicy != MinimumPolicy::MinOneForAllPositive)
        return refused(Status::InvalidMinimumPolicy);
    if (baseExperience < 0) return refused(Status::InvalidBaseExperience);
    const auto partyRate = PartyExperienceRules::ApprovedPerMemberRate(eligibleN);
    if (!partyRate) return refused(Status::InvalidEligibleCount);
    const Rate rate = Resolve(monsterLevel,recipientLevel);
    if (!rate) return refused(rate.status);

    Award award;
    award.status = Status::Ok;
    award.rate = rate;
    award.partyBasisPoints = *partyRate;
    if (baseExperience == 0) return award;
    if (rate.forcedOne) { award.experience = 1; return award; }

    constexpr uint64_t denominator = uint64_t(PartyExperienceRules::BasisPoints) * 100;
    const uint64_t factor = uint64_t(*partyRate) * rate.percent;
    const uint64_t base = static_cast<uint64_t>(baseExperience);
    const uint64_t limit = static_cast<uint64_t>((std::numeric_limits<int64_t>::max)());
    const uint64_t whole = base / denominator;
    // factor<=1,500,000; remainder<1,000,000, so their product fits uint64.
    // Decompose BEFORE multiplication; never discard the fractional party
    // share before applying the level multiplier.
    if (whole > limit / factor) return refused(Status::Overflow);
    const uint64_t high = whole * factor;
    const uint64_t low = ((base % denominator) * factor) / denominator;
    if (low > limit - high) return refused(Status::Overflow);
    const uint64_t result = high + low;
    award.experience = static_cast<int64_t>(result);
    if (result == 0 && minimumPolicy == MinimumPolicy::MinOneForAllPositive) award.experience = 1;
    return award;
}

// User-approved live entry point: base>0 means each eligible recipient receives
// at least one EXP. Keep Compose(...,LiteralFarLowerOnly) for reference tests,
// never as an implicit production default. Eligibility itself is caller-owned.
inline Award ComposeApproved(int64_t baseExperience,std::size_t eligibleN,int64_t monsterLevel,
                             int64_t recipientLevel)
{
    return Compose(baseExperience,eligibleN,monsterLevel,recipientLevel,kApprovedMinimumPolicy);
}

} // namespace LevelDifferenceExpRules
