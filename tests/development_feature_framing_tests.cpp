#include "DevelopmentFeatureFraming.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <limits>
#include <vector>

namespace {
using Profile = DevelopmentFeatureProfile::Profile;
using Status = PacketValidation::FrameStatus;
constexpr auto active = Profile::DevelopmentFeaturesV1;
unsigned checks = 0, failures = 0;
void Check(bool pass,const char* label)
{ ++checks; if (!pass) { ++failures; if (failures < 20) std::printf("FAIL %s\n",label); } }
PacketHeader Sentinel() { return {static_cast<PacketType>(0xfade),0xdeadbeefU}; }
bool Same(const PacketHeader& a,const PacketHeader& b) { return a.type == b.type && a.size == b.size; }
std::vector<char> Frame(std::uint16_t opcode,const std::vector<char>& body)
{
    PacketHeader header{static_cast<PacketType>(opcode),static_cast<std::uint32_t>(body.size())};
    std::vector<char> result(sizeof header+body.size()); std::memcpy(result.data(),&header,sizeof header);
    if (!body.empty()) std::memcpy(result.data()+sizeof header,body.data(),body.size());
    return result;
}
Status Inspect(const std::vector<char>& frame,std::size_t available,PacketHeader& out,
               Profile profile = active,std::uint32_t build = 3)
{ return DevelopmentFeatureFraming::InspectClientPacket(frame.data(),available,out,profile,build); }
void LegacyEquivalent(const std::vector<char>& frame,std::size_t available,Profile profile,std::uint32_t build)
{
    auto legacy = Sentinel(), development = Sentinel();
    const auto expected = PacketValidation::InspectClientPacket(frame.data(),available,legacy);
    const auto actual = Inspect(frame,available,development,profile,build);
    Check(actual == expected && Same(legacy,development),"legacy status and output-header semantics unchanged");
}
}
int main()
{
    static_assert(sizeof(PacketHeader) == 6,"existing protocol header bound");
    constexpr std::array<unsigned char,11> capGolden{55,0,5,0,0,0,0xff,0xff,0xff,0xff,0xff};
    const std::vector<char> cap(capGolden.begin(),capGolden.end());
    const auto pong = Frame(59,std::vector<char>(12,0));
    auto header = Sentinel(); const auto sentinel = header;
    Check(Inspect(cap,cap.size(),header) == Status::Ready && static_cast<unsigned>(header.type) == 55 && header.size == 5,
          "exact LE cap55 golden reaches application despite invalid version/mask");
    Check(Inspect(pong,pong.size(),header) == Status::Ready && static_cast<unsigned>(header.type) == 59 && header.size == 12,
          "zero-nonce exact pong is syntax-ready for application policy");
    for (const auto* frame : {&cap,&pong}) {
        for (std::size_t size = 0; size < frame->size(); ++size) {
            header = sentinel;
            Check(Inspect(*frame,size,header) == Status::Incomplete,"all split positions wait for exact body");
            if (size < sizeof(PacketHeader)) Check(Same(header,sentinel),"partial header never changes output");
            else Check(header.size == frame->size()-sizeof(PacketHeader),"complete header copied while body incomplete");
        }
    }
    header = sentinel;
    Check(DevelopmentFeatureFraming::InspectClientPacket(nullptr,0,header,active,3) == Status::Incomplete && Same(header,sentinel),
          "empty null input incomplete and output unchanged");
    for (std::size_t size = 1; size < 30; ++size) {
        header = sentinel;
        Check(DevelopmentFeatureFraming::InspectClientPacket(nullptr,size,header,active,3) == Status::Invalid && Same(header,sentinel),
              "all nonempty null inputs invalid without memory access");
    }
    for (const auto profile : {Profile::Disabled,static_cast<Profile>(255)}) {
        for (const auto* frame : {&cap,&pong}) {
            header = sentinel;
            Check(Inspect(*frame,sizeof(PacketHeader),header,profile,3) == Status::Invalid,
                  "disabled or unknown profile rejects extra opcode at header");
        }
    }
    for (std::uint32_t build : {0U,1U,2U,4U,UINT32_MAX}) {
        for (const auto* frame : {&cap,&pong}) {
            header = sentinel;
            Check(Inspect(*frame,sizeof(PacketHeader),header,active,build) == Status::Invalid,
                  "exact local build required before body waits");
        }
    }
    for (const unsigned opcode : {55U,59U}) {
        for (const std::uint32_t size : {0U,1U,4U,5U,6U,11U,12U,13U,65535U,UINT32_MAX}) {
            if (size == (opcode == 55 ? 5U : 12U)) continue;
            PacketHeader bad{static_cast<PacketType>(opcode),size};
            std::vector<char> bytes(sizeof bad); std::memcpy(bytes.data(),&bad,sizeof bad);
            header = sentinel;
            Check(Inspect(bytes,bytes.size(),header) == Status::Invalid && Same(header,bad),
                  "wrong extra body size immediately invalid with decoded header");
        }
    }
    for (unsigned version = 0; version < 256; ++version) {
        auto bytes = cap; bytes[6] = static_cast<char>(version);
        bytes[7] = static_cast<char>(version); bytes[8] = static_cast<char>(255-version);
        Check(Inspect(bytes,bytes.size(),header) == Status::Ready,"all exact5 cap semantics deferred to central latch");
    }
    // Every opcode, including all surrounding dungeon/party/server-only values,
    // retains the old verdict unless it is one of the explicit extra lengths.
    for (unsigned opcode = 0; opcode <= 65535; ++opcode) {
        const auto bytes = Frame(static_cast<std::uint16_t>(opcode),{});
        LegacyEquivalent(bytes,bytes.size(),active,3);
        LegacyEquivalent(bytes,bytes.size(),Profile::Disabled,3);
    }
    // Claude lane outskirts: 52/53/54 dropped here - owner protocol (78f3996, 97a223b) admits C2S 52/53/54 at exact
    // legacy sizes; they stay covered by the LegacyEquivalent sweep above.
    for (const auto opcode : {56U,57U,58U,60U,61U,62U,63U,64U,1053U,1059U,1060U,1063U,1065U,1067U,1070U}) {
        for (std::size_t bodySize = 0; bodySize <= 24; ++bodySize) {
            const auto bytes = Frame(static_cast<std::uint16_t>(opcode),std::vector<char>(bodySize,0));
            Check(Inspect(bytes,bytes.size(),header) == Status::Invalid,"no adjacent/direction-reversed feature allowance");
        }
    }
    for (unsigned opcode = 0; opcode <= 64; ++opcode) {
        std::size_t expected = 0;
        if (!PacketValidation::ExpectedClientPayloadSize(static_cast<PacketType>(opcode),expected)) continue;
        auto bytes = Frame(static_cast<std::uint16_t>(opcode),std::vector<char>(expected,0));
        for (std::size_t size = 0; size <= bytes.size(); ++size) {
            LegacyEquivalent(bytes,size,active,3); LegacyEquivalent(bytes,size,Profile::Disabled,1);
        }
        if (expected) {
            std::fill(bytes.begin()+sizeof(PacketHeader),bytes.end(),static_cast<char>(0xff));
            LegacyEquivalent(bytes,bytes.size(),active,3);
        }
    }
    // Local framing accepts a syntactically valid declaration before any Hello:
    // no network-thread reading of game-thread authorization is implied.
    Check(Inspect(cap,cap.size(),header) == Status::Ready,"framing does not claim successful Hello");
    const auto hello = Frame(static_cast<std::uint16_t>(PacketType::C2S_ClientHello),std::vector<char>(sizeof(C2S_ClientHello),0));
    const auto login = Frame(static_cast<std::uint16_t>(PacketType::C2S_Login),std::vector<char>(sizeof(C2S_Login),0));
    std::vector<char> coalesced;
    for (const auto* frame : {&hello,&cap,&login,&pong}) coalesced.insert(coalesced.end(),frame->begin(),frame->end());
    std::size_t offset = 0;
    const std::array<unsigned,4> expectedTypes{44,55,1,59};
    for (const auto type : expectedTypes) {
        header = sentinel;
        Check(DevelopmentFeatureFraming::InspectClientPacket(coalesced.data()+offset,coalesced.size()-offset,header,active,3) == Status::Ready &&
              static_cast<unsigned>(header.type) == type,"coalesced Hello/cap/Login/pong parse in wire order");
        offset += sizeof(PacketHeader)+header.size;
    }
    Check(offset == coalesced.size(),"coalesced frames consume exact spans");
    std::printf("development_feature_framing_tests: %u checks, %u failures\n",checks,failures);
    return failures ? 1 : 0;
}
