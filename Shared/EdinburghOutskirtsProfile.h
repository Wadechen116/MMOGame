#pragma once
#include "TownAdvancedProfile.h"
#include <cstddef>
#include <cstdint>

// Explicit expanded-world identity. Reuses the reviewed Town V1/V2 body
// layouts; it does not grant NPC services, combat, rewards or item ownership.
namespace EdinburghOutskirtsProfile {
enum class Profile : std::uint8_t { Disabled=0, DevelopmentEdinburghV1=1 };
inline constexpr std::uint32_t kReleaseProtocolVersion=1, kClientBuild=7;
constexpr bool LocalEnabled(Profile profile,std::uint32_t build) noexcept
{ return profile==Profile::DevelopmentEdinburghV1 && build==kClientBuild; }
constexpr bool SessionAccepted(Profile profile,std::uint32_t localBuild,
                               std::uint32_t protocol,std::uint32_t build) noexcept
{ return LocalEnabled(profile,localBuild) && protocol==kReleaseProtocolVersion && build==kClientBuild; }
constexpr bool AllowsClientFrame(Profile profile,std::uint32_t build,std::uint16_t opcode,std::size_t size) noexcept
{ return LocalEnabled(profile,build) && TownAdvancedProfile::AllowsClientFrame(
    TownAdvancedProfile::Profile::DevelopmentTownV2,TownAdvancedProfile::kClientBuild,opcode,size); }
constexpr bool AllowsServerFrame(Profile profile,std::uint32_t build,std::uint16_t opcode,std::size_t size) noexcept
{ return LocalEnabled(profile,build) && TownAdvancedProfile::AllowsServerFrame(
    TownAdvancedProfile::Profile::DevelopmentTownV2,TownAdvancedProfile::kClientBuild,opcode,size); }
} // namespace EdinburghOutskirtsProfile
