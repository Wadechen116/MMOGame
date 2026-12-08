#pragma once

namespace mmo::net {
// Player ingress assurance, independent of account authentication and the
// Gateway-to-Map transport. Only authenticated RouteOpen v2 can attest TLS.
enum class IngressSecurity { Unknown, Plaintext, FrontendTlsAttested };
} // namespace mmo::net
