#include "RegistryControlClient.h"
#include "RegistryDaemon.h"
#include "RegistryDaemonTlsFixture.h"

#include <atomic>
#include <chrono>
#include <string>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <mutex>
#include <stdexcept>
#include <thread>

using namespace mmo::services;
using Fixtures = mmo_test::registry_daemon_tls::Fixtures;
using Clock = RegistryControlClient::Clock;
static unsigned checks = 0;
#define CHECK(condition) do { if (!(condition)) throw std::runtime_error( \
    std::string("line ") + std::to_string(__LINE__) + ": " #condition); } while (false)

namespace {
ServiceEndpoint Endpoint()
{
    ServiceEndpoint endpoint; endpoint.family = 4; endpoint.port = 9002;
    endpoint.address[0] = 127; endpoint.address[3] = 1;
    return endpoint;
}
RegistryControlClientConfig Config(Fixtures& fixtures, uint16_t port, uint64_t name = 111)
{
    RegistryControlClientConfig config;
    config.tls = fixtures.Tls(2, 1200); config.port = port;
    config.registration = {ControlRole::Map, Endpoint(), 100};
    // R-54 tail: 3000 (was 1000). The client caps its TLS handshake at min(tls 1200, remaining/2), so 1000
    // left 500 ms, which 4 parallel copies + 16-core burn exceeded in ~1-2% of setup connects (#189/#190,
    // full-after-fail-63/119/139). Scenarios whose property is the deadline itself set rpcTimeoutMs explicitly.
    config.requestNamespaceHi = name; config.rpcTimeoutMs = 3000;
    return config;
}
ResolveRegion Query() { return {{1,2,3}}; }
uint64_t SteadyMs()
{ return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count()); }
ResolveRegionResult Route(const ResolveRegion& query)
{
    ResolveRegionResult result;
    result.region = query.region; result.ownerNode = 5; result.ownerBoot = 6;
    result.ownerEpoch = 7; result.committedSequence = 8; result.endpoint = Endpoint();
    result.ready = true; result.leaseRemainingMs = 2000; result.proofRemainingMs = 1500;
    return result;
}
struct Trace { ControlType type; AuthenticatedPeer peer; RegistryRequestId id; std::vector<uint8_t> payload; };
struct State {
    std::mutex mutex;
    uint64_t epoch = 17;
    WireStatus registration = WireStatus::Ok, heartbeat = WireStatus::Ok, resolve = WireStatus::Ok;
    bool retryHeartbeatOnce = false;
    std::vector<Trace> trace;
    std::vector<Trace> Snapshot()
    { std::lock_guard<std::mutex> guard(mutex); return trace; }
};
// Stateful scripted outcomes only. Does not implement persistent registration,
// counter dedup, admission, lease or readiness authority.
class Backend : public IRegistryBackend {
public:
    explicit Backend(std::shared_ptr<State> state) : state_(std::move(state)) {}
    RegisterNodeResult Register(const AuthenticatedPeer& peer, const RegistryRequestId& id, const RegisterNode& value) override
    {
        std::lock_guard<std::mutex> guard(state_->mutex);
        state_->trace.push_back({ControlType::RegisterNode, peer, id, EncodeControl(value)});
        return {state_->registration, state_->registration == WireStatus::Ok ? std::optional<uint64_t>{state_->epoch} : std::nullopt};
    }
    HeartbeatResult Heartbeat(const AuthenticatedPeer& peer, const RegistryRequestId& id, const mmo::services::Heartbeat& value) override
    {
        std::lock_guard<std::mutex> guard(state_->mutex);
        state_->trace.push_back({ControlType::Heartbeat, peer, id, EncodeControl(value)});
        if (state_->retryHeartbeatOnce) { state_->retryHeartbeatOnce = false; return {WireStatus::RetryLater}; }
        return {state_->heartbeat};
    }
    ResolveRegionResult Resolve(const AuthenticatedPeer& peer, const RegistryRequestId& id, uint64_t,
        const ResolveRegion& value) override
    {
        std::lock_guard<std::mutex> guard(state_->mutex);
        state_->trace.push_back({ControlType::ResolveRegion, peer, id, EncodeControl(value)});
        if (state_->resolve == WireStatus::Ok) return Route(value);
        ResolveRegionResult result; result.status = state_->resolve; result.region = value.region;
        return result;
    }
private:
    std::shared_ptr<State> state_;
};
std::unique_ptr<RegistryDaemon> Daemon(Fixtures& fixtures, const std::shared_ptr<State>& state, uint32_t tlsTimeoutMs = 1200)
{
    RegistryDaemonConfig config;
    config.tls = fixtures.Tls(1, tlsTimeoutMs);
    config.peers = {{2, ControlRole::Map, {true,true,true}}};
    config.maxWorkers = 1; config.maxQueued = 4; config.maxRequests = 64;
    config.backendOpener = [state](std::string&) { return std::make_unique<Backend>(state); };
    std::string error;
    auto daemon = RegistryDaemon::Start(config, error);
    CHECK(daemon && error.empty() && daemon->BoundPort());
    return daemon;
}
std::vector<Trace> Calls(const std::shared_ptr<State>& state, ControlType type)
{
    auto calls = state->Snapshot();
    calls.erase(std::remove_if(calls.begin(), calls.end(), [type](const Trace& item) { return item.type != type; }), calls.end());
    return calls;
}
void SameIdAndPayload(const Trace& a, const Trace& b)
{ CHECK(a.id.hi == b.id.hi && a.id.lo == b.id.lo && a.payload == b.payload); }

void PersistentFlowAndCoreAdapter(Fixtures& fixtures)
{
    auto state = std::make_shared<State>(); auto daemon = Daemon(fixtures, state);
    RegistryControlClient client(Config(fixtures, daemon->BoundPort()));
    CHECK(!client.IsConnected() && !client.IsRefused() && client.RegistrationEpoch() == 0);
    CHECK(client.Register().registrationEpoch == uint64_t{17});
    CHECK(client.IsConnected() && client.RegistrationEpoch() == 17);
    CHECK(client.Register().registrationEpoch == uint64_t{17});
    const auto coreRegistration = client.Register(2,200,{"127.0.0.1",9002},100);
    CHECK(coreRegistration.status == mmo::core::RegStatus::Ok);
    CHECK(coreRegistration.freshnessReferenceMs == client.LastRegistrationFreshnessReferenceMs() && coreRegistration.freshnessReferenceMs);
    const auto registered = Calls(state, ControlType::RegisterNode);
    CHECK(registered.size() == 3);
    SameIdAndPayload(registered[0],registered[1]); SameIdAndPayload(registered[0],registered[2]);
    CHECK(registered[0].id.hi == 111 && registered[0].id.lo == 1);
    CHECK(client.Register(3,200,{"127.0.0.1",9002},100).status == mmo::core::RegStatus::Refused);
    CHECK(client.Register(2,201,{"127.0.0.1",9002},100).status == mmo::core::RegStatus::Refused);
    CHECK(client.Register(2,200,{"127.0.0.1",9003},100).status == mmo::core::RegStatus::Refused);
    CHECK(client.Register(2,200,{"127.0.0.1",9002},101).status == mmo::core::RegStatus::Refused);
    CHECK(Calls(state,ControlType::RegisterNode).size() == 3);
    CHECK(client.Heartbeat(mmo::services::Heartbeat{17,1,10,5,7,true,false}).status == WireStatus::Ok);
    const auto route = client.Resolve(Query());
    CHECK(route.status == WireStatus::Ok && route.region.region == 3 && route.ownerEpoch == uint64_t{7});
    CHECK(client.LastResolveAuthenticated());
    CHECK(client.Resolve(ResolveRegion{{0,2,3}}).status == WireStatus::InvalidInput);
    CHECK(!client.LastResolveAuthenticated());
    client.Close();
    CHECK(!client.IsConnected() && client.RegistrationEpoch() == 17);
    CHECK(client.Heartbeat(mmo::services::Heartbeat{17,2,11,6,8,true,false}).status == WireStatus::Ok);
    CHECK(Calls(state,ControlType::RegisterNode).size() == 4);
    CHECK(client.Heartbeat().status == mmo::core::RegStatus::Ok);
    client.Close();
    CHECK(client.Heartbeat().status == mmo::core::RegStatus::Ok);
    const auto heartbeats = Calls(state,ControlType::Heartbeat);
    CHECK(heartbeats.size() == 4);
    for (size_t index = 0; index < heartbeats.size(); ++index)
    {
        CHECK(heartbeats[index].peer.node == 2 && heartbeats[index].peer.boot == 200 && heartbeats[index].peer.role == ControlRole::Map);
        ControlMessage message;
        CHECK(DecodeControl(static_cast<uint16_t>(ControlType::Heartbeat),heartbeats[index].payload,message));
        CHECK(std::get<mmo::services::Heartbeat>(message).counter == index + 1);
    }
    for (const auto& call : Calls(state,ControlType::RegisterNode)) SameIdAndPayload(registered[0],call);
    client.Close(); daemon->Stop(); ++checks;
}

void StickyRevocationAndEpochPin(Fixtures& fixtures)
{
    for (const auto status : {WireStatus::Unauthorized,WireStatus::StaleEpoch})
    {
        auto state = std::make_shared<State>(); state->registration = status;
        auto daemon = Daemon(fixtures,state); RegistryControlClient client(Config(fixtures,daemon->BoundPort(),200));
        CHECK(client.Register().status == status && client.IsRefused() && !client.IsConnected());
        { std::lock_guard<std::mutex> guard(state->mutex); state->registration = WireStatus::Ok; }
        CHECK(client.Register().status == status);
        CHECK(client.Heartbeat(mmo::services::Heartbeat{17,1,0,0,0,true,false}).status == status);
        CHECK(client.Resolve(Query()).status == status);
        CHECK(Calls(state,ControlType::RegisterNode).size() == 1);
        daemon->Stop();
    }
    {
        auto state = std::make_shared<State>(); auto daemon = Daemon(fixtures,state);
        RegistryControlClient client(Config(fixtures,daemon->BoundPort(),201));
        CHECK(client.Register().status == WireStatus::Ok);
        { std::lock_guard<std::mutex> guard(state->mutex); state->heartbeat = WireStatus::Unauthorized; }
        CHECK(client.Heartbeat().status == mmo::core::RegStatus::Refused && client.IsRefused());
        CHECK(client.RegistrationEpoch() == 17 && client.Register().status == WireStatus::Unauthorized);
        CHECK(Calls(state,ControlType::RegisterNode).size() == 1);
        daemon->Stop();
    }
    {
        auto state = std::make_shared<State>(); auto daemon = Daemon(fixtures,state);
        RegistryControlClient client(Config(fixtures,daemon->BoundPort(),202));
        CHECK(client.Register().status == WireStatus::Ok); client.Close();
        { std::lock_guard<std::mutex> guard(state->mutex); state->epoch = 18; }
        const auto changed = client.Register();
        CHECK(changed.status == WireStatus::StaleEpoch && !changed.registrationEpoch);
        CHECK(client.IsRefused() && client.RegistrationEpoch() == 17);
        CHECK(client.Heartbeat().status == mmo::core::RegStatus::Refused);
        daemon->Stop();
    }
    {
        auto state = std::make_shared<State>(); auto daemon = Daemon(fixtures,state);
        RegistryControlClient client(Config(fixtures,daemon->BoundPort(),203));
        CHECK(client.Register().status == WireStatus::Ok);
        { std::lock_guard<std::mutex> guard(state->mutex); state->resolve = WireStatus::NotOwner; }
        CHECK(client.Resolve(Query()).status == WireStatus::NotOwner && !client.IsRefused());
        CHECK(client.LastResolveAuthenticated());
        { std::lock_guard<std::mutex> guard(state->mutex); state->resolve = WireStatus::StaleEpoch; }
        CHECK(client.Resolve(Query()).status == WireStatus::StaleEpoch && client.IsRefused() && !client.IsConnected());
        CHECK(client.Register().status == WireStatus::StaleEpoch && Calls(state,ControlType::RegisterNode).size() == 1);
        daemon->Stop();
    }
    ++checks;
}

void PendingHeartbeatIsImmutable(Fixtures& fixtures)
{
    auto state = std::make_shared<State>(); state->retryHeartbeatOnce = true;
    auto daemon = Daemon(fixtures,state); RegistryControlClient client(Config(fixtures,daemon->BoundPort(),301));
    CHECK(client.Register().status == WireStatus::Ok);
    const mmo::services::Heartbeat original{17,1,8,9,10,true,false};
    CHECK(client.Heartbeat(original).status == WireStatus::RetryLater);
    auto changed = original; changed.players = 42;
    CHECK(client.Heartbeat(changed).status == WireStatus::Conflict);
    changed = original; changed.counter = 2;
    CHECK(client.Heartbeat(changed).status == WireStatus::Conflict);
    changed = original; changed.registrationEpoch = 18;
    CHECK(client.Heartbeat(changed).status == WireStatus::Conflict);
    CHECK(Calls(state,ControlType::Heartbeat).size() == 1);
    client.Close();
    CHECK(client.Heartbeat(original).status == WireStatus::Ok);
    const auto heartbeats = Calls(state,ControlType::Heartbeat);
    CHECK(heartbeats.size() == 2); SameIdAndPayload(heartbeats[0],heartbeats[1]);
    const auto registrations = Calls(state,ControlType::RegisterNode);
    CHECK(registrations.size() == 2); SameIdAndPayload(registrations[0],registrations[1]);
    CHECK(client.Heartbeat().status == mmo::core::RegStatus::Ok);
    ControlMessage last;
    const auto all = Calls(state,ControlType::Heartbeat);
    CHECK(DecodeControl(static_cast<uint16_t>(ControlType::Heartbeat),all.back().payload,last));
    CHECK(std::get<mmo::services::Heartbeat>(last).counter == 2);
    client.Close(); daemon->Stop(); ++checks;
}

Frame Read(NodeChannel& channel,ControlType type)
{
    Frame frame; CHECK(channel.ReceiveFrame(frame) && frame.type == static_cast<uint16_t>(type)); return frame;
}
bool Reply(NodeChannel& channel,const Frame& request,const ControlMessage& message)
{
    return channel.SendFrame(Frame{MessageTypeOf(message),request.requestHi,request.requestLo,1,100,EncodeControl(message)});
}
Frame Handshake(NodeChannel& channel)
{
    const auto hello = Read(channel,ControlType::NodeHello);
    CHECK(Reply(channel,hello,NodeHelloResult{WireStatus::Ok}));
    const auto registration = Read(channel,ControlType::RegisterNode);
    CHECK(Reply(channel,registration,RegisterNodeResult{WireStatus::Ok,17}));
    return registration;
}
void LostHeartbeatReplyReplaysAcrossTlsReconnect(Fixtures& fixtures)
{
    auto tls = fixtures.Tls(1); tls.expectedPeerNode = 2;
    NodeListener listener(tls); CHECK(listener.Listen()); const auto port = listener.BoundPort();
    Frame initialRegistration,initialHeartbeat,retryRegistration,retryHeartbeat,nextHeartbeat;
    auto server = std::async(std::launch::async,[&] {
        {
            auto channel = listener.Accept(); CHECK(channel);
            initialRegistration = Handshake(*channel);
            initialHeartbeat = Read(*channel,ControlType::Heartbeat);
            channel->Close(); // outcome unknown: deliberately drop the response only on this own connection
        }
        auto channel = listener.Accept(); CHECK(channel);
        retryRegistration = Handshake(*channel);
        retryHeartbeat = Read(*channel,ControlType::Heartbeat);
        CHECK(Reply(*channel,retryHeartbeat,HeartbeatResult{WireStatus::Ok}));
        nextHeartbeat = Read(*channel,ControlType::Heartbeat);
        CHECK(Reply(*channel,nextHeartbeat,HeartbeatResult{WireStatus::Ok}));
    });
    RegistryControlClient client(Config(fixtures,port,401));
    CHECK(client.Register().status == WireStatus::Ok);
    const mmo::services::Heartbeat value{17,9,2,3,4,true,false};
    const auto beforeFirst = SteadyMs();
    CHECK(client.Heartbeat(value).status == WireStatus::RetryLater && !client.IsConnected());
    const auto afterFirst = SteadyMs();
    CHECK(!client.LastHeartbeatFreshnessReferenceMs());
    auto changed = value; changed.draining = true;
    CHECK(client.Heartbeat(changed).status == WireStatus::Conflict);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    const auto retryStarted = SteadyMs();
    const auto replayResult = client.Heartbeat();
    CHECK(replayResult.status == mmo::core::RegStatus::Ok);
    const auto replayReference = client.LastHeartbeatFreshnessReferenceMs();
    CHECK(replayResult.freshnessReferenceMs == replayReference);
    CHECK(replayReference && *replayReference >= beforeFirst && *replayReference <= afterFirst);
    CHECK(*replayReference < retryStarted && retryStarted - *replayReference >= 100);
    CHECK(client.Heartbeat().status == mmo::core::RegStatus::Ok);
    client.Close(); server.get();
    CHECK(initialRegistration.requestHi == retryRegistration.requestHi && initialRegistration.requestLo == retryRegistration.requestLo);
    CHECK(initialRegistration.payload == retryRegistration.payload);
    CHECK(initialHeartbeat.requestHi == retryHeartbeat.requestHi && initialHeartbeat.requestLo == retryHeartbeat.requestLo);
    CHECK(initialHeartbeat.payload == retryHeartbeat.payload);
    ControlMessage decoded;
    CHECK(DecodeControl(nextHeartbeat.type,nextHeartbeat.payload,decoded));
    CHECK(std::get<mmo::services::Heartbeat>(decoded).counter == 10);
    CHECK(nextHeartbeat.requestLo != retryHeartbeat.requestLo); ++checks;
}

void CompletedHeartbeatReplayRetainsItsFirstOrigin(Fixtures& fixtures)
{
    auto tls = fixtures.Tls(1); tls.expectedPeerNode = 2;
    NodeListener listener(tls); CHECK(listener.Listen()); const auto port = listener.BoundPort();
    Frame first,repeated,retried,fresh;
    auto server = std::async(std::launch::async,[&] {
        {
            auto channel = listener.Accept(); CHECK(channel); Handshake(*channel);
            first = Read(*channel,ControlType::Heartbeat);
            CHECK(Reply(*channel,first,HeartbeatResult{WireStatus::Ok}));
            repeated = Read(*channel,ControlType::Heartbeat);
            channel->Close(); // known counter's replay loses its response
        }
        auto channel = listener.Accept(); CHECK(channel); Handshake(*channel);
        retried = Read(*channel,ControlType::Heartbeat);
        CHECK(Reply(*channel,retried,HeartbeatResult{WireStatus::Ok}));
        fresh = Read(*channel,ControlType::Heartbeat);
        CHECK(Reply(*channel,fresh,HeartbeatResult{WireStatus::Ok}));
    });
    RegistryControlClient client(Config(fixtures,port,402));
    CHECK(client.Register().status == WireStatus::Ok);
    const auto firstResult = client.Heartbeat(); CHECK(firstResult.status == mmo::core::RegStatus::Ok);
    const auto original = client.LastHeartbeatFreshnessReferenceMs(); CHECK(original);
    CHECK(firstResult.freshnessReferenceMs == original);
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    const mmo::services::Heartbeat same{17,1,0,0,0,true,false};
    CHECK(client.Heartbeat(same).status == WireStatus::RetryLater);
    CHECK(client.LastHeartbeatFreshnessReferenceMs() == original);
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    const auto retryStart = SteadyMs();
    const auto replayResult = client.Heartbeat(); CHECK(replayResult.status == mmo::core::RegStatus::Ok);
    CHECK(replayResult.freshnessReferenceMs == original);
    CHECK(client.LastHeartbeatFreshnessReferenceMs() == original);
    CHECK(retryStart - *original >= 200);
    const auto freshStarted = SteadyMs();
    const auto freshResult = client.Heartbeat(); CHECK(freshResult.status == mmo::core::RegStatus::Ok);
    const auto freshReference = client.LastHeartbeatFreshnessReferenceMs();
    CHECK(freshResult.freshnessReferenceMs == freshReference);
    CHECK(freshReference && *freshReference >= freshStarted && *freshReference > *original);
    CHECK(client.Heartbeat(same).status == WireStatus::Conflict); // lower completed counter is never a fresh operation
    auto changed = same; changed.counter = 2; changed.players = 1;
    CHECK(client.Heartbeat(changed).status == WireStatus::Conflict);
    CHECK(client.LastHeartbeatFreshnessReferenceMs() == freshReference);
    client.Close(); server.get();
    CHECK(first.requestHi == repeated.requestHi && first.requestLo == repeated.requestLo && first.payload == repeated.payload);
    CHECK(first.requestHi == retried.requestHi && first.requestLo == retried.requestLo && first.payload == retried.payload);
    CHECK(fresh.requestLo != first.requestLo);
    ControlMessage decoded;
    CHECK(DecodeControl(fresh.type,fresh.payload,decoded) && std::get<mmo::services::Heartbeat>(decoded).counter == 2);
    ++checks;
}

void RegistrationOriginStartsOnlyWhenItCouldHaveBeenSent(Fixtures& fixtures)
{
    for (const bool registerSent : {false,true})
    {
        auto tls = fixtures.Tls(1); tls.expectedPeerNode = 2;
        NodeListener listener(tls); CHECK(listener.Listen()); const auto port = listener.BoundPort();
        Frame firstRegister,nextRegister;
        auto server = std::async(std::launch::async,[&] {
            {
                auto channel = listener.Accept(); CHECK(channel);
                const auto hello = Read(*channel,ControlType::NodeHello);
                if (registerSent)
                {
                    CHECK(Reply(*channel,hello,NodeHelloResult{WireStatus::Ok}));
                    firstRegister = Read(*channel,ControlType::RegisterNode);
                }
                channel->Close(); // after only Hello, or after a possibly committed Register
            }
            auto channel = listener.Accept(); CHECK(channel); nextRegister = Handshake(*channel);
        });
        RegistryControlClient client(Config(fixtures,port,registerSent ? 404 : 403));
        const auto beforeFirst = SteadyMs();
        // R-54 tail: budgets 3000 (were 500 = 250 ms handshake cap). Both calls end on the server's close or
        // reply, not on the budget, so the size of the budget is not part of this property.
        const auto failed = client.RegisterWithBudget(2,200,{"127.0.0.1",9002},100,3000);
        CHECK(failed.status == mmo::core::RegStatus::RetryLater && !failed.freshnessReferenceMs);
        const auto afterFirst = SteadyMs();
        CHECK(!client.LastRegistrationFreshnessReferenceMs());
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        const auto retryStarted = SteadyMs();
        const auto recovered = client.RegisterWithBudget(2,200,{"127.0.0.1",9002},100,3000);
        CHECK(recovered.status == mmo::core::RegStatus::Ok);
        const auto reference = client.LastRegistrationFreshnessReferenceMs(); CHECK(reference);
        CHECK(recovered.freshnessReferenceMs == reference);
        if (registerSent)
        {
            CHECK(*reference >= beforeFirst && *reference <= afterFirst && *reference < retryStarted);
        }
        else CHECK(*reference >= retryStarted); // no earlier Register could possibly have committed
        client.Close(); server.get();
        if (registerSent)
            CHECK(firstRegister.requestHi == nextRegister.requestHi && firstRegister.requestLo == nextRegister.requestLo &&
                  firstRegister.payload == nextRegister.payload);
    }
    ++checks;
}

// R-54 tail (#189): setup Register against a real daemon. RetryLater is the product's correct answer when
// the whole-RPC budget (TLS handshake capped at half of it) runs out under host load; it says nothing about
// the property under test. Retry it a bounded number of times with the SAME client (same RequestId, so the
// daemon sees one idempotent registration); any other status fails immediately.
// `failedAttempts` lets a caller raise connection-count thresholds by the extra connections it caused.
mmo::core::RegResult SetupRegister(RegistryControlClient& client, const char* scenario, unsigned* failedAttempts = nullptr)
{
    if (failedAttempts) *failedAttempts = 0;
    for (unsigned attempt = 1;; ++attempt)
    {
        auto result = client.Register(2,200,{"127.0.0.1",9002},100);
        if (result.status != mmo::core::RegStatus::RetryLater || attempt == 10) return result;
        if (failedAttempts) ++*failedAttempts;
        std::printf("%s: setup Register attempt %u RetryLater (%s); retrying\n", scenario, attempt, result.detail.c_str());
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

void RealHeartbeatWorkerDoesNotRefreshHealthFromDelayedReplay(Fixtures& fixtures)
{
    auto tls = fixtures.Tls(1); tls.expectedPeerNode = 2;
    // R-54 tail (deterministic rewrite). Property: an Ok that answers a REPLAY of a counter carries that
    // counter's first send origin, so it must not move health past origin1 + failAfterMs. Receipt-time
    // freshness (the bug) would extend health to ~receipt + failAfterMs.
    //
    // The server records firstReadMs when it reads counter 1. The client sent counter 1 before that, so
    // origin1 <= firstReadMs, and nothing else is ever acknowledged. Hence at firstReadMs + failAfterMs the
    // correct product is stale by construction: the check below is a pure clock comparison, not a race.
    // The replay is answered at firstReadMs + kReplyAtMs, so a receipt-time mutant stays healthy until
    // >= firstReadMs + kReplyAtMs + failAfterMs: it is caught unless the main thread stalls > kReplyAtMs.
    // The earlier 200 ms budget had to cover reconnect + TLS + Hello + Register + resend under load
    // (10/150 unobservable). 3000 ms leaves ~1.8 s for that and for the reply to arrive before the cutoff.
    constexpr uint32_t kFailAfterMs = 3000, kReplyAtMs = 1200;
    for (unsigned attempt = 1;; ++attempt)
    {
        CHECK(attempt <= 10);
        NodeListener listener(tls); CHECK(listener.Listen()); const auto port = listener.BoundPort();
        std::promise<void> replaySent, release;
        auto replayReady = replaySent.get_future();
        auto released = release.get_future().share();
        std::atomic<uint64_t> firstReadMs{0};
        Frame firstHeartbeat,replayedHeartbeat;
        // The server never throws: any server-side failure means no replay was sent.
        auto server = std::async(std::launch::async,[&] { try {
            {
                auto channel = listener.Accept(); if (!channel) return; Handshake(*channel);
                firstHeartbeat = Read(*channel,ControlType::Heartbeat);
                firstReadMs = SteadyMs();
                channel->Close(); // the first counter may have committed, but its response is lost
            }
            auto channel = listener.Accept();
            if (!channel) return; // inconclusive: the worker fail-stopped before it reconnected
            Handshake(*channel);
            replayedHeartbeat = Read(*channel,ControlType::Heartbeat);
            const auto replyAt = std::chrono::steady_clock::time_point(std::chrono::milliseconds(firstReadMs.load() + kReplyAtMs));
            std::this_thread::sleep_until(replyAt);
            CHECK(Reply(*channel,replayedHeartbeat,HeartbeatResult{WireStatus::Ok}));
            replaySent.set_value();
            // Newly issued counters are never acknowledged; hold the channel until the main thread is done.
            released.wait_for(std::chrono::seconds(15));
            channel->Close();
        } catch (...) {} });
        struct ReleaseOnExit {
            std::promise<void>& promise; bool done = false;
            void Release() { if (!done) { done = true; promise.set_value(); } }
            ~ReleaseOnExit() { Release(); }
        } releaseOnExit{release};
        auto config = Config(fixtures,port,405); config.rpcTimeoutMs = 2500; // the replay reply arrives ~1.2 s in
        auto client = std::make_shared<RegistryControlClient>(config);
        const auto registered = client->Register(2,200,{"127.0.0.1",9002},100);
        if (registered.status == mmo::core::RegStatus::RetryLater)
        {
            std::printf("delayed-replay: attempt %u inconclusive, setup Register RetryLater (%s)\n", attempt, registered.detail.c_str());
            client->Close(); releaseOnExit.Release(); server.get();
            continue;
        }
        CHECK(registered.status == mmo::core::RegStatus::Ok && registered.freshnessReferenceMs);
        mmo::core::RegistrationHeartbeat::Config heartbeatConfig;
        heartbeatConfig.registrar = client;
        heartbeatConfig.intervalMs = 20;
        heartbeatConfig.failAfterMs = kFailAfterMs;
        heartbeatConfig.initialReferenceMs = registered.freshnessReferenceMs;
        auto worker = mmo::core::RegistrationHeartbeat::Start(heartbeatConfig); CHECK(worker);
        if (replayReady.wait_for(std::chrono::milliseconds(kFailAfterMs + 2000)) != std::future_status::ready)
        {
            std::string early; const bool stopped = worker->ShouldFailStop(early);
            std::printf("delayed-replay: attempt %u inconclusive, no replay (worker fail-stopped=%d: %s)\n",
                        attempt, stopped ? 1 : 0, early.c_str());
            CHECK(stopped); // without a fail-stop the missing replay would be a real defect
            worker->Stop(); client->Close(); releaseOnExit.Release(); server.get();
            continue;
        }
        replayReady.get();
        const uint64_t first = firstReadMs.load(); CHECK(first);
        const uint64_t cutoff = first + kFailAfterMs; // origin1 + failAfterMs <= cutoff
        std::this_thread::sleep_until(std::chrono::steady_clock::time_point(std::chrono::milliseconds(cutoff + 1)));
        const uint64_t checkedAt = SteadyMs();
        std::string reason;
        const bool failed = worker->ShouldFailStop(reason);
        if (!failed)
            std::fprintf(stderr,"delayed-replay: healthy at +%llu ms after counter-1 read (cutoff +%u): the replay Ok refreshed health\n",
                static_cast<unsigned long long>(checkedAt - first), kFailAfterMs);
        CHECK(failed && !reason.empty());
        worker->Stop(); releaseOnExit.Release(); server.get();
        CHECK(worker->ShouldFailStop(reason)); // a late completion cannot revive a fail-stopped worker
        CHECK(firstHeartbeat.requestHi == replayedHeartbeat.requestHi && firstHeartbeat.requestLo == replayedHeartbeat.requestLo);
        CHECK(firstHeartbeat.payload == replayedHeartbeat.payload);
        client->Close(); ++checks;
        return;
    }
}

bool printIdleTimeline = false; // --only-idle-retry prints the timeline of passing runs too
void RealDaemonIdleClosureUsesFastHeartbeatRetry(Fixtures& fixtures)
{
    auto state = std::make_shared<State>();
    // The server closes each idle TLS connection before the next normal HB.
    // 300ms also leaves a reasonable loopback handshake budget on Windows.
    auto daemon = Daemon(fixtures,state,300);
    auto client = std::make_shared<RegistryControlClient>(Config(fixtures,daemon->BoundPort(),701));
    unsigned setupRetries = 0;
    const auto registered = SetupRegister(*client,"idle-retry",&setupRetries);
    CHECK(registered.status == mmo::core::RegStatus::Ok && registered.freshnessReferenceMs);
    mmo::core::RegistrationHeartbeat::Config config;
    config.registrar = client;
    // R-54: timings scaled x2 (was 1000/100/4000 with a 3 s deadline) so the pass/fail gap is in seconds,
    // not ~0.7 s. Fixed retry: counter2 at ~4.3 s; slow retry (retry == interval, the bug):
    // counter1 ~4.1 s, counter2 ~8.1 s. A 6 s deadline separates them by >= 1.7 s on both sides.
    config.intervalMs = 2000;
    config.retryIntervalMs = 100;
    config.failAfterMs = 8000;
    config.initialReferenceMs = registered.freshnessReferenceMs;
    auto worker = mmo::core::RegistrationHeartbeat::Start(config); CHECK(worker);
    const auto deadline = Clock::now() + std::chrono::milliseconds(6000);
    bool observedIdleBeforeHeartbeat = false;
    std::string reason;
    // R-54 diagnostics: a timeline of every observable change, printed if the deadline is missed.
    const auto started = Clock::now();
    std::string timeline; size_t lastHb = 0, lastReg = 0; uint64_t lastAcc = 0, lastFin = 0;
    for (;;)
    {
        CHECK(!worker->ShouldFailStop(reason));
        const auto heartbeats = Calls(state,ControlType::Heartbeat);
        const auto regs = Calls(state,ControlType::RegisterNode).size();
        const auto stats = daemon->Stats();
        if (heartbeats.size() != lastHb || regs != lastReg || stats.accepted != lastAcc || stats.finished != lastFin)
        {
            lastHb = heartbeats.size(); lastReg = regs; lastAcc = stats.accepted; lastFin = stats.finished;
            timeline += " [" + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count()) +
                "ms hb=" + std::to_string(lastHb) + " reg=" + std::to_string(lastReg) + " acc=" + std::to_string(lastAcc) +
                " fin=" + std::to_string(lastFin) + "]";
        }
        if (heartbeats.empty() && stats.finished >= 1 + setupRetries) observedIdleBeforeHeartbeat = true;
        if (heartbeats.size() >= 2) break;
        if (Clock::now() >= deadline) { std::fprintf(stderr,"idle-retry timeline:%s\n",timeline.c_str()); std::fflush(stderr); }
        CHECK(Clock::now() < deadline);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (printIdleTimeline) std::printf("idle-retry timeline:%s\n",timeline.c_str());
    // Fast retry yields counter1 at ~2.1s and counter2 at ~4.3s. Waiting the
    // full normal interval after each closed socket would not yield counter2
    // until ~8s, even though the larger health budget alone could hide the bug.
    CHECK(observedIdleBeforeHeartbeat);
    CHECK(daemon->Stats().accepted >= 3 + setupRetries);
    const auto registrations = Calls(state,ControlType::RegisterNode);
    const auto heartbeats = Calls(state,ControlType::Heartbeat);
    CHECK(registrations.size() >= 3 && heartbeats.size() >= 2);
    for (const auto& registration : registrations) SameIdAndPayload(registrations.front(),registration);
    uint64_t expectedCounter = 1;
    for (const auto& heartbeat : heartbeats)
    {
        ControlMessage message;
        CHECK(DecodeControl(static_cast<uint16_t>(ControlType::Heartbeat),heartbeat.payload,message));
        CHECK(std::get<mmo::services::Heartbeat>(message).counter == expectedCounter++);
        CHECK(heartbeat.peer.node == 2 && heartbeat.peer.boot == 200 && heartbeat.peer.role == ControlRole::Map);
    }
    worker->Stop(); // no concurrent client reads below
    CHECK(!worker->ShouldFailStop(reason));
    const auto reference = client->LastHeartbeatFreshnessReferenceMs();
    CHECK(reference && *reference > *registered.freshnessReferenceMs && SteadyMs() - *reference < config.failAfterMs);
    client->Close(); daemon->Stop(); ++checks;
}

void CorrelationAndMalformedProviderReplies(Fixtures& fixtures)
{
    for (unsigned mutation = 0; mutation < 6; ++mutation)
    {
        auto tls = fixtures.Tls(1); tls.expectedPeerNode = 2;
        NodeListener listener(tls); CHECK(listener.Listen()); const auto port = listener.BoundPort();
        auto server = std::async(std::launch::async,[&] {
            auto channel = listener.Accept(); CHECK(channel);
            const auto hello = Read(*channel,ControlType::NodeHello);
            CHECK(Reply(*channel,hello,NodeHelloResult{WireStatus::Ok}));
            const auto request = Read(*channel,ControlType::RegisterNode);
            Frame response{static_cast<uint16_t>(ControlType::RegisterNodeResult),request.requestHi,request.requestLo,1,100,
                EncodeControl(RegisterNodeResult{WireStatus::Ok,17})};
            if (mutation == 0) ++response.requestHi;
            if (mutation == 1) ++response.requestLo;
            if (mutation == 2) { response.type = static_cast<uint16_t>(ControlType::HeartbeatResult); response.payload = EncodeControl(HeartbeatResult{}); }
            if (mutation == 3) response.payload.pop_back();
            if (mutation == 4) response.payload[10] = 2; // Unauthorized + forbidden success-only epoch field
            if (mutation == 5) response.sourceNode = 3; // outbound identity is independently enforced by transport
            const bool sent = channel->SendFrame(response);
            CHECK(sent || mutation == 5);
        });
        RegistryControlClient client(Config(fixtures,port,501 + mutation));
        CHECK(client.Register().status == WireStatus::RetryLater && !client.IsConnected() && !client.IsRefused());
        CHECK(client.RegistrationEpoch() == 0); server.get();
    }
    {
        auto tls = fixtures.Tls(1); tls.expectedPeerNode = 2;
        NodeListener listener(tls); CHECK(listener.Listen()); const auto port = listener.BoundPort();
        auto server = std::async(std::launch::async,[&] {
            auto channel = listener.Accept(); CHECK(channel); Handshake(*channel);
            const auto request = Read(*channel,ControlType::ResolveRegion);
            CHECK(Reply(*channel,request,Route(ResolveRegion{{1,2,99}})));
        });
        RegistryControlClient client(Config(fixtures,port,520));
        const auto result = client.Resolve(Query());
        CHECK(result.status == WireStatus::RetryLater && result.region.region == 3 && !result.ownerNode);
        CHECK(!client.LastResolveAuthenticated());
        CHECK(!client.IsConnected() && !client.IsRefused()); server.get();
    }
    ++checks;
}

void WholeRpcDeadlineAndInvalidConfiguration(Fixtures& fixtures)
{
    auto tls = fixtures.Tls(1); tls.expectedPeerNode = 2;
    // R-54: the property is that the whole-RPC budget also bounds the RegisterNode phase that starts
    // after an 80 ms Hello delay, and that the call returns RetryLater no earlier than budget-40 ms and no
    // later than budget+upperSlackMs (see below). The budget was 160 ms, which caps the client's TLS
    // handshake at 80 ms (half the remainder): under 16-core load the handshake alone exceeded that in
    // most attempts (logs/superseded/loaded-v1: 16 of 24 runs never reached RegisterNode in 10 tries), so
    // the post-Hello phase was never exercised. 600 ms leaves the handshake 300 ms; the server holds the
    // Register reply for 1500 ms, far past the budget. An attempt whose handshake still runs out of budget
    // is inconclusive (it never reaches RegisterNode) and is repeated with a fresh listener and client.
    // R-54 tail (1/150 under 4 copies + 16-core burn: elapsed just over budget+190). The server no longer
    // sleeps a fixed 1500 ms: it holds the Register reply until the client call has returned (bounded 10 s),
    // and the client's rpcTimeoutMs is 10 s. Any implementation that does not end the RegisterNode phase at
    // the 600 ms budget (deadline ignored, or rpcTimeoutMs used instead of the budget) therefore blocks for
    // ~10 s, so the upper slack can be 600 ms of host scheduling latency without hiding such a bug.
    constexpr uint32_t budgetMs = 600, upperSlackMs = 600;
    unsigned attempts = 0;
    for (bool reachedRegister = false; !reachedRegister;)
    {
        CHECK(++attempts <= 10);
        NodeListener listener(tls); CHECK(listener.Listen()); const auto port = listener.BoundPort();
        std::atomic<unsigned> phases{0};
        std::promise<void> clientReturned; auto returned = clientReturned.get_future().share();
        auto server = std::async(std::launch::async,[&] {
            auto channel = listener.Accept(); if (!channel) return;
            Frame hello;
            if (!channel->ReceiveFrame(hello) || hello.type != static_cast<uint16_t>(ControlType::NodeHello)) return;
            phases.store(1);
            std::this_thread::sleep_for(std::chrono::milliseconds(80));
            if (!Reply(*channel,hello,NodeHelloResult{WireStatus::Ok})) return;
            Frame registration;
            if (!channel->ReceiveFrame(registration) || registration.type != static_cast<uint16_t>(ControlType::RegisterNode)) return;
            phases.store(2);
            returned.wait_for(std::chrono::seconds(10));
            static_cast<void>(Reply(*channel,registration,RegisterNodeResult{WireStatus::Ok,17}));
        });
        struct ReleaseOnExit {
            std::promise<void>& promise; bool done = false;
            void Release() { if (!done) { done = true; promise.set_value(); } }
            ~ReleaseOnExit() { Release(); }
        } releaseOnExit{clientReturned};
        auto config = Config(fixtures,port,601); config.rpcTimeoutMs = 10000;
        RegistryControlClient client(config);
        const auto began = Clock::now();
        const auto status = client.RegisterWithBudget(2,200,{"127.0.0.1",9002},100,budgetMs).status;
        const auto elapsed = Clock::now() - began;
        releaseOnExit.Release();
        const long long elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
        if (elapsed >= std::chrono::milliseconds(budgetMs + upperSlackMs))
            std::fprintf(stderr,"whole-rpc: RegisterWithBudget(%u) returned after %lld ms (phase %u)\n",budgetMs,elapsedMs,phases.load());
        CHECK(status == mmo::core::RegStatus::RetryLater);
        CHECK(elapsed < std::chrono::milliseconds(budgetMs + upperSlackMs));
        CHECK(!client.IsConnected() && !client.IsRefused()); server.get();
        reachedRegister = phases.load() == 2;
        if (reachedRegister) CHECK(elapsed >= std::chrono::milliseconds(budgetMs - 40)); // the budget, not an early error, ended it
        else std::printf("whole-rpc: attempt %u inconclusive (client budget expired before RegisterNode, phase %u)\n",
                         attempts, phases.load());
    }
    auto state = std::make_shared<State>(); auto daemon = Daemon(fixtures,state);
    RegistryControlClient expired(Config(fixtures,daemon->BoundPort(),602));
    CHECK(expired.Register(Clock::now() - std::chrono::milliseconds(1)).status == WireStatus::RetryLater);
    CHECK(expired.RegisterWithBudget(2,200,{"127.0.0.1",9002},100,0).status == mmo::core::RegStatus::RetryLater);
    CHECK(!expired.LastRegistrationFreshnessReferenceMs());
    CHECK(Calls(state,ControlType::RegisterNode).empty() && !expired.IsConnected());
    for (unsigned mutation = 0; mutation < 8; ++mutation)
    {
        auto config = Config(fixtures,daemon->BoundPort(),603);
        switch (mutation)
        {
        case 0: config.requestNamespaceHi = 0; break; case 1: config.rpcTimeoutMs = 0; break;
        case 2: config.rpcTimeoutMs = 60001; break; case 3: config.tls.expectedPeerNode = 0; break;
        case 4: config.port = 0; break; case 5: config.numericAddress = "localhost"; break;
        case 6: config.tls.localBoot = 0; break; case 7: config.registration.capacity = 0; break;
        }
        bool rejected = false;
        try { static_cast<void>(RegistryControlClient(config)); }
        catch (const std::invalid_argument&) { rejected = true; }
        CHECK(rejected);
    }
    daemon->Stop(); ++checks;
}
// hb-io-bound: RegistrationHeartbeat::Stop() is bounded only because every
// RegistryControlClient I/O carries the whole-RPC deadline. A registry that
// accepts the Heartbeat and never replies must not hold Stop() past
// rpcTimeoutMs (+ margin). Mutant: Exchange without its deadline -> fails.
void StopIsBoundedWhileHeartbeatIsStalled(Fixtures& fixtures, bool injectFailureWhileServerParked = false)
{
    constexpr uint32_t kRpcTimeoutMs = 300;
    constexpr int64_t kMarginMs = 700; // scheduling/TLS teardown slack on a loaded Windows host
    auto tls = fixtures.Tls(1); tls.expectedPeerNode = 2;
    NodeListener listener(tls); CHECK(listener.Listen()); const auto port = listener.BoundPort();
    std::promise<void> heartbeatSeen, release;
    auto seen = heartbeatSeen.get_future();
    auto released = release.get_future().share();
    std::atomic<bool> abandon{false};
    auto server = std::async(std::launch::async,[&] {
        // R-54 tail (#190): with rpcTimeoutMs=300 the client's TLS handshake is capped at 150 ms, so a loaded
        // host can make the setup Register return RetryLater (correct product behaviour). The client then
        // retries on a new connection; serve connections until one carries the Heartbeat. Accept is bounded,
        // and `abandon` (set on any main-thread exit) ends the loop.
        std::unique_ptr<NodeChannel> channel;
        for (;;)
        {
            if (abandon) return;
            channel = listener.Accept();
            if (!channel) continue;
            try { Handshake(*channel); static_cast<void>(Read(*channel,ControlType::Heartbeat)); break; }
            catch (const std::exception&) { channel->Close(); channel.reset(); }
        }
        heartbeatSeen.set_value();
        // Never reply: hold the connection open until the test has measured Stop().
        // R-35: bounded well below the 60 s ctest timeout; ReleaseOnExit below also wakes this on
        // any early exit, so an exception in the main thread can never park ~future() here.
        released.wait_for(std::chrono::seconds(15));
        channel->Close();
    });
    // R-35: declared after `server`, so it runs before ~future() joins the server thread. Without
    // it, a CHECK failing between heartbeatSeen and release.set_value() unwinds into ~future(),
    // which blocks for the whole server wait (formerly 70 s > ctest TIMEOUT 60) before main's
    // catch can print anything: a silent ctest Timeout.
    struct ReleaseOnExit {
        std::promise<void>& promise; std::atomic<bool>& abandon; bool done = false;
        void Release() { if (!done) { done = true; abandon = true; promise.set_value(); } }
        ~ReleaseOnExit() { Release(); }
    } releaseOnExit{release, abandon};
    auto config = Config(fixtures,port,801); config.rpcTimeoutMs = kRpcTimeoutMs;
    auto client = std::make_shared<RegistryControlClient>(config);
    const auto registered = SetupRegister(*client,"hb-stop-bound");
    CHECK(registered.status == mmo::core::RegStatus::Ok && registered.freshnessReferenceMs);
    mmo::core::RegistrationHeartbeat::Config heartbeatConfig;
    heartbeatConfig.registrar = client;
    heartbeatConfig.intervalMs = 20;
    heartbeatConfig.failAfterMs = 120000; // health must not end the worker; only Stop() may
    heartbeatConfig.initialReferenceMs = registered.freshnessReferenceMs;
    auto worker = mmo::core::RegistrationHeartbeat::Start(heartbeatConfig); CHECK(worker);
    CHECK(seen.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    // R-35 regression hook (test-only): fail exactly in the window where the server thread is parked.
    if (injectFailureWhileServerParked) CHECK(!"R-35 injected failure while the server is parked");
    std::this_thread::sleep_for(std::chrono::milliseconds(20)); // worker is now blocked inside ReceiveFrame
    const auto began = Clock::now();
    worker->Stop();
    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - began).count();
    std::printf("hb-stop-bound: Stop() returned in %lld ms (rpcTimeoutMs=%u, limit=%lld ms)\n",
        static_cast<long long>(elapsedMs), kRpcTimeoutMs, static_cast<long long>(kRpcTimeoutMs + kMarginMs));
    releaseOnExit.Release(); server.get();
    CHECK(elapsedMs < static_cast<int64_t>(kRpcTimeoutMs) + kMarginMs);
    std::string reason; CHECK(!worker->ShouldFailStop(reason));
    client->Close(); ++checks;
}
// R-35 root cause: RegistryDaemon::RequestStop() stored `stop` and notified queuedCv without the
// queue mutex. A worker that had just found (stop == false, queue empty) but had not yet blocked missed
// that notification and slept forever, so Stop() joined it forever: a silent ctest Timeout (cdb on a
// reproduced hang: main in _Thrd_join under RegistryDaemon::Stop, the worker in _Cnd_wait).
// Deterministic: the test seam parks the worker in exactly that window while Stop() is requested.
// Fixed: RequestStop blocks on the mutex until the worker is really waiting, then wakes it.
// Mutant (RequestStop without the mutex): the notify lands in the window -> hang -> this fails in 5 s.
void DaemonStopNeverLosesIdleWorkerWakeup(Fixtures& fixtures)
{
    auto state = std::make_shared<State>();
    std::promise<void> inWindow; std::atomic<bool> armed{false};
    RegistryDaemonConfig config;
    config.tls = fixtures.Tls(1, 500);
    config.peers = {{2, ControlRole::Map, {true,true,true}}};
    config.maxWorkers = 1; config.maxQueued = 4; config.maxRequests = 64;
    config.backendOpener = [state](std::string&) { return std::make_unique<Backend>(state); };
    config.testBeforeIdleWait = [&] {
        if (!armed.exchange(false)) return;
        inWindow.set_value();
        std::this_thread::sleep_for(std::chrono::milliseconds(300)); // Stop() is requested meanwhile
    };
    std::string error;
    auto daemon = RegistryDaemon::Start(config, error);
    CHECK(daemon && error.empty());
    // Arm only now (the first idle wait happens inside Start()), then let the worker serve one real
    // connection so it returns to its idle wait — the same path as the reproduced hang.
    armed = true;
    {
        RegistryControlClient client(Config(fixtures, daemon->BoundPort(), 901));
        CHECK(client.Register().status == WireStatus::Ok);
        client.Close();
    }
    CHECK(inWindow.get_future().wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    auto stopped = std::async(std::launch::async, [&] { daemon->Stop(); });
    if (stopped.wait_for(std::chrono::seconds(5)) != std::future_status::ready)
    {
        std::fprintf(stderr, "registry_control_client_tests: R-35 RegistryDaemon::Stop() hung > 5 s "
            "(lost idle-worker wakeup)\n");
        std::fflush(stderr);
        std::_Exit(3); // the stuck worker can never be joined; do not wait for ctest's timeout
    }
    stopped.get();
    std::printf("daemon-stop-wakeup: Stop() woke the worker parked in its pre-wait window\n");
    ++checks;
}
// Test-only progress trace: one flushed line on stdout and stderr at the start and end of each
// scenario, so a hang under the ctest timeout can be located from the captured output.
void ProgressLine(const char* phase, const char* name)
{
    static const auto start = std::chrono::steady_clock::now();
    const long long ms = static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count());
    std::printf("registry_control_client_tests: [%lld ms] %s %s\n", ms, phase, name);
    std::fflush(stdout);
    std::fprintf(stderr, "registry_control_client_tests: [%lld ms] %s %s\n", ms, phase, name);
    std::fflush(stderr);
}
template <typename Fn> void RunScenario(const char* name, Fn&& fn)
{
    ProgressLine("BEGIN", name);
    fn();
    ProgressLine("END", name);
}
} // namespace

int main(int argc, char** argv)
{
    try
    {
        ProgressLine("BEGIN", "Fixtures");
        Fixtures fixtures;
        ProgressLine("END", "Fixtures");
        if (argc > 1 && std::string(argv[1]) == "--only-daemon-stop-wakeup")
        {
            RunScenario("DaemonStopNeverLosesIdleWorkerWakeup", [&] { DaemonStopNeverLosesIdleWorkerWakeup(fixtures); });
            return 0;
        }
        if (argc > 1 && std::string(argv[1]) == "--r35-inject-parked-failure")
        {
            // Must fail fast with a message (exit 1, well under 15 s). Mutant (no ReleaseOnExit) parks ~70 s / 15 s silently.
            RunScenario("StopIsBoundedWhileHeartbeatIsStalled(injected)", [&] { StopIsBoundedWhileHeartbeatIsStalled(fixtures, true); });
            return 2; // unreachable unless the injection is broken
        }
        if (argc > 1 && std::string(argv[1]) == "--only-idle-retry")
        {
            printIdleTimeline = true;
            RunScenario("RealDaemonIdleClosureUsesFastHeartbeatRetry", [&] { RealDaemonIdleClosureUsesFastHeartbeatRetry(fixtures); });
            return 0;
        }
        if (argc > 1 && std::string(argv[1]) == "--only-whole-rpc")
        {
            RunScenario("WholeRpcDeadlineAndInvalidConfiguration", [&] { WholeRpcDeadlineAndInvalidConfiguration(fixtures); });
            return 0;
        }
        if (argc > 1 && std::string(argv[1]) == "--only-delayed-replay")
        {
            RunScenario("RealHeartbeatWorkerDoesNotRefreshHealthFromDelayedReplay", [&] { RealHeartbeatWorkerDoesNotRefreshHealthFromDelayedReplay(fixtures); });
            return 0;
        }
        if (argc > 1 && std::string(argv[1]) == "--only-stop-bound")
        {
            RunScenario("StopIsBoundedWhileHeartbeatIsStalled", [&] { StopIsBoundedWhileHeartbeatIsStalled(fixtures); });
            std::printf("registry_control_client_tests: stop-bound passed\n");
            return 0;
        }
        RunScenario("PersistentFlowAndCoreAdapter", [&] { PersistentFlowAndCoreAdapter(fixtures); });
        RunScenario("StickyRevocationAndEpochPin", [&] { StickyRevocationAndEpochPin(fixtures); });
        RunScenario("PendingHeartbeatIsImmutable", [&] { PendingHeartbeatIsImmutable(fixtures); });
        RunScenario("LostHeartbeatReplyReplaysAcrossTlsReconnect", [&] { LostHeartbeatReplyReplaysAcrossTlsReconnect(fixtures); });
        RunScenario("CompletedHeartbeatReplayRetainsItsFirstOrigin", [&] { CompletedHeartbeatReplayRetainsItsFirstOrigin(fixtures); });
        RunScenario("RegistrationOriginStartsOnlyWhenItCouldHaveBeenSent", [&] { RegistrationOriginStartsOnlyWhenItCouldHaveBeenSent(fixtures); });
        RunScenario("RealHeartbeatWorkerDoesNotRefreshHealthFromDelayedReplay", [&] { RealHeartbeatWorkerDoesNotRefreshHealthFromDelayedReplay(fixtures); });
        RunScenario("RealDaemonIdleClosureUsesFastHeartbeatRetry", [&] { RealDaemonIdleClosureUsesFastHeartbeatRetry(fixtures); });
        RunScenario("CorrelationAndMalformedProviderReplies", [&] { CorrelationAndMalformedProviderReplies(fixtures); });
        RunScenario("WholeRpcDeadlineAndInvalidConfiguration", [&] { WholeRpcDeadlineAndInvalidConfiguration(fixtures); });
        RunScenario("StopIsBoundedWhileHeartbeatIsStalled", [&] { StopIsBoundedWhileHeartbeatIsStalled(fixtures); });
        RunScenario("DaemonStopNeverLosesIdleWorkerWakeup", [&] { DaemonStopNeverLosesIdleWorkerWakeup(fixtures); });
        std::printf("registry_control_client_tests: %u scenario groups passed (actual mTLS/daemon, mock authority; no DB/HA)\n",checks);
        return 0;
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr,"registry_control_client_tests: %s\n",error.what());
        return 1;
    }
}
