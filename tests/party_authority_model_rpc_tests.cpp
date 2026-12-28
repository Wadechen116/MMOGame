// TEST-ONLY mapping of an accepted pure model to real RPC/TLS. Not a Store/DAL
// adapter, SQL concurrency proof, production listener, or durable authority.
#include "PartyAuthorityBoundClient.h"
#include "PartyAuthorityBoundConnection.h"
#include "PartyAuthorityV15Model.h"
#include "SocialTlsFixture.h"
#include <atomic>
#include <cstdio>
#include <deque>
#include <future>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace mmo::services;
namespace pb=mmo::services::partybound;
namespace pa=mmo::core::partyauth;
namespace model=mmo::core::partyauth::v15;
namespace {
std::atomic<unsigned> checks{0};
#define CHECK(x) do { ++checks; if (!(x)) throw std::runtime_error(std::string("line ")+std::to_string(__LINE__)+": " #x); } while(false)
constexpr model::PeerIdentity Map{2,200}, MapA{10,1000}, MapB{20,2000};
enum class Scenario { Fencing, Social, ReceiptClock, EntropyIo };
struct Clock : model::IDbClock {
    const std::thread::id owner=std::this_thread::get_id();
    int64_t now=1000;
    std::deque<int64_t> script;
    int64_t Now() override {
        CHECK(std::this_thread::get_id()==owner);
        if(!script.empty()) { now=script.front(); script.pop_front(); }
        return now;
    }
};
struct Entropy : model::IElectionEntropy {
    const std::thread::id owner=std::this_thread::get_id();
    bool fail=false;
    unsigned draws=0;
    bool Next64(uint64_t& out) override { CHECK(std::this_thread::get_id()==owner); ++draws; out=0; return !fail; }
};
pb::DomainResult Domain(pa::Result result) { return static_cast<pb::DomainResult>(static_cast<uint8_t>(result)); }
PartyRpcStatus Status(model::Status status) { return status==model::Status::Ok ? PartyRpcStatus::Ok : PartyRpcStatus::Unavailable; }
pb::GrantParty ToWire(const model::BoundGrantParty& v)
{ return {v.id,v.membershipEpoch,v.node,v.boot,v.leaseEpoch,v.presenceSeq}; }
model::BoundGrantParty ToModel(const pb::GrantParty& v)
{ return {v.id,v.membershipEpoch,v.node,v.boot,v.leaseEpoch,v.presenceSeq}; }
struct Evidence {
    model::State finalState;
    std::vector<bool> unchanged;
    std::vector<pa::Result> results;
    std::vector<model::Status> statuses;
    std::vector<PartyBoundRequestId> correlations;
    std::vector<pb::Mutation> mutationInputs;
    unsigned mutations=0, grants=0, authorizations=0, presences=0, entropyDraws=0;
    uint64_t reboundEpoch=0, reboundSeq=0;
};
class Backend final : public IPartyAuthorityBoundBackend {
    Clock clock_;
    Entropy entropy_;
    model::PartyAuthorityV15Model model_{clock_,entropy_};
    Scenario scenario_;
    Evidence evidence_;
    void Owner() const { CHECK(std::this_thread::get_id()==clock_.owner); }
    model::ActorBinding Bind(pa::CharId actor) const {
        const auto* p=model_.PresenceOf(actor); CHECK(p);
        return {actor,p->leaseEpoch,p->sessionGen,p->presenceSeq};
    }
    model::MutationAuth Auth(pa::CharId actor,model::PeerIdentity peer,uint64_t request) const
    { return {peer,Bind(actor),request}; }
    uint64_t Acquire(pa::CharId actor,model::PeerIdentity peer) {
        model_.AddCharacter(actor); uint64_t epoch=0;
        CHECK(model_.AcquireLease(actor,peer,&epoch)==model::EnvResult::Ok); return epoch;
    }
    void Login(pa::CharId actor,model::PeerIdentity peer) {
        const auto epoch=Acquire(actor,peer); const auto result=model_.FinalizeLoginPresence({peer,actor,epoch,1});
        CHECK(result.status==model::Status::Ok && result.value.result==pa::Result::Ok && result.value.presenceSeq==1);
    }
    void Record(const AuthenticatedPeer& peer,const PartyBoundRequestId& id) {
        Owner(); CHECK(peer.node==2 && peer.boot==200);
        CHECK(peer.role==(scenario_==Scenario::Social ? ControlRole::Social : ControlRole::Map));
        evidence_.correlations.push_back(id);
    }
    void Observe(model::Status status,pa::Result result,const model::State& before,bool readonly=false,bool replayed=false) {
        evidence_.statuses.push_back(status); evidence_.results.push_back(result);
        if(readonly || replayed || status!=model::Status::Ok || result!=pa::Result::Ok) {
            evidence_.unchanged.push_back(model_.GetState()==before); CHECK(evidence_.unchanged.back());
        }
        CHECK(model_.CheckInvariants());
    }
public:
    explicit Backend(Scenario scenario) : scenario_(scenario) {
        Owner();
        if(scenario_==Scenario::Social) {
            model_.RegisterNode(2,200,model::kRoleSocial); model_.RegisterNode(10,1000,model::kRoleMap); model_.RegisterNode(20,2000,model::kRoleMap);
            Login(101,MapA); Login(102,MapB);
            const auto create=model_.Create(Auth(101,MapA,1),0); CHECK(create.value.result==pa::Result::Ok);
            const auto invite=model_.Invite(Auth(101,MapA,2),create.value.generation,102); CHECK(invite.value.result==pa::Result::Ok);
            const auto accept=model_.Accept(Auth(102,MapB,1),0,invite.value.inviteId); CHECK(accept.value.result==pa::Result::Ok);
        } else {
            model_.RegisterNode(2,200,model::kRoleMap);
            if(scenario_==Scenario::EntropyIo) {
                Login(101,Map); CHECK(model_.Create(Auth(101,Map,1),0).value.result==pa::Result::Ok);
                // R-39 Phase 0: a reconnect no longer hands off the (offline) leader, so the finalize only draws
                // entropy for a pending election; pending set as the v14 migration leaves it.
                model_.MutableStateForTest().parties[model_.PartyOf(101)].pendingElection=true;
            } else CHECK(Acquire(101,Map)==1);
        }
        CHECK(model_.CheckInvariants());
    }
    pb::MutationResult Mutate(const AuthenticatedPeer& peer,const PartyBoundRequestId& id,const pb::Mutation& request) override {
        Record(peer,id); ++evidence_.mutations; evidence_.mutationInputs.push_back(request);
        if(scenario_==Scenario::Fencing && evidence_.mutations==3) model_.SetPolicy(2,false,model::kRoleMap);
        if(scenario_==Scenario::Fencing && evidence_.mutations==4) {
            model_.SetPolicy(2,true,model::kRoleMap); evidence_.reboundEpoch=Acquire(101,Map);
            const auto receipt=model_.FinalizeLoginPresence({Map,101,evidence_.reboundEpoch,1});
            CHECK(receipt.status==model::Status::Ok && receipt.value.result==pa::Result::Ok);
            evidence_.reboundSeq=receipt.value.presenceSeq;
        }
        const auto before=model_.GetState();
        const model::MutationAuth auth{{peer.node,peer.boot},{request.who.actor,request.who.leaseEpoch,request.who.sessionGeneration,request.who.presenceSeq},request.requestId};
        model::PaResult<pa::Outcome> result;
        const auto& body=request.body;
        switch(body.op) {
        case pa::Op::Create: result=model_.Create(auth,body.expectedGeneration); break;
        case pa::Op::Invite: result=model_.Invite(auth,body.expectedGeneration,body.target); break;
        case pa::Op::Accept: result=model_.Accept(auth,body.expectedGeneration,body.inviteId); break;
        case pa::Op::Decline: result=model_.Decline(auth,body.expectedGeneration,body.inviteId); break;
        case pa::Op::Leave: result=model_.Leave(auth,body.expectedGeneration); break;
        case pa::Op::Kick: result=model_.Kick(auth,body.expectedGeneration,body.target); break;
        case pa::Op::Delegate: result=model_.Delegate(auth,body.expectedGeneration,body.target); break;
        }
        Observe(result.status,result.value.result,before,false,result.value.replayed);
        pb::MutationResult wire{Status(result.status),request,{}};
        if(result.status==model::Status::Ok) {
            const auto& v=result.value;
            wire.outcome=pb::Summary{Domain(v.result),v.replayed,v.party,v.generation,v.inviteId,v.epoch,!v.droppedInvites.empty()};
        }
        return wire;
    }
    pb::GrantResult AuthorizeGrant(const AuthenticatedPeer& peer,const PartyBoundRequestId& id,const pb::GrantRequest& request) override {
        Record(peer,id); ++evidence_.grants; const auto before=model_.GetState();
        const auto result=model_.AuthorizeGrant({peer.node,peer.boot},request.sender,request.recipient);
        Observe(result.status,result.value.result,before,true);
        pb::GrantResult wire{Status(result.status),request,{},{}};
        if(result.status==model::Status::Ok) {
            wire.result=Domain(result.value.result);
            if(result.value.result==pa::Result::Ok) {
                const auto& g=result.value.grant; wire.grant=pb::Grant{g.party,g.partyGeneration,ToWire(g.sender),ToWire(g.recipient)};
            }
        }
        return wire;
    }
    pb::AuthorizeResult AuthorizeDelivery(const AuthenticatedPeer& peer,const PartyBoundRequestId& id,const pb::AuthorizeRequest& request) override {
        Record(peer,id); ++evidence_.authorizations;
        if(scenario_==Scenario::Social && evidence_.authorizations==3) {
            const auto party=model_.PartyOf(101); const auto kick=model_.Kick(Auth(101,MapA,3),model_.Generation(party),102);
            CHECK(kick.status==model::Status::Ok && kick.value.result==pa::Result::Ok);
        }
        const auto before=model_.GetState(); const auto& g=request.grant;
        const auto result=model_.AuthorizeBoundDelivery({peer.node,peer.boot},{g.party,g.partyGeneration,ToModel(g.sender),ToModel(g.recipient)});
        Observe(result.status,result.value,before,true);
        return {Status(result.status),request,result.status==model::Status::Ok ? std::optional<pb::DomainResult>{Domain(result.value)} : std::nullopt};
    }
    pb::PresenceResult FinalizePresence(const AuthenticatedPeer& peer,const PartyBoundRequestId& id,const pb::PresenceClaim& request) override {
        Record(peer,id); ++evidence_.presences;
        if(scenario_==Scenario::ReceiptClock && evidence_.presences==3) {
            const int64_t expiry=model_.LeaseOf(101)->expiresDbMs;
            clock_.script={expiry-1,expiry};
        }
        if(scenario_==Scenario::EntropyIo) {
            CHECK(model_.ReleaseLease(101,Map,1)==model::EnvResult::Ok); CHECK(Acquire(101,Map)==2); entropy_.fail=true;
        }
        const auto before=model_.GetState();
        const auto result=model_.FinalizeLoginPresence({{peer.node,peer.boot},request.who,request.leaseEpoch,request.sessionGeneration});
        Observe(result.status,result.value.result,before,false,result.value.replayed);
        pb::PresenceResult wire{Status(result.status),request,{}};
        if(result.status==model::Status::Ok) {
            const auto& v=result.value; wire.receipt=pb::PresenceReceipt{Domain(v.result),v.presenceSeq,v.replayed,v.graceExpiredLeave};
        }
        return wire;
    }
    Evidence Finish() { Owner(); evidence_.finalState=model_.GetState(); evidence_.entropyDraws=entropy_.draws; return evidence_; }
};
template<class Client> Evidence Run(mmo_test::social_tls::Fixtures& tls,Scenario scenario,Client work) {
    const auto role=scenario==Scenario::Social ? ControlRole::Social : ControlRole::Map;
    NodeListener listener(tls.Tls(1,2000)); CHECK(listener.Listen()); const auto port=listener.BoundPort(); CHECK(port && port!=19001);
    auto worker=std::async(std::launch::async,[&] {
        Backend backend(scenario); // Model, clock, entropy and all hooks are server-worker owned.
        auto channel=listener.Accept(); CHECK(channel);
        const PartyAuthorityBoundConnectionConfig config{{1,100,7,{2,200,role},{true,true,true,true},{}},64,{}};
        const auto result=RunPartyAuthorityBoundConnection(*channel,config,&backend); CHECK(!channel->IsOpen());
        CHECK(result.finish==PartyAuthorityBoundConnectionFinish::ReceiveFailed); return backend.Finish();
    });
    auto channel=NodeChannel::Connect(tls.Tls(2,2000),"127.0.0.1",port); CHECK(channel);
    {
        PartyAuthorityBoundClient client({2,200,7,role,1,100,64,{9,1},{}},*channel);
        const auto cap=client.Negotiate(); CHECK(cap.clientError==PartyBoundClientError::None && cap.response->status==PartyRpcStatus::Ok);
        work(client); client.Close();
    }
    // The first model/backend read on the calling thread is after this join.
    const auto evidence=worker.get(); for(bool same : evidence.unchanged) CHECK(same); return evidence;
}
template<class T> const T& Wire(const PartyBoundClientReply<T>& reply) {
    CHECK(reply.clientError==PartyBoundClientError::None && reply.response); return *reply.response;
}
void Fencing(mmo_test::social_tls::Fixtures& tls) {
    const auto evidence=Run(tls,Scenario::Fencing,[](PartyAuthorityBoundClient& client) {
        const auto presence=client.FinalizePresence({7,101,1,31}); CHECK(Wire(presence).receipt->presenceSeq==1 && !Wire(presence).receipt->replayed);
        const pb::Mutation request{7,{101,1,31,1},1,{pa::Op::Create,0,0,0}};
        const auto first=client.Mutate(request); CHECK(Wire(first).outcome->result==pb::DomainResult::Ok && !Wire(first).outcome->replayed);
        const auto repeated=client.Mutate(request); CHECK(Wire(repeated).outcome->result==pb::DomainResult::Ok && Wire(repeated).outcome->replayed);
        const auto revoked=client.Mutate(request); CHECK(Wire(revoked).outcome->result==pb::DomainResult::PeerUnauthorized && !Wire(revoked).outcome->replayed);
        CHECK(client.SelectedSchema()==2 && !revoked.unconfirmedWrite);
        const auto stale=client.Mutate(request); CHECK(Wire(stale).outcome->result==pb::DomainResult::LeaseNotOwner);
        auto explicitBinding=request; explicitBinding.who={101,2,1,2}; explicitBinding.body={pa::Op::Leave,0,0,Wire(first).outcome->generation};
        const auto current=client.Mutate(explicitBinding); CHECK(Wire(current).outcome->result==pb::DomainResult::Ok && !Wire(current).outcome->replayed);
    });
    CHECK(evidence.mutations==5 && evidence.presences==1 && evidence.reboundEpoch==2 && evidence.reboundSeq==2);
    CHECK(evidence.mutationInputs[0].requestId==evidence.mutationInputs[1].requestId && evidence.correlations[1].lo!=evidence.correlations[2].lo);
    CHECK(evidence.mutationInputs[3].who.leaseEpoch==1 && evidence.mutationInputs[4].who.leaseEpoch==2);
    CHECK(evidence.finalState.presence.at(101).presenceSeq==2 && evidence.finalState.memberOf.count(101)==0);
}
void Social(mmo_test::social_tls::Fixtures& tls) {
    const auto evidence=Run(tls,Scenario::Social,[](PartyAuthorityBoundClient& client) {
        const auto query=client.AuthorizeGrant({7,101,102}); CHECK(Wire(query).result==pb::DomainResult::Ok && Wire(query).grant);
        const auto grant=*Wire(query).grant; CHECK(grant.sender.node==10 && grant.recipient.node==20);
        CHECK(Wire(client.AuthorizeDelivery({7,grant})).result==pb::DomainResult::Ok);
        auto forged=grant; forged.sender.node=2;
        CHECK(Wire(client.AuthorizeDelivery({7,forged})).result==pb::DomainResult::SessionMismatch);
        CHECK(Wire(client.AuthorizeDelivery({7,grant})).result==pb::DomainResult::RecipientNotMember);
        const auto removed=client.AuthorizeGrant({7,101,102}); CHECK(Wire(removed).result==pb::DomainResult::RecipientNotMember && !Wire(removed).grant);
    });
    CHECK(evidence.grants==2 && evidence.authorizations==3 && evidence.finalState.memberOf.count(102)==0);
    CHECK(evidence.finalState.presence.at(101).node==10 && evidence.finalState.presence.at(102).node==20);
}
void Receipt(mmo_test::social_tls::Fixtures& tls) {
    const auto evidence=Run(tls,Scenario::ReceiptClock,[](PartyAuthorityBoundClient& client) {
        const pb::PresenceClaim claim{7,101,1,1}; const auto first=client.FinalizePresence(claim);
        CHECK(Wire(first).receipt->result==pb::DomainResult::Ok && Wire(first).receipt->presenceSeq==1 && !Wire(first).receipt->replayed);
        const auto replay=client.FinalizePresence(claim); CHECK(Wire(replay).receipt->replayed && !Wire(replay).receipt->graceExpiredLeave);
        auto next=claim; next.sessionGeneration=2; const auto expired=client.FinalizePresence(next);
        const auto& result=*Wire(expired).receipt;
        CHECK(result.result==pb::DomainResult::LeaseExpired && result.presenceSeq==0 && !result.replayed && !result.graceExpiredLeave && !expired.unconfirmedWrite);
    });
    CHECK(evidence.presences==3 && evidence.finalState.presence.at(101).presenceSeq==1 && evidence.unchanged.size()==2);
}
void EntropyIo(mmo_test::social_tls::Fixtures& tls) {
    const auto evidence=Run(tls,Scenario::EntropyIo,[](PartyAuthorityBoundClient& client) {
        const auto result=client.FinalizePresence({7,101,2,1}); CHECK(Wire(result).status==PartyRpcStatus::Unavailable && !Wire(result).receipt && result.unconfirmedWrite);
    });
    CHECK(evidence.presences==1 && evidence.statuses[0]==model::Status::Io && evidence.entropyDraws==1);
    CHECK(evidence.unchanged.size()==1 && evidence.finalState.presence.at(101).presenceSeq==1);
    // The fixture can inspect model rollback; an Unavailable RPC consumer cannot
    // infer rollback or resend its unknown write without a durable contract.
}
}
int main() {
    try {
        mmo_test::social_tls::Fixtures tls; Fencing(tls); Social(tls); Receipt(tls); EntropyIo(tls);
        std::printf("party_authority_model_rpc_tests: %u checks PASS actual mTLS + accepted pure model (test mapping; no production DAL)\n",checks.load());
    } catch(const std::exception& error) { std::fprintf(stderr,"model RPC test: %s\n",error.what()); return 1; }
}
