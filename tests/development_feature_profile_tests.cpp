#include "DevelopmentFeatureProfile.h"
#include <array>
#include <cstdio>
#include <limits>

namespace {
namespace p = DevelopmentFeatureProfile;
using Profile = p::Profile;
unsigned checks = 0, failures = 0;
void Check(bool value, const char* label)
{
    ++checks;
    if (!value) { ++failures; std::printf("FAIL %s\n", label); }
}
constexpr bool RefClient(bool enabled, std::uint16_t opcode, std::size_t size)
{ return enabled && ((opcode == 55 && size == 5) || (opcode == 59 && size == 12)); }
constexpr bool RefServer(bool enabled, std::uint16_t opcode, std::size_t size)
{ return enabled && opcode == 1060 && size == 12; }
}

static_assert(!p::LocalEnabled(Profile::Disabled,3), "default enum does not opt in");
static_assert(!p::LocalEnabled(Profile::DevelopmentFeaturesV1,2), "existing Build2 unaffected");
static_assert(p::SessionAccepted(Profile::DevelopmentFeaturesV1,3,1,3), "exact immutable tuple");
static_assert(p::AllowsClientFrame(Profile::DevelopmentFeaturesV1,3,55,5), "cap55 exact syntax");
static_assert(!p::AllowsServerFrame(Profile::DevelopmentFeaturesV1,3,1065,20), "no dungeon allowance");

int main()
{
    Check(p::kClientBuild == 3 && p::kReleaseProtocolVersion == 1,"frozen identity constants");
    const std::array<std::uint32_t,8> builds{0,1,2,3,4,5,UINT32_MAX-1,UINT32_MAX};
    const std::array<std::uint32_t,5> protocols{0,1,2,3,UINT32_MAX};
    const std::array<Profile,4> profiles{Profile::Disabled,Profile::DevelopmentFeaturesV1,
        static_cast<Profile>(2),static_cast<Profile>(255)};
    for (const auto profile : profiles) {
        for (const auto local : builds) {
            const bool enabled = profile == Profile::DevelopmentFeaturesV1 && local == 3;
            Check(p::LocalEnabled(profile,local) == enabled,"only named local profile and exact Build3");
            for (const auto protocol : protocols)
                for (const auto accepted : builds)
                    Check(p::SessionAccepted(profile,local,protocol,accepted) ==
                        (enabled && protocol == 1 && accepted == 3),"session exact tuple, no config/claimed build inference");
            for (std::uint16_t opcode = 55; opcode <= 64; ++opcode) {
                for (std::size_t size = 0; size <= 32; ++size) {
                    Check(p::AllowsClientFrame(profile,local,opcode,size) == RefClient(enabled,opcode,size),
                          "bounded client opcode/size allowlist including party and dungeon rejection");
                    Check(!p::AllowsServerFrame(profile,local,opcode,size),"client opcode never server allowance");
                }
            }
            for (std::uint16_t opcode = 1053; opcode <= 1070; ++opcode) {
                for (std::size_t size = 0; size <= 32; ++size) {
                    Check(p::AllowsServerFrame(profile,local,opcode,size) == RefServer(enabled,opcode,size),
                          "bounded server allowlist without contiguous ceiling");
                    Check(!p::AllowsClientFrame(profile,local,opcode,size),"server opcode never client allowance");
                }
            }
            for (const auto opcode : std::array<std::uint16_t,8>{0,1,44,54,65,1001,1071,UINT16_MAX}) {
                Check(!p::AllowsClientFrame(profile,local,opcode,5) && !p::AllowsClientFrame(profile,local,opcode,12),
                      "unrelated client opcode cannot gain syntax allowance");
                Check(!p::AllowsServerFrame(profile,local,opcode,12),"unrelated server opcode cannot gain allowance");
            }
            for (const auto size : std::array<std::size_t,3>{33,212,(std::numeric_limits<std::size_t>::max)()}) {
                Check(!p::AllowsClientFrame(profile,local,55,size) && !p::AllowsClientFrame(profile,local,59,size) &&
                      !p::AllowsServerFrame(profile,local,1060,size),"large or overflow body lengths never allowed");
            }
        }
    }
    for (unsigned raw = 0; raw < 256; ++raw) {
        const auto profile = static_cast<Profile>(raw);
        Check(p::LocalEnabled(profile,3) == (raw == 1),"every profile byte has one explicit enabled value");
        Check(p::SessionAccepted(profile,3,1,3) == (raw == 1),"unknown profile cannot satisfy session tuple");
    }
    // No body pointer exists in these scalar APIs: authorization/payload decode
    // happens in the integrating caller and is deliberately not inferred here.
    std::printf("development_feature_profile_tests: %u checks, %u failures\n",checks,failures);
    return failures ? 1 : 0;
}
