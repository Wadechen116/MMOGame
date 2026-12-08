#pragma once
// Map-transfer actors (owner: Claude lane). Pure state machines: no I/O, no game state, no clock of their own (every
// call takes the caller's monotonic `nowMs`, so timeouts are deterministic). See docs/design/map-transfer.md.
//
// Source side (SourceTransferActor), one per character that stepped into a portal:
//   Idle -> Requested -> Issuing (PostIssueTransferTicket pending) -> Issued (secret held in a fixed array)
//        -> Handed (secret given to the delivery hook) -> Done
//   Any non-terminal state -> Failed (timeout / refused issue) or Aborted (disconnect, lease loss, ingress not
//   FrontendTlsAttested, explicit abort). The secret is wiped on EVERY exit from Issued and on every terminal entry;
//   OnIssueReply also wipes the caller's copy. A timeout in Issuing means the outcome is UNKNOWN (the caller keeps
//   the character frozen until the late reply, or until it learns the lease is gone).
// SourceTransferTable enforces one live actor per character: the same (character, attempt, session generation)
// again is a duplicate (ignored); a different key while one is live is refused (Busy).
//
// Target side (TargetAdmission), one per presented ticket (wire not implemented yet):
//   Idle -> Claiming -> Claimed -> Finalizing -> Finalized -> Entered (TakeWorldEntry: true exactly once)
//   Claim -> Finalize must finish before any AOI / gameplay entry. `alreadyClaimed` is SQL idempotency only: it is
//   accepted only as the replay of THIS admission's own claim (it re-posted the same claim); a first reply that says
//   alreadyClaimed (the claim belongs to another admission) is refused with NormalReauth and never creates a session.
//   Claim / Finalize replies after the claim was taken are ignored. A claimed ticket whose lease expired / was lost
//   (Finalize NotOwner / LeaseExpired, Claim TicketConsumed) ends with NormalReauth: the player logs in normally.
#include "../Persistence/GameStore.h"
#include "../Network/IngressSecurity.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace mmo::core::transfer {

using Secret = std::array<uint8_t, persist::kTransferSecretBytes>;

// Volatile byte stores: not elided as dead stores before the object goes away.
inline void Wipe(uint8_t* p, size_t n)
{
    volatile uint8_t* v = p;
    for (size_t i = 0; i < n; i++) v[i] = 0;
}
inline void Wipe(Secret& s) { Wipe(s.data(), s.size()); }
inline bool IsZero(const Secret& s)
{
    uint8_t acc = 0;
    for (uint8_t b : s) acc |= b;
    return acc == 0;
}

enum class State : uint8_t { Idle, Requested, Issuing, Issued, Handed, Done, Failed, Aborted };
enum class Reason : uint8_t {
    None, IngressNotAttested, Disconnected, LeaseLost, RequestTimeout, IssueTimeout, HandoffTimeout, IssueRefused,
    IssueUnknown, Cancelled
};
const char* StateName(State s);
const char* ReasonName(Reason r);

struct ActorKey {
    int64_t character = 0;
    uint64_t attempt = 0;
    uint64_t sessionGeneration = 0;
    bool operator==(const ActorKey& o) const
    {
        return character == o.character && attempt == o.attempt && sessionGeneration == o.sessionGeneration;
    }
};

struct Timeouts {
    uint64_t requestMs = 5000;   // Requested: wait for the character's saves to drain
    uint64_t issueMs = 15000;    // Issuing: no reply -> IssueTimeout (outcome unknown)
    uint64_t handoffMs = 10000;  // Issued: the secret was not handed over in time
};

// What the delivery hook gets. Wipes its secret when destroyed.
struct TransferHandoff {
    persist::TransferId transferId{};
    persist::TransferDestination destination;
    float x = 0, y = 0;
    int64_t resultDataVersion = 0;
    uint64_t issuedAtMs = 0;  // caller's clock at the Ok reply
    Secret secret{};
    TransferHandoff() = default;
    TransferHandoff(const TransferHandoff&) = delete;
    TransferHandoff& operator=(const TransferHandoff&) = delete;
    ~TransferHandoff() { Wipe(secret); }
};

class SourceTransferActor {
public:
    SourceTransferActor() = default;
    SourceTransferActor(const SourceTransferActor&) = delete;
    SourceTransferActor& operator=(const SourceTransferActor&) = delete;
    ~SourceTransferActor() { Wipe(secret_); }

    State state() const { return state_; }
    Reason reason() const { return reason_; }
    const ActorKey& key() const { return key_; }
    uint64_t ticket() const { return ticket_; }
    bool Terminal() const { return state_ == State::Done || state_ == State::Failed || state_ == State::Aborted; }
    bool Live() const { return state_ != State::Idle && !Terminal(); }
    // Test / audit access to the in-memory secret slot.
    const Secret& SecretSlot() const { return secret_; }

    // Idle -> Requested. Ingress other than FrontendTlsAttested aborts at once (false).
    bool Begin(const ActorKey& key, net::IngressSecurity ingress, uint64_t nowMs, const Timeouts& t = {})
    {
        if (state_ != State::Idle) return false;
        key_ = key;
        timeouts_ = t;
        enteredMs_ = nowMs;
        state_ = State::Requested;
        if (ingress != net::IngressSecurity::FrontendTlsAttested) { End(State::Aborted, Reason::IngressNotAttested); return false; }
        return true;
    }
    // Requested -> Issuing (the caller posted the issue request with `ticket`, nonzero).
    bool StartIssue(uint64_t ticket, uint64_t nowMs)
    {
        if (state_ != State::Requested || ticket == 0) return false;
        ticket_ = ticket;
        enteredMs_ = nowMs;
        state_ = State::Issuing;
        return true;
    }
    // Issuing -> Issued (Ok) / Failed. `secret` (the reply's copy) is always wiped. A reply with another ticket or in
    // another state is ignored (false).
    bool OnIssueReply(uint64_t ticket, persist::Error error, const persist::TransferId& id, Secret& secret,
                      int64_t resultVersion, const persist::TransferDestination& dest, float x, float y, uint64_t nowMs)
    {
        if (state_ != State::Issuing || ticket != ticket_) { Wipe(secret); return false; }
        if (error != persist::Error::Ok) {
            Wipe(secret);
            End(State::Failed, error == persist::Error::Io ? Reason::IssueUnknown : Reason::IssueRefused);
            lastError_ = error;
            return true;
        }
        secret_ = secret;
        Wipe(secret);
        transferId_ = id;
        resultVersion_ = resultVersion;
        dest_ = dest;
        x_ = x;
        y_ = y;
        enteredMs_ = nowMs;
        state_ = State::Issued;
        return true;
    }
    // Issued -> Handed: copies the secret into `out` and wipes the actor's slot.
    bool TakeHandoff(TransferHandoff& out, uint64_t nowMs)
    {
        if (state_ != State::Issued) return false;
        out.transferId = transferId_;
        out.destination = dest_;
        out.x = x_;
        out.y = y_;
        out.resultDataVersion = resultVersion_;
        out.issuedAtMs = enteredMs_;
        out.secret = secret_;
        Wipe(secret_);
        enteredMs_ = nowMs;
        state_ = State::Handed;
        return true;
    }
    // Handed -> Done.
    bool Complete()
    {
        if (state_ != State::Handed) return false;
        End(State::Done, Reason::None);
        return true;
    }
    // Any non-terminal (incl. Idle) -> Aborted.
    bool Abort(Reason why)
    {
        if (Terminal()) return false;
        End(State::Aborted, why);
        return true;
    }
    // Deterministic timeouts; true if the state changed.
    bool Tick(uint64_t nowMs)
    {
        const uint64_t waited = nowMs >= enteredMs_ ? nowMs - enteredMs_ : 0;
        switch (state_) {
        case State::Requested: if (waited >= timeouts_.requestMs) { End(State::Failed, Reason::RequestTimeout); return true; } break;
        case State::Issuing: if (waited >= timeouts_.issueMs) { End(State::Failed, Reason::IssueTimeout); return true; } break;
        case State::Issued: if (waited >= timeouts_.handoffMs) { End(State::Failed, Reason::HandoffTimeout); return true; } break;
        default: break;
        }
        return false;
    }
    persist::Error LastError() const { return lastError_; }

private:
    void End(State s, Reason r)
    {
        Wipe(secret_);
        state_ = s;
        reason_ = r;
    }
    State state_ = State::Idle;
    Reason reason_ = Reason::None;
    ActorKey key_;
    Timeouts timeouts_;
    uint64_t enteredMs_ = 0;
    uint64_t ticket_ = 0;
    Secret secret_{};
    persist::TransferId transferId_{};
    persist::TransferDestination dest_;
    float x_ = 0, y_ = 0;
    int64_t resultVersion_ = 0;
    persist::Error lastError_ = persist::Error::Ok;
};

// One live source actor per character (bounded).
class SourceTransferTable {
public:
    enum class Admit { Started, Duplicate, Busy, Full, IngressRefused };
    explicit SourceTransferTable(size_t capacity = 4096) : capacity_(capacity) {}

    Admit Request(const ActorKey& key, net::IngressSecurity ingress, uint64_t nowMs, const Timeouts& t = {})
    {
        auto it = actors_.find(key.character);
        if (it != actors_.end() && !it->second.Terminal())
            return it->second.key() == key ? Admit::Duplicate : Admit::Busy;
        if (it != actors_.end()) actors_.erase(it);  // a finished actor is replaced
        if (ingress != net::IngressSecurity::FrontendTlsAttested) return Admit::IngressRefused;
        if (actors_.size() >= capacity_) return Admit::Full;
        SourceTransferActor& a = actors_[key.character];
        a.Begin(key, ingress, nowMs, t);
        return Admit::Started;
    }
    SourceTransferActor* Find(int64_t character)
    {
        auto it = actors_.find(character);
        return it == actors_.end() ? nullptr : &it->second;
    }
    const SourceTransferActor* Find(int64_t character) const
    {
        auto it = actors_.find(character);
        return it == actors_.end() ? nullptr : &it->second;
    }
    SourceTransferActor* FindByTicket(uint64_t ticket)
    {
        if (ticket == 0) return nullptr;
        for (auto& kv : actors_) if (kv.second.ticket() == ticket && !kv.second.Terminal()) return &kv.second;
        return nullptr;
    }
    void Erase(int64_t character) { actors_.erase(character); }
    size_t Size() const { return actors_.size(); }
    size_t LiveCount() const
    {
        size_t n = 0;
        for (const auto& kv : actors_) if (kv.second.Live()) n++;
        return n;
    }
    template <typename F> void ForEach(F&& f) { for (auto& kv : actors_) f(kv.first, kv.second); }

private:
    size_t capacity_;
    std::unordered_map<int64_t, SourceTransferActor> actors_;
};

// ---------------------------------------------------------------- target side ----------------------------------------

enum class AdmitState : uint8_t { Idle, Claiming, Claimed, Finalizing, Finalized, Entered, Failed, Aborted };
enum class AdmitOutcome : uint8_t { None, NormalReauth, RetryLater };

class TargetAdmission {
public:
    AdmitState state() const { return state_; }
    AdmitOutcome outcome() const { return outcome_; }
    Reason reason() const { return reason_; }
    const ActorKey& key() const { return key_; }
    bool Terminal() const { return state_ == AdmitState::Failed || state_ == AdmitState::Aborted; }
    const persist::TransferId& transferId() const { return transferId_; }
    uint64_t LeaseEpoch() const { return leaseEpoch_; }

    // Idle -> Claiming (the caller posts ONE claim). Ingress other than FrontendTlsAttested aborts.
    bool Begin(const ActorKey& key, net::IngressSecurity ingress, uint64_t nowMs, uint64_t deadlineMs)
    {
        if (state_ != AdmitState::Idle) return false;
        key_ = key;
        startMs_ = nowMs;
        deadlineMs_ = deadlineMs;
        state_ = AdmitState::Claiming;
        claimPosts_ = 1;
        if (ingress != net::IngressSecurity::FrontendTlsAttested) { Fail(AdmitState::Aborted, Reason::IngressNotAttested, AdmitOutcome::None); return false; }
        return true;
    }
    // The same admission re-posted its own claim (same secret / attempt) after an unknown reply.
    bool RepostClaim()
    {
        if (state_ != AdmitState::Claiming) return false;
        claimPosts_++;
        outcome_ = AdmitOutcome::None;
        return true;
    }
    // Claim reply. Returns true if the admission advanced to Claimed.
    bool OnClaimReply(persist::Error error, bool alreadyClaimed, const persist::TransferId& id, int64_t character,
                      uint64_t leaseEpoch)
    {
        if (state_ != AdmitState::Claiming) return false;  // after the claim: never a second session
        if (error != persist::Error::Ok) {
            if (error == persist::Error::Io) {
                outcome_ = AdmitOutcome::RetryLater;  // unknown: stays Claiming; only THIS admission may RepostClaim
                return false;
            }
            Fail(AdmitState::Failed, Reason::IssueRefused, AdmitOutcome::NormalReauth);
            return false;
        }
        if (alreadyClaimed && claimPosts_ < 2) {
            // Not a replay of OUR claim: another admission owns that lease. No session, no lease cleanup here.
            Fail(AdmitState::Failed, Reason::IssueRefused, AdmitOutcome::NormalReauth);
            return false;
        }
        if (key_.character != 0 && character != key_.character) {
            Fail(AdmitState::Failed, Reason::IssueRefused, AdmitOutcome::NormalReauth);
            return false;
        }
        transferId_ = id;
        leaseEpoch_ = leaseEpoch;
        state_ = AdmitState::Claimed;
        return true;
    }
    bool StartFinalize()
    {
        if (state_ != AdmitState::Claimed) return false;
        state_ = AdmitState::Finalizing;
        return true;
    }
    bool OnFinalizeReply(persist::Error error)
    {
        if (state_ != AdmitState::Finalizing) return false;
        if (error != persist::Error::Ok) {
            // NotOwner / LeaseExpired: the claimed lease is gone -> normal re-authentication.
            Fail(AdmitState::Failed, Reason::LeaseLost, AdmitOutcome::NormalReauth);
            return false;
        }
        state_ = AdmitState::Finalized;
        return true;
    }
    // AOI / gameplay entry: true exactly once, only after Finalize.
    bool TakeWorldEntry()
    {
        if (state_ != AdmitState::Finalized) return false;
        state_ = AdmitState::Entered;
        return true;
    }
    bool Abort(Reason why)
    {
        if (Terminal() || state_ == AdmitState::Entered) return false;
        Fail(AdmitState::Aborted, why, state_ == AdmitState::Idle ? AdmitOutcome::None : AdmitOutcome::NormalReauth);
        return true;
    }
    // Pre-world deadline measured from Begin (never reset by replays).
    bool Tick(uint64_t nowMs)
    {
        if (state_ == AdmitState::Idle || state_ == AdmitState::Entered || Terminal()) return false;
        if (nowMs - startMs_ < deadlineMs_) return false;
        Fail(AdmitState::Failed, Reason::RequestTimeout, AdmitOutcome::NormalReauth);
        return true;
    }

private:
    void Fail(AdmitState s, Reason r, AdmitOutcome o)
    {
        state_ = s;
        reason_ = r;
        outcome_ = o;
    }
    AdmitState state_ = AdmitState::Idle;
    AdmitOutcome outcome_ = AdmitOutcome::None;
    Reason reason_ = Reason::None;
    ActorKey key_;
    uint64_t startMs_ = 0, deadlineMs_ = 0;
    int claimPosts_ = 0;
    persist::TransferId transferId_{};
    uint64_t leaseEpoch_ = 0;
};

inline const char* StateName(State s)
{
    switch (s) {
    case State::Idle: return "Idle";
    case State::Requested: return "Requested";
    case State::Issuing: return "Issuing";
    case State::Issued: return "Issued";
    case State::Handed: return "Handed";
    case State::Done: return "Done";
    case State::Failed: return "Failed";
    case State::Aborted: return "Aborted";
    }
    return "?";
}
inline const char* ReasonName(Reason r)
{
    switch (r) {
    case Reason::None: return "none";
    case Reason::IngressNotAttested: return "ingress_not_attested";
    case Reason::Disconnected: return "disconnected";
    case Reason::LeaseLost: return "lease_lost";
    case Reason::RequestTimeout: return "request_timeout";
    case Reason::IssueTimeout: return "issue_timeout";
    case Reason::HandoffTimeout: return "handoff_timeout";
    case Reason::IssueRefused: return "issue_refused";
    case Reason::IssueUnknown: return "issue_unknown";
    case Reason::Cancelled: return "cancelled";
    }
    return "?";
}

} // namespace mmo::core::transfer
