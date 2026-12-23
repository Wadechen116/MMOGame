#pragma once
// GuildInviteBook: guild invitation v1 pending-invite book (owner: Claude). Pure, header-only, no I/O and no globals;
// owned and mutated only by the GameServer tick thread. Contract: build-reports/guild-invite-wire-20261223/DESIGN.md.
//
// Each invite binds the target's permanent character id AND the target connection generation, the inviter's
// character id and generation, the guild, and an id from a monotonic counter. The counter never wraps and never
// reuses a value during the process: when it is exhausted every new invite is refused (a refresh needs no new id).
// Expiry uses the caller's monotonic clock (milliseconds); the wire ttlMs is presentation only.
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace mmo::core::guildinv {

inline constexpr uint32_t kTtlMs = 60000;          // GuildInviteWire::MaxTtlMs; Ready advertises it
inline constexpr std::size_t kMaxOutgoing = 5;     // per inviter character; Ready advertises it
// One incoming invite per target is structural: the book is keyed by the target character.

struct Invite {
    uint32_t id = 0;
    int64_t target = 0;        // permanent character id
    uint64_t targetGen = 0;    // target connection generation at offer time
    uint32_t targetSid = 0;
    int64_t inviter = 0;
    uint64_t inviterGen = 0;
    uint32_t inviterSid = 0;
    uint32_t guild = 0;
    int64_t expiresAtMs = 0;   // monotonic
};

enum class OfferResult {
    Created,         // new id allocated
    Refreshed,       // same inviter/guild/target live invite: same id, new expiry and bindings
    Invalid,         // zero ids / self invite
    TargetBusy,      // target already holds a live invite from another guild or another inviter
    InviterLimit,    // inviter already has kMaxOutgoing live invites
    Exhausted,       // the id counter is used up: refused, never wrapped
};

enum class TakeResult {
    Ok,         // removed and returned
    Unknown,    // no such id (late / never issued): nothing changed
    NotYours,   // id exists but is bound to another character or generation: nothing changed
    Expired,    // id was the caller's but past its expiry: removed and returned (caller sends reason 2)
};

class GuildInviteBook {
public:
    // [firstId, lastId] is the whole id space of this process (tests shrink it to reach exhaustion).
    explicit GuildInviteBook(uint32_t firstId = 1, uint32_t lastId = UINT32_MAX)
        : next_(firstId == 0 ? 1 : firstId), last_(lastId) {}

    // `replaced` receives an expired invite of the same target that this offer dropped (caller sends reason 2).
    OfferResult Offer(int64_t target, uint64_t targetGen, uint32_t targetSid, int64_t inviter, uint64_t inviterGen,
        uint32_t inviterSid, uint32_t guild, int64_t nowMs, Invite& out, std::vector<Invite>* replaced = nullptr)
    {
        out = Invite{};
        if (target <= 0 || inviter <= 0 || guild == 0 || target == inviter) return OfferResult::Invalid;
        auto it = byTarget_.find(target);
        if (it != byTarget_.end() && nowMs >= it->second.expiresAtMs)
        {
            if (replaced) replaced->push_back(it->second);
            byTarget_.erase(it);
            it = byTarget_.end();
        }
        if (it != byTarget_.end())
        {
            Invite& v = it->second;
            if (v.inviter != inviter || v.guild != guild) return OfferResult::TargetBusy;
            v.targetGen = targetGen; v.targetSid = targetSid;
            v.inviterGen = inviterGen; v.inviterSid = inviterSid;
            v.expiresAtMs = nowMs + (int64_t)kTtlMs;
            out = v;
            return OfferResult::Refreshed;
        }
        if (OutgoingCount(inviter, nowMs) >= kMaxOutgoing) return OfferResult::InviterLimit;
        if (exhausted_ || next_ > last_) { exhausted_ = true; return OfferResult::Exhausted; }
        Invite v;
        v.id = (uint32_t)next_;
        if (next_ == last_) exhausted_ = true; else ++next_;
        v.target = target; v.targetGen = targetGen; v.targetSid = targetSid;
        v.inviter = inviter; v.inviterGen = inviterGen; v.inviterSid = inviterSid;
        v.guild = guild;
        v.expiresAtMs = nowMs + (int64_t)kTtlMs;
        byTarget_[target] = v;
        out = v;
        return OfferResult::Created;
    }

    // The bound target answers `id`. Only the exact (id, target, generation) binding consumes the invite.
    TakeResult Take(uint32_t id, int64_t target, uint64_t targetGen, int64_t nowMs, Invite& out)
    {
        out = Invite{};
        if (id == 0) return TakeResult::Unknown;
        auto it = byTarget_.find(target);
        if (it == byTarget_.end() || it->second.id != id)
            return FindById(id) ? TakeResult::NotYours : TakeResult::Unknown;
        if (it->second.targetGen != targetGen) return TakeResult::NotYours;
        out = it->second;
        byTarget_.erase(it);
        return nowMs >= out.expiresAtMs ? TakeResult::Expired : TakeResult::Ok;
    }

    // Invite-only C2S_GuildJoin: consumes the target's live invite for exactly `guild` and generation.
    TakeResult TakeForGuild(int64_t target, uint64_t targetGen, uint32_t guild, int64_t nowMs, Invite& out)
    {
        out = Invite{};
        auto it = byTarget_.find(target);
        if (it == byTarget_.end()) return TakeResult::Unknown;
        if (it->second.guild != guild || it->second.targetGen != targetGen) return TakeResult::NotYours;
        out = it->second;
        byTarget_.erase(it);
        return nowMs >= out.expiresAtMs ? TakeResult::Expired : TakeResult::Ok;
    }

    const Invite* IncomingFor(int64_t target) const
    {
        auto it = byTarget_.find(target);
        return it == byTarget_.end() ? nullptr : &it->second;
    }
    const Invite* FindById(uint32_t id) const
    {
        for (const auto& kv : byTarget_)
            if (kv.second.id == id) return &kv.second;
        return nullptr;
    }
    std::size_t OutgoingCount(int64_t inviter, int64_t nowMs) const
    {
        std::size_t n = 0;
        for (const auto& kv : byTarget_)
            if (kv.second.inviter == inviter && nowMs < kv.second.expiresAtMs) ++n;
        return n;
    }
    std::size_t Size() const { return byTarget_.size(); }
    bool Exhausted() const { return exhausted_ || next_ > last_; }

    // Removes and returns every invite for which pred(invite) is true.
    template <typename Pred>
    std::vector<Invite> RemoveIf(Pred pred)
    {
        std::vector<Invite> out;
        for (auto it = byTarget_.begin(); it != byTarget_.end();)
        {
            if (pred(it->second)) { out.push_back(it->second); it = byTarget_.erase(it); }
            else ++it;
        }
        return out;
    }
    std::vector<Invite> RemoveExpired(int64_t nowMs)
    {
        return RemoveIf([&](const Invite& v) { return nowMs >= v.expiresAtMs; });
    }
    // Disconnect / replacement of `character`: every invite it sent or holds.
    std::vector<Invite> RemoveCharacter(int64_t character)
    {
        return RemoveIf([&](const Invite& v) { return v.inviter == character || v.target == character; });
    }

private:
    uint64_t next_;     // 64-bit: next_ == last_ + 1 is representable, so the counter never wraps to a used value
    uint64_t last_;
    bool exhausted_ = false;
    std::unordered_map<int64_t, Invite> byTarget_;
};

}  // namespace mmo::core::guildinv
