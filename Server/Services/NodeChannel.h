#pragma once

#include "ServiceFrame.h"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace mmo::services {

struct NodeTlsConfig
{
    uint64_t localNode = 0;
    uint64_t localBoot = 0;
    uint64_t expectedPeerNode = 0;
    std::string caFile;
    std::string certificateFile;
    // Unencrypted PEM only; deployment must restrict access. No interactive password UI.
    std::string privateKeyFile;
    uint32_t timeoutMs = 3000;
};

enum class ChannelError { None, InvalidConfig, Transport, Tls, Timeout, InvalidFrame, PeerIdentity, Closed };
inline constexpr std::size_t NodeMaxAllowedPeers = 256;

// Synchronous control-plane prototype for a DEDICATED WORKER, never a game tick.
// Each call runs bounded asynchronous operations on the calling thread and
// drains their cancellations before returning. There is no background thread,
// application callback, or unbounded queue; this is not a high-load transport.
// Methods (including Close) require one owner at a time, with no concurrent calls.
// Ownership may transfer after a call returns with all operations drained.
class NodeChannel
{
public:
    static std::unique_ptr<NodeChannel> Connect(const NodeTlsConfig& config,
        const std::string& numericAddress, uint16_t port, std::string* error = nullptr);
    ~NodeChannel();
    NodeChannel(const NodeChannel&) = delete;
    NodeChannel& operator=(const NodeChannel&) = delete;

    // Send retains at most one encoded frame (<= 1 MiB) until completion.
    bool SendFrame(const Frame& frame);
    // One ABSOLUTE deadline covers the complete header and body, including trickle input.
    bool ReceiveFrame(Frame& frame);
    bool IsOpen() const;
    // Owner-only, between completed operations. Sets the next Send/Receive
    // deadline to 1..60000 ms. Invalid value or closed channel returns false
    // without changing error, identity pins or the previous timeout.
    bool SetOperationTimeout(uint32_t timeoutMs);
    // Certificate-derived and immutable after TLS, available before first frame.
    uint64_t PeerNode() const;
    // First-frame boot claim only; Registry admission must attest active boot.
    uint64_t PeerBoot() const;
    ChannelError Error() const;
    const std::string& LastError() const;
    void Close(); // abortive socket close, owner thread only; idempotent

private:
    friend class NodeListener;
    struct Impl;
    explicit NodeChannel(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

// Default listener expects ONE configured peer node. The explicit allowlist
// overload accepts exactly one certificate-matched node from a trusted bounded
// set; a certificate matching several allowed node IDs is rejected as ambiguous.
// The TLS certificate must have exact DNS SAN node<ID>.mmo.internal; neither
// wildcard nor common-name fallback is accepted. Boot is pinned from the first
// authenticated frame, not attested by a registry/lease service in this layer.
class NodeListener
{
public:
    explicit NodeListener(NodeTlsConfig config);
    // Server-only mode: config.expectedPeerNode must be 0. The allowlist must
    // contain 1..NodeMaxAllowedPeers unique nonzero IDs; no implicit fallback.
    NodeListener(NodeTlsConfig config, std::vector<uint64_t> allowedPeerNodes);
    ~NodeListener();
    NodeListener(const NodeListener&) = delete;
    NodeListener& operator=(const NodeListener&) = delete;

    bool Listen(const std::string& numericAddress = "127.0.0.1", uint16_t port = 0);
    std::unique_ptr<NodeChannel> Accept(); // bounded accept plus bounded TLS handshake
    uint16_t BoundPort() const;
    ChannelError Error() const;
    const std::string& LastError() const;
    void Close(); // owner thread only; no outstanding operation after Accept returns

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace mmo::services
