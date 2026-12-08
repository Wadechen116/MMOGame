#pragma once
// CharacterLease: network-free decisions of the game server around character leases (owner: Claude lane).
//
// Rules:
//   - A character is written by exactly one process (node, boot). The lease is acquired by the persistence worker
//     before the character is loaded; LeaseHeld refuses the login ("character is online on another server").
//   - A lost lease (NotOwner / LeaseExpired on a save, renew or guild create) is final for this session: the
//     character is disconnected WITHOUT a final save, further commands are refused, its snapshots are dropped and
//     never retried (SaveCoordinator::OnLeaseLost). The DB row of the new owner stands.
//   - Local deadline (does not depend on the persistence worker being responsive): every game loop, each online
//     character's published deadline (PersistenceService::LeaseDeadlineOf) is checked. Past it, or no longer
//     published, or published for another epoch -> the character is locally lost: frozen (no inputs, no saves as
//     owner) and disconnected with 410 like any lease loss. Lost is sticky for the session; a later renew Ok never
//     revives it (only a new select, i.e. a new session, calls OnAcquired).
#include "PersistenceService.h"

#include <cstdint>
#include <functional>
#include <unordered_map>
#include <vector>

namespace mmo::core {

constexpr uint32_t kCharacterLeaseTtlMs = 30000;  // renewed every TTL/3 by the persistence worker

// The error means this process no longer owns the character.
bool IsLeaseLoss(persist::Error e);

// Client message of a failed character select / create.
const char* SelectErrorMessage(persist::Error e);

// Random nonzero boot id for this process start (a restarted node never reuses a lease).
uint64_t RandomBootId();

enum class LeaseLostAction {
    None,            // character not online in this process: nothing to do
    Disconnect,      // online: disconnect without saving, refuse further commands
};
LeaseLostAction PlanLeaseLost(bool online);

using LeaseDeadline = persist::PersistenceService::LeaseDeadline;
using SteadyTime = persist::PersistenceService::SteadyTime;

// True if the session (holding `sessionEpoch`) may still act as owner at `now`.
bool LocalLeaseUsable(bool published, const LeaseDeadline& d, uint64_t sessionEpoch, SteadyTime now);

// Game-thread tracker of the leases of online characters.
class LocalLeaseTracker {
public:
    using Lookup = std::function<bool(int64_t characterId, LeaseDeadline& out)>;
    // A new session owns the character with this epoch (clears a previous lost mark).
    void OnAcquired(int64_t characterId, uint64_t epoch);
    // Checks every online character; entries of characters not in `online` are forgotten. Returns the characters
    // that became locally lost by this call (each reported once; they stay lost until the next OnAcquired).
    std::vector<int64_t> Poll(const std::vector<int64_t>& online, const Lookup& lookup, SteadyTime now);
    bool IsLost(int64_t characterId) const;
    bool Tracks(int64_t characterId) const { return entries_.count(characterId) != 0; }
    uint64_t EpochOf(int64_t characterId) const;
private:
    struct Entry { uint64_t epoch = 0; bool lost = false; };
    std::unordered_map<int64_t, Entry> entries_;
};
} // namespace mmo::core
