#include "ReleaseHandshake.h"
#include "PacketStream.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>

namespace {
using Gate = mmo::client::ReleaseHandshake;
using State = Gate::State;
using Reply = Gate::Reply;
constexpr auto Outskirts = EdinburghOutskirtsProfile::Profile::DevelopmentEdinburghV1;
constexpr auto Advanced = TownAdvancedProfile::Profile::DevelopmentTownV2;
std::uint64_t checks = 0;
#define CHECK(condition) do { ++checks; if (!(condition)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #condition); std::exit(1); } } while (false)
ClientReleaseRules::ResultBytes Result(std::uint8_t code = 0, std::uint32_t protocol = 1, std::uint32_t build = 7)
{
    ClientReleaseRules::ResultBytes bytes{};
    CHECK(ClientReleaseRules::EncodeResult(S2C_HelloResult{code,protocol,build},bytes));
    return bytes;
}
C2S_ClientHello Begin(Gate& gate, std::uint64_t now = 1000)
{
    ClientReleaseRules::HelloBytes bytes{};
    CHECK(gate.Begin(now,bytes));
    C2S_ClientHello hello{};
    CHECK(ClientReleaseRules::DecodeHello(bytes.data(),bytes.size(),hello));
    CHECK(hello.magic == ClientReleaseRules::kHelloMagic && hello.releaseProtocolVersion == 1);
    CHECK(gate.Current() == State::Awaiting && !gate.CanAuthenticate() && gate.AcceptedBuild() == 0);
    return hello;
}
void ExactAndDisabledIdentity()
{
    Gate gate(Outskirts);
    CHECK(gate.Current() == State::Idle && !gate.CanAuthenticate());
    CHECK(Begin(gate).clientBuild == 7);
    const auto exact = Result();
    CHECK(gate.Receive(exact.data(),exact.size(),1001) == Reply::Accepted);
    CHECK(gate.Current() == State::Accepted && gate.CanAuthenticate() && gate.AcceptedBuild() == 7);
    CHECK(!gate.Expire(100000));
    ClientReleaseRules::HelloBytes refusedBegin{};
    CHECK(!gate.Begin(1002,refusedBegin) && gate.CanAuthenticate());
    gate.Reset();
    CHECK(gate.Current() == State::Idle && !gate.CanAuthenticate() && gate.AcceptedBuild() == 0);
    CHECK(Begin(gate,2000).clientBuild == 7);
    CHECK(gate.Receive(exact.data(),exact.size(),2001) == Reply::Accepted);
    CHECK(gate.Receive(exact.data(),exact.size(),2002) == Reply::Invalid && !gate.CanAuthenticate());

    Gate disabled(EdinburghOutskirtsProfile::Profile::Disabled);
    CHECK(Begin(disabled).clientBuild == ClientReleaseRules::kClientBuildId);
    const auto ordinary = Result(0,1,ClientReleaseRules::kClientBuildId);
    CHECK(disabled.Receive(ordinary.data(),ordinary.size(),1001) == Reply::Accepted);
    CHECK(disabled.AcceptedBuild() == ClientReleaseRules::kClientBuildId);
    Gate plain;
    CHECK(Begin(plain).clientBuild == ClientReleaseRules::kClientBuildId);
    Gate town(TownFeatureProfile::Profile::DevelopmentTownV1);
    CHECK(Begin(town).clientBuild == 5);
    Gate advanced(Advanced);
    CHECK(Begin(advanced).clientBuild == 6);
    Gate invalid(static_cast<EdinburghOutskirtsProfile::Profile>(255));
    ClientReleaseRules::HelloBytes bytes{}; bytes.fill(255);
    CHECK(!invalid.Begin(0,bytes) && invalid.Current() == State::Failed && !invalid.CanAuthenticate());
    for (const auto byte : bytes) CHECK(byte == 0);
}
void RefusalsNeverAuthenticate()
{
    for (const auto build : {2u,5u,6u,8u}) {
        Gate gate(Outskirts); CHECK(Begin(gate).clientBuild == 7);
        const auto old = Result(0,1,build);
        CHECK(gate.Receive(old.data(),old.size(),1001) == Reply::Invalid);
        CHECK(gate.Current() == State::Failed && !gate.CanAuthenticate() && gate.AcceptedBuild() == 0);
    }
    for (const auto protocol : {2u,3u}) {
        Gate gate(Outskirts); Begin(gate);
        const auto wrong = Result(0,protocol,7);
        CHECK(gate.Receive(wrong.data(),wrong.size(),1001) == Reply::Invalid && !gate.CanAuthenticate());
    }
    for (const auto code : {ClientHelloResultCode::UpdateRequired,ClientHelloResultCode::Malformed}) {
        Gate gate(Outskirts); Begin(gate);
        const auto refusal = Result(std::uint8_t(code),1,8);
        CHECK(gate.Receive(refusal.data(),refusal.size(),1001) ==
            (code == ClientHelloResultCode::UpdateRequired ? Reply::UpdateRequired : Reply::Malformed));
        CHECK(gate.Current() == State::Rejected && !gate.CanAuthenticate() && gate.AcceptedBuild() == 0);
    }
    Gate shortReply(Outskirts); Begin(shortReply); const auto exact = Result();
    CHECK(shortReply.Receive(exact.data(),exact.size()-1,1001) == Reply::Invalid && !shortReply.CanAuthenticate());
    Gate unknownCode(Outskirts); Begin(unknownCode); auto invalid = exact; invalid[0] = 3;
    CHECK(unknownCode.Receive(invalid.data(),invalid.size(),1001) == Reply::Invalid && !unknownCode.CanAuthenticate());
    Gate zeroProtocol(Outskirts); Begin(zeroProtocol); invalid = exact;
    for (unsigned i = 1; i < 5; ++i) invalid[i] = 0;
    CHECK(zeroProtocol.Receive(invalid.data(),invalid.size(),1001) == Reply::Invalid && !zeroProtocol.CanAuthenticate());
}
void DeadlinesAndReset()
{
    const auto exact = Result();
    Gate timeout(Outskirts); Begin(timeout);
    CHECK(!timeout.Expire(1000 + Gate::TimeoutMs - 1));
    CHECK(timeout.Expire(1000 + Gate::TimeoutMs) && timeout.Current() == State::Failed && !timeout.CanAuthenticate());
    CHECK(!timeout.Expire(1000 + Gate::TimeoutMs + 1));
    timeout.Reset(); CHECK(Begin(timeout,500).clientBuild == 7);
    CHECK(timeout.Receive(exact.data(),exact.size(),500 + Gate::TimeoutMs) == Reply::TimedOut && !timeout.CanAuthenticate());
    Gate rollback(Outskirts); Begin(rollback);
    CHECK(rollback.Receive(exact.data(),exact.size(),999) == Reply::TimedOut && !rollback.CanAuthenticate());
    Gate reset(Outskirts); Begin(reset); reset.Reset();
    CHECK(reset.Receive(exact.data(),exact.size(),1001) == Reply::Invalid && !reset.CanAuthenticate());
    Gate maximum(Outskirts); ClientReleaseRules::HelloBytes bytes{};
    const auto max = (std::numeric_limits<std::uint64_t>::max)();
    CHECK(!maximum.Begin(max - Gate::TimeoutMs + 1,bytes) && maximum.Current() == State::Failed);
    maximum.Reset(); CHECK(Begin(maximum,max - Gate::TimeoutMs).clientBuild == 7);
    CHECK(!maximum.Expire(max - 1));
    CHECK(maximum.Receive(exact.data(),exact.size(),max - 1) == Reply::Accepted && maximum.AcceptedBuild() == 7);
}
void ActualFrameAdapter()
{
    Gate gate(Outskirts); ClientReleaseRules::HelloBytes hello{};
    CHECK(gate.Begin(0,hello));
    const std::array<std::uint8_t,12> golden{{0x4d,0x4d,0x4f,0x31,1,0,0,0,7,0,0,0}};
    CHECK(hello == golden);
    // The real WireClient adapter intentionally selects reviewed V2 body ABI6,
    // while retaining the independent exact1/7 Hello bytes on the wire.
    const auto frame = mmo::client::EncodeClientFrame(PacketType::C2S_ClientHello,
        reinterpret_cast<const char*>(hello.data()),hello.size(),Advanced,6);
    CHECK(frame && frame->size() == sizeof(PacketHeader) + hello.size());
    PacketHeader header{}; std::memcpy(&header,frame->data(),sizeof header);
    CHECK(header.type == PacketType::C2S_ClientHello && header.size == hello.size());
    CHECK(std::memcmp(frame->data()+sizeof header,hello.data(),hello.size()) == 0);
    C2S_ClientHello preserved{};
    CHECK(ClientReleaseRules::DecodeHello(frame->data()+sizeof header,header.size,preserved));
    CHECK(preserved.clientBuild == 7 && preserved.releaseProtocolVersion == 1);
    CHECK(!mmo::client::EncodeClientFrame(PacketType::C2S_ClientHello,
        reinterpret_cast<const char*>(hello.data()),hello.size(),Advanced,7));
    TownAdvancedWire::GoddessRestore request{0x200000001ull,1011,77};
    TownAdvancedWire::GoddessRestoreBody body{};
    CHECK(TownAdvancedWire::Encode(request,body));
    const auto requestType = static_cast<PacketType>(TownAdvancedWire::kGoddessRestoreOpcode);
    const auto town = mmo::client::EncodeClientFrame(requestType,
        reinterpret_cast<const char*>(body.data()),body.size(),Advanced,6);
    CHECK(town && town->size() == sizeof(PacketHeader) + body.size());
    std::memcpy(&header,town->data(),sizeof header);
    CHECK(header.type == requestType && header.size == TownAdvancedWire::kGoddessRestoreSize);
    CHECK(std::memcmp(town->data()+sizeof header,body.data(),body.size()) == 0);
    TownAdvancedWire::GoddessRestore decoded{};
    CHECK(TownAdvancedWire::Decode(town->data()+sizeof header,header.size,decoded));
    CHECK(decoded.requestId == request.requestId && decoded.npcId == 1011 && decoded.contextId == 77);
    body[0] = 1;
    CHECK(!mmo::client::EncodeClientFrame(requestType,reinterpret_cast<const char*>(body.data()),body.size(),Advanced,6));
    ServerProbeWire::Bytes pong{}; CHECK(ServerProbeWire::EncodePong({1,1},pong));
    CHECK(!mmo::client::EncodeClientFrame(static_cast<PacketType>(ServerProbeWire::kPongOpcode),
        reinterpret_cast<const char*>(pong.data()),pong.size(),Advanced,6));
    TownServicesWire::CapabilitiesBody caps{};
    CHECK(TownServicesWire::Encode(TownServicesWire::Capabilities{TownServicesWire::NpcFeature},caps));
    CHECK(!mmo::client::EncodeClientFrame(static_cast<PacketType>(TownServicesWire::kCapabilitiesOpcode),
        reinterpret_cast<const char*>(caps.data()),caps.size(),Advanced,6));
}
}
int main()
{
    ExactAndDisabledIdentity(); RefusalsNeverAuthenticate(); DeadlinesAndReset(); ActualFrameAdapter();
    std::printf("PASS Edinburgh outskirts actual handshake: %llu checks; defaultBuild=%u\n",
        static_cast<unsigned long long>(checks),unsigned(ClientReleaseRules::kClientBuildId));
}
