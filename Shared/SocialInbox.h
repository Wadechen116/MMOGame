#pragma once

#include "SocialPlayerRules.h"
#include <deque>
#include <map>
#include <tuple>

// Client UI receipt cache. Bounded in-memory display deduplication only; this
// does not claim persistent exactly-once UI across restarts/cache eviction.
class SocialInbox {
public:
    enum class Observation { New, Duplicate, Conflict, Invalid };
    explicit SocialInbox(size_t capacity = 4096) : capacity_(capacity) {}
    Observation Inspect(const S2C_SocialDelivery& message) const
    {
        if (!SocialPlayerRules::Valid(message)) return Observation::Invalid;
        const auto found = seen_.find(KeyOf(message));
        if (found == seen_.end()) return Observation::New;
        return std::memcmp(&found->second,&message,sizeof message) == 0 ? Observation::Duplicate : Observation::Conflict;
    }
    // Call AFTER the UI accepted the display event. False means do not send a
    // receipt. A duplicate may be acknowledged again after a lost receipt.
    bool RememberDisplayed(const S2C_SocialDelivery& message)
    {
        const auto observation = Inspect(message);
        if (observation == Observation::Duplicate) return true;
        if (observation != Observation::New || !capacity_) return false;
        const auto key = KeyOf(message);
        try {
            seen_.emplace(key,message);
            try { order_.push_back(key); }
            catch (...) { seen_.erase(key); throw; }
        } catch (...) { return false; }
        while (order_.size() > capacity_) { seen_.erase(order_.front()); order_.pop_front(); }
        return true;
    }
    size_t Size() const { return seen_.size(); }
private:
    using Key = std::tuple<uint64_t,uint64_t,uint64_t,uint64_t>;
    static Key KeyOf(const S2C_SocialDelivery& message)
    {
        // Copies avoid binding standard-library references to packed fields.
        const uint64_t world = message.world, recipient = message.recipientCharacter;
        const uint64_t hi = message.serverHi, lo = message.serverLo;
        return {world,recipient,hi,lo};
    }
    size_t capacity_;
    std::map<Key,S2C_SocialDelivery> seen_;
    std::deque<Key> order_;
};
