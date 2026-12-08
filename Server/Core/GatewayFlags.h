#pragma once
// Map Gateway ingress command-line rules (owner: Claude lane). Network-free so tests can include it without the
// TLS transport; main.cpp maps the result into mmo::net::GatewayIngressConfig (MMO_HAS_GATEWAY_INGRESS builds).
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

namespace mmo::core {

struct GatewayFlags {
    bool any = false;                 // any --gateway-* flag was given
    std::string caFile, certificateFile, privateKeyFile;
    std::vector<std::pair<uint64_t, uint64_t>> peers;  // (node, boot) pins of the allowed Gateways
};

// Strict decimal uint64, nonzero, no sign / spaces / overflow.
inline bool ParseGatewayU64(const std::string& s, uint64_t& out)
{
    if (s.empty() || s.size() > 20) return false;
    for (char c : s)
        if (!std::isdigit(static_cast<unsigned char>(c))) return false;
    errno = 0;
    char* end = nullptr;
    const unsigned long long v = std::strtoull(s.c_str(), &end, 10);
    if (errno != 0 || !end || *end != '\0' || v == 0) return false;
    out = static_cast<uint64_t>(v);
    return true;
}

// "NODE@BOOT" -> appended to flags.peers. False: malformed, zero, or that NODE is already listed
// (one boot pin per gateway node, matching the network layer's ingress validation).
inline bool AddGatewayPeer(GatewayFlags& flags, const std::string& text)
{
    const size_t at = text.find('@');
    if (at == std::string::npos || text.find('@', at + 1) != std::string::npos) return false;
    uint64_t node = 0, boot = 0;
    if (!ParseGatewayU64(text.substr(0, at), node) || !ParseGatewayU64(text.substr(at + 1), boot)) return false;
    for (const auto& p : flags.peers)
        if (p.first == node) return false;
    flags.peers.emplace_back(node, boot);
    return true;
}

// Empty = valid (including "no gateway flags at all"). Otherwise the usage error to print (exit 2).
// registeredMode: every registered-mode flag (--registry ..., --boot-id, --node-id) is present and valid.
inline std::string ValidateGatewayFlags(const GatewayFlags& f, bool registeredMode)
{
    if (!f.any) return {};
    if (f.caFile.empty() || f.certificateFile.empty() || f.privateKeyFile.empty() || f.peers.empty())
        return "gateway ingress needs --gateway-ca, --gateway-cert, --gateway-key and at least one --gateway-peer NODE@BOOT";
    if (!registeredMode)
        return "gateway ingress requires registered mode (--registry ... --node-id --boot-id)";
    return {};
}

} // namespace mmo::core
