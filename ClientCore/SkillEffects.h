#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>

namespace mmo::client {

enum class SkillEffectPhase : uint8_t { Cast, Impact };

// World-plane radians: east=0, south=+Pi/2. Camera projection is separate.
inline constexpr double SkillEffectPi = 3.14159265358979323846;
// Presentation anchor only; authoritative targeting/geometry remain server-owned.
inline bool IsCasterAnchoredSkillEffect(uint32_t skillId) noexcept
{
    return skillId == 2 || skillId == 3 || skillId == 7 || skillId == 11 || skillId == 14;
}
inline double NormalizeSkillFacing(double radians) noexcept
{
    return std::isfinite(radians) ? std::remainder(radians, 2 * SkillEffectPi) : radians;
}
inline double ResolveSkillFacing(double originX, double originY, double targetX, double targetY,
                                 double fallback) noexcept
{
    const double dx = targetX - originX, dy = targetY - originY;
    if (!std::isfinite(dx) || !std::isfinite(dy))
        return std::numeric_limits<double>::quiet_NaN();
    return std::hypot(dx, dy) > 0.001 ? std::atan2(dy, dx) : NormalizeSkillFacing(fallback);
}
inline std::array<double, 2> SkillEffectOffset(double forward, double side, double facing) noexcept
{
    const double heading = NormalizeSkillFacing(facing);
    const double c = std::cos(heading), s = std::sin(heading);
    return {{forward * c - side * s, forward * s + side * c}};
}

struct SkillEffectEvent {
    uint32_t actorId = 0;
    uint32_t skillId = 0;
    int characterClass = 0;
    int slot = 0;
    int level = 1; // Character level, never a learned skill rank.
    double originX = 0, originY = 0, targetX = 0, targetY = 0;
    double facingRadians = 0; // Captured world-facing; later actor/camera turns do not change this event.
    uint64_t startedMs = 0;
    uint64_t serial = 0; // Assigned by the queue, not trusted from callers.
    SkillEffectPhase phase = SkillEffectPhase::Cast;
    bool genericImpact = false; // Wire hit lacks an exact skill: use class motif only.
};

struct SkillEffectProfile {
    double radiusTiles = 0;
    uint64_t lifetimeMs = 0; // Zero identifies an invalid class/slot.
    uint16_t particles = 0;
    uint8_t layers = 0;
    double brightness = 0;
    uint32_t primaryRgb = 0, secondaryRgb = 0;
};

// Presentation budgets only. These radii are decorative extents and must never
// decide damage, target selection, authoritative range, or whether a hit occurs.
// IDs/slot order match Server/Core/GameData.h: Slash..Execute, Fireball..Meteor,
// Arrow Shot..Rain of Arrows, Backstab..Death Mark (four skills per class).
inline SkillEffectProfile DescribeSkillEffect(int characterClass, int slot, int characterLevel)
{
    if (characterClass < 0 || characterClass >= 4 || slot < 0 || slot >= 4) return {};
    struct Style { double radius; uint16_t particles; uint32_t primary, secondary; };
    static constexpr std::array<Style, 16> styles{{
        {0.85, 16, 0xffbd58, 0xff7040}, {1.35, 28, 0xffa340, 0xffe394},
        {1.10, 24, 0xffda76, 0xff9a42}, {1.25, 32, 0xff633d, 0xffd063},
        {1.00, 24, 0xff7138, 0xffd266}, {1.50, 32, 0x79dfff, 0xd6f6ff},
        {1.10, 24, 0x7effbd, 0xffe6a0}, {1.80, 40, 0xff974c, 0xff414e},
        {0.80, 16, 0x70e9d3, 0xb8f79c}, {1.20, 26, 0x6deeb5, 0xcaff8e},
        {1.00, 20, 0xe9ff95, 0x7cda9a}, {1.65, 36, 0x96f7ba, 0xffe585},
        {0.75, 18, 0xbc9aff, 0xf0c2ff}, {1.05, 24, 0x8f8aff, 0xdbc8ff},
        {0.90, 26, 0xa8ed62, 0x9a67e8}, {1.25, 34, 0xf685cf, 0xb194ff}
    }};
    const auto& style = styles[static_cast<std::size_t>(characterClass * 4 + slot)];
    // Approved character progression reaches level1000. Decorative resource
    // caps stay fixed while continuous growth remains visible after level100.
    const int level = std::clamp(characterLevel, 1, 1000);
    const double growth = static_cast<double>(level - 1) / 999.0;
    const auto tier = static_cast<uint8_t>((level - 1) / 250);
    return {style.radius * (1.0 + 1.5 * growth),
            static_cast<uint64_t>(650 + slot * 100 + tier * 100),
            static_cast<uint16_t>(style.particles + (level - 1) * 96 / 999),
            static_cast<uint8_t>(2 + tier), 0.55 + 0.45 * growth,
            style.primary, style.secondary};
}

class SkillEffectQueue {
public:
    static constexpr std::size_t MaxEntries = 64;
    static constexpr double MaxCoordinate = 1000000.0;

    uint64_t Add(SkillEffectEvent event, uint64_t now)
    {
        const auto profile = DescribeSkillEffect(event.characterClass, event.slot, event.level);
        if (!profile.lifetimeMs || !event.actorId ||
            (event.phase != SkillEffectPhase::Cast && event.phase != SkillEffectPhase::Impact) ||
            (event.genericImpact ? (event.phase != SkillEffectPhase::Impact || event.skillId != 0 || event.slot != 0)
                                 : event.skillId != static_cast<uint32_t>(event.characterClass * 4 + event.slot + 1)) ||
            !ValidCoordinate(event.originX) || !ValidCoordinate(event.originY) ||
            !ValidCoordinate(event.targetX) || !ValidCoordinate(event.targetY) ||
            !std::isfinite(event.facingRadians) ||
            now < event.startedMs || now - event.startedMs >= profile.lifetimeMs ||
            lastSerial_ == std::numeric_limits<uint64_t>::max()) return 0;

        Prune(now);
        event.level = std::clamp(event.level, 1, 1000);
        event.facingRadians = NormalizeSkillFacing(event.facingRadians);
        event.serial = ++lastSerial_;
        if (events_.size() >= MaxEntries) events_.pop_front();
        events_.push_back(event);
        return event.serial;
    }

    void Prune(uint64_t now)
    {
        // Clear on clock reversal, even when all events predate the new time.
        // Do not let a rewind lengthen the presentation lifetime of an event.
        if (haveClock_ && now < lastNow_) events_.clear();
        lastNow_ = now;
        haveClock_ = true;
        events_.erase(std::remove_if(events_.begin(), events_.end(), [now](const SkillEffectEvent& event) {
            return now < event.startedMs || now - event.startedMs >=
                DescribeSkillEffect(event.characterClass, event.slot, event.level).lifetimeMs;
        }), events_.end());
    }

    bool Remove(uint64_t serial)
    {
        const auto it = std::find_if(events_.begin(), events_.end(), [serial](const SkillEffectEvent& event) {
            return event.serial == serial;
        });
        if (it == events_.end()) return false;
        events_.erase(it);
        return true;
    }

    void RemoveActor(uint32_t actorId)
    {
        events_.erase(std::remove_if(events_.begin(), events_.end(), [actorId](const SkillEffectEvent& event) {
            return event.actorId == actorId;
        }), events_.end());
    }

    void Clear() { events_.clear(); } // Serial identity survives map changes.
    const std::deque<SkillEffectEvent>& Events() const { return events_; }

private:
    static bool ValidCoordinate(double coordinate)
    {
        return std::isfinite(coordinate) && std::abs(coordinate) <= MaxCoordinate;
    }

    std::deque<SkillEffectEvent> events_;
    uint64_t lastSerial_ = 0;
    uint64_t lastNow_ = 0;
    bool haveClock_ = false;
};

} // namespace mmo::client
