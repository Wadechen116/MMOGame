#pragma once
#include "TownAdvancedWire.h"
#include "TownFeatureProfile.h"
#include <cstddef>
#include <cstdint>

// Explicit syntax identity only; session acceptance is not character or NPC
// authorization. Default construction must use Disabled, not this profile.
namespace TownAdvancedProfile {
enum class Profile : std::uint8_t { Disabled=0, DevelopmentTownV2=1 };
inline constexpr std::uint32_t kClientBuild=6,kReleaseProtocolVersion=1;
constexpr bool LocalEnabled(Profile profile,std::uint32_t build) noexcept
{ return profile==Profile::DevelopmentTownV2 && build==kClientBuild; }
constexpr bool SessionAccepted(Profile profile,std::uint32_t localBuild,
                               std::uint32_t acceptedProtocol,std::uint32_t acceptedBuild) noexcept
{ return LocalEnabled(profile,localBuild)&&acceptedProtocol==kReleaseProtocolVersion&&acceptedBuild==kClientBuild; }
constexpr bool AllowsClientFrame(Profile profile,std::uint32_t build,std::uint16_t opcode,std::size_t size) noexcept
{
    if(!LocalEnabled(profile,build))return false;
    using namespace TownAdvancedWire;
    // The known V1 body layouts are reused, not the V1 identity or Capabilities80.
    if(opcode>=81&&opcode<=84)return TownFeatureProfile::AllowsClientFrame(
        TownFeatureProfile::Profile::DevelopmentTownV1,TownFeatureProfile::kClientBuild,opcode,size);
    return (opcode==kGoddessRestoreOpcode&&size==kGoddessRestoreSize)||
        (opcode==kPetBuyOpcode&&size==kPetBuySize)||(opcode==kPetSummonOpcode&&size==kPetSummonSize)||
        (opcode==kPetDismissOpcode&&size==kPetDismissSize);
}
constexpr bool AllowsServerFrame(Profile profile,std::uint32_t build,std::uint16_t opcode,std::size_t size) noexcept
{
    if(!LocalEnabled(profile,build))return false;
    using namespace TownAdvancedWire;
    if(opcode>=1001&&opcode<=1048)return size<=1024u*1024u; // existing legacy stream framing only
    if(opcode>=1100&&opcode<=1107)return TownFeatureProfile::AllowsServerFrame(
        TownFeatureProfile::Profile::DevelopmentTownV1,TownFeatureProfile::kClientBuild,opcode,size);
    return (opcode==kGoddessResultOpcode&&size==kGoddessResultSize)||
        (opcode==kPetRosterOpcode&&size>=kPetRosterHeaderSize&&size<=kPetRosterMaxSize&&
         (size-kPetRosterHeaderSize)%kPetRecordSize==0)||
        (opcode==kPetCatalogOpcode&&size>=kPetCatalogHeaderSize&&size<=kPetCatalogMaxSize)||
        (opcode==kNpcSpawnV2Opcode&&size==kNpcSpawnV2Size)||
        (opcode==kDialogOpenV2Opcode&&size==kDialogOpenV2Size)||
        (opcode==kPetResultOpcode&&size==kPetResultSize);
}
} // namespace TownAdvancedProfile
