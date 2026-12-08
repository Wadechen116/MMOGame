#include "PortalTable.h"

#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <unordered_set>

namespace mmo::core {

const char* PortalErrorText(PortalError e)
{
    switch (e) {
    case PortalError::Ok: return "ok";
    case PortalError::Io: return "cannot read the portal file";
    case PortalError::TooManyLines: return "too many lines";
    case PortalError::LineTooLong: return "line too long";
    case PortalError::Syntax: return "syntax error (expected: portal <id> <srcMap> <x0> <y0> <x1> <y1> -> <world> <map> <region> <tx> <ty> [minLevel])";
    case PortalError::BadNumber: return "malformed or out-of-range number";
    case PortalError::BadId: return "portal id must be 1..4294967295";
    case PortalError::DuplicateId: return "duplicate portal id";
    case PortalError::BadRect: return "source rect must satisfy x0 < x1 and y0 < y1";
    case PortalError::RectTooLarge: return "source rect side too large";
    case PortalError::BadTarget: return "target world/region must be nonzero and map 1..65535";
    case PortalError::BadMinLevel: return "minLevel out of range";
    case PortalError::TooManyPortals: return "too many portals";
    case PortalError::TooManyPerMap: return "too many portals on one source map";
    case PortalError::Overlap: return "source rect overlaps another portal on the same map";
    case PortalError::SourceOutOfBounds: return "source rect outside the source map";
    case PortalError::TargetOutOfBounds: return "target spawn outside the target map";
    case PortalError::TargetInPortal: return "target spawn lies inside a portal of the target map";
    case PortalError::SelfLoop: return "portal targets its own source map";
    }
    return "unknown error";
}

std::string PortalTable::LoadResult::Describe() const
{
    if (line == 0) return PortalErrorText(error);
    return "line " + std::to_string(line) + ": " + PortalErrorText(error);
}

namespace {

bool ParseU64(const std::string& s, uint64_t maxV, uint64_t& out)
{
    if (s.empty() || s.size() > 20) return false;
    for (char c : s) if (c < '0' || c > '9') return false;
    errno = 0;
    char* end = nullptr;
    const unsigned long long v = std::strtoull(s.c_str(), &end, 10);
    if (errno != 0 || end != s.c_str() + s.size() || v > maxV) return false;
    out = v;
    return true;
}

bool ParseCoord(const std::string& s, float& out)
{
    if (s.empty() || s.size() > 32) return false;
    // Plain decimal only: digits with at most one '.', no sign / exponent / hex / inf / nan.
    int dots = 0;
    for (char c : s) {
        if (c == '.') { if (++dots > 1) return false; }
        else if (c < '0' || c > '9') return false;
    }
    if (s == ".") return false;
    errno = 0;
    char* end = nullptr;
    const double v = std::strtod(s.c_str(), &end);
    if (errno != 0 || end != s.c_str() + s.size() || !std::isfinite(v) || v < 0.0 || v >= double(kMaxPortalCoord))
        return false;
    out = float(v);
    return true;
}

std::vector<std::string> Tokens(const std::string& line)
{
    std::vector<std::string> t;
    size_t i = 0;
    while (i < line.size() && t.size() <= 16) {
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) i++;
        if (i >= line.size()) break;
        size_t j = i;
        while (j < line.size() && line[j] != ' ' && line[j] != '\t') j++;
        t.push_back(line.substr(i, j - i));
        i = j;
    }
    return t;
}

bool Overlaps(const PortalDef& a, const PortalDef& b)
{
    return a.x0 < b.x1 && b.x0 < a.x1 && a.y0 < b.y1 && b.y0 < a.y1;
}

int32_t CellOf(float v) { return int32_t(std::floor(v / kPortalCellSize)); }

} // namespace

uint64_t PortalTable::CellKey(uint32_t map, int32_t cx, int32_t cy)
{
    // map <= 65535 (16 bits), cx / cy in 0..4096 (coords < 65536, cell 16): 24 bits each.
    return (uint64_t(map) << 48) | (uint64_t(uint32_t(cx) & 0xFFFFFFu) << 24) | uint64_t(uint32_t(cy) & 0xFFFFFFu);
}

PortalTable::LoadResult PortalTable::LoadText(const std::string& text, const Config& cfg)
{
    LoadResult res;
    std::vector<PortalDef> defs;
    std::unordered_set<uint32_t> ids;
    std::unordered_map<uint32_t, size_t> perMap;
    std::vector<size_t> lineOf;
    size_t lineNo = 0, pos = 0;
    auto fail = [&](PortalError e, size_t line) { res.error = e; res.line = line; return res; };
    while (pos <= text.size()) {
        if (pos == text.size()) break;
        size_t nl = text.find('\n', pos);
        if (nl == std::string::npos) nl = text.size();
        ++lineNo;
        if (lineNo > kMaxPortalLines) return fail(PortalError::TooManyLines, lineNo);
        std::string line = text.substr(pos, nl - pos);
        pos = nl + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.size() > kMaxPortalLineLength) return fail(PortalError::LineTooLong, lineNo);
        for (char c : line)
            if ((unsigned char)c < 0x20 && c != '\t') return fail(PortalError::Syntax, lineNo);
        const auto t = Tokens(line);
        if (t.empty() || t[0][0] == '#') continue;
        if ((t.size() != 13 && t.size() != 14) || t[0] != "portal" || t[7] != "->") return fail(PortalError::Syntax, lineNo);
        PortalDef d;
        uint64_t v = 0;
        if (!ParseU64(t[1], 0xFFFFFFFFull, v)) return fail(PortalError::BadNumber, lineNo);
        if (v == 0) return fail(PortalError::BadId, lineNo);
        d.id = uint32_t(v);
        if (!ParseU64(t[2], kMaxPortalMapId, v) || v == 0) return fail(PortalError::BadNumber, lineNo);
        d.srcMap = uint32_t(v);
        if (!ParseCoord(t[3], d.x0) || !ParseCoord(t[4], d.y0) || !ParseCoord(t[5], d.x1) || !ParseCoord(t[6], d.y1))
            return fail(PortalError::BadNumber, lineNo);
        uint64_t world = 0, map = 0, region = 0;
        if (!ParseU64(t[8], 0x7FFFFFFFFFFFFFFFull, world) || !ParseU64(t[9], 0xFFFFFFFFull, map) ||
            !ParseU64(t[10], 0x7FFFFFFFFFFFFFFFull, region))
            return fail(PortalError::BadNumber, lineNo);
        if (world == 0 || region == 0 || map == 0 || map > kMaxPortalMapId) return fail(PortalError::BadTarget, lineNo);
        d.world = world;
        d.map = uint32_t(map);
        d.region = region;
        if (!ParseCoord(t[11], d.tx) || !ParseCoord(t[12], d.ty)) return fail(PortalError::BadNumber, lineNo);
        if (t.size() == 14) {
            if (!ParseU64(t[13], 0xFFFFFFFFull, v)) return fail(PortalError::BadNumber, lineNo);
            if (v == 0 || v > kMaxPortalMinLevel) return fail(PortalError::BadMinLevel, lineNo);
            d.minLevel = uint32_t(v);
        }
        if (!(d.x0 < d.x1) || !(d.y0 < d.y1)) return fail(PortalError::BadRect, lineNo);
        if (d.x1 - d.x0 > kMaxPortalSide || d.y1 - d.y0 > kMaxPortalSide) return fail(PortalError::RectTooLarge, lineNo);
        if (!ids.insert(d.id).second) return fail(PortalError::DuplicateId, lineNo);
        if (defs.size() >= kMaxPortals) return fail(PortalError::TooManyPortals, lineNo);
        if (++perMap[d.srcMap] > kMaxPortalsPerMap) return fail(PortalError::TooManyPerMap, lineNo);
        if (d.map == d.srcMap && !cfg.allowSelfLoop) return fail(PortalError::SelfLoop, lineNo);
        auto src = cfg.mapSizes.find(d.srcMap);
        if (src != cfg.mapSizes.end() && (d.x1 > src->second.first || d.y1 > src->second.second))
            return fail(PortalError::SourceOutOfBounds, lineNo);
        auto dst = cfg.mapSizes.find(d.map);
        if (dst != cfg.mapSizes.end() && (d.tx >= dst->second.first || d.ty >= dst->second.second))
            return fail(PortalError::TargetOutOfBounds, lineNo);
        for (const auto& o : defs)
            if (o.srcMap == d.srcMap && Overlaps(o, d)) return fail(PortalError::Overlap, lineNo);
        defs.push_back(d);
        lineOf.push_back(lineNo);
    }
    // Cross checks needing the whole table: a target spawn must not land in a portal of the target map.
    for (size_t i = 0; i < defs.size(); i++)
        for (const auto& o : defs)
            if (o.srcMap == defs[i].map && o.Contains(defs[i].tx, defs[i].ty))
                return fail(PortalError::TargetInPortal, lineOf[i]);

    std::unordered_map<uint64_t, std::vector<uint32_t>> cells;
    std::unordered_map<uint32_t, uint32_t> byId;
    for (uint32_t i = 0; i < defs.size(); i++) {
        const auto& d = defs[i];
        byId[d.id] = i;
        for (int32_t cx = CellOf(d.x0); cx <= CellOf(d.x1); cx++)
            for (int32_t cy = CellOf(d.y0); cy <= CellOf(d.y1); cy++)
                cells[CellKey(d.srcMap, cx, cy)].push_back(i);
    }
    portals_ = std::move(defs);
    cells_ = std::move(cells);
    byId_ = std::move(byId);
    return res;
}

PortalTable::LoadResult PortalTable::LoadFile(const std::string& path, const Config& cfg)
{
    LoadResult res;
    std::ifstream in(path, std::ios::binary);
    if (!in) { res.error = PortalError::Io; return res; }
    // Bounded read: anything beyond the largest valid file is rejected without reading it all.
    const size_t maxBytes = kMaxPortalLines * (kMaxPortalLineLength + 2);
    std::string text;
    text.resize(maxBytes + 1);
    in.read(&text[0], std::streamsize(text.size()));
    const size_t got = size_t(in.gcount());
    if (in.bad()) { res.error = PortalError::Io; return res; }
    if (got > maxBytes) { res.error = PortalError::TooManyLines; return res; }
    text.resize(got);
    return LoadText(text, cfg);
}

const PortalDef* PortalTable::Find(uint32_t map, float x, float y) const
{
    if (cells_.empty() || !std::isfinite(x) || !std::isfinite(y) || x < 0 || y < 0 || x >= kMaxPortalCoord ||
        y >= kMaxPortalCoord)
        return nullptr;
    auto it = cells_.find(CellKey(map, CellOf(x), CellOf(y)));
    if (it == cells_.end()) return nullptr;
    for (uint32_t i : it->second)
        if (portals_[i].Contains(x, y)) return &portals_[i];
    return nullptr;
}

const PortalDef* PortalTable::ById(uint32_t id) const
{
    auto it = byId_.find(id);
    return it == byId_.end() ? nullptr : &portals_[it->second];
}

} // namespace mmo::core
