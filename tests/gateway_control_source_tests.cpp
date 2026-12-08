#include "GatewayControlSource.h"
#include "RegistryDaemon.h"
#include "RegistryDaemonTlsFixture.h"
#ifndef ASIO_STANDALONE
#define ASIO_STANDALONE
#endif
#include <asio.hpp>

#include <atomic>
#include <cstdio>
#include <mutex>
#include <map>
#include <stdexcept>
#include <thread>

using namespace mmo::services;
using Fixtures=mmo_test::registry_daemon_tls::Fixtures;
using Clock=RegistryControlClient::Clock;
#define CHECK(c) do { if (!(c)) throw std::runtime_error(std::string("line ")+std::to_string(__LINE__)+": " #c); } while(false)
namespace {
uint64_t Now() { return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count()); }
struct Call { ControlType type; AuthenticatedPeer peer; RegistryRequestId id; std::vector<uint8_t> payload; };
struct State {
    struct RegionReply {
        WireStatus status=WireStatus::Ok;
        uint32_t delay=0;
        uint64_t epoch=1,sequence=10;
    };
    std::mutex mutex;
    WireStatus registration=WireStatus::Ok,heartbeat=WireStatus::Ok,resolve=WireStatus::Ok;
    uint32_t heartbeatDelayOnce=0,resolveDelayOnce=0,resolveDelayAlways=0;
    uint16_t endpointPort=9002;
    bool poisonedDelayedResolve=false;
    std::atomic<unsigned> heartbeatEntered{0},resolveEntered{0};
    std::vector<Call> calls;
    std::map<uint64_t,RegionReply> regionReplies;
    std::vector<Call> Calls(ControlType type)
    {
        std::lock_guard<std::mutex> lock(mutex); std::vector<Call> result;
        for (const auto& call:calls) if (call.type==type) result.push_back(call);
        return result;
    }
};
ServiceEndpoint Endpoint(uint16_t port=9003)
{ ServiceEndpoint e; e.family=4; e.port=port; e.address[0]=127; e.address[3]=1; return e; }
class Backend final:public IRegistryBackend {
public:
    explicit Backend(std::shared_ptr<State> state):state_(std::move(state)) {}
    RegisterNodeResult Register(const AuthenticatedPeer& peer,const RegistryRequestId& id,const RegisterNode& value) override
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->calls.push_back({ControlType::RegisterNode,peer,id,EncodeControl(value)});
        return {state_->registration,state_->registration==WireStatus::Ok?std::optional<uint64_t>{17}:std::nullopt};
    }
    HeartbeatResult Heartbeat(const AuthenticatedPeer& peer,const RegistryRequestId& id,const mmo::services::Heartbeat& value) override
    {
        uint32_t delay; WireStatus status;
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            state_->calls.push_back({ControlType::Heartbeat,peer,id,EncodeControl(value)});
            delay=state_->heartbeatDelayOnce; state_->heartbeatDelayOnce=0; status=state_->heartbeat;
        }
        ++state_->heartbeatEntered;
        if (delay) std::this_thread::sleep_for(std::chrono::milliseconds(delay));
        return {status};
    }
    ResolveRegionResult Resolve(const AuthenticatedPeer& peer,const RegistryRequestId& id,uint64_t,const ResolveRegion& value) override
    {
        uint32_t delay; WireStatus status; bool poison; uint16_t port;
        uint64_t epoch=1,sequence=10;
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            state_->calls.push_back({ControlType::ResolveRegion,peer,id,EncodeControl(value)});
            delay=state_->resolveDelayOnce ? state_->resolveDelayOnce : state_->resolveDelayAlways;
            state_->resolveDelayOnce=0; status=state_->resolve; port=state_->endpointPort;
            poison=state_->poisonedDelayedResolve && delay!=0;
            const auto policy=state_->regionReplies.find(value.region.map);
            if (policy!=state_->regionReplies.end()) {
                delay=policy->second.delay; status=policy->second.status;
                epoch=policy->second.epoch; sequence=policy->second.sequence;
            }
        }
        ++state_->resolveEntered;
        if (delay) std::this_thread::sleep_for(std::chrono::milliseconds(delay));
        ResolveRegionResult result; result.region=value.region; result.status=status;
        if (status==WireStatus::Ok)
        {
            result.ownerNode=2; result.ownerBoot=200; result.ownerEpoch=poison?99:epoch;
            result.committedSequence=poison?999:sequence; result.endpoint=Endpoint(port);
            result.ready=true; result.leaseRemainingMs=2000; result.proofRemainingMs=1800;
        }
        return result;
    }
private: std::shared_ptr<State> state_;
};
std::unique_ptr<RegistryDaemon> Daemon(Fixtures& fixtures,const std::shared_ptr<State>& state,uint32_t idle=1000)
{
    RegistryDaemonConfig cfg; cfg.tls=fixtures.Tls(1,idle);
    cfg.peers={{3,ControlRole::Gateway,{true,true,true}}}; cfg.maxWorkers=1; cfg.maxQueued=4;
    cfg.backendOpener=[state](std::string&) { return std::make_unique<Backend>(state); };
    std::string error; auto daemon=RegistryDaemon::Start(cfg,error); CHECK(daemon && error.empty()); return daemon;
}
GatewayControlSourceConfig Config(Fixtures& fixtures,uint16_t port)
{
    GatewayControlSourceConfig cfg;
    cfg.registry.tls=fixtures.Tls(3,800); cfg.registry.port=port;
    cfg.registry.registration={ControlRole::Gateway,Endpoint(),256};
    cfg.registry.requestNamespaceHi=1001; cfg.registry.rpcTimeoutMs=600;
    cfg.region={1,1,1}; cfg.routeRequestNamespaceHi=2001;
    cfg.startupWaitMs=1500; cfg.heartbeatIntervalMs=200; cfg.heartbeatRetryMs=30;
    cfg.heartbeatFailAfterMs=1200; cfg.resolveTimeoutMs=400; cfg.refreshLeadMs=100;
    cfg.routeSafetyMarginMs=20; cfg.maxQueued=1; cfg.maxResults=1;
    return cfg;
}
template<class Predicate> void Until(Predicate predicate,uint32_t timeout=2500)
{
    const auto deadline=Clock::now()+std::chrono::milliseconds(timeout);
    while (!predicate()) { CHECK(Clock::now()<deadline); std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
}
GatewayRoute Ready(GatewayControlSource& source,uint32_t timeout=2500)
{
    std::optional<GatewayRoute> route;
    Until([&] { const auto now=Now(); source.Poll(now); CHECK(!source.IsRefused()); route=source.Lookup(now); return route.has_value(); },timeout);
    return *route;
}
GatewayRoute Ready(GatewayControlSource& source,const ControlRegion& region,uint32_t timeout=2500)
{
    std::optional<GatewayRoute> route;
    Until([&] { const auto now=Now(); source.Poll(now); CHECK(!source.IsRefused()); route=source.Lookup(region,now); return route.has_value(); },timeout);
    return *route;
}
void GatewayRoleAndExactTransportInvalidation(Fixtures& fixtures)
{
    auto state=std::make_shared<State>(); auto daemon=Daemon(fixtures,state);
    GatewayControlSource source(Config(fixtures,daemon->BoundPort()));
    CHECK(!source.Lookup(Now()));
    const auto route=Ready(source); CHECK(route.ownerNode==2 && route.ownerBoot==200 && route.ownerEpoch==1);
    CHECK(source.GetStats().heartbeatConfirmed);
    for (const auto& call:state->Calls(ControlType::RegisterNode))
    {
        CHECK(call.peer.node==3 && call.peer.boot==300 && call.peer.role==ControlRole::Gateway);
        ControlMessage value; CHECK(DecodeControl(static_cast<uint16_t>(ControlType::RegisterNode),call.payload,value));
        CHECK(std::get<RegisterNode>(value).role==ControlRole::Gateway);
    }
    source.TransportFailed(route,Now()); CHECK(!source.Lookup(Now()));
    const auto replacement=Ready(source); CHECK(replacement.revision!=route.revision);
    source.TransportFailed(route,Now());
    const auto current=source.Lookup(Now()); CHECK(current && current->revision==replacement.revision);
    auto latest=*current;
    for (unsigned attempt=0;attempt<5;++attempt)
    {
        source.TransportFailed(latest,Now());
        const auto next=Ready(source); CHECK(next.revision!=latest.revision);
        latest=next;
    }
    source.RequestStop(); CHECK(!source.Lookup(Now()));
    source.Stop(); CHECK(source.GetStats().stopped && !source.IsRefused()); daemon->Stop();
}
void FirstHeartbeatGateAndBoundedIo(Fixtures& fixtures)
{
    auto state=std::make_shared<State>(); state->heartbeatDelayOnce=150;
    auto daemon=Daemon(fixtures,state); auto cfg=Config(fixtures,daemon->BoundPort());
    GatewayControlSource source(cfg);
    Until([&] { return state->heartbeatEntered.load()!=0; });
    const auto began=Clock::now();
    for (unsigned i=0;i<500;++i) { const auto now=Now(); source.Poll(now); CHECK(!source.Lookup(now)); }
    CHECK(Clock::now()-began<std::chrono::milliseconds(100)); // no blocking RPC on data IO
    CHECK(state->resolveEntered.load()==0);
    CHECK(Ready(source).ownerEpoch==1);
    const auto stats=source.GetStats(); CHECK(stats.peakQueued<=cfg.maxQueued && stats.peakResults<=cfg.maxResults);
    source.Stop(); daemon->Stop();
}
void ShortIdleReconnectKeepsCounters(Fixtures& fixtures)
{
    auto state=std::make_shared<State>(); auto daemon=Daemon(fixtures,state,300);
    auto cfg=Config(fixtures,daemon->BoundPort()); cfg.heartbeatIntervalMs=700; cfg.heartbeatRetryMs=60;
    cfg.heartbeatFailAfterMs=3000; GatewayControlSource source(cfg); Ready(source);
    Until([&] {
        const auto now=Now(); source.Poll(now); CHECK(!source.IsRefused());
        return state->Calls(ControlType::Heartbeat).size()>=3;
    },2500);
    const auto registrations=state->Calls(ControlType::RegisterNode); CHECK(registrations.size()>=3);
    for (const auto& call:registrations)
        CHECK(call.id.hi==registrations.front().id.hi && call.id.lo==registrations.front().id.lo && call.payload==registrations.front().payload);
    uint64_t counter=1;
    for (const auto& call:state->Calls(ControlType::Heartbeat))
    {
        ControlMessage message; CHECK(DecodeControl(static_cast<uint16_t>(ControlType::Heartbeat),call.payload,message));
        CHECK(std::get<mmo::services::Heartbeat>(message).counter==counter++);
    }
    source.Stop(); daemon->Stop();
}
void MapMissIsNotGatewayRefusal(Fixtures& fixtures)
{
    auto state=std::make_shared<State>(); state->resolve=WireStatus::NotOwner;
    auto daemon=Daemon(fixtures,state); GatewayControlSource source(Config(fixtures,daemon->BoundPort()));
    Until([&] { const auto now=Now(); source.Poll(now); CHECK(!source.Lookup(now) && !source.IsRefused()); return state->resolveEntered.load()!=0; });
    { std::lock_guard<std::mutex> lock(state->mutex); state->resolve=WireStatus::Ok; }
    Ready(source);
    { std::lock_guard<std::mutex> lock(state->mutex); state->heartbeat=WireStatus::Unauthorized; }
    Until([&] { source.Poll(Now()); return source.IsRefused(); });
    CHECK(!source.Lookup(Now()) && !source.GetStats().heartbeatConfirmed);
    source.Stop(); daemon->Stop();
}
void BlockedHeartbeatCannotKeepForwarding(Fixtures& fixtures)
{
    auto state=std::make_shared<State>(); auto daemon=Daemon(fixtures,state);
    auto cfg=Config(fixtures,daemon->BoundPort()); cfg.heartbeatIntervalMs=100;
    cfg.heartbeatFailAfterMs=250; cfg.registry.rpcTimeoutMs=800;
    GatewayControlSource source(cfg); Ready(source);
    { std::lock_guard<std::mutex> lock(state->mutex); state->heartbeatDelayOnce=700; }
    Until([&] { const auto now=Now(); source.Poll(now); return source.IsRefused(); },1500);
    CHECK(!source.Lookup(Now()));
    const auto began=Clock::now(); source.Stop(); CHECK(Clock::now()-began<std::chrono::milliseconds(1000));
    CHECK(!source.Lookup(Now()) && source.IsRefused());
    CHECK(!source.GetStats().heartbeatConfirmed && !source.GetStats().freshnessReferenceMs);
    daemon->Stop();
}
void LateLookupAndMailboxAreBounded(Fixtures& fixtures)
{
    auto state=std::make_shared<State>(); state->resolveDelayOnce=220; state->poisonedDelayedResolve=true;
    auto daemon=Daemon(fixtures,state); auto cfg=Config(fixtures,daemon->BoundPort());
    cfg.resolveTimeoutMs=80; cfg.heartbeatIntervalMs=500; cfg.heartbeatFailAfterMs=2000;
    GatewayControlSource source(cfg);
    Until([&] { source.Poll(Now()); return state->resolveEntered.load()!=0; });
    for (unsigned i=0;i<1000;++i) { const auto now=Now(); source.Poll(now); CHECK(!source.Lookup(now)); }
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    source.Poll(Now()); CHECK(!source.Lookup(Now()));
    const auto route=Ready(source); CHECK(route.ownerEpoch==1 && route.committedSequence==10); // late epoch99 never poisons the cache
    const auto stats=source.GetStats(); CHECK(stats.peakQueued<=1 && stats.peakResults<=1);
    source.Stop(); daemon->Stop();
}
void RefusedVsUnreachableAndConfig(Fixtures& fixtures)
{
    auto state=std::make_shared<State>(); state->registration=WireStatus::Unauthorized;
    auto daemon=Daemon(fixtures,state); GatewayControlSource denied(Config(fixtures,daemon->BoundPort()));
    Until([&] { denied.Poll(Now()); return denied.IsRefused(); }); CHECK(!denied.Lookup(Now()));
    denied.Stop(); daemon->Stop();
    auto tls=fixtures.Tls(1); tls.expectedPeerNode=3; NodeListener reserve(tls); CHECK(reserve.Listen());
    const auto port=reserve.BoundPort(); reserve.Close();
    auto cfg=Config(fixtures,port); cfg.registry.rpcTimeoutMs=100; cfg.startupWaitMs=250;
    GatewayControlSource unavailable(cfg);
    Until([&] { unavailable.Poll(Now()); CHECK(!unavailable.IsRefused() && !unavailable.Lookup(Now())); return unavailable.GetStats().stopped; },1500);
    unavailable.Stop();
    for (unsigned mutation=0;mutation<9;++mutation)
    {
        auto invalid=cfg;
        if (mutation==0) invalid.registry.registration.role=ControlRole::Map;
        if (mutation==1) invalid.routeRequestNamespaceHi=invalid.registry.requestNamespaceHi;
        if (mutation==2) invalid.maxQueued=33;
        if (mutation==3) invalid.maxResults=0;
        if (mutation==4) invalid.heartbeatRetryMs=0;
        if (mutation==5) invalid.maxRegions=0;
        if (mutation==6) invalid.maxRegions=1025;
        if (mutation==7) invalid.region.map=65536;
        if (mutation==8) invalid.region.world=UINT64_C(0x8000000000000000);
        bool rejected=false;
        try { GatewayControlSource source(invalid); }
        catch (const std::invalid_argument&) { rejected=true; }
        CHECK(rejected);
    }
}
void AuthenticatedRefusalDropsExistingRoute(Fixtures& fixtures)
{
    auto state=std::make_shared<State>(); auto daemon=Daemon(fixtures,state);
    auto cfg=Config(fixtures,daemon->BoundPort()); cfg.refreshLeadMs=1700;
    GatewayControlSource source(cfg); Ready(source);
    const ControlRegion second{1,2,1}; const auto original=Ready(source,second);
    { std::lock_guard<std::mutex> lock(state->mutex); state->regionReplies[2].status=WireStatus::RetryLater; }
    Until([&] { const auto now=Now(); source.Poll(now); CHECK(!source.IsRefused() && source.Lookup(now)); return !source.Lookup(second,now); });
    CHECK(Now()<original.expiresAtMs); // verified refusal, not natural expiry
    { std::lock_guard<std::mutex> lock(state->mutex); state->regionReplies[2].status=WireStatus::Ok; }
    CHECK(Ready(source,second).revision!=original.revision);
    source.Stop(); daemon->Stop();
}
void MultipleRegionsAndIndependentFences(Fixtures& fixtures)
{
    auto state=std::make_shared<State>(); auto daemon=Daemon(fixtures,state);
    auto cfg=Config(fixtures,daemon->BoundPort()); cfg.maxRegions=2; cfg.maxQueued=2; cfg.maxResults=2;
    cfg.heartbeatIntervalMs=500; cfg.heartbeatFailAfterMs=3000;
    GatewayControlSource source(cfg);
    const ControlRegion second{1,2,3};
    const auto first=Ready(source);
    const auto other=Ready(source,second);
    CHECK(source.Lookup(Now())->revision==first.revision);
    CHECK(other.region.map==2 && other.region.region==3);
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->regionReplies[2].epoch=2; state->regionReplies[2].sequence=20;
    }
    source.TransportFailed(other,Now());
    CHECK(!source.Lookup(second,Now()));
    CHECK(source.Lookup(Now())->revision==first.revision);
    const auto replacement=Ready(source,second);
    CHECK(replacement.ownerEpoch==2 && replacement.committedSequence==20);
    source.TransportFailed(other,Now()); // delayed old-region failure must not invalidate new authority
    CHECK(source.Lookup(second,Now())->revision==replacement.revision);
    CHECK(source.Lookup(Now())->revision==first.revision);
    for (const auto& invalid:std::vector<ControlRegion>{{0,1,1},{1,0,1},{1,65536,1},
            {UINT64_C(0x8000000000000000),1,1},{1,1,UINT64_C(0x8000000000000000)}})
        CHECK(!source.Lookup(invalid,Now()));
    for (uint64_t map=3;map<100;++map) CHECK(!source.Lookup({1,map,1},Now()));
    CHECK(source.GetStats().trackedRegions==2);
    CHECK(source.Lookup(Now())->revision==first.revision);
    CHECK(source.Lookup(second,Now())->revision==replacement.revision);
    CHECK(!source.IsRefused());
    source.Stop(); daemon->Stop();
}
void RegionTimeoutAndRefusalAreLocal(Fixtures& fixtures)
{
    auto state=std::make_shared<State>(); auto daemon=Daemon(fixtures,state);
    auto cfg=Config(fixtures,daemon->BoundPort()); cfg.maxQueued=2; cfg.maxResults=2;
    cfg.resolveTimeoutMs=50; cfg.heartbeatIntervalMs=500; cfg.heartbeatFailAfterMs=3000;
    GatewayControlSource source(cfg);
    const auto first=Ready(source); const ControlRegion second{1,2,7};
    { std::lock_guard<std::mutex> lock(state->mutex); state->regionReplies[2]={WireStatus::Ok,150,99,999}; }
    CHECK(!source.Lookup(second,Now()));
    Until([&] {
        source.Poll(Now()); CHECK(!source.IsRefused());
        const auto current=source.Lookup(Now());
        CHECK(current && current->revision==first.revision && current->expiresAtMs==first.expiresAtMs);
        return state->Calls(ControlType::ResolveRegion).size()>=2;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(70));
    source.Poll(Now()); CHECK(!source.Lookup(second,Now()));
    CHECK(source.Lookup(Now())->revision==first.revision);
    { std::lock_guard<std::mutex> lock(state->mutex); state->regionReplies[2]={WireStatus::NotOwner,0,1,10}; }
    Until([&] {
        const auto now=Now(); source.Poll(now); CHECK(source.Lookup(now) && !source.IsRefused());
        source.Lookup(second,now);
        return state->Calls(ControlType::ResolveRegion).size()>=3;
    });
    { std::lock_guard<std::mutex> lock(state->mutex); state->regionReplies[2]={}; }
    const auto secondRoute=Ready(source,second);
    CHECK(secondRoute.ownerEpoch==1 && secondRoute.committedSequence==10); // late epoch99 never installed
    for (const auto& call:state->Calls(ControlType::ResolveRegion)) {
        ControlMessage message;
        CHECK(DecodeControl(static_cast<uint16_t>(ControlType::ResolveRegion),call.payload,message));
        const auto region=std::get<ResolveRegion>(message).region;
        CHECK((region.map==1 && region.region==1) || (region.map==2 && region.region==7));
    }
    { std::lock_guard<std::mutex> lock(state->mutex); state->heartbeat=WireStatus::Unauthorized; }
    Until([&] { source.Poll(Now()); return source.IsRefused(); });
    CHECK(!source.Lookup(Now()) && !source.Lookup(second,Now()));
    source.Stop(); daemon->Stop();
}
void ManyRegionDemandKeepsQueuesBounded(Fixtures& fixtures)
{
    auto state=std::make_shared<State>(); auto daemon=Daemon(fixtures,state);
    auto cfg=Config(fixtures,daemon->BoundPort()); cfg.maxRegions=64; cfg.maxQueued=32;
    cfg.heartbeatIntervalMs=400; cfg.heartbeatFailAfterMs=2500;
    GatewayControlSource source(cfg); const auto original=Ready(source);
    { std::lock_guard<std::mutex> lock(state->mutex); state->resolveDelayAlways=40; }
    for (unsigned repeat=0;repeat<100;++repeat) CHECK(!source.Lookup({1,2,1},Now()));
    CHECK(source.GetStats().pendingResolves==1); // same-region demand is single-flight
    const auto began=Clock::now();
    for (uint64_t map=2;map<=100;++map) CHECK(!source.Lookup({1,map,1},Now()));
    CHECK(Clock::now()-began<std::chrono::milliseconds(100));
    auto stats=source.GetStats();
    CHECK(stats.trackedRegions==64 && stats.pendingResolves==32 && stats.queued<=32 && stats.results<=1);
    CHECK(stats.lookupOverloads>0);
    const auto before=stats.heartbeatCounter;
    Until([&] {
        source.Poll(Now()); CHECK(!source.IsRefused());
        CHECK(source.Lookup(Now()));
        stats=source.GetStats();
        CHECK(stats.peakQueued<=32 && stats.peakResults<=1 && stats.pendingResolves<=32);
        return stats.heartbeatCounter>before;
    });
    CHECK(source.Lookup(Now())->ownerEpoch==original.ownerEpoch);
    source.Stop(); daemon->Stop();
}
void ControlReadinessDoesNotRequireDefaultRoute(Fixtures& fixtures)
{
    auto state=std::make_shared<State>();
    state->resolve=WireStatus::NotOwner; state->regionReplies[2]={};
    state->heartbeat=WireStatus::RetryLater;
    auto daemon=Daemon(fixtures,state); auto cfg=Config(fixtures,daemon->BoundPort());
    GatewayControlSource source(cfg); const ControlRegion second{1,2,1};
    CHECK(!source.IsControlReady(Now())); // no first successful heartbeat yet
    { std::lock_guard<std::mutex> lock(state->mutex); state->heartbeat=WireStatus::Ok; }
    const auto other=Ready(source,second);
    CHECK(other.region.map==2 && !source.Lookup(Now()));
    CHECK(source.IsControlReady(Now()) && !source.IsRefused());
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->heartbeat=WireStatus::Unauthorized;
    }
    Until([&] { source.Poll(Now()); return source.IsRefused(); });
    CHECK(!source.IsControlReady(Now()) && !source.Lookup(second,Now()));
    source.Stop(); CHECK(!source.IsControlReady(Now())); daemon->Stop();
}
using Tcp=asio::ip::tcp;
bool Again(const asio::error_code& error)
{ return error==asio::error::would_block || error==asio::error::try_again; }
struct EchoTarget {
    asio::io_context io;
    Tcp::acceptor acceptor{io,{asio::ip::address_v4::loopback(),0}};
    std::atomic<bool> stop{false};
    std::thread worker;
    EchoTarget()
    {
        acceptor.non_blocking(true);
        worker=std::thread([this] {
            std::vector<Tcp::socket> sockets;
            while (!stop.load())
            {
                asio::error_code error; Tcp::socket incoming(io); acceptor.accept(incoming,error);
                if (!error) { incoming.non_blocking(true); sockets.push_back(std::move(incoming)); }
                for (auto& socket:sockets)
                {
                    if (!socket.is_open()) continue;
                    uint8_t value=0; const auto count=socket.read_some(asio::buffer(&value,1),error);
                    if (count)
                    {
                        const auto deadline=Clock::now()+std::chrono::seconds(1);
                        do {
                            socket.write_some(asio::buffer(&value,1),error);
                            if (Again(error)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                        } while (Again(error) && !stop.load() && Clock::now()<deadline);
                    }
                    if (error && !Again(error)) socket.close(error);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
    }
    ~EchoTarget() { stop=true; worker.join(); }
};
void Echo(Tcp::socket& socket)
{
    uint8_t value=0x5a; asio::error_code error;
    Until([&] { const auto count=socket.write_some(asio::buffer(&value,1),error); CHECK(!error || Again(error)); return count==1; });
    value=0;
    Until([&] { const auto count=socket.read_some(asio::buffer(&value,1),error); CHECK(!error || Again(error)); return count==1; });
    CHECK(value==0x5a);
}
struct RouteObservation { std::mutex mutex; std::optional<GatewayRoute> route; };
class ObservedSource final:public IGatewayRouteSource {
public:
    ObservedSource(GatewayControlSourceConfig cfg,std::shared_ptr<RouteObservation> state)
        :source_(std::move(cfg)),state_(std::move(state)) {}
    void Poll(uint64_t now) override { source_.Poll(now); }
    std::optional<GatewayRoute> Lookup(uint64_t now) override
    {
        auto result=source_.Lookup(now); std::lock_guard<std::mutex> lock(state_->mutex);
        state_->route=result; return result;
    }
    void TransportFailed(const GatewayRoute& route,uint64_t now) override { source_.TransportFailed(route,now); }
    bool IsRefused() const override { return source_.IsRefused(); }
    void RequestStop() override { source_.RequestStop(); }
private: GatewayControlSource source_; std::shared_ptr<RouteObservation> state_;
};
void LocalUnknownPreservesLiveBridgeOnlyUntilOriginalExpiry(Fixtures& fixtures)
{
    EchoTarget target;
    auto state=std::make_shared<State>(); state->endpointPort=target.acceptor.local_endpoint().port();
    auto daemon=Daemon(fixtures,state); auto cfg=Config(fixtures,daemon->BoundPort());
    cfg.heartbeatIntervalMs=700; cfg.heartbeatRetryMs=500; cfg.heartbeatFailAfterMs=4000;
    cfg.resolveTimeoutMs=80; cfg.refreshLeadMs=1600;
    auto observed=std::make_shared<RouteObservation>();
    GatewayTransportConfig transport;
    transport.pollIntervalMs=10;
    transport.routeSourceFactory=[cfg,observed](uint16_t port) mutable {
        cfg.registry.registration.endpoint.port=port;
        return std::make_unique<ObservedSource>(cfg,observed);
    };
    transport.upstreamAllowed=[port=state->endpointPort](const GatewayRoute& route) {
        return route.ownerNode==2 && route.endpoint.port==port;
    };
    std::string error; auto gateway=GatewayTransport::Start(transport,error); CHECK(gateway && error.empty());
    Until([&] { return gateway->Stats().ready; });
    GatewayRoute original;
    { std::lock_guard<std::mutex> lock(observed->mutex); CHECK(observed->route); original=*observed->route; }
    asio::io_context io; Tcp::socket client(io);
    client.connect({asio::ip::address_v4::loopback(),gateway->BoundPort()}); client.non_blocking(true);
    Echo(client);
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->resolveDelayAlways=250; state->poisonedDelayedResolve=true;
    }
    Until([&] { return state->resolveEntered.load()>=2; });
    std::this_thread::sleep_for(std::chrono::milliseconds(120)); // RPC80 exhausted, late reply still blocked
    {
        std::lock_guard<std::mutex> lock(observed->mutex); CHECK(observed->route);
        CHECK(observed->route->revision==original.revision && observed->route->expiresAtMs==original.expiresAtMs);
    }
    CHECK(gateway->Stats().active==1 && gateway->Stats().routeClosures==0); Echo(client);
    while (Now()+100<original.expiresAtMs)
    {
        Echo(client); CHECK(gateway->Stats().active==1);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    Until([&] { return gateway->Stats().active==0; },1000);
    CHECK(Now()>=original.expiresAtMs && gateway->Stats().routeClosures>0);
    Until([&] { uint8_t byte=0; asio::error_code readError; client.read_some(asio::buffer(&byte,1),readError); return readError && !Again(readError); });
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->resolveDelayAlways=0; state->poisonedDelayedResolve=false;
    }
    Until([&] { return gateway->Stats().ready; },3000);
    {
        std::lock_guard<std::mutex> lock(observed->mutex); CHECK(observed->route);
        CHECK(observed->route->ownerEpoch==1 && observed->route->revision!=original.revision);
    }
    Tcp::socket recovered(io); recovered.connect({asio::ip::address_v4::loopback(),gateway->BoundPort()});
    recovered.non_blocking(true); Echo(recovered);
    gateway->Stop(); daemon->Stop();
}
} // namespace
int main()
{
    try
    {
        Fixtures fixtures;
        GatewayRoleAndExactTransportInvalidation(fixtures);
        FirstHeartbeatGateAndBoundedIo(fixtures);
        ShortIdleReconnectKeepsCounters(fixtures);
        MapMissIsNotGatewayRefusal(fixtures);
        BlockedHeartbeatCannotKeepForwarding(fixtures);
        LateLookupAndMailboxAreBounded(fixtures);
        RefusedVsUnreachableAndConfig(fixtures);
        AuthenticatedRefusalDropsExistingRoute(fixtures);
        MultipleRegionsAndIndependentFences(fixtures);
        RegionTimeoutAndRefusalAreLocal(fixtures);
        ManyRegionDemandKeepsQueuesBounded(fixtures);
        ControlReadinessDoesNotRequireDefaultRoute(fixtures);
        LocalUnknownPreservesLiveBridgeOnlyUntilOriginalExpiry(fixtures);
        std::puts("gateway_control_source_tests: PASS 13 actual mTLS control scenarios (bounded multi-region mock Registry authority; actual bounded TCP bridge; no DB/HA)");
        return 0;
    }
    catch (const std::exception& error) { std::fprintf(stderr,"gateway_control_source_tests: %s\n",error.what()); return 1; }
}
