#ifndef ASIO_STANDALONE
#define ASIO_STANDALONE
#endif
#include <asio.hpp>
#include <asio/ssl.hpp>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include "NodeChannel.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <functional>
#include <optional>
#include <stdexcept>
#include <utility>

namespace mmo::services {
namespace {
using Tcp = asio::ip::tcp;
using TlsStream = asio::ssl::stream<Tcp::socket>;
using Completion = std::function<void(const asio::error_code&)>;
constexpr unsigned int HostFlags = X509_CHECK_FLAG_NO_WILDCARDS | X509_CHECK_FLAG_NEVER_CHECK_SUBJECT;

std::string NodeDns(uint64_t id) { return "node" + std::to_string(id) + ".mmo.internal"; }

std::shared_ptr<asio::ssl::context> MakeContext(const NodeTlsConfig& config, bool allowlistedServer = false)
{
    if (!config.localNode || !config.localBoot || (!config.expectedPeerNode && !allowlistedServer) ||
        (allowlistedServer && config.expectedPeerNode) || !config.timeoutMs ||
        config.caFile.empty() || config.certificateFile.empty() || config.privateKeyFile.empty())
        throw std::invalid_argument("node channel: nonzero IDs, timeout, CA and local credentials required");
    auto context = std::make_shared<asio::ssl::context>(asio::ssl::context::tls);
    if (SSL_CTX_set_min_proto_version(context->native_handle(), TLS1_2_VERSION) != 1)
        throw std::runtime_error("node channel: cannot enforce minimum TLS 1.2");
    context->set_options(asio::ssl::context::default_workarounds | asio::ssl::context::no_compression);
    context->set_verify_mode(asio::ssl::verify_peer | asio::ssl::verify_fail_if_no_peer_cert);
    context->load_verify_file(config.caFile); // explicit trust store; never enable system/default CA paths
    context->use_certificate_chain_file(config.certificateFile);
    // This prototype has no password-provider API. Never let OpenSSL invoke
    // its default interactive UI while loading an encrypted private key.
    context->set_password_callback([](size_t, asio::ssl::context::password_purpose) { return std::string{}; });
    context->use_private_key_file(config.privateKeyFile, asio::ssl::context::pem);
    if (SSL_CTX_check_private_key(context->native_handle()) != 1)
        throw std::invalid_argument("node channel: certificate and private key mismatch");
    const auto localName = NodeDns(config.localNode);
    if (X509_check_host(SSL_CTX_get0_certificate(context->native_handle()), localName.c_str(), localName.size(),
        HostFlags, nullptr) != 1)
        throw std::invalid_argument("node channel: local certificate lacks exact node DNS SAN");
    return context;
}

void ConfigurePeer(TlsStream& stream, const NodeTlsConfig& config)
{
    const auto name = NodeDns(config.expectedPeerNode); // validated nonzero; never an empty host disabling checks
    SSL_set_hostflags(stream.native_handle(), HostFlags);
    if (SSL_set1_host(stream.native_handle(), name.c_str()) != 1)
        throw std::runtime_error("node channel: cannot configure exact peer SAN verification");
}

struct OperationResult
{
    asio::error_code error;
    bool timedOut = false;
    std::string exception;
    bool Ok() const { return !error && !timedOut && exception.empty(); }
};

// All handlers capture this stack only while run() is active. On timeout or an
// initiation/handler exception, cancel the operation and DRAIN its completions
// before local timer/completion state can go out of scope.
OperationResult RunTimed(asio::io_context& io, uint32_t timeoutMs,
    const std::function<void()>& cancel, const std::function<void(Completion)>& start)
{
    io.restart();
    asio::steady_timer timer(io);
    OperationResult result;
    bool completed = false;
    timer.expires_after(std::chrono::milliseconds(timeoutMs));
    timer.async_wait([&](const asio::error_code& error) {
        if (!error && !completed)
        {
            result.timedOut = true;
            cancel();
        }
    });
    const Completion finish = [&](const asio::error_code& error) {
        if (completed) return;
        completed = true;
        result.error = error;
        timer.cancel();
    };
    try
    {
        start(finish);
        io.run();
    }
    catch (const std::exception& error)
    {
        cancel();
        timer.cancel();
        if (io.stopped()) io.restart();
        io.run();
        result.exception = error.what(); // allocate diagnostic text only after cancellation handlers drained
    }
    return result;
}

std::string Describe(const OperationResult& result)
{
    if (result.timedOut) return "node channel: operation deadline exceeded";
    if (!result.exception.empty()) return result.exception;
    return result.error.message();
}
} // namespace

struct NodeChannel::Impl
{
    Impl(NodeTlsConfig settings, std::shared_ptr<asio::ssl::context> tls, std::vector<uint64_t> allowedPeers = {})
        : config(std::move(settings)), context(std::move(tls)), stream(io, *context), allowedPeerNodes(std::move(allowedPeers))
    {
        // A bounded server allowlist uses post-chain exact-SAN selection below;
        // it never configures an empty hostname or trusts a frame to select it.
        if (allowedPeerNodes.empty()) ConfigurePeer(stream, config);
    }
    NodeTlsConfig config;
    asio::io_context io;
    std::shared_ptr<asio::ssl::context> context;
    TlsStream stream;
    std::vector<uint64_t> allowedPeerNodes;
    uint64_t peerNode = 0;
    uint64_t peerBoot = 0;
    ChannelError error = ChannelError::None;
    std::string message;

    void Abort()
    {
        asio::error_code ignored;
        stream.next_layer().cancel(ignored);
        stream.next_layer().shutdown(Tcp::socket::shutdown_both, ignored);
        stream.next_layer().close(ignored);
    }
    bool Fail(ChannelError code, std::string text)
    {
        error = code;
        message = std::move(text);
        Abort();
        return false;
    }
    bool Run(uint32_t timeout, const std::function<void(Completion)>& operation, ChannelError code)
    {
        const auto result = RunTimed(io, timeout, [&] { Abort(); }, operation);
        return result.Ok() || Fail(result.timedOut ? ChannelError::Timeout : code, Describe(result));
    }
    bool Handshake(asio::ssl::stream_base::handshake_type role)
    {
        if (!Run(config.timeoutMs, [&](Completion finish) { stream.async_handshake(role, std::move(finish)); }, ChannelError::Tls))
            return false;
        // Verify the final peer chain result even after the handshake callback;
        // verify_peer|required_cert + exact SAN parameters do the primary checks.
        if (SSL_get_verify_result(stream.native_handle()) != X509_V_OK)
            return Fail(ChannelError::Tls, "node channel: peer certificate verification failed");
        std::unique_ptr<X509, decltype(&X509_free)> peer(SSL_get1_peer_certificate(stream.native_handle()), X509_free);
        if (!peer) return Fail(ChannelError::Tls, "node channel: peer certificate required");
        uint64_t selected = 0;
        const auto match = [&](uint64_t node) {
            const auto name = NodeDns(node);
            return X509_check_host(peer.get(), name.c_str(), name.size(), HostFlags, nullptr);
        };
        if (allowedPeerNodes.empty())
        {
            if (match(config.expectedPeerNode) != 1)
                return Fail(ChannelError::Tls, "node channel: peer certificate lacks the exact expected DNS SAN");
            selected = config.expectedPeerNode;
        }
        else
        {
            for (const auto node : allowedPeerNodes)
            {
                const int matched = match(node);
                if (matched < 0) return Fail(ChannelError::Tls, "node channel: peer SAN validation failed");
                if (matched != 1) continue;
                if (selected) return Fail(ChannelError::Tls, "node channel: peer certificate matches multiple allowed node IDs");
                selected = node;
            }
            if (!selected) return Fail(ChannelError::Tls, "node channel: peer certificate has no allowed exact node DNS SAN");
        }
        peerNode = selected;
        return true;
    }
};

NodeChannel::NodeChannel(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
NodeChannel::~NodeChannel() { Close(); }

std::unique_ptr<NodeChannel> NodeChannel::Connect(const NodeTlsConfig& config,
    const std::string& numericAddress, uint16_t port, std::string* error)
{
    try
    {
        auto channel = std::unique_ptr<NodeChannel>(new NodeChannel(std::make_unique<Impl>(config, MakeContext(config))));
        const auto address = asio::ip::make_address(numericAddress); // numeric only; DNS SAN is a separate fixed identity
        if (!port) throw std::invalid_argument("node channel: nonzero destination port required");
        const auto name = NodeDns(config.expectedPeerNode);
        if (SSL_set_tlsext_host_name(channel->impl_->stream.native_handle(), name.c_str()) != 1)
            throw std::runtime_error("node channel: cannot set TLS server name");
        if (!channel->impl_->Run(config.timeoutMs, [&](Completion finish) {
            channel->impl_->stream.next_layer().async_connect(Tcp::endpoint(address, port), std::move(finish));
        }, ChannelError::Transport) || !channel->impl_->Handshake(asio::ssl::stream_base::client))
        {
            if (error) *error = channel->LastError();
            return {};
        }
        if (error) error->clear();
        return channel;
    }
    catch (const std::exception& exception)
    {
        if (error) *error = exception.what();
        return {};
    }
}

bool NodeChannel::SendFrame(const Frame& frame)
{
    if (!IsOpen()) return impl_->Fail(ChannelError::Closed, "node channel: closed");
    if (frame.sourceNode != impl_->config.localNode || frame.sourceBoot != impl_->config.localBoot)
        return impl_->Fail(ChannelError::PeerIdentity, "node channel: outbound frame source differs from local identity");
    try
    {
        const auto encoded = EncodeFrame(frame); // unique active outbound buffer, <= 1 MiB including header
        return impl_->Run(impl_->config.timeoutMs, [&](Completion finish) {
            asio::async_write(impl_->stream, asio::buffer(encoded),
                [finish = std::move(finish)](const asio::error_code& error, size_t) { finish(error); });
        }, ChannelError::Transport);
    }
    catch (const std::exception& exception)
    {
        return impl_->Fail(ChannelError::InvalidFrame, exception.what());
    }
}

bool NodeChannel::ReceiveFrame(Frame& frame)
{
    if (!IsOpen()) return impl_->Fail(ChannelError::Closed, "node channel: closed");
    FrameDecoder decoder;
    std::optional<Frame> output;
    std::array<uint8_t, ServiceHeaderBytes> header{};
    std::array<uint8_t, 4096> chunk{};
    bool badFrame = false;
    size_t remaining = 0;
    const FrameDecoder::Handler decoded = [&](Frame&& value) { output = std::move(value); return true; };
    const bool ok = impl_->Run(impl_->config.timeoutMs, [&](Completion finish) {
        // Keep readBody alive until the entire single-frame operation completes.
        auto readBody = std::make_shared<std::function<void()>>();
        const std::weak_ptr<std::function<void()>> weakBody = readBody;
        *readBody = [&, weakBody, finish] {
            const auto keepAlive = weakBody.lock();
            if (!keepAlive) return;
            const size_t count = (std::min)(remaining, chunk.size());
            asio::async_read(impl_->stream, asio::buffer(chunk.data(), count),
                [&, keepAlive, finish](const asio::error_code& error, size_t transferred) {
                    if (error) { finish(error); return; }
                    remaining -= transferred;
                    if (!decoder.Feed(chunk.data(), transferred, decoded))
                    {
                        badFrame = true;
                        finish(asio::error::invalid_argument);
                        return;
                    }
                    if (!remaining) finish({});
                    else (*keepAlive)();
                });
        };
        asio::async_read(impl_->stream, asio::buffer(header),
            [&, readBody, finish](const asio::error_code& error, size_t transferred) {
                if (error) { finish(error); return; }
                if (!decoder.Feed(header.data(), transferred, decoded))
                {
                    badFrame = true;
                    finish(asio::error::invalid_argument);
                    return;
                }
                remaining = service_frame_detail::ReadLe<uint32_t>(header.data(), 8) - ServiceHeaderBytes;
                if (!remaining) finish({});
                else (*readBody)();
            });
    }, ChannelError::Transport);
    if (!ok)
    {
        if (badFrame) return impl_->Fail(ChannelError::InvalidFrame, "node channel: invalid service frame header or body");
        return false;
    }
    if (!output) return impl_->Fail(ChannelError::InvalidFrame, "node channel: incomplete service frame");
    if (!impl_->peerNode || output->sourceNode != impl_->peerNode)
        return impl_->Fail(ChannelError::PeerIdentity, "node channel: frame source does not match authenticated peer");
    if (impl_->peerBoot && output->sourceBoot != impl_->peerBoot)
        return impl_->Fail(ChannelError::PeerIdentity, "node channel: peer boot changed within an authenticated connection");
    impl_->peerBoot = output->sourceBoot;
    frame = std::move(*output);
    return true;
}

bool NodeChannel::IsOpen() const { return impl_->stream.next_layer().is_open(); }
bool NodeChannel::SetOperationTimeout(uint32_t timeoutMs)
{
    if (!IsOpen() || !timeoutMs || timeoutMs > 60000) return false;
    impl_->config.timeoutMs = timeoutMs;
    return true;
}
uint64_t NodeChannel::PeerNode() const { return impl_->peerNode; }
uint64_t NodeChannel::PeerBoot() const { return impl_->peerBoot; }
ChannelError NodeChannel::Error() const { return impl_->error; }
const std::string& NodeChannel::LastError() const { return impl_->message; }
void NodeChannel::Close() { if (impl_) impl_->Abort(); }

struct NodeListener::Impl
{
    explicit Impl(NodeTlsConfig settings) : config(std::move(settings)), acceptor(io) {}
    Impl(NodeTlsConfig settings, std::vector<uint64_t> allowedPeers)
        : config(std::move(settings)), acceptor(io), allowlistedServer(true), allowedPeerNodes(std::move(allowedPeers)) {}
    NodeTlsConfig config;
    asio::io_context io;
    Tcp::acceptor acceptor;
    bool allowlistedServer = false;
    std::vector<uint64_t> allowedPeerNodes;
    std::shared_ptr<asio::ssl::context> context;
    ChannelError error = ChannelError::None;
    std::string message;
    bool Fail(ChannelError code, std::string text) { error = code; message = std::move(text); return false; }
};

NodeListener::NodeListener(NodeTlsConfig config) : impl_(std::make_unique<Impl>(std::move(config))) {}
NodeListener::NodeListener(NodeTlsConfig config, std::vector<uint64_t> allowedPeerNodes)
    : impl_(std::make_unique<Impl>(std::move(config), std::move(allowedPeerNodes))) {}
NodeListener::~NodeListener() { Close(); }

bool NodeListener::Listen(const std::string& numericAddress, uint16_t port)
{
    if (impl_->acceptor.is_open()) return impl_->Fail(ChannelError::InvalidConfig, "node listener: already open");
    try
    {
        if (impl_->allowlistedServer)
        {
            auto& peers = impl_->allowedPeerNodes;
            if (impl_->config.expectedPeerNode || peers.empty() || peers.size() > NodeMaxAllowedPeers)
                throw std::invalid_argument("node listener: explicit allowlist requires expectedPeerNode=0 and 1..256 node IDs");
            std::sort(peers.begin(), peers.end());
            if (!peers.front() || std::adjacent_find(peers.begin(), peers.end()) != peers.end())
                throw std::invalid_argument("node listener: allowlisted node IDs must be nonzero and unique");
        }
        impl_->context = MakeContext(impl_->config, impl_->allowlistedServer);
        const auto address = asio::ip::make_address(numericAddress);
        impl_->acceptor.open(address.is_v4() ? Tcp::v4() : Tcp::v6());
#ifdef _WIN32
        const int exclusive = 1;
        if (setsockopt(impl_->acceptor.native_handle(), SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
            reinterpret_cast<const char*>(&exclusive), static_cast<int>(sizeof(exclusive))) == SOCKET_ERROR)
            throw std::runtime_error("node listener: cannot request exclusive port");
#else
        impl_->acceptor.set_option(asio::socket_base::reuse_address(true));
#endif
        impl_->acceptor.bind(Tcp::endpoint(address, port));
        impl_->acceptor.listen();
        impl_->error = ChannelError::None;
        impl_->message.clear();
        return true;
    }
    catch (const std::exception& exception)
    {
        Close();
        return impl_->Fail(ChannelError::InvalidConfig, exception.what());
    }
}

std::unique_ptr<NodeChannel> NodeListener::Accept()
{
    if (!impl_->acceptor.is_open())
    {
        impl_->Fail(ChannelError::Closed, "node listener: closed");
        return {};
    }
    try
    {
        auto channel = std::unique_ptr<NodeChannel>(new NodeChannel(std::make_unique<NodeChannel::Impl>(
            impl_->config, impl_->context, impl_->allowedPeerNodes)));
        const auto result = RunTimed(impl_->io, impl_->config.timeoutMs, [&] {
            asio::error_code ignored;
            impl_->acceptor.cancel(ignored); // preserve listening socket for a later Accept retry
        }, [&](Completion finish) { impl_->acceptor.async_accept(channel->impl_->stream.next_layer(), std::move(finish)); });
        if (!result.Ok())
        {
            impl_->Fail(result.timedOut ? ChannelError::Timeout : ChannelError::Transport, Describe(result));
            return {};
        }
        if (!channel->impl_->Handshake(asio::ssl::stream_base::server))
        {
            impl_->Fail(channel->Error(), channel->LastError());
            return {};
        }
        impl_->error = ChannelError::None;
        impl_->message.clear();
        return channel;
    }
    catch (const std::exception& exception)
    {
        impl_->Fail(ChannelError::Tls, exception.what());
        return {};
    }
}

uint16_t NodeListener::BoundPort() const
{
    asio::error_code error;
    const auto endpoint = impl_->acceptor.local_endpoint(error);
    return error ? 0 : endpoint.port();
}
ChannelError NodeListener::Error() const { return impl_->error; }
const std::string& NodeListener::LastError() const { return impl_->message; }
void NodeListener::Close()
{
    asio::error_code ignored;
    impl_->acceptor.cancel(ignored);
    impl_->acceptor.close(ignored);
}

} // namespace mmo::services
