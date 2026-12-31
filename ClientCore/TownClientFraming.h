#pragma once

#include "TownFeatureProfile.h"
#include "TownAdvancedProfile.h"
#include <cstddef>
#include <cstdint>

// Directional town body syntax. This layer never authenticates a character,
// establishes an NPC context, authorizes a transaction or spends a balance.
namespace mmo::client::TownClientFraming {
constexpr bool OwnsClientOpcode(std::uint16_t opcode) noexcept
{ return opcode >= 80 && opcode <= 95; }
constexpr bool OwnsServerOpcode(std::uint16_t opcode) noexcept
{ return opcode >= 1100 && opcode <= 1114; }
constexpr bool AllowsClientHeader(TownFeatureProfile::Profile profile,std::uint32_t build,
                                  std::uint16_t opcode,std::size_t size) noexcept
{
    // Current server deliberately does not accept Capabilities80.
    return opcode >= TownServicesWire::kInteractOpcode && opcode <= TownServicesWire::kSellOpcode &&
        TownFeatureProfile::AllowsClientFrame(profile,build,opcode,size);
}
constexpr bool AllowsClientHeader(TownAdvancedProfile::Profile profile,std::uint32_t build,
                                  std::uint16_t opcode,std::size_t size) noexcept
{
    return TownAdvancedProfile::AllowsClientFrame(profile,build,opcode,size);
}
template<class T> inline bool Decodes(const void* data,std::size_t size)
{ T value{}; return TownServicesWire::Decode(data,size,value); }
inline bool ValidClientBody(std::uint16_t opcode,const void* data,std::size_t size)
{
    using namespace TownServicesWire;
    switch(opcode) {
    case kInteractOpcode: return Decodes<Interact>(data,size);
    case kCloseRequestOpcode: return Decodes<CloseRequest>(data,size);
    case kBuyOpcode: return Decodes<Buy>(data,size);
    case kSellOpcode: return Decodes<Sell>(data,size);
    default: return false;
    }
}
inline bool ValidServerBody(std::uint16_t opcode,const void* data,std::size_t size)
{
    using namespace TownServicesWire;
    switch(opcode) {
    case kNpcSpawnOpcode: return Decodes<NpcSpawn>(data,size);
    case kNpcDespawnOpcode: return Decodes<NpcDespawn>(data,size);
    case kDialogOpenOpcode: return Decodes<DialogOpen>(data,size);
    case kDialogCloseOpcode: return Decodes<DialogClose>(data,size);
    case kShopListOpcode: return Decodes<ShopList>(data,size);
    case kServiceResultOpcode: return Decodes<ServiceResult>(data,size);
    case kWalletOpcode: return Decodes<Wallet>(data,size);
    case kEquipmentOpcode: return Decodes<Equipment>(data,size);
    default: return false;
    }
}
template<class T> inline bool DecodesAdvanced(const void* data,std::size_t size)
{ T value{}; return TownAdvancedWire::Decode(data,size,value); }
inline bool ValidAdvancedClientBody(std::uint16_t opcode,const void* data,std::size_t size)
{
    using namespace TownAdvancedWire;
    if(opcode>=TownServicesWire::kInteractOpcode && opcode<=TownServicesWire::kSellOpcode)
        return ValidClientBody(opcode,data,size);
    switch(opcode) {
    case kGoddessRestoreOpcode: return DecodesAdvanced<GoddessRestore>(data,size);
    case kPetBuyOpcode: return DecodesAdvanced<PetBuy>(data,size);
    case kPetSummonOpcode: return DecodesAdvanced<PetSummon>(data,size);
    case kPetDismissOpcode: return DecodesAdvanced<PetDismiss>(data,size);
    default: return false;
    }
}
inline bool ValidAdvancedServerBody(std::uint16_t opcode,const void* data,std::size_t size)
{
    using namespace TownAdvancedWire;
    if(opcode>=TownServicesWire::kNpcSpawnOpcode && opcode<=TownServicesWire::kEquipmentOpcode)
        return ValidServerBody(opcode,data,size);
    switch(opcode) {
    case kGoddessResultOpcode: return DecodesAdvanced<GoddessResult>(data,size);
    case kPetRosterOpcode: return DecodesAdvanced<PetRoster>(data,size);
    case kPetCatalogOpcode: return DecodesAdvanced<PetCatalog>(data,size);
    case kNpcSpawnV2Opcode: return DecodesAdvanced<NpcSpawnV2>(data,size);
    case kDialogOpenV2Opcode: return DecodesAdvanced<DialogOpenV2>(data,size);
    case kPetResultOpcode: return DecodesAdvanced<PetResult>(data,size);
    default: return false;
    }
}
} // namespace mmo::client::TownClientFraming
