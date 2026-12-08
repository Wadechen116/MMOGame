#include "StoreSocialBackend.h"

namespace mmo::services {

StoreSocialBackend::StoreSocialBackend(std::unique_ptr<store::social::ISocialStore> store) : store_(std::move(store))
{
    if (!store_) throw std::invalid_argument("social provider requires a store");
}
SocialReceipt StoreSocialBackend::Publish(const AuthenticatedPeer& peer, const SocialRequestId& id, const SocialPublish& p)
{ return store_->Publish(peer, id, p); }
SocialAckResult StoreSocialBackend::Ack(const AuthenticatedPeer& peer, const SocialRequestId& id, const SocialAck& a)
{ return store_->Ack(peer, id, a); }
SocialPollResult StoreSocialBackend::Poll(const AuthenticatedPeer& peer, const SocialRequestId&, const SocialPoll& p)
{
    const auto rows = store_->PollPending(peer, p.world, p.recipient, p.recipientLeaseEpoch, 1, uint32_t(SocialMaxTextBytes));
    SocialPollResult result{rows.status, p, std::nullopt};
    if (rows.status == SocialStatus::Ok) {
        if (rows.deliveries.size() > 1) return {SocialStatus::RetryLater, p, std::nullopt};
        if (!rows.deliveries.empty()) result.candidate = rows.deliveries.front();
    }
    return result;
}
SocialAcceptResult StoreSocialBackend::Accept(const AuthenticatedPeer& peer, const SocialRequestId&, const SocialAccept& a)
{
    const auto& d = a.delivery;
    const auto accepted = store_->InboxAccept(peer, d);
    SocialAcceptResult result{accepted.status, {d.world, d.recipient, d.recipientLeaseEpoch, d.server, d.recipientSequence},
                              SocialAcceptOutcome::Unknown};
    // DAL defaults outcome to Cancelled even on failure; never turn that into
    // a successful terminal wire decision when authorization/DB checks failed.
    if (accepted.status == SocialStatus::Ok) {
        switch (accepted.outcome) {
        case store::social::InboxOutcome::Accepted: result.outcome = SocialAcceptOutcome::Accepted; break;
        case store::social::InboxOutcome::Duplicate: result.outcome = SocialAcceptOutcome::Duplicate; break;
        case store::social::InboxOutcome::Cancelled: result.outcome = SocialAcceptOutcome::Cancelled; break;
        default: result.status = SocialStatus::RetryLater; break;
        }
    }
    return result;
}

} // namespace mmo::services
