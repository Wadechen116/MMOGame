#pragma once
// Shared validation + canonical request fingerprints for every WorldStore backend (owner: Claude lane).
// Both backends MUST use these so a RequestId replays identically whichever engine stores it.
#include "IWorldStore.h"
#include "CharacterLeaseRules.h"
#include "RepoRules.h"
#include "PartyAwardPlan17.h"

#include <cstdint>
#include <cstring>
#include <limits>
#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace mmo::store::detail {

constexpr size_t kMaxPayload = 64 * 1024, kMaxState = 64 * 1024;
constexpr int64_t kMaxCharValue = 0xffffffffLL;  // exp/gold are uint32 in the game
constexpr int64_t kMaxStack = persist::rules::kMaxItemStack;  // one bound for saves and pickups
constexpr int kMaxSlots = 256;                   // same bound as CharacterRepo::Save
constexpr uint32_t kMaxTtlMs = 600000;
enum : int { kReqPickup = 1, kReqKill = 2, kReqAppend = 3, kReqExpire = 4 };
constexpr int kReqKillParty = 5;  // schema17 CommitKillParty16 (own kind: a RequestId never crosses kinds)
constexpr size_t kMaxExpireItems = 4096;
constexpr size_t kMaxHpBatch = 1024;  // CheckpointMonsterHp entries per call
constexpr float kMaxCoord = 1.0e7f;  // drop positions: finite, |v| <= kMaxCoord

// CommitKill reward sum (EXP64 prep): bound-before-add, no signed overflow. Same result as the historical
// std::min(kMaxCharValue, cur + reward) for every in-profile row (0 <= cur <= kMaxCharValue, ValidateKill bounds
// reward to 0..kMaxCharValue). A stored value outside the v15 profile (negative or above the cap) is refused
// instead of being silently rewritten to the cap (the old expression could also overflow int64 there).
inline bool CheckedCappedRewardSum(int64_t cur, int64_t reward, int64_t& out)
{
    if (cur < 0 || cur > kMaxCharValue || reward < 0 || reward > kMaxCharValue) return false;
    out = reward > kMaxCharValue - cur ? kMaxCharValue : cur + reward;
    return true;
}

inline int64_t S(uint64_t v) { int64_t r; std::memcpy(&r, &v, sizeof r); return r; }
inline uint64_t U(int64_t v) { uint64_t r; std::memcpy(&r, &v, sizeof r); return r; }

struct Fp {
    std::string b;
    Fp& U64(uint64_t v) { for (int i = 0; i < 8; i++) b.push_back(char((v >> (8 * i)) & 0xff)); return *this; }
    Fp& I64(int64_t v) { return U64(uint64_t(v)); }
    Fp& Str(const std::string& s) { U64(s.size()); b += s; return *this; }
    Fp& Region(const RegionKey& r) { return U64(r.world).U64(r.map).U64(r.region); }
};

// Validates and fingerprints. Return InvalidInput or Ok.
inline WErr AppendFp(const Fence& f, uint64_t expectedSeq, const std::vector<Event>& events,
                     const std::vector<EntityState>& upserts, std::string& out)
{
    if (events.empty() || events.size() > 4096 || upserts.size() > 4096) return WErr::InvalidInput;
    if (expectedSeq > UINT64_MAX / 2) return WErr::InvalidInput;
    Fp fp;
    fp.Region(f.region).U64(expectedSeq).U64(events.size());
    for (const auto& e : events) {
        if (e.type == 0 || e.payload.size() > kMaxPayload) return WErr::InvalidInput;
        fp.U64(e.type).Str(e.payload);
    }
    for (const auto& u : upserts) {
        if (u.entityId == 0 || u.kind == 0 || u.generation == 0 || u.version == 0 || u.state.size() > kMaxState)
            return WErr::InvalidInput;
        fp.U64(u.entityId).U64(u.kind).U64(u.generation).U64(u.version).U64(u.alive).Str(u.state);
    }
    out = std::move(fp.b);
    return WErr::Ok;
}

// Shape validation of the actor fence (characterId must be the rewarded character). allowUnfenced: fixture flag.
inline WErr ValidateActor(const ActorFence& a, int64_t characterId, bool allowUnfenced)
{
    if (a.Empty()) return allowUnfenced ? WErr::Ok : WErr::InvalidInput;
    if (a.characterId != characterId || a.node == 0 || a.boot == 0 || a.epoch == 0 || a.epoch > persist::lease::kMaxEpoch ||
        a.expectedDataVersion < 0)
        return WErr::InvalidInput;
    return WErr::Ok;
}

// Lease decision for the actor (row read under lock, now = fresh DB clock).
inline WErr CheckActorLease(const ActorFence& a, const persist::lease::Row& r, int64_t nowMs)
{
    if (!r.exists || r.node != a.node || r.boot != a.boot || r.epoch != a.epoch) return WErr::ActorNotOwner;
    if (r.expiresDbMs <= nowMs) return WErr::ActorLeaseExpired;
    return WErr::Ok;
}

// Loot window deadlines created + lootOwnerMs / + lootPublicMs (KillFp already checked 0 <= owner <= public <=
// kMaxLootWindowMs). Fails closed, before any write of the kill, on a zero/negative clock or when created + public
// would pass INT64_MAX; never saturates.
inline bool LootWindowsFit(int64_t created, int64_t lootPublicMs)
{
    return created > 0 && lootPublicMs >= 0 && created <= std::numeric_limits<int64_t>::max() - lootPublicMs;
}

// maxExpReward: the EXP award domain chosen by the caller from its store profile (Legacy: kMaxCharValue, the
// default; Exp16: INT64_MAX). The gold domain is always kMaxCharValue; the fingerprint keeps the full I64 award.
inline WErr KillFp(const Fence& f, const KillRequest& k, std::string& out, int64_t maxExpReward = kMaxCharValue)
{
    if (k.entityId == 0 || k.generation == 0 || k.killerCharacterId <= 0 || k.expReward < 0 || k.goldReward < 0 ||
        k.expReward > maxExpReward || k.goldReward > kMaxCharValue || k.drops.size() > 64 ||
        k.eventPayload.size() > kMaxPayload || k.finalState.empty() || k.finalState.size() > kMaxState)
        return WErr::InvalidInput;
    Fp fp;
    fp.Region(f.region).U64(k.entityId).U64(k.generation).I64(k.killerCharacterId).I64(k.expReward).I64(k.goldReward)
        .Str(k.eventPayload).Str(k.finalState).U64(k.drops.size());
    for (const auto& d : k.drops) {
        if (d.entityId == 0 || d.generation == 0 || d.itemId <= 0 || d.count <= 0 || d.count > kMaxStack) return WErr::InvalidInput;
        if (!std::isfinite(d.x) || !std::isfinite(d.y) || std::fabs(d.x) > kMaxCoord || std::fabs(d.y) > kMaxCoord)
            return WErr::InvalidInput;
        fp.U64(d.entityId).U64(d.generation).I64(d.itemId).I64(d.count);
    }
    // Positions (schema v6) are part of the fingerprint. Backward compatible: a kill whose drops all lie at (0,0)
    // (every pre-v6 request) keeps the exact pre-v6 fingerprint; otherwise a tag + the bit patterns are appended.
    bool anyPos = false;
    for (const auto& d : k.drops) anyPos = anyPos || d.x != 0.0f || d.y != 0.0f;
    if (anyPos) {
        fp.U64(0x50534f50ull);  // "POSP"
        for (const auto& d : k.drops) {
            const float fx = d.x == 0.0f ? 0.0f : d.x, fy = d.y == 0.0f ? 0.0f : d.y;  // -0 == +0
            uint32_t bx, by;
            std::memcpy(&bx, &fx, 4);
            std::memcpy(&by, &fy, 4);
            fp.U64(bx).U64(by);
        }
    }
    // Loot set (schema v13): part of the fingerprint only when present, so every pre-v13 request (no loot set)
    // keeps its exact fingerprint. Validation: see KillRequest::lootEligible.
    if (!k.lootEligible.empty()) {
        if (k.lootEligible.size() > kMaxLootEligible || k.lootOwnerMs < 0 || k.lootOwnerMs > k.lootPublicMs ||
            k.lootPublicMs > kMaxLootWindowMs)
            return WErr::InvalidInput;
        bool hasKiller = false;
        for (size_t i = 0; i < k.lootEligible.size(); i++) {
            const int64_t c = k.lootEligible[i];
            if (c <= 0) return WErr::InvalidInput;
            for (size_t j = 0; j < i; j++)
                if (k.lootEligible[j] == c) return WErr::InvalidInput;
            hasKiller = hasKiller || c == k.killerCharacterId;
        }
        if (!hasKiller) return WErr::InvalidInput;
        fp.U64(0x544f4f4cull);  // "LOOT"
        fp.I64(k.lootOwnerMs).I64(k.lootPublicMs).U64(k.lootEligible.size());
        for (const int64_t c : k.lootEligible) fp.I64(c);
    } else if (k.lootOwnerMs != 0 || k.lootPublicMs != 0) {
        return WErr::InvalidInput;  // windows without a loot set
    }
    out = std::move(fp.b);
    return WErr::Ok;
}

// Loot window decision of CommitPickup (schema v13). owner 0 = public item (pre-v13 row or a kill without a loot
// set). Windows only ever open as time passes, so a decision taken at an earlier clock reading of the same
// transaction is conservative. `eligible`: picker is in the item's captured eligible set.
inline bool LootAllows(int64_t owner, int64_t ownerUntilMs, int64_t publicAtMs, bool eligible, int64_t picker, int64_t nowMs)
{
    if (owner == 0 || picker == owner || nowMs >= publicAtMs) return true;
    return nowMs >= ownerUntilMs && eligible;
}

inline WErr PickupFp(const Fence& f, const PickupRequest& p, std::string& out)
{
    if (p.entityId == 0 || p.generation == 0 || p.characterId <= 0 || p.maxSlots <= 0 || p.maxSlots > kMaxSlots ||
        p.eventPayload.size() > kMaxPayload)
        return WErr::InvalidInput;
    Fp fp;
    fp.Region(f.region).U64(p.entityId).U64(p.generation).I64(p.characterId).I64(p.maxSlots).Str(p.eventPayload);
    out = std::move(fp.b);
    return WErr::Ok;
}

// Validates, canonicalizes (sorted by entityId, generation) and fingerprints an expire request. Duplicate keys,
// zero ids/generations, an empty list or more than kMaxExpireItems -> InvalidInput. expectedSeq is NOT part of
// the fingerprint (a retry after a sequence resync keeps its RequestId, like CommitKill/CommitPickup).
inline WErr ExpireFp(const Fence& f, const std::vector<ItemKey>& items, std::vector<ItemKey>& sorted, std::string& out)
{
    if (items.empty() || items.size() > kMaxExpireItems) return WErr::InvalidInput;
    sorted = items;
    std::sort(sorted.begin(), sorted.end(), [](const ItemKey& a, const ItemKey& b) {
        return a.entityId != b.entityId ? a.entityId < b.entityId : a.generation < b.generation;
    });
    Fp fp;
    fp.Region(f.region).U64(sorted.size());
    for (size_t i = 0; i < sorted.size(); i++) {
        const auto& k = sorted[i];
        if (k.entityId == 0 || k.generation == 0) return WErr::InvalidInput;
        if (i > 0 && sorted[i - 1].entityId == k.entityId && sorted[i - 1].generation == k.generation) return WErr::InvalidInput;
        fp.U64(k.entityId).U64(k.generation);
    }
    out = std::move(fp.b);
    return WErr::Ok;
}

// CheckpointMonsterHp input: 1..kMaxHpBatch entries, entityId/generation != 0, hp >= 1, x/y finite with
// |v| <= kMaxCoord (the store does not know map bounds), no entity twice.
inline WErr ValidateHpBatch(const std::vector<MonsterHp>& batch)
{
    if (batch.empty() || batch.size() > kMaxHpBatch) return WErr::InvalidInput;
    std::vector<uint64_t> ids;
    ids.reserve(batch.size());
    for (const auto& h : batch) {
        if (h.entityId == 0 || h.generation == 0 || h.hp < 1) return WErr::InvalidInput;
        if (!std::isfinite(h.x) || !std::isfinite(h.y) || std::fabs(h.x) > kMaxCoord || std::fabs(h.y) > kMaxCoord)
            return WErr::InvalidInput;
        ids.push_back(h.entityId);
    }
    std::sort(ids.begin(), ids.end());
    if (std::adjacent_find(ids.begin(), ids.end()) != ids.end()) return WErr::InvalidInput;
    return WErr::Ok;
}

// LoadRegion: the stored checkpoint counts only for this life of an alive monster (0 = none).
inline int32_t CheckpointHpOf(const EntityState& e, int64_t hp, uint64_t hpGeneration)
{
    if (e.kind != 2 || !e.alive || hpGeneration != e.generation || hp < 1 || hp > INT32_MAX) return 0;
    return int32_t(hp);
}

// LoadRegion (v11): the stored position counts only together with a valid HP checkpoint of this life and only if
// both columns are set (NULL = HP-only row from before v11) and finite.
inline void CheckpointPosOf(EntityState& e, bool hasPos, double x, double y)
{
    e.hasCheckpointPos = false;
    e.checkpointX = e.checkpointY = 0;
    if (e.checkpointHp < 1 || !hasPos || !std::isfinite(x) || !std::isfinite(y) || std::fabs(x) > kMaxCoord ||
        std::fabs(y) > kMaxCoord)
        return;
    e.hasCheckpointPos = true;
    e.checkpointX = float(x);
    e.checkpointY = float(y);
}

// Event payload of ExpireGroundItems (see kEventExpire). outcomes[i] belongs to sorted[i].
inline std::string ExpirePayload(const std::vector<ItemKey>& sorted, const std::vector<uint8_t>& outcomes)
{
    Fp p;
    p.b = "expire";
    for (size_t i = 0; i < sorted.size(); i++) {
        p.U64(sorted[i].entityId).U64(sorted[i].generation);
        p.b.push_back(char(outcomes[i]));
    }
    return std::move(p.b);
}

// ---------------------------------------------------------------- schema17 party award (shared by both backends)
// One participant of a party kill: the killer and every recipient, each exactly once, ascending CharId.
struct PartyParticipant {
    int64_t characterId = 0;
    ActorFence fence;
    uint8_t role = 0;           // PartyAwardRole
    int64_t level = 0;          // recipient: frozen own level (checked against the locked row); killer-only: 0
    int64_t expIntended = 0, goldIntended = 0;
};

inline bool SameFence(const ActorFence& a, const ActorFence& b)
{
    return a.characterId == b.characterId && a.node == b.node && a.boot == b.boot && a.epoch == b.epoch &&
           a.expectedDataVersion == b.expectedDataVersion;
}

// Validates a LocalRoster request (the caller has already answered Durable with Unsupported), recomputes the award
// plan from the frozen inputs (party17::BuildPlan == ComposeApproved per recipient + equal gold split + killer
// fallback) and refuses any line that differs, and builds the canonical fingerprint:
//   KillFp(base, EXP domain INT64_MAX) + "PRTY17" + mode + partyId + expectedPartyGeneration + monsterLevel +
//   eligibleN + count + per line (characterId, level, expIntended, goldIntended).
// Fences are NOT fingerprinted (same rule as KillRequest::actor): a replay returns the stored outcome.
inline WErr KillPartyFp(const Fence& f, const KillPartyRequest& p, bool allowUnfenced, std::string& out,
                        std::vector<PartyParticipant>& parts)
{
    parts.clear();
    if (p.mode != uint8_t(PartyAwardMode::LocalRoster)) return WErr::InvalidInput;
    if (p.partyId != 0 || p.expectedPartyGeneration != 0) return WErr::InvalidInput;
    if (p.awards.size() > party17::kMaxRecipients || size_t(p.eligibleN) != p.awards.size()) return WErr::InvalidInput;
    std::string base;
    if (WErr e = KillFp(f, p.base, base, (std::numeric_limits<int64_t>::max)()); e != WErr::Ok) return e;
    const int64_t killer = p.base.killerCharacterId;
    if (WErr e = ValidateActor(p.base.actor, killer, allowUnfenced); e != WErr::Ok) return e;
    std::vector<party17::Member> members;
    members.reserve(p.awards.size());
    for (const auto& l : p.awards) {
        if (WErr e = ValidateActor(l.fence, l.characterId, allowUnfenced); e != WErr::Ok) return e;
        if (l.characterId == killer && !SameFence(l.fence, p.base.actor)) return WErr::InvalidInput;
        members.push_back({l.characterId, l.level});
    }
    const party17::Plan plan = party17::BuildPlan(p.base.expReward, p.base.goldReward, p.monsterLevel, members);
    if (!plan || plan.lines.size() != p.awards.size()) return WErr::InvalidInput;
    for (size_t i = 0; i < plan.lines.size(); ++i) {
        const auto& a = plan.lines[i];
        const auto& l = p.awards[i];
        if (a.characterId != l.characterId || a.level != l.level || a.expIntended != l.expIntended ||
            a.goldIntended != l.goldIntended)
            return WErr::InvalidInput;
    }
    Fp fp;
    fp.b = std::move(base);
    fp.U64(0x373159545250ull);  // "PRTY17"
    fp.U64(p.mode).I64(p.partyId).U64(p.expectedPartyGeneration).I64(p.monsterLevel).U64(p.eligibleN).U64(p.awards.size());
    for (const auto& l : p.awards) fp.I64(l.characterId).I64(l.level).I64(l.expIntended).I64(l.goldIntended);
    // Participants: killer U recipients, ascending CharId, each once.
    bool killerIsRecipient = false;
    for (const auto& l : p.awards) {
        if (l.characterId == killer) killerIsRecipient = true;
        parts.push_back({l.characterId, l.fence, uint8_t(PartyAwardRole::Recipient), l.level, l.expIntended, l.goldIntended});
    }
    if (!killerIsRecipient) {
        const bool fallback = p.awards.empty();
        parts.push_back({killer, p.base.actor,
                         uint8_t(fallback ? PartyAwardRole::KillerFallbackGold : PartyAwardRole::KillerOnly), 0, 0,
                         fallback ? plan.killerFallbackGold : 0});
    }
    std::sort(parts.begin(), parts.end(), [](const PartyParticipant& a, const PartyParticipant& b) { return a.characterId < b.characterId; });
    out = std::move(fp.b);
    return WErr::Ok;
}

} // namespace mmo::store::detail
