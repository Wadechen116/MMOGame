#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>

namespace mmo::client {

enum class HitTargetKind : uint8_t { Player = 1, Monster = 2 };

struct FloatingDamage {
    HitTargetKind kind;
    uint32_t id;
    int32_t damage;
    bool critical;
    double x, y;
    uint64_t bornMs;
    uint8_t lane;
    uint16_t monsterType = 0; // diagnostic catalog ID retained across MonsterDie
    double bodyLength = 1.0; // resolved full length at hit acceptance; never re-looked up for this label
};

// Presentation only: callers supply accepted hit events and positions. This
// queue never changes HP, invents misses from zero damage, or infers hits from
// unrelated packets. The entity kind is part of the target's identity.
class FloatingDamageQueue {
public:
    static constexpr uint64_t LifetimeMs = 900;
    static constexpr std::size_t MaxEntries = 128;
    static constexpr std::size_t MaxPerTarget = 4;

    bool Add(HitTargetKind kind, uint32_t id, int32_t damage, bool critical,
             double x, double y, uint64_t now, uint16_t monsterType = 0, double bodyLength = 1.0)
    {
        if ((kind != HitTargetKind::Player && kind != HitTargetKind::Monster) ||
            id == 0 || damage <= 0 || damage > 1000000000 ||
            !std::isfinite(x) || !std::isfinite(y) ||
            !std::isfinite(bodyLength) || bodyLength <= 0) return false;

        Prune(now);
        const auto sameTarget = [kind, id](const FloatingDamage& hit) {
            return hit.kind == kind && hit.id == id;
        };
        if (std::count_if(entries_.begin(), entries_.end(), sameTarget) >=
            static_cast<std::deque<FloatingDamage>::difference_type>(MaxPerTarget)) {
            entries_.erase(std::find_if(entries_.begin(), entries_.end(), sameTarget));
        }
        if (entries_.size() >= MaxEntries) entries_.pop_front();

        std::array<bool, MaxPerTarget> occupied{};
        for (const auto& hit : entries_)
            if (sameTarget(hit)) occupied[hit.lane] = true;
        uint8_t lane = 0;
        while (lane < MaxPerTarget && occupied[lane]) ++lane;
        entries_.push_back(FloatingDamage{kind, id, damage, critical, x, y, now, lane, monsterType, bodyLength});
        return true;
    }

    void Prune(uint64_t now)
    {
        entries_.erase(std::remove_if(entries_.begin(), entries_.end(), [now](const FloatingDamage& hit) {
            // Reject future entries after a caller-clock reversal. Compare
            // before subtracting; neither expiration nor wrap can overflow.
            return now < hit.bornMs || now - hit.bornMs >= LifetimeMs;
        }), entries_.end());
    }

    void Remove(HitTargetKind kind, uint32_t id)
    {
        entries_.erase(std::remove_if(entries_.begin(), entries_.end(), [kind, id](const FloatingDamage& hit) {
            return hit.kind == kind && hit.id == id;
        }), entries_.end());
    }

    void Clear() { entries_.clear(); }
    const std::deque<FloatingDamage>& Entries() const { return entries_; }

private:
    std::deque<FloatingDamage> entries_;
};

} // namespace mmo::client
