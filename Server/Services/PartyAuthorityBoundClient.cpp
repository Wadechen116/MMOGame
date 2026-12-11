#include "PartyAuthorityBoundClient.h"

namespace mmo::services {
namespace {
struct ActiveGuard { bool& active; ~ActiveGuard() { active=false; } };
}
PartyAuthorityBoundClient::PartyAuthorityBoundClient(PartyAuthorityBoundClientConfig config, NodeChannel& channel)
    : config_(std::move(config)), channel_(channel), next_(config_.firstCorrelation)
{
    if (!config_.localNode || !config_.localBoot || !config_.peerNode || !config_.peerBoot ||
        !partybound::ValidWorld(config_.world) || !config_.maxRequests || config_.maxRequests>4096 ||
        !(next_.hi | next_.lo) || (config_.ownRole!=ControlRole::Map && config_.ownRole!=ControlRole::Social))
        throw std::invalid_argument("bound client requires valid identities, world, role, budget and correlation");
}
PartyAuthorityBoundClient::~PartyAuthorityBoundClient() { Close(); }
void PartyAuthorityBoundClient::Fail(PartyBoundClientError error)
{ fatal_=error; closed_=true; hello_=false; selected_=0; channel_.Close(); }
void PartyAuthorityBoundClient::Close() { if (!closed_) Fail(PartyBoundClientError::Closed); }
bool PartyAuthorityBoundClient::Enter()
{
    if (closed_) return false;
    if (active_) { Fail(PartyBoundClientError::Reentrant); return false; }
    active_=true; return true;
}
bool PartyAuthorityBoundClient::Healthy()
{
    bool healthy=false;
    try { healthy=!config_.authorityUsable || config_.authorityUsable(); } catch (...) { healthy=false; }
    if (closed_) return false;
    if (!healthy) { Fail(PartyBoundClientError::AuthorityLost); return false; }
    return true;
}
PartyAuthorityBoundClient::ExchangeResult PartyAuthorityBoundClient::Exchange(uint16_t type,std::vector<uint8_t> payload)
{
    ExchangeResult result;
    if (closed_) { result.error=fatal_; return result; }
    if (used_==config_.maxRequests) { Fail(PartyBoundClientError::RequestLimit); result.error=fatal_; return result; }
    if (correlationExhausted_) { Fail(PartyBoundClientError::CorrelationExhausted); result.error=fatal_; return result; }
    if (!Healthy()) { result.error=fatal_; return result; }
    if (channel_.PeerNode()!=config_.peerNode || (channel_.PeerBoot() && channel_.PeerBoot()!=config_.peerBoot)) {
        Fail(PartyBoundClientError::PeerIdentity); result.error=fatal_; return result;
    }
    const Frame request{type,next_.hi,next_.lo,config_.localNode,config_.localBoot,std::move(payload)};
    if (next_.hi==UINT64_MAX && next_.lo==UINT64_MAX) correlationExhausted_=true;
    else if (++next_.lo==0) ++next_.hi;
    ++used_; result.attempted=true;
    if (!channel_.SendFrame(request)) {
        Fail(channel_.Error()==ChannelError::PeerIdentity ? PartyBoundClientError::PeerIdentity :
            channel_.Error()==ChannelError::InvalidFrame ? PartyBoundClientError::Protocol : PartyBoundClientError::Transport);
        result.error=fatal_; return result;
    }
    if (!Healthy()) { result.error=fatal_; return result; }
    Frame reply;
    if (!channel_.ReceiveFrame(reply)) {
        Fail(channel_.Error()==ChannelError::PeerIdentity ? PartyBoundClientError::PeerIdentity :
            channel_.Error()==ChannelError::InvalidFrame ? PartyBoundClientError::Protocol : PartyBoundClientError::Transport);
        result.error=fatal_; return result;
    }
    if (!Healthy()) { result.error=fatal_; return result; }
    if (channel_.PeerNode()!=config_.peerNode || channel_.PeerBoot()!=config_.peerBoot ||
        reply.sourceNode!=config_.peerNode || reply.sourceBoot!=config_.peerBoot) {
        Fail(PartyBoundClientError::PeerIdentity); result.error=fatal_; return result;
    }
    if (reply.type!=type+1 || reply.requestHi!=request.requestHi || reply.requestLo!=request.requestLo ||
        !(reply.requestHi | reply.requestLo)) {
        Fail(PartyBoundClientError::Protocol); result.error=fatal_; return result;
    }
    result.reply=std::move(reply); return result;
}
PartyBoundClientReply<PartyCapabilityResult> PartyAuthorityBoundClient::Negotiate()
{ return Negotiate(PartyCapabilityRequest{config_.world,2,2}); }
PartyBoundClientReply<PartyCapabilityResult> PartyAuthorityBoundClient::Negotiate(const PartyCapabilityRequest& request)
{
    using Reply=PartyBoundClientReply<PartyCapabilityResult>;
    if (!Enter()) return Reply{fatal_,{},false};
    ActiveGuard guard{active_};
    if (!ValidPartyCapabilityRequest(request)) return Reply{PartyBoundClientError::InvalidInput,{},false};
    if (request.world!=config_.world) return Reply{PartyBoundClientError::WrongWorld,{},false};
    if (!hello_) {
        const auto wire=Exchange(static_cast<uint16_t>(ControlType::NodeHello),EncodeControl(NodeHello{config_.ownRole}));
        if (wire.error!=PartyBoundClientError::None) return Reply{wire.error,{},false};
        ControlMessage decoded;
        if (!DecodeControl(wire.reply->type,wire.reply->payload,decoded) ||
            !std::holds_alternative<NodeHelloResult>(decoded) || std::get<NodeHelloResult>(decoded).status!=WireStatus::Ok) {
            Fail(PartyBoundClientError::Protocol); return Reply{fatal_,{},false};
        }
        hello_=true;
    }
    const auto wire=Exchange(206,EncodePartyCapability(request));
    if (wire.error!=PartyBoundClientError::None) return Reply{wire.error,{},false};
    PartyCapabilityMessage decoded;
    if (!DecodePartyCapability(wire.reply->type,wire.reply->payload,decoded) ||
        !std::holds_alternative<PartyCapabilityResult>(decoded) ||
        !SamePartyCapabilityRequest(std::get<PartyCapabilityResult>(decoded).request,request)) {
        Fail(PartyBoundClientError::Protocol); return Reply{fatal_,{},false};
    }
    const auto result=std::get<PartyCapabilityResult>(decoded);
    selected_=result.status==PartyRpcStatus::Ok ? result.selectedSchema : 0;
    return Reply{PartyBoundClientError::None,result,false};
}
template<class Result,class Request,class Same>
PartyBoundClientReply<Result> PartyAuthorityBoundClient::Call(const Request& request,ControlRole role,bool write,Same same)
{
    using Reply=PartyBoundClientReply<Result>;
    if (!Enter()) return Reply{fatal_,{},false};
    ActiveGuard guard{active_};
    if (!partybound::Valid(request)) return Reply{PartyBoundClientError::InvalidInput,{},false};
    if (request.world!=config_.world) return Reply{PartyBoundClientError::WrongWorld,{},false};
    if (config_.ownRole!=role) return Reply{PartyBoundClientError::WrongRole,{},false};
    if (!hello_ || selected_!=2) return Reply{PartyBoundClientError::NotNegotiated,{},false};
    const partybound::Message message(request);
    const auto wire=Exchange(partybound::TypeOf(message),partybound::Encode(message));
    if (wire.error!=PartyBoundClientError::None) return Reply{wire.error,{},write && wire.attempted};
    partybound::Message decoded;
    if (!partybound::Decode(wire.reply->type,wire.reply->payload,decoded) ||
        !std::holds_alternative<Result>(decoded) || !same(std::get<Result>(decoded),request)) {
        Fail(PartyBoundClientError::Protocol); return Reply{fatal_,{},write && wire.attempted};
    }
    const auto result=std::get<Result>(decoded);
    return Reply{PartyBoundClientError::None,result,write && result.status==PartyRpcStatus::Unavailable};
}
PartyBoundClientReply<partybound::MutationResult> PartyAuthorityBoundClient::Mutate(const partybound::Mutation& request)
{
    return Call<partybound::MutationResult>(request,ControlRole::Map,true,
        [](const auto& result,const auto& value) { return partybound::SameMutation(result.mutation,value); });
}
PartyBoundClientReply<partybound::GrantResult> PartyAuthorityBoundClient::AuthorizeGrant(const partybound::GrantRequest& request)
{
    return Call<partybound::GrantResult>(request,ControlRole::Social,false,
        [](const auto& result,const auto& value) { return partybound::SameGrantRequest(result.query,value); });
}
PartyBoundClientReply<partybound::AuthorizeResult> PartyAuthorityBoundClient::AuthorizeDelivery(const partybound::AuthorizeRequest& request)
{
    return Call<partybound::AuthorizeResult>(request,ControlRole::Social,false,
        [](const auto& result,const auto& value) { return partybound::SameAuthorizeRequest(result.authorization,value); });
}
PartyBoundClientReply<partybound::PresenceResult> PartyAuthorityBoundClient::FinalizePresence(const partybound::PresenceClaim& request)
{
    return Call<partybound::PresenceResult>(request,ControlRole::Map,true,
        [](const auto& result,const auto& value) { return partybound::SamePresenceClaim(result.claim,value); });
}
} // namespace mmo::services
