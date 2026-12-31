#pragma once
#include "ClientReleaseRules.h"
#include "DevelopmentFeatureProfile.h"
#include "TownFeatureProfile.h"
#include "TownAdvancedProfile.h"
#include "EdinburghOutskirtsProfile.h"
#include <cstddef>
#include <cstdint>
#include <limits>

namespace mmo::client {
// Connection-local state only. This gate never authenticates an account itself.
class ReleaseHandshake {
public:
    enum class State { Idle, Awaiting, Accepted, Rejected, Failed };
    enum class Reply { Accepted, UpdateRequired, Malformed, Invalid, TimedOut };
    static constexpr uint64_t TimeoutMs = 5000;

    ReleaseHandshake() = default;
    explicit ReleaseHandshake(DevelopmentFeatureProfile::Profile profile) : profile_(profile) {}
    explicit ReleaseHandshake(TownFeatureProfile::Profile profile) : townProfile_(profile) {}

    explicit ReleaseHandshake(TownAdvancedProfile::Profile profile) : advancedTownProfile_(profile) {}

    explicit ReleaseHandshake(EdinburghOutskirtsProfile::Profile profile)
        : advancedTownProfile_(profile==EdinburghOutskirtsProfile::Profile::DevelopmentEdinburghV1 ?
            TownAdvancedProfile::Profile::DevelopmentTownV2 : TownAdvancedProfile::Profile::Disabled),outskirtsProfile_(profile) {}

    void Reset() { state_=State::Idle; started_=deadline_=0; acceptedBuild_=0; }
    bool Begin(uint64_t now,ClientReleaseRules::HelloBytes& bytes)
    {
        bytes={};
        if (state_!=State::Idle) return false;
        const bool development = profile_==DevelopmentFeatureProfile::Profile::DevelopmentFeaturesV1;
        const bool town = townProfile_==TownFeatureProfile::Profile::DevelopmentTownV1;
        const bool advancedTown = advancedTownProfile_==TownAdvancedProfile::Profile::DevelopmentTownV2;
        if ((!development && profile_!=DevelopmentFeatureProfile::Profile::Disabled) ||
            (!town && townProfile_!=TownFeatureProfile::Profile::Disabled) ||
            (!advancedTown && advancedTownProfile_!=TownAdvancedProfile::Profile::Disabled) ||
            (unsigned(development)+unsigned(town)+unsigned(advancedTown)>1) || now>(std::numeric_limits<uint64_t>::max)()-TimeoutMs) {
            state_=State::Failed; return false;
        }
        if (outskirtsProfile_ != EdinburghOutskirtsProfile::Profile::Disabled &&
            !EdinburghOutskirtsProfile::LocalEnabled(outskirtsProfile_,EdinburghOutskirtsProfile::kClientBuild)) {
            state_=State::Failed; return false;
        }
        auto hello=ClientReleaseRules::Hello(outskirtsProfile_ != EdinburghOutskirtsProfile::Profile::Disabled ? EdinburghOutskirtsProfile::kClientBuild :
            advancedTown ? TownAdvancedProfile::kClientBuild : town ? TownFeatureProfile::kClientBuild :
            development ? DevelopmentFeatureProfile::kClientBuild : ClientReleaseRules::kClientBuildId);
        if (advancedTown) hello.releaseProtocolVersion=TownAdvancedProfile::kReleaseProtocolVersion;
        else if (town) hello.releaseProtocolVersion=TownFeatureProfile::kReleaseProtocolVersion;
        else if (development) hello.releaseProtocolVersion=DevelopmentFeatureProfile::kReleaseProtocolVersion;
        if (!ClientReleaseRules::EncodeHello(hello,bytes)) {
            state_=State::Failed; return false;
        }
        started_=now; deadline_=now+TimeoutMs; state_=State::Awaiting; return true;
    }
    bool Expire(uint64_t now)
    {
        if (state_!=State::Awaiting || (now>=started_ && now<deadline_)) return false;
        state_=State::Failed; return true;
    }
    Reply Receive(const void* bytes,std::size_t size,uint64_t now)
    {
        if (state_!=State::Awaiting) { state_=State::Failed; return Reply::Invalid; }
        if (Expire(now)) return Reply::TimedOut;
        S2C_HelloResult result{};
        if (!ClientReleaseRules::DecodeResult(bytes,size,result)) { state_=State::Failed; return Reply::Invalid; }
        if (result.result==uint8_t(ClientHelloResultCode::UpdateRequired)) { state_=State::Rejected; return Reply::UpdateRequired; }
        if (result.result==uint8_t(ClientHelloResultCode::Malformed)) { state_=State::Rejected; return Reply::Malformed; }
        const bool development = profile_==DevelopmentFeatureProfile::Profile::DevelopmentFeaturesV1;
        const bool town = townProfile_==TownFeatureProfile::Profile::DevelopmentTownV1;
        const bool advancedTown = advancedTownProfile_==TownAdvancedProfile::Profile::DevelopmentTownV2;
        const bool matched = outskirtsProfile_ != EdinburghOutskirtsProfile::Profile::Disabled ?
            EdinburghOutskirtsProfile::SessionAccepted(outskirtsProfile_,EdinburghOutskirtsProfile::kClientBuild,
                result.serverReleaseProtocolVersion,result.requiredClientBuild) :
            advancedTown ? TownAdvancedProfile::SessionAccepted(advancedTownProfile_,
            TownAdvancedProfile::kClientBuild,result.serverReleaseProtocolVersion,result.requiredClientBuild) : town ? TownFeatureProfile::SessionAccepted(townProfile_,
            TownFeatureProfile::kClientBuild,result.serverReleaseProtocolVersion,result.requiredClientBuild) :
            development ? DevelopmentFeatureProfile::SessionAccepted(profile_,
            DevelopmentFeatureProfile::kClientBuild,result.serverReleaseProtocolVersion,result.requiredClientBuild) :
            (profile_==DevelopmentFeatureProfile::Profile::Disabled &&
             townProfile_==TownFeatureProfile::Profile::Disabled &&
             advancedTownProfile_==TownAdvancedProfile::Profile::Disabled && result.serverReleaseProtocolVersion==ClientReleaseRules::kReleaseProtocolVersion &&
             result.requiredClientBuild==ClientReleaseRules::kClientBuildId);
        if (!matched) {
            state_=State::Failed; return Reply::Invalid;
        }
        acceptedBuild_=result.requiredClientBuild; state_=State::Accepted; return Reply::Accepted;
    }
    bool CanAuthenticate() const { return state_==State::Accepted; }
    uint32_t AcceptedBuild() const { return CanAuthenticate() ? acceptedBuild_ : 0; }
    State Current() const { return state_; }
private:
    DevelopmentFeatureProfile::Profile profile_=DevelopmentFeatureProfile::Profile::Disabled;
    TownFeatureProfile::Profile townProfile_=TownFeatureProfile::Profile::Disabled;
    TownAdvancedProfile::Profile advancedTownProfile_=TownAdvancedProfile::Profile::Disabled;
    EdinburghOutskirtsProfile::Profile outskirtsProfile_=EdinburghOutskirtsProfile::Profile::Disabled;
    State state_=State::Idle;
    uint64_t started_=0,deadline_=0;
    uint32_t acceptedBuild_=0;
};
} // namespace mmo::client
