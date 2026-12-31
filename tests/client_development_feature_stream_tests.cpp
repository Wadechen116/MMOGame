#include "PacketStream.h"

#include <array>
#include <cstdio>
#include <limits>
#include <utility>

namespace {
using mmo::client::PacketStream;
using mmo::client::ServerFrame;
using mmo::client::EncodeClientFrame;
using Profile = DevelopmentFeatureProfile::Profile;
using Result = PacketStream::Result;
constexpr Profile Active = Profile::DevelopmentFeaturesV1;
constexpr Profile Disabled = Profile::Disabled;
int checks = 0, failures = 0;
void Check(bool value, const char* label)
{
    ++checks;
    if (!value) { ++failures; std::printf("FAIL %s\n", label); }
}
std::vector<char> Header(std::uint16_t opcode, std::uint32_t size)
{
    const PacketHeader header{static_cast<PacketType>(opcode), size};
    std::vector<char> bytes(sizeof header);
    std::memcpy(bytes.data(), &header, sizeof header);
    return bytes;
}
std::vector<char> Frame(std::uint16_t opcode, std::size_t size)
{
    auto bytes = Header(opcode, static_cast<std::uint32_t>(size));
    for (std::size_t i = 0; i < size; ++i) bytes.push_back(static_cast<char>(i + 1));
    return bytes;
}
void Ready(PacketStream& stream, const std::vector<char>& bytes)
{
    Check(stream.Append(bytes.data(), bytes.size()), "valid append");
    ServerFrame result;
    Check(stream.Next(result) == Result::Ready, "valid complete frame");
    PacketHeader expected{}; std::memcpy(&expected, bytes.data(), sizeof expected);
    Check(static_cast<std::uint16_t>(result.type) == static_cast<std::uint16_t>(expected.type) &&
          result.payload == std::vector<char>(bytes.begin()+sizeof expected, bytes.end()), "exact frame contents");
    Check(stream.Next(result) == Result::Pending && !stream.Failed(), "consumed frame leaves clean stream");
}
void TestAllowlists()
{
    const std::array<std::uint32_t, 7> builds{0,1,2,3,4,UINT32_MAX-1,UINT32_MAX};
    const std::array<Profile, 3> profiles{Disabled,Active,static_cast<Profile>(255)};
    for (auto build : builds) for (auto profile : profiles)
        for (unsigned type = 0; type <= 65535; ++type) {
            // Independent old behavior: only exact build2 extends to1052.
            // Active exact build3 explicitly includes that reviewed baseline.
            const bool active = build == 3 && profile == Active;
            const unsigned ceiling = build == 2 || active ? 1052 : 1048;
            const bool allowed = (type >= 1001 && type <= ceiling) || (active && type == 1060);
            const auto bytes = Header(static_cast<std::uint16_t>(type), type == 1060 ? 12 : 0);
            PacketStream stream(build, profile);
            Check(stream.Append(bytes.data(), bytes.size()) == allowed, "exact profile/opcode matrix");
            Check(stream.Failed() != allowed, "unknown opcode is sticky invalid");
            if (!allowed) Check(stream.BufferedBytes() == 0, "unknown header rejected before body retention");
        }
    for (auto build : builds) {
        PacketStream implicit(build), explicitDisabled(build, Disabled);
        for (unsigned type : {1048u,1049u,1052u,1053u,1060u}) {
            implicit.Clear(); explicitDisabled.Clear();
            const auto bytes = Header(static_cast<std::uint16_t>(type), 12);
            Check(implicit.Append(bytes.data(),bytes.size()) == explicitDisabled.Append(bytes.data(),bytes.size()),
                  "existing constructor defaults disabled for every build");
        }
    }
    PacketStream defaults;
    const auto ping = Header(1060, 12);
    Check(!defaults.Append(ping.data(), ping.size()), "production default rejects development ping");
}
void TestEarlyLengths()
{
    for (std::uint32_t size : {0u,1u,5u,11u,13u,1024u,static_cast<std::uint32_t>(PacketStream::MaxBody),
                               static_cast<std::uint32_t>(PacketStream::MaxBody+1),UINT32_MAX}) {
        const auto bytes = Header(1060, size);
        for (std::size_t split = 0; split < sizeof(PacketHeader); ++split) {
            PacketStream stream(3, Active); ServerFrame result;
            Check(stream.Append(bytes.data(), split), "partial ping header accepted");
            Check(stream.Next(result) == Result::Pending, "partial header pending");
            Check(!stream.Append(bytes.data()+split, bytes.size()-split) && stream.Failed() &&
                  stream.BufferedBytes() == 0, "wrong ping size rejected at header boundary before body");
            Check(stream.Next(result) == Result::Invalid, "invalid header sticky");
            stream.Clear(); Ready(stream, Frame(1060,12));
        }
    }
    PacketStream stream(3, Active);
    const auto correctHeader = Header(1060, 12);
    Check(stream.Append(correctHeader.data(), correctHeader.size()) && stream.BufferedBytes() == sizeof(PacketHeader),
          "correct ping header accepted before payload validation");
    ServerFrame result;
    Check(stream.Next(result) == Result::Pending, "ping body required");
    const std::array<char,12> zeroBody{};
    Check(stream.Append(zeroBody.data(),zeroBody.size()) && stream.Next(result) == Result::Ready,
          "framing does not claim nonce/session authorization");
    // Coalesced second bad header must be rejected while no second body exists.
    auto batch = Frame(1001,7); const auto wrong = Header(1060,UINT32_MAX);
    batch.insert(batch.end(),wrong.begin(),wrong.end());
    Check(!stream.Append(batch.data(),batch.size()) && stream.BufferedBytes() == 0,
          "coalesced wrong ping header rejected before any queued frame delivery");
    for (std::uint16_t type : {std::uint16_t(1001),std::uint16_t(1049),std::uint16_t(1052)}) {
        PacketStream baseline(3, Active);
        const auto tooLarge = Header(type,static_cast<std::uint32_t>(PacketStream::MaxBody+1));
        Check(!baseline.Append(tooLarge.data(),tooLarge.size()), "baseline body resource ceiling unchanged");
    }
}
void TestSplitsAndCopies()
{
    const auto ping = Frame(1060,12);
    for (std::size_t split = 0; split <= ping.size(); ++split) {
        PacketStream original(3,Active);
        Check(original.Append(ping.data(),split), "copy fixture partial append");
        PacketStream copied(original);
        PacketStream assigned(1,Disabled); assigned = original;
        PacketStream moved(std::move(copied));
        PacketStream moveAssigned(1,Disabled); moveAssigned = std::move(assigned);
        for (auto* stream : {&original,&moved,&moveAssigned}) {
            Check(stream->Append(ping.data()+split,ping.size()-split), "profile and split offsets survive copies/moves");
            ServerFrame result;
            Check(stream->Next(result) == Result::Ready && result.type == static_cast<PacketType>(1060) &&
                  result.payload.size() == 12, "copied active profile delivers ping");
            Ready(*stream,ping);
        }
    }
    PacketStream active(3,Active), disabled(3,Disabled);
    active = disabled;
    Check(!active.Append(ping.data(),ping.size()), "copy assignment replaces active profile with disabled");
    active.Clear(); active = std::move(disabled);
    Check(!active.Append(ping.data(),ping.size()), "move assignment replaces active profile with disabled");
    std::vector<char> batch;
    const auto baseline = Frame(1052,9);
    for (unsigned i = 0; i < 32; ++i) {
        const auto& frame = i % 2 ? ping : baseline;
        batch.insert(batch.end(),frame.begin(),frame.end());
    }
    for (std::size_t chunk = 1; chunk <= 19; ++chunk) {
        PacketStream stream(3,Active);
        for (std::size_t at = 0; at < batch.size();) {
            const auto count = (std::min)(chunk,batch.size()-at);
            Check(stream.Append(batch.data()+at,count), "chunked coalesced baseline and ping");
            at += count;
        }
        ServerFrame result;
        for (unsigned i = 0; i < 32; ++i)
            Check(stream.Next(result) == Result::Ready && static_cast<std::uint16_t>(result.type) == (i % 2 ? 1060 : 1052),
                  "coalesced FIFO exact opcode");
        Check(stream.Next(result) == Result::Pending && stream.BufferedBytes() == 0, "coalesced completely drained");
    }
}
void TestOutgoing()
{
    ClientFeatureCapabilities::Body caps{};
    Check(ClientFeatureCapabilities::Encode({3},caps), "cap fixture");
    ServerProbeWire::Bytes pong{};
    Check(ServerProbeWire::EncodePong({1,UINT32_MAX},pong), "pong fixture");
    const auto* capData = reinterpret_cast<const char*>(caps.data());
    const auto* pongData = reinterpret_cast<const char*>(pong.data());
    const auto capType = static_cast<PacketType>(55), pongType = static_cast<PacketType>(59);
    for (auto build : {0u,1u,2u,3u,4u,UINT32_MAX}) for (auto profile : {Disabled,Active,static_cast<Profile>(255)}) {
        const bool allowed = build == 3 && profile == Active;
        Check(bool(EncodeClientFrame(capType,capData,caps.size(),profile,build)) == allowed, "cap only exact local optin3");
        Check(bool(EncodeClientFrame(pongType,pongData,pong.size(),profile,build)) == allowed, "pong only exact local optin3");
    }
    Check(!EncodeClientFrame(capType,capData,caps.size()), "legacy outgoing overload does not activate55");
    Check(!EncodeClientFrame(pongType,pongData,pong.size()), "legacy outgoing overload does not activate59");
    for (auto kind : {capType,pongType}) {
        const auto* data = kind == capType ? capData : pongData;
        const auto expected = kind == capType ? caps.size() : pong.size();
        const auto encoded = EncodeClientFrame(kind,data,expected,Active,3);
        Check(encoded && encoded->size() == sizeof(PacketHeader)+expected, "outgoing frame exact total");
        if (encoded) {
            PacketHeader header{}; std::memcpy(&header,encoded->data(),sizeof header);
            Check(header.type == kind && header.size == expected &&
                  std::memcmp(encoded->data()+sizeof header,data,expected) == 0, "outgoing exact type/body bytes");
        }
        for (std::size_t size = 0; size < 30; ++size)
            if (size != expected) Check(!EncodeClientFrame(kind,data,size,Active,3), "extra outgoing exact size before decode");
        Check(!EncodeClientFrame(kind,nullptr,expected,Active,3), "null extra outgoing refused");
        Check(!EncodeClientFrame(kind,data,(std::numeric_limits<std::size_t>::max)(),Active,3), "huge extra outgoing refused");
    }
    for (unsigned version = 0; version < 256; ++version) {
        if (version == 1) continue;
        auto bad = caps; bad[0] = static_cast<std::uint8_t>(version);
        Check(!EncodeClientFrame(capType,reinterpret_cast<const char*>(bad.data()),bad.size(),Active,3), "unknown cap version rejected");
    }
    for (unsigned bit = 2; bit < 32; ++bit) {
        ClientFeatureCapabilities::Body bad{}; bad[0] = 1;
        bad[1+bit/8] = static_cast<std::uint8_t>(1u << (bit%8));
        Check(!EncodeClientFrame(capType,reinterpret_cast<const char*>(bad.data()),bad.size(),Active,3), "unknown cap bit rejected");
    }
    for (unsigned mask = 0; mask <= 3; ++mask) {
        ClientFeatureCapabilities::Body body{1,static_cast<std::uint8_t>(mask),0,0,0};
        Check(bool(EncodeClientFrame(capType,reinterpret_cast<const char*>(body.data()),body.size(),Active,3)),
              "all reviewed mask3 combinations accepted");
    }
    auto zeroNonce = pong; std::fill_n(zeroNonce.begin(),8,std::uint8_t(0));
    Check(!EncodeClientFrame(pongType,reinterpret_cast<const char*>(zeroNonce.data()),zeroNonce.size(),Active,3),
          "zero nonce outgoing pong rejected");
    Check(ServerProbeWire::EncodePong({UINT64_MAX,0},pong) &&
          EncodeClientFrame(pongType,reinterpret_cast<const char*>(pong.data()),pong.size(),Active,3),
          "maximum nonce and wrapped sequence allowed");
    // Every unrelated numeric type retains the existing three-argument oracle;
    // null/empty inputs avoid fabricating any valid typed gameplay payload.
    for (unsigned opcode = 0; opcode <= 65535; ++opcode) {
        if (opcode == 55 || opcode == 59) continue;
        const auto type = static_cast<PacketType>(opcode);
        const auto prior = EncodeClientFrame(type,nullptr,0);
        const auto optin = EncodeClientFrame(type,nullptr,0,Active,3);
        Check(prior == optin, "all unrelated outgoing IDs delegate existing validation");
    }
    const auto legacyLogout = EncodeClientFrame(PacketType::C2S_Logout,nullptr,0);
    const auto optinLogout = EncodeClientFrame(PacketType::C2S_Logout,nullptr,0,Active,3);
    Check(legacyLogout && legacyLogout == optinLogout, "valid legacy zero-body operation unchanged");
}
} // namespace

int main()
{
    TestAllowlists();
    TestEarlyLengths();
    TestSplitsAndCopies();
    TestOutgoing();
    std::printf("client_development_feature_stream_tests: %d checks, %d failures\n",checks,failures);
    return failures ? 1 : 0;
}
