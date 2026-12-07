#include "RegistrySession.h"
#include <cstdio>
#include <functional>
#include <stdexcept>
#include <string>

using namespace mmo::services;

static unsigned checks = 0;
#define CHECK(condition) do { ++checks; if (!(condition)) throw std::runtime_error( \
    std::string("line ") + std::to_string(__LINE__) + ": " #condition); } while (false)

static RegistrySessionConfig Config()
{
    return {100, 200, {10, 20, ControlRole::Map}, {true, true, true}};
}
static ServiceEndpoint Endpoint()
{
    ServiceEndpoint endpoint;
    endpoint.family = 4;
    endpoint.port = 9001;
    endpoint.address[0] = 127;
    endpoint.address[3] = 1;
    return endpoint;
}
static RegisterNode Registration() { return {ControlRole::Map, Endpoint(), 100}; }
static mmo::services::Heartbeat Beat(uint64_t epoch = 17)
{
    return {epoch, 1, 10, 500, 50, true, false};
}
static ResolveRegion Query() { return {{1, 2, 3}}; }
static ResolveRegionResult Route()
{
    ResolveRegionResult result;
    result.region = Query().region;
    result.ownerNode = 51;
    result.ownerBoot = 61;
    result.ownerEpoch = 71;
    result.committedSequence = 81;
    result.endpoint = Endpoint();
    result.ready = true;
    result.leaseRemainingMs = 4000;
    result.proofRemainingMs = 1500;
    return result;
}
static Frame Request(const ControlMessage& message, uint64_t number = 1)
{
    return {MessageTypeOf(message), 123, number, 10, 20, EncodeControl(message)};
}
template <class T>
static T Response(const std::optional<Frame>& frame, uint64_t requestNumber = 1)
{
    CHECK(frame.has_value());
    CHECK(frame->requestHi == 123 && frame->requestLo == requestNumber);
    CHECK(frame->sourceNode == 100 && frame->sourceBoot == 200);
    ControlMessage result;
    CHECK(DecodeControl(frame->type, frame->payload, result));
    CHECK(std::holds_alternative<T>(result));
    CHECK(frame->type == MessageTypeOf(ControlMessage(T{})));
    return std::get<T>(result);
}

// This provider only records calls and simulates outcomes. It is deliberately
// NOT a durable backend or an implementation of registration/counter dedup.
class MockBackend : public IRegistryBackend {
public:
    unsigned registers = 0, heartbeats = 0, resolves = 0;
    AuthenticatedPeer lastPeer;
    RegistryRequestId lastRequest;
    uint64_t resolvedEpoch = 0;
    std::function<RegisterNodeResult(const RegisterNode&)> onRegister;
    std::function<HeartbeatResult(const mmo::services::Heartbeat&)> onHeartbeat;
    std::function<ResolveRegionResult(const ResolveRegion&)> onResolve;

    RegisterNodeResult Register(const AuthenticatedPeer& peer, const RegistryRequestId& id,
                                const RegisterNode& input) override
    {
        ++registers; lastPeer = peer; lastRequest = id;
        return onRegister ? onRegister(input) : RegisterNodeResult{WireStatus::Ok, 17};
    }
    HeartbeatResult Heartbeat(const AuthenticatedPeer& peer, const RegistryRequestId& id,
                              const mmo::services::Heartbeat& input) override
    {
        ++heartbeats; lastPeer = peer; lastRequest = id;
        return onHeartbeat ? onHeartbeat(input) : HeartbeatResult{WireStatus::Ok};
    }
    ResolveRegionResult Resolve(const AuthenticatedPeer& peer, const RegistryRequestId& id, uint64_t epoch,
                                const ResolveRegion& input) override
    {
        ++resolves; lastPeer = peer; lastRequest = id; resolvedEpoch = epoch;
        return onResolve ? onResolve(input) : Route();
    }
};

static void Enter(RegistrySession& session)
{
    CHECK(Response<NodeHelloResult>(session.Dispatch(Request(NodeHello{ControlRole::Map}))).status == WireStatus::Ok);
    CHECK(Response<RegisterNodeResult>(session.Dispatch(Request(Registration()))).status == WireStatus::Ok);
    CHECK(session.HelloAccepted() && session.IsRegistered() && session.RegistrationEpoch() == 17);
}

static void FullFlowAndOrdering()
{
    MockBackend backend;
    RegistrySession session(Config(), &backend);
    CHECK(!session.HelloAccepted() && !session.IsRegistered() && !session.IsClosed());
    CHECK(Response<RegisterNodeResult>(session.Dispatch(Request(Registration()))).status == WireStatus::Unauthorized);
    CHECK(Response<HeartbeatResult>(session.Dispatch(Request(Beat()))).status == WireStatus::Unauthorized);
    CHECK(Response<ResolveRegionResult>(session.Dispatch(Request(Query()))).status == WireStatus::Unauthorized);
    CHECK(backend.registers == 0 && backend.heartbeats == 0 && backend.resolves == 0);
    CHECK(Response<NodeHelloResult>(session.Dispatch(Request(NodeHello{ControlRole::Map}))).status == WireStatus::Ok);
    CHECK(session.HelloAccepted() && !session.IsRegistered());
    CHECK(Response<HeartbeatResult>(session.Dispatch(Request(Beat()))).status == WireStatus::Unauthorized);
    CHECK(Response<ResolveRegionResult>(session.Dispatch(Request(Query()))).status == WireStatus::Unauthorized);
    CHECK(backend.heartbeats == 0 && backend.resolves == 0);
    const auto registered = Response<RegisterNodeResult>(session.Dispatch(Request(Registration(), 45)), 45);
    CHECK(registered.status == WireStatus::Ok && registered.registrationEpoch == uint64_t{17});
    CHECK(backend.lastPeer.node == 10 && backend.lastPeer.boot == 20 && backend.lastPeer.role == ControlRole::Map);
    CHECK(backend.lastRequest.hi == 123 && backend.lastRequest.lo == 45);
    CHECK(Response<HeartbeatResult>(session.Dispatch(Request(Beat(), 46)), 46).status == WireStatus::Ok);
    CHECK(backend.heartbeats == 1 && backend.lastRequest.lo == 46);
    const auto route = Response<ResolveRegionResult>(session.Dispatch(Request(Query(), 47)), 47);
    CHECK(route.status == WireStatus::Ok && route.ownerNode == uint64_t{51} && route.proofRemainingMs == uint32_t{1500});
    CHECK(backend.resolves == 1 && backend.resolvedEpoch == 17 && backend.lastRequest.lo == 47);

    // Counter dedup belongs to shared storage, not this connection: deliver a
    // repeated counter unchanged to the provider instead of inventing success.
    backend.onHeartbeat = [](const mmo::services::Heartbeat&) { return HeartbeatResult{WireStatus::Conflict}; };
    CHECK(Response<HeartbeatResult>(session.Dispatch(Request(Beat()))).status == WireStatus::Conflict);
    CHECK(backend.heartbeats == 2);
    CHECK(Response<HeartbeatResult>(session.Dispatch(Request(Beat(99)))).status == WireStatus::StaleEpoch);
    CHECK(backend.heartbeats == 2 && session.RegistrationEpoch() == 17);
    CHECK(Response<NodeHelloResult>(session.Dispatch(Request(NodeHello{ControlRole::Map}))).status == WireStatus::Ok);
    CHECK(session.RegistrationEpoch() == 17);
    CHECK(Response<RegisterNodeResult>(session.Dispatch(Request(Registration()))).registrationEpoch == uint64_t{17});
    CHECK(backend.registers == 2 && session.RegistrationEpoch() == 17);
    backend.onRegister = [](const RegisterNode&) { return RegisterNodeResult{WireStatus::Ok, 18}; };
    CHECK(Response<RegisterNodeResult>(session.Dispatch(Request(Registration()))).status == WireStatus::StaleEpoch);
    CHECK(session.IsClosed() && !session.IsRegistered());
    CHECK(!session.Dispatch(Request(Query())) && backend.resolves == 1);
}

static void CheckForwarded(const MockBackend& backend, const Frame& request)
{
    CHECK(backend.lastPeer.node == request.sourceNode);
    CHECK(backend.lastPeer.boot == request.sourceBoot);
    CHECK(backend.lastPeer.role == ControlRole::Map);
    CHECK(backend.lastRequest.hi == request.requestHi && backend.lastRequest.lo == request.requestLo);
}

static void RepeatedFramesReachCurrentBackendState()
{
    // These are session forwarding tests with changing simulated responses.
    // Shared-storage replay, expiry and registration enforcement need separate
    // provider tests; this mock does not implement those authority decisions.
    {
        MockBackend backend;
        RegistrySession session(Config(), &backend);
        Enter(session);
        const Frame request = Request(Query(), 700);
        ResolveRegionResult current = Route();
        backend.onResolve = [&](const ResolveRegion& input) {
            CHECK(EncodeControl(input) == request.payload);
            return current;
        };
        const auto resolve = [&] {
            auto result = Response<ResolveRegionResult>(session.Dispatch(request), 700);
            CheckForwarded(backend, request);
            CHECK(backend.resolvedEpoch == 17);
            CHECK(EncodeControl(result) == EncodeControl(current));
            return result;
        };
        CHECK(resolve().ownerNode == uint64_t{51});
        CHECK(backend.resolves == 1);

        current.leaseRemainingMs = 900;
        current.proofRemainingMs = 300;
        CHECK(resolve().proofRemainingMs == uint32_t{300});
        CHECK(backend.resolves == 2);

        // The exact request now observes a recovered replacement owner.
        current.ownerNode = 52;
        current.ownerBoot = 62;
        current.ownerEpoch = 72;
        current.committedSequence = 82;
        current.endpoint->port = 9002;
        current.leaseRemainingMs = 3500;
        current.proofRemainingMs = 1000;
        CHECK(resolve().ownerBoot == uint64_t{62});
        CHECK(backend.resolves == 3);

        // No local success cache may hide unavailable proof or caller revocation.
        current = ResolveRegionResult{};
        current.region = Query().region;
        current.status = WireStatus::RetryLater;
        const auto unavailable = resolve();
        CHECK(!unavailable.ownerNode && !unavailable.endpoint && !unavailable.leaseRemainingMs);
        CHECK(backend.resolves == 4 && session.IsRegistered() && !session.IsClosed());
        current.status = WireStatus::Unauthorized;
        CHECK(resolve().status == WireStatus::Unauthorized);
        CHECK(backend.resolves == 5 && session.IsClosed() && !session.IsRegistered());
        CHECK(session.RegistrationEpoch() == 0);
        CHECK(!session.Dispatch(request) && backend.resolves == 5);
    }

    for (const auto revoked : {WireStatus::Unauthorized, WireStatus::StaleEpoch})
    {
        MockBackend backend;
        RegistrySession session(Config(), &backend);
        Enter(session);
        const Frame request = Request(Beat(), 701);
        WireStatus current = WireStatus::Ok;
        backend.onHeartbeat = [&](const mmo::services::Heartbeat& input) {
            CHECK(EncodeControl(input) == request.payload);
            CHECK(input.registrationEpoch == 17 && input.counter == 1);
            return HeartbeatResult{current};
        };
        CHECK(Response<HeartbeatResult>(session.Dispatch(request), 701).status == WireStatus::Ok);
        CheckForwarded(backend, request);
        CHECK(backend.heartbeats == 1 && session.IsRegistered());
        current = revoked;
        CHECK(Response<HeartbeatResult>(session.Dispatch(request), 701).status == revoked);
        CheckForwarded(backend, request);
        CHECK(backend.heartbeats == 2 && session.IsClosed() && !session.IsRegistered());
        CHECK(session.RegistrationEpoch() == 0);
        CHECK(!session.Dispatch(request) && backend.heartbeats == 2);
    }

    for (const auto revoked : {WireStatus::Unauthorized, WireStatus::StaleEpoch})
    {
        MockBackend backend;
        RegistrySession session(Config(), &backend);
        CHECK(Response<NodeHelloResult>(session.Dispatch(Request(NodeHello{ControlRole::Map}, 702)), 702).status == WireStatus::Ok);
        const Frame request = Request(Registration(), 703);
        WireStatus current = WireStatus::Ok;
        backend.onRegister = [&](const RegisterNode& input) {
            CHECK(EncodeControl(input) == request.payload);
            return RegisterNodeResult{current, current == WireStatus::Ok
                ? std::optional<uint64_t>{17} : std::nullopt};
        };
        CHECK(Response<RegisterNodeResult>(session.Dispatch(request), 703).registrationEpoch == uint64_t{17});
        CheckForwarded(backend, request);
        CHECK(backend.registers == 1 && session.RegistrationEpoch() == 17);
        CHECK(Response<RegisterNodeResult>(session.Dispatch(request), 703).registrationEpoch == uint64_t{17});
        CheckForwarded(backend, request);
        CHECK(backend.registers == 2 && session.RegistrationEpoch() == 17);
        current = revoked;
        CHECK(Response<RegisterNodeResult>(session.Dispatch(request), 703).status == revoked);
        CheckForwarded(backend, request);
        CHECK(backend.registers == 3 && session.IsClosed() && !session.IsRegistered());
        CHECK(session.RegistrationEpoch() == 0);
        CHECK(!session.Dispatch(request) && backend.registers == 3);
    }
}

static void IdentityRoleAndUnexpectedMessages()
{
    for (unsigned mutation = 0; mutation < 6; ++mutation)
    {
        MockBackend backend;
        RegistrySession session(Config(), &backend);
        auto frame = Request(NodeHello{ControlRole::Map});
        switch (mutation)
        {
        case 0: frame.sourceNode = 11; break;
        case 1: frame.sourceBoot = 21; break;
        case 2: frame.sourceNode = 0; break;
        case 3: frame.sourceBoot = 0; break;
        case 4: frame.requestHi = 0; frame.requestLo = 0; break;
        case 5: frame.type = 0; break;
        }
        CHECK(!session.Dispatch(frame));
        CHECK(session.IsClosed() && !session.HelloAccepted() && backend.registers == 0);
    }
    for (const ControlMessage& response : {ControlMessage(NodeHelloResult{}),
         ControlMessage(RegisterNodeResult{WireStatus::Ok, 1}), ControlMessage(HeartbeatResult{}),
         ControlMessage(Route()), ControlMessage(ControlError{WireStatus::Unauthorized})})
    {
        MockBackend backend;
        RegistrySession session(Config(), &backend);
        CHECK(!session.Dispatch(Request(response)) && session.IsClosed());
        CHECK(backend.registers == 0 && backend.heartbeats == 0 && backend.resolves == 0);
    }
    {
        RegistrySession session(Config(), nullptr);
        auto error = Request(ControlError{WireStatus::InvalidInput});
        error.payload.clear(); // Even invalid Error must not start an error loop.
        CHECK(!session.Dispatch(error) && session.IsClosed());
    }
    {
        MockBackend backend;
        RegistrySession session(Config(), &backend);
        CHECK(Response<NodeHelloResult>(session.Dispatch(Request(NodeHello{ControlRole::Registry}))).status == WireStatus::Unauthorized);
        CHECK(session.IsClosed() && backend.registers == 0);
    }
    {
        MockBackend backend;
        RegistrySession session(Config(), &backend);
        session.Dispatch(Request(NodeHello{ControlRole::Map}));
        auto forged = Registration(); forged.role = ControlRole::Registry;
        CHECK(Response<RegisterNodeResult>(session.Dispatch(Request(forged))).status == WireStatus::Unauthorized);
        CHECK(session.IsClosed() && backend.registers == 0);
    }
    {
        MockBackend backend;
        RegistrySession session(Config(), &backend);
        Enter(session);
        auto frame = Request(Beat()); frame.sourceBoot = 21;
        CHECK(!session.Dispatch(frame) && session.IsClosed() && backend.heartbeats == 0);
    }
    {
        MockBackend backend;
        RegistrySession session(Config(), &backend);
        auto malformed = Request(NodeHello{ControlRole::Map}); malformed.payload.push_back(0);
        CHECK(Response<ControlError>(session.Dispatch(malformed)).status == WireStatus::InvalidInput);
        CHECK(!session.HelloAccepted() && !session.IsClosed() && backend.registers == 0);
        Enter(session);
        malformed = Request(Registration()); malformed.payload.resize(3);
        CHECK(Response<ControlError>(session.Dispatch(malformed)).status == WireStatus::InvalidInput);
        CHECK(session.RegistrationEpoch() == 17 && backend.registers == 1);
    }
}

static void AclAndUnavailableBackend()
{
    for (unsigned invalid = 0; invalid < 6; ++invalid)
    {
        auto config = Config();
        switch (invalid)
        {
        case 0: config.localNode = 0; break;
        case 1: config.localBoot = 0; break;
        case 2: config.peer.node = 0; break;
        case 3: config.peer.boot = 0; break;
        case 4: config.peer.role = static_cast<ControlRole>(0); break;
        case 5: config.peer.role = static_cast<ControlRole>(255); break;
        }
        bool rejected = false;
        try { static_cast<void>(RegistrySession(config, nullptr)); }
        catch (const std::invalid_argument&) { rejected = true; }
        CHECK(rejected);
    }
    {
        MockBackend backend;
        auto config = Config(); config.acl = RegistryAcl{};
        RegistrySession session(config, &backend);
        session.Dispatch(Request(NodeHello{ControlRole::Map}));
        CHECK(Response<RegisterNodeResult>(session.Dispatch(Request(Registration()))).status == WireStatus::Unauthorized);
        CHECK(backend.registers == 0 && !session.IsRegistered());
    }
    // Resolve permissions come from deployment ACL, not a hardcoded role list.
    for (const auto role : {ControlRole::Registry, ControlRole::Gateway, ControlRole::Map, ControlRole::Social})
    {
        MockBackend backend;
        auto config = Config(); config.peer.role = role;
        RegistrySession session(config, &backend);
        CHECK(Response<NodeHelloResult>(session.Dispatch(Request(NodeHello{role}))).status == WireStatus::Ok);
        auto registration = Registration(); registration.role = role;
        CHECK(Response<RegisterNodeResult>(session.Dispatch(Request(registration))).status == WireStatus::Ok);
        CHECK(Response<ResolveRegionResult>(session.Dispatch(Request(Query()))).status == WireStatus::Ok);
        CHECK(backend.lastPeer.role == role && backend.resolves == 1);
    }
    {
        RegistrySession session(Config(), nullptr);
        session.Dispatch(Request(NodeHello{ControlRole::Map}));
        CHECK(Response<RegisterNodeResult>(session.Dispatch(Request(Registration()))).status == WireStatus::RetryLater);
        CHECK(!session.IsRegistered());
        CHECK(Response<HeartbeatResult>(session.Dispatch(Request(Beat()))).status == WireStatus::Unauthorized);
        CHECK(Response<ResolveRegionResult>(session.Dispatch(Request(Query()))).status == WireStatus::Unauthorized);
    }
    {
        MockBackend backend;
        auto config = Config(); config.acl.allowRegister = false;
        RegistrySession session(config, &backend);
        session.Dispatch(Request(NodeHello{ControlRole::Map}));
        CHECK(Response<RegisterNodeResult>(session.Dispatch(Request(Registration()))).status == WireStatus::Unauthorized);
        CHECK(backend.registers == 0);
    }
    {
        MockBackend backend;
        auto config = Config(); config.acl.allowHeartbeat = false; config.acl.allowResolve = false;
        RegistrySession session(config, &backend);
        Enter(session);
        CHECK(Response<HeartbeatResult>(session.Dispatch(Request(Beat()))).status == WireStatus::Unauthorized);
        CHECK(Response<ResolveRegionResult>(session.Dispatch(Request(Query()))).status == WireStatus::Unauthorized);
        CHECK(backend.heartbeats == 0 && backend.resolves == 0);
    }
}

static void BackendFailuresAndRouteValidation()
{
    for (unsigned failure = 0; failure < 5; ++failure)
    {
        MockBackend backend;
        backend.onRegister = [failure](const RegisterNode&) -> RegisterNodeResult {
            switch (failure)
            {
            case 0: throw std::runtime_error("database outcome unknown");
            case 1: throw 7; // Exception type must not turn into privilege.
            case 2: return {WireStatus::Ok, std::nullopt};
            case 3: return {WireStatus::Ok, 0};
            default: return {WireStatus::Conflict, 17}; // Success-only field on a refusal.
            }
        };
        RegistrySession session(Config(), &backend);
        session.Dispatch(Request(NodeHello{ControlRole::Map}));
        CHECK(Response<RegisterNodeResult>(session.Dispatch(Request(Registration()))).status == WireStatus::RetryLater);
        CHECK(!session.IsRegistered() && backend.registers == 1);
        CHECK(Response<HeartbeatResult>(session.Dispatch(Request(Beat()))).status == WireStatus::Unauthorized);
        CHECK(backend.heartbeats == 0);
    }
    {
        MockBackend backend;
        backend.onRegister = [](const RegisterNode&) { return RegisterNodeResult{WireStatus::Conflict, std::nullopt}; };
        RegistrySession session(Config(), &backend);
        session.Dispatch(Request(NodeHello{ControlRole::Map}));
        CHECK(Response<RegisterNodeResult>(session.Dispatch(Request(Registration()))).status == WireStatus::Conflict);
        CHECK(!session.IsRegistered() && !session.IsClosed());
        backend.onRegister = {};
        CHECK(Response<RegisterNodeResult>(session.Dispatch(Request(Registration()))).status == WireStatus::Ok);
        backend.onHeartbeat = [](const mmo::services::Heartbeat&) -> HeartbeatResult { throw std::runtime_error("unknown"); };
        CHECK(Response<HeartbeatResult>(session.Dispatch(Request(Beat()))).status == WireStatus::RetryLater);
        backend.onHeartbeat = [](const mmo::services::Heartbeat&) { return HeartbeatResult{static_cast<WireStatus>(100)}; };
        CHECK(Response<HeartbeatResult>(session.Dispatch(Request(Beat()))).status == WireStatus::RetryLater);
    }
    for (unsigned failure = 0; failure < 10; ++failure)
    {
        MockBackend backend;
        RegistrySession session(Config(), &backend);
        Enter(session);
        backend.onResolve = [failure](const ResolveRegion&) -> ResolveRegionResult {
            auto route = Route();
            switch (failure)
            {
            case 0: throw std::runtime_error("readiness unavailable");
            case 1: route.region.region = 99; break;
            case 2: route.ownerBoot = 0; break;
            case 3: route.ready = false; break;
            case 4: route.leaseRemainingMs = 0; break;
            case 5: route.proofRemainingMs.reset(); break;
            case 6: route.endpoint->port = 0; break;
            case 7: route.committedSequence.reset(); break;
            case 8: route.status = WireStatus::NotFound; break; // Forbidden route details on a refusal.
            case 9: route.status = static_cast<WireStatus>(100); break;
            }
            return route;
        };
        const auto refusal = Response<ResolveRegionResult>(session.Dispatch(Request(Query())));
        CHECK(refusal.status == WireStatus::RetryLater && !refusal.ownerNode && !refusal.endpoint && !refusal.ready);
        CHECK(refusal.region.world == 1 && refusal.region.map == 2 && refusal.region.region == 3);
        CHECK(backend.resolves == 1 && session.IsRegistered());
    }
    {
        MockBackend backend;
        RegistrySession session(Config(), &backend);
        Enter(session);
        backend.onResolve = [](const ResolveRegion& query) {
            ResolveRegionResult refusal; refusal.status = WireStatus::NotFound; refusal.region = query.region;
            return refusal;
        };
        CHECK(Response<ResolveRegionResult>(session.Dispatch(Request(Query()))).status == WireStatus::NotFound);
        backend.onResolve = [](const ResolveRegion& query) {
            ResolveRegionResult refusal; refusal.status = WireStatus::Unauthorized; refusal.region = query.region;
            return refusal;
        };
        CHECK(Response<ResolveRegionResult>(session.Dispatch(Request(Query()))).status == WireStatus::Unauthorized);
    }
    {
        MockBackend backend;
        RegistrySession session(Config(), &backend);
        backend.onRegister = [&](const RegisterNode&) {
            CHECK(!session.Dispatch(Request(Query()))); // Reentrancy closes, cannot register afterward.
            return RegisterNodeResult{WireStatus::Ok, 17};
        };
        session.Dispatch(Request(NodeHello{ControlRole::Map}));
        CHECK(Response<RegisterNodeResult>(session.Dispatch(Request(Registration()))).status == WireStatus::RetryLater);
        CHECK(session.IsClosed() && !session.IsRegistered());
    }
}

static void BackendRevocationClosesAndClearsAuthority()
{
    {
        MockBackend backend;
        RegistrySession session(Config(), &backend);
        Enter(session);
        backend.onRegister = [](const RegisterNode&) { return RegisterNodeResult{WireStatus::Unauthorized, 17}; };
        CHECK(Response<RegisterNodeResult>(session.Dispatch(Request(Registration()))).status == WireStatus::RetryLater);
        CHECK(session.IsClosed() && !session.IsRegistered() && session.RegistrationEpoch() == 0);
    }
    {
        MockBackend backend;
        RegistrySession session(Config(), &backend);
        Enter(session);
        backend.onResolve = [](const ResolveRegion&) {
            auto result = Route(); result.status = WireStatus::StaleEpoch; return result;
        };
        const auto reply = Response<ResolveRegionResult>(session.Dispatch(Request(Query())));
        CHECK(reply.status == WireStatus::RetryLater && !reply.ownerNode && !reply.endpoint);
        CHECK(session.IsClosed() && !session.IsRegistered() && session.RegistrationEpoch() == 0);
    }
    for (const auto status : {WireStatus::Unauthorized, WireStatus::StaleEpoch})
    {
        for (unsigned method = 0; method < 3; ++method)
        {
            MockBackend backend;
            RegistrySession session(Config(), &backend);
            Enter(session);
            if (method == 0)
            {
                backend.onRegister = [status](const RegisterNode&) {
                    return RegisterNodeResult{status, std::nullopt};
                };
                CHECK(Response<RegisterNodeResult>(session.Dispatch(Request(Registration()))).status == status);
            }
            else if (method == 1)
            {
                backend.onHeartbeat = [status](const mmo::services::Heartbeat&) { return HeartbeatResult{status}; };
                CHECK(Response<HeartbeatResult>(session.Dispatch(Request(Beat()))).status == status);
            }
            else
            {
                backend.onResolve = [status](const ResolveRegion& query) {
                    ResolveRegionResult result; result.status = status; result.region = query.region;
                    return result;
                };
                CHECK(Response<ResolveRegionResult>(session.Dispatch(Request(Query()))).status == status);
            }
            CHECK(session.IsClosed() && !session.IsRegistered() && !session.HelloAccepted());
            CHECK(session.RegistrationEpoch() == 0);
            const auto registers = backend.registers, heartbeats = backend.heartbeats, resolves = backend.resolves;
            CHECK(!session.Dispatch(Request(NodeHello{ControlRole::Map})));
            CHECK(!session.Dispatch(Request(Registration())));
            CHECK(!session.Dispatch(Request(Beat())));
            CHECK(!session.Dispatch(Request(Query())));
            CHECK(backend.registers == registers && backend.heartbeats == heartbeats && backend.resolves == resolves);
        }
    }
    {
        // A peer's mismatched epoch is rejected locally without withdrawing an
        // otherwise valid registration. Only the provider can revoke authority.
        MockBackend backend;
        RegistrySession session(Config(), &backend);
        Enter(session);
        CHECK(Response<HeartbeatResult>(session.Dispatch(Request(Beat(18)))).status == WireStatus::StaleEpoch);
        CHECK(!session.IsClosed() && session.IsRegistered() && session.RegistrationEpoch() == 17);
        CHECK(backend.heartbeats == 0);
    }
    {
        MockBackend backend;
        RegistrySession session(Config(), &backend);
        Enter(session);
        backend.onRegister = [](const RegisterNode&) { return RegisterNodeResult{WireStatus::RetryLater, std::nullopt}; };
        CHECK(Response<RegisterNodeResult>(session.Dispatch(Request(Registration()))).status == WireStatus::RetryLater);
        backend.onHeartbeat = [](const mmo::services::Heartbeat&) { return HeartbeatResult{WireStatus::RetryLater}; };
        CHECK(Response<HeartbeatResult>(session.Dispatch(Request(Beat()))).status == WireStatus::RetryLater);
        backend.onResolve = [](const ResolveRegion& query) {
            ResolveRegionResult result; result.status = WireStatus::NotOwner; result.region = query.region;
            return result;
        };
        CHECK(Response<ResolveRegionResult>(session.Dispatch(Request(Query()))).status == WireStatus::NotOwner);
        CHECK(!session.IsClosed() && session.IsRegistered() && session.RegistrationEpoch() == 17);
        backend.onResolve = [](const ResolveRegion&) { auto result = Route(); result.ready = false; return result; };
        CHECK(Response<ResolveRegionResult>(session.Dispatch(Request(Query()))).status == WireStatus::RetryLater);
        CHECK(!session.IsClosed() && session.IsRegistered() && session.RegistrationEpoch() == 17);
    }
}

int main()
{
    try
    {
        FullFlowAndOrdering();
        RepeatedFramesReachCurrentBackendState();
        IdentityRoleAndUnexpectedMessages();
        AclAndUnavailableBackend();
        BackendFailuresAndRouteValidation();
        BackendRevocationClosesAndClearsAuthority();
        std::printf("registry_session_tests: %u checks passed (mock backend, no database/HA)\n", checks);
        return 0;
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "registry_session_tests: %s\n", error.what());
        return 1;
    }
}
