#pragma once
// Schema17 party award plan (pure, no DB). Local adapter in Persistence: the Codex-owned Shared helper
// JoinedRosterRewardPlan is not ACKed/available yet (DESIGN-v2 §1), so the backend composes ONLY the two existing,
// confirmed pieces itself:
//   EXP  : LevelDifferenceExpRules::ComposeApproved(baseExp, N, monsterLevel, recipient's own level) per recipient
//          (one final floor, min 1 for base > 0, 0 for base 0). Never PartyExperienceRules::Calculate + a 2nd multiply.
//   Gold : equal split among the same eligible set: base/n each, the first base%n recipients by CharId get +1.
//          Nobody eligible -> the killer gets the whole gold (user decision 2026-12-22).
// Eligibility filtering (range, alive, online, same map) is the caller's (GameServer, death-time snapshot); this plan
// only validates the shape (sorted unique ids, <= 7, levels in the curve-16 domain) and computes the intended values.
// Store capping (gold UINT32_MAX per character, EXP curve 16 / INT64_MAX) happens at apply time and is recorded.
#include "../../Shared/LevelDifferenceExpRules.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace mmo::store::party17 {

inline constexpr std::size_t kMaxRecipients = 7;
inline constexpr int64_t kGoldCap = 0xffffffffLL;     // characters.gold domain
inline constexpr int64_t kMaxCharLevel = 1000;        // curve 16
inline constexpr int64_t kMaxMonsterLevel = 65535;    // LevelDifferenceExpRules::Resolve domain

struct Member {
    int64_t characterId = 0;
    int64_t level = 0;  // own level frozen at death
};
struct Line {
    int64_t characterId = 0;
    int64_t level = 0;
    int64_t expIntended = 0;
    int64_t goldIntended = 0;
};
enum class PlanStatus { Ok, InvalidInput, Overflow };
struct Plan {
    PlanStatus status = PlanStatus::InvalidInput;
    std::vector<Line> lines;          // ascending CharId; empty = explicit empty eligible set
    int64_t killerFallbackGold = 0;   // > 0 only when lines is empty and the monster has gold
    explicit operator bool() const { return status == PlanStatus::Ok; }
};

inline Plan BuildPlan(int64_t baseExp, int64_t baseGold, int64_t monsterLevel, const std::vector<Member>& eligible)
{
    Plan p;
    if (baseExp < 0 || baseGold < 0 || baseGold > kGoldCap || monsterLevel < 1 || monsterLevel > kMaxMonsterLevel ||
        eligible.size() > kMaxRecipients)
        return p;
    for (std::size_t i = 0; i < eligible.size(); ++i) {
        const Member& m = eligible[i];
        if (m.characterId <= 0 || m.level < 1 || m.level > kMaxCharLevel) return p;
        if (i > 0 && eligible[i - 1].characterId >= m.characterId) return p;  // strictly ascending, no duplicate
    }
    if (eligible.empty()) {
        p.killerFallbackGold = baseGold;
        p.status = PlanStatus::Ok;
        return p;
    }
    const int64_t n = int64_t(eligible.size());
    const int64_t share = baseGold / n, extra = baseGold % n;
    p.lines.reserve(eligible.size());
    for (std::size_t i = 0; i < eligible.size(); ++i) {
        const auto a = LevelDifferenceExpRules::ComposeApproved(baseExp, eligible.size(), monsterLevel, eligible[i].level);
        if (!a) {
            p.lines.clear();
            p.status = a.status == LevelDifferenceExpRules::Status::Overflow ? PlanStatus::Overflow : PlanStatus::InvalidInput;
            return p;
        }
        p.lines.push_back({eligible[i].characterId, eligible[i].level, a.experience, share + (int64_t(i) < extra ? 1 : 0)});
    }
    p.status = PlanStatus::Ok;
    return p;
}

}  // namespace mmo::store::party17
