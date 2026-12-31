#pragma once
// Lane twstore (2026-12-31): DB-backed town wallet on top of TownItemStore (Server/Persistence/TownItemStore.h).
//
// Gold policy (decision, see build-reports/twstore/RESULT.md): the legacy PlayerEntity::gold (uint32, saved by the
// character snapshot path) stays the ONLY gold authority. This store never reads or writes gold: the town_wallets.gold
// column stays 0, so the two paths cannot diverge. Only POINTS live here (int64, persisted, survive restarts).
// Migrating gold would need the character row and town_wallets in one transaction, which the two separate
// connections (persistence worker vs. the capped town connection) cannot give.
//
// Idempotency: every Buy / Sell goes through TownItemStore::ApplyOp with opId "tw1:<char>:<B|S>:<requestId>"; the
// points change and the receipt commit together. A retry of a committed op (reply lost to a crash) is answered from
// the receipt and charges nothing. The receipt payload stores the request fingerprint + the reported slot; the same
// opId with another fingerprint is a Conflict.
#include "TownWireService.h"

#include <cstdint>
#include <functional>
#include <string>

namespace mmo::persistence::town { class TownItemStore; }

namespace mmo::town {

class DbWalletStore final : public IWalletStore {
public:
    // `store` must be attached and outlive this object (GameServer detaches both together).
    explicit DbWalletStore(mmo::persistence::town::TownItemStore* store) : store_(store) {}
    void Reset(mmo::persistence::town::TownItemStore* store) { store_ = store; }
    bool Load(int64_t characterId, uint32_t legacyGold, Wallet& out) override;
    bool Commit(int64_t characterId, const Wallet& next) override;  // points only, no receipt (not used by Buy/Sell)
    OpLookup Lookup(int64_t characterId, const OpTag& tag, int& slot) override;
    OpCommit CommitOp(int64_t characterId, const Wallet& prev, const Wallet& next, const OpTag& tag, int slot) override;

    std::function<int64_t()> clockMs;  // receipt created_ms; default = system clock

    // Lane outbox (R-64): every CommitOp also writes the undelivered town_outbox row (tag.delivery / tag.goldDelta)
    // in the receipt transaction. The op id of the last CommitOp that returned Ok, taken once by the caller, which
    // adds it to the character's snapshot mark list (CharacterRecord::townDeliveredOps). Empty = none since last take.
    std::string TakeCommittedOp() { std::string s; s.swap(committedOp_); return s; }

    // Receipt payload codec (exposed for tests): "<fingerprint>|slot=<n>".
    static std::string EncodePayload(const std::string& fingerprint, int slot);
    static bool DecodePayload(const std::string& payload, std::string& fingerprint, int& slot);

private:
    mmo::persistence::town::TownItemStore* store_ = nullptr;
    std::string committedOp_;
};

}  // namespace mmo::town
