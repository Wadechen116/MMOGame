// Lane p3enh: equipment socket drilling + gems. Names/numbers are ORIGINAL proposals, tunable via socket_table.txt.
#pragma once
#include "ItemForge.h"
#include <istream>
#include <string>
#include <vector>

namespace mmo::items {

enum class GemStat : uint8_t { Str, Dex, Vit, Ene, Attack, Defense, MaxHp, MaxMp };
bool ParseGemStat(const std::string& text, GemStat& out);

struct GemDef { uint32_t gemId = 0; std::string name; GemStat stat = GemStat::Str; uint32_t value = 0; };

enum class GemRemoveMode : uint8_t { Destroy = 0, Return = 1 }; // OPEN USER DECISION

struct SocketTable {
    std::array<uint8_t, static_cast<std::size_t>(ForgeCategory::Count)> maxSockets{};
    uint32_t drillItem = 0;
    uint32_t drillRateBp = 0;
    uint64_t drillGold = 0;
    GemRemoveMode removeMode = GemRemoveMode::Destroy;
    uint32_t extractItem = 0;    // required to remove when mode == Return
    uint64_t removeGold = 0;
    std::vector<GemDef> gems;
    const GemDef* Gem(uint32_t gemId) const;
    uint8_t MaxFor(ForgeCategory c) const { return maxSockets[static_cast<std::size_t>(c)]; }
};

bool ParseSocketTable(std::istream& in, SocketTable& out, std::string& error);

enum class SocketResult : uint8_t {
    Ok, DrillFailed,
    RejectBroken, RejectAtCap, RejectNoGold, RejectNoDrill, RejectBadSocket, RejectSocketFull,
    RejectSocketEmpty, RejectNotGem, RejectNoGem, RejectNoExtractor,
};

// Drill one socket. Drill item + gold consumed exactly once on success or fail.
SocketResult TryDrill(const SocketTable& t, ForgeItem& item, ForgeWallet& wallet, IForgeRng& rng);
// Insert gem from wallet into an empty drilled socket (always succeeds if valid).
SocketResult InsertGem(const SocketTable& t, ForgeItem& item, ForgeWallet& wallet, uint32_t socket, uint32_t gemId);
// Remove gem: Destroy mode costs gold only; Return mode consumes extractor + gold and returns the gem.
SocketResult RemoveGem(const SocketTable& t, ForgeItem& item, ForgeWallet& wallet, uint32_t socket);
// Sum of a stat over inserted gems.
uint32_t GemStatTotal(const SocketTable& t, const ForgeItem& item, GemStat stat);

} // namespace mmo::items
