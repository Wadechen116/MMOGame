#include "ItemForge.h"
#include "ForgeParse.h"
#include <limits>

namespace mmo::items {

bool ParseForgeCategory(const std::string& t, ForgeCategory& out)
{
    if (t == "weapon") out = ForgeCategory::Weapon;
    else if (t == "armor") out = ForgeCategory::Armor;
    else if (t == "accessory") out = ForgeCategory::Accessory;
    else if (t == "wing") out = ForgeCategory::Wing;
    else return false;
    return true;
}

bool ParseCurrency(const std::string& t, Currency& out)
{
    if (t == "gold") out = Currency::Gold;
    else if (t == "points") out = Currency::Points;
    else return false;
    return true;
}

uint32_t ForgeWallet::Count(uint32_t id) const
{
    auto it = stacks.find(id);
    return it == stacks.end() ? 0 : it->second;
}

void ForgeWallet::Take(uint32_t id, uint32_t n)
{
    if (n == 0) return;
    auto it = stacks.find(id);
    it->second -= n;
    if (it->second == 0) stacks.erase(it);
}

void ForgeWallet::Give(uint32_t id, uint32_t n)
{
    if (n == 0) return;
    auto& c = stacks[id];
    c = (c > std::numeric_limits<uint32_t>::max() - n) ? std::numeric_limits<uint32_t>::max() : c + n;
}

namespace forge_parse {

std::vector<std::vector<std::string>> Lines(std::istream& in, std::vector<int>& lineNos)
{
    std::vector<std::vector<std::string>> out;
    std::string line;
    int no = 0;
    while (std::getline(in, line)) {
        ++no;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        auto hash = line.find('#');
        if (hash != std::string::npos) line.resize(hash);
        std::vector<std::string> toks;
        std::string cur;
        for (char c : line) {
            if (c == ' ' || c == '\t') { if (!cur.empty()) { toks.push_back(cur); cur.clear(); } }
            else cur += c;
        }
        if (!cur.empty()) toks.push_back(cur);
        if (!toks.empty()) { out.push_back(std::move(toks)); lineNos.push_back(no); }
    }
    return out;
}

bool U64(const std::string& s, uint64_t max, uint64_t& out)
{
    if (s.empty() || s.size() > 20) return false;
    uint64_t v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        uint64_t d = static_cast<uint64_t>(c - '0');
        if (v > (std::numeric_limits<uint64_t>::max() - d) / 10) return false;
        v = v * 10 + d;
    }
    if (v > max) return false;
    out = v;
    return true;
}

} // namespace forge_parse
} // namespace mmo::items
