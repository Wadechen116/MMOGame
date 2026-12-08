#pragma once
// MapSocialCore: game-thread, network-free state of the Map-side reliable social delivery (owner: Claude lane).
// GameServer owns one MapSocialSession per entered-world session and drives an optional IMapSocialBridge.
//
// Rules (agreed with Codex):
//   - sessionToken: per-process monotonically increasing counter, never reused (MapSocialTokens).
//   - Capability handshake is one-shot per session. S2C_SocialReady v1 is sent only when the bridge is present and the
//     character is tracked, and always BEFORE any S2C_SocialDelivery (delivery requires capability == 1).
//   - A delivery is offered only to the exact (character, leaseEpoch, sessionToken) while the local lease deadline and
//     the registration are still valid; it is rechecked again right before network Send.
//   - Acknowledge only after the player's receipt for exactly an offered (serverId, seq) of this session.
//   - Every container here is bounded; overflow drops (the bridge redelivers unacknowledged messages).
#include "../Services/MapSocialBridge.h"
#include <Protocol.h>
#include <SocialPlayerRules.h>

#include <cstdint>
#include <cstring>
#include <deque>
#include <list>
#include <string>
#include <unordered_map>

namespace mmo::core::social {

constexpr size_t kDrainPerPump = 64;        // delivery/publish completions handled per ingress pass
constexpr size_t kOfferedPerSession = 256;  // offered (serverId, seq) awaiting a receipt
constexpr size_t kPendingPerSession = 64;   // deliveries waiting for the sender's name
constexpr size_t kLookupsPerSession = 4;    // whisper name resolutions in flight per session
constexpr size_t kNameCacheSize = 1024;     // sender id -> name (LRU)
constexpr size_t kNameLookupBatch = 64;     // == persist::kMaxCharacterNameLookup

class TokenCounter {
public:
    // First token 1; strictly increasing; never reused. Fails closed: once UINT64_MAX was handed out it returns 0
    // (never a valid token) forever instead of wrapping, and callers must not track a session with token 0.
    uint64_t Next()
    {
        if (last_ == UINT64_MAX) return 0;
        return ++last_;
    }
    bool Exhausted() const { return last_ == UINT64_MAX; }
    explicit TokenCounter(uint64_t lastIssued = 0) : last_(lastIssued) {}  // seed only for boundary tests
private:
    uint64_t last_ = 0;
};

struct OfferedId {
    uint64_t hi = 0, lo = 0, seq = 0;
    bool operator==(const OfferedId& o) const { return hi == o.hi && lo == o.lo && seq == o.seq; }
};

// Bounded FIFO of offered ids. Take() removes the id: a second receipt for it is dropped (one Ack per offer).
class OfferedSet {
public:
    explicit OfferedSet(size_t cap = kOfferedPerSession) : cap_(cap) {}
    void Add(const OfferedId& id)
    {
        for (const auto& x : q_) if (x == id) return;
        if (q_.size() >= cap_) q_.pop_front();
        q_.push_back(id);
    }
    bool Take(const OfferedId& id)
    {
        for (auto it = q_.begin(); it != q_.end(); ++it)
            if (*it == id) { q_.erase(it); return true; }
        return false;
    }
    size_t Size() const { return q_.size(); }
private:
    size_t cap_;
    std::deque<OfferedId> q_;
};

// Bounded LRU cache of character names (game thread only).
class NameCache {
public:
    explicit NameCache(size_t cap = kNameCacheSize) : cap_(cap) {}
    const std::string* Find(uint64_t id)
    {
        auto it = map_.find(id);
        if (it == map_.end()) return nullptr;
        order_.splice(order_.begin(), order_, it->second.second);
        return &it->second.first;
    }
    void Put(uint64_t id, const std::string& name)
    {
        auto it = map_.find(id);
        if (it != map_.end()) {
            it->second.first = name;
            order_.splice(order_.begin(), order_, it->second.second);
            return;
        }
        if (map_.size() >= cap_ && !order_.empty()) {
            map_.erase(order_.back());
            order_.pop_back();
        }
        order_.push_front(id);
        map_.emplace(id, std::make_pair(name, order_.begin()));
    }
    size_t Size() const { return map_.size(); }
private:
    size_t cap_;
    std::list<uint64_t> order_;
    std::unordered_map<uint64_t, std::pair<std::string, std::list<uint64_t>::iterator>> map_;
};

enum class Capability : uint8_t { None, Legacy, V1 };  // Legacy: S2C_SocialReady v0 was answered

// One entered-world session. sessionId is the transport id; token is the social identity of this session.
struct Session {
    uint32_t sessionId = 0;
    services::MapSocialTarget target;  // character, leaseEpoch, sessionToken, usableUntilMs (NowMs domain)
    bool tracked = false;              // TrackRecipient accepted for this target
    Capability capability = Capability::None;
    size_t lookups = 0;                // whisper resolutions in flight
    OfferedSet offered;
    std::deque<services::MapSocialDeliveryEvent> pendingName;  // waiting for the sender's name
};

// Static (session-independent) shape checks of a delivery event against its target and this world.
inline bool EventShapeOk(const services::MapSocialDeliveryEvent& e, uint64_t world)
{
    if (e.outcome != services::SocialAcceptOutcome::Accepted && e.outcome != services::SocialAcceptOutcome::Duplicate)
        return false;
    const auto& d = e.delivery;
    return world != 0 && d.world == world && e.target.character != 0 && e.target.sessionToken != 0 &&
           d.recipient == e.target.character && d.recipientLeaseEpoch == e.target.leaseEpoch &&
           services::social_codec_detail::Valid(d) &&
           (d.scope == services::ChatScope::Whisper || d.scope == services::ChatScope::Guild);
}

// Builds the zero-filled wire packet. False: the result would not be a valid S2C_SocialDelivery (e.g. a stored name
// outside the player name rules); nothing may be sent then.
inline bool BuildDelivery(const services::SocialDelivery& d, const std::string& senderName, S2C_SocialDelivery& out)
{
    std::memset(&out, 0, sizeof(out));
    if (senderName.size() >= sizeof(out.senderName) || d.text.size() > sizeof(out.text)) return false;
    out.world = d.world;
    out.recipientCharacter = d.recipient;
    out.senderCharacter = d.sender;
    out.serverHi = d.server.hi;
    out.serverLo = d.server.lo;
    out.recipientSeq = d.recipientSequence;
    out.scope = static_cast<uint8_t>(d.scope);
    out.target = d.target;
    std::memcpy(out.senderName, senderName.data(), senderName.size());
    out.textLength = static_cast<uint16_t>(d.text.size());
    std::memcpy(out.text, d.text.data(), d.text.size());
    return SocialPlayerRules::Valid(out);
}

// Copies the packed receipt fields into aligned locals.
inline OfferedId ReceiptId(const C2S_SocialReceipt& r, uint64_t& world, uint64_t& recipient)
{
    uint64_t w = r.world, c = r.recipientCharacter, hi = r.serverHi, lo = r.serverLo, seq = r.recipientSeq;
    world = w;
    recipient = c;
    return OfferedId{ hi, lo, seq };
}

} // namespace mmo::core::social
