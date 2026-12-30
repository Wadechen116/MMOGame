// Dungeon catalog loader tests (lane dcatalog). Mutants (WILL_FAIL): DCATALOG_MUTANT_{LIMIT_17,QUOTA_255,NO_DUP_CHECK,UNSORTED}.
#include "DungeonCatalog.h"

#include <cstdio>
#include <cstdlib>
#include <string>

using namespace mmo::world::dungeon;

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

static const char* kQuotas = "quota normal 0\nquota hard 3\nquota hell 1\nquota bossrush 1\n";

static std::string Cat(const std::string& diffs, int nDungeons, const std::string& extra = "")
{
    std::string s = "enabled 1\ndifficulties " + diffs + "\n" + kQuotas;
    for (int i = 0; i < nDungeons; ++i) s += "dungeon " + std::to_string(1000 + i) + " 1\n";
    return s + extra;
}

static CatalogLoadResult Load(const std::string& t, DungeonCatalog& c, const CatalogOptions& o = {})
{
    return LoadCatalogText(t, o, c);
}

static void ExpectErr(const std::string& t, CatalogError e, std::size_t line, const CatalogOptions& o = {})
{
    DungeonCatalog c;
    c.enabled = true; c.keys.push_back({7, Difficulty::Hell});  // sentinel: failure must leave out unchanged
    const auto r = Load(t, c, o);
    CHECK(r.error == e);
    if (r.error != e) std::printf("  got %s (%s)\n", r.Describe().c_str(), CatalogErrorText(e));
    CHECK(r.line == line);
    CHECK(c.enabled && c.keys.size() == 1 && c.keys[0].templateMap == 7);
    CHECK(!r.Describe().empty());
}

static const char* g_sample = nullptr;

static void Valid()
{
    DungeonCatalog c;
    auto r = Load("# c\n\nenabled 0\r\ndifficulties normal hard\n  quota hard 3\nquota normal 0\nquota hell 254\nquota bossrush 1\n"
                  "dungeon 2002 2\ndungeon 1001 1\n", c);
    CHECK(r.ok());
    CHECK(!c.enabled);
    CHECK(c.config.enabledDifficultyMask == 0x3);
    CHECK(c.config.dailyEntries[0] == 0 && c.config.dailyEntries[1] == 3 && c.config.dailyEntries[2] == 254 &&
          c.config.dailyEntries[3] == 1);
    CHECK(c.dungeons.size() == 2 && c.dungeons[0].templateMap == 1001 && c.dungeons[1].entranceMap == 2);
    CHECK(c.keys.size() == 4);
    if (c.keys.size() == 4) {
        CHECK(c.keys[0].templateMap == 1001 && c.keys[0].difficulty == Difficulty::Normal);
        CHECK(c.keys[1].templateMap == 1001 && c.keys[1].difficulty == Difficulty::Hard);
        CHECK(c.keys[2].templateMap == 2002 && c.keys[2].difficulty == Difficulty::Normal);
        CHECK(c.keys[3].templateMap == 2002 && c.keys[3].difficulty == Difficulty::Hard);
    }
    // Empty catalog is valid (0 keys).
    CHECK(Load(Cat("normal", 0), c).ok() && c.keys.empty() && c.enabled);
    // Known maps given and matched.
    CatalogOptions o; o.knownMaps = {1, 2};
    CHECK(Load(Cat("bossrush", 3), c, o).ok() && c.keys.size() == 3 && c.config.enabledDifficultyMask == 0x8);
    // Sample file parses and is disabled.
    if (g_sample) { CHECK(LoadCatalogFile(g_sample, {}, c).ok()); CHECK(!c.enabled && c.keys.size() == 2); }
    CHECK(LoadCatalogFile("/nonexistent/dir/x.txt", {}, c).error == CatalogError::Io);
}

static void Boundaries()
{
    DungeonCatalog c;
    CHECK(Load(Cat("normal", 16), c).ok() && c.keys.size() == 16);
    ExpectErr(Cat("normal", 17), CatalogError::TooManyKeys, 0);
    CHECK(Load(Cat("normal hard hell bossrush", 4), c).ok() && c.keys.size() == 16);
    ExpectErr(Cat("normal hard hell bossrush", 5), CatalogError::TooManyKeys, 0);
    CHECK(Load(Cat("normal hard", 8), c).ok());
    ExpectErr(Cat("normal hard", 9), CatalogError::TooManyKeys, 0);
    std::string q = "enabled 1\ndifficulties normal\nquota normal 254\nquota hard 0\nquota hell 1\nquota bossrush 1\n";
    CHECK(Load(q, c).ok() && c.config.dailyEntries[0] == 254);
    q = "enabled 1\ndifficulties normal\nquota normal 255\nquota hard 0\nquota hell 1\nquota bossrush 1\n";
    ExpectErr(q, CatalogError::QuotaTooLarge, 3);
    q = "enabled 1\ndifficulties normal\nquota normal 256\nquota hard 0\nquota hell 1\nquota bossrush 1\n";
    ExpectErr(q, CatalogError::QuotaTooLarge, 3);
    // Disabled difficulty quota is still validated (all 4 well-formed).
    q = "enabled 1\ndifficulties normal\nquota normal 1\nquota hard 0\nquota hell 255\nquota bossrush 1\n";
    ExpectErr(q, CatalogError::QuotaTooLarge, 5);
}

static void Refusals()
{
    ExpectErr(Cat("normal", 1, "dungeon 1000 2\n"), CatalogError::DuplicateKey, 8);
    ExpectErr(Cat("normal", 1, "enabled 1\n"), CatalogError::DuplicateDirective, 8);
    ExpectErr(Cat("normal", 0, "difficulties hard\n"), CatalogError::DuplicateDirective, 7);
    ExpectErr(Cat("normal", 0, "quota hard 1\n"), CatalogError::DuplicateDirective, 7);
    ExpectErr(Cat("normal normal", 0), CatalogError::DuplicateDifficulty, 2);
    ExpectErr(Cat("easy", 0), CatalogError::BadDifficulty, 2);
    ExpectErr("enabled 1\ndifficulties\n", CatalogError::Syntax, 2);
    ExpectErr("enabled 2\n", CatalogError::BadNumber, 1);
    ExpectErr("enabled\n", CatalogError::Syntax, 1);
    ExpectErr("portal 1 2\n", CatalogError::UnknownDirective, 1);
    ExpectErr(Cat("normal", 0, "dungeon 0 1\n"), CatalogError::BadMapId, 7);
    ExpectErr(Cat("normal", 0, "dungeon 65536 1\n"), CatalogError::BadMapId, 7);
    ExpectErr(Cat("normal", 0, "dungeon 5 0\n"), CatalogError::BadMapId, 7);
    ExpectErr(Cat("normal", 0, "dungeon 5\n"), CatalogError::Syntax, 7);
    ExpectErr(Cat("normal", 0, "dungeon -5 1\n"), CatalogError::BadMapId, 7);
    ExpectErr("enabled 1\nquota normal 1\nquota hard 1\nquota hell 1\nquota bossrush 1\n", CatalogError::MissingDirective, 0);
    ExpectErr("difficulties normal\nquota normal 1\nquota hard 1\nquota hell 1\nquota bossrush 1\n", CatalogError::MissingDirective, 0);
    ExpectErr("enabled 1\ndifficulties normal\nquota normal 1\nquota hard 1\nquota hell 1\n", CatalogError::MissingQuota, 0);
    ExpectErr("enabled 1\ndifficulties normal\nquota normal x\n", CatalogError::BadNumber, 3);
    ExpectErr("enabled 1\ndifficulties normal\nquota normal 99999999999\n", CatalogError::BadNumber, 3);
    CatalogOptions o; o.knownMaps = {1};
    ExpectErr(Cat("normal", 0, "dungeon 5 9\n"), CatalogError::UnknownEntranceMap, 7, o);
    ExpectErr(std::string(300, 'a') + "\n", CatalogError::LineTooLong, 1);
    std::string many;
    for (int i = 0; i < 1100; ++i) many += "#\n";
    ExpectErr(many, CatalogError::TooManyLines, kMaxCatalogLines + 1);
}

static void Deterministic()
{
    DungeonCatalog a, b;
    std::string fwd = Cat("hell normal", 0), rev = fwd;
    for (int i = 0; i < 8; ++i) fwd += "dungeon " + std::to_string(100 + i * 7) + " 1\n";
    for (int i = 7; i >= 0; --i) rev += "dungeon " + std::to_string(100 + i * 7) + " 1\n";
    CHECK(Load(fwd, a).ok() && Load(rev, b).ok());
    CHECK(a.keys.size() == 16 && a.keys == b.keys);
    for (std::size_t i = 1; i < b.keys.size(); ++i) {
        const auto& p = b.keys[i - 1]; const auto& k = b.keys[i];
        CHECK(p.templateMap < k.templateMap || (p.templateMap == k.templateMap && p.difficulty < k.difficulty));
    }
}

static void Fuzz()
{
    static const char* kTok[] = {"enabled", "difficulties", "quota", "dungeon", "normal", "hard", "hell", "bossrush",
                                 "0", "1", "254", "255", "65535", "65536", "-1", "x", "#", "\t", "  ", "1e3"};
    std::uint32_t s = 12345;
    auto rnd = [&s]() { s = s * 1103515245u + 12345u; return (s >> 16) & 0x7FFF; };
    for (int it = 0; it < 20000; ++it) {  // bounded
        std::string t;
        const int lines = static_cast<int>(rnd() % 12);
        for (int l = 0; l < lines; ++l) {
            const int n = static_cast<int>(rnd() % 5);
            for (int w = 0; w < n; ++w) { t += kTok[rnd() % 20]; t += ' '; }
            if (rnd() % 17 == 0) t += static_cast<char>(rnd() % 256);
            t += (rnd() % 5 == 0) ? "\r\n" : "\n";
        }
        DungeonCatalog c;
        const auto r = Load(t, c);
        if (r.ok()) {
            CHECK(c.keys.size() <= kMaxCatalogKeys);
            for (auto q : c.config.dailyEntries) CHECK(q <= kMaxFiniteQuota);
            CHECK(c.config.enabledDifficultyMask != 0 && c.config.enabledDifficultyMask < 16);
        }
    }
}

int main(int argc, char** argv)
{
    if (argc > 1) g_sample = argv[1];  // sample data file path
    Valid(); Boundaries(); Refusals(); Deterministic(); Fuzz();
    if (g_fail) { std::printf("dungeon_catalog_tests: %d failures\n", g_fail); return 1; }
    std::printf("dungeon_catalog_tests: OK\n");
    return 0;
}
