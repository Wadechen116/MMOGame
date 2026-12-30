#pragma once
// Lane twstore (2026-12-31): the ONE definition of mmo::items::Currency. ItemCatalog.h, ItemForge.h and Mounts.h used
// to declare three identical enums (Gold = 0, Points = 1), which broke any translation unit including two of them.
// Values are frozen: they are stored in catalogs / receipts and mirrored by Shared TownItemRules::Currency.
#include <cstdint>

namespace mmo::items {

// Two currencies (user decision 2026-12-30): gold and points (premium).
enum class Currency : uint8_t { Gold = 0, Points = 1 };
static_assert(static_cast<uint8_t>(Currency::Gold) == 0 && static_cast<uint8_t>(Currency::Points) == 1,
              "Currency values are persisted and must never change");

}  // namespace mmo::items
