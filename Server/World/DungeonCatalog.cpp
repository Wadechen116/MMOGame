// Dungeon catalog loader. See DungeonCatalog.h.
#include "DungeonCatalog.h"

#include <algorithm>
#include <fstream>
#include <sstream>

namespace mmo::world::dungeon {

const char* CatalogErrorText(CatalogError e)
{
    switch (e) {
    case CatalogError::Ok: return "ok";
    case CatalogError::Io: return "cannot read the dungeon catalog file";
    case CatalogError::TooManyLines: return "too many lines";
    case CatalogError::LineTooLong: return "line too long";
    case CatalogError::Syntax: return "syntax error (wrong argument count)";
    case CatalogError::UnknownDirective: return "unknown directive (expected enabled/difficulties/quota/dungeon)";
    case CatalogError::BadNumber: return "malformed or out-of-range number";
    case CatalogError::BadMapId: return "map id must be 1..65535";
    case CatalogError::BadDifficulty: return "unknown difficulty (normal/hard/hell/bossrush)";
    case CatalogError::DuplicateDirective: return "directive given more than once";
    case CatalogError::DuplicateDifficulty: return "difficulty listed more than once";
    case CatalogError::NoDifficultyEnabled: return "no difficulty enabled";
    case CatalogError::QuotaTooLarge: return "finite quota must be <= 254 (0 = unlimited)";
    case CatalogError::MissingQuota: return "quota missing for one of the 4 difficulties";
    case CatalogError::MissingDirective: return "missing enabled or difficulties directive";
    case CatalogError::DuplicateKey: return "duplicate (templateMap, difficulty) key";
    case CatalogError::TooManyKeys: return "catalog x enabled difficulties exceeds 16 entries";
    case CatalogError::UnknownEntranceMap: return "entrance map is not a known map";
    }
    return "unknown error";
}

std::string CatalogLoadResult::Describe() const
{
    if (line == 0) return CatalogErrorText(error);
    return "line " + std::to_string(line) + ": " + CatalogErrorText(error);
}

namespace {

bool ParseU32(const std::string& s, std::uint32_t maxV, std::uint32_t& out)
{
    if (s.empty() || s.size() > 10) return false;
    std::uint64_t v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + std::uint64_t(c - '0');
    }
    if (v > maxV) return false;
    out = static_cast<std::uint32_t>(v);
    return true;
}

bool ParseDifficulty(const std::string& s, int& out)
{
    static const char* const kNames[kDifficultyCount] = {"normal", "hard", "hell", "bossrush"};
    for (int i = 0; i < kDifficultyCount; ++i)
        if (s == kNames[i]) { out = i; return true; }
    return false;
}

}  // namespace

CatalogLoadResult LoadCatalogText(const std::string& text, const CatalogOptions& opt, DungeonCatalog& out)
{
    auto fail = [](CatalogError e, std::size_t line) { CatalogLoadResult r; r.error = e; r.line = line; return r; };
    DungeonCatalog c;
    bool haveEnabled = false, haveDiff = false;
    std::uint8_t mask = 0;
    bool haveQuota[kDifficultyCount] = {false, false, false, false};
    std::vector<std::pair<CatalogDungeon, std::size_t>> rows;  // with line numbers

    std::size_t pos = 0, lineNo = 0;
    while (pos < text.size()) {  // bounded: pos strictly increases; lineNo capped below
        ++lineNo;
        if (lineNo > kMaxCatalogLines) return fail(CatalogError::TooManyLines, lineNo);
        std::size_t nl = text.find('\n', pos);
        if (nl == std::string::npos) nl = text.size();
        std::string line = text.substr(pos, nl - pos);
        pos = nl + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.size() > kMaxCatalogLineLength) return fail(CatalogError::LineTooLong, lineNo);
        std::vector<std::string> t;
        {
            std::istringstream is(line);
            std::string w;
            while (is >> w) t.push_back(w);  // bounded by line length
        }
        if (t.empty() || t[0][0] == '#') continue;
        const std::string& d = t[0];
        if (d == "enabled") {
            if (t.size() != 2) return fail(CatalogError::Syntax, lineNo);
            if (haveEnabled) return fail(CatalogError::DuplicateDirective, lineNo);
            std::uint32_t v = 0;
            if (!ParseU32(t[1], 1, v)) return fail(CatalogError::BadNumber, lineNo);
            haveEnabled = true;
            c.enabled = v == 1;
        } else if (d == "difficulties") {
            if (t.size() < 2 || t.size() > 1 + kDifficultyCount) return fail(CatalogError::Syntax, lineNo);
            if (haveDiff) return fail(CatalogError::DuplicateDirective, lineNo);
            for (std::size_t i = 1; i < t.size(); ++i) {
                int di = 0;
                if (!ParseDifficulty(t[i], di)) return fail(CatalogError::BadDifficulty, lineNo);
                if (mask & (1u << di)) return fail(CatalogError::DuplicateDifficulty, lineNo);
                mask = static_cast<std::uint8_t>(mask | (1u << di));
            }
            haveDiff = true;
        } else if (d == "quota") {
            if (t.size() != 3) return fail(CatalogError::Syntax, lineNo);
            int di = 0;
            if (!ParseDifficulty(t[1], di)) return fail(CatalogError::BadDifficulty, lineNo);
            if (haveQuota[di]) return fail(CatalogError::DuplicateDirective, lineNo);
            std::uint32_t v = 0;
            if (!ParseU32(t[2], 0xFFFFFFFFu, v)) return fail(CatalogError::BadNumber, lineNo);
#ifdef DCATALOG_MUTANT_QUOTA_255
            if (v > 255) return fail(CatalogError::QuotaTooLarge, lineNo);
#else
            if (v > kMaxFiniteQuota) return fail(CatalogError::QuotaTooLarge, lineNo);
#endif
            haveQuota[di] = true;
            c.config.dailyEntries[static_cast<std::size_t>(di)] = static_cast<std::uint8_t>(v);
        } else if (d == "dungeon") {
            if (t.size() != 3 && t.size() != 6) return fail(CatalogError::Syntax, lineNo);
            CatalogDungeon g;
            if (!ParseU32(t[1], kMaxCatalogMapId, g.templateMap) || g.templateMap == 0 ||
                !ParseU32(t[2], kMaxCatalogMapId, g.entranceMap) || g.entranceMap == 0)
                return fail(CatalogError::BadMapId, lineNo);
            if (t.size() == 6) {
                if (!ParseU32(t[3], kMaxEntranceCoord, g.zoneX) || !ParseU32(t[4], kMaxEntranceCoord, g.zoneY) ||
                    !ParseU32(t[5], kMaxEntranceRadius, g.zoneRadius) || g.zoneRadius == 0)
                    return fail(CatalogError::BadNumber, lineNo);
                g.hasZone = true;
            }
            if (!opt.knownMaps.empty() && !opt.knownMaps.count(g.entranceMap))
                return fail(CatalogError::UnknownEntranceMap, lineNo);
#ifndef DCATALOG_MUTANT_NO_DUP_CHECK
            for (const auto& r : rows)  // bounded by line cap
                if (r.first.templateMap == g.templateMap) return fail(CatalogError::DuplicateKey, lineNo);
#endif
            rows.emplace_back(g, lineNo);
        } else if (d == "instance") {
            if (t.size() != 7) return fail(CatalogError::Syntax, lineNo);
            std::uint32_t tm = 0;
            if (!ParseU32(t[1], kMaxCatalogMapId, tm) || tm == 0) return fail(CatalogError::BadMapId, lineNo);
            CatalogDungeon* g = nullptr;
            for (auto& r : rows)  // bounded by line cap
                if (r.first.templateMap == tm) g = &r.first;
            if (!g) return fail(CatalogError::BadMapId, lineNo);  // its `dungeon` line must come first
            if (g->hasInstance) return fail(CatalogError::DuplicateDirective, lineNo);
            if (!ParseU32(t[2], 0x7FFFFFFFu, g->world) || g->world == 0 || !ParseU32(t[3], 0x7FFFFFFFu, g->region) ||
                g->region == 0 || !ParseU32(t[4], kMaxEntranceCoord, g->spawnX) ||
                !ParseU32(t[5], kMaxEntranceCoord, g->spawnY) || !ParseU32(t[6], 255, g->bossType))
                return fail(CatalogError::BadNumber, lineNo);
            g->hasInstance = true;
        } else {
            return fail(CatalogError::UnknownDirective, lineNo);
        }
    }
    if (!haveEnabled || !haveDiff) return fail(CatalogError::MissingDirective, 0);
    if (mask == 0) return fail(CatalogError::NoDifficultyEnabled, 0);
    for (int i = 0; i < kDifficultyCount; ++i)
        if (!haveQuota[i]) return fail(CatalogError::MissingQuota, 0);

    int enabledCount = 0;
    for (int i = 0; i < kDifficultyCount; ++i) enabledCount += (mask >> i) & 1;
    const std::size_t total = rows.size() * static_cast<std::size_t>(enabledCount);
#ifdef DCATALOG_MUTANT_LIMIT_17
    if (total > kMaxCatalogKeys + 1) return fail(CatalogError::TooManyKeys, 0);
#else
    if (total > kMaxCatalogKeys) return fail(CatalogError::TooManyKeys, 0);
#endif

    for (const auto& r : rows) c.dungeons.push_back(r.first);
#ifndef DCATALOG_MUTANT_UNSORTED
    std::sort(c.dungeons.begin(), c.dungeons.end(),
              [](const CatalogDungeon& a, const CatalogDungeon& b) { return a.templateMap < b.templateMap; });
#endif
    for (const auto& g : c.dungeons)
        for (int i = 0; i < kDifficultyCount; ++i)
            if (mask & (1u << i)) c.keys.push_back(CatalogKey{g.templateMap, static_cast<Difficulty>(i)});
    for (std::size_t i = 1; i < c.keys.size(); ++i)  // defence in depth: keys unique (sorted => adjacent)
        for (std::size_t j = 0; j < i; ++j)
            if (c.keys[i] == c.keys[j]) return fail(CatalogError::DuplicateKey, 0);
    c.config.enabledDifficultyMask = mask;
    out = std::move(c);
    return {};
}

CatalogLoadResult LoadCatalogFile(const std::string& path, const CatalogOptions& opt, DungeonCatalog& out)
{
    std::ifstream f(path, std::ios::binary);
    if (!f) { CatalogLoadResult r; r.error = CatalogError::Io; return r; }
    std::string text;
    char buf[4096];
    const std::size_t cap = kMaxCatalogLines * (kMaxCatalogLineLength + 2);
    while (f.read(buf, sizeof buf) || f.gcount() > 0) {  // bounded by cap
        text.append(buf, static_cast<std::size_t>(f.gcount()));
        if (text.size() > cap) { CatalogLoadResult r; r.error = CatalogError::TooManyLines; return r; }
    }
    return LoadCatalogText(text, opt, out);
}

}  // namespace mmo::world::dungeon
