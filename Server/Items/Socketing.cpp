#include "Socketing.h"
#include "ForgeParse.h"
#include <set>

namespace mmo::items {

bool ParseGemStat(const std::string& t, GemStat& out)
{
    static const std::pair<const char*, GemStat> kMap[] = {
        {"str", GemStat::Str}, {"dex", GemStat::Dex}, {"vit", GemStat::Vit}, {"ene", GemStat::Ene},
        {"attack", GemStat::Attack}, {"defense", GemStat::Defense}, {"max_hp", GemStat::MaxHp}, {"max_mp", GemStat::MaxMp}};
    for (const auto& [name, stat] : kMap) if (t == name) { out = stat; return true; }
    return false;
}

const GemDef* SocketTable::Gem(uint32_t gemId) const
{
    for (const auto& g : gems) if (g.gemId == gemId) return &g;
    return nullptr;
}

bool ParseSocketTable(std::istream& in, SocketTable& out, std::string& error)
{
    using namespace forge_parse;
    std::vector<int> nos;
    auto lines = Lines(in, nos);
    SocketTable t;
    bool haveVersion = false, haveDrill = false, haveRemove = false;
    std::array<bool, static_cast<std::size_t>(ForgeCategory::Count)> haveCat{};
    std::set<uint32_t> ids;
    auto fail = [&](std::size_t i, const char* why) {
        error = "line " + std::to_string(i < nos.size() ? nos[i] : 0) + ": " + why;
        return false;
    };
    for (std::size_t i = 0; i < lines.size(); ++i) {
        const auto& L = lines[i];
        if (i == 0) {
            if (L.size() != 2 || L[0] != "version" || L[1] != "1") return fail(i, "first line must be 'version 1'");
            haveVersion = true;
            continue;
        }
        uint64_t a = 0, b = 0, c = 0;
        if (L[0] == "max_sockets") {
            ForgeCategory cat{};
            if (L.size() != 3 || !ParseForgeCategory(L[1], cat)) return fail(i, "bad max_sockets");
            auto idx = static_cast<std::size_t>(cat);
            if (haveCat[idx]) return fail(i, "duplicate max_sockets category");
            if (!U64(L[2], kMaxSocketsAbsolute, a)) return fail(i, "max_sockets out of range");
            t.maxSockets[idx] = static_cast<uint8_t>(a); haveCat[idx] = true;
        } else if (L[0] == "drill") { // drill <item_id> <rate_bp> <gold>
            if (haveDrill || L.size() != 4 || !U64(L[1], 0xFFFFFFFFu, a) || a == 0 ||
                !U64(L[2], kBasisPoints, b) || b == 0 || !U64(L[3], 1000000000000ull, c))
                return fail(i, "bad drill row");
            t.drillItem = static_cast<uint32_t>(a); t.drillRateBp = static_cast<uint32_t>(b); t.drillGold = c;
            haveDrill = true;
        } else if (L[0] == "remove") { // remove destroy <gold> | remove return <extract_item_id> <gold>
            if (haveRemove) return fail(i, "duplicate remove");
            if (L.size() == 3 && L[1] == "destroy" && U64(L[2], 1000000000000ull, c)) {
                t.removeMode = GemRemoveMode::Destroy; t.removeGold = c;
            } else if (L.size() == 4 && L[1] == "return" && U64(L[2], 0xFFFFFFFFu, a) && a != 0 &&
                       U64(L[3], 1000000000000ull, c)) {
                t.removeMode = GemRemoveMode::Return; t.extractItem = static_cast<uint32_t>(a); t.removeGold = c;
            } else {
                return fail(i, "bad remove row");
            }
            haveRemove = true;
        } else if (L[0] == "gem") { // gem <gem_id> <name> <stat> <value>
            GemDef g;
            if (L.size() != 5 || !U64(L[1], 0xFFFFFFFFu, a) || a == 0) return fail(i, "bad gem row");
            if (!ParseGemStat(L[3], g.stat)) return fail(i, "unknown gem stat");
            if (!U64(L[4], 100000, b) || b == 0) return fail(i, "gem value must be 1..100000");
            if (L[2].size() > 48) return fail(i, "gem name too long");
            g.gemId = static_cast<uint32_t>(a); g.name = L[2]; g.value = static_cast<uint32_t>(b);
            if (!ids.insert(g.gemId).second) return fail(i, "duplicate id");
            t.gems.push_back(std::move(g));
        } else {
            return fail(i, "unknown key");
        }
    }
    if (!haveVersion) { error = "empty table"; return false; }
    for (bool h : haveCat) if (!h) { error = "max_sockets required for every category"; return false; }
    if (!haveDrill || !haveRemove || t.gems.empty()) { error = "drill, remove and >=1 gem required"; return false; }
    if (ids.count(t.drillItem) || (t.extractItem && ids.count(t.extractItem)) ||
        (t.extractItem && t.extractItem == t.drillItem)) { error = "tool item ids must not collide with gems"; return false; }
    out = std::move(t);
    return true;
}

SocketResult TryDrill(const SocketTable& t, ForgeItem& item, ForgeWallet& wallet, IForgeRng& rng)
{
    if (item.broken) return SocketResult::RejectBroken;
#if defined(P3_MUTANT_SOCKET_OVER_CAP)
    const uint8_t cap = static_cast<uint8_t>(kMaxSocketsAbsolute);
#else
    const uint8_t cap = t.MaxFor(item.category);
#endif
    if (item.socketCount >= cap || item.socketCount >= kMaxSocketsAbsolute) return SocketResult::RejectAtCap;
    if (wallet.gold < t.drillGold) return SocketResult::RejectNoGold;
    if (!wallet.Has(t.drillItem, 1)) return SocketResult::RejectNoDrill;
    const bool ok = rng.Roll(kBasisPoints) < t.drillRateBp;
    wallet.gold -= t.drillGold;
    wallet.Take(t.drillItem, 1);
    if (!ok) return SocketResult::DrillFailed;
    item.gems[item.socketCount] = 0;
    ++item.socketCount;
    return SocketResult::Ok;
}

SocketResult InsertGem(const SocketTable& t, ForgeItem& item, ForgeWallet& wallet, uint32_t socket, uint32_t gemId)
{
    if (item.broken) return SocketResult::RejectBroken;
    if (socket >= item.socketCount || socket >= kMaxSocketsAbsolute) return SocketResult::RejectBadSocket;
    if (item.gems[socket] != 0) return SocketResult::RejectSocketFull;
    if (!t.Gem(gemId)) return SocketResult::RejectNotGem;
    if (!wallet.Has(gemId, 1)) return SocketResult::RejectNoGem;
    wallet.Take(gemId, 1);
    item.gems[socket] = gemId;
    return SocketResult::Ok;
}

SocketResult RemoveGem(const SocketTable& t, ForgeItem& item, ForgeWallet& wallet, uint32_t socket)
{
    if (item.broken) return SocketResult::RejectBroken;
    if (socket >= item.socketCount || socket >= kMaxSocketsAbsolute) return SocketResult::RejectBadSocket;
    if (item.gems[socket] == 0) return SocketResult::RejectSocketEmpty;
    if (wallet.gold < t.removeGold) return SocketResult::RejectNoGold;
    if (t.removeMode == GemRemoveMode::Return && !wallet.Has(t.extractItem, 1)) return SocketResult::RejectNoExtractor;
    const uint32_t gem = item.gems[socket];
    wallet.gold -= t.removeGold;
    if (t.removeMode == GemRemoveMode::Return) {
        wallet.Take(t.extractItem, 1);
        wallet.Give(gem, 1);
    }
    item.gems[socket] = 0;
    return SocketResult::Ok;
}

uint32_t GemStatTotal(const SocketTable& t, const ForgeItem& item, GemStat stat)
{
    uint64_t sum = 0;
    for (uint32_t s = 0; s < item.socketCount && s < kMaxSocketsAbsolute; ++s)
        if (const GemDef* g = t.Gem(item.gems[s]); g && g->stat == stat) sum += g->value;
    return sum > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(sum);
}

} // namespace mmo::items
