#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

// Candidate-only validation. Success does not authorize/apply a catalog, grant
// rewards, choose spawn coordinates, or change any runtime/wire representation.
namespace MonsterCatalogRules {
inline constexpr std::size_t MapCount = 25;
inline constexpr std::size_t MaxCatalogEntries = 4096; // engineering bound, not content quantity
inline constexpr std::size_t LegacyTypeCount = 7;
enum class Category : uint8_t { Unspecified = 0, Normal = 1, Boss = 2 };
enum class BossPlacement : uint8_t { Unspecified = 0, Deep = 1 };
enum class Error : uint8_t {
    None, TooManyEntries, WrongMapCount, InvalidExpectedCount, InvalidMap,
    DuplicateMap, InvalidType, DuplicateType, InvalidCategory, InvalidLevel,
    InvalidBodyLength, MissingText, WrongNormalCount, MissingBoss,
    InvalidBossPlacement, MissingReference, WrongOwner, WrongCategory,
    DuplicateReference, UnreferencedEntry, TooManyLegacyEntries
};
struct Entry {
    uint16_t typeId = 0;
    Category category = Category::Unspecified;
    uint16_t owningMapId = 0;
    uint16_t level = 0;
    double bodyLength = 0; // full length, world tiles; approved data supplies value
    std::string nameZh, nameEn, renderKey;
};
struct MapConfig {
    uint16_t mapId = 0;
    std::vector<uint16_t> normalTypes;
    std::optional<uint16_t> bossType;
    BossPlacement bossPlacement = BossPlacement::Unspecified;
};
// Legacy 0..6 presentation bridge is separate from the new 25-map species.
// It neither renumbers a legacy type nor maps one onto a newly invented kind.
struct LegacyPresentation {
    uint16_t typeId = 0;
    double bodyLength = 0;
    std::string nameZh, nameEn, renderKey;
};
using ExpectedNormalCounts = std::array<std::size_t,MapCount>;
struct Result {
    Error error = Error::None;
    uint16_t mapId = 0, typeId = 0;
    explicit operator bool() const { return error == Error::None; }
};
inline bool HasText(const std::string& text)
{
    for (const char c : text)
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n' && c != '\f' && c != '\v') return true;
    return false;
}
inline Result ValidateLegacy(const std::vector<LegacyPresentation>& legacy)
{
    if (legacy.size() > LegacyTypeCount) return {Error::TooManyLegacyEntries};
    std::set<uint16_t> ids;
    for (const auto& entry : legacy) {
        if (entry.typeId >= LegacyTypeCount) return {Error::InvalidType,0,entry.typeId};
        if (!ids.insert(entry.typeId).second) return {Error::DuplicateType,0,entry.typeId};
        if (!std::isfinite(entry.bodyLength) || entry.bodyLength <= 0)
            return {Error::InvalidBodyLength,0,entry.typeId};
        if (!HasText(entry.nameZh) || !HasText(entry.nameEn) || !HasText(entry.renderKey))
            return {Error::MissingText,0,entry.typeId};
    }
    return {};
}
// Every candidate is checked as a whole. expectedNormalCounts is REQUIRED:
// approximately ten is content policy, not an implicit hardcoded count here.
// Maps 1..25: normal levels [20*(map-1)+1,20*map], boss exactly 20*map+20.
// Special level-1000 bosses have no enabled path in this catalog profile.
inline Result Validate(const std::vector<Entry>& entries,const std::vector<MapConfig>& maps,
                       const ExpectedNormalCounts& expectedNormalCounts,
                       const std::vector<LegacyPresentation>& legacy = {})
{
    if (entries.size() > MaxCatalogEntries) return {Error::TooManyEntries};
    if (maps.size() != MapCount) return {Error::WrongMapCount};
    std::size_t expectedTotal = MapCount;
    for (const auto count : expectedNormalCounts) {
        if (count == 0 || count > MaxCatalogEntries - expectedTotal)
            return {Error::InvalidExpectedCount};
        expectedTotal += count; // guarded before addition
    }
    const auto legacyResult = ValidateLegacy(legacy);
    if (!legacyResult) return legacyResult;
    std::unordered_map<uint16_t,const Entry*> byId;
    for (const auto& entry : entries) {
        const auto refused = [&](Error error) { return Result{error,entry.owningMapId,entry.typeId}; };
        if (entry.typeId < LegacyTypeCount) return refused(Error::InvalidType);
        if (!byId.emplace(entry.typeId,&entry).second) return refused(Error::DuplicateType);
        if (entry.owningMapId == 0 || entry.owningMapId > MapCount) return refused(Error::InvalidMap);
        if (entry.category != Category::Normal && entry.category != Category::Boss)
            return refused(Error::InvalidCategory);
        const uint32_t top = uint32_t(entry.owningMapId) * 20;
        if ((entry.category == Category::Normal && (entry.level < top - 19 || entry.level > top)) ||
            (entry.category == Category::Boss && entry.level != top + 20)) return refused(Error::InvalidLevel);
        if (!std::isfinite(entry.bodyLength) || entry.bodyLength <= 0) return refused(Error::InvalidBodyLength);
        if (!HasText(entry.nameZh) || !HasText(entry.nameEn) || !HasText(entry.renderKey))
            return refused(Error::MissingText);
    }
    std::set<uint16_t> seenMaps, referenced;
    for (const auto& map : maps) {
        if (map.mapId == 0 || map.mapId > MapCount) return {Error::InvalidMap,map.mapId};
        if (!seenMaps.insert(map.mapId).second) return {Error::DuplicateMap,map.mapId};
        if (map.normalTypes.size() != expectedNormalCounts[map.mapId-1]) return {Error::WrongNormalCount,map.mapId};
        if (!map.bossType) return {Error::MissingBoss,map.mapId};
        if (map.bossPlacement != BossPlacement::Deep) return {Error::InvalidBossPlacement,map.mapId,*map.bossType};
        const auto reference = [&](uint16_t id,Category category) -> Result {
            if (id < LegacyTypeCount) return {Error::InvalidType,map.mapId,id};
            const auto found = byId.find(id);
            if (found == byId.end()) return {Error::MissingReference,map.mapId,id};
            if (found->second->owningMapId != map.mapId) return {Error::WrongOwner,map.mapId,id};
            if (found->second->category != category) return {Error::WrongCategory,map.mapId,id};
            if (!referenced.insert(id).second) return {Error::DuplicateReference,map.mapId,id};
            return {};
        };
        for (const auto id : map.normalTypes) {
            const auto result = reference(id,Category::Normal);
            if (!result) return result;
        }
        const auto result = reference(*map.bossType,Category::Boss);
        if (!result) return result;
    }
    if (referenced.size() != entries.size()) return {Error::UnreferencedEntry};
    return {};
}
} // namespace MonsterCatalogRules
