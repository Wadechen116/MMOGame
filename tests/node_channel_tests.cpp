#ifndef ASIO_STANDALONE
#define ASIO_STANDALONE
#endif
#include <asio.hpp>
#include <asio/ssl.hpp>
#include <openssl/ec.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/x509v3.h>
#include "NodeChannel.h"

#include <array>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <future>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

using namespace mmo::services;
using Tcp = asio::ip::tcp;
using Clock = std::chrono::steady_clock;
#define CHECK(condition) do { if (!(condition)) throw std::runtime_error( \
    std::string("line ") + std::to_string(__LINE__) + ": " #condition); } while (false)

namespace {
using Key = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using Cert = std::unique_ptr<X509, decltype(&X509_free)>;
using Bio = std::unique_ptr<BIO, decltype(&BIO_free)>;
struct Credentials { std::string cert, key; };
struct Authority
{
    Key key{nullptr, EVP_PKEY_free};
    Cert cert{nullptr, X509_free};
    std::string file;
};

Key MakeKey()
{
    std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> context(EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr), EVP_PKEY_CTX_free);
    CHECK(context && EVP_PKEY_keygen_init(context.get()) == 1);
    CHECK(EVP_PKEY_CTX_set_ec_paramgen_curve_nid(context.get(), NID_X9_62_prime256v1) == 1);
    EVP_PKEY* raw = nullptr;
    CHECK(EVP_PKEY_keygen(context.get(), &raw) == 1);
    return Key(raw, EVP_PKEY_free);
}

void Extension(X509* certificate, X509* issuer, int id, const char* text)
{
    X509V3_CTX context{};
    X509V3_set_ctx(&context, issuer, certificate, nullptr, nullptr, 0);
    std::unique_ptr<X509_EXTENSION, decltype(&X509_EXTENSION_free)> extension(
        X509V3_EXT_conf_nid(nullptr, &context, id, text), X509_EXTENSION_free);
    CHECK(extension && X509_add_ext(certificate, extension.get(), -1) == 1);
}

Cert MakeCertificate(EVP_PKEY* key, const std::string& cn, const std::string& san, const Authority* issuer)
{
    static long serial = 1;
    Cert cert(X509_new(), X509_free);
    CHECK(cert && X509_set_version(cert.get(), 2) == 1);
    CHECK(ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), serial++) == 1);
    CHECK(X509_gmtime_adj(X509_getm_notBefore(cert.get()), -60) != nullptr);
    CHECK(X509_gmtime_adj(X509_getm_notAfter(cert.get()), 86400) != nullptr);
    CHECK(X509_set_pubkey(cert.get(), key) == 1);
    X509_NAME* name = X509_get_subject_name(cert.get());
    CHECK(X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
        reinterpret_cast<const unsigned char*>(cn.c_str()), -1, -1, 0) == 1);
    CHECK(X509_set_issuer_name(cert.get(), issuer ? X509_get_subject_name(issuer->cert.get()) : name) == 1);
    Extension(cert.get(), issuer ? issuer->cert.get() : cert.get(), NID_basic_constraints,
        issuer ? "critical,CA:FALSE" : "critical,CA:TRUE");
    Extension(cert.get(), issuer ? issuer->cert.get() : cert.get(), NID_key_usage,
        issuer ? "critical,digitalSignature" : "critical,keyCertSign,cRLSign");
    if (issuer)
    {
        Extension(cert.get(), issuer->cert.get(), NID_ext_key_usage, "serverAuth,clientAuth");
        if (!san.empty()) Extension(cert.get(), issuer->cert.get(), NID_subject_alt_name, san.c_str());
    }
    CHECK(X509_sign(cert.get(), issuer ? issuer->key.get() : key, EVP_sha256()) > 0);
    return cert;
}

void WriteCertificate(const std::filesystem::path& path, X509* certificate)
{
    Bio out(BIO_new_file(path.string().c_str(), "w"), BIO_free);
    CHECK(out && PEM_write_bio_X509(out.get(), certificate) == 1);
}

void WriteKey(const std::filesystem::path& path, EVP_PKEY* key, bool encrypted = false)
{
    Bio out(BIO_new_file(path.string().c_str(), "w"), BIO_free);
    const std::string password = "temporary-fixture-password";
    CHECK(out && PEM_write_bio_PrivateKey(out.get(), key, encrypted ? EVP_aes_256_cbc() : nullptr,
        encrypted ? reinterpret_cast<const unsigned char*>(password.data()) : nullptr,
        encrypted ? static_cast<int>(password.size()) : 0, nullptr, nullptr) == 1);
}

class Fixtures
{
public:
    Fixtures()
    {
        std::array<unsigned char, 12> random{};
        CHECK(RAND_bytes(random.data(), static_cast<int>(random.size())) == 1);
        std::string suffix;
        constexpr char Hex[] = "0123456789abcdef";
        for (const auto byte : random) { suffix += Hex[byte >> 4]; suffix += Hex[byte & 15]; }
        directory = std::filesystem::temp_directory_path() / ("mmogame_node_tls_" + suffix);
        CHECK(std::filesystem::create_directory(directory));
        trusted = Root("trusted_root");
        alien = Root("alien_root");
        node1 = Leaf("node1", "node1.mmo.internal", "DNS:node1.mmo.internal", trusted);
        node2 = Leaf("node2", "node2.mmo.internal", "DNS:node2.mmo.internal", trusted);
        node3 = Leaf("node3", "node3.mmo.internal", "DNS:node3.mmo.internal", trusted);
        alien1 = Leaf("alien1", "node1.mmo.internal", "DNS:node1.mmo.internal", alien);
        alien2 = Leaf("alien2", "node2.mmo.internal", "DNS:node2.mmo.internal", alien);
        cn1 = Leaf("cn1", "node1.mmo.internal", "", trusted);
        cn2 = Leaf("cn2", "node2.mmo.internal", "", trusted);
        wildcard2 = Leaf("wildcard2", "node2.mmo.internal", "DNS:*.mmo.internal", trusted);
        ambiguous23 = Leaf("ambiguous23", "node2.mmo.internal", "DNS:node2.mmo.internal,DNS:node3.mmo.internal", trusted);
        auto key = MakeKey();
        auto cert = MakeCertificate(key.get(), "node1.mmo.internal", "DNS:node1.mmo.internal", &trusted);
        encrypted1.cert = (directory / "encrypted1.crt").string();
        encrypted1.key = (directory / "encrypted1.key").string();
        WriteCertificate(encrypted1.cert, cert.get());
        WriteKey(encrypted1.key, key.get(), true);
    }
    ~Fixtures() { std::error_code ignored; std::filesystem::remove_all(directory, ignored); }
    Authority Root(const std::string& name)
    {
        Authority authority;
        authority.key = MakeKey();
        authority.cert = MakeCertificate(authority.key.get(), name, "", nullptr);
        authority.file = (directory / (name + ".crt")).string();
        WriteCertificate(authority.file, authority.cert.get());
        return authority;
    }
    Credentials Leaf(const std::string& file, const std::string& cn, const std::string& san, const Authority& ca)
    {
        auto key = MakeKey();
        auto cert = MakeCertificate(key.get(), cn, san, &ca);
        Credentials files{(directory / (file + ".crt")).string(), (directory / (file + ".key")).string()};
        WriteCertificate(files.cert, cert.get());
        WriteKey(files.key, key.get());
        return files;
    }
    NodeTlsConfig Config(uint64_t node, uint64_t expected, const Credentials& credentials, uint32_t timeout = 1500) const
    {
        return {node, node * 100, expected, trusted.file, credentials.cert, credentials.key, timeout};
    }
    std::filesystem::path directory;
    Authority trusted, alien;
    Credentials node1, node2, node3, alien1, alien2, cn1, cn2, wildcard2, ambiguous23, encrypted1;
};

Frame Message(uint64_t source, uint64_t boot)
{
    return {42, UINT64_C(0x8123456789abcdef), 1, source, boot, {0, 0x7f, 0x80, 0xff}};
}

std::shared_ptr<asio::ssl::context> RawContext(const Fixtures& fixtures, const Credentials& credentials, bool legacy = false)
{
    auto context = std::make_shared<asio::ssl::context>(asio::ssl::context::tls);
    CHECK(SSL_CTX_set_min_proto_version(context->native_handle(), legacy ? TLS1_1_VERSION : TLS1_2_VERSION) == 1);
    if (legacy)
    {
        CHECK(SSL_CTX_set_max_proto_version(context->native_handle(), TLS1_1_VERSION) == 1);
        SSL_CTX_set_security_level(context->native_handle(), 0); // test fixture only: allow attempting the prohibited protocol
    }
    context->load_verify_file(fixtures.trusted.file);
    context->set_verify_mode(asio::ssl::verify_peer);
    if (!credentials.cert.empty())
    {
        context->use_certificate_chain_file(credentials.cert);
        context->use_private_key_file(credentials.key, asio::ssl::context::pem);
    }
    return context;
}

// Deliberately bypasses NodeChannel's outbound identity checks to test the
// receiver against a credentialed but dishonest peer. Never a production API.
class RawClient
{
public:
    RawClient(const Fixtures& fixtures, const Credentials& credentials, uint16_t port, bool legacy = false)
        : context(RawContext(fixtures, credentials, legacy)), stream(io, *context)
    {
        SSL_set_hostflags(stream.native_handle(), X509_CHECK_FLAG_NO_WILDCARDS | X509_CHECK_FLAG_NEVER_CHECK_SUBJECT);
        CHECK(SSL_set1_host(stream.native_handle(), "node1.mmo.internal") == 1);
        stream.next_layer().connect(Tcp::endpoint(asio::ip::address_v4::loopback(), port));
        stream.handshake(asio::ssl::stream_base::client, handshakeError);
    }
    bool Write(const std::vector<uint8_t>& bytes)
    {
        asio::error_code error;
        asio::write(stream, asio::buffer(bytes), error);
        return !error;
    }
    asio::io_context io;
    std::shared_ptr<asio::ssl::context> context;
    asio::ssl::stream<Tcp::socket> stream;
    asio::error_code handshakeError;
};

void TestAuthenticatedRoundtrip(Fixtures& fixtures)
{
    NodeListener listener(fixtures.Config(1, 2, fixtures.node1));
    CHECK(listener.Listen());
    const uint16_t port = listener.BoundPort();
    CHECK(port != 0);
    auto server = std::async(std::launch::async, [&] {
        auto peer = listener.Accept();
        CHECK(peer && peer->IsOpen());
        CHECK(peer->PeerNode() == 2 && peer->PeerBoot() == 0);
        Frame request;
        CHECK(peer->ReceiveFrame(request));
        CHECK(request.sourceNode == 2 && request.sourceBoot == 200 && peer->PeerBoot() == 200);
        CHECK(request.payload.size() == ServiceMaxFrameBytes - ServiceHeaderBytes);
        for (size_t i = 0; i < request.payload.size(); ++i) CHECK(request.payload[i] == static_cast<uint8_t>(i % 251));
        CHECK(peer->SendFrame(Message(1, 100)));
        peer->Close(); peer->Close();
    });
    std::string error;
    auto client = NodeChannel::Connect(fixtures.Config(2, 1, fixtures.node2), "127.0.0.1", port, &error);
    CHECK(client && error.empty());
    CHECK(client->PeerNode() == 1 && client->PeerBoot() == 0);
    auto large = Message(2, 200);
    large.payload.resize(ServiceMaxFrameBytes - ServiceHeaderBytes);
    for (size_t i = 0; i < large.payload.size(); ++i) large.payload[i] = static_cast<uint8_t>(i % 251);
    CHECK(client->SendFrame(large));
    Frame reply;
    CHECK(client->ReceiveFrame(reply));
    CHECK(reply.sourceNode == 1 && reply.sourceBoot == 100 && client->PeerBoot() == 100);
    CHECK(reply.payload == Message(1, 100).payload);
    client->Close(); client->Close();
    CHECK(!client->IsOpen());
    server.get();
    listener.Close(); listener.Close();
    std::puts("PASS node channel mutual TLS, numeric-IP/exact-DNS identity and maximum service frame roundtrip");
}

void TestRejectedPeerCertificates(Fixtures& fixtures)
{
    const std::array<Credentials, 5> rejected{{{}, fixtures.alien2, fixtures.node3, fixtures.cn2, fixtures.wildcard2}};
    for (const auto& credential : rejected)
    {
        NodeListener listener(fixtures.Config(1, 2, fixtures.node1));
        CHECK(listener.Listen());
        const auto port = listener.BoundPort();
        auto server = std::async(std::launch::async, [&] { return listener.Accept(); });
        RawClient client(fixtures, credential, port);
        CHECK(!server.get());
        CHECK(listener.Error() == ChannelError::Tls);
    }
    // An old-protocol client is rejected even with a valid trusted node cert.
    NodeListener listener(fixtures.Config(1, 2, fixtures.node1));
    CHECK(listener.Listen());
    const auto port = listener.BoundPort();
    auto server = std::async(std::launch::async, [&] { return listener.Accept(); });
    RawClient legacy(fixtures, fixtures.node2, port, true);
    CHECK(legacy.handshakeError && !server.get());
    CHECK(listener.Error() == ChannelError::Tls);
    std::puts("PASS node channel rejects anonymous, foreign CA, wrong SAN, CN-only, wildcard and TLS 1.1 peers");
}

void TestRejectedServerCertificates(Fixtures& fixtures)
{
    for (int mode = 0; mode < 2; ++mode)
    {
        const auto credentials = mode == 0 ? fixtures.node3 : fixtures.alien1;
        NodeListener listener(fixtures.Config(mode == 0 ? 3 : 1, 2, credentials));
        CHECK(listener.Listen());
        const auto port = listener.BoundPort();
        auto server = std::async(std::launch::async, [&] { return listener.Accept(); });
        CHECK(!NodeChannel::Connect(fixtures.Config(2, 1, fixtures.node2), "127.0.0.1", port));
        CHECK(!server.get());
    }
    // Raw server with CN-only cert confirms CLIENT verification has no CN
    // fallback, independently of the production listener's local-config check.
    asio::io_context io;
    auto context = RawContext(fixtures, fixtures.cn1);
    context->set_verify_mode(asio::ssl::verify_peer | asio::ssl::verify_fail_if_no_peer_cert);
    Tcp::acceptor acceptor(io, Tcp::endpoint(asio::ip::address_v4::loopback(), 0));
    const uint16_t port = acceptor.local_endpoint().port();
    auto rawServer = std::async(std::launch::async, [&] {
        asio::ssl::stream<Tcp::socket> stream(io, *context);
        asio::steady_timer timer(io, std::chrono::seconds(3));
        asio::error_code result;
        timer.async_wait([&](const asio::error_code& error) {
            if (!error)
            {
                asio::error_code ignored;
                acceptor.cancel(ignored);
                stream.next_layer().close(ignored);
            }
        });
        acceptor.async_accept(stream.next_layer(), [&](const asio::error_code& error) {
            if (error) { result = error; timer.cancel(); return; }
            stream.async_handshake(asio::ssl::stream_base::server, [&](const asio::error_code& handshake) {
                result = handshake;
                timer.cancel();
            });
        });
        io.run();
        return bool(result);
    });
    CHECK(!NodeChannel::Connect(fixtures.Config(2, 1, fixtures.node2), "127.0.0.1", port));
    CHECK(rawServer.get());
    std::puts("PASS node client rejects untrusted/wrong-SAN/CN-only server certificates");
}

void TestSourceAndBootBinding(Fixtures& fixtures)
{
    for (int mode = 0; mode < 3; ++mode)
    {
        NodeListener listener(fixtures.Config(1, 2, fixtures.node1));
        CHECK(listener.Listen());
        const auto port = listener.BoundPort();
        auto server = std::async(std::launch::async, [&] {
            auto peer = listener.Accept();
            CHECK(peer);
            Frame frame;
            if (mode == 1)
            {
                CHECK(peer->ReceiveFrame(frame) && peer->PeerBoot() == 200);
                CHECK(frame.sourceNode == 2 && frame.sourceBoot == 200);
            }
            CHECK(!peer->ReceiveFrame(frame) && !peer->IsOpen());
            CHECK(peer->Error() == (mode == 2 ? ChannelError::InvalidFrame : ChannelError::PeerIdentity));
        });
        RawClient client(fixtures, fixtures.node2, port);
        CHECK(!client.handshakeError);
        auto bytes = EncodeFrame(Message(mode == 0 ? 3 : 2, mode == 1 ? 200 : 201));
        if (mode == 1)
        {
            const auto changed = EncodeFrame(Message(2, 201));
            bytes.insert(bytes.end(), changed.begin(), changed.end());
        }
        if (mode == 2)
        {
            bytes.resize(ServiceHeaderBytes);
            bytes[8] = 0xff; bytes[9] = 0xff; bytes[10] = 0xff; bytes[11] = 0xff;
        }
        CHECK(client.Write(bytes));
        server.get();
    }
    // Sender independently refuses incorrect local node/boot declarations.
    for (int mode = 0; mode < 2; ++mode)
    {
        NodeListener listener(fixtures.Config(1, 2, fixtures.node1));
        CHECK(listener.Listen());
        const auto port = listener.BoundPort();
        std::promise<bool> accepted;
        auto acceptedReply = accepted.get_future();
        auto server = std::async(std::launch::async, [&] {
            auto peer = listener.Accept();
            accepted.set_value(bool(peer));
            CHECK(peer);
            Frame frame;
            CHECK(!peer->ReceiveFrame(frame));
        });
        auto client = NodeChannel::Connect(fixtures.Config(2, 1, fixtures.node2), "127.0.0.1", port);
        CHECK(client && acceptedReply.get()); // ensure server TLS completion precedes the abortive local rejection
        CHECK(!client->SendFrame(Message(mode == 0 ? 3 : 2, mode == 1 ? 201 : 200)));
        CHECK(client->Error() == ChannelError::PeerIdentity && !client->IsOpen());
        server.get();
    }
    std::puts("PASS node channel binds certificate node to frame source, pins boot, rejects malformed frames and checks sender identity");
}

void TestAbsoluteDeadlinesAndConfig(Fixtures& fixtures)
{
    NodeListener listener(fixtures.Config(1, 2, fixtures.node1, 200));
    CHECK(listener.Listen());
    auto start = Clock::now();
    CHECK(!listener.Accept() && listener.Error() == ChannelError::Timeout);
    CHECK(Clock::now() - start < std::chrono::seconds(2));
    // The timed-out accept was cancelled and drained without destroying the listener.
    const auto port = listener.BoundPort();
    CHECK(port != 0);
    auto stalledHandshake = std::async(std::launch::async, [&] { return listener.Accept(); });
    asio::io_context io;
    Tcp::socket plain(io);
    plain.connect(Tcp::endpoint(asio::ip::address_v4::loopback(), port));
    CHECK(!stalledHandshake.get() && listener.Error() == ChannelError::Timeout);
    plain.close();

    auto server = std::async(std::launch::async, [&] {
        auto peer = listener.Accept();
        CHECK(peer);
        Frame request;
        const auto began = Clock::now();
        CHECK(!peer->ReceiveFrame(request));
        CHECK(peer->Error() == ChannelError::Timeout && !peer->IsOpen());
        CHECK(Clock::now() - began >= std::chrono::milliseconds(100));
        CHECK(Clock::now() - began < std::chrono::seconds(2));
    });
    RawClient client(fixtures, fixtures.node2, port);
    CHECK(!client.handshakeError);
    auto bytes = EncodeFrame(Message(2, 200));
    // Advertise a longer valid body, then trickle just one byte every 50 ms.
    const uint32_t length = static_cast<uint32_t>(ServiceHeaderBytes + 100);
    for (size_t i = 0; i < 4; ++i) bytes[8 + i] = static_cast<uint8_t>(length >> (i * 8));
    bytes.resize(ServiceHeaderBytes);
    CHECK(client.Write(bytes));
    for (int i = 0; i < 8; ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if (!client.Write({0})) break;
    }
    server.get();

    auto invalid = fixtures.Config(1, 2, fixtures.node1);
    invalid.expectedPeerNode = 0;
    NodeListener noIdentity(invalid);
    CHECK(!noIdentity.Listen() && noIdentity.Error() == ChannelError::InvalidConfig);
    // Loading encrypted PEM must fail immediately instead of prompting on stdin
    // outside the IO deadline. This fixture never invokes openssl.exe.
    NodeListener encrypted(fixtures.Config(1, 2, fixtures.encrypted1));
    start = Clock::now();
    CHECK(!encrypted.Listen() && encrypted.Error() == ChannelError::InvalidConfig);
    CHECK(Clock::now() - start < std::chrono::seconds(2));
    std::puts("PASS node channel absolute frame/handshake/accept deadlines, retry and noninteractive credential failures");
}

void TestAllowlistedRoundtrip(Fixtures& fixtures)
{
    auto config = fixtures.Config(1, 2, fixtures.node1);
    config.expectedPeerNode = 0;
    NodeListener listener(config, {3, 2}); // order does not select the certificate identity
    CHECK(listener.Listen());
    const auto port = listener.BoundPort();
    auto server = std::async(std::launch::async, [&] {
        for (const uint64_t expected : {uint64_t{2}, uint64_t{3}})
        {
            auto peer = listener.Accept();
            CHECK(peer && peer->PeerNode() == expected && peer->PeerBoot() == 0);
            Frame request;
            CHECK(peer->ReceiveFrame(request));
            CHECK(request.sourceNode == expected && request.sourceBoot == expected * 100);
            CHECK(peer->PeerNode() == expected && peer->PeerBoot() == expected * 100);
            CHECK(peer->SendFrame(Message(1, 100)));
        }
    });
    for (const uint64_t node : {uint64_t{2}, uint64_t{3}})
    {
        const auto& credential = node == 2 ? fixtures.node2 : fixtures.node3;
        auto client = NodeChannel::Connect(fixtures.Config(node, 1, credential), "127.0.0.1", port);
        CHECK(client && client->PeerNode() == 1 && client->PeerBoot() == 0);
        CHECK(client->SendFrame(Message(node, node * 100)));
        Frame reply;
        CHECK(client->ReceiveFrame(reply));
        CHECK(reply.sourceNode == 1 && client->PeerNode() == 1 && client->PeerBoot() == 100);
        client->Close();
    }
    server.get();
    std::puts("PASS allowlisted listener selects certificate node before first frame for multiple trusted peers");
}

void TestAllowlistedCertificateRejection(Fixtures& fixtures)
{
    const std::array<Credentials, 6> rejected{{{}, fixtures.alien2, fixtures.node3,
        fixtures.cn2, fixtures.wildcard2, fixtures.ambiguous23}};
    for (size_t index = 0; index < rejected.size(); ++index)
    {
        auto config = fixtures.Config(1, 2, fixtures.node1);
        config.expectedPeerNode = 0;
        const std::vector<uint64_t> allowed = index == rejected.size() - 1
            ? std::vector<uint64_t>{3, 2} : std::vector<uint64_t>{2, 4};
        NodeListener listener(config, allowed);
        CHECK(listener.Listen());
        const auto port = listener.BoundPort();
        auto server = std::async(std::launch::async, [&] { return listener.Accept(); });
        RawClient client(fixtures, rejected[index], port);
        // Exact-SAN selection happens after a successful CA handshake in the
        // dynamic mode; a client handshake may finish before this rejection.
        CHECK(!server.get());
        CHECK(listener.Error() == ChannelError::Tls);
    }
    std::puts("PASS allowlisted listener rejects anonymous/foreign/CN-only/wildcard/unlisted/ambiguous-SAN peers");
}

void TestAllowlistedSourceAndBootBinding(Fixtures& fixtures)
{
    for (unsigned mode = 0; mode < 3; ++mode)
    {
        auto config = fixtures.Config(1, 2, fixtures.node1);
        config.expectedPeerNode = 0;
        NodeListener listener(config, {2, 3});
        CHECK(listener.Listen());
        const auto port = listener.BoundPort();
        auto server = std::async(std::launch::async, [&] {
            auto peer = listener.Accept();
            CHECK(peer && peer->PeerNode() == 2 && peer->PeerBoot() == 0);
            Frame frame = Message(99, 999);
            if (mode != 0)
            {
                CHECK(peer->ReceiveFrame(frame));
                CHECK(frame.sourceNode == 2 && peer->PeerBoot() == 200);
                frame = Message(99, 999);
            }
            CHECK(!peer->ReceiveFrame(frame) && peer->Error() == ChannelError::PeerIdentity && !peer->IsOpen());
            CHECK(frame.sourceNode == 99 && frame.sourceBoot == 999); // failed read does not publish forged metadata
            CHECK(peer->PeerNode() == 2 && peer->PeerBoot() == (mode == 0 ? 0u : 200u));
        });
        RawClient client(fixtures, fixtures.node2, port);
        CHECK(!client.handshakeError);
        auto bytes = EncodeFrame(Message(mode == 0 ? 3 : 2, 200));
        if (mode != 0)
        {
            const auto forged = EncodeFrame(Message(mode == 1 ? 3 : 2, mode == 1 ? 200 : 201));
            bytes.insert(bytes.end(), forged.begin(), forged.end());
        }
        CHECK(client.Write(bytes));
        server.get();
    }
    std::puts("PASS allowlisted certificate node cannot spoof another allowed source or change its pinned boot");
}

void TestAllowlistedBoundsAndDeadlines(Fixtures& fixtures)
{
    std::vector<std::vector<uint64_t>> invalid{{}, {0}, {2, 0}, {2, 2}, {2, 3, 2}};
    std::vector<uint64_t> oversized;
    for (size_t i = 0; i <= NodeMaxAllowedPeers; ++i) oversized.push_back(static_cast<uint64_t>(i) + 1);
    invalid.push_back(oversized);
    for (const auto& allowed : invalid)
    {
        auto config = fixtures.Config(1, 2, fixtures.node1);
        config.expectedPeerNode = 0;
        NodeListener listener(config, allowed);
        CHECK(!listener.Listen() && listener.Error() == ChannelError::InvalidConfig && listener.BoundPort() == 0);
    }
    NodeListener mixed(fixtures.Config(1, 2, fixtures.node1), {2, 3});
    CHECK(!mixed.Listen() && mixed.Error() == ChannelError::InvalidConfig);

    auto config = fixtures.Config(1, 2, fixtures.node1);
    config.expectedPeerNode = 0;
    oversized.pop_back();
    NodeListener maximum(config, oversized);
    CHECK(maximum.Listen() && maximum.BoundPort() != 0);
    maximum.Close();
    auto clientConfig = fixtures.Config(2, 1, fixtures.node2);
    clientConfig.expectedPeerNode = 0;
    std::string error;
    CHECK(!NodeChannel::Connect(clientConfig, "127.0.0.1", 1, &error) && !error.empty());

    config.timeoutMs = 200;
    NodeListener listener(config, {2, 3});
    CHECK(listener.Listen());
    const auto port = listener.BoundPort();
    const auto start = Clock::now();
    CHECK(!listener.Accept() && listener.Error() == ChannelError::Timeout);
    CHECK(Clock::now() - start < std::chrono::seconds(2) && listener.BoundPort() == port);

    auto stalled = std::async(std::launch::async, [&] { return listener.Accept(); });
    asio::io_context io;
    Tcp::socket plain(io);
    plain.connect(Tcp::endpoint(asio::ip::address_v4::loopback(), port));
    CHECK(!stalled.get() && listener.Error() == ChannelError::Timeout);
    plain.close();

    auto server = std::async(std::launch::async, [&] {
        auto peer = listener.Accept();
        CHECK(peer && peer->PeerNode() == 2 && peer->PeerBoot() == 0);
        Frame frame;
        const auto began = Clock::now();
        CHECK(!peer->ReceiveFrame(frame) && peer->Error() == ChannelError::Timeout && !peer->IsOpen());
        CHECK(Clock::now() - began >= std::chrono::milliseconds(100));
        CHECK(Clock::now() - began < std::chrono::seconds(2));
    });
    RawClient client(fixtures, fixtures.node2, port);
    CHECK(!client.handshakeError);
    auto header = EncodeFrame(Message(2, 200));
    const uint32_t length = static_cast<uint32_t>(ServiceHeaderBytes + 100);
    for (size_t i = 0; i < 4; ++i) header[8 + i] = static_cast<uint8_t>(length >> (i * 8));
    header.resize(ServiceHeaderBytes);
    CHECK(client.Write(header));
    for (unsigned i = 0; i < 8; ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if (!client.Write({0})) break;
    }
    server.get();
    std::puts("PASS allowlist config bounds, single-server client policy and absolute accept/handshake/frame deadlines");
}

void TestOperationTimeoutSetter(Fixtures& fixtures)
{
    NodeListener listener(fixtures.Config(1, 2, fixtures.node1));
    CHECK(listener.Listen());
    const auto port = listener.BoundPort();
    auto server = std::async(std::launch::async, [&] {
        auto peer = listener.Accept();
        CHECK(peer && peer->PeerNode() == 2 && peer->PeerBoot() == 0);
        CHECK(!peer->SetOperationTimeout(0) && !peer->SetOperationTimeout(60001));
        CHECK(peer->IsOpen() && peer->Error() == ChannelError::None && peer->PeerBoot() == 0);
        CHECK(peer->SetOperationTimeout(60000) && peer->SetOperationTimeout(1000));
        Frame request;
        CHECK(peer->ReceiveFrame(request) && request.sourceNode == 2 && request.sourceBoot == 200);
        CHECK(peer->PeerNode() == 2 && peer->PeerBoot() == 200);
        CHECK(peer->SetOperationTimeout(500));
        CHECK(peer->SendFrame(Message(1, 100)));
        CHECK(peer->SetOperationTimeout(700));
        CHECK(peer->ReceiveFrame(request) && request.sourceNode == 2 && request.sourceBoot == 200);
        CHECK(peer->PeerNode() == 2 && peer->PeerBoot() == 200 && peer->Error() == ChannelError::None);
        CHECK(peer->SetOperationTimeout(1500));
        CHECK(peer->SendFrame(Message(1, 100)));

        CHECK(peer->SetOperationTimeout(80));
        CHECK(!peer->SetOperationTimeout(0) && !peer->SetOperationTimeout(60001));
        CHECK(peer->IsOpen() && peer->Error() == ChannelError::None && peer->PeerNode() == 2 && peer->PeerBoot() == 200);
        const auto began = Clock::now();
        CHECK(!peer->ReceiveFrame(request) && peer->Error() == ChannelError::Timeout && !peer->IsOpen());
        CHECK(Clock::now() - began >= std::chrono::milliseconds(40));
        CHECK(Clock::now() - began < std::chrono::seconds(2));
        CHECK(!peer->SetOperationTimeout(50));
        CHECK(peer->Error() == ChannelError::Timeout && peer->PeerNode() == 2 && peer->PeerBoot() == 200);
    });
    auto client = NodeChannel::Connect(fixtures.Config(2, 1, fixtures.node2), "127.0.0.1", port);
    CHECK(client && client->PeerNode() == 1 && client->PeerBoot() == 0);
    CHECK(!client->SetOperationTimeout(0) && !client->SetOperationTimeout(60001));
    CHECK(client->SetOperationTimeout(60000) && client->SetOperationTimeout(1500));
    CHECK(client->SendFrame(Message(2, 200)));
    Frame reply;
    CHECK(client->ReceiveFrame(reply) && client->PeerNode() == 1 && client->PeerBoot() == 100);
    CHECK(client->SetOperationTimeout(900) && !client->SetOperationTimeout(60001));
    CHECK(client->Error() == ChannelError::None && client->PeerNode() == 1 && client->PeerBoot() == 100);
    CHECK(client->SendFrame(Message(2, 200)));
    CHECK(client->ReceiveFrame(reply) && reply.sourceNode == 1 && reply.sourceBoot == 100);
    CHECK(client->SetOperationTimeout(1500));
    CHECK(!client->ReceiveFrame(reply) && !client->IsOpen());
    const auto finalError = client->Error();
    CHECK(!client->SetOperationTimeout(50) && client->Error() == finalError);
    CHECK(client->PeerNode() == 1 && client->PeerBoot() == 100);
    server.get();
    std::puts("PASS owner-only operation timeout changes, bounds, state preservation and lowered real receive deadline");
}
} // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try
    {
        Fixtures fixtures;
        TestAuthenticatedRoundtrip(fixtures);
        TestRejectedPeerCertificates(fixtures);
        TestRejectedServerCertificates(fixtures);
        TestSourceAndBootBinding(fixtures);
        TestAbsoluteDeadlinesAndConfig(fixtures);
        TestAllowlistedRoundtrip(fixtures);
        TestAllowlistedCertificateRejection(fixtures);
        TestAllowlistedSourceAndBootBinding(fixtures);
        TestAllowlistedBoundsAndDeadlines(fixtures);
        TestOperationTimeoutSetter(fixtures);
    }
    catch (const std::exception& error)
    {
        std::printf("FAIL node_channel_tests: %s\n", error.what());
        const auto tls = ERR_get_error();
        if (tls) std::printf("OpenSSL: %s\n", ERR_error_string(tls, nullptr));
        return 1;
    }
    std::puts("node_channel_tests: all authenticated loopback prototype checks passed");
    return 0;
}
