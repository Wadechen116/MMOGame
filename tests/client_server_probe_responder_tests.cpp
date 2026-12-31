#include "ServerProbeResponder.h"
#include <cstdio>
#include <initializer_list>
#include <limits>

namespace {
int checks = 0, failures = 0;
void Check(bool value, const char* label)
{
    ++checks;
    if (!value) { ++failures; std::printf("FAIL %s\n", label); }
}
using Responder = mmo::client::ServerProbeResponder;
using Context = mmo::client::ServerProbeContext;
using Bytes = ServerProbeWire::Bytes;
constexpr Bytes challenge{8,7,6,5,4,3,2,1,13,12,11,10};
constexpr Bytes sentinel{0xaa,0xbb,0xcc,0xdd,0xee,0xff,0xaa,0xbb,0xcc,0xdd,0xee,0xff};
Context Eligible(std::uint64_t generation = 10, std::uint64_t episode = 20)
{ return {generation,episode,true,true,true,true,false}; }
bool Refused(Responder& responder, const Context& context, const void* body = challenge.data(),
             std::size_t size = challenge.size())
{
    Bytes output = sentinel;
    return !responder.Respond(context,body,size,output) && output == sentinel;
}
}

int main()
{
    Responder responder;
    const auto context = Eligible();
    Check(Refused(responder,context),"no implicit binding from trusted context");
    Check(!responder.BeginSocket(0),"zero socket generation refused");
    Check(!responder.EnterWorld(10,20),"world entry needs a live socket");
    Check(responder.BeginSocket(10),"bind socket");
    Check(Refused(responder,context),"socket alone cannot echo");
    Check(!responder.EnterWorld(9,20) && !responder.EnterWorld(10,0),"wrong socket and zero episode refused");
    Check(responder.EnterWorld(10,20),"bind world episode");
    Bytes output = sentinel;
    Check(responder.Respond(context,challenge.data(),challenge.size(),output) && output == challenge,
          "exact little-endian challenge echo without client clock");
    for (unsigned bits = 0; bits < 16; ++bits) {
        auto c = context;
        c.pairedProfileAccepted = (bits & 1) != 0;
        c.connected = (bits & 2) != 0;
        c.enteredEligible = (bits & 4) != 0;
        c.declaredProbe = (bits & 8) != 0;
        if (bits != 15) Check(Refused(responder,c),"every eligibility combination requires all four gates");
    }
    for (std::size_t size = 0; size < 40; ++size) {
        if (size != challenge.size()) Check(Refused(responder,context,challenge.data(),size),"exact size before body access");
    }
    Check(Refused(responder,context,nullptr,challenge.size()),"null challenge leaves output untouched");
    Check(Refused(responder,context,challenge.data(),(std::numeric_limits<std::size_t>::max)()),
          "maximum size refused without read");
    const Bytes zero{};
    Check(Refused(responder,context,zero.data(),zero.size()),"zero nonce refused");
    for (const auto generation : {std::uint64_t{0},std::uint64_t{9},std::uint64_t{11},UINT64_MAX}) {
        auto c = context; c.socketGeneration = generation;
        Check(Refused(responder,c),"wrong socket generation cannot echo");
    }
    for (const auto episode : {std::uint64_t{0},std::uint64_t{19},std::uint64_t{21},UINT64_MAX}) {
        auto c = context; c.worldEpisode = episode;
        Check(Refused(responder,c),"wrong world episode cannot echo");
    }
    responder.EndSocket(9); responder.Conflict(11); responder.LeaveWorld(10,19);
    Check(responder.Respond(context,challenge.data(),challenge.size(),output),"stale lifecycle callbacks leave current binding intact");
    Check(!responder.BeginSocket(9) && !responder.BeginSocket(10) && !responder.EnterWorld(10,19) &&
          !responder.EnterWorld(10,20),"reused lifecycle identities refused");
    responder.LeaveWorld(10,20);
    Check(Refused(responder,context),"world leave clears echo eligibility");
    Check(!responder.EnterWorld(10,20) && responder.EnterWorld(10,21),"world cannot re-enter with stale episode");
    Check(Refused(responder,context),"old world stays ineligible after new entry");
    auto next = Eligible(10,21);
    responder.LeaveWorld(10,20);
    Check(responder.Respond(next,challenge.data(),challenge.size(),output),"stale world leave cannot tear down new episode");
    auto conflict = next; conflict.featureConflict = true;
    Check(Refused(responder,conflict),"conflict rejects and clears");
    Check(Refused(responder,next) && !responder.EnterWorld(10,22) && !responder.BeginSocket(10),
          "conflict cannot recover in same socket generation");
    Check(responder.BeginSocket(11) && responder.EnterWorld(11,1),"fresh socket permits new world episode numbering");
    auto fresh = Eligible(11,1);
    Check(Refused(responder,conflict),"stale socket conflict cannot authorize a response");
    Check(responder.Respond(fresh,challenge.data(),challenge.size(),output),"stale conflict does not poison fresh socket");
    Bytes wrapped{};
    Check(ServerProbeWire::EncodePing({UINT64_MAX,0},wrapped) &&
          responder.Respond(fresh,wrapped.data(),wrapped.size(),output) && output == wrapped,
          "maximum nonce and sequence wrap to zero echo unchanged");
    Check(ServerProbeWire::EncodePing({1,UINT32_MAX},wrapped) &&
          responder.Respond(fresh,wrapped.data(),wrapped.size(),output) && output == wrapped,
          "maximum sequence and minimum nonce echo unchanged");
    responder.EndSocket(11);
    Check(Refused(responder,fresh) && !responder.BeginSocket(11) && !responder.EnterWorld(11,2),
          "socket end clears and cannot revive through stale callbacks");
    Check(responder.BeginSocket(UINT64_MAX) && responder.EnterWorld(UINT64_MAX,UINT64_MAX),"last identity values valid");
    Check(responder.Respond(Eligible(UINT64_MAX,UINT64_MAX),challenge.data(),challenge.size(),output),
          "last lifecycle identities echo while active");
    responder.EndSocket(UINT64_MAX);
    Check(!responder.BeginSocket(0) && !responder.BeginSocket(1) && !responder.BeginSocket(UINT64_MAX),
          "generation exhaustion refuses wrap and reuse");
    Check(Refused(responder,Eligible(UINT64_MAX,UINT64_MAX)),"exhausted responder remains ended");
    std::printf("client_server_probe_responder_tests: %d checks, %d failures\n",checks,failures);
    return failures ? 1 : 0;
}
