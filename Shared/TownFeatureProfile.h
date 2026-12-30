#pragma once
#include "TownServicesWire.h"
#include <cstddef>
#include <cstdint>

// Extra town syntax only. This identity does not inherit RTT, dungeon or party
// profiles. Framing admission is separate from accepted Hello/session authority.
namespace TownFeatureProfile {
enum class Profile : std::uint8_t { Disabled = 0, DevelopmentTownV1 = 1 };
inline constexpr std::uint32_t kClientBuild = 5, kReleaseProtocolVersion = 1;
constexpr bool LocalEnabled(Profile profile,std::uint32_t localBuild) noexcept
{ return profile==Profile::DevelopmentTownV1 && localBuild==kClientBuild; }
constexpr bool SessionAccepted(Profile profile,std::uint32_t localBuild,
                               std::uint32_t acceptedProtocol,std::uint32_t acceptedBuild) noexcept
{ return LocalEnabled(profile,localBuild)&&acceptedProtocol==kReleaseProtocolVersion&&acceptedBuild==kClientBuild; }
constexpr bool AllowsClientFrame(Profile profile,std::uint32_t localBuild,std::uint16_t opcode,std::size_t size) noexcept
{
    if(!LocalEnabled(profile,localBuild))return false;
    using namespace TownServicesWire;
    return (opcode==kCapabilitiesOpcode&&size==kCapabilitiesSize)||
        (opcode==kInteractOpcode&&size==kInteractSize)||
        (opcode==kCloseRequestOpcode&&size==kCloseRequestSize)||
        (opcode==kBuyOpcode&&size==kBuySize)||(opcode==kSellOpcode&&size==kSellSize);
}
constexpr bool AllowsServerFrame(Profile profile,std::uint32_t localBuild,std::uint16_t opcode,std::size_t size) noexcept
{
    if(!LocalEnabled(profile,localBuild))return false;
    using namespace TownServicesWire;
    return (opcode==kNpcSpawnOpcode&&size==kNpcSpawnSize)||
        (opcode==kNpcDespawnOpcode&&size==kNpcDespawnSize)||
        (opcode==kDialogOpenOpcode&&size==kDialogOpenSize)||
        (opcode==kDialogCloseOpcode&&size==kDialogCloseSize)||
        (opcode==kShopListOpcode&&size>=kShopListHeaderSize&&size<=kShopListHeaderSize+kMaxOffers*kOfferSize&&(size-kShopListHeaderSize)%kOfferSize==0)||
        (opcode==kServiceResultOpcode&&size==kServiceResultSize)||
        (opcode==kWalletOpcode&&size==kWalletSize)||(opcode==kEquipmentOpcode&&size==kEquipmentSize);
}
} // namespace TownFeatureProfile
