#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

// Pure configuration/geometry rules. The server resolves BOTH levels from
// authoritative character/skill state. This module does not infer either one,
// choose class applicability, apply damage, or spend MP/start cooldowns.
namespace SkillAttackRules {

enum class Mode : uint8_t { Unconfigured = 0, SingleTarget = 1, Area = 2 };
enum class Growth : uint8_t { Unconstrained = 0, Nondecreasing = 1 };
enum class Error : uint8_t {
    None, MissingConfiguration, InvalidMode, InvalidGrowth, InvalidLevel, MissingValue,
    NonFinite, NegativeValue, DuplicateLevels, MissingLevelPair,
    NonMonotonic, InvalidTarget, DuplicateTarget, TargetMismatch, OutOfRange
};

struct Levels {
    uint32_t character = 0;
    uint32_t skill = 0;
};
struct LevelEntry {
    Levels levels;
    // Optional distinguishes a missing value from an explicitly configured 0.
    std::optional<double> castRange;
    std::optional<double> damage;
    std::optional<double> areaRadius;  // required for Area, unused for SingleTarget
};
struct Definition {
    Mode mode = Mode::Unconfigured;
    std::vector<LevelEntry> entries;
};
struct Resolved {
    Mode mode = Mode::Unconfigured;
    Levels levels;
    double castRange = 0;
    double damage = 0;
    std::optional<double> areaRadius;
};
struct Point { double x = 0, y = 0; };
struct Target { uint64_t id = 0; Point position; };
struct Decision { Error error; bool matches; };
struct Selection {
    Resolved rules;
    std::vector<uint64_t> targets;
};

inline bool Finite(Point p) { return std::isfinite(p.x) && std::isfinite(p.y); }
inline bool SameLevels(Levels a,Levels b) { return a.character == b.character && a.skill == b.skill; }
inline bool ValidLevels(Levels levels) { return levels.character != 0 && levels.skill != 0; }
inline bool KnownMode(Mode mode) { return mode == Mode::SingleTarget || mode == Mode::Area; }

inline Error Value(const std::optional<double>& value,bool required)
{
    if (!value) return required ? Error::MissingValue : Error::None;
    if (!std::isfinite(*value)) return Error::NonFinite;
    return *value < 0 ? Error::NegativeValue : Error::None;
}

// Nondecreasing checks each axis independently while holding the other fixed;
// staircase growth is permitted. Sparse tables are permitted but a query must
// have its EXACT pair: no interpolation, nearest level, clamp or fallback.
inline Error Validate(const Definition& definition,Growth growth = Growth::Unconstrained)
{
    if (!KnownMode(definition.mode)) return Error::InvalidMode;
    if (growth != Growth::Unconstrained && growth != Growth::Nondecreasing) return Error::InvalidGrowth;
    if (definition.entries.empty()) return Error::MissingConfiguration;
    for (std::size_t i = 0; i < definition.entries.size(); ++i) {
        const auto& entry = definition.entries[i];
        if (!ValidLevels(entry.levels)) return Error::InvalidLevel;
        for (const auto error : {Value(entry.castRange,true),Value(entry.damage,true),
                                 Value(entry.areaRadius,definition.mode == Mode::Area)})
            if (error != Error::None) return error;
        for (std::size_t j = 0; j < i; ++j) {
            const auto& other = definition.entries[j];
            if (SameLevels(entry.levels,other.levels)) return Error::DuplicateLevels;
            if (growth != Growth::Nondecreasing) continue;
            const bool sameCharacter = entry.levels.character == other.levels.character;
            const bool sameSkill = entry.levels.skill == other.levels.skill;
            if (!sameCharacter && !sameSkill) continue;
            const bool entryHigher = sameCharacter ? entry.levels.skill > other.levels.skill
                                                  : entry.levels.character > other.levels.character;
            const auto& higher = entryHigher ? entry : other;
            const auto& lower = entryHigher ? other : entry;
            if (*higher.castRange < *lower.castRange || *higher.damage < *lower.damage ||
                (definition.mode == Mode::Area && *higher.areaRadius < *lower.areaRadius))
                return Error::NonMonotonic;
        }
    }
    return Error::None;
}

// On failure, out is unchanged. Damage is the configured table value, not a
// percentage, attack multiplier, rounded integer, or automatic growth formula.
// Its units/quantization and any later arithmetic must be defined by the server.
inline Error Resolve(const Definition& definition,Levels levels,Resolved& out,
                     Growth growth = Growth::Unconstrained)
{
    if (!ValidLevels(levels)) return Error::InvalidLevel;
    const auto error = Validate(definition,growth);
    if (error != Error::None) return error;
    for (const auto& entry : definition.entries) {
        if (!SameLevels(entry.levels,levels)) continue;
        out = Resolved{definition.mode,levels,*entry.castRange,*entry.damage,entry.areaRadius};
        return Error::None;
    }
    return Error::MissingLevelPair;
}

inline Error Validate(const Resolved& rules)
{
    if (!ValidLevels(rules.levels)) return Error::InvalidLevel;
    if (!KnownMode(rules.mode)) return Error::InvalidMode;
    for (const auto error : {Value(rules.castRange,true),Value(rules.damage,true),
                             Value(rules.areaRadius,rules.mode == Mode::Area)})
        if (error != Error::None) return error;
    return Error::None;
}

namespace detail {
// Returns false early when the axis separation exceeds radius. Opposite-sign
// coordinates are bounded BEFORE adding magnitudes, so even finite coordinates
// near +/-DBL_MAX never overflow while subtracting/squaring a distance.
inline bool AxisWithin(double a,double b,double radius,double& distance)
{
    if ((a < 0) != (b < 0)) {
        const double aa = std::abs(a),bb = std::abs(b);
        if (aa > radius || bb > radius || aa > radius-bb) return false;
        distance = aa+bb;
    } else {
        distance = std::abs(a-b);  // same sign: the finite difference is representable
        if (distance > radius) return false;
    }
    return true;
}
}

inline Decision WithinCircle(Point centre,Point candidate,double radius)
{
    if (!Finite(centre) || !Finite(candidate) || !std::isfinite(radius)) return {Error::NonFinite,false};
    if (radius < 0) return {Error::NegativeValue,false};
    double dx = 0,dy = 0;
    if (!detail::AxisWithin(centre.x,candidate.x,radius,dx) ||
        !detail::AxisWithin(centre.y,candidate.y,radius,dy)) return {Error::None,false};
    if (radius == 0) return {Error::None,dx == 0 && dy == 0};
    // Ratios are in [0,1]; no squared world coordinates or unbounded hypot.
    return {Error::None,std::hypot(dx/radius,dy/radius) <= 1.0};
}

inline Decision WithinCastRange(const Resolved& rules,Point caster,Point castTarget)
{
    const auto error = Validate(rules);
    if (error != Error::None) return {error,false};
    return WithinCircle(caster,castTarget,rules.castRange);
}

// Area uses the explicitly supplied centre. Pass the cast target's authoritative
// position for target-centred AoE; this also permits an explicitly configured
// alternate centre without silently using the caster's position. SingleTarget
// matches only the designated identity, regardless of nearby entities.
inline Decision Affects(const Resolved& rules,uint64_t designatedTarget,Point centre,Target candidate)
{
    const auto error = Validate(rules);
    if (error != Error::None) return {error,false};
    if (!designatedTarget || !candidate.id) return {Error::InvalidTarget,false};
    if (!Finite(centre) || !Finite(candidate.position)) return {Error::NonFinite,false};
    if (rules.mode == Mode::SingleTarget) return {Error::None,candidate.id == designatedTarget};
    return WithinCircle(centre,candidate.position,*rules.areaRadius);
}

// Convenience query: range-check the cast target, then select from one stable
// authoritative candidate snapshot, using that target as the AoE circle centre.
// Caller must prefilter alive/eligible/hostile entities and use one identity
// namespace. No duplicate identity may be hit twice. All failures leave out
// unchanged, so callers can validate before spending resources or mutating HP.
inline Error SelectTargets(const Definition& definition,Levels levels,Point caster,Target castTarget,
                           const std::vector<Target>& candidates,Selection& out,
                           Growth growth = Growth::Unconstrained)
{
    Selection selected;
    auto error = Resolve(definition,levels,selected.rules,growth);
    if (error != Error::None) return error;
    if (!castTarget.id) return Error::InvalidTarget;
    const auto range = WithinCastRange(selected.rules,caster,castTarget.position);
    if (range.error != Error::None) return range.error;
    if (!range.matches) return Error::OutOfRange;
    bool foundTarget = false;
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        const auto& candidate = candidates[i];
        if (!candidate.id) return Error::InvalidTarget;
        if (!Finite(candidate.position)) return Error::NonFinite;
        for (std::size_t j = 0; j < i; ++j)
            if (candidate.id == candidates[j].id) return Error::DuplicateTarget;
        if (candidate.id == castTarget.id) {
            if (candidate.position.x != castTarget.position.x || candidate.position.y != castTarget.position.y)
                return Error::TargetMismatch;
            foundTarget = true;
        }
        const auto decision = Affects(selected.rules,castTarget.id,castTarget.position,candidate);
        if (decision.error != Error::None) return decision.error;
        if (decision.matches) selected.targets.push_back(candidate.id);
    }
    if (!foundTarget) return Error::InvalidTarget;
    out = std::move(selected);
    return Error::None;
}

} // namespace SkillAttackRules
