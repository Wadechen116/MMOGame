#include "PortalRules.h"
#include "../ClientCore/PacketStream.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>

namespace {
unsigned checks = 0;
void Check(bool ok,int line) { ++checks; if (!ok) { std::fprintf(stderr,"portal rules failure line %d\n",line); std::exit(1); } }
#define CHECK(value) Check(bool(value),__LINE__)
template<class T> void Client(PacketType type,const T& payload)
{
    auto bytes = mmo::client::EncodeClientFrame(type,reinterpret_cast<const char*>(&payload),sizeof payload);
    CHECK(bytes);
    for (size_t count = 0; count < bytes->size(); ++count) {
        PacketHeader header{};
        CHECK(PacketValidation::InspectClientPacket(bytes->data(),count,header) == PacketValidation::FrameStatus::Incomplete);
    }
    PacketHeader header{};
    CHECK(PacketValidation::InspectClientPacket(bytes->data(),bytes->size(),header) == PacketValidation::FrameStatus::Ready);
    CHECK(header.type == type && header.size == sizeof payload);
    CHECK(!mmo::client::EncodeClientFrame(type,nullptr,sizeof payload));
    CHECK(!mmo::client::EncodeClientFrame(type,reinterpret_cast<const char*>(&payload),sizeof payload-1));
    for (const auto size : {uint32_t(0),uint32_t(sizeof payload+1),(std::numeric_limits<uint32_t>::max)()}) {
        const PacketHeader wrong{type,size};
        CHECK(PacketValidation::InspectClientPacket(reinterpret_cast<const char*>(&wrong),sizeof wrong,header) == PacketValidation::FrameStatus::Invalid);
    }
}
void Requests()
{
    CHECK(uint16_t(PacketType::C2S_UsePortal) == 30 && uint16_t(PacketType::C2S_Respawn) == 34);
    C2S_UsePortal portal{1}; CHECK(PortalRules::Valid(portal)); Client(PacketType::C2S_UsePortal,portal);
    portal.portalId = 0; CHECK(!PortalRules::Valid(portal));
    CHECK(!mmo::client::EncodeClientFrame(PacketType::C2S_UsePortal,reinterpret_cast<const char*>(&portal),sizeof portal));
    C2S_PortalCapabilities cap{1}; Client(PacketType::C2S_PortalCapabilities,cap);
    for (uint32_t version = 0; version <= 65535; ++version) {
        cap.version = uint16_t(version); CHECK(PortalRules::Valid(cap) == (version == 1));
    }
    C2S_ClaimTransfer claim{};
    CHECK(!PortalRules::Valid(claim));
    for (size_t i = 0; i < sizeof claim.ticket; ++i) {
        claim = {}; claim.ticket[i] = 0x80; CHECK(!PortalRules::Valid(claim));
        for (size_t j = 0; j < sizeof claim.attemptId; ++j) {
            claim.attemptId[j] = 0xff; CHECK(PortalRules::Valid(claim)); claim.attemptId[j] = 0;
        }
    }
    claim.ticket[0] = 1; claim.attemptId[0] = 2; Client(PacketType::C2S_ClaimTransfer,claim);
    C2S_FinalizeTransfer finalize{}; CHECK(!PortalRules::Valid(finalize));
    finalize.transferId[15] = 1; CHECK(!PortalRules::Valid(finalize));
    finalize.attemptId[15] = 2; CHECK(PortalRules::Valid(finalize)); Client(PacketType::C2S_FinalizeTransfer,finalize);
    const auto empty = mmo::client::EncodeClientFrame(PacketType::C2S_Respawn,nullptr,0);
    CHECK(empty && empty->size() == sizeof(PacketHeader));
    CHECK(!mmo::client::EncodeClientFrame(PacketType::C2S_Respawn,"x",1));
}
void Replies()
{
    S2C_MapTransfer transfer{}; transfer.version = 1; transfer.transferId[15] = 1;
    transfer.world = 1; transfer.map = 65535; transfer.region = uint64_t(INT64_MAX);
    transfer.ticket[31] = 2; transfer.remainingMs = PortalRules::MaxTicketLifetimeMs;
    CHECK(PortalRules::Valid(transfer));
    CHECK(offsetof(S2C_MapTransfer,transferId) == 2 && offsetof(S2C_MapTransfer,ticket) == 38 &&
        offsetof(S2C_MapTransfer,remainingMs) == 70);
    auto invalid = transfer; invalid.version = 2; CHECK(!PortalRules::Valid(invalid));
    invalid = transfer; invalid.remainingMs = 0; CHECK(!PortalRules::Valid(invalid));
    invalid = transfer; ++invalid.remainingMs; CHECK(!PortalRules::Valid(invalid));
    for (const auto value : {uint64_t(0),uint64_t(INT64_MAX)+1,UINT64_MAX}) {
        invalid = transfer; invalid.world = value; CHECK(!PortalRules::Valid(invalid));
        invalid = transfer; invalid.region = value; CHECK(!PortalRules::Valid(invalid));
    }
    invalid = transfer; invalid.map = 65536; CHECK(!PortalRules::Valid(invalid));
    invalid = transfer; invalid.map = 0; CHECK(!PortalRules::Valid(invalid));
    invalid = transfer; std::memset(invalid.ticket,0,sizeof invalid.ticket); CHECK(!PortalRules::Valid(invalid));
    invalid = transfer; std::memset(invalid.transferId,0,sizeof invalid.transferId); CHECK(!PortalRules::Valid(invalid));
    CHECK(PortalRules::Valid(S2C_WrongMapHint{1,1,1})); CHECK(!PortalRules::Valid(S2C_WrongMapHint{1,0,1}));
    S2C_TransferResult result{}; result.attemptId[0] = 1;
    for (uint32_t status = 0; status <= 65535; ++status) {
        result.status = uint16_t(status); result.sessionId = 0; result.retryAfterMs = 0;
        std::memset(result.transferId,0,sizeof result.transferId);
        CHECK(PortalRules::Valid(result) == (status >= 3 && status <= 6));
        result.transferId[0] = 1; result.sessionId = 7;
        CHECK(PortalRules::Valid(result) == (status <= 1));
        result.sessionId = 0; result.retryAfterMs = 1;
        CHECK(PortalRules::Valid(result) == (status == 2));
    }
    result.status = uint16_t(TransferStatus::RetryLater); result.retryAfterMs = 60000; CHECK(PortalRules::Valid(result));
    result.retryAfterMs = 60001; CHECK(!PortalRules::Valid(result));
    result.retryAfterMs = 1; std::memset(result.attemptId,0,sizeof result.attemptId); CHECK(!PortalRules::Valid(result));
    const S2C_PlayerRespawn respawn{1,10,20,100,100,0,0}; CHECK(PortalRules::Valid(respawn));
    auto bad = respawn; bad.x = (std::numeric_limits<float>::infinity)(); CHECK(!PortalRules::Valid(bad));
    bad = respawn; bad.y = (std::numeric_limits<float>::quiet_NaN)(); CHECK(!PortalRules::Valid(bad));
    bad = respawn; bad.hp = 0; CHECK(!PortalRules::Valid(bad));
    bad = respawn; bad.hp = 101; CHECK(!PortalRules::Valid(bad));
    bad = respawn; bad.mp = -1; CHECK(!PortalRules::Valid(bad));
    bad = respawn; bad.playerId = 0; CHECK(!PortalRules::Valid(bad));
    // Framing accepts each newly reserved reply; payload rules remain consumer-owned.
    mmo::client::PacketStream stream;
    for (uint16_t type = 1036; type <= 1039; ++type) {
        const PacketHeader h{static_cast<PacketType>(type),0};
        CHECK(stream.Append(reinterpret_cast<const char*>(&h),sizeof h));
        mmo::client::ServerFrame out; CHECK(stream.Next(out) == mmo::client::PacketStream::Result::Ready);
        CHECK(out.type == h.type);
    }
}
}
int main() { Requests(); Replies(); std::printf("PASS portal rules %u checks\n",checks); }
