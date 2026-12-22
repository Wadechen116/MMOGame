#pragma once

#include "WorldViewRules.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cmath>
#include <limits>
#include <optional>
#include <type_traits>
#include <vector>

namespace PartyExperienceRules {

inline constexpr std::size_t MaxMembers = 7;
inline constexpr uint32_t BasisPoints = 10000;

namespace detail {
// At most seven IDs: a bounded insertion sort avoids the generic sort's
// sixteen-element fast path and GCC15's array-bounds warning for this array.
// Callers have already checked that count does not exceed MaxMembers.
inline void SortIdPrefix(std::array<int64_t, MaxMembers>& ids, std::size_t count)
{
    for (std::size_t i = 1; i < count; ++i) {
        const int64_t id = ids[i];
        std::size_t j = i;
        while (j > 0 && id < ids[j - 1]) {
            ids[j] = ids[j - 1];
            --j;
        }
        ids[j] = id;
    }
}
} // namespace detail

// USER-approved per-recipient rates: 1=100%, 2=95%, ... 7=70%.
// This is NOT a whole-party pool. Invalid population sizes have no rate.
inline std::optional<uint32_t> ApprovedPerMemberRate(std::size_t members)
{
    if (members < 1 || members > MaxMembers) return std::nullopt;
    return BasisPoints - uint32_t(members - 1) * 500u;
}

struct ApprovedPolicy {
    std::optional<uint32_t> PerMemberBasisPoints(std::size_t members) const
    { return ApprovedPerMemberRate(members); }
};

// Explicit per-member overrides for arithmetic testing/future balance work.
// Defaults are the approved policy. Passing a custom Config is an intentional
// override, not a different member-count choice; solo remains fixed at 100%.
class Config {
public:
    Config()
    {
        for (std::size_t members = 1; members <= MaxMembers; ++members)
            perMember_[members - 1] = *ApprovedPerMemberRate(members);
    }
    bool SetPerMemberBasisPoints(std::size_t members,uint32_t value)
    {
        if (members < 2 || members > MaxMembers) return false;
        perMember_[members - 1] = value;
        return true;
    }
    std::optional<uint32_t> PerMemberBasisPoints(std::size_t members) const
    {
        if (members < 1 || members > MaxMembers) return std::nullopt;
        return perMember_[members - 1];
    }
private:
    std::array<uint32_t,MaxMembers> perMember_{};
};

enum class Status {
    Ok,
    InvalidBaseExperience,
    InvalidCharacterId,
    InvalidRoster,
    NoEligibleCharacters,
    TooManyMembers,
    InvalidKillGeometry,
    Unconfigured,
    Overflow
};

struct KillSnapshot {
    uint32_t mapId = 0;
    double x = 0, y = 0;
};

struct MemberSnapshot {
    int64_t characterId = 0;
    uint32_t mapId = 0;
    bool online = false;
    bool alive = false;
    double x = 0, y = 0;
};

struct Eligibility {
    Status status = Status::NoEligibleCharacters;
    std::size_t memberCount = 0;
    std::array<int64_t, MaxMembers> ids{};
    explicit operator bool() const { return status == Status::Ok; }
};

// Caller freezes the trusted party roster/life/map/position AT KILL TIME.
// Qualification is online + alive + same map + finite position within the
// minimap's fixed inclusive 18-world-tile circle around the killed monster.
// The distance is symmetric, so this is also the monster inside each player's
// minimap circle. Camera zoom and pixel coordinates cannot affect eligibility.
// Duplicate/nonpositive roster IDs are refused, including ineligible entries.
inline Eligibility FilterEligible(const KillSnapshot& kill,const std::vector<MemberSnapshot>& roster)
{
    const auto refused = [](Status status) { Eligibility p; p.status = status; return p; };
    constexpr double radius = WorldViewRules::kMinimapRadiusTiles;
    if (kill.mapId == 0 || !std::isfinite(kill.x) || !std::isfinite(kill.y))
        return refused(Status::InvalidKillGeometry);
    if (roster.size() > MaxMembers) return refused(Status::TooManyMembers);
    std::array<int64_t, MaxMembers> seen{};
    std::size_t seenCount = 0;
    Eligibility eligible;
    eligible.status = Status::Ok;
    for (const auto& member : roster) {
        if (member.characterId <= 0) return refused(Status::InvalidCharacterId);
        if (std::find(seen.begin(), seen.begin() + seenCount, member.characterId) != seen.begin() + seenCount)
            return refused(Status::InvalidRoster);
        seen[seenCount++] = member.characterId;
        if (!member.online || !member.alive || member.mapId != kill.mapId ||
            !std::isfinite(member.x) || !std::isfinite(member.y)) continue;
        const double dx = member.x - kill.x, dy = member.y - kill.y;
        if (!std::isfinite(dx) || !std::isfinite(dy)) continue;
        const double scale = (std::max)(std::abs(dx), std::abs(dy));
        if (scale > radius) continue;
        // Max-component scaling handles subnormal and extreme finite inputs
        // without squaring coordinates or overflowing a distance/radius ratio.
        if (scale > 0 && radius * 0.5 < scale &&
            std::hypot(dx / scale, dy / scale) > radius / scale) continue;
        eligible.ids[eligible.memberCount++] = member.characterId;
    }
    detail::SortIdPrefix(eligible.ids, eligible.memberCount);
    return eligible;
}

struct Share {
    int64_t characterId = 0;
    int64_t experience = 0;
};

struct Plan {
    Status status = Status::NoEligibleCharacters;
    uint32_t perMemberBasisPoints = 0;
    int64_t perMemberExperience = 0;
    std::size_t memberCount = 0;
    std::array<Share, MaxMembers> shares{}; // Valid prefix [0,memberCount), ascending permanent character ID.
    explicit operator bool() const { return status == Status::Ok; }
};

// Arithmetic only, with approved policy by default. The rate population is
// EXACTLY the eligible-recipient count: there is no full-roster-N argument.
// Each eligible member independently receives floor(baseEXP * rate / 10000).
// No total pool, division by member count, or low-ID remainder redistribution
// exists. Small EXP may produce zero for EVERY member; no minimum is invented.
// IDs are sorted only for deterministic output, never to favor a recipient.
// This plan changes no DB, level, HP, gold, inventory or notification state.
// Per-recipient values must fit int64. There is intentionally no signed-int64
// aggregate field: several individually valid awards may sum beyond int64.
// Callers must credit each share transactionally rather than recompute a pool.
// Custom policies are explicit arithmetic overrides, not approved live balance.
// Missing custom rates still refuse even when base EXP is zero.
template <class Policy = ApprovedPolicy>
inline Plan Calculate(int64_t baseExperience,const std::vector<int64_t>& eligible,const Policy& policy = Policy{})
{
    const auto refused = [](Status status) { Plan p; p.status = status; return p; };
    if (baseExperience < 0) return refused(Status::InvalidBaseExperience);
    if (eligible.size() > MaxMembers) return refused(Status::TooManyMembers);
    std::array<int64_t,MaxMembers> ids{};
    std::size_t count = 0;
    for (const int64_t id : eligible) {
        if (id <= 0) return refused(Status::InvalidCharacterId);
        if (std::find(ids.begin(),ids.begin() + count,id) != ids.begin() + count)
            return refused(Status::InvalidRoster);
        ids[count++] = id;
    }
    if (count == 0) return refused(Status::NoEligibleCharacters);
    detail::SortIdPrefix(ids,count);
    const auto rate = policy.PerMemberBasisPoints(count);
    static_assert(std::is_same<decltype(rate),const std::optional<uint32_t>>::value,
                  "PerMemberBasisPoints must return optional<uint32_t> for bounded arithmetic");
    if (!rate) return refused(Status::Unconfigured);

    // Avoid overflowing base*rate, without non-portable __int128. The tail
    // product is bounded by 9999*UINT32_MAX and fits uint64_t.
    const uint64_t base = static_cast<uint64_t>(baseExperience);
    const uint64_t limit = static_cast<uint64_t>((std::numeric_limits<int64_t>::max)());
    const uint64_t whole = base / BasisPoints;
    if (*rate != 0 && whole > limit / *rate) return refused(Status::Overflow);
    const uint64_t high = whole * *rate;
    const uint64_t low = ((base % BasisPoints) * *rate) / BasisPoints;
    if (low > limit - high) return refused(Status::Overflow);
    const int64_t each = static_cast<int64_t>(high + low);

    Plan plan;
    plan.status = Status::Ok;
    plan.perMemberBasisPoints = *rate;
    plan.perMemberExperience = each;
    plan.memberCount = count;
    for (std::size_t i = 0; i < count; ++i) plan.shares[i] = Share{ids[i],each};
    return plan;
}

} // namespace PartyExperienceRules
