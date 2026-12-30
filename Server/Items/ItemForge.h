// Lane p3enh: shared minimal types for enhancement + socketing (pure server logic).
// Intentionally independent of EquipLayout.h (lane P2); map P2 subtypes onto ForgeCategory at integration.
#pragma once
#include <array>
#include <cstdint>
#include <map>
#include <string>

namespace mmo::items {

// Injectable server-side RNG. Roll(n) must return a uniform value in [0, n).
class IForgeRng {
public:
    virtual ~IForgeRng() = default;
    virtual uint32_t Roll(uint32_t boundExclusive) = 0;
};

constexpr uint32_t kBasisPoints = 10000;   // rates are in basis points (10000 = 100%)
constexpr std::size_t kMaxSocketsAbsolute = 4;

enum class ForgeCategory : uint8_t { Weapon = 0, Armor = 1, Accessory = 2, Wing = 3, Count = 4 };
bool ParseForgeCategory(const std::string& text, ForgeCategory& out);

// Minimal item instance owned by this module (not P2's layout).
struct ForgeItem {
    uint32_t itemId = 0;
    ForgeCategory category = ForgeCategory::Weapon;
    uint8_t enhanceLevel = 0;
    bool broken = false;
    uint8_t socketCount = 0;                         // drilled sockets
    std::array<uint32_t, kMaxSocketsAbsolute> gems{}; // 0 = empty socket
};

// Player resources touched by forge operations. Mutated only on a committed operation.
enum class Currency : uint8_t { Gold = 0, Points = 1 }; // user decision 2026-12-30: gold + points
bool ParseCurrency(const std::string& text, Currency& out);

struct ForgeWallet {
    uint64_t gold = 0;
    uint64_t points = 0;
    uint64_t& Purse(Currency c) { return c == Currency::Points ? points : gold; }
    uint64_t Purse(Currency c) const { return c == Currency::Points ? points : gold; }
    std::map<uint32_t, uint32_t> stacks; // itemId -> count
    uint32_t Count(uint32_t itemId) const;
    bool Has(uint32_t itemId, uint32_t n) const { return n == 0 || Count(itemId) >= n; }
    void Take(uint32_t itemId, uint32_t n); // caller has checked Has()
    void Give(uint32_t itemId, uint32_t n);
};

} // namespace mmo::items
