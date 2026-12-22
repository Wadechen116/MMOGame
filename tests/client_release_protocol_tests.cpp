#include "ReleaseHandshake.h"
#include "PacketStream.h"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>

namespace {
unsigned checks=0;
void Check(bool value,int line)
{
    ++checks;
    if (!value) { std::fprintf(stderr,"release protocol failure line %d\n",line); std::exit(1); }
}
#define CHECK(x) Check(bool(x),__LINE__)
using Handshake=mmo::client::ReleaseHandshake;
using Reply=Handshake::Reply;

void GoldenAndFraming()
{
    CHECK(sizeof(C2S_ClientHello)==12 && sizeof(S2C_HelloResult)==9);
    CHECK(sizeof(S2C_PartySnapshot)==266 && sizeof(C2S_PartyLootMode)==9);
    CHECK(uint16_t(PacketType::C2S_ClientHello)==44 && uint16_t(PacketType::S2C_HelloResult)==1048);
    const std::array<uint8_t,12> helloGolden{0x4d,0x4d,0x4f,0x31, 1,0,0,0, 0x12,0x34,0x56,0x78};
    ClientReleaseRules::HelloBytes hello{};
    CHECK(ClientReleaseRules::EncodeHello(ClientReleaseRules::Hello(0x78563412u),hello)); CHECK(hello==helloGolden);
    C2S_ClientHello decoded{}; CHECK(ClientReleaseRules::DecodeHello(helloGolden.data(),12,decoded));
    CHECK(decoded.magic==0x314f4d4du && decoded.releaseProtocolVersion==1 && decoded.clientBuild==0x78563412u);
    CHECK(ClientReleaseRules::Classify(decoded)==ClientHelloResultCode::UpdateRequired);
    const auto wire=mmo::client::EncodeClientFrame(PacketType::C2S_ClientHello,reinterpret_cast<const char*>(hello.data()),hello.size());
    const std::array<uint8_t,18> frameGolden{44,0, 12,0,0,0, 0x4d,0x4d,0x4f,0x31, 1,0,0,0, 0x12,0x34,0x56,0x78};
    CHECK(wire && wire->size()==frameGolden.size()); CHECK(std::memcmp(wire->data(),frameGolden.data(),frameGolden.size())==0);
    PacketHeader header{};
    for (std::size_t n=0;n<frameGolden.size();++n)
        CHECK(PacketValidation::InspectClientPacket(reinterpret_cast<const char*>(frameGolden.data()),n,header)==PacketValidation::FrameStatus::Incomplete);
    CHECK(PacketValidation::InspectClientPacket(reinterpret_cast<const char*>(frameGolden.data()),frameGolden.size(),header)==PacketValidation::FrameStatus::Ready);
    for (uint32_t length:{0u,11u,13u,UINT32_MAX}) {
        const PacketHeader bad{PacketType::C2S_ClientHello,length};
        CHECK(PacketValidation::InspectClientPacket(reinterpret_cast<const char*>(&bad),sizeof bad,header)==PacketValidation::FrameStatus::Invalid);
    }
    const std::array<uint8_t,9> resultGolden{1,1,0,0,0,1,0,0,0}; ClientReleaseRules::ResultBytes result{};
    CHECK(ClientReleaseRules::EncodeResult(ClientReleaseRules::ResultFor(decoded,1),result)); CHECK(result==resultGolden); // Build1 golden, explicit
    CHECK(ClientReleaseRules::kClientBuildId==2 && ClientReleaseRules::ResultFor(decoded).requiredClientBuild==2); // release default: Build2
    S2C_HelloResult out{}; CHECK(ClientReleaseRules::DecodeResult(result.data(),result.size(),out));
    CHECK(out.result==1 && out.serverReleaseProtocolVersion==1 && out.requiredClientBuild==1);
    auto malformed=hello; malformed[0]=0;
    CHECK(ClientReleaseRules::DecodeHello(malformed.data(),malformed.size(),decoded));
    CHECK(ClientReleaseRules::Classify(decoded)==ClientHelloResultCode::Malformed);
    CHECK(!mmo::client::EncodeClientFrame(PacketType::C2S_ClientHello,reinterpret_cast<const char*>(malformed.data()),malformed.size()));
    auto rawFrame=frameGolden; rawFrame[6]=0;
    CHECK(PacketValidation::InspectClientPacket(reinterpret_cast<const char*>(rawFrame.data()),rawFrame.size(),header)==PacketValidation::FrameStatus::Ready); // reaches typed server refusal
    CHECK(!ClientReleaseRules::DecodeHello(nullptr,12,decoded));
    CHECK(!ClientReleaseRules::DecodeResult(nullptr,9,out));
    for (std::size_t n:{std::size_t(0),std::size_t(11),std::size_t(13)}) CHECK(!ClientReleaseRules::DecodeHello(hello.data(),n,decoded));
    for (std::size_t n:{std::size_t(0),std::size_t(8),std::size_t(10)}) CHECK(!ClientReleaseRules::DecodeResult(result.data(),n,out));
}
void DecisionAndProfile()
{
    auto request=ClientReleaseRules::Hello(); CHECK(ClientReleaseRules::Classify(request)==ClientHelloResultCode::Ok);
    request.clientBuild=UINT32_MAX; CHECK(ClientReleaseRules::Classify(request)==ClientHelloResultCode::UpdateRequired);
    CHECK(ClientReleaseRules::Classify(request,UINT32_MAX)==ClientHelloResultCode::Ok);
    request.clientBuild=0; CHECK(ClientReleaseRules::Classify(request)==ClientHelloResultCode::Malformed);
    request.clientBuild=1;
    request.releaseProtocolVersion=2; CHECK(ClientReleaseRules::Classify(request)==ClientHelloResultCode::UpdateRequired);
    request.releaseProtocolVersion=UINT32_MAX; CHECK(ClientReleaseRules::Classify(request)==ClientHelloResultCode::UpdateRequired);
    request.releaseProtocolVersion=0; CHECK(ClientReleaseRules::Classify(request)==ClientHelloResultCode::Malformed);
    ClientReleaseRules::ResultBytes invalid{};
    CHECK(!ClientReleaseRules::EncodeResult(ClientReleaseRules::ResultFor(ClientReleaseRules::Hello(),0),invalid));
    CHECK(ClientReleaseRules::Pinned(C2S_PartyCapabilities{2})); CHECK(!ClientReleaseRules::Pinned(C2S_PartyCapabilities{3}));
    CHECK(ClientReleaseRules::Pinned(C2S_MotionCapabilities{1})); CHECK(!ClientReleaseRules::Pinned(C2S_MotionCapabilities{2}));
    CHECK(ClientReleaseRules::Pinned(C2S_PortalCapabilities{1})); CHECK(!ClientReleaseRules::Pinned(C2S_PortalCapabilities{2}));
    CHECK(ClientReleaseRules::Pinned(C2S_SocialCapabilities{1})); CHECK(!ClientReleaseRules::Pinned(C2S_SocialCapabilities{2}));
    CHECK(ClientReleaseRules::kPartyVersion==PartyRules::Version);
    CHECK(ClientReleaseRules::kPortalVersion==PortalRules::Version);
}
void CredentialGateAndDeadline()
{
    // The handshake accepts only an Ok requiring this client's own release build (now Build2).
    const ClientReleaseRules::ResultBytes ok{0,1,0,0,0,uint8_t(ClientReleaseRules::kClientBuildId),0,0,0};
    static_assert(ClientReleaseRules::kClientBuildId==2,"release client is Build2");
    Handshake h; ClientReleaseRules::HelloBytes hello{}; CHECK(!h.CanAuthenticate());
    CHECK(h.Receive(ok.data(),ok.size(),0)==Reply::Invalid); CHECK(!h.CanAuthenticate());
    h.Reset(); CHECK(h.Begin(100,hello)); CHECK(!h.CanAuthenticate()); CHECK(!h.Begin(101,hello));
    CHECK(!h.Expire(5099)); CHECK(h.Receive(ok.data(),ok.size(),5099)==Reply::Accepted); CHECK(h.CanAuthenticate());
    CHECK(h.Receive(ok.data(),ok.size(),5099)==Reply::Invalid); CHECK(!h.CanAuthenticate());
    h.Reset(); CHECK(h.Begin(100,hello)); CHECK(h.Receive(ok.data(),ok.size(),5100)==Reply::TimedOut); CHECK(!h.CanAuthenticate());
    h.Reset(); CHECK(h.Begin(100,hello)); CHECK(h.Receive(ok.data(),ok.size(),99)==Reply::TimedOut); CHECK(!h.CanAuthenticate());
    h.Reset(); CHECK(!h.Begin((std::numeric_limits<uint64_t>::max)(),hello)); CHECK(!h.CanAuthenticate());
    for (const auto& bytes: {ClientReleaseRules::ResultBytes{1,2,0,0,0,2,0,0,0},ClientReleaseRules::ResultBytes{2,1,0,0,0,1,0,0,0},
                            ClientReleaseRules::ResultBytes{0,2,0,0,0,1,0,0,0},ClientReleaseRules::ResultBytes{3,1,0,0,0,1,0,0,0},
                            ClientReleaseRules::ResultBytes{0,0,0,0,0,1,0,0,0},ClientReleaseRules::ResultBytes{0,1,0,0,0,3,0,0,0},ClientReleaseRules::ResultBytes{0,1,0,0,0,1,0,0,0} /* Build1 server */,
                            ClientReleaseRules::ResultBytes{0,1,0,0,0,0,0,0,0}}) {
        h.Reset(); CHECK(h.Begin(0,hello)); CHECK(h.Receive(bytes.data(),bytes.size(),1)!=Reply::Accepted); CHECK(!h.CanAuthenticate());
    }
    for (std::size_t size:{std::size_t(0),std::size_t(8),std::size_t(10)}) {
        h.Reset(); CHECK(h.Begin(0,hello)); CHECK(h.Receive(ok.data(),size,1)==Reply::Invalid); CHECK(!h.CanAuthenticate());
    }
    h.Reset(); CHECK(h.Begin(0,hello)); CHECK(h.Expire(5000)); CHECK(!h.CanAuthenticate());
}
} // namespace
int main()
{
    GoldenAndFraming(); DecisionAndProfile(); CredentialGateAndDeadline();
    std::printf("client_release_protocol_tests: %u checks passed\n",checks);
}
