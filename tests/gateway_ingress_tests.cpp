#ifndef ASIO_STANDALONE
#define ASIO_STANDALONE
#endif
#include <asio.hpp>
#include <asio/ssl.hpp>
#include "AsioNetworkManager.h"
#include "RouteOpenCodec.h"
#include "RegistryDaemonTlsFixture.h"
#include "../Server/Platform/Platform.h"

#include <array>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace mmo::services;
using namespace mmo::net;
using Tcp = asio::ip::tcp;
using Clock = std::chrono::steady_clock;
using Fixtures = mmo_test::registry_daemon_tls::Fixtures;

namespace {
unsigned checks = 0;
#define CHECK(value) do { ++checks; if (!(value)) throw std::runtime_error( \
    std::string("line ") + std::to_string(__LINE__) + ": " #value); } while(false)

// Each test-client operation has its own absolute deadline and drains its
// cancellation handlers. The production manager keeps its one separate IO owner.
class TlsPeer {
public:
    TlsPeer(const NodeTlsConfig& tls, uint16_t port, bool certificate = true)
        : context_(asio::ssl::context::tls_client), stream_(io_, context_), timer_(io_)
    {
        context_.load_verify_file(tls.caFile);
        // Loading the cert/key on the stream context before handshake is valid:
        // configure the stream directly as its SSL object already exists.
        if (certificate) {
            CHECK(SSL_use_certificate_chain_file(stream_.native_handle(), tls.certificateFile.c_str()) == 1);
            CHECK(SSL_use_PrivateKey_file(stream_.native_handle(), tls.privateKeyFile.c_str(), SSL_FILETYPE_PEM) == 1);
        }
        stream_.set_verify_mode(asio::ssl::verify_peer);
        stream_.set_verify_callback(asio::ssl::host_name_verification("node2.mmo.internal"));
        connected_ = Run([&](auto done) {
            stream_.next_layer().async_connect(Tcp::endpoint(asio::ip::address_v4::loopback(), port), done);
        });
    }
    ~TlsPeer() { Close(); }
    bool Handshake()
    {
        return connected_ && Run([&](auto done) { stream_.async_handshake(asio::ssl::stream_base::client, done); });
    }
    bool Write(const uint8_t* bytes, std::size_t size)
    {
        return Run([&](auto done) { asio::async_write(stream_, asio::buffer(bytes, size), done); });
    }
    template<std::size_t N> bool Write(const std::array<uint8_t, N>& bytes) { return Write(bytes.data(), bytes.size()); }
    bool Write(const std::vector<uint8_t>& bytes) { return Write(bytes.data(), bytes.size()); }
    bool Read(uint8_t* bytes, std::size_t size, uint32_t timeoutMs = 1500)
    {
        return Run([&](auto done) { asio::async_read(stream_, asio::buffer(bytes, size), done); }, timeoutMs);
    }
    bool Closed(uint32_t timeoutMs = 1500)
    {
        uint8_t byte{};
        return !Read(&byte, 1, timeoutMs) && !timedOut_;
    }
    void Close()
    {
        asio::error_code ignored;
        stream_.next_layer().close(ignored);
    }
private:
    template<class Start> bool Run(Start start, uint32_t timeoutMs = 1500)
    {
        io_.restart();
        asio::error_code result = asio::error::would_block;
        bool complete = false;
        timedOut_ = false;
        timer_.expires_after(std::chrono::milliseconds(timeoutMs));
        timer_.async_wait([&](const asio::error_code& error) {
            if (!error) { timedOut_ = true; Close(); }
        });
        start([&](const asio::error_code& error, auto...) {
            complete = true;
            result = error;
            timer_.cancel();
        });
        io_.run();
        return complete && !result && !timedOut_;
    }
    asio::io_context io_;
    asio::ssl::context context_;
    asio::ssl::stream<Tcp::socket> stream_;
    asio::steady_timer timer_;
    bool connected_ = false, timedOut_ = false;
};

GatewayIngressConfig Config(const Fixtures& fixtures, uint32_t timeoutMs = 400)
{
    const auto tls = fixtures.Tls(2);
    GatewayIngressConfig config;
    config.localNode = 2; config.localBoot = 200;
    config.caFile = tls.caFile; config.certificateFile = tls.certificateFile; config.privateKeyFile = tls.privateKeyFile;
    config.allowedGateways = {{3, 300}};
    config.handshakeTimeoutMs = timeoutMs; config.maxHandshakes = 4;
    return config;
}
GatewayAuthoritySnapshot Authority(uint64_t duration = 5000)
{
    return {{1, 701, 1}, 2, 200, 5, mmo::platform::NowMs() + duration, true};
}
RouteOpenRequest Request()
{
    return {3, 300, 2, 200, {1, 701, 1}, 5, UINT64_C(0x123456789abcdef0), UINT64_C(0xfedcba9876543210)};
}
std::vector<uint8_t> Heartbeat()
{
    PacketHeader header{PacketType::C2S_Heartbeat, 1};
    std::vector<uint8_t> bytes(sizeof(header) + 1);
    std::memcpy(bytes.data(), &header, sizeof(header));
    bytes.back() = 0x5a;
    return bytes;
}
AsioNetworkManager::Config NetworkConfig()
{
    AsioNetworkManager::Config config;
    config.timerIntervalMs = 2;
    return config;
}
class Harness {
public:
    explicit Harness(const GatewayIngressConfig& config) : manager(NetworkConfig()), owner_(std::this_thread::get_id())
    {
        manager.onConnect = [&](std::shared_ptr<AsioNetworkSession> session) {
            CHECK(std::this_thread::get_id() == owner_);
            ++connects; held = std::move(session);
        };
        manager.onDisconnect = [&](std::shared_ptr<AsioNetworkSession>) {
            CHECK(std::this_thread::get_id() == owner_);
            ++disconnects;
        };
        manager.onReceive = [&](std::shared_ptr<AsioNetworkSession> session, PacketType type, const char* data, std::size_t size) {
            CHECK(std::this_thread::get_id() == owner_);
            CHECK(type == PacketType::C2S_Heartbeat && size == 1 && static_cast<uint8_t>(data[0]) == 0x5a);
            ++received;
            PacketHeader header{PacketType::S2C_HeartbeatAck, 1};
            std::array<char, sizeof(PacketHeader) + 1> response{};
            std::memcpy(response.data(), &header, sizeof(header)); response.back() = data[0];
            session->QueueSend(response.data(), response.size());
        };
        CHECK(manager.ConfigureGatewayIngress(config));
        CHECK(manager.Initialize(0));
        CHECK(manager.BoundPort() != 0);
        manager.PublishGatewayAuthority(Authority());
    }
    ~Harness() { manager.Shutdown(); }
    void Pump(uint32_t durationMs = 20)
    {
        const auto until = Clock::now() + std::chrono::milliseconds(durationMs);
        do { manager.Update(); std::this_thread::sleep_for(std::chrono::milliseconds(1)); } while (Clock::now() < until);
    }
    template<class Predicate> void Until(Predicate predicate, uint32_t timeoutMs = 2000)
    {
        const auto until = Clock::now() + std::chrono::milliseconds(timeoutMs);
        do {
            manager.Update();
            if (predicate()) return;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        } while (Clock::now() < until);
        throw std::runtime_error("Map ingress callback deadline elapsed");
    }
    AsioNetworkManager manager;
    unsigned connects = 0, disconnects = 0, received = 0;
    std::shared_ptr<AsioNetworkSession> held;
private:
    std::thread::id owner_;
};

bool Open(TlsPeer& peer, const RouteOpenRequest& request, RouteOpenReply* result = nullptr)
{
    if (!peer.Write(EncodeRouteOpenRequest(request))) return false;
    RouteOpenReplyRecord bytes{};
    if (!peer.Read(bytes.data(), bytes.size())) return false;
    RouteOpenReply reply;
    CHECK(DecodeRouteOpenReply(bytes, reply));
    CHECK(SameRouteOpenRequest(request, reply.request));
    if (result) *result = reply;
    return MatchesRouteOpenReply(request, reply);
}

void ValidAndBufferedPlayerBytes(const Fixtures& fixtures)
{
    Harness map(Config(fixtures));
    CHECK(!map.manager.ConfigureGatewayIngress(Config(fixtures))); // running config immutable
    TlsPeer client(fixtures.Tls(3), map.manager.BoundPort());
    CHECK(client.Handshake());
    map.Pump();
    CHECK(map.connects == 0 && map.received == 0);
    const auto request = Request();
    const auto record = EncodeRouteOpenRequest(request);
    std::vector<uint8_t> together(record.begin(), record.end());
    const auto heartbeat = Heartbeat();
    together.insert(together.end(), heartbeat.begin(), heartbeat.end());
    CHECK(client.Write(together));
    RouteOpenReplyRecord bytes{};
    CHECK(client.Read(bytes.data(), bytes.size()));
    RouteOpenReply reply;
    CHECK(DecodeRouteOpenReply(bytes, reply) && MatchesRouteOpenReply(request, reply));
    map.Until([&] { return map.connects == 1 && map.received == 1; });
    std::array<uint8_t, sizeof(PacketHeader) + 1> response{};
    CHECK(client.Read(response.data(), response.size()));
    PacketHeader header{};
    std::memcpy(&header, response.data(), sizeof(header));
    CHECK(header.type == PacketType::S2C_HeartbeatAck && header.size == 1 && response.back() == 0x5a);
    client.Close();
    map.Until([&] { return map.disconnects == 1; });
    CHECK(map.connects == 1 && map.received == 1);
}

void ImmutableIngressAssurance(const Fixtures& fixtures)
{
    for (unsigned mode = 0; mode < 3; ++mode) {
        Harness map(Config(fixtures));
        TlsPeer client(fixtures.Tls(3), map.manager.BoundPort());
        CHECK(client.Handshake());
        auto request = Request();
        if (mode != 0) request.version = RouteOpenAssuranceVersion;
        request.frontendTls = mode == 2;
        CHECK(Open(client, request));
        map.Until([&] { return map.connects == 1; });
        const auto held = map.held;
        const auto expected = mode == 2 ? IngressSecurity::FrontendTlsAttested : IngressSecurity::Plaintext;
        CHECK(held->GetIngressSecurity() == expected);
        held->MarkAuthenticated();
        CHECK(held->GetIngressSecurity() == expected);
        CHECK(client.Write(Heartbeat()));
        map.Until([&] { return map.received == 1; });
        CHECK(held->GetIngressSecurity() == expected);
        // Authority loss closes the stream; it cannot upgrade/downgrade the
        // immutable metadata on a retained session object.
        map.manager.ClearGatewayAuthority();
        map.Until([&] { return map.disconnects == 1; });
        CHECK(held->GetIngressSecurity() == expected);
        map.manager.Shutdown();
        CHECK(held->GetIngressSecurity() == expected);
    }
}

void RawIngressIsPlaintext()
{
    AsioNetworkManager manager(NetworkConfig());
    std::shared_ptr<AsioNetworkSession> held;
    manager.onConnect = [&](std::shared_ptr<AsioNetworkSession> session) { held = std::move(session); };
    CHECK(manager.Initialize(0));
    asio::io_context io;
    Tcp::socket client(io);
    client.connect({asio::ip::address_v4::loopback(), manager.BoundPort()});
    const auto until = Clock::now() + std::chrono::seconds(2);
    while (!held && Clock::now() < until) {
        manager.Update();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(held);
    CHECK(held->GetIngressSecurity() == IngressSecurity::Plaintext);
    held->MarkAuthenticated();
    CHECK(held->GetIngressSecurity() == IngressSecurity::Plaintext);
    manager.Shutdown();
    CHECK(held->GetIngressSecurity() == IngressSecurity::Plaintext);
}

void RefusedBindings(const Fixtures& fixtures)
{
    const auto good = Request();
    std::vector<RouteOpenRequest> wrong(7, good);
    wrong[0].gatewayBoot = 301;
    wrong[1].gatewayNode = 1;
    wrong[2].ownerNode = 1;
    wrong[3].ownerBoot = 201;
    wrong[4].region.map = 702;
    wrong[5].region.region = 2;
    wrong[6].ownerEpoch = 6;
    Harness map(Config(fixtures));
    for (const auto& request : wrong) {
        TlsPeer client(fixtures.Tls(3), map.manager.BoundPort());
        CHECK(client.Handshake());
        CHECK(!Open(client, request));
        map.Pump(2);
        CHECK(map.connects == 0 && map.received == 0);
    }
    // Invalid syntax is rejected before any gameplay publication, too.
    TlsPeer client(fixtures.Tls(3), map.manager.BoundPort());
    CHECK(client.Handshake());
    auto record = EncodeRouteOpenRequest(good);
    record[80] = 0;
    for (std::size_t i = 81; i < 96; ++i) record[i] = 0; // zero nonce
    CHECK(client.Write(record));
    CHECK(client.Closed());
    map.Pump();
    CHECK(map.connects == 0 && map.received == 0);
}

void CertificateAndPlaintextRefusal(const Fixtures& fixtures)
{
    Harness map(Config(fixtures));
    for (const unsigned node : {1u, 2u}) {
        TlsPeer client(fixtures.Tls(node), map.manager.BoundPort());
        const bool handshake = client.Handshake();
        CHECK(!handshake || !Open(client, Request()));
    }
    {
        TlsPeer missing(fixtures.Tls(3), map.manager.BoundPort(), false);
        const bool handshake = missing.Handshake();
        CHECK(!handshake || !Open(missing, Request()));
    }
    {
        Fixtures foreign;
        auto untrusted = foreign.Tls(3); // correct node SAN signed by a different own CA
        untrusted.caFile = fixtures.Tls(3).caFile; // client still trusts the real Map server
        TlsPeer client(untrusted, map.manager.BoundPort());
        const bool handshake = client.Handshake();
        CHECK(!handshake || !Open(client, Request()));
    }
    {
        asio::io_context io;
        Tcp::socket plain(io);
        plain.connect({asio::ip::address_v4::loopback(), map.manager.BoundPort()});
        const auto heartbeat = Heartbeat();
        asio::write(plain, asio::buffer(heartbeat));
        map.Pump(50);
        CHECK(map.connects == 0 && map.received == 0);
        asio::error_code ignored;
        plain.close(ignored);
    }
    map.Pump();
    CHECK(map.connects == 0 && map.received == 0);
    TlsPeer healthy(fixtures.Tls(3), map.manager.BoundPort());
    CHECK(healthy.Handshake() && Open(healthy, Request()));
    map.Until([&] { return map.connects == 1; });
}

void AuthorityAdmissionAndInvalidation(const Fixtures& fixtures)
{
    Harness map(Config(fixtures));
    auto snapshot = Authority();
    snapshot.ready = false;
    map.manager.PublishGatewayAuthority(snapshot);
    {
        TlsPeer client(fixtures.Tls(3), map.manager.BoundPort());
        CHECK(client.Handshake() && !Open(client, Request()));
    }
    snapshot = Authority(); snapshot.validUntilMs = mmo::platform::NowMs();
    map.manager.PublishGatewayAuthority(snapshot);
    {
        TlsPeer client(fixtures.Tls(3), map.manager.BoundPort());
        CHECK(client.Handshake() && !Open(client, Request()));
    }
    map.Pump(); CHECK(map.connects == 0);

    for (unsigned mode = 0; mode < 3; ++mode) {
        map.manager.PublishGatewayAuthority(Authority(mode == 2 ? 250 : 5000));
        TlsPeer client(fixtures.Tls(3), map.manager.BoundPort());
        CHECK(client.Handshake() && Open(client, Request()));
        map.Until([&] { return map.connects == mode + 1; });
        if (mode == 0) map.manager.ClearGatewayAuthority();
        else if (mode == 1) {
            snapshot = Authority(); ++snapshot.ownerEpoch;
            map.manager.PublishGatewayAuthority(snapshot);
        }
        CHECK(client.Closed());
        map.Until([&] { return map.disconnects == mode + 1; });
        CHECK(map.received == 0);
    }
}

void PartialPrefaceDeadlineAndStop(const Fixtures& fixtures)
{
    constexpr uint32_t budget = 500;
    Harness map(Config(fixtures, budget));
    TlsPeer client(fixtures.Tls(3), map.manager.BoundPort());
    const auto start = Clock::now();
    CHECK(client.Handshake());
    const auto record = EncodeRouteOpenRequest(Request());
    CHECK(client.Write(record.data(), 1));
    std::this_thread::sleep_for(std::chrono::milliseconds(180));
    CHECK(client.Write(record.data() + 1, 1));
    std::this_thread::sleep_for(std::chrono::milliseconds(180));
    CHECK(client.Write(record.data() + 2, 1));
    CHECK(client.Closed());
    CHECK(Clock::now() - start < std::chrono::milliseconds(budget + 250));
    map.Pump(); CHECK(map.connects == 0 && map.received == 0);
    TlsPeer healthy(fixtures.Tls(3), map.manager.BoundPort());
    CHECK(healthy.Handshake() && Open(healthy, Request()));
    map.Until([&] { return map.connects == 1; });
    const auto stopped = Clock::now();
    map.manager.Shutdown();
    CHECK(Clock::now() - stopped < std::chrono::seconds(2));
    CHECK(healthy.Closed());
    const auto disconnects = map.disconnects;
    map.manager.Update();
    CHECK(map.disconnects == disconnects); // shutdown remains callback-free
}

void QueuedPlayerEventsLoseAuthority(const Fixtures& fixtures)
{
    Harness map(Config(fixtures));
    TlsPeer client(fixtures.Tls(3), map.manager.BoundPort());
    CHECK(client.Handshake() && Open(client, Request()));
    CHECK(client.Write(Heartbeat()));
    const auto until = Clock::now() + std::chrono::seconds(2);
    while (map.manager.GetMetrics().pendingEvents == 0 && Clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK(map.manager.GetMetrics().pendingEvents == 1);
    CHECK(map.connects == 0 && map.received == 0); // deliberately no owner Update yet
    map.manager.ClearGatewayAuthority();
    map.manager.Update();
    CHECK(map.connects == 0 && map.received == 0);
    CHECK(client.Closed());
    map.Pump();
    CHECK(map.connects == 0 && map.received == 0);
}

void HandshakeQuotaAndRecovery(const Fixtures& fixtures)
{
    auto config = Config(fixtures, 500);
    config.maxHandshakes = 1;
    Harness map(config);
    asio::io_context io;
    Tcp::socket held(io);
    held.connect({asio::ip::address_v4::loopback(), map.manager.BoundPort()});
    map.Until([&] { return map.manager.GetMetrics().pendingGatewayHandshakes == 1; });
    CHECK(map.connects == 0);
    {
        TlsPeer excess(fixtures.Tls(3), map.manager.BoundPort());
        CHECK(!excess.Handshake());
        CHECK(map.manager.GetMetrics().pendingGatewayHandshakes == 1);
    }
    asio::error_code ignored;
    held.close(ignored);
    map.Until([&] { return map.manager.GetMetrics().pendingGatewayHandshakes == 0; });
    {
        TlsPeer healthy(fixtures.Tls(3), map.manager.BoundPort());
        CHECK(healthy.Handshake() && Open(healthy, Request()));
        map.Until([&] { return map.connects == 1; });
        CHECK(map.manager.GetMetrics().pendingGatewayHandshakes == 0);
        healthy.Close();
        map.Until([&] { return map.disconnects == 1; });
    }
    Tcp::socket expiring(io);
    expiring.connect({asio::ip::address_v4::loopback(), map.manager.BoundPort()});
    map.Until([&] { return map.manager.GetMetrics().pendingGatewayHandshakes == 1; });
    map.Until([&] { return map.manager.GetMetrics().pendingGatewayHandshakes == 0; });
    CHECK(map.connects == 1 && map.received == 0);
    Tcp::socket pending(io);
    pending.connect({asio::ip::address_v4::loopback(), map.manager.BoundPort()});
    map.Until([&] { return map.manager.GetMetrics().pendingGatewayHandshakes == 1; });
    const auto start = Clock::now();
    map.manager.Shutdown();
    CHECK(Clock::now() - start < std::chrono::seconds(2));
    CHECK(map.manager.GetMetrics().pendingGatewayHandshakes == 0);
    CHECK(map.connects == 1 && map.disconnects == 1);
}
} // namespace

int main()
{
    try {
#ifndef _WIN32
        std::signal(SIGPIPE, SIG_IGN);
#endif
        Fixtures fixtures;
        ValidAndBufferedPlayerBytes(fixtures);
        ImmutableIngressAssurance(fixtures);
        RawIngressIsPlaintext();
        RefusedBindings(fixtures);
        CertificateAndPlaintextRefusal(fixtures);
        AuthorityAdmissionAndInvalidation(fixtures);
        PartialPrefaceDeadlineAndStop(fixtures);
        QueuedPlayerEventsLoseAuthority(fixtures);
        HandshakeQuotaAndRecovery(fixtures);
        std::printf("gateway_ingress_tests: %u checks passed (real Map TLS ingress; snapshot authority fixture)\n", checks);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "gateway_ingress_tests: %s\n", error.what());
        return 1;
    }
}
