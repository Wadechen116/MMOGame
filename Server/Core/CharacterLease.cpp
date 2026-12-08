#include "CharacterLease.h"

#include <chrono>
#include <random>
#include <unordered_set>

namespace mmo::core {

using persist::Error;

bool IsLeaseLoss(Error e) { return e == Error::NotOwner || e == Error::LeaseExpired || e == Error::Unregistered; }

const char* SelectErrorMessage(Error e)
{
    switch (e) {
    case Error::NameTaken: return "Character name already taken";
    case Error::InvalidInput: return "Name must be 2-15 chars [A-Za-z0-9_]";
    case Error::LeaseHeld: return "character is online on another server";
    case Error::Unregistered: return "Server is not registered, try again later";
    default: return "Server error";
    }
}

uint64_t RandomBootId()
{
    std::random_device rd;
    std::mt19937_64 mix((uint64_t(rd()) << 32) ^ rd() ^
                        uint64_t(std::chrono::high_resolution_clock::now().time_since_epoch().count()));
    uint64_t v = 0;
    while (v == 0) v = mix();
    return v;
}

LeaseLostAction PlanLeaseLost(bool online) { return online ? LeaseLostAction::Disconnect : LeaseLostAction::None; }

bool LocalLeaseUsable(bool published, const LeaseDeadline& d, uint64_t sessionEpoch, SteadyTime now)
{
    return published && sessionEpoch != 0 && d.epoch == sessionEpoch && now < d.usableUntil;
}

void LocalLeaseTracker::OnAcquired(int64_t characterId, uint64_t epoch) { entries_[characterId] = Entry{epoch, false}; }

std::vector<int64_t> LocalLeaseTracker::Poll(const std::vector<int64_t>& online, const Lookup& lookup, SteadyTime now)
{
    std::vector<int64_t> newlyLost;
    const std::unordered_set<int64_t> on(online.begin(), online.end());
    for (auto it = entries_.begin(); it != entries_.end();) {
        if (!on.count(it->first)) { it = entries_.erase(it); continue; }  // session ended
        Entry& e = it->second;
        if (!e.lost) {
            LeaseDeadline d;
            const bool published = lookup(it->first, d);
            if (!LocalLeaseUsable(published, d, e.epoch, now)) {
                e.lost = true;  // sticky
                newlyLost.push_back(it->first);
            }
        }
        ++it;
    }
    return newlyLost;
}

bool LocalLeaseTracker::IsLost(int64_t characterId) const
{
    auto it = entries_.find(characterId);
    return it != entries_.end() && it->second.lost;
}

uint64_t LocalLeaseTracker::EpochOf(int64_t characterId) const
{
    auto it = entries_.find(characterId);
    return it == entries_.end() ? 0 : it->second.epoch;
}

} // namespace mmo::core
