#ifndef ASIO_STANDALONE
#define ASIO_STANDALONE
#endif
#include <cstdio>
#include "GatewayTransport.h"
#include "RouteOpenCodec.h"
#include "RoutePrefaceCodec.h"
#include <asio.hpp>
#include <asio/ssl.hpp>
#include <openssl/rand.h>
#include <openssl/x509v3.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <future>
#include <limits>
#include <map>
#include <mutex>
#include <thread>

namespace mmo::services {
namespace {
using Tcp = asio::ip::tcp;
using TlsStream = asio::ssl::stream<Tcp::socket&>;
constexpr unsigned int HostFlags = X509_CHECK_FLAG_NO_WILDCARDS | X509_CHECK_FLAG_NEVER_CHECK_SUBJECT;
std::string NodeDns(uint64_t node) { return "node" + std::to_string(node) + ".mmo.internal"; }
std::unique_ptr<asio::ssl::context> MakeContext(const GatewayUpstreamTlsConfig& config) {
    if (!config.localNode || !config.localBoot || config.localBoot > uint64_t(INT64_MAX) ||
        config.caFile.empty() || config.certificateFile.empty() || config.privateKeyFile.empty())
        throw std::invalid_argument("invalid Gateway upstream TLS configuration");
    auto context = std::make_unique<asio::ssl::context>(asio::ssl::context::tls_client);
    if (SSL_CTX_set_min_proto_version(context->native_handle(), TLS1_2_VERSION) != 1)
        throw std::runtime_error("cannot set Gateway minimum TLS version");
    context->set_options(asio::ssl::context::default_workarounds | asio::ssl::context::no_compression);
    context->set_verify_mode(asio::ssl::verify_peer);
    context->load_verify_file(config.caFile);
    context->use_certificate_chain_file(config.certificateFile);
    context->set_password_callback([](size_t, asio::ssl::context::password_purpose) { return std::string{}; });
    context->use_private_key_file(config.privateKeyFile, asio::ssl::context::pem);
    const auto localName = NodeDns(config.localNode);
    if (SSL_CTX_check_private_key(context->native_handle()) != 1 ||
        X509_check_host(SSL_CTX_get0_certificate(context->native_handle()), localName.c_str(),
            localName.size(), HostFlags, nullptr) != 1)
        throw std::invalid_argument("Gateway TLS key or local exact node SAN mismatch");
    return context;
}
std::unique_ptr<asio::ssl::context> MakeFrontendContext(const GatewayFrontendTlsConfig& config) {
    if (config.certificateFile.empty() || config.privateKeyFile.empty())
        throw std::invalid_argument("invalid Gateway frontend TLS configuration");
    auto context = std::make_unique<asio::ssl::context>(asio::ssl::context::tls_server);
    if (SSL_CTX_set_min_proto_version(context->native_handle(), TLS1_2_VERSION) != 1)
        throw std::runtime_error("cannot set Gateway frontend minimum TLS version");
    context->set_options(asio::ssl::context::default_workarounds | asio::ssl::context::no_compression);
    context->set_verify_mode(asio::ssl::verify_none);
    context->use_certificate_chain_file(config.certificateFile);
    context->set_password_callback([](size_t, asio::ssl::context::password_purpose) { return std::string{}; });
    context->use_private_key_file(config.privateKeyFile, asio::ssl::context::pem);
    if (SSL_CTX_check_private_key(context->native_handle()) != 1)
        throw std::invalid_argument("Gateway frontend TLS key mismatch");
    return context;
}
bool VerifyPeer(TlsStream& stream, uint64_t node) {
    if (SSL_get_verify_result(stream.native_handle()) != X509_V_OK) return false;
    std::unique_ptr<X509, decltype(&X509_free)> peer(SSL_get1_peer_certificate(stream.native_handle()), X509_free);
    const auto name = NodeDns(node);
    return peer && X509_check_host(peer.get(), name.c_str(), name.size(), HostFlags, nullptr) == 1;
}
uint64_t Now() { return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::steady_clock::now().time_since_epoch()).count()); }
bool SameOwner(const GatewayRoute& a, const GatewayRoute& b) {
    return a.region.world == b.region.world && a.region.map == b.region.map && a.region.region == b.region.region &&
        a.ownerNode == b.ownerNode && a.ownerBoot == b.ownerBoot && a.ownerEpoch == b.ownerEpoch &&
        a.endpoint.family == b.endpoint.family && a.endpoint.port == b.endpoint.port && a.endpoint.address == b.endpoint.address;
}
std::optional<Tcp::endpoint> Endpoint(const GatewayRoute& route) {
    if (!route.ownerNode || !route.ownerBoot || !route.ownerEpoch || !route.revision ||
        !control_codec_detail::ValidRegion(route.region) || !control_codec_detail::ValidEndpoint(route.endpoint)) return {};
    if (route.endpoint.family == 4) {
        asio::ip::address_v4::bytes_type bytes{};
        std::copy_n(route.endpoint.address.begin(), bytes.size(), bytes.begin());
        return Tcp::endpoint(asio::ip::address_v4(bytes), route.endpoint.port);
    }
    return Tcp::endpoint(asio::ip::address_v6(route.endpoint.address), route.endpoint.port);
}
void Cancel(asio::steady_timer& timer) noexcept { try { timer.cancel(); } catch (...) {} }
void Increment(uint64_t& value, uint64_t amount = 1) {
    value += (std::min)(amount, (std::numeric_limits<uint64_t>::max)() - value);
}
} // namespace

struct GatewayTransport::Impl : std::enable_shared_from_this<Impl> {
    struct Bridge;
    GatewayTransportConfig config;
    asio::io_context io;
    Tcp::acceptor acceptor{io};
    asio::steady_timer polling{io};
    std::unique_ptr<asio::ssl::context> tlsContext, frontendContext;
    std::unique_ptr<IGatewayRouteSource> source;
    std::map<uint64_t, std::shared_ptr<Bridge>> bridges;
    std::thread thread;
    std::atomic<bool> stopRequested{false};
    bool stopping = false;
    uint16_t port = 0;
    uint64_t nextId = 1;
    mutable std::mutex statsMutex;
    GatewayTransportStats stats;
    explicit Impl(GatewayTransportConfig settings) : config(std::move(settings)) {}
    template<class F> void Update(F action) { std::lock_guard<std::mutex> lock(statsMutex); action(stats); }
    std::optional<GatewayRoute> Route(const ControlRegion* region = nullptr) {
        const auto now = Now();
        try {
            if (source->IsRefused()) return {};
            auto route = region ? source->Lookup(*region, now) : source->Lookup(now);
            if (region && route && (route->region.world != region->world || route->region.map != region->map ||
                route->region.region != region->region)) return {};
            if (!route || route->expiresAtMs <= now || !Endpoint(*route) || !config.upstreamAllowed(*route)) return {};
            return route;
        } catch (...) { return {}; }
    }
    void Failed(const GatewayRoute& route) {
        try { source->TransportFailed(route, Now()); } catch (...) { StopOnOwner(); }
    }
    void Accept();
    void Poll();
    void StopOnOwner();
    void Retire(uint64_t id) { bridges.erase(id); Update([](auto& s) { --s.active; }); }
};

struct GatewayTransport::Impl::Bridge : std::enable_shared_from_this<Bridge> {
    std::shared_ptr<Impl> owner;
    uint64_t id;
    GatewayRoute attempted;
    Tcp::socket client, upstream;
    std::unique_ptr<TlsStream> tls, frontend;
    bool frontendVerified = false, routeSelected = false, upstreamStarted = false, upstreamApproved = false;
    bool resultWriting = false, setupFailed = false;
    route_preface::RequestRecord selectionBytes{};
    route_preface::ResultRecord selectionResult{};
    RouteOpenRequest openRequest;
    RouteOpenRequestRecord openBytes{};
    RouteOpenReplyRecord replyBytes{};
    asio::steady_timer connectTimer, firstWriteTimer, secondWriteTimer, drainTimer;
    std::array<std::array<uint8_t, 16384>, 2> buffers{};
    std::array<bool, 2> eof{{false, false}}, writing{{false, false}};
    std::array<uint64_t, 2> writeSerial{{0, 0}};
    bool closed = false, connecting = true, drainStarted = false;
    size_t pending = 0;
    uint64_t lastActivity = Now(), setupDeadline = 0;
    Bridge(std::shared_ptr<Impl> parent, uint64_t identifier, GatewayRoute route, Tcp::socket accepted)
        : owner(std::move(parent)), id(identifier), attempted(std::move(route)), client(std::move(accepted)),
          upstream(owner->io), connectTimer(owner->io), firstWriteTimer(owner->io),
          secondWriteTimer(owner->io), drainTimer(owner->io) {
        routeSelected = !owner->config.routePreface;
        if (owner->tlsContext) tls = std::make_unique<TlsStream>(upstream, *owner->tlsContext);
        if (owner->frontendContext) frontend = std::make_unique<TlsStream>(client, *owner->frontendContext);
    }
    Tcp::socket& From(size_t direction) { return direction == 0 ? client : upstream; }
    Tcp::socket& To(size_t direction) { return direction == 0 ? upstream : client; }
    asio::steady_timer& WriteTimer(size_t direction) { return direction == 0 ? firstWriteTimer : secondWriteTimer; }
    void Begin() { ++pending; }
    void Done() { --pending; if (closed && pending == 0) { FinishConnecting(); owner->Retire(id); } }
    bool Current() {
        if (!routeSelected || resultWriting) return !closed;
        auto current = owner->Route(&attempted.region);
        if (!current || !SameOwner(*current, attempted)) {
            owner->Update([](auto& s) { Increment(s.routeClosures); });
            Close(current ? "route-owner-changed" : "route-expired"); return false;
        }
        return true;
    }
    void FinishConnecting() {
        if (!connecting) return;
        connecting = false;
        owner->Update([](auto& s) { --s.connecting; });
    }
    // R-65: one bounded line per bridge (the closed latch) naming why the gateway closed it.
    void Close(const char* reason = "unspecified") {
        if (closed) return;
        closed = true;
        std::printf("[GWCLOSE] bridge %llu reason=%s map=%u forwarding=%d\n", static_cast<unsigned long long>(id),
            reason, static_cast<unsigned>(attempted.region.map), connecting ? 0 : 1);
        // A cancelled connect keeps its connecting slot until its completion handler drains.
        if (pending == 0) FinishConnecting();
        asio::error_code ignored;
        client.cancel(ignored); upstream.cancel(ignored);
        client.close(ignored); upstream.close(ignored);
        Cancel(connectTimer); Cancel(firstWriteTimer); Cancel(secondWriteTimer); Cancel(drainTimer);
        if (pending == 0) owner->Retire(id);
    }
    void Start() {
        asio::error_code ignored;
        client.set_option(Tcp::no_delay(true), ignored);
        setupDeadline = Now() + owner->config.connectTimeoutMs;
        connectTimer.expires_after(std::chrono::milliseconds(owner->config.connectTimeoutMs));
        Begin();
        connectTimer.async_wait([self = shared_from_this()](const asio::error_code& error) {
            if (!error && !self->closed && self->connecting) self->FailSetup();
            self->Done();
        });
        if (frontend) FrontendHandshake(); else ConnectUpstream();
    }
    void FrontendHandshake() {
        StartSetup([&] { frontend->async_handshake(asio::ssl::stream_base::server,
            [self = shared_from_this()](const asio::error_code& error) {
                if (!self->closed) {
                    if (error) self->FailSetup();
                    else if (self->SetupCurrent()) {
                        self->frontendVerified = true;
                        if (self->owner->config.routePreface) self->ReceiveSelection();
                        else self->ConnectUpstream();
                    }
                }
                self->Done();
            }); });
    }
    void ReceiveSelection() {
        if (!SetupCurrent()) return;
        StartSetup([&] { asio::async_read(*frontend, asio::buffer(selectionBytes),
            [self = shared_from_this()](const asio::error_code& error, size_t count) {
                if (!self->closed && self->SetupCurrent()) {
                    route_preface::Selection selection;
                    if (error || count != self->selectionBytes.size()) self->FailSetup();
                    else if (!route_preface::DecodeRequestExact(self->selectionBytes.data(), count, selection))
                        self->SendSelectionResult(route_preface::Status::InvalidRequest);
                    else {
                        const ControlRegion region{selection.world, selection.map, selection.region};
                        if (!self->owner->config.regionAllowed(region)) {
                            self->SendSelectionResult(route_preface::Status::Refused);
                            self->Done(); return;
                        }
                        auto route = self->owner->Route(&region);
                        if (!route) self->SendSelectionResult(route_preface::Status::RetryLater);
                        else {
                            self->attempted = *route; self->routeSelected = true;
                            self->ConnectUpstream();
                        }
                    }
                }
                self->Done();
            }); });
    }
    void SendSelectionResult(route_preface::Status status) {
        if (closed || resultWriting) return;
        if (Now() >= setupDeadline) { Close("setup-deadline"); return; }
        const uint32_t delay = status == route_preface::Status::RetryLater ||
            status == route_preface::Status::Overloaded ? 1000 : 0;
        if (!route_preface::EncodeResult({status, delay}, selectionResult)) { Close("preface-encode"); return; }
        resultWriting = true;
        StartSetup([&] { asio::async_write(*frontend, asio::buffer(selectionResult),
            [self = shared_from_this(), status](const asio::error_code& error, size_t count) {
                self->resultWriting = false;
                if (!self->closed) {
                    if (error || count != self->selectionResult.size() || status != route_preface::Status::Ok)
                        self->Close("preface-result-not-ok");
                    else self->BeginForwarding();
                }
                self->Done();
            }); });
    }
    void ConnectUpstream() {
        if (!SetupCurrent()) return;
        const auto endpoint = Endpoint(attempted);
        if (!endpoint) { FailSetup(); return; }
        upstreamStarted = true;
        Begin();
        upstream.async_connect(*endpoint, [self = shared_from_this()](const asio::error_code& error) {
            if (!self->closed) {
                if (error) {
                    self->FailSetup();
                } else if (self->Current()) {
                    asio::error_code ignoredOption;
                    self->upstream.set_option(Tcp::no_delay(true), ignoredOption);
                    if (self->tls) self->Handshake(); else self->Ready();
                }
            }
            self->Done();
        });
    }
    void FailSetup(route_preface::Status status = route_preface::Status::Unavailable) {
        if (closed) return;
        if (setupFailed) { Close("setup-failed"); return; }
        setupFailed = true;
        owner->Update([](auto& s) { Increment(s.connectFailures); });
        if (upstreamStarted && !upstreamApproved) owner->Failed(attempted);
        if (owner->config.routePreface && frontendVerified && routeSelected && !resultWriting && Now() < setupDeadline)
            SendSelectionResult(status);
        else Close("setup-failed");
    }
    bool SetupCurrent() {
        if (closed || !Current()) return false;
        if (Now() >= setupDeadline) { FailSetup(); return false; }
        return true;
    }
    template<class F> void StartSetup(F operation) {
        Begin();
        try { operation(); }
        catch (...) { Done(); FailSetup(); }
    }
    void Ready() {
        if (!SetupCurrent()) return;
        if (owner->config.routePreface) SendSelectionResult(route_preface::Status::Ok);
        else BeginForwarding();
    }
    void BeginForwarding() {
        if (!SetupCurrent()) return;
        Cancel(connectTimer);
        FinishConnecting();
        lastActivity = Now();
        Read(0); Read(1);
    }
    void Handshake() {
        if (!SetupCurrent()) return;
        try {
            const auto name = NodeDns(attempted.ownerNode);
            SSL_set_hostflags(tls->native_handle(), HostFlags);
            if (SSL_set1_host(tls->native_handle(), name.c_str()) != 1) { FailSetup(); return; }
            const auto& settings = *owner->config.upstreamTls;
            if (frontendVerified) {
                openRequest.version = RouteOpenAssuranceVersion;
                openRequest.frontendTls = true;
            }
            openRequest.gatewayNode = settings.localNode; openRequest.gatewayBoot = settings.localBoot;
            openRequest.ownerNode = attempted.ownerNode; openRequest.ownerBoot = attempted.ownerBoot;
            openRequest.region = attempted.region; openRequest.ownerEpoch = attempted.ownerEpoch;
            std::array<uint64_t, 2> nonce{};
            if (RAND_bytes(reinterpret_cast<unsigned char*>(nonce.data()), static_cast<int>(sizeof(nonce))) != 1) {
                FailSetup(); return;
            }
            openRequest.nonceHi = nonce[0]; openRequest.nonceLo = nonce[1] | 1;
            openBytes = EncodeRouteOpenRequest(openRequest);
            StartSetup([&] { tls->async_handshake(asio::ssl::stream_base::client,
                [self = shared_from_this()](const asio::error_code& error) {
                    if (!self->closed) {
                        if (error || !VerifyPeer(*self->tls, self->attempted.ownerNode)) self->FailSetup();
                        else if (self->Current()) self->SendOpen();
                    }
                    self->Done();
                }); });
        } catch (...) { FailSetup(); }
    }
    void SendOpen() {
        if (!SetupCurrent()) return;
        StartSetup([&] { asio::async_write(*tls, asio::buffer(openBytes),
            [self = shared_from_this()](const asio::error_code& error, size_t count) {
                if (!self->closed) {
                    if (error || count != self->openBytes.size()) self->FailSetup();
                    else if (self->Current()) self->ReceiveOpen();
                }
                self->Done();
            }); });
    }
    void ReceiveOpen() {
        if (!SetupCurrent()) return;
        StartSetup([&] { asio::async_read(*tls, asio::buffer(replyBytes),
            [self = shared_from_this()](const asio::error_code& error, size_t count) {
                if (!self->closed) {
                    RouteOpenReply reply;
                    if (error || count != self->replyBytes.size() ||
                        !DecodeRouteOpenReply(self->replyBytes.data(), count, reply) ||
                        !SameRouteOpenRequest(self->openRequest, reply.request)) self->FailSetup();
                    else if (reply.status != RouteOpenStatus::Ok)
                        self->FailSetup(reply.status == RouteOpenStatus::Refused ?
                            route_preface::Status::Refused : route_preface::Status::Unavailable);
                    else { self->upstreamApproved = true; self->Ready(); }
                }
                self->Done();
            }); });
    }
    void End(size_t direction) {
        eof[direction] = true;
        asio::error_code ignored;
        // A TLS close_notify cannot safely share asio::async_shutdown's read
        // side with the outstanding upstream read. Preserve already-flushed
        // writes and drain reverse data; secure ingress uses explicit logout.
        // Raw mode continues to provide transparent TCP half-close semantics.
        if ((direction == 1 && !frontend) || (direction == 0 && !tls)) To(direction).shutdown(Tcp::socket::shutdown_send, ignored);
        if (eof[0] && eof[1]) { Close("both-eof"); return; }
        if (!drainStarted) {
            drainStarted = true;
            drainTimer.expires_after(std::chrono::milliseconds(owner->config.drainTimeoutMs));
            Begin();
            drainTimer.async_wait([self = shared_from_this()](const asio::error_code& error) {
                if (!error) self->Close("drain-timeout");
                self->Done();
            });
        }
    }
    void Read(size_t direction) {
        if (closed || eof[direction] || !Current()) return;
        Begin();
        auto finish = [self = shared_from_this(), direction](const asio::error_code& error, size_t count) {
                if (!self->closed) {
                    if (count && (!error || error == asio::error::eof)) self->Write(direction, count, error == asio::error::eof);
                    else if (error == asio::error::eof) self->End(direction);
                    else if (direction == 1 && self->tls && error == asio::ssl::error::stream_truncated) {
                        // R-65: the Map closed this one player's stream (logout, portal hand-off, kick) without a
                        // TLS close_notify. That is a per-stream end, not a transport failure: reporting it would
                        // invalidate the shared region route and close every other live stream to the same Map.
                        self->Close("upstream-closed");
                    } else {
                        if (direction == 1) self->owner->Failed(self->attempted);
                        self->Close(direction == 0 ? "client-read-error" : "upstream-read-error");
                    }
                }
                self->Done();
            };
        if (direction == 1 && tls) tls->async_read_some(asio::buffer(buffers[direction]), std::move(finish));
        else if (direction == 0 && frontend) frontend->async_read_some(asio::buffer(buffers[direction]), std::move(finish));
        else From(direction).async_read_some(asio::buffer(buffers[direction]), std::move(finish));
    }
    void Write(size_t direction, size_t count, bool finalChunk) {
        if (!Current()) return;
        lastActivity = Now();
        auto& timer = WriteTimer(direction);
        const auto serial = ++writeSerial[direction];
        writing[direction] = true;
        timer.expires_after(std::chrono::milliseconds(owner->config.writeTimeoutMs));
        Begin();
        timer.async_wait([self = shared_from_this(), direction, serial](const asio::error_code& error) {
            if (!error && !self->closed && self->writing[direction] && self->writeSerial[direction] == serial) {
                self->owner->Update([](auto& s) { Increment(s.writeTimeouts); });
                if (direction == 0) self->owner->Failed(self->attempted);
                self->Close(direction == 0 ? "upstream-write-timeout" : "client-write-timeout");
            }
            self->Done();
        });
        Begin();
        auto finish = [self = shared_from_this(), direction, finalChunk](const asio::error_code& error, size_t written) {
                self->writing[direction] = false;
                self->WriteTimer(direction).cancel();
                if (!self->closed) {
                    if (error) {
                        if (direction == 0) self->owner->Failed(self->attempted);
                        self->Close(direction == 0 ? "upstream-write-error" : "client-write-error");
                    } else {
                        self->lastActivity = Now();
                        self->owner->Update([&](auto& s) { Increment(direction == 0 ? s.clientToUpstreamBytes : s.upstreamToClientBytes, written); });
                        if (finalChunk) self->End(direction); else self->Read(direction);
                    }
                }
                self->Done();
            };
        if (direction == 0 && tls) asio::async_write(*tls, asio::buffer(buffers[direction].data(), count), std::move(finish));
        else if (direction == 1 && frontend) asio::async_write(*frontend, asio::buffer(buffers[direction].data(), count), std::move(finish));
        else asio::async_write(To(direction), asio::buffer(buffers[direction].data(), count), std::move(finish));
    }
    void Check() {
        if (closed || !Current()) return;
        const auto now = Now();
        if (!connecting && now - lastActivity >= owner->config.idleTimeoutMs) Close("idle-timeout");
    }
};

void GatewayTransport::Impl::Accept() {
    if (stopping) return;
    acceptor.async_accept([self = shared_from_this()](const asio::error_code& error, Tcp::socket socket) {
        if (!error && !self->stopping) {
            self->Update([](auto& s) { Increment(s.accepted); });
            auto route = self->Route();
            if ((!route && !self->config.routePreface) || self->bridges.size() >= self->config.maxClients ||
                self->stats.connecting >= self->config.maxConnecting || self->nextId == (std::numeric_limits<uint64_t>::max)()) {
                self->Update([](auto& s) { Increment(s.rejected); });
                asio::error_code ignored; socket.close(ignored);
            } else {
                const uint64_t id = self->nextId++;
                auto bridge = std::make_shared<Bridge>(self, id, route.value_or(GatewayRoute{}), std::move(socket));
                self->bridges.emplace(id, bridge);
                self->Update([](auto& s) { ++s.active; ++s.connecting;
                    s.peakActive = (std::max)(s.peakActive, s.active); s.peakConnecting = (std::max)(s.peakConnecting, s.connecting); });
                bridge->Start();
            }
        }
        if (!self->stopping && error != asio::error::operation_aborted) self->Accept();
    });
}
void GatewayTransport::Impl::Poll() {
    if (stopping) return;
    try {
        const auto now = Now();
        source->Poll(now);
        const bool controlReady = config.routePreface && source->IsControlReady(now);
        const bool refused = source->IsRefused();
        const auto route = refused ? std::optional<GatewayRoute>{} : Route();
        Update([&](auto& s) {
            s.authorityRefused = s.authorityRefused || refused;
            s.controlReady = controlReady && !s.authorityRefused;
            s.ready = route.has_value() && !s.authorityRefused;
            s.routeOwnerNode = route ? route->ownerNode : 0;
            s.routeOwnerBoot = route ? route->ownerBoot : 0;
            s.routeOwnerEpoch = route ? route->ownerEpoch : 0;
            s.routeRevision = route ? route->revision : 0;
        });
        if (refused) { StopOnOwner(); return; }
    } catch (...) { StopOnOwner(); return; }
    // Check may synchronously retire a no-pending bridge: increment iterator first.
    for (auto it = bridges.begin(); it != bridges.end();) { auto bridge = (it++)->second; bridge->Check(); }
    polling.expires_after(std::chrono::milliseconds(config.pollIntervalMs));
    polling.async_wait([self = shared_from_this()](const asio::error_code& error) { if (!error) self->Poll(); });
}
void GatewayTransport::Impl::StopOnOwner() {
    if (stopping) return;
    stopping = true;
    Update([](auto& s) {
        s.ready = false; s.controlReady = false; s.stopped = true;
        s.routeOwnerNode = s.routeOwnerBoot = s.routeOwnerEpoch = s.routeRevision = 0;
    });
    if (source) { try { source->RequestStop(); } catch (...) {} }
    asio::error_code ignored; acceptor.cancel(ignored); acceptor.close(ignored); Cancel(polling);
    for (auto it = bridges.begin(); it != bridges.end();) { auto bridge = (it++)->second; bridge->Close("shutdown"); }
}
GatewayTransport::GatewayTransport(std::shared_ptr<Impl> impl) : impl_(std::move(impl)) {}
std::unique_ptr<GatewayTransport> GatewayTransport::Start(GatewayTransportConfig config, std::string& error) {
    error.clear();
    const auto validTimeout = [](uint32_t value) { return value > 0 && value <= 600000; };
    if ((config.frontendTls && !config.upstreamTls) ||
        (config.routePreface && (!config.frontendTls || !config.upstreamTls || !config.regionAllowed)) || !config.routeSourceFactory || !config.upstreamAllowed || !config.maxClients || config.maxClients > 65536 ||
        !config.maxConnecting || config.maxConnecting > config.maxClients || !validTimeout(config.connectTimeoutMs) ||
        !validTimeout(config.writeTimeoutMs) || !validTimeout(config.idleTimeoutMs) || !validTimeout(config.drainTimeoutMs) ||
        !config.pollIntervalMs || config.pollIntervalMs > 1000) {
        error = "invalid Gateway transport configuration"; return {};
    }
    try {
        asio::error_code code;
        const auto address = asio::ip::make_address(config.listenAddress, code);
        if (code) { error = "Gateway listen address must be numeric"; return {}; }
        auto impl = std::make_shared<Impl>(std::move(config));
        if (impl->config.upstreamTls) impl->tlsContext = MakeContext(*impl->config.upstreamTls);
        if (impl->config.frontendTls) impl->frontendContext = MakeFrontendContext(*impl->config.frontendTls);
        const Tcp::endpoint endpoint(address, impl->config.listenPort);
        impl->acceptor.open(endpoint.protocol());
        impl->acceptor.bind(endpoint); impl->acceptor.listen();
        impl->port = impl->acceptor.local_endpoint().port();
        std::promise<bool> started;
        auto ready = started.get_future();
        impl->thread = std::thread([impl, promise = std::move(started)]() mutable {
            bool reported = false;
            const auto report = [&](bool success) {
                if (!reported) { promise.set_value(success); reported = true; }
            };
            try {
                impl->source = impl->config.routeSourceFactory(impl->port);
                if (!impl->source) { impl->StopOnOwner(); report(false); }
                else {
                    impl->Accept(); impl->Poll();
                    report(!impl->stopping || impl->stats.authorityRefused);
                    impl->io.run();
                }
            } catch (...) {
                // A handler/provider exception is an internal stop, never a
                // raw exception escaping this thread or a fabricated refusal.
                impl->StopOnOwner();
                report(false);
            }
            // io.run() may have unwound in a handler. Cancel first, restart and
            // drain every callback before destroying source/buffers on owner.
            impl->StopOnOwner();
            for (;;) {
                try { impl->io.restart(); impl->io.run(); break; }
                catch (...) { impl->StopOnOwner(); }
            }
            impl->source.reset(); // bounded worker join, owner-only after data drain
        });
        if (!ready.get()) {
            impl->thread.join(); error = "cannot initialize Gateway route source"; return {};
        }
        return std::unique_ptr<GatewayTransport>(new GatewayTransport(std::move(impl)));
    } catch (...) { error = "cannot start Gateway transport"; return {}; }
}
GatewayTransport::~GatewayTransport() { Stop(); }
uint16_t GatewayTransport::BoundPort() const { return impl_->port; }
GatewayTransportStats GatewayTransport::Stats() const { std::lock_guard<std::mutex> lock(impl_->statsMutex); return impl_->stats; }
void GatewayTransport::RequestStop() {
    if (!impl_->stopRequested.exchange(true)) {
        std::weak_ptr<Impl> weak = impl_;
        asio::post(impl_->io, [weak] { if (auto impl = weak.lock()) impl->StopOnOwner(); });
    }
}
void GatewayTransport::Stop() { RequestStop(); if (impl_->thread.joinable()) impl_->thread.join(); }
} // namespace mmo::services
