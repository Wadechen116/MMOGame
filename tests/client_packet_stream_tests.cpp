#include "PacketStream.h"

#include <cstdio>
#include <cstdlib>
#include <limits>
#include <string>

namespace {
using mmo::client::EncodeClientFrame;
using mmo::client::PacketStream;
using mmo::client::ServerFrame;
using Result = PacketStream::Result;
unsigned checks = 0;
void Check(bool condition,int line)
{
    ++checks;
    if (!condition) { std::fprintf(stderr,"FAIL client packet stream line %d\n",line); std::exit(1); }
}
#define CHECK(condition) Check(bool(condition),__LINE__)
std::vector<char> Frame(PacketType type,const std::vector<char>& body)
{
    const PacketHeader header{type,uint32_t(body.size())};
    std::vector<char> bytes(sizeof header+body.size());
    std::memcpy(bytes.data(),&header,sizeof header);
    if (!body.empty()) std::memcpy(bytes.data()+sizeof header,body.data(),body.size());
    return bytes;
}
void Equal(const ServerFrame& frame,PacketType type,const std::vector<char>& body)
{ CHECK(frame.type == type); CHECK(frame.payload == body); }
void SplitsAndCoalescing()
{
    std::vector<char> body(257);
    for (size_t index = 0; index < body.size(); ++index) body[index] = char(index&255);
    const auto bytes = Frame(PacketType::S2C_MapData,body);
    for (size_t split = 0; split <= bytes.size(); ++split) {
        PacketStream stream; ServerFrame frame;
        CHECK(stream.Append(bytes.data(),split));
        if (split < bytes.size()) {
            CHECK(stream.Next(frame) == Result::Pending);
            CHECK(frame.payload.empty());
            CHECK(stream.Append(bytes.data()+split,bytes.size()-split));
        }
        CHECK(stream.Next(frame) == Result::Ready); Equal(frame,PacketType::S2C_MapData,body);
        CHECK(stream.BufferedBytes() == 0); CHECK(stream.Next(frame) == Result::Pending);
        CHECK(frame.payload.empty() && static_cast<uint16_t>(frame.type) == 0);
    }
    std::vector<std::vector<char>> bodies;
    std::vector<char> batch;
    for (unsigned index = 0; index < 300; ++index) {
        bodies.push_back(std::vector<char>((index*37u)%128u,char(index&255)));
        auto frame = Frame(static_cast<PacketType>(1001+index%35),bodies.back());
        batch.insert(batch.end(),frame.begin(),frame.end());
    }
    // Different chunk boundaries and partial draining exercise retained prefixes
    // and compaction, including headers/body boundaries crossing appends.
    for (unsigned trial = 1; trial <= 12; ++trial) {
        PacketStream stream; ServerFrame frame; unsigned seed = trial,received = 0;
        size_t offset = 0;
        while (offset < batch.size()) {
            seed ^= seed<<13; seed ^= seed>>17; seed ^= seed<<5;
            const size_t length = (std::min)(batch.size()-offset,size_t(seed%601+1));
            CHECK(stream.Append(batch.data()+offset,length)); offset += length;
            CHECK(stream.BufferedBytes() <= PacketStream::MaxBufferedBytes);
            const unsigned limit = seed%9;
            for (unsigned count = 0; count < limit; ++count) {
                const auto result = stream.Next(frame);
                CHECK(result != Result::Invalid);
                if (result == Result::Pending) break;
                CHECK(received < bodies.size());
                Equal(frame,static_cast<PacketType>(1001+received%35),bodies[received]); ++received;
            }
        }
        while (stream.Next(frame) == Result::Ready) {
            CHECK(received < bodies.size()); Equal(frame,static_cast<PacketType>(1001+received%35),bodies[received]); ++received;
        }
        CHECK(received == bodies.size() && !stream.Failed() && stream.BufferedBytes() == 0);
    }
}
void InvalidAndReset()
{
    const auto good = Frame(PacketType::S2C_HeartbeatAck,{'\1'});
    // A newly added server packet must survive transport framing before the
    // session can validate its body and remove the visible ground item.
    const std::vector<char> leaveBody{71,0,0,0};
    const auto leave = Frame(PacketType::S2C_ItemLeave,leaveBody);
    for (size_t split = 0; split < leave.size(); ++split) {
        PacketStream accepted; ServerFrame result;
        CHECK(accepted.Append(leave.data(),split));
        CHECK(accepted.Next(result) == Result::Pending);
        CHECK(accepted.Append(leave.data()+split,leave.size()-split));
        CHECK(accepted.Next(result) == Result::Ready);
        Equal(result,PacketType::S2C_ItemLeave,leaveBody);
    }
    for (uint16_t type : {uint16_t(0),uint16_t(1),uint16_t(1000),uint16_t(1049),uint16_t(65535)}) {
        const PacketHeader header{static_cast<PacketType>(type),0};
        for (size_t split = 0; split < sizeof header; ++split) {
            PacketStream stream(1); ServerFrame output;  // Build1 framing, explicit (Build2 accepts 1049)
            CHECK(stream.Append(reinterpret_cast<const char*>(&header),split));
            CHECK(stream.Next(output) == Result::Pending);
            CHECK(!stream.Append(reinterpret_cast<const char*>(&header)+split,sizeof header-split));
            CHECK(stream.Failed() && stream.BufferedBytes() == 0);
            CHECK(!stream.Append(good.data(),good.size())); CHECK(stream.Next(output) == Result::Invalid);
            stream.Clear(); CHECK(!stream.Failed()); CHECK(stream.Append(good.data(),good.size()));
            CHECK(stream.Next(output) == Result::Ready); Equal(output,PacketType::S2C_HeartbeatAck,{'\1'});
        }
    }
    for (uint32_t size : {uint32_t(PacketStream::MaxBody+1),(std::numeric_limits<uint32_t>::max)()}) {
        PacketStream stream; ServerFrame output; const PacketHeader header{PacketType::S2C_MapData,size};
        CHECK(!stream.Append(reinterpret_cast<const char*>(&header),sizeof header));
        CHECK(stream.Next(output) == Result::Invalid);
    }
    PacketStream stream; ServerFrame output;
    CHECK(stream.Append(nullptr,0)); CHECK(stream.Next(output) == Result::Pending);
    CHECK(!stream.Append(nullptr,1)); CHECK(stream.Failed());
    stream.Clear();
    CHECK(!stream.Append("x",(std::numeric_limits<size_t>::max)())); CHECK(stream.Failed());
    stream.Clear(); CHECK(stream.Append(good.data(),3));
    stream.Clear(); CHECK(stream.Append(good.data(),good.size()));
    CHECK(stream.Next(output) == Result::Ready); Equal(output,PacketType::S2C_HeartbeatAck,{'\1'});
    // A malformed coalesced header is rejected even if its body is not here.
    const PacketHeader invalid{PacketType::S2C_MapData,uint32_t(PacketStream::MaxBody+1)};
    auto batch = good; batch.insert(batch.end(),reinterpret_cast<const char*>(&invalid),reinterpret_cast<const char*>(&invalid)+sizeof invalid);
    CHECK(!stream.Append(batch.data(),batch.size())); CHECK(stream.Next(output) == Result::Invalid);
}
void BoundsAndRelocation()
{
    std::vector<char> maximum(PacketStream::MaxBody,'m');
    const auto first = Frame(PacketType::S2C_MapData,maximum);
    const std::vector<char> smaller(PacketStream::MaxBody-2*sizeof(PacketHeader),'s');
    const auto second = Frame(PacketType::S2C_WorldSnapshot,smaller);
    CHECK(first.size()+second.size() == PacketStream::MaxBufferedBytes);
    PacketStream stream; ServerFrame output;
    CHECK(stream.Append(first.data(),first.size())); CHECK(stream.Append(second.data(),second.size()));
    CHECK(stream.BufferedBytes() == PacketStream::MaxBufferedBytes);
    CHECK(stream.Next(output) == Result::Ready); Equal(output,PacketType::S2C_MapData,maximum);
    // With one full frame consumed, appending fits the logical bound even when
    // the physical vector still retains the consumed prefix.
    const auto tiny = Frame(PacketType::S2C_TimeSync,{'x'});
    CHECK(stream.Append(tiny.data(),tiny.size()));
    CHECK(stream.Next(output) == Result::Ready); Equal(output,PacketType::S2C_WorldSnapshot,smaller);
    CHECK(stream.Next(output) == Result::Ready); Equal(output,PacketType::S2C_TimeSync,{'x'});
    CHECK(stream.Next(output) == Result::Pending);
    CHECK(stream.Append(first.data(),first.size())); CHECK(stream.Append(second.data(),second.size()));
    CHECK(!stream.Append("x",1)); CHECK(stream.BufferedBytes() == 0 && stream.Failed());
    stream.Clear();
    for (uint16_t type = 1001; type <= 1035; ++type) {
        const auto bytes = Frame(static_cast<PacketType>(type),{});
        CHECK(stream.Append(bytes.data(),bytes.size())); CHECK(stream.Next(output) == Result::Ready);
        Equal(output,static_cast<PacketType>(type),{});
    }
    const auto partial = Frame(PacketType::S2C_PlayerEnter,{'a','b','c'});
    CHECK(stream.Append(partial.data(),sizeof(PacketHeader)+1));
    PacketStream moved(std::move(stream)); CHECK(stream.BufferedBytes() == 0 && !stream.Failed());
    CHECK(moved.Append(partial.data()+sizeof(PacketHeader)+1,2));
    CHECK(moved.Next(output) == Result::Ready); Equal(output,PacketType::S2C_PlayerEnter,{'a','b','c'});
    CHECK(stream.Append(partial.data(),2)); PacketStream copied(stream);
    CHECK(stream.Append(partial.data()+2,partial.size()-2)); CHECK(stream.Next(output) == Result::Ready);
    CHECK(copied.Append(partial.data()+2,partial.size()-2)); CHECK(copied.Next(output) == Result::Ready);
    PacketStream assigned; assigned = std::move(copied); CHECK(copied.BufferedBytes() == 0);
    CHECK(assigned.Next(output) == Result::Pending);
}
template<class T> std::optional<std::vector<char>> Encode(PacketType type,const T& payload)
{ return EncodeClientFrame(type,reinterpret_cast<const char*>(&payload),sizeof payload); }
void ClientEncoding()
{
    for (const auto type : {PacketType::C2S_Logout,PacketType::C2S_GuildLeave,PacketType::C2S_Leaderboard}) {
        const auto encoded = EncodeClientFrame(type,nullptr,0); CHECK(encoded && encoded->size() == sizeof(PacketHeader));
        PacketHeader header{}; CHECK(PacketValidation::InspectClientPacket(encoded->data(),encoded->size(),header) == PacketValidation::FrameStatus::Ready);
        CHECK(header.type == type && header.size == 0);
        CHECK(!EncodeClientFrame(type,"x",1));
    }
    const auto logout = EncodeClientFrame(PacketType::C2S_Logout,nullptr,0);
    CHECK(logout && *logout == std::vector<char>({'\x14','\0','\0','\0','\0','\0'}));
    CHECK(!EncodeClientFrame(PacketType::S2C_TimeSync,nullptr,0));
    CHECK(!EncodeClientFrame(PacketType::C2S_Login,nullptr,sizeof(C2S_Login)));
    CHECK(!EncodeClientFrame(PacketType::C2S_Heartbeat,nullptr,1));
    CHECK(!EncodeClientFrame(PacketType::C2S_Heartbeat,"x",0));
    CHECK(EncodeClientFrame(PacketType::C2S_Heartbeat,"\1",1));
    C2S_Move move{1,2,3}; CHECK(Encode(PacketType::C2S_Move,move));
    move.x = std::numeric_limits<float>::quiet_NaN(); CHECK(!Encode(PacketType::C2S_Move,move));
    C2S_Login login{}; std::memset(login.username,'x',sizeof login.username);
    CHECK(!Encode(PacketType::C2S_Login,login));
    C2S_SocialPublish social{}; social.scope = 1; std::memcpy(social.targetName,"Player",6);
    social.textLength = 2; social.text[0] = '\xc0'; social.text[1] = '\xaf';
    CHECK(!Encode(PacketType::C2S_SocialPublish,social));
    const std::string utf8 = "\xe4\xbd\xa0\xe5\xa5\xbd";
    std::memset(social.text,0,sizeof social.text); social.textLength = uint16_t(utf8.size());
    std::memcpy(social.text,utf8.data(),utf8.size());
    const auto encoded = Encode(PacketType::C2S_SocialPublish,social); CHECK(encoded);
    PacketHeader header{}; CHECK(PacketValidation::InspectClientPacket(encoded->data(),encoded->size(),header) == PacketValidation::FrameStatus::Ready);
    CHECK(std::memcmp(encoded->data()+sizeof header,&social,sizeof social) == 0);
    social.text[utf8.size()] = 'x'; CHECK(!Encode(PacketType::C2S_SocialPublish,social));
    C2S_MoveInput input{1,50,50,0,0}; CHECK(Encode(PacketType::C2S_MoveInput,input));
    input.seq = 0; CHECK(!Encode(PacketType::C2S_MoveInput,input));
}
}
int main()
{
    SplitsAndCoalescing(); InvalidAndReset(); BoundsAndRelocation(); ClientEncoding();
    std::printf("PASS client packet stream %u checks\n",checks); return 0;
}
