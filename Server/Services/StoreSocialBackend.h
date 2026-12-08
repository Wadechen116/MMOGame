#pragma once

#include "SocialSession.h"
#include "../Persistence/SocialStore.h"

#include <memory>

namespace mmo::services {

// One instance owns one DAL connection on one dedicated service worker.
// No cached authority, socket calls, retries, UI queues or ownership decisions.
class StoreSocialBackend final : public ISocialBackend {
public:
    explicit StoreSocialBackend(std::unique_ptr<store::social::ISocialStore> store);
    SocialReceipt Publish(const AuthenticatedPeer&, const SocialRequestId&, const SocialPublish&) override;
    SocialAckResult Ack(const AuthenticatedPeer&, const SocialRequestId&, const SocialAck&) override;
    SocialPollResult Poll(const AuthenticatedPeer&, const SocialRequestId&, const SocialPoll&) override;
    SocialAcceptResult Accept(const AuthenticatedPeer&, const SocialRequestId&, const SocialAccept&) override;
private:
    std::unique_ptr<store::social::ISocialStore> store_;
};

} // namespace mmo::services
