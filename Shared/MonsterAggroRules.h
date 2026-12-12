#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

// Primary chase/aggro target allocation only. Collateral/cone damage neither
// acquires a slot nor grants immunity when a character's primary slots are full.
namespace MonsterAggroRules {
using MonsterId = uint64_t;
using CharacterId = uint64_t;
inline constexpr std::size_t NormalCapacity = 5;
inline constexpr std::size_t TimedCapacity = 8;

// The server supplies verified authority and timestamps in one trusted clock
// domain. This is not a purchase, duration, persistence or client-claim API.
// The timed benefit is exactly eight slots; six/seven are not product tiers.
struct Entitlement {
    bool serverVerified = false;
    int64_t validFromMs = 0;
    int64_t validUntilMs = 0;
};

inline std::size_t Capacity(const Entitlement& entitlement,int64_t nowMs)
{
    return entitlement.serverVerified && nowMs >= 0 && entitlement.validFromMs >= 0 &&
        entitlement.validUntilMs > entitlement.validFromMs && nowMs >= entitlement.validFromMs &&
        nowMs < entitlement.validUntilMs ? TimedCapacity : NormalCapacity;
}

struct Assignment { MonsterId monster = 0; CharacterId character = 0; };
enum class AssignStatus { Assigned, Unchanged, Full, Invalid };
struct AssignResult {
    AssignStatus status = AssignStatus::Invalid;
    CharacterId previousTarget = 0;
    // Expiry/downgrade and attack-triggered replacement releases must reach AI
    // even if allocation is refused. Apply releases BEFORE applying Assigned to
    // the incoming monster: expiry can have released that same monster first.
    // This helper cannot clear a caller's actual AI chase target.
    std::vector<Assignment> released;
};

// One authoritative owner/thread. Counts are derived from assignments; there
// is no parallel mutable counter to drift. Counting/reconciliation scans tracked
// monsters; this is a small rule helper, not an AOI/world scaling claim.
class Tracker {
public:
    CharacterId Target(MonsterId monster) const
    {
        const auto found = assignments_.find(monster);
        return found == assignments_.end() ? 0 : found->second;
    }

    std::size_t Count(CharacterId character) const
    {
        std::size_t count = 0;
        for (const auto& entry : assignments_) if (entry.second == character) ++count;
        return count;
    }

    std::size_t CapacityFor(CharacterId character,int64_t nowMs) const
    {
        const auto found = entitlements_.find(character);
        return found == entitlements_.end() ? NormalCapacity : Capacity(found->second,nowMs);
    }

    // Always reconcile immediately after a server entitlement change. Lowest
    // monster IDs are retained; this deterministic technical policy can be
    // replaced later if gameplay requires a different retention priority.
    std::vector<Assignment> UpdateEntitlement(CharacterId character,const Entitlement& entitlement,int64_t nowMs)
    {
        if (!character) return {};
        entitlements_[character] = entitlement;
        return ReconcileCharacter(character,nowMs);
    }

    // Call every authoritative AI tick/time advancement, including when no
    // new monster requests a target. A passive object has no background clock.
    // After this call expired/invalid grants cannot leave eight occupied slots.
    std::vector<Assignment> ReconcileAll(int64_t nowMs)
    {
        std::map<CharacterId,std::size_t> kept;
        std::vector<Assignment> released;
        for (auto it = assignments_.begin(); it != assignments_.end();) {
            if (kept[it->second] < CapacityFor(it->second,nowMs)) {
                ++kept[it->second]; ++it;
            } else {
                released.push_back({it->first,it->second});
                it = assignments_.erase(it);
            }
        }
        return released;
    }

    // Natural AI acquisition: a full destination REFUSES without evicting an
    // existing chase. Do not use OnAttack for passive scanning/proximity, or a
    // full character's chasing monsters would churn on every AI scan.
    AssignResult TryAssign(MonsterId monster,CharacterId character,int64_t nowMs)
    {
        AssignResult result;
        if (!monster || !character) return result;
        result.previousTarget = Target(monster);
        // Only this destination is reconciled here: a full retarget must not
        // remove the monster's old assignment on another character.
        result.released = ReconcileCharacter(character,nowMs);
        if (Target(monster) == character) {
            result.status = AssignStatus::Unchanged;
            return result;
        }
        if (Count(character) >= CapacityFor(character,nowMs)) {
            result.status = AssignStatus::Full;
            return result;
        }
        assignments_[monster] = character;
        result.status = AssignStatus::Assigned;
        return result;
    }

    // An authoritative accepted attack transfers this monster's primary chase
    // to its attacker. If the attacker is full, replace exactly one existing
    // chase after reconciling expiries. Highest monster ID is released; this is
    // a deterministic TECHNICAL choice matching expiry's low-ID retention, not
    // a distance, damage, priority or threat policy. The caller can replace this
    // technical choice later when a gameplay retention policy is specified.
    // A stable same-target repeat is Unchanged and never evicts another chase.
    AssignResult OnAttack(MonsterId monster,CharacterId attacker,int64_t nowMs)
    {
        AssignResult result;
        if (!monster || !attacker || nowMs < 0) return result;
        result.previousTarget = Target(monster);
        result.released = ReconcileAll(nowMs);
        if (Target(monster) == attacker) {
            result.status = AssignStatus::Unchanged;
            return result;
        }
        if (Count(attacker) >= CapacityFor(attacker,nowMs)) {
            MonsterId replaced = 0;
            for (auto it = assignments_.rbegin(); it != assignments_.rend(); ++it) {
                if (it->second == attacker) { replaced = it->first; break; }
            }
            // Count/capacity above guarantees a victim for the current 5/8
            // capacities. Refuse if that invariant ever changes unexpectedly.
            if (!replaced) return result;
            assignments_.erase(replaced);
            result.released.push_back({replaced,attacker});
        }
        assignments_[monster] = attacker;
        result.status = AssignStatus::Assigned;
        return result;
    }

    // The caller releases targets on monster death/despawn/leash/leave.
    bool Release(MonsterId monster) { return assignments_.erase(monster) != 0; }

    // Character death/leave/disconnect must release all primary targets and
    // discard this tracker session's entitlement so a reused ID inherits none.
    std::vector<Assignment> ReleaseCharacter(CharacterId character)
    {
        std::vector<Assignment> released;
        for (auto it = assignments_.begin(); it != assignments_.end();) {
            if (it->second == character) {
                released.push_back({it->first,it->second});
                it = assignments_.erase(it);
            } else ++it;
        }
        entitlements_.erase(character);
        return released;
    }

    std::vector<Assignment> Snapshot() const
    {
        std::vector<Assignment> result;
        for (const auto& entry : assignments_) result.push_back({entry.first,entry.second});
        return result;
    }

private:
    std::vector<Assignment> ReconcileCharacter(CharacterId character,int64_t nowMs)
    {
        std::size_t kept = 0;
        const auto capacity = CapacityFor(character,nowMs);
        std::vector<Assignment> released;
        for (auto it = assignments_.begin(); it != assignments_.end();) {
            if (it->second != character) { ++it; continue; }
            if (kept < capacity) { ++kept; ++it; }
            else {
                released.push_back({it->first,it->second});
                it = assignments_.erase(it);
            }
        }
        return released;
    }

    std::map<MonsterId,CharacterId> assignments_;
    std::map<CharacterId,Entitlement> entitlements_;
};
} // namespace MonsterAggroRules
