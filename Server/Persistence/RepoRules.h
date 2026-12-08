#pragma once
// Validation rules shared by every game-data backend (SQLite repos, PostgreSQL store).
// Keeping one copy guarantees identical InvalidInput semantics across backends.
#include "Persistence.h"

#include <bitset>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <string>

namespace mmo::persist::rules {

// Largest count of one inventory stack. Shared by saves (ValidRecord) and WorldStore pickups/drops.
constexpr int64_t kMaxItemStack = 1000000;

// [A-Za-z0-9_] only, length in [minLen, maxLen].
inline bool ValidIdent(const std::string& s, size_t minLen, size_t maxLen)
{
    if (s.size() < minLen || s.size() > maxLen) return false;
    for (unsigned char c : s)
        if (!(std::isalnum(c) || c == '_')) return false;
    return true;
}

// Character name rule of CreateCharacter (uniqueness is case-insensitive in every backend).
inline bool ValidCharacterName(const std::string& s) { return ValidIdent(s, 2, 15); }

// Character snapshot bounds checked before any write.
inline bool ValidRecord(const CharacterRecord& r)
{
    if (!std::isfinite(r.x) || !std::isfinite(r.y)) return false;
    if (r.level < 1 || r.level > 1000 || r.exp < 0 || r.gold < 0 || r.hp < 0 || r.mp < 0) return false;
    if (r.str < 0 || r.dex < 0 || r.intel < 0 || r.vit < 0) return false;
    if (r.inventory.size() > 256 || r.equipment.size() > 32) return false;
    std::bitset<256> inv;
    for (const auto& s : r.inventory) {
        if (s.slot < 0 || s.slot > 255 || inv.test(size_t(s.slot)) || s.itemId <= 0 || s.count < 1 || s.count > kMaxItemStack) return false;
        inv.set(size_t(s.slot));
    }
    std::bitset<32> eq;
    for (const auto& s : r.equipment) {
        if (s.equipSlot < 0 || s.equipSlot > 31 || eq.test(size_t(s.equipSlot)) || s.itemId <= 0) return false;
        eq.set(size_t(s.equipSlot));
    }
    return true;
}

} // namespace mmo::persist::rules
