#include "GuildInviteWire.h"
#include "PacketValidation.h"
#include <cstdio>
#include <cstdlib>
using namespace GuildInviteWire;
static unsigned checks=0;
static void check(bool b){++checks;if(!b){std::fprintf(stderr,"check %u failed\n",checks);std::abort();}}
int main(){
 Context c{1,true,true,true};Notify r;r.inviteId=0x12345678;r.guildId=9;r.inviterAlias=7;r.ttlMs=60000;
 std::memcpy(r.guildName.data(),"Guild",5);std::memcpy(r.inviterName.data(),"Player",6);
 std::array<uint8_t,80> bytes{};check(EncodeNotify(c,r,bytes));check(bytes[0]==0x78 && bytes[1]==0x56 && bytes[2]==0x34 && bytes[3]==0x12);check(bytes[12]==0x60 && bytes[13]==0xea);
 Notify decoded;check(DecodeNotify(c,bytes.data(),80,decoded));check(decoded.guildName==r.guildName && decoded.inviteId==r.inviteId);
 for(std::size_t n=0;n<=81;++n)if(n!=80)check(!DecodeNotify(c,bytes.data(),n,decoded));
 for(unsigned field=0;field<4;++field){auto bad=c;if(field==0)bad.negotiatedVersion=2;if(field==1)bad.current=false;if(field==2)bad.live=false;if(field==3)bad.entered=false;check(!EncodeNotify(bad,r,bytes));check(!DecodeNotify(bad,bytes.data(),80,decoded));}
 check(EncodeNotify(c,r,bytes));
 for(const auto* invalid:{"\xc0\x80","\xed\xa0\x80","\xf4\x90\x80\x80","\xe2\x82","\x80"}){auto bad=r;bad.guildName={};std::memcpy(bad.guildName.data(),invalid,std::strlen(invalid));check(!EncodeNotify(c,bad,bytes));}
 auto bad=r;bad.guildName.fill('a');check(!EncodeNotify(c,bad,bytes));bad=r;bad.guildName[10]='x';check(!EncodeNotify(c,bad,bytes));
 auto utf=r;utf.guildName={};std::memcpy(utf.guildName.data(),"\xe5\x85\xac\xe6\x9c\x83",6);check(EncodeNotify(c,utf,bytes));check(DecodeNotify(c,bytes.data(),80,decoded));
 for(uint32_t ttl:{0u,60001u,0xffffffffu}){bad=r;bad.ttlMs=ttl;check(!EncodeNotify(c,bad,bytes));}
 std::array<uint8_t,7> ready{};check(EncodeReady(Ready{1,60000,5},ready));check(ready[0]==1 && ready[1]==0 && ready[2]==0x60 && ready[3]==0xea && ready[6]==5);Ready rd;check(DecodeReady(ready.data(),7,rd));check(EncodeReady(Ready{},ready));check(!EncodeReady(Ready{0,60000,5},ready));
 std::array<uint8_t,5> reply{};check(EncodeReply(Reply{7,1},reply));Reply rep;check(DecodeReply(reply.data(),5,rep));reply[4]=2;check(!DecodeReply(reply.data(),5,rep));check(!DecodeReply(nullptr,5,rep));
 uint16_t version=0;auto caps=EncodeCapabilities(99);check(DecodeCapabilities(caps.data(),2,version) && version==99);
 std::array<uint8_t,5> closed{};for(uint8_t reason=0;reason<=4;++reason){check(EncodeClosed(c,Closed{1,reason},closed));Closed out;check(DecodeClosed(c,closed.data(),5,out));}check(!EncodeClosed(c,Closed{1,5},closed));
 // Complete network-frame validation: unsupported negotiation survives; reply exact body enforced.
 PacketHeader head{PacketType::C2S_GuildCapabilities,2};std::array<char,sizeof(head)+5> frame{};std::memcpy(frame.data(),&head,sizeof(head));std::memcpy(frame.data()+sizeof(head),caps.data(),2);PacketHeader out{};
 check(PacketValidation::InspectClientPacket(frame.data(),sizeof(head)+2,out)==PacketValidation::FrameStatus::Ready);
 head={PacketType::C2S_GuildInviteReply,5};std::memcpy(frame.data(),&head,sizeof(head));EncodeReply(Reply{7,1},reply);std::memcpy(frame.data()+sizeof(head),reply.data(),5);
 check(PacketValidation::InspectClientPacket(frame.data(),frame.size(),out)==PacketValidation::FrameStatus::Ready);
 frame.back()=2;check(PacketValidation::InspectClientPacket(frame.data(),frame.size(),out)==PacketValidation::FrameStatus::Invalid);
 head.size=4;std::memcpy(frame.data(),&head,sizeof(head));check(PacketValidation::InspectClientPacket(frame.data(),frame.size(),out)==PacketValidation::FrameStatus::Invalid);
 std::printf("guild invite wire: %u checks PASS\n",checks);
}
