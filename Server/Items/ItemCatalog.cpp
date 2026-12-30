#include "ItemCatalog.h"
#include <fstream>
#include <set>
#include <sstream>

namespace mmo::items {

bool ParseShopKind(const std::string& s, ShopKind& out) {
    if (s == "WeaponShop") out = ShopKind::WeaponShop;
    else if (s == "ArmorShop") out = ShopKind::ArmorShop;
    else if (s == "AccessoryShop") out = ShopKind::AccessoryShop;
    else if (s == "Potion") out = ShopKind::Potion;
    else return false;
    return true;
}

namespace {
bool ParseInt(const std::string& s, int64_t lo, int64_t hi, int64_t& v) {
    if (s.empty() || s.size() > 11) return false;
    size_t i = 0;
    bool neg = false;
    if (s[0] == '-') { neg = true; i = 1; if (s.size() == 1) return false; }
    int64_t acc = 0;
    for (; i < s.size(); ++i) {
        if (s[i] < '0' || s[i] > '9') return false;
        acc = acc * 10 + (s[i] - '0');
    }
    v = neg ? -acc : acc;
    return v >= lo && v <= hi;
}
ShopKind ExpectedShop(ItemSubtype t) {
    if (IsWeapon(t)) return ShopKind::WeaponShop;
    if (t >= ItemSubtype::Helmet && t <= ItemSubtype::Belt) return ShopKind::ArmorShop;
    if (t == ItemSubtype::HpPotion || t == ItemSubtype::MpPotion) return ShopKind::Potion;
    return ShopKind::AccessoryShop;
}
}  // namespace

bool ParseCatalog(const std::string& text, Catalog& out, std::string& error) {
    Catalog c;
    std::set<std::string> names;
    std::istringstream in(text);
    std::string line;
    int ln = 0;
    auto fail = [&](const std::string& why) { error = "line " + std::to_string(ln) + ": " + why; return false; };
    while (std::getline(in, line)) {
        ++ln;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        std::vector<std::string> f;
        size_t start = 0;
        for (;;) {
            size_t p = line.find('|', start);
            f.push_back(line.substr(start, p == std::string::npos ? std::string::npos : p - start));
            if (p == std::string::npos) break;
            start = p + 1;
        }
        if (f.size() != 13) return fail("expected 13 fields, got " + std::to_string(f.size()));
        CatalogItem it;
        int64_t v = 0;
        if (!ParseInt(f[0], 1, 0x7FFFFFFF, v)) return fail("bad id");
        it.id = (uint32_t)v;
        if (c.items.count(it.id)) return fail("duplicate id");
        it.name = f[1];
        if (it.name.empty() || it.name.size() > 31) return fail("name length");
        for (char ch : it.name) if (ch < 0x20 || ch > 0x7E) return fail("name not printable ASCII");
        if (it.name.front() == ' ' || it.name.back() == ' ') return fail("name has edge whitespace");
        if (!names.insert(it.name).second) return fail("duplicate name");
        if (!ParseSubtype(f[2], it.subtype)) return fail("unknown subtype");
        if (!ParseInt(f[3], 1, 100, v)) return fail("bad levelReq");
        it.levelReq = (uint32_t)v;
        if (!ParseInt(f[4], 0, 100000, v)) return fail("bad atk");
        it.atk = (int32_t)v;
        if (!ParseInt(f[5], 0, 100000, v)) return fail("bad def");
        it.def = (int32_t)v;
        if (!ParseInt(f[6], 0, 100000, v)) return fail("bad hp");
        it.hp = (int32_t)v;
        if (!ParseInt(f[7], 0, 100000, v)) return fail("bad mp");
        it.mp = (int32_t)v;
        if (!ParseInt(f[8], 1, 100000000, v)) return fail("bad buy");
        it.buyPrice = (uint32_t)v;
        if (!ParseInt(f[9], 0, 100000000, v)) return fail("bad sell");
        it.sellPrice = (uint32_t)v;
        if (it.sellPrice > it.buyPrice) return fail("sell > buy");
        if (!ParseInt(f[10], 1, 999, v)) return fail("bad stack");
        it.maxStack = (uint32_t)v;
        if (!ParseShopKind(f[11], it.shop)) return fail("unknown shop");
        if (it.shop != ExpectedShop(it.subtype)) return fail("shop does not match subtype");
        if (f[12] == "Gold") it.currency = Currency::Gold;
        else if (f[12] == "Points") it.currency = Currency::Points;
        else return fail("unknown currency");
        if (it.currency == Currency::Points && it.sellPrice != 0) return fail("points item must have sell 0");
        if ((it.subtype == ItemSubtype::Wings || it.subtype == ItemSubtype::ProtectionCharm) &&
            it.currency != Currency::Points)
            return fail("premium item must cost points");
        if (IsEquippable(it.subtype)) {
            if (it.maxStack != 1) return fail("equipment must have stack 1");
        } else {
            if (it.maxStack < 2) return fail("potion stack must be >= 2");
            if (it.subtype != ItemSubtype::ProtectionCharm && it.hp + it.mp <= 0) return fail("potion restores nothing");
        }
        c.items.emplace(it.id, it);
    }
    if (c.items.empty()) { ln = 0; return fail("empty catalog"); }
    out = std::move(c);
    error.clear();
    return true;
}

bool LoadCatalogFile(const std::string& path, Catalog& out, std::string& error) {
    std::ifstream f(path, std::ios::binary);
    if (!f) { error = "cannot open " + path; return false; }
    std::ostringstream ss;
    ss << f.rdbuf();
    return ParseCatalog(ss.str(), out, error);
}

}  // namespace mmo::items
