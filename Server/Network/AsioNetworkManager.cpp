#ifndef ASIO_STANDALONE
#define ASIO_STANDALONE
#endif
#include <asio.hpp>
#include "AsioNetworkManager.h"
#include "../Platform/Platform.h"
#include "../Services/RouteOpenCodec.h"
#ifdef MMO_HAS_GATEWAY_INGRESS
#include <asio/ssl.hpp>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#endif

#include <array>
#include <algorithm>
#include <cstdio>
#include <condition_variable>
#include <deque>
#include <exception>
#include <limits>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace mmo::net::detail {
using Tcp = asio::ip::tcp;
struct GatewayAuthorityState {
    std::mutex mutex;
    mmo::net::GatewayAuthoritySnapshot snapshot;
};
bool ValidIngress(const mmo::net::GatewayIngressConfig& config)
{
    if (!config.localNode || !config.localBoot || config.localBoot > uint64_t(INT64_MAX) ||
        config.caFile.empty() || config.certificateFile.empty() || config.privateKeyFile.empty() ||
        config.allowedGateways.empty() || config.allowedGateways.size() > 256 ||
        !config.handshakeTimeoutMs || config.handshakeTimeoutMs > 60000 ||
        !config.maxHandshakes || config.maxHandshakes > 4096) return false;
    std::set<uint64_t> nodes;
    for (const auto& peer : config.allowedGateways)
        if (!peer.node || peer.node == config.localNode || !peer.boot || peer.boot > uint64_t(INT64_MAX) ||
            !nodes.insert(peer.node).second) return false;
    return true;
}
#ifdef MMO_HAS_GATEWAY_INGRESS
using TlsStream = asio::ssl::stream<Tcp::socket&>;
constexpr unsigned int GatewayHostFlags = X509_CHECK_FLAG_NO_WILDCARDS | X509_CHECK_FLAG_NEVER_CHECK_SUBJECT;
std::string NodeName(uint64_t node) { return "node" + std::to_string(node) + ".mmo.internal"; }
#endif

struct SessionState;
struct SessionData
{
    // Set exactly once by Admit before sessions publication; never upgraded by
    // authentication, player bytes, or subsequent authority snapshots.
    mmo::net::IngressSecurity ingressSecurity = mmo::net::IngressSecurity::Unknown;
    std::weak_ptr<TransportCore> owner;
    std::atomic<bool> authenticated{false};
    // Lane loginpool: auth-wait accounting (game thread writes, IO timer reads), guarded by authWaitMutex.
    std::mutex authWaitMutex;
    uint64_t authWaitedMs = 0;
    uint64_t authWaitSince = 0;  // 0 = not waiting
    std::atomic<bool> peerReadEnded{false};
    std::atomic<bool> wakeScheduled{false};
    std::mutex sendMutex;
    std::deque<std::shared_ptr<std::vector<char>>> outgoing;
    size_t allocatedSendBytes = 0; // pending buffers plus the buffer held by async_write
    size_t maxSendBytes = 0;
    // Guarded by the owner's event mutex; includes events not yet consumed by Update.
    size_t pendingEvents = 0;
    size_t pendingEventBytes = 0;
    // Immutable after publication in sessions; game callbacks revalidate this
    // tuple against the same snapshot as the IO owner, including its deadline.
    std::optional<mmo::services::RouteOpenRequest> gatewayRoute;
    // Owner/game-thread fields; never accessed by IO handlers.
    bool connectNotified = false;
    bool disconnectNotified = false;
};

struct SessionState
{
    SessionState(Tcp::socket incoming, std::shared_ptr<AsioNetworkSession> publicSession)
        : socket(std::move(incoming)), session(std::move(publicSession)) {}
    Tcp::socket socket; // only IO thread accesses or destroys the native socket
    std::shared_ptr<AsioNetworkSession> session;
    std::array<char, 4096> readBuffer{};
    std::vector<char> partial;
    uint64_t acceptedAt = 0;
    uint64_t partialStartedAt = 0;
    bool hasPartialFrame = false;
    bool closed = false;
    bool writing = false;
    bool admitted = false, ingressPending = false;
#ifdef MMO_HAS_GATEWAY_INGRESS
    std::unique_ptr<TlsStream> tls;
    uint64_t peerNode = 0;
    mmo::services::RouteOpenRequest route;
    mmo::services::RouteOpenRequestRecord routeInput{};
    mmo::services::RouteOpenReplyRecord routeOutput{};
#endif
};

struct Event
{
    std::shared_ptr<AsioNetworkSession> session; // no socket/io_context ownership escapes to the game thread
    PacketType type{};
    std::vector<char> payload;
    size_t Charge() const { return sizeof(PacketHeader) + payload.size(); }
};

struct TransportCore : std::enable_shared_from_this<TransportCore>
{
    TransportCore(AsioNetworkManager::Config limits, std::optional<mmo::net::GatewayIngressConfig> gateway,
                  std::shared_ptr<GatewayAuthorityState> authorityState)
        : config(limits), ingress(std::move(gateway)), authority(std::move(authorityState)),
          work(asio::make_work_guard(io)), acceptor(io), timer(io) {}

    const AsioNetworkManager::Config config;
    const std::optional<mmo::net::GatewayIngressConfig> ingress;
    std::shared_ptr<GatewayAuthorityState> authority;
    std::atomic<size_t> handshakes{0}; // unfinished TLS and RouteOpen share the same quota
#ifdef MMO_HAS_GATEWAY_INGRESS
    std::unique_ptr<asio::ssl::context> tlsContext;
#endif
    asio::io_context io;
    asio::executor_work_guard<asio::io_context::executor_type> work;
    Tcp::acceptor acceptor;
    asio::steady_timer timer;
    std::atomic<bool> running{false};
    std::mutex postMutex; // prevents posting work after shutdown reset the work guard
    uint16_t boundPort = 0;
    // Written once by Initialize before the IO thread starts; read-only afterwards (DevFeatureIngress.h).
    DevelopmentFeatureProfile::Profile devProfile = DevelopmentFeatureProfile::Profile::Disabled;
    DungeonDevProfile::Profile dungeonProfile = DungeonDevProfile::Profile::Disabled;  // same write-once rule
    TownDevProfile::Profile townProfile = TownDevProfile::Profile::Disabled;           // same write-once rule
    TownAdvDevProfile::Profile townAdvProfile = TownAdvDevProfile::Profile::Disabled;  // lane server6, same rule
    std::string boundAddress;
    uint64_t nextSessionId = 1;
    bool stopping = false; // IO thread only
    std::unordered_map<uint32_t, std::shared_ptr<SessionState>> states; // IO thread only
    mutable std::mutex sessionsMutex;
    std::unordered_map<uint32_t, std::shared_ptr<AsioNetworkSession>> sessions;
    mutable std::mutex eventsMutex;
    std::deque<Event> events;
    size_t eventBytes = 0;
    uint64_t eventEpoch = 0; // guarded by eventsMutex; includes lifecycle changes without allocating events
    std::condition_variable activity;

    void SignalActivity()
    {
        std::lock_guard<std::mutex> lock(eventsMutex);
        ++eventEpoch;
        activity.notify_one();
    }

    bool Open(uint16_t port, const asio::ip::address_v4& bindAddr)
    {
        if (!config.maxConnections || !config.maxPendingEvents || !config.maxPendingEventBytes ||
            !config.maxSessionEvents || !config.maxSessionEventBytes || !config.maxQueuedSendBytes ||
            !config.timerIntervalMs || !config.loginTimeoutMs || config.loginHardCapMs < config.loginTimeoutMs || !config.idleTimeoutMs || !config.partialFrameTimeoutMs)
            return false;
        if (ingress)
        {
            if (!ValidIngress(*ingress)) return false;
#ifdef MMO_HAS_GATEWAY_INGRESS
            try {
                tlsContext = std::make_unique<asio::ssl::context>(asio::ssl::context::tls);
                auto& context = *tlsContext;
                if (SSL_CTX_set_min_proto_version(context.native_handle(), TLS1_2_VERSION) != 1) return false;
                context.set_options(asio::ssl::context::default_workarounds | asio::ssl::context::no_compression);
                context.set_verify_mode(asio::ssl::verify_peer | asio::ssl::verify_fail_if_no_peer_cert);
                context.load_verify_file(ingress->caFile);
                context.use_certificate_chain_file(ingress->certificateFile);
                context.set_password_callback([](size_t, asio::ssl::context::password_purpose) { return std::string{}; });
                context.use_private_key_file(ingress->privateKeyFile, asio::ssl::context::pem);
                if (SSL_CTX_check_private_key(context.native_handle()) != 1) return false;
                const auto name = NodeName(ingress->localNode);
                if (X509_check_host(SSL_CTX_get0_certificate(context.native_handle()), name.c_str(), name.size(),
                                    GatewayHostFlags, nullptr) != 1) return false;
            } catch (...) { return false; }
#else
            return false;
#endif
        }
        asio::error_code error;
        acceptor.open(Tcp::v4(), error);
        if (error) return false;
#ifdef _WIN32
        const int exclusive = 1;
        if (setsockopt(acceptor.native_handle(), SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
            reinterpret_cast<const char*>(&exclusive), static_cast<int>(sizeof(exclusive))) == SOCKET_ERROR)
            return false;
#else
        acceptor.set_option(asio::socket_base::reuse_address(true), error);
        if (error) return false;
#endif
        acceptor.bind(Tcp::endpoint(bindAddr, port), error);
        if (error) return false;
        acceptor.listen(asio::socket_base::max_listen_connections, error);
        if (error) return false;
        const auto endpoint = acceptor.local_endpoint(error);
        if (error) return false;
        boundPort = endpoint.port();
        boundAddress = endpoint.address().to_string();
        return true;
    }

    std::vector<std::shared_ptr<AsioNetworkSession>> SnapshotSessions() const
    {
        std::vector<std::shared_ptr<AsioNetworkSession>> result;
        std::lock_guard<std::mutex> lock(sessionsMutex);
        result.reserve(sessions.size());
        for (const auto& entry : sessions) result.push_back(entry.second);
        return result;
    }

    void Accept()
    {
        if (!running) return;
        auto self = shared_from_this();
        acceptor.async_accept([self](const asio::error_code& error, Tcp::socket socket) {
            if (!self->running) return;
            if (!error)
            {
                if (NetworkPolicy::CanAcceptSession(self->states.size(), self->config.maxConnections) &&
                    (!self->ingress || self->handshakes < self->ingress->maxHandshakes) &&
                    self->nextSessionId <= (std::numeric_limits<uint32_t>::max)())
                {
                    asio::error_code optionError;
                    socket.set_option(Tcp::no_delay(true), optionError);
                    if (optionError)
                    {
                        self->Accept();
                        return;
                    }
                    auto data = std::make_shared<SessionData>();
                    data->owner = self;
                    data->maxSendBytes = self->config.maxQueuedSendBytes;
                    auto session = std::shared_ptr<AsioNetworkSession>(new AsioNetworkSession(
                        static_cast<uint32_t>(self->nextSessionId++), data));
                    auto state = std::make_shared<SessionState>(std::move(socket), session);
                    state->acceptedAt = mmo::platform::NowMs();
                    session->lastHeartbeat = state->acceptedAt;
                    self->states.emplace(session->sessionId, state);
                    if (self->ingress) {
                        state->ingressPending = true;
                        ++self->handshakes;
#ifdef MMO_HAS_GATEWAY_INGRESS
                        self->BeginGateway(state);
#endif
                    } else self->Admit(state);
                }
                // Rejected sockets are destroyed here on the IO thread.
            }
            if (self->running) self->Accept();
        });
    }

    void Admit(const std::shared_ptr<SessionState>& state)
    {
        if (state->closed || !running) { Close(state, "admit-stopped"); return; }
        if (state->admitted) return;
        if (state->ingressPending) { state->ingressPending = false; --handshakes; }
        state->admitted = true;
        auto& data = *state->session->data_;
        auto security = mmo::net::IngressSecurity::Plaintext;
#ifdef MMO_HAS_GATEWAY_INGRESS
        if (state->tls) {
            data.gatewayRoute = state->route;
            if (state->route.version == mmo::services::RouteOpenAssuranceVersion && state->route.frontendTls)
                security = mmo::net::IngressSecurity::FrontendTlsAttested;
        }
#endif
        data.ingressSecurity = security;
        {
            std::lock_guard<std::mutex> lock(sessionsMutex);
            sessions.emplace(state->session->sessionId, state->session);
        }
        SignalActivity();
        Read(state);
    }

#ifdef MMO_HAS_GATEWAY_INGRESS
    mmo::services::RouteOpenStatus CheckGateway(const std::shared_ptr<SessionState>& state)
    {
        using namespace mmo::services;
        const auto& request = state->route;
        if (!ingress || request.gatewayNode != state->peerNode) return RouteOpenStatus::Refused;
        if (state->ingressPending && NetworkPolicy::DeadlineElapsed(mmo::platform::NowMs(),
                state->acceptedAt, ingress->handshakeTimeoutMs)) return RouteOpenStatus::Unavailable;
        const auto found = std::find_if(ingress->allowedGateways.begin(), ingress->allowedGateways.end(),
            [&](const auto& peer) { return peer.node == request.gatewayNode && peer.boot == request.gatewayBoot; });
        if (found == ingress->allowedGateways.end()) return RouteOpenStatus::Refused;
        if (request.ownerNode != ingress->localNode || request.ownerBoot != ingress->localBoot)
            return RouteOpenStatus::NotOwner;
        std::lock_guard<std::mutex> lock(authority->mutex);
        const auto& current = authority->snapshot;
        if (!current.ready || mmo::platform::NowMs() >= current.validUntilMs) return RouteOpenStatus::Unavailable;
        if (request.ownerNode != current.ownerNode || request.ownerBoot != current.ownerBoot ||
            request.ownerEpoch != current.ownerEpoch || request.region.world != current.region.world ||
            request.region.map != current.region.map || request.region.region != current.region.region)
            return RouteOpenStatus::NotOwner;
        return RouteOpenStatus::Ok;
    }

    void BeginGateway(const std::shared_ptr<SessionState>& state)
    {
        state->tls = std::make_unique<TlsStream>(state->socket, *tlsContext);
        const auto weak = weak_from_this();
        state->tls->async_handshake(asio::ssl::stream_base::server, [weak, state](const asio::error_code& error) {
            const auto self = weak.lock();
            if (!self) return;
            if (state->closed || !self->running || error ||
                SSL_get_verify_result(state->tls->native_handle()) != X509_V_OK) { self->Close(state, "tls-handshake"); return; }
            std::unique_ptr<X509, decltype(&X509_free)> certificate(
                SSL_get1_peer_certificate(state->tls->native_handle()), X509_free);
            if (!certificate) { self->Close(state, "tls-no-cert"); return; }
            for (const auto& peer : self->ingress->allowedGateways) {
                const auto name = NodeName(peer.node);
                const int matched = X509_check_host(certificate.get(), name.c_str(), name.size(), GatewayHostFlags, nullptr);
                if (matched < 0 || (matched == 1 && state->peerNode)) { self->Close(state, "tls-cert-match"); return; }
                if (matched == 1) state->peerNode = peer.node;
            }
            if (!state->peerNode) { self->Close(state, "tls-unknown-gateway"); return; }
            self->ReadGateway(state);
        });
    }

    void ReadGateway(const std::shared_ptr<SessionState>& state)
    {
        const auto weak = weak_from_this();
        asio::async_read(*state->tls, asio::buffer(state->routeInput),
            [weak, state](const asio::error_code& error, size_t) {
                using namespace mmo::services;
                const auto self = weak.lock();
                if (!self) return;
                if (state->closed || !self->running || error ||
                    !DecodeRouteOpenRequest(state->routeInput, state->route)) { self->Close(state, "route-open-read"); return; }
                const auto status = self->CheckGateway(state);
                state->routeOutput = EncodeRouteOpenReply(RouteOpenReply{state->route, status});
                asio::async_write(*state->tls, asio::buffer(state->routeOutput),
                    [weak, state, status](const asio::error_code& writeError, size_t) {
                        const auto owner = weak.lock();
                        if (!owner) return;
                        // Recheck after the potentially blocked final write, before callbacks or player bytes.
                        if (state->closed || !owner->running || writeError || status != RouteOpenStatus::Ok ||
                            owner->CheckGateway(state) != RouteOpenStatus::Ok) { owner->Close(state, "route-open-refused"); return; }
                        owner->Admit(state);
                    });
            });
    }
#endif

    bool AuthorityCurrent(const std::shared_ptr<SessionState>& state)
    {
#ifdef MMO_HAS_GATEWAY_INGRESS
        if (state->tls && state->admitted) {
            const auto status = CheckGateway(state);
            if (status == mmo::services::RouteOpenStatus::Ok) return true;
            uint64_t validUntil = 0; bool ready = false;
            {
                std::lock_guard<std::mutex> lock(authority->mutex);
                validUntil = authority->snapshot.validUntilMs; ready = authority->snapshot.ready;
            }
            if (!state->closed)
                std::printf("[NETCLOSE] authority detail session %u status=%d ready=%d now=%llu validUntil=%llu\n",
                    state->session->sessionId, static_cast<int>(status), ready ? 1 : 0,
                    static_cast<unsigned long long>(mmo::platform::NowMs()), static_cast<unsigned long long>(validUntil));
            Close(state, "authority-lapsed"); return false;
        }
#else
        static_cast<void>(state);
#endif
        return true;
    }

    bool CanDispatch(const std::shared_ptr<AsioNetworkSession>& session) const
    {
        const auto& route = session->data_->gatewayRoute;
        if (!route) return !ingress;
        std::lock_guard<std::mutex> lock(authority->mutex);
        const auto& current = authority->snapshot;
        return current.ready && mmo::platform::NowMs() < current.validUntilMs &&
            route->ownerNode == current.ownerNode && route->ownerBoot == current.ownerBoot &&
            route->ownerEpoch == current.ownerEpoch && route->region.world == current.region.world &&
            route->region.map == current.region.map && route->region.region == current.region.region;
    }

    bool EnqueuePacket(const std::shared_ptr<AsioNetworkSession>& session, PacketType type,
        const char* payload, size_t size)
    {
        Event event{session, type, std::vector<char>(payload, payload + size)};
        const size_t bytes = event.Charge();
        std::lock_guard<std::mutex> lock(eventsMutex);
        auto& data = *session->data_;
        if (events.size() >= config.maxPendingEvents || data.pendingEvents >= config.maxSessionEvents ||
            bytes > config.maxPendingEventBytes - eventBytes ||
            bytes > config.maxSessionEventBytes - data.pendingEventBytes)
            return false;
        events.push_back(std::move(event));
        eventBytes += bytes;
        ++data.pendingEvents;
        data.pendingEventBytes += bytes;
        ++eventEpoch;
        activity.notify_one();
        return true;
    }

    void Read(const std::shared_ptr<SessionState>& state)
    {
        if (state->closed || !running || !state->session->IsLive() || !AuthorityCurrent(state)) { Close(state, state->session->IsLive() ? "read-stopped" : "session-not-live"); return; }
        const auto weak = weak_from_this();
        auto complete = [weak, state](const asio::error_code& error, size_t count) {
                const auto self = weak.lock();
                if (!self) return;
                if (state->closed || !self->running || !state->session->IsLive() || !self->AuthorityCurrent(state)) { self->Close(state, state->session->IsLive() ? "read-stopped" : "session-not-live"); return; }
                if (count)
                {
                    state->partial.insert(state->partial.end(), state->readBuffer.data(), state->readBuffer.data() + count);
                    size_t consumed = 0;
                    while (consumed < state->partial.size())
                    {
                        PacketHeader header{};
                        const auto status = mmo::net::InspectIngress(state->partial.data() + consumed,
                            state->partial.size() - consumed, header, self->devProfile, self->dungeonProfile, self->townProfile,
                            self->townAdvProfile);
                        if (status == PacketValidation::FrameStatus::Invalid) { self->Close(state, "invalid-frame"); return; }
                        if (status == PacketValidation::FrameStatus::Incomplete) break;
                        if (!self->EnqueuePacket(state->session, header.type,
                            state->partial.data() + consumed + sizeof(header), header.size))
                        {
                            self->Close(state, "event-queue-full"); // bounded packet queue, no control event slot needed
                            return;
                        }
                        state->session->lastHeartbeat = mmo::platform::NowMs();
                        consumed += sizeof(header) + header.size;
                    }
                    state->partial.erase(state->partial.begin(), state->partial.begin() + static_cast<std::ptrdiff_t>(consumed));
                    if (state->partial.empty()) state->hasPartialFrame = false;
                    else if (!state->hasPartialFrame || consumed)
                    {
                        state->hasPartialFrame = true;
                        state->partialStartedAt = mmo::platform::NowMs();
                    }
                }
                if (error)
                {
                    if (error == asio::error::eof && state->partial.empty())
                    {
                        state->session->data_->peerReadEnded = true; // Update dispatches preceding packets before FIN
                        self->SignalActivity();
                    }
                    else self->Close(state, error == asio::error::eof ? "peer-eof-partial" : "read-error");
                    return;
                }
                self->Read(state);
            };
#ifdef MMO_HAS_GATEWAY_INGRESS
        if (state->tls) state->tls->async_read_some(asio::buffer(state->readBuffer), std::move(complete));
        else
#endif
            state->socket.async_read_some(asio::buffer(state->readBuffer), std::move(complete));
    }

    void Write(const std::shared_ptr<SessionState>& state)
    {
        if (state->closed || !state->session->IsLive() || !AuthorityCurrent(state)) { Close(state, state->session->IsLive() ? "write-stopped" : "session-not-live"); return; }
        if (state->writing) return;
        struct Batch
        {
            std::vector<std::shared_ptr<std::vector<char>>> buffers;
            std::vector<asio::const_buffer> views;
            size_t bytes = 0;
            size_t chargedBytes = 0;
        };
        auto batch = std::make_shared<Batch>();
        batch->buffers.reserve(64);
        batch->views.reserve(64);
        auto data = state->session->data_;
        {
            std::lock_guard<std::mutex> lock(data->sendMutex);
            if (data->outgoing.empty()) return;
            // Gather currently available complete frames without waiting or
            // copying payloads. A single larger frame remains indivisible.
            while (!data->outgoing.empty() && batch->buffers.size() < 64)
            {
                const auto& next = data->outgoing.front();
                if (!batch->buffers.empty() && next->size() > 64 * 1024 - batch->bytes) break;
                batch->bytes += next->size();
                batch->chargedBytes += next->capacity();
                batch->buffers.push_back(std::move(data->outgoing.front()));
                data->outgoing.pop_front();
                batch->views.push_back(asio::buffer(*batch->buffers.back()));
                if (batch->bytes >= 64 * 1024) break;
            }
            state->writing = true;
        }
        const auto weak = weak_from_this();
        auto complete = [weak, state, data, batch](const asio::error_code& error, size_t) {
                {
                    std::lock_guard<std::mutex> lock(data->sendMutex);
                    data->allocatedSendBytes -= batch->chargedBytes;
                }
                state->writing = false;
                if (const auto self = weak.lock())
                {
                    if (error || !self->running) self->Close(state, error ? "write-error" : "write-stopped");
                    else self->Write(state);
                }
            };
#ifdef MMO_HAS_GATEWAY_INGRESS
        if (state->tls) asio::async_write(*state->tls, batch->views, std::move(complete));
        else
#endif
            asio::async_write(state->socket, batch->views, std::move(complete));
    }

    void Wake(uint32_t id, const std::shared_ptr<SessionData>& data)
    {
        if (data->wakeScheduled.exchange(true)) return;
        std::lock_guard<std::mutex> lock(postMutex);
        if (!running) { data->wakeScheduled = false; return; }
        auto self = shared_from_this();
        asio::post(io, [self, id, data] {
            data->wakeScheduled = false;
            const auto it = self->states.find(id);
            if (it == self->states.end()) return;
            if (!it->second->session->IsLive()) self->Close(it->second, "session-not-live");
            else self->Write(it->second);
        });
    }

    // R-65: every server-initiated close logs one bounded line (once per session: the closed latch).
    void Close(const std::shared_ptr<SessionState>& state, const char* reason = "unspecified")
    {
        if (state->closed) return;
        state->closed = true;
#ifdef MMO_HAS_GATEWAY_INGRESS
        const int viaGateway = state->tls ? 1 : 0;
#else
        const int viaGateway = 0;
#endif
        std::printf("[NETCLOSE] session %u reason=%s admitted=%d gateway=%d\n", state->session->sessionId,
            reason, state->admitted ? 1 : 0, viaGateway);
        if (state->ingressPending) { state->ingressPending = false; --handshakes; }
        state->session->isConnected = false;
        state->session->closeRequested = true;
        SignalActivity();
        asio::error_code ignored;
        state->socket.cancel(ignored);
        state->socket.shutdown(Tcp::socket::shutdown_both, ignored);
        state->socket.close(ignored);
        auto data = state->session->data_;
        std::lock_guard<std::mutex> lock(data->sendMutex);
        for (const auto& buffer : data->outgoing) data->allocatedSendBytes -= buffer->capacity();
        data->outgoing.clear(); // in-flight write allocation is released by its cancellation completion
    }

    void Retire(uint32_t id)
    {
        std::lock_guard<std::mutex> lock(postMutex);
        if (!running) return;
        auto self = shared_from_this();
        asio::post(io, [self, id] {
            const auto it = self->states.find(id);
            if (it != self->states.end())
            {
                self->Close(it->second, "retired");
                self->states.erase(it);
            }
            std::lock_guard<std::mutex> sessionLock(self->sessionsMutex);
            self->sessions.erase(id);
        });
    }

    void Tick()
    {
        if (!running) return;
        timer.expires_after(std::chrono::milliseconds(config.timerIntervalMs));
        auto self = shared_from_this();
        timer.async_wait([self](const asio::error_code& error) {
            if (error || !self->running) return;
            const uint64_t now = mmo::platform::NowMs();
            std::vector<uint32_t> retired;
            for (const auto& entry : self->states)
            {
                const auto& state = entry.second;
                if (state->closed) { if (!state->admitted) retired.push_back(entry.first); continue; }
                if (!self->AuthorityCurrent(state)) continue;
                const auto& session = state->session;
                const char* expired = nullptr;
                if (state->ingressPending && NetworkPolicy::DeadlineElapsed(now, state->acceptedAt, self->ingress->handshakeTimeoutMs))
                    expired = "timeout-handshake";
                else if (!session->data_->authenticated)
                {
                    uint64_t waited = 0, since = 0;
                    {
                        std::lock_guard<std::mutex> lock(session->data_->authWaitMutex);
                        waited = session->data_->authWaitedMs;
                        since = session->data_->authWaitSince;
                    }
                    const auto verdict = LoginDeadline::Check(now, state->acceptedAt, waited, since,
                        self->config.loginTimeoutMs, self->config.loginHardCapMs);
                    if (verdict == LoginDeadline::Verdict::Expired) expired = "timeout-login";
                    else if (verdict == LoginDeadline::Verdict::HardCap) expired = "timeout-login-hard";
                }
                if (!expired)
                {
                    if (NetworkPolicy::DeadlineElapsed(now, session->lastHeartbeat.load(), self->config.idleTimeoutMs))
                        expired = "timeout-idle";
                    else if (state->hasPartialFrame && NetworkPolicy::DeadlineElapsed(now, state->partialStartedAt, self->config.partialFrameTimeoutMs))
                        expired = "timeout-partial-frame";
                }
                if (!session->IsLive() || expired) self->Close(state, !session->IsLive() ? "session-not-live" : expired);
            }
            for (const auto id : retired) self->states.erase(id);
            self->Tick();
        });
    }

    size_t EventCount() const
    {
        std::lock_guard<std::mutex> lock(eventsMutex);
        return events.size();
    }

    size_t SessionEventCount(const std::shared_ptr<AsioNetworkSession>& session) const
    {
        std::lock_guard<std::mutex> lock(eventsMutex);
        return session->data_->pendingEvents;
    }

    bool PopEvent(Event& result)
    {
        std::lock_guard<std::mutex> lock(eventsMutex);
        if (events.empty()) return false;
        result = std::move(events.front());
        events.pop_front();
        const size_t bytes = result.Charge();
        eventBytes -= bytes;
        --result.session->data_->pendingEvents;
        result.session->data_->pendingEventBytes -= bytes;
        return true;
    }

    void StopOnIO()
    {
        if (stopping) return;
        stopping = true;
        running = false;
        SignalActivity();
        asio::error_code ignored;
        acceptor.cancel(ignored);
        acceptor.close(ignored);
        timer.cancel();
        for (const auto& entry : states) Close(entry.second, "shutdown");
        states.clear();
        {
            std::lock_guard<std::mutex> lock(sessionsMutex);
            sessions.clear();
        }
        work.reset(); // run() drains cancelled reads/writes/accept/timer before returning
    }

    void RequestStop()
    {
        std::lock_guard<std::mutex> lock(postMutex);
        if (!running.exchange(false)) return;
        for (const auto& session : SnapshotSessions())
        {
            session->isConnected = false;
            session->closeRequested = true;
        }
        auto self = shared_from_this();
        asio::post(io, [self] { self->StopOnIO(); });
    }
};
} // namespace mmo::net::detail

AsioNetworkSession::AsioNetworkSession(uint32_t id, std::shared_ptr<mmo::net::detail::SessionData> data)
    : sessionId(id), data_(std::move(data)) {}
AsioNetworkSession::~AsioNetworkSession() = default; // contains no socket or owning IO-context reference

bool AsioNetworkSession::IsLive() const { return isConnected.load() && !closeRequested.load(); }
mmo::net::IngressSecurity AsioNetworkSession::GetIngressSecurity() const { return data_->ingressSecurity; }
void AsioNetworkSession::MarkAuthenticated() { if (IsLive()) data_->authenticated = true; }
void AsioNetworkSession::SetAuthWait(bool waiting)
{
    const uint64_t now = mmo::platform::NowMs();
    std::lock_guard<std::mutex> lock(data_->authWaitMutex);
    if (waiting)
    {
        if (data_->authWaitSince == 0) data_->authWaitSince = now ? now : 1;
    }
    else if (data_->authWaitSince != 0)
    {
        if (now > data_->authWaitSince) data_->authWaitedMs += now - data_->authWaitSince;
        data_->authWaitSince = 0;
    }
}

void AsioNetworkSession::QueueSend(const void* data, size_t size)
{
    QueueSendImpl(data, size, nullptr);
}

void AsioNetworkSession::QueueSend(std::vector<char>&& data)
{
    QueueSendImpl(data.data(), data.size(), &data);
}

bool AsioNetworkSession::TryQueueSend(std::vector<char>&& data)
{
    return QueueSendImpl(data.data(), data.size(), &data);
}

bool AsioNetworkSession::QueueSendImpl(const void* data, size_t size, std::vector<char>* owned)
{
    if (!size || !IsLive()) return false;
    bool accepted = false;
    {
        std::lock_guard<std::mutex> lock(data_->sendMutex);
        if (!IsLive()) return false;
        size_t charged = owned ? owned->capacity() : size;
        if (!data || !NetworkPolicy::TryReserveBytes(data_->allocatedSendBytes, charged, data_->maxSendBytes))
        {
            isConnected = false;
            closeRequested = true;
        }
        else
        {
            try
            {
                auto buffer = std::make_shared<std::vector<char>>();
                if (!owned)
                {
                    const auto* bytes = static_cast<const char*>(data);
                    buffer->assign(bytes, bytes + size);
                }
                const size_t actual = owned ? owned->capacity() : buffer->capacity();
                if (actual > charged && !NetworkPolicy::TryReserveBytes(
                        data_->allocatedSendBytes, actual - charged, data_->maxSendBytes))
                {
                    data_->allocatedSendBytes -= charged;
                    isConnected = false;
                    closeRequested = true;
                }
                else
                {
                    charged = actual;
                    // Allocate queue metadata before transferring caller storage.
                    // Once published under this lock, swap cannot throw.
                    data_->outgoing.push_back(buffer);
                    if (owned) buffer->swap(*owned);
                    accepted = true;
                }
            }
            catch (const std::exception&)
            {
                data_->allocatedSendBytes -= charged;
                isConnected = false;
                closeRequested = true;
            }
        }
    }
    if (const auto owner = data_->owner.lock()) owner->Wake(sessionId, data_);
    return accepted;
}

void AsioNetworkSession::Disconnect()
{
    isConnected = false;
    closeRequested = true;
    if (const auto owner = data_->owner.lock()) owner->Wake(sessionId, data_);
}

size_t AsioNetworkSession::QueuedSendBytes() const
{
    std::lock_guard<std::mutex> lock(data_->sendMutex);
    return data_->allocatedSendBytes;
}

struct AsioNetworkManager::Impl
{
    explicit Impl(Config limits) : config(limits) {}
    Config config;
    std::optional<mmo::net::GatewayIngressConfig> ingress;
    std::shared_ptr<mmo::net::detail::GatewayAuthorityState> authority =
        std::make_shared<mmo::net::detail::GatewayAuthorityState>();
    std::shared_ptr<mmo::net::detail::TransportCore> core;
    std::thread thread;
    uint64_t observedEventEpoch = 0;
    DevelopmentFeatureProfile::Profile devProfile = DevelopmentFeatureProfile::Profile::Disabled;
    DungeonDevProfile::Profile dungeonProfile = DungeonDevProfile::Profile::Disabled;
    TownDevProfile::Profile townProfile = TownDevProfile::Profile::Disabled;
    TownAdvDevProfile::Profile townAdvProfile = TownAdvDevProfile::Profile::Disabled;
};

AsioNetworkManager& AsioNetworkManager::GetInstance()
{
    static AsioNetworkManager instance;
    return instance;
}
AsioNetworkManager::AsioNetworkManager() : AsioNetworkManager(Config{}) {}
AsioNetworkManager::AsioNetworkManager(Config config) : impl_(std::make_unique<Impl>(config)) {}
AsioNetworkManager::~AsioNetworkManager() { Shutdown(); }

bool AsioNetworkManager::Initialize(uint16_t port, const std::string& bindAddress)
{
    if (impl_->core || impl_->thread.joinable()) return false;
    asio::ip::address_v4 bindAddr = asio::ip::address_v4::any();
    if (!bindAddress.empty())
    {
        asio::error_code parseError;
        bindAddr = asio::ip::make_address_v4(bindAddress, parseError);  // numeric dotted IPv4 only, no DNS
        if (parseError) return false;
    }
    auto core = std::make_shared<mmo::net::detail::TransportCore>(impl_->config, impl_->ingress, impl_->authority);
    core->devProfile = impl_->devProfile;  // before any socket / IO thread exists
    core->dungeonProfile = impl_->dungeonProfile;
    core->townProfile = impl_->townProfile;
    core->townAdvProfile = impl_->townAdvProfile;
    if (!core->Open(port, bindAddr)) return false;
    core->running = true;
    core->Accept();
    core->Tick();
    try
    {
        impl_->thread = std::thread([core] {
            for (;;)
            {
                try { core->io.run(); break; }
                catch (const std::exception& error)
                {
                    std::printf("[NETWORK] IO handler failed: %s\n", error.what());
                    core->StopOnIO();
                }
            }
        });
    }
    catch (const std::system_error&)
    {
        core->RequestStop();
        core->io.run();
        return false;
    }
    impl_->core = std::move(core);
    return true;
}

void AsioNetworkManager::Shutdown()
{
    if (!impl_->core) return;
    auto core = impl_->core;
    core->RequestStop();
    if (impl_->thread.joinable()) impl_->thread.join();
    // All socket handlers have completed. External sessions contain only weak
    // references to this context and can safely outlive the manager.
    impl_->core.reset();
    ClearGatewayAuthority();
}

bool AsioNetworkManager::ConfigureDevelopmentFeatureProfile(DevelopmentFeatureProfile::Profile profile)
{
    if (impl_->core || impl_->thread.joinable()) return false;  // fixed for the listener's lifetime
    impl_->devProfile = profile;
    return true;
}

bool AsioNetworkManager::ConfigureDungeonProfile(DungeonDevProfile::Profile profile)
{
    if (impl_->core || impl_->thread.joinable()) return false;  // fixed for the listener's lifetime
    impl_->dungeonProfile = profile;
    return true;
}

bool AsioNetworkManager::ConfigureTownProfile(TownDevProfile::Profile profile)
{
    if (impl_->core || impl_->thread.joinable()) return false;  // fixed for the listener's lifetime
    impl_->townProfile = profile;
    return true;
}

bool AsioNetworkManager::ConfigureTownAdvProfile(TownAdvDevProfile::Profile profile)
{
    if (impl_->core || impl_->thread.joinable()) return false;  // fixed for the listener's lifetime
    impl_->townAdvProfile = profile;
    return true;
}

bool AsioNetworkManager::ConfigureGatewayIngress(const mmo::net::GatewayIngressConfig& config)
{
    if (impl_->core || impl_->thread.joinable() || !mmo::net::detail::ValidIngress(config)) return false;
#ifdef MMO_HAS_GATEWAY_INGRESS
    impl_->ingress = config;
    return true;
#else
    return false;
#endif
}

void AsioNetworkManager::PublishGatewayAuthority(const mmo::net::GatewayAuthoritySnapshot& snapshot)
{
    std::lock_guard<std::mutex> lock(impl_->authority->mutex);
    impl_->authority->snapshot = snapshot;
}

void AsioNetworkManager::ClearGatewayAuthority() { PublishGatewayAuthority({}); }

void AsioNetworkManager::Update()
{
    auto core = impl_->core;
    if (!core) return;
    {
        std::lock_guard<std::mutex> lock(core->eventsMutex);
        impl_->observedEventEpoch = core->eventEpoch;
    }
    auto notifyConnect = [&](const std::shared_ptr<AsioNetworkSession>& session) {
        if (!core->CanDispatch(session)) {
            if (session->IsLive()) std::printf("[NETCLOSE] session %u reason=dispatch-authority-lapsed\n", session->sessionId);
            session->Disconnect(); return;
        }
        if (session->IsLive() && !session->data_->connectNotified)
        {
            session->data_->connectNotified = true;
            if (onConnect) onConnect(session);
        }
    };
    auto finish = [&](const std::shared_ptr<AsioNetworkSession>& session) {
        if (session->data_->peerReadEnded && core->SessionEventCount(session) == 0) {
            if (session->IsLive()) std::printf("[NETCLOSE] session %u reason=peer-eof\n", session->sessionId);
            session->Disconnect();
        }
        if (!session->IsLive() && !session->data_->disconnectNotified)
        {
            session->Disconnect();
            session->data_->disconnectNotified = true;
            if ((!core->ingress || session->data_->connectNotified) && onDisconnect) onDisconnect(session);
            core->Retire(session->sessionId);
        }
    };
    const auto sessions = core->SnapshotSessions();
    for (const auto& session : sessions) notifyConnect(session);
    const size_t budget = core->EventCount(); // a busy peer cannot make a single game tick run forever
    for (size_t index = 0; index < budget; ++index)
    {
        mmo::net::detail::Event event;
        if (!core->PopEvent(event)) break;
        notifyConnect(event.session); // also handles a peer accepted after the initial snapshot
        if (event.session->IsLive() && core->CanDispatch(event.session) && onReceive)
            onReceive(event.session, event.type, event.payload.data(), event.payload.size());
        finish(event.session);
    }
    for (const auto& session : sessions) finish(session);
}

void AsioNetworkManager::WaitForEvents(uint32_t timeoutMs)
{
    auto core = impl_->core;
    if (!core || !timeoutMs) return;
    std::unique_lock<std::mutex> lock(core->eventsMutex);
    core->activity.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&] {
        return !core->running || core->eventEpoch != impl_->observedEventEpoch;
    });
}

void AsioNetworkManager::Broadcast(const void* data, size_t size, uint32_t excludeId)
{
    if (!impl_->core) return;
    for (const auto& session : impl_->core->SnapshotSessions())
        if (session->sessionId != excludeId) session->QueueSend(data, size);
}

void AsioNetworkManager::SendTo(uint32_t id, const void* data, size_t size)
{
    if (const auto session = GetSession(id)) session->QueueSend(data, size);
}

std::shared_ptr<AsioNetworkSession> AsioNetworkManager::GetSession(uint32_t id)
{
    if (!impl_->core) return {};
    std::lock_guard<std::mutex> lock(impl_->core->sessionsMutex);
    const auto it = impl_->core->sessions.find(id);
    return it == impl_->core->sessions.end() ? nullptr : it->second;
}

uint16_t AsioNetworkManager::BoundPort() const { return impl_->core ? impl_->core->boundPort : 0; }
std::string AsioNetworkManager::BoundAddress() const { return impl_->core ? impl_->core->boundAddress : std::string(); }

AsioNetworkManager::Metrics AsioNetworkManager::GetMetrics() const
{
    Metrics metrics;
    if (!impl_->core) return metrics;
    metrics.pendingGatewayHandshakes = impl_->core->handshakes.load();
    {
        std::lock_guard<std::mutex> lock(impl_->core->sessionsMutex);
        metrics.sessions = impl_->core->sessions.size();
    }
    {
        std::lock_guard<std::mutex> lock(impl_->core->eventsMutex);
        metrics.pendingEvents = impl_->core->events.size();
        metrics.pendingEventBytes = impl_->core->eventBytes;
    }
    return metrics;
}
