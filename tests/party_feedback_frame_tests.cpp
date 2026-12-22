#include "PacketStream.h"
#include <cstdio>
using namespace mmo::client;
int main(){int fail=0;char version[2]={1,0};if(!EncodeClientFrame(PacketType::C2S_PartyRewardCapabilities,version,2))++fail;version[0]=2;if(EncodeClientFrame(PacketType::C2S_PartyRewardCapabilities,version,2))++fail;
for(unsigned type: {1053u,1054u,1055u})for(unsigned build:{1u,2u})for(unsigned n:{3u,4u,39u,40u}){PacketHeader h{PacketType(type),n};PacketStream stream(build);const bool ok=stream.Append(reinterpret_cast<const char*>(&h),sizeof h);const bool expected=build==2&&((type==1054&&n==40)||(type==1055&&n==4));if(ok!=expected)++fail;}
std::printf("frame checks: 26, failures: %d\n",fail);return fail?1:0;}
