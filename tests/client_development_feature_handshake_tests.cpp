#include "ReleaseHandshake.h"
#include <array>
#include <cstdio>
#include <limits>

namespace {
using Handshake = mmo::client::ReleaseHandshake;
using Profile = DevelopmentFeatureProfile::Profile;
using State = Handshake::State;
using Reply = Handshake::Reply;
using HelloBytes = ClientReleaseRules::HelloBytes;
using ResultBytes = ClientReleaseRules::ResultBytes;
unsigned checks = 0, failures = 0;
void Check(bool value, const char* label)
{
    ++checks;
    if (!value) { ++failures; std::printf("FAIL %s\n", label); }
}
ResultBytes RawResult(std::uint32_t protocol, std::uint32_t build, std::uint8_t code = 0)
{
    ResultBytes bytes{};
    bytes[0] = code;
    for (unsigned i = 0; i < 4; ++i) {
        bytes[i+1] = std::uint8_t(protocol >> (8*i));
        bytes[i+5] = std::uint8_t(build >> (8*i));
    }
    return bytes;
}
std::uint32_t Build(Profile profile)
{
    return profile == Profile::DevelopmentFeaturesV1 ? 3 : ClientReleaseRules::kClientBuildId;
}
void CheckBeginHello(Handshake& handshake, std::uint32_t expected)
{
    HelloBytes hello{};
    Check(handshake.Begin(100,hello),"Begin selected handshake");
    C2S_ClientHello decoded{};
    Check(ClientReleaseRules::DecodeHello(hello.data(),hello.size(),decoded) && decoded.clientBuild == expected &&
          decoded.releaseProtocolVersion == 1,"selected explicit build and protocol");
}
void CheckTupleMatrix()
{
    for (const auto profile : std::array<Profile,2>{Profile::Disabled,Profile::DevelopmentFeaturesV1}) {
        for (const auto protocol : std::array<std::uint32_t,6>{0,1,2,3,4,UINT32_MAX}) {
            for (const auto build : std::array<std::uint32_t,6>{0,1,2,3,4,UINT32_MAX}) {
                Handshake handshake(profile);
                CheckBeginHello(handshake,Build(profile));
                const auto bytes = RawResult(protocol,build);
                const auto reply = handshake.Receive(bytes.data(),bytes.size(),101);
                const bool expected = protocol == 1 && build == Build(profile);
                Check((reply == Reply::Accepted) == expected,"exact tuple acceptance, no future/legacy fallback");
                Check(handshake.CanAuthenticate() == expected && handshake.AcceptedBuild() == (expected ? build : 0),
                      "accepted build inaccessible on mismatched tuple");
                Check(handshake.Current() == (expected ? State::Accepted : State::Failed),"tuple failure state");
            }
        }
    }
}
void CheckLifecycle(Profile profile)
{
    Handshake handshake(profile);
    const auto bytes = RawResult(1,Build(profile));
    HelloBytes hello{};
    Check(handshake.Current() == State::Idle && !handshake.CanAuthenticate() && handshake.AcceptedBuild() == 0,
          "fresh handshake unaccepted");
    Check(handshake.Receive(bytes.data(),bytes.size(),0) == Reply::Invalid && handshake.Current() == State::Failed,
          "unsolicited reply fails closed");
    handshake.Reset();
    CheckBeginHello(handshake,Build(profile));
    Check(!handshake.Begin(101,hello) && hello == HelloBytes{} && handshake.Current() == State::Awaiting,
          "repeated Begin preserves awaiting state and clears caller hello");
    Check(!handshake.Expire(5099) && handshake.Receive(bytes.data(),bytes.size(),5099) == Reply::Accepted,
          "reply before deadline accepted");
    Check(!handshake.Expire(5100) && handshake.CanAuthenticate(),"Expire after acceptance preserves accepted state");
    auto acceptedCopy = handshake;
    Check(acceptedCopy.CanAuthenticate() && acceptedCopy.AcceptedBuild() == Build(profile),"accepted state copy retains profile and tuple");
    acceptedCopy.Reset();
    Check(acceptedCopy.Current() == State::Idle && acceptedCopy.AcceptedBuild() == 0,"Reset clears copied accepted state");
    CheckBeginHello(acceptedCopy,Build(profile));
    Check(handshake.Receive(bytes.data(),bytes.size(),5099) == Reply::Invalid && !handshake.CanAuthenticate() &&
          handshake.AcceptedBuild() == 0,"second reply fails and hides prior accepted build");
    handshake.Reset(); CheckBeginHello(handshake,Build(profile));
    Check(handshake.Receive(bytes.data(),bytes.size(),5100) == Reply::TimedOut,"exact deadline timed out");
    handshake.Reset(); CheckBeginHello(handshake,Build(profile));
    Check(handshake.Receive(bytes.data(),bytes.size(),99) == Reply::TimedOut,"backward clock fails closed");
    handshake.Reset(); CheckBeginHello(handshake,Build(profile));
    Check(handshake.Expire(5100) && handshake.Current() == State::Failed && !handshake.Expire(5101),
          "explicit timeout is one transition");
    handshake.Reset();
    const auto maximum = (std::numeric_limits<std::uint64_t>::max)();
    hello.fill(0xff);
    Check(!handshake.Begin(maximum-Handshake::TimeoutMs+1,hello) && hello == HelloBytes{} &&
          handshake.Current() == State::Failed,"deadline overflow rejected without hello");
    handshake.Reset();
    Check(handshake.Begin(maximum-Handshake::TimeoutMs,hello) && !handshake.Expire(maximum-1) &&
          handshake.Receive(bytes.data(),bytes.size(),maximum) == Reply::TimedOut,"maximum representable deadline");
    for (std::size_t size = 0; size < 20; ++size) {
        if (size == bytes.size()) continue;
        handshake.Reset(); CheckBeginHello(handshake,Build(profile));
        Check(handshake.Receive(bytes.data(),size,101) == Reply::Invalid && handshake.AcceptedBuild() == 0,
              "every wrong result size rejected before read");
    }
    handshake.Reset(); CheckBeginHello(handshake,Build(profile));
    Check(handshake.Receive(nullptr,bytes.size(),101) == Reply::Invalid,"null result rejected");
    handshake.Reset(); CheckBeginHello(handshake,Build(profile));
    Check(handshake.Receive(bytes.data(),(std::numeric_limits<std::size_t>::max)(),101) == Reply::Invalid,
          "maximum length rejected without read");
    for (const auto code : std::array<std::uint8_t,4>{1,2,3,255}) {
        handshake.Reset(); CheckBeginHello(handshake,Build(profile));
        const auto refusal = RawResult(4,UINT32_MAX,code);
        const auto expected = code == 1 ? Reply::UpdateRequired : code == 2 ? Reply::Malformed : Reply::Invalid;
        Check(handshake.Receive(refusal.data(),refusal.size(),101) == expected && !handshake.CanAuthenticate() &&
              handshake.AcceptedBuild() == 0,"existing refusal classifications preserved");
        Check(handshake.Current() == (code <= 2 ? State::Rejected : State::Failed),"existing refusal states preserved");
    }
}
}

int main()
{
    HelloBytes hello{};
    Handshake development(Profile::DevelopmentFeaturesV1);
    constexpr HelloBytes golden{0x4d,0x4d,0x4f,0x31,1,0,0,0,3,0,0,0};
    Check(development.Begin(0,hello) && hello == golden,"literal Hello3 LE golden");
    const ResultBytes good{0,1,0,0,0,3,0,0,0};
    Check(development.Receive(good.data(),good.size(),1) == Reply::Accepted && development.AcceptedBuild() == 3,
          "literal accepted result3 golden");
    Handshake defaultHandshake;
    CheckBeginHello(defaultHandshake,ClientReleaseRules::kClientBuildId);
    const auto legacy = RawResult(ClientReleaseRules::kReleaseProtocolVersion,ClientReleaseRules::kClientBuildId);
    Check(defaultHandshake.Receive(legacy.data(),legacy.size(),101) == Reply::Accepted,
          "default constructor follows published identity");
    development.Reset(); CheckBeginHello(development,3);
    Handshake assigned;
    assigned = development;
    Check(assigned.Receive(good.data(),good.size(),101) == Reply::Accepted && assigned.AcceptedBuild() == 3,
          "assignment copies awaiting profile and timestamps");
    assigned.Reset(); CheckBeginHello(assigned,3);
    for (unsigned value = 2; value < 256; ++value) {
        Handshake unknown(static_cast<Profile>(value));
        hello.fill(0xff);
        Check(!unknown.Begin(0,hello) && hello == HelloBytes{} && unknown.Current() == State::Failed &&
              !unknown.CanAuthenticate() && unknown.AcceptedBuild() == 0,"unknown profile has no fallback");
        unknown.Reset();
        Check(!unknown.Begin(1,hello) && unknown.Current() == State::Failed,"Reset preserves unsupported profile");
    }
    CheckTupleMatrix();
    CheckLifecycle(Profile::Disabled);
    CheckLifecycle(Profile::DevelopmentFeaturesV1);
    std::printf("client_development_feature_handshake_tests: %u checks, %u failures\n",checks,failures);
    return failures ? 1 : 0;
}
