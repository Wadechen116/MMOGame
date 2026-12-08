#pragma once
#include "../Services/ControlCodec.h"
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace mmo::net {
struct GatewayPeer {
    uint64_t node = 0, boot = 0;
};
// Explicit TLS-only ingress on the advertised player port; no plaintext fallback.
// Peer boot pins are deployment authorization, not a Registry lookup.
struct GatewayIngressConfig {
    uint64_t localNode = 0, localBoot = 0;
    std::string caFile, certificateFile, privateKeyFile;
    std::vector<GatewayPeer> allowedGateways;
    uint32_t handshakeTimeoutMs = 3000;
    size_t maxHandshakes = 64;
};
struct GatewayAuthoritySnapshot {
    mmo::services::ControlRegion region;
    uint64_t ownerNode = 0, ownerBoot = 0, ownerEpoch = 0;
    // mmo::platform::NowMs() domain. Copy the original conservative lease
    // deadline minus its safety margin; publishing must never refresh it.
    uint64_t validUntilMs = 0;
    bool ready = false;
};
} // namespace mmo::net
