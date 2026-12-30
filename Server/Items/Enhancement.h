// Lane p3enh: equipment enhancement (+0..+N). Numbers are ORIGINAL proposals, tunable via enhance_table.txt.
#pragma once
#include "ItemForge.h"
#include <istream>
#include <string>
#include <vector>

namespace mmo::items {

enum class EnhanceFail : uint8_t { Stay = 0, Downgrade = 1, Break = 2 };

struct EnhanceLevelRow {
    uint8_t target = 0;          // level reached on success (1..maxLevel)
    uint32_t rateBp = 0;         // success chance
    EnhanceFail onFail = EnhanceFail::Stay; // Break rows: break with breakBp chance, else downgrade
    uint32_t breakBp = 0;        // only for Break rows (1..10000)
    Currency currency = Currency::Gold;
    uint64_t gold = 0;           // cost amount in 'currency'
    uint32_t materialId = 0;
    uint32_t materialCount = 0;
    uint32_t statBonusBp = 0;    // cumulative stat bonus at this level
};

struct EnhanceTable {
    uint8_t maxLevel = 0;
    bool allowBreak = true;      // user decision 2026-12-30: breaking allowed; 0 turns Break into Downgrade
    uint32_t guardBreakItem = 0; // protection: Break -> Downgrade (still subject to drop guard semantics)
    uint32_t guardDropItem = 0;  // protection: Downgrade -> Stay (a Break still breaks)
    Currency guardBreakCurrency = Currency::Points; uint64_t guardBreakPrice = 0; // shop price metadata
    Currency guardDropCurrency = Currency::Points;  uint64_t guardDropPrice = 0;
    std::vector<EnhanceLevelRow> rows; // rows[i].target == i+1
    const EnhanceLevelRow* Row(uint8_t target) const;
};

// Strict parser: unknown keys, duplicates, gaps, out-of-range values -> false + error.
bool ParseEnhanceTable(std::istream& in, EnhanceTable& out, std::string& error);

enum class EnhanceResult : uint8_t {
    Success, FailStay, FailDowngrade, FailBreak,
    // rejected (nothing consumed):
    RejectBroken, RejectMaxLevel, RejectNoGold, RejectNoMaterial, RejectNoProtection, RejectBadProtection, // BadProtection kept for wire mapping
};
bool IsRejected(EnhanceResult r);

struct EnhanceRequest {
    bool useBreakGuard = false;  // consumes 1 guardBreakItem: a Break becomes a Downgrade
    bool useDropGuard = false;   // consumes 1 guardDropItem: a Downgrade becomes Stay (both => Stay)
};

// Atomic: on any non-reject outcome, gold + material (+ protection) are consumed exactly once.
EnhanceResult TryEnhance(const EnhanceTable& table, ForgeItem& item, ForgeWallet& wallet,
                         const EnhanceRequest& request, IForgeRng& rng);

// Stat scaling: base * (10000 + bonusBp(level)) / 10000, saturating.
uint32_t ScaleStatForLevel(const EnhanceTable& table, uint32_t baseStat, uint8_t level);

} // namespace mmo::items
