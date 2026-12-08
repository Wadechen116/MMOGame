#pragma once
// PortalTable: per-map portal definitions (owner: Claude lane). Pure data, no I/O beyond LoadFile, no game state.
//
// Text format, one portal per line (blank lines and lines starting with '#' are ignored; tokens separated by
// spaces / tabs):
//   portal <id> <srcMap> <x0> <y0> <x1> <y1> -> <world> <map> <region> <tx> <ty> [minLevel]
// The source rect is half-open: x0 <= x < x1, y0 <= y < y1 (tile coordinates on srcMap).
//
// Validation is strict and the whole table is rejected on the first error (LoadResult::line + reason). The reason
// text is fixed per code and never contains file contents, so a caller may print it as is.
//   - ids unique and nonzero; at most kMaxPortals portals, kMaxPortalsPerMap per source map, kMaxLineLength bytes per
//     line, kMaxLines lines;
//   - coordinates finite, 0 <= v < kMaxPortalCoord; x0 < x1, y0 < y1; rect sides at most kMaxPortalSide tiles;
//   - target world / region nonzero, target map 1..kMaxMapId, minLevel 1..kMaxPortalMinLevel when present;
//   - no two source rects of the same map overlap;
//   - source rect inside the source map and target spawn inside the target map when that map's size is known
//     (Config::mapSizes); a target spawn inside a portal rect of the target map (ping-pong) is rejected;
//   - no portal whose target map equals its source map unless Config::allowSelfLoop.
// Lookup: Find(map, x, y) through a cell index (kPortalCellSize tiles per cell): O(1) cell hash + at most a few rects.
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace mmo::core {

constexpr size_t kMaxPortals = 1024;
constexpr size_t kMaxPortalsPerMap = 256;
constexpr size_t kMaxPortalLineLength = 256;
constexpr size_t kMaxPortalLines = 8192;  // including blanks / comments
constexpr float kMaxPortalCoord = 65536.0f;
constexpr float kMaxPortalSide = 64.0f;
constexpr uint32_t kMaxPortalMinLevel = 1000;
constexpr uint32_t kMaxPortalMapId = 65535;  // == persist::kMaxMapId
constexpr float kPortalCellSize = 16.0f;

struct PortalDef {
    uint32_t id = 0;
    uint32_t srcMap = 0;
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    uint64_t world = 0;
    uint32_t map = 0;
    uint64_t region = 0;
    float tx = 0, ty = 0;
    uint32_t minLevel = 0;  // 0 = no requirement
    bool Contains(float x, float y) const { return x >= x0 && x < x1 && y >= y0 && y < y1; }
};

enum class PortalError {
    Ok, Io, TooManyLines, LineTooLong, Syntax, BadNumber, BadId, DuplicateId, BadRect, RectTooLarge, BadTarget,
    BadMinLevel, TooManyPortals, TooManyPerMap, Overlap, SourceOutOfBounds, TargetOutOfBounds, TargetInPortal, SelfLoop
};
const char* PortalErrorText(PortalError e);

class PortalTable {
public:
    struct Config {
        bool allowSelfLoop = false;
        // map id -> (width, height) in tiles, for the maps whose size is known.
        std::unordered_map<uint32_t, std::pair<float, float>> mapSizes;
    };
    struct LoadResult {
        PortalError error = PortalError::Ok;
        size_t line = 0;  // 1-based line of the error (0: file level, e.g. Io)
        bool ok() const { return error == PortalError::Ok; }
        // "line N: <fixed reason>" (no file contents).
        std::string Describe() const;
    };

    // Replaces the table only on success (a failed load leaves *this unchanged).
    LoadResult LoadText(const std::string& text, const Config& cfg);
    LoadResult LoadFile(const std::string& path, const Config& cfg);

    // The portal of `map` containing (x, y), or nullptr.
    const PortalDef* Find(uint32_t map, float x, float y) const;
    const PortalDef* ById(uint32_t id) const;
    size_t Size() const { return portals_.size(); }
    const std::vector<PortalDef>& All() const { return portals_; }

private:
    static uint64_t CellKey(uint32_t map, int32_t cx, int32_t cy);
    std::vector<PortalDef> portals_;
    std::unordered_map<uint64_t, std::vector<uint32_t>> cells_;  // cell -> indices into portals_
    std::unordered_map<uint32_t, uint32_t> byId_;
};

} // namespace mmo::core
