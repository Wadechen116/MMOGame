#pragma once
// Single backend rule (owner: Claude lane): ONE --db URL opens BOTH the game store (accounts/characters/guilds,
// PersistenceService) and the world store (region leases, monsters, ground items, WorldService). This helper is the
// only place that turns the URL into store openers, so a process can never run the game data on one backend and
// the shared world on another (kill/pickup grants write the characters table inside the world transaction).
#include "GameStore.h"
#include "IWorldStore.h"
#include "StoreFactory.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace mmo::core {

struct BackendOpeners {
    std::function<std::unique_ptr<persist::IGameStore>(std::string& error)> game;
    std::function<std::unique_ptr<store::IWorldStore>(std::string& error)> world;
    // Ready-proof publisher on the same url (used only by a registered Map, see WorldService::PostReadyProof).
    std::function<std::unique_ptr<store::IReadyProofPublisher>(std::string& error)> proof;
};

// `options` is captured ONCE and given to both stores: game and world enforcement can never differ.
inline BackendOpeners MakeBackendOpeners(const std::string& url, uint32_t kdfIterations, const store::StoreOptions& options)
{
    BackendOpeners o;
    o.game = [url, kdfIterations, options](std::string& error) { return store::OpenGameStore(url, kdfIterations, options, error); };
    o.world = [url, options](std::string& error) { return store::OpenWorldStore(url, options, error); };
    o.proof = [url, options](std::string& error) { return store::OpenReadyProofPublisher(url, options, error); };
    return o;
}

} // namespace mmo::core
