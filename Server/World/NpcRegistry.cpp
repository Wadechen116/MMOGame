// NpcRegistry (lane p1town). See NpcRegistry.h for the format and rules.
#include "NpcRegistry.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace mmo::world {

namespace {

struct KindName { NpcKind kind; const char* name; };
constexpr KindName kKinds[] = {
    {NpcKind::WeaponShop, "WeaponShop"}, {NpcKind::ArmorShop, "ArmorShop"}, {NpcKind::AccessoryShop, "AccessoryShop"},
    {NpcKind::Potion, "Potion"}, {NpcKind::Enhance, "Enhance"}, {NpcKind::Socket, "Socket"}, {NpcKind::Mount, "Mount"},
    {NpcKind::Teleporter, "Teleporter"}, {NpcKind::Storage, "Storage"},
    {NpcKind::Goddess, "Goddess"},
    {NpcKind::PetShop, "PetShop"},
};

// Unsigned decimal integer, digits only, at most 9 digits (no sign, no spaces, no hex).
bool ParseUint(const std::string& s, uint32_t& out)
{
    if (s.empty() || s.size() > 9) return false;
    uint32_t v = 0;
    for (char c : s) { if (c < '0' || c > '9') return false; v = v * 10 + (uint32_t)(c - '0'); }
    out = v;
    return true;
}

// Unsigned decimal: digits with at most one '.', at least one digit, at most 12 chars (no exponent, sign, nan, inf).
bool ParseCoord(const std::string& s, float& out)
{
    if (s.empty() || s.size() > 12) return false;
    int dots = 0, digits = 0;
    for (char c : s) {
        if (c == '.') { if (++dots > 1) return false; }
        else if (c >= '0' && c <= '9') ++digits;
        else return false;
    }
    if (!digits || s.front() == '.' || s.back() == '.') return false;
    const double d = std::strtod(s.c_str(), nullptr);
    if (!std::isfinite(d)) return false;
    out = (float)d;
    return true;
}

std::vector<std::string> Tokens(const std::string& line)
{
    std::vector<std::string> t;
    std::string cur;
    for (char c : line) {
        if (c == ' ' || c == '\t') { if (!cur.empty()) { t.push_back(cur); cur.clear(); } }
        else cur.push_back(c);
    }
    if (!cur.empty()) t.push_back(cur);
    return t;
}

} // namespace

const char* NpcKindName(NpcKind k)
{
    for (const auto& kn : kKinds) if (kn.kind == k) return kn.name;
    return "?";
}

bool ParseNpcKind(const std::string& s, NpcKind& out)
{
    for (const auto& kn : kKinds) if (s == kn.name) { out = kn.kind; return true; }
    return false;
}

const char* NpcErrorText(NpcError e)
{
    switch (e) {
    case NpcError::Ok: return "ok";
    case NpcError::Io: return "cannot read file";
    case NpcError::TooManyLines: return "too many lines";
    case NpcError::LineTooLong: return "line too long";
    case NpcError::Syntax: return "syntax error (expected: npc <id> <map> <x> <y> <facing> <kind> <radius> <name>)";
    case NpcError::BadId: return "bad npc id";
    case NpcError::DuplicateId: return "duplicate npc id";
    case NpcError::BadMap: return "bad map id";
    case NpcError::BadCoord: return "bad coordinate";
    case NpcError::OutOfMap: return "position outside the map";
    case NpcError::BadFacing: return "bad facing (0..359)";
    case NpcError::BadKind: return "unknown service kind";
    case NpcError::BadRadius: return "bad interaction radius";
    case NpcError::BadName: return "bad name";
    case NpcError::TooManyNpcs: return "too many npcs";
    case NpcError::TooClose: return "npc too close to another npc";
    }
    return "?";
}

std::string NpcRegistry::LoadResult::Describe() const
{
    return "line " + std::to_string(line) + ": " + NpcErrorText(error);
}

NpcRegistry::LoadResult NpcRegistry::LoadText(const std::string& text, const Config& cfg)
{
    LoadResult r;
    std::vector<NpcDef> npcs;
    std::unordered_map<uint32_t, size_t> seen;
    size_t lineNo = 0, pos = 0;
    auto fail = [&](NpcError e) { r.error = e; r.line = lineNo; return r; };
    while (pos <= text.size()) {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(pos, end - pos);
        const bool last = end == text.size();
        pos = end + 1;
        if (last && line.empty() && lineNo > 0) break;
        ++lineNo;
        if (lineNo > kMaxNpcLines) return fail(NpcError::TooManyLines);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.size() > kMaxNpcLineLength) return fail(NpcError::LineTooLong);
        const auto t = Tokens(line);
        if (t.empty() || t[0][0] == '#') { if (last) break; continue; }
        if (t[0] != "npc" || t.size() < 9) return fail(NpcError::Syntax);
        NpcDef d;
        uint32_t facing = 0;
        if (!ParseUint(t[1], d.id) || d.id == 0 || d.id > kMaxNpcId) return fail(NpcError::BadId);
        if (seen.count(d.id)) return fail(NpcError::DuplicateId);
        if (!ParseUint(t[2], d.map) || d.map == 0 || d.map > kMaxNpcMapId) return fail(NpcError::BadMap);
        if (!ParseCoord(t[3], d.x) || !ParseCoord(t[4], d.y) || d.x >= kMaxNpcCoord || d.y >= kMaxNpcCoord)
            return fail(NpcError::BadCoord);
        const auto ms = cfg.mapSizes.find(d.map);
        if (ms != cfg.mapSizes.end() && (d.x >= ms->second.first || d.y >= ms->second.second))
            return fail(NpcError::OutOfMap);
        if (!ParseUint(t[5], facing) || facing > 359) return fail(NpcError::BadFacing);
        d.facing = (uint16_t)facing;
        if (!ParseNpcKind(t[6], d.kind)) return fail(NpcError::BadKind);
        if (!ParseCoord(t[7], d.radius) || d.radius < 1.0f || d.radius > kMaxNpcRadius) return fail(NpcError::BadRadius);
        for (size_t i = 8; i < t.size(); ++i) { if (i > 8) d.name.push_back(' '); d.name += t[i]; }
        if (d.name.empty() || d.name.size() > kMaxNpcNameLength) return fail(NpcError::BadName);
        for (char c : d.name) if ((unsigned char)c < 0x20 || (unsigned char)c > 0x7e) return fail(NpcError::BadName);
        for (const auto& o : npcs) {
            if (o.map != d.map) continue;
            const float dx = o.x - d.x, dy = o.y - d.y;
            if (dx * dx + dy * dy < kMinNpcSpacing * kMinNpcSpacing) return fail(NpcError::TooClose);
        }
        if (npcs.size() >= kMaxNpcs) return fail(NpcError::TooManyNpcs);
        seen[d.id] = npcs.size();
        npcs.push_back(std::move(d));
        if (last) break;
    }
    std::sort(npcs.begin(), npcs.end(), [](const NpcDef& a, const NpcDef& b) { return a.id < b.id; });
    npcs_ = std::move(npcs);
    byId_.clear();
    byMap_.clear();
    for (size_t i = 0; i < npcs_.size(); ++i) { byId_[npcs_[i].id] = i; byMap_[npcs_[i].map].push_back(i); }
    return r;
}

NpcRegistry::LoadResult NpcRegistry::LoadFile(const std::string& path, const Config& cfg)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) { LoadResult r; r.error = NpcError::Io; return r; }
    std::ostringstream ss;
    ss << in.rdbuf();
    return LoadText(ss.str(), cfg);
}

const NpcDef* NpcRegistry::ById(uint32_t id) const
{
    const auto it = byId_.find(id);
    return it == byId_.end() ? nullptr : &npcs_[it->second];
}

std::vector<const NpcDef*> NpcRegistry::OnMap(uint32_t map) const
{
    std::vector<const NpcDef*> out;
    const auto it = byMap_.find(map);
    if (it != byMap_.end()) for (size_t i : it->second) out.push_back(&npcs_[i]);
    return out;
}

InteractResult NpcRegistry::Check(float x, float y, uint32_t map, uint32_t npcId) const
{
    if (!std::isfinite(x) || !std::isfinite(y)) return InteractResult::BadPosition;
    const NpcDef* d = ById(npcId);
    if (!d) return InteractResult::UnknownNpc;
    if (d->map != map) return InteractResult::WrongMap;
    const float dx = x - d->x, dy = y - d->y;
    return dx * dx + dy * dy <= d->radius * d->radius ? InteractResult::Ok : InteractResult::OutOfRange;
}

} // namespace mmo::world
