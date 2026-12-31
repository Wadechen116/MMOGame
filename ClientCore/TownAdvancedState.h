#pragma once

#include "TownAdvancedWire.h"
#include <cstdint>
#include <limits>
#include <optional>

namespace mmo::client {
// A single operation is correlated with authoritative full snapshots. The host
// owns session/NPC authorization, episode boundaries, timeouts and request IDs.
// No HP/MP, companion effect, currency or ownership is predicted here.
class TownAdvancedState {
public:
    enum class Kind : std::uint8_t { None, Goddess, Buy, Summon, Dismiss };
    enum class Update : std::uint8_t {
        Rejected, Unchanged, Accepted, Pending, Completed, Refused, Stale
    };
    void Reset(bool enabled = false)
    {
        *this = TownAdvancedState{};
        enabled_ = enabled;
    }
    bool Enabled() const noexcept { return enabled_; }
    bool Pending() const noexcept { return pending_.kind != Kind::None; }
    Kind PendingKind() const noexcept { return pending_.kind; }
    std::uint64_t PendingRequestId() const noexcept { return pending_.requestId; }
    bool RetirePending() noexcept
    {
        const bool existed = Pending();
        pending_ = {};
        pendingResult_.reset();
        return existed;
    }
    bool HasRoster() const noexcept { return haveRoster_; }
    bool HasWallet() const noexcept { return haveWallet_; }
    const TownAdvancedWire::PetRoster& Roster() const noexcept { return roster_; }
    const TownServicesWire::Wallet& Wallet() const noexcept { return wallet_; }
    const std::optional<TownAdvancedWire::GoddessResult>& LastGoddessResult() const noexcept
    { return lastGoddess_; }
    const std::optional<TownAdvancedWire::PetResult>& LastPetResult() const noexcept
    { return lastPet_; }
    const std::optional<TownAdvancedWire::PetResult>& BufferedPetResult() const noexcept
    { return pendingResult_; }
    std::uint64_t CompletionSerial() const noexcept { return completionSerial_; }
    Update LastCompletion() const noexcept { return lastCompletion_; }
    const CompanionEffects::OwnedCompanion* FindPet(std::uint64_t uid) const noexcept
    {
        if (!haveRoster_) return nullptr;
        for (const auto& pet : roster_.pets) if (pet.instanceUid == uid) return &pet;
        return nullptr;
    }
    // Snapshot-time eligibility only. The caller must never pass its elapsed
    // application clock as an epoch value or infer a fresh server observation.
    bool ActiveAtSnapshot(std::uint64_t uid) const noexcept
    {
        const auto* pet = FindPet(uid);
        return pet && CompanionEffects::IsActive(*pet, roster_.serverEpochMs);
    }
    std::optional<std::uint64_t> RentalRemainingAtSnapshot(std::uint64_t uid) const noexcept
    {
        const auto* pet = FindPet(uid);
        if (!pet || pet->tenure == CompanionEffects::Tenure::Permanent) return {};
        return pet->expiresAtMs > roster_.serverEpochMs ? pet->expiresAtMs - roster_.serverEpochMs : 0;
    }
    bool Begin(const TownAdvancedWire::GoddessRestore& request)
    {
        if (!TownAdvancedWire::Valid(request) || !CanBegin(request.requestId)) return false;
        Start(Kind::Goddess, request.requestId);
        pending_.npcId = request.npcId; pending_.contextId = request.contextId;
        return true;
    }
    bool Begin(const TownAdvancedWire::PetBuy& request)
    {
        if (!TownAdvancedWire::Valid(request) || !CanBegin(request.requestId)) return false;
        Start(Kind::Buy, request.requestId);
        pending_.npcId = request.npcId; pending_.contextId = request.contextId;
        pending_.catalogId = request.catalogId; pending_.tenure = request.tenure;
        return true;
    }
    bool Begin(const TownAdvancedWire::PetSummon& request)
    {
        if (!TownAdvancedWire::Valid(request) || !CanBegin(request.requestId) || !haveRoster_ ||
            request.expectedRosterRevision != roster_.revision || !ActiveAtSnapshot(request.instanceUid) ||
            roster_.activeUid != 0) return false;
        Start(Kind::Summon, request.requestId); pending_.instanceUid = request.instanceUid;
        return true;
    }
    bool Begin(const TownAdvancedWire::PetDismiss& request)
    {
        if (!TownAdvancedWire::Valid(request) || !CanBegin(request.requestId) || !haveRoster_ ||
            request.expectedRosterRevision != roster_.revision || roster_.activeUid != request.instanceUid)
            return false;
        Start(Kind::Dismiss, request.requestId); pending_.instanceUid = request.instanceUid;
        return true;
    }
    Update Apply(const TownAdvancedWire::GoddessResult& result)
    {
        if (!enabled_ || !TownAdvancedWire::Valid(result)) return Update::Rejected;
        if (!Pending()) return lastGoddess_ && Equal(*lastGoddess_, result) ? Update::Unchanged : Update::Rejected;
        if (pending_.kind != Kind::Goddess || result.requestId != pending_.requestId ||
            result.npcId != pending_.npcId || result.contextId != pending_.contextId) return Update::Rejected;
        lastGoddess_ = result;
        return Finish(result.code == TownAdvancedWire::GoddessCode::Ok ? Update::Completed : Update::Refused);
    }
    Update Apply(const TownAdvancedWire::PetResult& result)
    {
        if (!enabled_ || !TownAdvancedWire::Valid(result)) return Update::Rejected;
        if (!Pending()) return lastPet_ && Equal(*lastPet_, result) ? Update::Unchanged : Update::Rejected;
        if (!Matches(result)) return Update::Rejected;
        if (pendingResult_ && !Equal(*pendingResult_, result)) return Update::Rejected;
        if (result.code != TownAdvancedWire::PetCode::Ok) {
            lastPet_ = result;
            return Finish(Update::Refused);
        }
        // An Ok cannot acknowledge an older/pre-operation ownership revision.
        if (result.rosterRevision <= pending_.baseRoster ||
            (pending_.kind == Kind::Buy && result.walletRevision <= pending_.baseWallet))
            return Update::Rejected;
        pendingResult_ = result;
        return TryComplete();
    }
    Update Apply(const TownAdvancedWire::PetRoster& value)
    {
        if (!enabled_ || !TownAdvancedWire::Valid(value)) return Update::Rejected;
        bool unchanged = false;
        if (haveRoster_) {
            if (value.revision < roster_.revision || value.serverEpochMs < roster_.serverEpochMs)
                return Update::Rejected;
            if (value.revision == roster_.revision) {
                if (!EqualRosterContents(value, roster_)) return Update::Rejected;
                unchanged = value.serverEpochMs == roster_.serverEpochMs;
            }
        }
        if (!unchanged) { roster_ = value; haveRoster_ = true; }
        const auto completion = TryComplete();
        return completion == Update::Pending ? (unchanged ? Update::Unchanged : Update::Accepted) : completion;
    }
    Update Apply(const TownServicesWire::Wallet& value)
    {
        if (!enabled_ || !TownServicesWire::Valid(value)) return Update::Rejected;
        bool unchanged = false;
        if (haveWallet_) {
            if (value.revision < wallet_.revision) return Update::Rejected;
            if (value.revision == wallet_.revision) {
                if (!EqualBalance(value.balance, wallet_.balance)) return Update::Rejected;
                unchanged = true;
            }
        }
        if (!unchanged) { wallet_ = value; haveWallet_ = true; }
        const auto completion = TryComplete();
        return completion == Update::Pending ? (unchanged ? Update::Unchanged : Update::Accepted) : completion;
    }
private:
    struct PendingOperation {
        Kind kind = Kind::None;
        std::uint64_t requestId = 0, contextId = 0, instanceUid = 0, baseRoster = 0, baseWallet = 0;
        std::uint32_t npcId = 0, catalogId = 0;
        CompanionEffects::Tenure tenure = CompanionEffects::Tenure::Permanent;
    };
    bool CanBegin(std::uint64_t id) const noexcept
    { return enabled_ && !Pending() && id > requestHighWater_; }
    void Start(Kind kind, std::uint64_t id) noexcept
    {
        pending_ = {}; pendingResult_.reset();
        pending_.kind = kind; pending_.requestId = id; requestHighWater_ = id;
        pending_.baseRoster = haveRoster_ ? roster_.revision : 0;
        pending_.baseWallet = haveWallet_ ? wallet_.revision : 0;
    }
    bool Matches(const TownAdvancedWire::PetResult& result) const noexcept
    {
        using Operation = TownAdvancedWire::PetOperation;
        if (result.requestId != pending_.requestId) return false;
        if (pending_.kind == Kind::Buy)
            return result.operation == Operation::Buy && result.npcId == pending_.npcId &&
                result.contextId == pending_.contextId && result.catalogId == pending_.catalogId;
        if (pending_.kind == Kind::Summon || pending_.kind == Kind::Dismiss)
            return result.operation == (pending_.kind == Kind::Summon ? Operation::Summon : Operation::Dismiss) &&
                result.instanceUid == pending_.instanceUid;
        return false;
    }
    Update TryComplete()
    {
        if (!pendingResult_) return Update::Pending;
        const auto& result = *pendingResult_;
        if ((haveRoster_ && roster_.revision > result.rosterRevision) ||
            (pending_.kind == Kind::Buy && haveWallet_ && wallet_.revision > result.walletRevision)) {
            lastPet_ = result; return Finish(Update::Stale);
        }
        if (!haveRoster_ || roster_.revision != result.rosterRevision) return Update::Pending;
        const auto* pet = FindPet(result.instanceUid);
        if (!pet) return Update::Rejected;
        if (pending_.kind == Kind::Buy) {
            if (pet->catalogId != pending_.catalogId || pet->tenure != pending_.tenure ||
                !CompanionEffects::IsActive(*pet, roster_.serverEpochMs)) return Update::Rejected;
            if (!haveWallet_ || wallet_.revision != result.walletRevision) return Update::Pending;
            if (!EqualBalance(wallet_.balance, result.balance)) return Update::Rejected;
        } else if (pending_.kind == Kind::Summon) {
            if (roster_.activeUid != pending_.instanceUid || !ActiveAtSnapshot(pending_.instanceUid)) return Update::Rejected;
        } else if (pending_.kind == Kind::Dismiss) {
            if (roster_.activeUid != 0) return Update::Rejected;
        } else return Update::Rejected;
        lastPet_ = result; return Finish(Update::Completed);
    }
    Update Finish(Update result) noexcept
    {
        RetirePending();
        if (completionSerial_ != (std::numeric_limits<std::uint64_t>::max)()) ++completionSerial_;
        lastCompletion_ = result;
        return result;
    }
    static bool EqualBalance(const TownItemRules::CurrencyBalance& a,
                             const TownItemRules::CurrencyBalance& b) noexcept
    { return a.gold == b.gold && a.points == b.points; }
    static bool Equal(const TownAdvancedWire::GoddessResult& a,
                      const TownAdvancedWire::GoddessResult& b) noexcept
    {
        return a.requestId == b.requestId && a.npcId == b.npcId && a.contextId == b.contextId &&
            a.code == b.code && a.clearedAilments == b.clearedAilments && a.retryAfterMs == b.retryAfterMs;
    }
    static bool Equal(const TownAdvancedWire::PetResult& a,
                      const TownAdvancedWire::PetResult& b) noexcept
    {
        return a.requestId == b.requestId && a.operation == b.operation && a.code == b.code &&
            a.npcId == b.npcId && a.contextId == b.contextId && a.catalogId == b.catalogId &&
            a.instanceUid == b.instanceUid && a.rosterRevision == b.rosterRevision &&
            a.walletRevision == b.walletRevision && EqualBalance(a.balance, b.balance);
    }
    static bool EqualRosterContents(const TownAdvancedWire::PetRoster& a,
                                    const TownAdvancedWire::PetRoster& b) noexcept
    {
        if (a.activeUid != b.activeUid || a.pets.size() != b.pets.size()) return false;
        for (const auto& x : a.pets) {
            bool matched = false;
            for (const auto& y : b.pets) if (x.instanceUid == y.instanceUid) {
                matched = x.catalogId == y.catalogId && x.kind == y.kind &&
                    x.tenure == y.tenure && x.expiresAtMs == y.expiresAtMs;
                break;
            }
            if (!matched) return false;
        }
        return true;
    }
    bool enabled_ = false, haveRoster_ = false, haveWallet_ = false;
    std::uint64_t requestHighWater_ = 0, completionSerial_ = 0;
    Update lastCompletion_ = Update::Unchanged;
    PendingOperation pending_{};
    TownAdvancedWire::PetRoster roster_{};
    TownServicesWire::Wallet wallet_{};
    std::optional<TownAdvancedWire::PetResult> pendingResult_, lastPet_;
    std::optional<TownAdvancedWire::GoddessResult> lastGoddess_;
};
} // namespace mmo::client
