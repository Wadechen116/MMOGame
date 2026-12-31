#ifndef ASIO_STANDALONE
#define ASIO_STANDALONE
#endif
#include "GatewayTransport.h"
#include "RouteOpenCodec.h"
#include "RoutePrefaceCodec.h"
#include "RegistryDaemonTlsFixture.h"
#include <asio.hpp>
#include <asio/ssl.hpp>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <future>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>
using namespace mmo::services;
namespace {
using Tcp = asio::ip::tcp;
using Clock = std::chrono::steady_clock;
int checks = 0;
void Check(bool value, const char* message) { ++checks; if (!value) throw std::runtime_error(message); }
uint64_t Now() { return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count()); }
template<class F> bool Wait(F predicate, int timeoutMs = 2000) {
    const auto until = Clock::now() + std::chrono::milliseconds(timeoutMs);
    do { if (predicate()) return true; std::this_thread::sleep_for(std::chrono::milliseconds(2)); } while (Clock::now() < until);
    return predicate();
}
bool Again(const asio::error_code& error) { return error == asio::error::would_block || error == asio::error::try_again; }
void Write(Tcp::socket& socket, const uint8_t* data, size_t size, int timeoutMs = 2000) {
    const auto until = Clock::now() + std::chrono::milliseconds(timeoutMs);
    size_t offset = 0;
    while (offset < size && Clock::now() < until) {
        asio::error_code error;
        offset += socket.write_some(asio::buffer(data + offset, size - offset), error);
        if (error && !Again(error)) throw std::runtime_error("test socket write failed");
        if (Again(error)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    Check(offset == size, "test socket write timed out");
}
Tcp::socket Connect(asio::io_context& io, uint16_t port, bool smallReceive = false) {
    Tcp::socket socket(io);
    socket.open(Tcp::v4());
    if (smallReceive) socket.set_option(asio::socket_base::receive_buffer_size(1024));
    socket.connect({asio::ip::address_v4::loopback(), port});
    socket.non_blocking(true);
    return socket;
}
bool Closed(Tcp::socket& socket, int timeoutMs = 1500) {
    return Wait([&] {
        std::array<uint8_t, 1024> data{}; asio::error_code error;
        socket.read_some(asio::buffer(data), error);
        return error && !Again(error);
    }, timeoutMs);
}
struct Target {
    enum Mode { EchoUntilFin, Silent, Flood };
    asio::io_context io;
    Tcp::acceptor acceptor{io, {asio::ip::address_v4::loopback(), 0}};
    uint16_t port = acceptor.local_endpoint().port();
    std::atomic<bool> stop{false};
    std::atomic<size_t> accepted{0};
    std::thread thread;
    explicit Target(Mode mode) {
        acceptor.non_blocking(true);
        thread = std::thread([this, mode] {
            std::vector<Tcp::socket> sockets;
            std::array<uint8_t, 16384> data{};
            data.fill(0xa5);
            while (!stop.load()) {
                asio::error_code error;
                Tcp::socket incoming(io); acceptor.accept(incoming, error);
                if (!error) { incoming.non_blocking(true); sockets.push_back(std::move(incoming)); ++accepted; }
                for (auto& socket : sockets) {
                    if (!socket.is_open() || mode == Silent) continue;
                    if (mode == Flood) {
                        socket.write_some(asio::buffer(data), error);
                        if (error && !Again(error)) socket.close(error);
                        continue;
                    }
                    const size_t count = socket.read_some(asio::buffer(data), error);
                    if (count) {
                        size_t offset = 0;
                        while (offset < count && !stop.load()) {
                            asio::error_code writeError;
                            offset += socket.write_some(asio::buffer(data.data() + offset, count - offset), writeError);
                            if (writeError && !Again(writeError)) break;
                            if (Again(writeError)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                        }
                    }
                    if (error == asio::error::eof) {
                        const std::array<uint8_t, 3> tail{{9,0,8}};
                        asio::error_code ignored;
                        socket.write_some(asio::buffer(tail), ignored);
                        socket.shutdown(Tcp::socket::shutdown_send, ignored); socket.close(ignored);
                    } else if (error && !Again(error)) socket.close(error);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
    }
    ~Target() { stop = true; thread.join(); }
};
struct RouteState {
    std::mutex mutex;
    GatewayRoute route;
    std::vector<GatewayRoute> additional;
    bool available = true, refused = false;
    bool controlReady = true;
    std::atomic<unsigned> controlQueries{0};
    std::atomic<int> failures{0}, destructors{0}, stopCalls{0}, polls{0};
    std::atomic<bool> throwOnPoll{false};
    std::atomic<bool> wrongOwner{false};
    std::thread::id owner;
};
struct FakeSource : IGatewayRouteSource {
    std::shared_ptr<RouteState> state;
    explicit FakeSource(std::shared_ptr<RouteState> value) : state(std::move(value)) { state->owner = std::this_thread::get_id(); }
    void Owner() const { if (std::this_thread::get_id() != state->owner) state->wrongOwner = true; }
    ~FakeSource() override { Owner(); ++state->destructors; }
    bool IsRefused() const override { Owner(); std::lock_guard<std::mutex> lock(state->mutex); return state->refused; }
    bool IsControlReady(uint64_t) override {
        Owner(); ++state->controlQueries;
        std::lock_guard<std::mutex> lock(state->mutex);
        return state->controlReady && !state->refused;
    }
    void RequestStop() override { Owner(); ++state->stopCalls; }
    void Poll(uint64_t) override { Owner(); ++state->polls; if (state->throwOnPoll) throw std::runtime_error("private provider error"); }
    std::optional<GatewayRoute> Lookup(uint64_t now) override {
        Owner(); std::lock_guard<std::mutex> lock(state->mutex);
        if (!state->available || state->refused || state->route.expiresAtMs <= now) return {};
        return state->route;
    }
    std::optional<GatewayRoute> Lookup(const ControlRegion& region, uint64_t now) override {
        Owner(); std::lock_guard<std::mutex> lock(state->mutex);
        if (!state->available || state->refused) return {};
        auto matches = [&](const GatewayRoute& route) {
            return route.expiresAtMs > now && route.region.world == region.world &&
                route.region.map == region.map && route.region.region == region.region;
        };
        if (matches(state->route)) return state->route;
        for (const auto& route : state->additional) if (matches(route)) return route;
        return {};
    }
    void TransportFailed(const GatewayRoute&, uint64_t) override { Owner(); ++state->failures; }
};
std::shared_ptr<RouteState> State(uint16_t port) {
    auto state = std::make_shared<RouteState>();
    state->route.region = {1,2,3}; state->route.ownerNode = 8; state->route.ownerBoot = 9; state->route.ownerEpoch = 1;
    state->route.endpoint.family = 4; state->route.endpoint.port = port; state->route.endpoint.address = {127,0,0,1};
    state->route.expiresAtMs = Now() + 60000; state->route.revision = 1;
    return state;
}
GatewayTransportConfig Config(const std::shared_ptr<RouteState>& state) {
    GatewayTransportConfig config;
    config.pollIntervalMs = 5; config.idleTimeoutMs = 3000; config.drainTimeoutMs = 500;
    config.routeSourceFactory = [state](uint16_t port) {
        if (!port) throw std::runtime_error("factory called before bind");
        return std::make_unique<FakeSource>(state);
    };
    config.upstreamAllowed = [](const GatewayRoute& route) { return route.ownerNode == 8 && route.endpoint.address[0] == 127; };
    return config;
}
std::unique_ptr<GatewayTransport> Start(GatewayTransportConfig config) {
    std::string error; auto gateway = GatewayTransport::Start(std::move(config), error);
    Check(gateway != nullptr && error.empty(), "Gateway startup failed"); return gateway;
}
void BinaryAndHalfClose() {
    Target target(Target::EchoUntilFin); auto state = State(target.port); auto gateway = Start(Config(state));
    asio::io_context io; auto client = Connect(io, gateway->BoundPort());
    std::vector<uint8_t> sent(131072);
    for (size_t i = 0; i < sent.size(); ++i) sent[i] = static_cast<uint8_t>(i % 256);
    // Concurrent reader prevents fixture-side kernel buffers from becoming the limiter.
    auto writer = std::async(std::launch::async, [&] { Write(client, sent.data(), sent.size()); asio::error_code error; client.shutdown(Tcp::socket::shutdown_send, error); });
    std::vector<uint8_t> received;
    const auto until = Clock::now() + std::chrono::seconds(4);
    bool eof = false;
    while (Clock::now() < until && !eof) {
        std::array<uint8_t, 8192> data{}; asio::error_code error;
        const auto count = client.read_some(asio::buffer(data), error);
        received.insert(received.end(), data.begin(), data.begin() + static_cast<std::ptrdiff_t>(count));
        if (error && !Again(error)) eof = true;
        if (Again(error)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    writer.get();
    sent.insert(sent.end(), {9,0,8});
    Check(eof && received == sent, "opaque binary bytes or FIN-flushed reverse response changed");
    Check(Wait([&] { return gateway->Stats().active == 0; }), "half-close handlers did not retire slot");
    const auto stats = gateway->Stats();
    Check(stats.clientToUpstreamBytes == 131072 && stats.upstreamToClientBytes == sent.size(), "byte accounting differs from full duplex traffic");
    gateway->Stop();
    Check(state->destructors == 1 && state->stopCalls == 1 && !state->wrongOwner, "source teardown escaped IO owner or did not stop");
    Check(state->controlQueries == 0 && !gateway->Stats().controlReady,
          "fixed mode unexpectedly required selector control readiness");
}
void RefreshAndReplacement() {
    Target target(Target::EchoUntilFin); auto state = State(target.port); auto gateway = Start(Config(state));
    asio::io_context io; auto client = Connect(io, gateway->BoundPort());
    const std::array<uint8_t, 4> message{{0,255,1,2}};
    auto exchange = [&] {
        Write(client, message.data(), message.size());
        std::array<uint8_t, 4> answer{}; size_t used = 0;
        Check(Wait([&] { asio::error_code error; used += client.read_some(asio::buffer(answer.data() + used, answer.size() - used), error); return used == answer.size(); }), "refresh stream stopped forwarding");
        Check(answer == message, "refreshed stream altered payload");
    };
    exchange();
    { std::lock_guard<std::mutex> lock(state->mutex); ++state->route.revision; ++state->route.committedSequence; state->route.expiresAtMs = Now() + 60000; }
    std::this_thread::sleep_for(std::chrono::milliseconds(30)); exchange();
    Check(gateway->Stats().routeClosures == 0, "same-owner proof revision refresh dropped stream");
    { std::lock_guard<std::mutex> lock(state->mutex); ++state->route.ownerEpoch; ++state->route.revision; }
    Check(Closed(client), "new owner did not close old stream");
    Check(Wait([&] { return gateway->Stats().active == 0; }), "old owner cancelled handlers retained slot");
    auto replacement = Connect(io, gateway->BoundPort());
    Check(Wait([&] { return gateway->Stats().active == 1; }), "replacement route not admitted");
    { std::lock_guard<std::mutex> lock(state->mutex); state->route.expiresAtMs = Now() + 15; }
    Check(Closed(replacement), "expired proof did not close active stream");
    auto miss = Connect(io, gateway->BoundPort()); Check(Closed(miss), "cache miss queued client instead of refusing");
    Check(gateway->Stats().rejected >= 1, "cache-miss rejection not counted");
    gateway->Stop();
}
void BoundsChurnAndStop() {
    Target target(Target::Silent); auto state = State(target.port); auto config = Config(state);
    config.maxClients = 2; config.maxConnecting = 1; config.drainTimeoutMs = 60;
    config.idleTimeoutMs = 60000; // Keep admitted fixture clients alive throughout quota observation.
    auto gateway = Start(config); asio::io_context io;
    std::vector<Tcp::socket> clients;
    for (int i = 0; i < 12; ++i) clients.push_back(Connect(io, gateway->BoundPort()));
    // accepted is incremented before classification; another thread may see
    // the final accept while its rejection is still being recorded.
    Check(Wait([&] { const auto stats = gateway->Stats(); return stats.accepted == 12 && stats.rejected >= 10; }),
          "burst admission classifications did not finish");
    Check(gateway->Stats().peakActive <= 2, "burst exceeded client slot bounds");
    Check(gateway->Stats().peakConnecting <= 1, "burst exceeded connecting slot bounds");
    clients.clear();
    Check(Wait([&] { return gateway->Stats().active == 0; }), "half-close drain deadline did not recover bounded slots");
    for (int i = 0; i < 60; ++i) { auto socket = Connect(io, gateway->BoundPort()); }
    Check(Wait([&] { return gateway->Stats().active == 0; }), "churn left undrained callbacks or slots");
    auto held = Connect(io, gateway->BoundPort());
    Check(Wait([&] { return gateway->Stats().active > 0; }), "stop fixture did not own a live client");
    gateway->RequestStop(); gateway->Stop(); gateway->Stop();
    Check(gateway->Stats().active == 0 && gateway->Stats().connecting == 0 && !gateway->Stats().ready && gateway->Stats().stopped, "Stop did not drain clients/connects");
    Check(Closed(held) && !state->wrongOwner && state->destructors == 1, "Stop left connection/source alive");
}
void SlowTargetAndWriteDeadline() {
    Target target(Target::Flood); auto state = State(target.port); auto config = Config(state);
    config.writeTimeoutMs = 80; config.idleTimeoutMs = 5000;
    auto gateway = Start(config); asio::io_context io;
    auto unread = Connect(io, gateway->BoundPort(), true);
    Check(Wait([&] { return gateway->Stats().writeTimeouts > 0; }, 5000), "slow receiver did not hit bounded async_write stall deadline");
    Check(Wait([&] { return gateway->Stats().active == 0; }), "write timeout callbacks did not drain slot");
    gateway->Stop();
}
void ConnectDeadlineOnOwnedBacklog() {
#ifdef __linux__
    // Linux loopback listener with an intentionally full accept backlog. Every
    // socket belongs to this fixture; no external unroutable address is used.
    asio::io_context io;
    Tcp::acceptor target(io);
    target.open(Tcp::v4()); target.bind({asio::ip::address_v4::loopback(), 0}); target.listen(1);
    const uint16_t port = target.local_endpoint().port();
    std::vector<std::unique_ptr<Tcp::socket>> fillers;
    size_t connected = 0;
    for (int i = 0; i < 24; ++i) {
        auto socket = std::make_unique<Tcp::socket>(io);
        socket->async_connect({asio::ip::address_v4::loopback(), port}, [&](const asio::error_code& error) { if (!error) ++connected; });
        fillers.push_back(std::move(socket));
    }
    io.run_for(std::chrono::milliseconds(100));
    Check(connected > 0 && connected < fillers.size(), "owned backlog fixture did not hold pending TCP handshakes");
    auto state = State(port); auto config = Config(state); config.connectTimeoutMs = 60;
    auto gateway = Start(config); auto client = Connect(io, gateway->BoundPort());
    Check(Closed(client, 1000), "upstream connect deadline did not close held client");
    Check(Wait([&] { return gateway->Stats().active == 0 && gateway->Stats().connecting == 0; }), "timed-out connect callbacks did not drain slots");
    Check(gateway->Stats().connectFailures == 1 && state->failures == 1, "connect timer did not report failed attempted route once");
    gateway->Stop();
    for (auto& socket : fillers) { asio::error_code error; socket->close(error); }
#endif
}
void RefusalFailureAndValidation() {
    // Reserve then close an owned loopback port: real connection-refused path, no external target.
    asio::io_context io; Tcp::acceptor reserved(io, {asio::ip::address_v4::loopback(), 0});
    const uint16_t port = reserved.local_endpoint().port(); reserved.close();
    auto state = State(port); auto gateway = Start(Config(state)); auto client = Connect(io, gateway->BoundPort());
    Check(Closed(client), "failed upstream connect left accepted client open");
    Check(Wait([&] { return gateway->Stats().active == 0 && gateway->Stats().connecting == 0; }), "connect failure retained slots");
    Check(gateway->Stats().connectFailures == 1 && state->failures == 1, "failed attempted route was not reported exactly once");
    { std::lock_guard<std::mutex> lock(state->mutex); state->refused = true; }
    Check(Wait([&] { return gateway->Stats().authorityRefused; }), "own Gateway authority refusal not observable");
    gateway->Stop();
    std::string error; auto bad = Config(state); bad.upstreamAllowed = {};
    Check(!GatewayTransport::Start(bad, error), "missing trusted upstream policy accepted");
    bad = Config(state); bad.listenAddress = "localhost";
    Check(!GatewayTransport::Start(bad, error), "nonnumeric listener accepted");
    bad = Config(state); bad.maxConnecting = bad.maxClients + 1;
    Check(!GatewayTransport::Start(bad, error), "invalid connecting capacity accepted");
    bad = Config(state); bad.routeSourceFactory = [](uint16_t) -> std::unique_ptr<IGatewayRouteSource> { throw std::runtime_error("fixture"); };
    Check(!GatewayTransport::Start(bad, error), "failing route-source factory accepted");
    auto deniedState = State(port); bad = Config(deniedState); bad.upstreamAllowed = [](const GatewayRoute&) { return false; };
    auto denied = Start(bad); auto refused = Connect(io, denied->BoundPort());
    Check(Closed(refused) && denied->Stats().connectFailures == 0, "trusted deny policy attempted upstream connect");
    denied->Stop();
    bad = Config(state); bad.routeSourceFactory = [](uint16_t) -> std::unique_ptr<IGatewayRouteSource> { return {}; };
    Check(!GatewayTransport::Start(bad, error), "null route-source factory accepted");
    auto initiallyFailing = State(port); initiallyFailing->throwOnPoll = true;
    Check(!GatewayTransport::Start(Config(initiallyFailing), error), "initial Poll exception accepted as a ready transport");
    Check(initiallyFailing->destructors == 1 && !initiallyFailing->wrongOwner, "initial Poll failure did not destroy source on IO owner");
    Target runtimeTarget(Target::Silent);
    auto runtimeFailing = State(runtimeTarget.port); auto failedGateway = Start(Config(runtimeFailing));
    Check(failedGateway->Stats().ready, "runtime failure fixture was never ready");
    auto runtimeClient = Connect(io, failedGateway->BoundPort());
    Check(Wait([&] { return failedGateway->Stats().active == 1; }), "runtime failure did not own a live client");
    runtimeFailing->throwOnPoll = true;
    Check(Wait([&] { return failedGateway->Stats().stopped; }), "runtime Poll exception did not expose stopped state");
    Check(!failedGateway->Stats().ready && !failedGateway->Stats().authorityRefused, "internal failure fabricated authority refusal");
    failedGateway->Stop();
    Check(Closed(runtimeClient) && failedGateway->Stats().active == 0, "runtime Poll exception left data IO alive");
    Check(runtimeFailing->destructors == 1 && !runtimeFailing->wrongOwner, "runtime Poll failure did not drain/destroy source on owner");
    auto initiallyRefused = State(port); initiallyRefused->refused = true;
    auto refusedGateway = Start(Config(initiallyRefused));
    Check(refusedGateway->Stats().authorityRefused && !refusedGateway->Stats().ready,
          "initial own authority refusal lost explicit exit-code status");
    refusedGateway->Stop();
    Check(initiallyRefused->destructors == 1, "initial refusal did not destroy source on drained IO thread");
}

struct TlsTarget {
    enum Mode { Echo, HoldReply, Refuse, WrongNonce, WrongBoot, WrongEpoch, Downgrade, SilentReply };
    using Stream = asio::ssl::stream<Tcp::socket>;
    struct Session : std::enable_shared_from_this<Session> {
        TlsTarget& owner;
        Stream stream;
        RouteOpenRequestRecord requestBytes{};
        RouteOpenReplyRecord replyBytes{};
        RouteOpenRequest request;
        std::array<uint8_t, 16384> data{};
        bool decoded = false, replied = false;
        Session(TlsTarget& parent, Tcp::socket incoming)
            : owner(parent), stream(std::move(incoming), parent.context) {}
        void Close() { asio::error_code ignored; stream.next_layer().cancel(ignored); stream.next_layer().close(ignored); }
        void Start() {
            SSL_set_hostflags(stream.native_handle(), X509_CHECK_FLAG_NO_WILDCARDS | X509_CHECK_FLAG_NEVER_CHECK_SUBJECT);
            if (SSL_set1_host(stream.native_handle(), "node3.mmo.internal") != 1) { Close(); return; }
            stream.async_handshake(asio::ssl::stream_base::server,
                [self = shared_from_this()](const asio::error_code& error) {
                    if (error) { self->Close(); return; }
                    ++self->owner.handshakes;
                    self->ReadOpen();
                });
        }
        void ReadOpen() {
            asio::async_read(stream, asio::buffer(requestBytes),
                [self = shared_from_this()](const asio::error_code& error, size_t count) {
                    if (error || !DecodeRouteOpenRequest(self->requestBytes.data(), count, self->request)) {
                        self->Close(); return;
                    }
                    self->decoded = true;
                    self->owner.lastRequest = self->request;
                    ++self->owner.requests;
                    if (self->owner.mode != SilentReply && (self->owner.mode != HoldReply || self->owner.released)) self->Reply();
                });
        }
        void Reply() {
            if (replied || !decoded) return;
            replied = true;
            RouteOpenReply reply;
            reply.request = request; reply.status = owner.mode == Refuse ? RouteOpenStatus::Refused : RouteOpenStatus::Ok;
            if (owner.mode == WrongNonce) reply.request.nonceLo ^= 2;
            if (owner.mode == WrongBoot) ++reply.request.ownerBoot;
            if (owner.mode == WrongEpoch) ++reply.request.ownerEpoch;
            if (owner.mode == Downgrade) { reply.request.version = RouteOpenVersion; reply.request.frontendTls = false; }
            replyBytes = EncodeRouteOpenReply(reply);
            asio::async_write(stream, asio::buffer(replyBytes),
                [self = shared_from_this()](const asio::error_code& error, size_t) {
                    if (error) self->Close(); else self->ReadData();
                });
        }
        void ReadData() {
            stream.async_read_some(asio::buffer(data),
                [self = shared_from_this()](const asio::error_code& error, size_t count) {
                    if (error) { self->Close(); return; }
                    self->owner.payload += count;
                    asio::async_write(self->stream, asio::buffer(self->data.data(), count),
                        [self](const asio::error_code& writeError, size_t) {
                            if (writeError) self->Close(); else self->ReadData();
                        });
                });
        }
    };
    asio::io_context io;
    asio::ssl::context context{asio::ssl::context::tls_server};
    Tcp::acceptor acceptor{io, {asio::ip::address_v4::loopback(), 0}};
    uint16_t port = acceptor.local_endpoint().port();
    Mode mode;
    bool stopped = false, released = false;
    std::atomic<int> accepted{0}, handshakes{0}, requests{0};
    std::atomic<size_t> payload{0};
    RouteOpenRequest lastRequest;
    std::vector<std::shared_ptr<Session>> sessions;
    std::thread thread;
    TlsTarget(const mmo_test::registry_daemon_tls::Fixtures& fixture, Mode behavior, unsigned certificateNode = 2) : mode(behavior) {
        const auto tls = fixture.Tls(certificateNode);
        Check(SSL_CTX_set_min_proto_version(context.native_handle(), TLS1_2_VERSION) == 1, "test minimum TLS version failed");
        context.load_verify_file(tls.caFile);
        context.use_certificate_chain_file(tls.certificateFile);
        context.use_private_key_file(tls.privateKeyFile, asio::ssl::context::pem);
        context.set_verify_mode(asio::ssl::verify_peer | asio::ssl::verify_fail_if_no_peer_cert);
        Accept();
        thread = std::thread([this] { io.run(); });
    }
    void Accept() {
        acceptor.async_accept([this](const asio::error_code& error, Tcp::socket socket) {
            if (!error && !stopped) {
                auto session = std::make_shared<Session>(*this, std::move(socket));
                sessions.push_back(session); ++accepted; session->Start();
            }
            if (!stopped) Accept();
        });
    }
    void Permit() { asio::post(io, [this] { released = true; for (const auto& session : sessions) session->Reply(); }); }
    void CloseSessions() { asio::post(io, [this] { for (const auto& session : sessions) session->Close(); }); }
    ~TlsTarget() {
        asio::post(io, [this] {
            stopped = true; asio::error_code ignored; acceptor.cancel(ignored); acceptor.close(ignored);
            for (const auto& session : sessions) session->Close();
        });
        thread.join();
    }
};
GatewayTransportConfig SecureConfig(const std::shared_ptr<RouteState>& state,
    const mmo_test::registry_daemon_tls::Fixtures& fixture) {
    state->route.ownerNode = 2; state->route.ownerBoot = 200;
    auto config = Config(state);
    config.upstreamAllowed = [](const GatewayRoute& route) { return route.ownerNode == 2 && route.endpoint.address[0] == 127; };
    const auto tls = fixture.Tls(3);
    config.upstreamTls = GatewayUpstreamTlsConfig{3, 300, tls.caFile, tls.certificateFile, tls.privateKeyFile};
    return config;
}
void AuthenticatedUpstream() {
    mmo_test::registry_daemon_tls::Fixtures fixture;
    {
        TlsTarget target(fixture, TlsTarget::HoldReply);
        auto state = State(target.port); auto gateway = Start(SecureConfig(state, fixture));
        asio::io_context io; auto client = Connect(io, gateway->BoundPort());
        const std::array<uint8_t, 8> bytes{{0,255,1,0,2,128,3,4}};
        Write(client, bytes.data(), bytes.size()); // eagerly queued player bytes must wait
        Check(Wait([&] { return target.requests == 1; }), "secure upstream did not receive bounded RouteOpen");
        Check(target.payload == 0 && gateway->Stats().clientToUpstreamBytes == 0 && gateway->Stats().connecting == 1,
              "player bytes or setup quota escaped before positive RouteOpen");
        Check(target.lastRequest.version == RouteOpenVersion && !target.lastRequest.frontendTls,
              "plaintext player incorrectly gained TLS assurance from upstream mTLS");
        Check(target.lastRequest.gatewayNode == 3 && target.lastRequest.gatewayBoot == 300 &&
              target.lastRequest.ownerNode == 2 && target.lastRequest.ownerBoot == 200 &&
              target.lastRequest.ownerEpoch == 1 && target.lastRequest.region.world == 1 &&
              target.lastRequest.region.map == 2 && target.lastRequest.region.region == 3,
              "RouteOpen omitted deployed Gateway/Map/region authority binding");
        target.Permit();
        std::array<uint8_t,8> received{}; size_t used = 0;
        Check(Wait([&] { asio::error_code error; used += client.read_some(asio::buffer(received.data()+used, received.size()-used),error); return used==received.size(); }),
              "approved mTLS RouteOpen did not forward player stream");
        Check(received == bytes && target.payload == bytes.size(), "mTLS data plane changed binary player bytes");
        Check(Wait([&] { return gateway->Stats().connecting == 0; }), "approved RouteOpen retained setup quota");
        { std::lock_guard<std::mutex> lock(state->mutex); ++state->route.ownerEpoch; ++state->route.revision; }
        Check(Closed(client), "secure stream survived owner epoch replacement");
        gateway->Stop();
        Check(gateway->Stats().active == 0 && gateway->Stats().connecting == 0, "secure stream Stop retained slots");
    }
    {
        // R-65 regression: a Map closing one established player stream without TLS close_notify (its normal
        // logout / portal hand-off close) must end only that stream. It must not be reported as a transport
        // failure, which would invalidate the shared route and close every other stream to that Map.
        TlsTarget target(fixture, TlsTarget::Echo); auto state = State(target.port); auto gateway = Start(SecureConfig(state, fixture));
        asio::io_context io; auto client = Connect(io, gateway->BoundPort());
        const std::array<uint8_t, 4> bytes{{5,6,7,8}};
        Write(client, bytes.data(), bytes.size());
        std::array<uint8_t, 4> received{}; size_t used = 0;
        Check(Wait([&] { asio::error_code error; used += client.read_some(asio::buffer(received.data()+used, received.size()-used), error); return used == received.size(); }),
              "R-65 fixture stream did not forward");
        target.CloseSessions();
        Check(Closed(client), "Map-side stream close did not end the player stream");
        Check(Wait([&] { return gateway->Stats().active == 0; }), "Map-side stream close retained slot");
        Check(state->failures == 0, "Map-side per-stream close was reported as a route transport failure (R-65)");
        gateway->Stop();
    }
    for (const auto mode : {TlsTarget::Refuse,TlsTarget::WrongNonce,TlsTarget::WrongBoot,TlsTarget::WrongEpoch}) {
        TlsTarget target(fixture, mode); auto state = State(target.port); auto gateway = Start(SecureConfig(state,fixture));
        asio::io_context io; auto client = Connect(io,gateway->BoundPort());
        const std::array<uint8_t,4> marker{{0xde,0xad,0xbe,0xef}}; Write(client,marker.data(),marker.size());
        Check(Closed(client), "refused or mismatched RouteOpen left player socket alive");
        Check(Wait([&] { return gateway->Stats().active==0 && gateway->Stats().connecting==0; }), "refused RouteOpen leaked setup quota");
        Check(target.requests==1 && target.payload==0 && gateway->Stats().clientToUpstreamBytes==0 && state->failures==1,
              "refused RouteOpen forwarded player bytes or failed route invalidation");
        gateway->Stop();
    }
    {
        TlsTarget target(fixture,TlsTarget::Echo,1); auto state=State(target.port); auto gateway=Start(SecureConfig(state,fixture));
        asio::io_context io; auto client=Connect(io,gateway->BoundPort());
        Check(Closed(client), "wrong exact Map SAN accepted");
        Check(target.requests==0 && target.payload==0 && gateway->Stats().clientToUpstreamBytes==0, "wrong SAN received RouteOpen or player bytes");
        gateway->Stop();
    }
    {
        TlsTarget target(fixture,TlsTarget::SilentReply); auto state=State(target.port); auto config=SecureConfig(state,fixture);
        config.connectTimeoutMs=250; auto gateway=Start(config); asio::io_context io; auto client=Connect(io,gateway->BoundPort());
        Check(Closed(client), "silent RouteOpen exceeded absolute setup deadline");
        Check(Wait([&] { return gateway->Stats().active==0 && gateway->Stats().connecting==0; }), "setup timeout leaked slots");
        Check(target.payload==0 && gateway->Stats().connectFailures==1 && state->failures==1, "setup timeout forwarded bytes or miscounted failure");
        gateway->Stop();
    }
    {
        TlsTarget target(fixture,TlsTarget::HoldReply); auto state=State(target.port); auto gateway=Start(SecureConfig(state,fixture));
        asio::io_context io; auto client=Connect(io,gateway->BoundPort());
        Check(Wait([&] { return target.requests==1; }), "stop-during-preface fixture not pending");
        const auto before=Clock::now(); gateway->Stop();
        Check(Clock::now()-before<std::chrono::milliseconds(500) && Closed(client), "Stop did not cancel TLS/RouteOpen promptly");
        Check(gateway->Stats().active==0 && gateway->Stats().connecting==0 && target.payload==0, "cancelled TLS preface retained quota or forwarded bytes");
    }
    {
        Target trap(Target::Silent); auto state=State(trap.port); auto config=SecureConfig(state,fixture); config.connectTimeoutMs=100;
        auto gateway=Start(config); asio::io_context io; auto client=Connect(io,gateway->BoundPort());
        const std::array<uint8_t,4> marker{{1,2,3,4}}; Write(client,marker.data(),marker.size());
        Check(Closed(client) && gateway->Stats().clientToUpstreamBytes==0, "raw port reuse received player bytes or bypassed mTLS");
        gateway->Stop();
    }
    {
        auto state=State(12345); auto config=SecureConfig(state,fixture); config.upstreamTls->localNode=2;
        std::string error; Check(!GatewayTransport::Start(config,error), "TLS local certificate node mismatch accepted");
    }
}
struct FrontendPeer {
    asio::io_context io;
    asio::ssl::context context{asio::ssl::context::tls_client};
    asio::ssl::stream<Tcp::socket> stream{io, context};
    FrontendPeer(const mmo_test::registry_daemon_tls::Fixtures& fixture, uint16_t port) {
        const auto settings = fixture.Tls(1);
        context.load_verify_file(settings.caFile);
        // The stream was created before loading the CA; explicitly configure it.
        stream.set_verify_mode(asio::ssl::verify_peer);
        SSL_set_hostflags(stream.native_handle(), X509_CHECK_FLAG_NO_WILDCARDS | X509_CHECK_FLAG_NEVER_CHECK_SUBJECT);
        Check(SSL_set1_host(stream.native_handle(), "node1.mmo.internal") == 1, "player peer-name setup failed");
        stream.next_layer().connect({asio::ip::address_v4::loopback(),port});
    }
    ~FrontendPeer() { asio::error_code ignored; stream.next_layer().close(ignored); }
    template<class F> bool Await(F start) {
        bool complete = false; asio::error_code result;
        io.restart();
        start([&](const asio::error_code& error, size_t) { result = error; complete = true; });
        io.run_for(std::chrono::seconds(2));
        if (!complete) {
            asio::error_code ignored; stream.next_layer().cancel(ignored); stream.next_layer().close(ignored);
            io.restart(); io.run();
            return false;
        }
        return !result;
    }
    bool Handshake() {
        return Await([&](auto done) { stream.async_handshake(asio::ssl::stream_base::client,
            [done](const asio::error_code& error) { done(error, 0); }); });
    }
    bool Send(const std::vector<uint8_t>& bytes) {
        return Await([&](auto done) { asio::async_write(stream,asio::buffer(bytes),done); });
    }
    template<size_t N> bool Receive(std::array<uint8_t,N>& bytes) {
        return Await([&](auto done) { asio::async_read(stream,asio::buffer(bytes),done); });
    }
    route_preface::Result Result() {
        route_preface::ResultRecord bytes{}; route_preface::Result result;
        Check(Receive(bytes), "frontend route result missing");
        Check(route_preface::DecodeResultExact(bytes.data(),bytes.size(),result), "invalid frontend result");
        return result;
    }
};
GatewayTransportConfig FrontendConfig(const std::shared_ptr<RouteState>& state,
    const mmo_test::registry_daemon_tls::Fixtures& fixture, bool preface) {
    auto config = SecureConfig(state,fixture);
    const auto settings = fixture.Tls(1);
    config.frontendTls = GatewayFrontendTlsConfig{settings.certificateFile,settings.privateKeyFile};
    config.routePreface = preface;
    config.regionAllowed = [](const ControlRegion& region) {
        return region.world == 1 && (region.map == 2 || region.map == 4 || region.map == 5) && region.region == 3;
    };
    return config;
}
std::vector<uint8_t> Selection(uint64_t map, bool withPayload = false) {
    route_preface::RequestRecord record{};
    Check(route_preface::EncodeRequest({1,map,3},record), "selection encode failed");
    std::vector<uint8_t> bytes(record.begin(),record.end());
    if (withPayload) bytes.insert(bytes.end(),{0xde,0xad,0,0xef});
    return bytes;
}
void FrontendTlsAndPreface() {
    mmo_test::registry_daemon_tls::Fixtures fixture;
    {
        TlsTarget target(fixture,TlsTarget::HoldReply); auto state=State(target.port);
        auto gateway=Start(FrontendConfig(state,fixture,false));
        FrontendPeer player(fixture,gateway->BoundPort());
        Check(player.Handshake(), "verified frontend TLS handshake failed without client certificate");
        Check(player.Send({1,0,255,2}), "frontend TLS write failed");
        Check(Wait([&]{return target.requests==1;}), "frontend did not reach RouteOpen");
        Check(target.lastRequest.version==RouteOpenAssuranceVersion && target.lastRequest.frontendTls,
              "exact frontend TLS connection not attested in RouteOpen v2");
        Check(target.payload==0 && gateway->Stats().connecting==1, "frontend bytes escaped before approval");
        target.Permit(); std::array<uint8_t,4> bytes{};
        Check(player.Receive(bytes) && bytes==std::array<uint8_t,4>{{1,0,255,2}}, "frontend TLS payload changed");
        gateway->Stop();
        Check(gateway->Stats().active==0 && gateway->Stats().connecting==0, "frontend stop leaked quota");
    }
    {
        TlsTarget first(fixture,TlsTarget::HoldReply), second(fixture,TlsTarget::Echo);
        auto state=State(first.port); auto config=FrontendConfig(state,fixture,true);
        auto other=state->route; other.region.map=4; other.endpoint.port=second.port; state->additional.push_back(other);
        auto gateway=Start(config);
        Check(Wait([&]{return gateway->Stats().controlReady;}), "selector control readiness was not published");
        FrontendPeer a(fixture,gateway->BoundPort()), b(fixture,gateway->BoundPort());
        Check(a.Handshake() && b.Handshake(), "multiregion frontend handshake failed");
        Check(a.Send(Selection(2,true)) && b.Send(Selection(4,true)), "coalesced selection write failed");
        Check(Wait([&]{return first.requests==1 && second.requests==1;}), "per-region target lookup failed");
        Check(first.payload==0, "coalesced login crossed pending approval");
        auto firstResult=std::async(std::launch::async,[&]{
            route_preface::ResultRecord record{};
            const bool received=a.Receive(record);
            return std::make_pair(received,record);
        });
        Check(firstResult.wait_for(std::chrono::milliseconds(60))==std::future_status::timeout,
              "client received route approval before Map RouteOpen approval");
        Check(b.Result().status==route_preface::Status::Ok, "second region result not Ok");
        std::array<uint8_t,4> echo{}; Check(b.Receive(echo) && echo==std::array<uint8_t,4>{{0xde,0xad,0,0xef}}, "second region payload mismatch");
        first.Permit(); const auto firstReply=firstResult.get(); route_preface::Result firstStatus;
        Check(firstReply.first && route_preface::DecodeResultExact(firstReply.second.data(),firstReply.second.size(),firstStatus) &&
              firstStatus.status==route_preface::Status::Ok, "first region result not Ok");
        Check(a.Receive(echo) && echo==std::array<uint8_t,4>{{0xde,0xad,0,0xef}}, "coalesced login consumed by preface");
        Check(first.lastRequest.region.map==2 && second.lastRequest.region.map==4, "route selection crossed regions");
        { std::lock_guard<std::mutex> lock(state->mutex); state->route.expiresAtMs=Now()-1; }
        Check(Wait([&]{return gateway->Stats().active==1;}), "first region replacement did not close only its stream");
        Check(Wait([&]{return !gateway->Stats().ready && gateway->Stats().controlReady;}),
              "default route miss erased registered selector control readiness");
        { std::lock_guard<std::mutex> lock(state->mutex); state->controlReady=false; }
        Check(Wait([&]{return !gateway->Stats().controlReady;}), "lost control freshness remained ready");
        { std::lock_guard<std::mutex> lock(state->mutex); state->controlReady=true; }
        Check(b.Send({8,7,6,5}) && b.Receive(echo) && echo==std::array<uint8_t,4>{{8,7,6,5}}, "other region stream wrongly followed global route");
        FrontendPeer c(fixture,gateway->BoundPort());
        Check(c.Handshake() && c.Send(Selection(4,true)), "missing default route prevented frontend selection");
        Check(c.Result().status==route_preface::Status::Ok && c.Receive(echo) &&
              echo==std::array<uint8_t,4>{{0xde,0xad,0,0xef}}, "nondefault region required a healthy default route");
        gateway->Stop();
    }
    {
        TlsTarget target(fixture,TlsTarget::Echo); auto state=State(target.port);
        auto gateway=Start(FrontendConfig(state,fixture,true));
        for (unsigned mode=0;mode<3;++mode) {
            FrontendPeer player(fixture,gateway->BoundPort()); Check(player.Handshake(), "negative frontend handshake failed");
            auto bytes=Selection(mode==1?6:5); if (mode==2) bytes[6]=1;
            Check(player.Send(bytes), "negative preface write failed");
            const auto result=player.Result();
            const auto expected=mode==0?route_preface::Status::RetryLater:mode==1?route_preface::Status::Refused:route_preface::Status::InvalidRequest;
            Check(result.status==expected && route_preface::Valid(result), "negative preface status/delay incorrect");
        }
        Check(target.accepted==0 && state->failures==0, "bad/missing/disallowed preface invalidated healthy route or connected upstream");
        gateway->Stop();
    }
    for (const auto mode : {TlsTarget::Downgrade,TlsTarget::Refuse}) {
        TlsTarget target(fixture,mode); auto state=State(target.port);
        auto gateway=Start(FrontendConfig(state,fixture,true)); FrontendPeer player(fixture,gateway->BoundPort());
        Check(player.Handshake() && player.Send(Selection(2,true)), "downgrade fixture setup failed");
        const auto expected=mode==TlsTarget::Refuse?route_preface::Status::Refused:route_preface::Status::Unavailable;
        Check(player.Result().status==expected && target.payload==0,
              "v2 assurance downgraded or forwarded pending login"); gateway->Stop();
    }
    {
        TlsTarget target(fixture,TlsTarget::Echo); auto state=State(target.port);
        auto config=FrontendConfig(state,fixture,true); config.maxConnecting=1; config.connectTimeoutMs=180;
        auto gateway=Start(config); asio::io_context io; auto stalled=Connect(io,gateway->BoundPort());
        Check(Wait([&]{return gateway->Stats().connecting==1;}), "frontend handshake not charged to setup quota");
        auto excess=Connect(io,gateway->BoundPort()); Check(Closed(excess), "frontend handshake quota exceeded");
        Check(Closed(stalled) && Wait([&]{return gateway->Stats().connecting==0;}), "frontend stalled handshake exceeded deadline/leaked quota");
        Check(target.accepted==0 && state->failures==0, "frontend handshake timeout invalidated Map");
        auto plain=Connect(io,gateway->BoundPort()); const std::array<uint8_t,4> marker{{1,2,3,4}};
        Write(plain,marker.data(),marker.size()); Check(Closed(plain), "plaintext accepted by TLS-only listener");
        Check(target.accepted==0 && state->failures==0, "plaintext failure touched healthy Map route");
        gateway->Stop();
    }
    {
        TlsTarget target(fixture,TlsTarget::Echo); auto state=State(target.port);
        auto config=FrontendConfig(state,fixture,true); config.connectTimeoutMs=180;
        auto gateway=Start(config); FrontendPeer player(fixture,gateway->BoundPort()); Check(player.Handshake(), "slow preface handshake failed");
        Check(player.Send({0x4d,0x4d}), "partial preface write failed");
        Check(Wait([&]{return gateway->Stats().active==0;}), "partial decrypted preface exceeded setup deadline");
        Check(target.accepted==0 && state->failures==0, "preface timeout invalidated healthy Map"); gateway->Stop();
    }
    {
        TlsTarget target(fixture,TlsTarget::SilentReply); auto state=State(target.port);
        auto config=FrontendConfig(state,fixture,true); config.connectTimeoutMs=700;
        auto gateway=Start(config); const auto began=Clock::now();
        FrontendPeer player(fixture,gateway->BoundPort()); Check(player.Handshake(), "shared deadline handshake failed");
        std::this_thread::sleep_for(std::chrono::milliseconds(450));
        Check(player.Send(Selection(2,true)), "shared deadline selection failed");
        Check(Wait([&]{return target.requests==1;}), "shared deadline did not reach upstream");
        route_preface::ResultRecord result{};
        Check(!player.Receive(result) && Clock::now()-began<std::chrono::milliseconds(1000),
              "setup deadline restarted after frontend handshake/preface");
        Check(target.payload==0 && state->failures==1, "shared setup deadline leaked login or lost upstream failure");
        gateway->Stop();
    }
    {
        TlsTarget target(fixture,TlsTarget::Echo); auto state=State(target.port);
        auto gateway=Start(FrontendConfig(state,fixture,true)); asio::io_context io;
        auto stalled=Connect(io,gateway->BoundPort());
        Check(Wait([&]{return gateway->Stats().connecting==1;}), "stop frontend fixture not pending");
        const auto began=Clock::now(); gateway->Stop();
        Check(Clock::now()-began<std::chrono::milliseconds(500) && Closed(stalled), "Stop did not cancel frontend handshake promptly");
        Check(gateway->Stats().active==0 && gateway->Stats().connecting==0 && target.accepted==0 && state->failures==0,
              "cancelled frontend handshake leaked slots or invalidated Map");
    }
    {
        auto state=State(12345); auto config=FrontendConfig(state,fixture,true); std::string error;
        config.upstreamTls.reset(); Check(!GatewayTransport::Start(config,error), "frontend TLS accepted without authenticated upstream");
        config=FrontendConfig(state,fixture,true); config.frontendTls.reset(); Check(!GatewayTransport::Start(config,error), "preface accepted without frontend TLS");
        config=FrontendConfig(state,fixture,true); config.regionAllowed={}; Check(!GatewayTransport::Start(config,error), "preface accepted without region allowlist");
    }
}

} // namespace
int main() {
    try { BinaryAndHalfClose(); RefreshAndReplacement(); BoundsChurnAndStop(); SlowTargetAndWriteDeadline(); ConnectDeadlineOnOwnedBacklog(); RefusalFailureAndValidation(); AuthenticatedUpstream(); FrontendTlsAndPreface();
        std::printf("GatewayTransportTests: %d checks PASS, real dynamic-loopback TCP\n", checks); return 0; }
    catch (const std::exception& error) { std::fprintf(stderr, "FAIL after %d checks: %s\n", checks, error.what()); return 1; }
}
