// Dungeon catalog / config loader (owner: Claude). Lane dcatalog 2026-12-30. PURE + UNWIRED: no GameServer, no wire.
// Spec: docs/design/dungeon-wire.md rev4 §4.7 Q5 (catalog limit, quotas, fixed-key invariant),
//       docs/design/dungeon-instances.md (§14 Q2 0 = unlimited, Q7 enabled difficulties).
//
// Text format (same style as PortalTable: one directive per line, '#' comments, bounded lines):
//   enabled <0|1>                          (once; 0 = catalog off, still fully validated)
//   difficulties <name>...                 (once; names: normal hard hell bossrush; each at most once; >= 1)
//   quota <name> <n>                       (exactly once for EACH of the 4 difficulties; 0 = unlimited, 1..254)
//   dungeon <templateMap> <entranceMap>    (templateMap unique, 1..65535; entranceMap 1..65535)
// Startup refuses on any error (explicit code + line). Nothing is ever truncated.
#pragma once
#include "DungeonInstance.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

namespace mmo::world::dungeon {

constexpr std::size_t kMaxCatalogKeys = 16;         // wire 1065 n <= 16 (catalog x enabled difficulties)
constexpr unsigned kMaxFiniteQuota = 254;           // wire 255 = unlimited
constexpr std::size_t kMaxCatalogLines = 1024;
constexpr std::size_t kMaxCatalogLineLength = 256;
constexpr std::uint32_t kMaxCatalogMapId = 65535;

enum class CatalogError {
    Ok, Io, TooManyLines, LineTooLong, Syntax, UnknownDirective, BadNumber, BadMapId, BadDifficulty,
    DuplicateDirective, DuplicateDifficulty, NoDifficultyEnabled, QuotaTooLarge, MissingQuota, MissingDirective,
    DuplicateKey, TooManyKeys, UnknownEntranceMap
};
const char* CatalogErrorText(CatalogError e);

struct CatalogKey {  // 1065 row key; order is stable: (templateMap asc, difficulty asc)
    std::uint32_t templateMap = 0;
    Difficulty difficulty = Difficulty::Normal;
    bool operator==(const CatalogKey& o) const { return templateMap == o.templateMap && difficulty == o.difficulty; }
};

struct CatalogDungeon { std::uint32_t templateMap = 0; std::uint32_t entranceMap = 0; };

struct CatalogOptions {
    // Known map ids; when non-empty every entranceMap must be in it.
    std::unordered_set<std::uint32_t> knownMaps;
};

struct CatalogLoadResult {
    CatalogError error = CatalogError::Ok;
    std::size_t line = 0;  // 1-based; 0 = file level
    bool ok() const { return error == CatalogError::Ok; }
    std::string Describe() const;  // "line N: <fixed reason>" (no file contents)
};

struct DungeonCatalog {
    bool enabled = false;
    Config config;                         // enabledDifficultyMask + dailyEntries filled from the file
    std::vector<CatalogDungeon> dungeons;  // sorted by templateMap
    std::vector<CatalogKey> keys;          // full fixed key set for 1065 Complete, deterministic order
};

// On failure `out` is left unchanged.
CatalogLoadResult LoadCatalogText(const std::string& text, const CatalogOptions& opt, DungeonCatalog& out);
CatalogLoadResult LoadCatalogFile(const std::string& path, const CatalogOptions& opt, DungeonCatalog& out);

}  // namespace mmo::world::dungeon
