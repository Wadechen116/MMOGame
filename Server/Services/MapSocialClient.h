#pragma once
#include "NodeChannel.h"
#include "SocialCodec.h"

namespace mmo::services {
// Synchronous worker-owned client. Every operation has one total deadline,
// including reconnect and Map Hello. Failure never authorizes delivery.
class IMapSocialClient {
public:
    virtual ~IMapSocialClient() = default;
    virtual SocialReceipt Publish(const SocialPublish&) = 0;
    virtual SocialPollResult Poll(const SocialPoll&) = 0;
    virtual SocialAcceptResult Accept(const SocialAccept&) = 0;
    virtual SocialAckResult Ack(const SocialAck&) = 0;
    virtual void Close() = 0;
};
struct MapSocialClientConfig {
    NodeTlsConfig tls;
    std::string numericAddress = "127.0.0.1";
    uint16_t port = 0;
    uint64_t expectedPeerBoot = 0,requestNamespaceHi = 0;
    uint32_t rpcTimeoutMs = 1000;
};
std::unique_ptr<IMapSocialClient> MakeMapSocialClient(MapSocialClientConfig);
} // namespace mmo::services
