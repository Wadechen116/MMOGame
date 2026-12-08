#ifndef ASIO_STANDALONE
#define ASIO_STANDALONE
#endif
#include <asio/ip/address.hpp>
#include "RegistryControlClient.h"

#include <algorithm>
#include <limits>

namespace mmo::services {
namespace {
constexpr uint64_t MaxCounter = UINT64_C(0x7fffffffffffffff);

bool NumericEndpoint(const std::string& text, uint16_t port, ServiceEndpoint& output)
{
    asio::error_code error;
    const auto address = asio::ip::make_address(text, error);
    if (error || !port) return false;
    ServiceEndpoint endpoint;
    endpoint.port = port;
    if (address.is_v4())
    {
        endpoint.family = 4;
        const auto bytes = address.to_v4().to_bytes();
        std::copy(bytes.begin(), bytes.end(), endpoint.address.begin());
    }
    else
    {
        endpoint.family = 6;
        endpoint.address = address.to_v6().to_bytes();
    }
    if (!control_codec_detail::ValidEndpoint(endpoint)) return false;
    output = endpoint;
    return true;
}
bool SameEndpoint(const ServiceEndpoint& a, const ServiceEndpoint& b)
{ return a.family == b.family && a.port == b.port && a.address == b.address; }
bool SameRegion(const ControlRegion& a, const ControlRegion& b)
{ return a.world == b.world && a.map == b.map && a.region == b.region; }
RegisterNodeResult RegisterRefusal(WireStatus status) { return {status, std::nullopt}; }
ResolveRegionResult ResolveRefusal(const ResolveRegion& query, WireStatus status)
{
    ResolveRegionResult result;
    result.status = status; result.region = query.region;
    return result;
}
mmo::core::RegResult CoreResult(WireStatus status, uint64_t epoch,
                                std::optional<uint64_t> freshnessReferenceMs = std::nullopt)
{
    using mmo::core::RegStatus;
    if (status == WireStatus::Ok) return {RegStatus::Ok, {}, epoch, freshnessReferenceMs};
    if (status == WireStatus::RetryLater || status == WireStatus::Overloaded)
        return {RegStatus::RetryLater, "registry unavailable or request outcome unknown", 0};
    return {RegStatus::Refused, "registry refused the authenticated registration/request", 0};
}
} // namespace

struct RegistryControlClient::Impl {
    using Deadline = RegistryControlClient::Deadline;
    using Clock = RegistryControlClient::Clock;
    struct PendingHeartbeat { mmo::services::Heartbeat value; Frame frame; uint64_t originalStartMs = 0; };

    explicit Impl(Config settings) : config(std::move(settings))
    {
        ServiceEndpoint target;
        if (!config.tls.localNode || !config.tls.localBoot || !config.tls.expectedPeerNode ||
            !config.tls.timeoutMs || config.tls.caFile.empty() || config.tls.certificateFile.empty() ||
            config.tls.privateKeyFile.empty() || !config.requestNamespaceHi ||
            !config.rpcTimeoutMs || config.rpcTimeoutMs > 60000 ||
            !NumericEndpoint(config.numericAddress, config.port, target))
            throw std::invalid_argument("invalid Registry control client configuration");
        static_cast<void>(EncodeControl(config.registration));
    }

    Deadline Budget(Deadline requested) const
    { return (std::min)(requested, Clock::now() + std::chrono::milliseconds(config.rpcTimeoutMs)); }
    static uint64_t SteadyMs()
    { return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count()); }
    static uint32_t Remaining(Deadline deadline)
    {
        const auto now = Clock::now();
        if (now >= deadline) return 0;
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        return remaining <= 0 ? 0 : static_cast<uint32_t>((std::min)(remaining, int64_t{60000}));
    }
    void Disconnect()
    {
        if (channel) channel->Close();
        channel.reset();
        sessionRegistered = false;
    }
    void ObserveStatus(WireStatus status)
    {
        if (status == WireStatus::Unauthorized || status == WireStatus::StaleEpoch)
        {
            refused = status;
            Disconnect();
        }
    }
    std::optional<RegistryRequestId> NextId()
    {
        if (requestIdsExhausted) return std::nullopt;
        const RegistryRequestId id{config.requestNamespaceHi, nextRequest};
        if (nextRequest == (std::numeric_limits<uint64_t>::max)()) requestIdsExhausted = true;
        else ++nextRequest;
        return id;
    }
    Frame Request(const ControlMessage& message, RegistryRequestId id) const
    {
        return {MessageTypeOf(message), id.hi, id.lo, config.tls.localNode, config.tls.localBoot, EncodeControl(message)};
    }
    bool SetTimeout(Deadline deadline)
    {
        const auto remaining = Remaining(deadline);
        return channel && remaining && channel->SetOperationTimeout(remaining);
    }
    template <typename Response>
    std::optional<Response> Exchange(const Frame& request, ControlType responseType, Deadline deadline,
                                     bool* sendAttempted = nullptr)
    {
        if (!SetTimeout(deadline))
        {
            Disconnect();
            return std::nullopt;
        }
        if (sendAttempted) *sendAttempted = true; // write failure may still have delivered a complete request
        if (!channel->SendFrame(request) || !Remaining(deadline) ||
            !SetTimeout(deadline))
        {
            Disconnect();
            return std::nullopt;
        }
        Frame response;
        if (!channel->ReceiveFrame(response) || !Remaining(deadline) ||
            channel->PeerNode() != config.tls.expectedPeerNode || !channel->PeerBoot() ||
            response.sourceNode != channel->PeerNode() || response.sourceBoot != channel->PeerBoot() ||
            response.requestHi != request.requestHi || response.requestLo != request.requestLo ||
            response.type != static_cast<uint16_t>(responseType))
        {
            Disconnect();
            return std::nullopt;
        }
        ControlMessage decoded;
        if (!DecodeControl(response.type, response.payload, decoded) || !std::holds_alternative<Response>(decoded) ||
            !Remaining(deadline))
        {
            Disconnect();
            return std::nullopt;
        }
        return std::get<Response>(decoded);
    }
    WireStatus EnsureSession(Deadline deadline)
    {
        if (refused) return *refused;
        if (channel && channel->IsOpen()) return WireStatus::Ok;
        Disconnect();
        const auto remaining = Remaining(deadline);
        if (remaining < 2) return WireStatus::RetryLater;
        auto tls = config.tls;
        // TCP connect and TLS handshake each receive at most half the remaining
        // whole-RPC budget. Every later operation recomputes its own remainder.
        tls.timeoutMs = (std::min)(tls.timeoutMs, remaining / 2);
        channel = NodeChannel::Connect(tls, config.numericAddress, config.port);
        if (!channel || !Remaining(deadline) || channel->PeerNode() != tls.expectedPeerNode)
        {
            Disconnect();
            return WireStatus::RetryLater;
        }
        const auto hello = Exchange<NodeHelloResult>(Request(NodeHello{config.registration.role},
            {config.requestNamespaceHi, 2}), ControlType::NodeHelloResult, deadline);
        if (!hello) return WireStatus::RetryLater;
        ObserveStatus(hello->status);
        if (hello->status != WireStatus::Ok) Disconnect();
        return hello->status;
    }
    RegisterNodeResult Register(Deadline deadline)
    {
        const uint64_t startedAtMs = SteadyMs();
        const auto session = EnsureSession(deadline);
        if (session != WireStatus::Ok) return RegisterRefusal(session);
        bool sendAttempted = false;
        const auto result = Exchange<RegisterNodeResult>(Request(config.registration,
            {config.requestNamespaceHi, 1}), ControlType::RegisterNodeResult, deadline, &sendAttempted);
        if (sendAttempted && !registrationOriginalStartMs) registrationOriginalStartMs = startedAtMs;
        if (!result) return RegisterRefusal(WireStatus::RetryLater);
        ObserveStatus(result->status);
        if (result->status == WireStatus::Ok)
        {
            if (*result->registrationEpoch > MaxCounter)
            {
                Disconnect();
                return RegisterRefusal(WireStatus::RetryLater);
            }
            if (epoch && epoch != *result->registrationEpoch)
            {
                ObserveStatus(WireStatus::StaleEpoch);
                return RegisterRefusal(WireStatus::StaleEpoch);
            }
            epoch = *result->registrationEpoch;
            sessionRegistered = true;
        }
        return *result;
    }
    RegisterNodeResult EnsureRegistered(Deadline deadline)
    {
        if (refused) return RegisterRefusal(*refused);
        if (channel && channel->IsOpen() && sessionRegistered) return {WireStatus::Ok, epoch};
        return Register(deadline);
    }
    HeartbeatResult Heartbeat(const mmo::services::Heartbeat& value, Deadline deadline)
    {
        if (refused) return {*refused};
        std::vector<uint8_t> canonical;
        try { canonical = EncodeControl(value); }
        catch (const std::invalid_argument&) { return {WireStatus::InvalidInput}; }
        if (pendingHeartbeat && pendingHeartbeat->frame.payload != canonical) return {WireStatus::Conflict};
        if (value.counter > MaxCounter || value.registrationEpoch > MaxCounter ||
            (epoch && value.registrationEpoch != epoch)) return {WireStatus::InvalidInput};
        if (!pendingHeartbeat)
        {
            if (completedHeartbeat && value.counter <= completedHeartbeat->value.counter)
            {
                if (value.counter != completedHeartbeat->value.counter || canonical != completedHeartbeat->frame.payload)
                    return {WireStatus::Conflict};
                // A known-success equal-counter replay also leaves DB health
                // unchanged. Revalidate remotely with the SAME identity/origin.
                pendingHeartbeat = completedHeartbeat;
            }
            else
            {
                const auto id = NextId();
                if (!id) return {WireStatus::Overloaded};
                pendingHeartbeat = PendingHeartbeat{value, Frame{static_cast<uint16_t>(ControlType::Heartbeat),
                    id->hi, id->lo, config.tls.localNode, config.tls.localBoot, std::move(canonical)}, SteadyMs()};
            }
        }
        const auto registration = EnsureRegistered(deadline);
        if (registration.status != WireStatus::Ok) return {registration.status};
        if (value.registrationEpoch != epoch)
        {
            pendingHeartbeat.reset();
            return {WireStatus::InvalidInput};
        }
        const auto result = Exchange<HeartbeatResult>(pendingHeartbeat->frame, ControlType::HeartbeatResult, deadline);
        if (!result) return {WireStatus::RetryLater}; // exact pending body/RequestId survive reconnect
        ObserveStatus(result->status);
        if (result->status != WireStatus::RetryLater && result->status != WireStatus::Overloaded)
        {
            if (result->status == WireStatus::Ok)
            {
                completedHeartbeat = pendingHeartbeat;
                if (value.counter >= nextHeartbeatCounter)
                {
                    if (value.counter == MaxCounter) heartbeatCountersExhausted = true;
                    else nextHeartbeatCounter = value.counter + 1;
                }
            }
            pendingHeartbeat.reset();
        }
        return *result;
    }
    ResolveRegionResult Resolve(const ResolveRegion& query, Deadline deadline)
    {
        lastResolveAuthenticated = false;
        if (!control_codec_detail::Valid(query)) return ResolveRefusal(query, WireStatus::InvalidInput);
        const auto registration = EnsureRegistered(deadline);
        if (registration.status != WireStatus::Ok) return ResolveRefusal(query, registration.status);
        const auto id = NextId();
        if (!id) return ResolveRefusal(query, WireStatus::Overloaded);
        const auto result = Exchange<ResolveRegionResult>(Request(query, *id), ControlType::ResolveRegionResult, deadline);
        if (!result) return ResolveRefusal(query, WireStatus::RetryLater);
        if (!SameRegion(result->region, query.region))
        {
            Disconnect();
            return ResolveRefusal(query, WireStatus::RetryLater);
        }
        lastResolveAuthenticated = true;
        ObserveStatus(result->status);
        return *result;
    }

    Config config;
    std::unique_ptr<NodeChannel> channel;
    bool sessionRegistered = false, requestIdsExhausted = false, heartbeatCountersExhausted = false;
    uint64_t epoch = 0, nextRequest = 3, nextHeartbeatCounter = 1;
    bool lastResolveAuthenticated = false;
    std::optional<WireStatus> refused;
    std::optional<PendingHeartbeat> pendingHeartbeat;
    std::optional<PendingHeartbeat> completedHeartbeat;
    std::optional<uint64_t> registrationOriginalStartMs;
};

RegistryControlClient::RegistryControlClient(Config config) : impl_(std::make_unique<Impl>(std::move(config))) {}
RegistryControlClient::~RegistryControlClient() = default;
RegisterNodeResult RegistryControlClient::Register(Deadline deadline) { return impl_->Register(impl_->Budget(deadline)); }
HeartbeatResult RegistryControlClient::Heartbeat(const mmo::services::Heartbeat& value, Deadline deadline)
{ return impl_->Heartbeat(value, impl_->Budget(deadline)); }
ResolveRegionResult RegistryControlClient::Resolve(const ResolveRegion& query, Deadline deadline)
{ return impl_->Resolve(query, impl_->Budget(deadline)); }

mmo::core::RegResult RegistryControlClient::Register(uint64_t node, uint64_t boot,
    const mmo::core::RegistrarEndpoint& advertised, uint32_t capacity)
{ return RegisterWithBudget(node, boot, advertised, capacity, impl_->config.rpcTimeoutMs); }
mmo::core::RegResult RegistryControlClient::RegisterWithBudget(uint64_t node, uint64_t boot,
    const mmo::core::RegistrarEndpoint& advertised, uint32_t capacity, uint32_t remainingMs)
{
    if (!remainingMs) return CoreResult(WireStatus::RetryLater, impl_->epoch);
    ServiceEndpoint endpoint;
    if (impl_->config.registration.role != ControlRole::Map || node != impl_->config.tls.localNode ||
        boot != impl_->config.tls.localBoot || capacity != impl_->config.registration.capacity ||
        !NumericEndpoint(advertised.ip, advertised.port, endpoint) ||
        !SameEndpoint(endpoint, impl_->config.registration.endpoint))
        return {mmo::core::RegStatus::Refused, "registry advertisement differs from configured node/boot/endpoint/capacity", 0};
    const auto result = Register(Clock::now() + std::chrono::milliseconds(remainingMs));
    return CoreResult(result.status, impl_->epoch, LastRegistrationFreshnessReferenceMs());
}
mmo::core::RegResult RegistryControlClient::Heartbeat()
{
    const auto deadline = impl_->Budget(Deadline::max());
    const auto registration = impl_->EnsureRegistered(deadline);
    if (registration.status != WireStatus::Ok) return CoreResult(registration.status, impl_->epoch);
    if (!impl_->pendingHeartbeat && impl_->heartbeatCountersExhausted)
        return {mmo::core::RegStatus::Refused, "registry heartbeat counter exhausted", 0};
    const mmo::services::Heartbeat heartbeat = impl_->pendingHeartbeat ? impl_->pendingHeartbeat->value
        : mmo::services::Heartbeat{impl_->epoch, impl_->nextHeartbeatCounter, 0, 0, 0, true, false};
    const auto result = impl_->Heartbeat(heartbeat, deadline);
    return CoreResult(result.status, impl_->epoch, LastHeartbeatFreshnessReferenceMs());
}
uint64_t RegistryControlClient::RegistrationEpoch() const { return impl_->epoch; }
std::optional<uint64_t> RegistryControlClient::LastHeartbeatFreshnessReferenceMs() const
{ return impl_->completedHeartbeat ? std::optional<uint64_t>{impl_->completedHeartbeat->originalStartMs} : std::nullopt; }
std::optional<uint64_t> RegistryControlClient::LastRegistrationFreshnessReferenceMs() const
{ return impl_->epoch ? impl_->registrationOriginalStartMs : std::nullopt; }
bool RegistryControlClient::IsRefused() const { return impl_->refused.has_value(); }
bool RegistryControlClient::LastResolveAuthenticated() const { return impl_->lastResolveAuthenticated; }
bool RegistryControlClient::IsConnected() const { return impl_->channel && impl_->channel->IsOpen(); }
void RegistryControlClient::Close() { impl_->Disconnect(); }

} // namespace mmo::services
