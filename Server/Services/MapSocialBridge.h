#pragma once

#include "SocialCodec.h"

#include <variant>
#include <vector>

namespace mmo::services {

// Immutable game-thread authority snapshot. sessionToken is an opaque, nonzero
// Core-generated generation token; never a character ID or a worker-owned Session.
// usableUntilMs uses platform::NowMs()'s monotonic domain. Renewal updates this
// deadline; reconnect/lease replacement changes the token/epoch.
struct MapSocialTarget {
    uint64_t character = 0, leaseEpoch = 0, sessionToken = 0, usableUntilMs = 0;
};
struct MapSocialPublished {
    MapSocialTarget target;
    SocialReceipt receipt;
};
struct MapSocialDeliveryEvent {
    MapSocialTarget target;
    SocialDelivery delivery;
    SocialAcceptOutcome outcome = SocialAcceptOutcome::Unknown;
};
using MapSocialCompletion = std::variant<MapSocialPublished,MapSocialDeliveryEvent>;

// Game-thread-only API of a bounded worker bridge. No synchronous I/O or Core
// callbacks. Worker exclusively owns its service TLS channel; it never reads a
// Player/Session, game cache or a mutable object owned by the game thread.
//
// Core rechecks character, lease epoch, sessionToken, current local lease cutoff
// and registration health before queueing a UI event and at network.Send().
// Bytes already in flight cannot be retracted. Only Accepted/Duplicate may be
// offered to a player; Cancelled/error is never a UI event.
class IMapSocialBridge {
public:
    virtual ~IMapSocialBridge() = default;
    // Coalesces the current target per character, with a bounded target count.
    // False means rejected (no worker-side subscription was changed).
    virtual bool TrackRecipient(const MapSocialTarget&) = 0;
    // A stale logout must not remove a newer session's subscription.
    virtual void ForgetRecipient(uint64_t character, uint64_t sessionToken) = 0;
    // True only if copied into the bounded queue. Worker generates client ID
    // {creation lease epoch, positive sequence}; transport reconnect never resets
    // that sequence and all unknown-outcome retries retain the exact ID/content.
    virtual bool Publish(const MapSocialTarget& sender, ChatScope, uint64_t target, const std::string& text) = 0;
    // Called only after the authenticated player's explicit receipt for the
    // offered server ID + sequence and the same target/session/epoch. Merely
    // accepting a local queue entry does NOT terminally Ack the durable outbox.
    virtual bool Acknowledge(const MapSocialTarget&, const SocialAck&) = 0;
    // Bounded completions; caller owns the returned copies and validates them.
    virtual std::vector<MapSocialCompletion> Drain() = 0;
    virtual void Stop() = 0;
};

} // namespace mmo::services
