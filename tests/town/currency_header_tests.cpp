// Lane twstore (2026-12-31): mmo::items::Currency has ONE definition (Server/Items/Currency.h). Including every header
// that used to declare its own copy in one translation unit must compile, and the persisted values must not change.
#include "ItemCatalog.h"
#include "ItemForge.h"
#include "Mounts.h"
#include "Currency.h"
#include "../Town/ShopService.h"

#include <cstdio>
#include <type_traits>

static_assert(static_cast<int>(mmo::items::Currency::Gold) == 0, "Gold must stay 0");
static_assert(static_cast<int>(mmo::items::Currency::Points) == 1, "Points must stay 1");
static_assert(std::is_same<std::underlying_type<mmo::items::Currency>::type, uint8_t>::value, "Currency is a u8");
// The catalog, forge and mount structs all use the same enum type.
static_assert(std::is_same<decltype(mmo::items::CatalogItem{}.currency), mmo::items::Currency>::value, "catalog");
static_assert(std::is_same<decltype(mmo::town::TxResult{}.currency), mmo::items::Currency>::value, "shop");
static_assert(std::is_same<decltype(mmo::items::MountDef{}.currency), mmo::items::Currency>::value, "mount");

int main()
{
    mmo::items::Currency c = mmo::items::Currency::Gold;
    const bool ok = mmo::items::ParseCurrency("points", c) && c == mmo::items::Currency::Points;
    std::printf("currency_header_tests: %s\n", ok ? "ok" : "FAIL");
    return ok ? 0 : 1;
}
