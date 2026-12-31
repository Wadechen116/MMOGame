#pragma once
// NpcRegistry (lane p1town): static NPC (Non-Player Character) placement and service kind, loaded from a text table
// (Server/Data/town_npcs.txt). Pure data; the only I/O is LoadFile. Server-authoritative interaction range check.
//
// Text format, one NPC per line (blank lines and '#' lines ignored; tokens separated by spaces / tabs):
//   npc <id> <map> <x> <y> <facing> <kind> <radius> <name...>
// Strict validation; the whole table is rejected on the first error (LoadResult::line + fixed reason text that never
// echoes file contents):
//   - id 1..kMaxNpcId, unique; map 1..kMaxNpcMapId; at most kMaxNpcs NPCs, kMaxNpcLineLength bytes per line;
//   - x / y decimal, finite, 0 <= v < kMaxNpcCoord, and inside the map when its size is known (Config::mapSizes);
//   - facing integer 0..359; radius 1..kMaxNpcRadius (decimal);
//   - kind one of the NpcKind names (exact case);
//   - name: rest of the line after single-space normalisation, 1..kMaxNpcNameLength printable ASCII bytes;
//   - two NPCs of the same map closer than kMinNpcSpacing are rejected (overlapping interaction anchors).
// No wire protocol here: a later C2S_NpcInteract { npcId } handler calls CanInteract with the session's
// authoritative position and map (see build-reports/p1town/RESULT.md).
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace mmo::world {

constexpr size_t kMaxNpcs = 4096;
constexpr size_t kMaxNpcLineLength = 256;
constexpr size_t kMaxNpcLines = 16384;
constexpr size_t kMaxNpcNameLength = 32;
constexpr uint32_t kMaxNpcId = 65535;
constexpr uint32_t kMaxNpcMapId = 65535;
constexpr float kMaxNpcCoord = 65536.0f;
constexpr float kMaxNpcRadius = 8.0f;
constexpr float kMinNpcSpacing = 1.0f;

enum class NpcKind : uint8_t {
    WeaponShop = 1, ArmorShop, AccessoryShop, Potion, Enhance, Socket, Mount, Teleporter, Storage,
    // Lane comp 2026-12-31: appended at the END (existing values never renumbered). Blessing Goddess: restores HP / MP /
    // cleansable ailments (Server/Town/GoddessService.h). Not a shop table and not a service bit.
    Goddess = 10,
    // Lane server6 2026-12-31: pet shop (DevelopmentTownV2 service bit Pet = 128; TownAdvancedWire). Appended.
    PetShop = 11
};
const char* NpcKindName(NpcKind k);
bool ParseNpcKind(const std::string& s, NpcKind& out);

struct NpcDef {
    uint32_t id = 0;
    uint32_t map = 0;
    float x = 0, y = 0;
    uint16_t facing = 0;  // degrees, 0 = +x, 90 = +y
    NpcKind kind = NpcKind::WeaponShop;
    float radius = 0;
    std::string name;
};

enum class NpcError {
    Ok, Io, TooManyLines, LineTooLong, Syntax, BadId, DuplicateId, BadMap, BadCoord, OutOfMap, BadFacing, BadKind,
    BadRadius, BadName, TooManyNpcs, TooClose
};
const char* NpcErrorText(NpcError e);

enum class InteractResult { Ok, UnknownNpc, WrongMap, OutOfRange, BadPosition };

class NpcRegistry {
public:
    struct Config {
        std::unordered_map<uint32_t, std::pair<float, float>> mapSizes;  // map id -> (width, height) when known
    };
    struct LoadResult {
        NpcError error = NpcError::Ok;
        size_t line = 0;  // 1-based (0: file level)
        bool ok() const { return error == NpcError::Ok; }
        std::string Describe() const;  // "line N: <fixed reason>"
    };

    LoadResult LoadText(const std::string& text, const Config& cfg);  // replaces *this only on success
    LoadResult LoadFile(const std::string& path, const Config& cfg);

    const NpcDef* ById(uint32_t id) const;
    std::vector<const NpcDef*> OnMap(uint32_t map) const;  // id order
    size_t Size() const { return npcs_.size(); }
    const std::vector<NpcDef>& All() const { return npcs_; }

    // Server-authoritative: the character at (x, y) on `map` may use NPC `npcId` (same map, within its radius).
    InteractResult Check(float x, float y, uint32_t map, uint32_t npcId) const;
    bool CanInteract(float x, float y, uint32_t map, uint32_t npcId) const { return Check(x, y, map, npcId) == InteractResult::Ok; }

private:
    std::vector<NpcDef> npcs_;  // sorted by id
    std::unordered_map<uint32_t, size_t> byId_;
    std::unordered_map<uint32_t, std::vector<size_t>> byMap_;
};

} // namespace mmo::world
