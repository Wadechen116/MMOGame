#include "Enhancement.h"
#include "ForgeParse.h"
#include <limits>

namespace mmo::items {
namespace {
constexpr uint8_t kMaxLevelHardCap = 30;
bool ParseFail(const std::string& t, EnhanceFail& out)
{
    if (t == "stay") out = EnhanceFail::Stay;
    else if (t == "downgrade") out = EnhanceFail::Downgrade;
    else if (t == "break") out = EnhanceFail::Break;
    else return false;
    return true;
}
} // namespace

const EnhanceLevelRow* EnhanceTable::Row(uint8_t target) const
{
    if (target == 0 || target > rows.size()) return nullptr;
    return &rows[target - 1];
}

bool ParseEnhanceTable(std::istream& in, EnhanceTable& out, std::string& error)
{
    using namespace forge_parse;
    std::vector<int> nos;
    auto lines = Lines(in, nos);
    EnhanceTable t;
    bool haveVersion = false, haveMax = false, haveBreak = false, haveGB = false, haveGD = false;
    auto fail = [&](std::size_t i, const char* why) {
        error = "line " + std::to_string(i < nos.size() ? nos[i] : 0) + ": " + why;
        return false;
    };
    for (std::size_t i = 0; i < lines.size(); ++i) {
        const auto& L = lines[i];
        uint64_t v = 0;
        if (i == 0) {
            if (L.size() != 2 || L[0] != "version" || L[1] != "1") return fail(i, "first line must be 'version 1'");
            haveVersion = true;
            continue;
        }
        if (L[0] == "max_level") {
            if (haveMax || L.size() != 2 || !U64(L[1], kMaxLevelHardCap, v) || v == 0) return fail(i, "bad max_level");
            t.maxLevel = static_cast<uint8_t>(v); haveMax = true;
        } else if (L[0] == "allow_break") {
            if (haveBreak || L.size() != 2 || !U64(L[1], 1, v)) return fail(i, "bad allow_break");
            t.allowBreak = v == 1; haveBreak = true;
        } else if (L[0] == "guard_break_item") { // guard_break_item <item_id> <gold|points> <shop_price>
            uint64_t pr = 0;
            if (haveGB || L.size() != 4 || !U64(L[1], 0xFFFFFFFFu, v) || v == 0 || !ParseCurrency(L[2], t.guardBreakCurrency) ||
                !U64(L[3], 1000000000000ull, pr)) return fail(i, "bad guard_break_item");
            t.guardBreakItem = static_cast<uint32_t>(v); t.guardBreakPrice = pr; haveGB = true;
        } else if (L[0] == "guard_drop_item") { // guard_drop_item <item_id> <gold|points> <shop_price>
            uint64_t pr = 0;
            if (haveGD || L.size() != 4 || !U64(L[1], 0xFFFFFFFFu, v) || v == 0 || !ParseCurrency(L[2], t.guardDropCurrency) ||
                !U64(L[3], 1000000000000ull, pr)) return fail(i, "bad guard_drop_item");
            t.guardDropItem = static_cast<uint32_t>(v); t.guardDropPrice = pr; haveGD = true;
        } else if (L[0] == "level") {
            // level <target> <rate_bp> <stay|downgrade|break> <break_bp> <gold|points> <cost> <material_id> <material_count> <stat_bonus_bp>
            if (!haveMax) return fail(i, "max_level must precede level rows");
            if (L.size() != 10) return fail(i, "level row needs 9 fields");
            EnhanceLevelRow r;
            uint64_t a = 0, b = 0, g = 0, m = 0, c = 0, s = 0;
            if (!U64(L[1], t.maxLevel, a) || a != t.rows.size() + 1) return fail(i, "level targets must be 1..max_level in order");
            if (!U64(L[2], kBasisPoints, b) || b == 0) return fail(i, "rate_bp must be 1..10000");
            if (!ParseFail(L[3], r.onFail)) return fail(i, "fail outcome must be stay|downgrade|break");
            uint64_t k = 0;
            if (!U64(L[4], kBasisPoints, k)) return fail(i, "bad break_bp");
            if ((r.onFail == EnhanceFail::Break) != (k != 0)) return fail(i, "break_bp must be 1..10000 on break rows and 0 otherwise");
            if (!ParseCurrency(L[5], r.currency)) return fail(i, "currency must be gold|points");
            if (!U64(L[6], 1000000000000ull, g)) return fail(i, "bad cost");
            if (!U64(L[7], 0xFFFFFFFFu, m) || m == 0) return fail(i, "bad material_id");
            if (!U64(L[8], 999, c) || c == 0) return fail(i, "material_count must be 1..999");
            if (!U64(L[9], 1000000, s)) return fail(i, "bad stat_bonus_bp");
            r.breakBp = static_cast<uint32_t>(k);
            if (!t.rows.empty() && s < t.rows.back().statBonusBp) return fail(i, "stat_bonus_bp must be non-decreasing");
            if (a == 1 && r.onFail != EnhanceFail::Stay) return fail(i, "level 1 fail must be stay");
            r.target = static_cast<uint8_t>(a); r.rateBp = static_cast<uint32_t>(b); r.gold = g;
            r.materialId = static_cast<uint32_t>(m); r.materialCount = static_cast<uint32_t>(c);
            r.statBonusBp = static_cast<uint32_t>(s);
            t.rows.push_back(r);
        } else {
            return fail(i, "unknown key");
        }
    }
    if (!haveVersion) { error = "empty table"; return false; }
    if (!haveMax || !haveBreak || !haveGB || !haveGD) { error = "missing required header key"; return false; }
    if (t.guardBreakItem == t.guardDropItem) { error = "guard items must differ"; return false; }
    if (t.rows.size() != t.maxLevel) { error = "level rows must cover 1..max_level"; return false; }
    out = std::move(t);
    return true;
}

bool IsRejected(EnhanceResult r)
{
    return r != EnhanceResult::Success && r != EnhanceResult::FailStay &&
           r != EnhanceResult::FailDowngrade && r != EnhanceResult::FailBreak;
}

EnhanceResult TryEnhance(const EnhanceTable& table, ForgeItem& item, ForgeWallet& wallet,
                         const EnhanceRequest& request, IForgeRng& rng)
{
    // Phase 1: validate everything; mutate nothing.
    if (item.broken) return EnhanceResult::RejectBroken;
    if (item.enhanceLevel >= table.maxLevel) return EnhanceResult::RejectMaxLevel;
    const EnhanceLevelRow* row = table.Row(static_cast<uint8_t>(item.enhanceLevel + 1));
    if (!row) return EnhanceResult::RejectMaxLevel;
    const bool gb = request.useBreakGuard, gd = request.useDropGuard;
    if ((gb && table.guardBreakItem == 0) || (gd && table.guardDropItem == 0)) return EnhanceResult::RejectBadProtection;
    if (wallet.Purse(row->currency) < row->gold) return EnhanceResult::RejectNoGold;
    // Ids may coincide only in a misconfigured table; count combined need per id.
    auto need = [&](uint32_t id) {
        uint32_t n = 0;
        if (id == row->materialId) n += row->materialCount;
        if (gb && id == table.guardBreakItem) ++n;
        if (gd && id == table.guardDropItem) ++n;
        return n;
    };
    if (!wallet.Has(row->materialId, need(row->materialId))) return EnhanceResult::RejectNoMaterial;
    if (gb && !wallet.Has(table.guardBreakItem, need(table.guardBreakItem))) return EnhanceResult::RejectNoProtection;
    if (gd && !wallet.Has(table.guardDropItem, need(table.guardDropItem))) return EnhanceResult::RejectNoProtection;

    // Phase 2: roll, then commit cost + outcome together.
    const bool success = rng.Roll(kBasisPoints) < row->rateBp;
#if defined(P3_MUTANT_NO_COST_ON_FAIL)
    const bool chargeCost = success;
#else
    const bool chargeCost = true;
#endif
    if (chargeCost) {
        wallet.Purse(row->currency) -= row->gold;
        wallet.Take(row->materialId, row->materialCount);
        if (gb) wallet.Take(table.guardBreakItem, 1);
        if (gd) wallet.Take(table.guardDropItem, 1);
    }
    if (success) { item.enhanceLevel = row->target; return EnhanceResult::Success; }

    EnhanceFail outcome = row->onFail;
    if (outcome == EnhanceFail::Break) {
        // Second roll always happens on a Break row so RNG consumption is policy-independent.
        const bool rollBreak = rng.Roll(kBasisPoints) < row->breakBp;
        if (!rollBreak || !table.allowBreak) outcome = EnhanceFail::Downgrade;
    }
    if (gb && outcome == EnhanceFail::Break) outcome = EnhanceFail::Downgrade;
    if (gd && outcome == EnhanceFail::Downgrade) outcome = EnhanceFail::Stay;
    switch (outcome) {
    case EnhanceFail::Stay: return EnhanceResult::FailStay;
    case EnhanceFail::Downgrade:
        if (item.enhanceLevel > 0) --item.enhanceLevel;
        return EnhanceResult::FailDowngrade;
    case EnhanceFail::Break:
        item.broken = true;
        return EnhanceResult::FailBreak;
    }
    return EnhanceResult::FailStay;
}

uint32_t ScaleStatForLevel(const EnhanceTable& table, uint32_t baseStat, uint8_t level)
{
    const EnhanceLevelRow* row = table.Row(level > table.maxLevel ? table.maxLevel : level);
    const uint64_t bonus = row ? row->statBonusBp : 0;
    const uint64_t scaled = static_cast<uint64_t>(baseStat) * (kBasisPoints + bonus) / kBasisPoints;
    return scaled > std::numeric_limits<uint32_t>::max() ? std::numeric_limits<uint32_t>::max()
                                                         : static_cast<uint32_t>(scaled);
}

} // namespace mmo::items
