#include "WorldAuthority.h"

#include <chrono>
#include <cmath>
#include <random>
#include <cstdio>
#include <cstdlib>

namespace mmo::core::world {

store::RegionKey RegionOf(uint32_t mapId) { return {kWorldId, mapId, kRegionId}; }

uint64_t MonsterEntityId(uint32_t mapId, uint32_t wireId) { return (uint64_t(mapId) << 32) | wireId; }

bool MonsterWireOf(uint32_t mapId, uint64_t entityId, uint32_t& wireId)
{
    if ((entityId >> 63) != 0 || (entityId >> 32) != mapId || uint32_t(entityId) == 0) return false;
    wireId = uint32_t(entityId);
    return true;
}

bool DropEntityId(uint32_t mapId, uint32_t monsterWire, uint64_t generation, uint32_t index, uint64_t& out)
{
    if (mapId == 0 || mapId > kMaxMapId || monsterWire == 0 || monsterWire > kMaxMonsterWire || generation == 0 ||
        generation > kMaxDropGeneration || index >= kMaxDropsPerKill)
        return false;
    out = (1ull << 63) | (uint64_t(mapId) << 47) | (uint64_t(monsterWire) << 30) | (generation << 4) | index;
    return true;
}

bool DecodeDropEntityId(uint64_t id, uint32_t& mapId, uint32_t& monsterWire, uint64_t& generation, uint32_t& index)
{
    if ((id >> 63) == 0) return false;
    mapId = uint32_t((id >> 47) & 0xffff);
    monsterWire = uint32_t((id >> 30) & kMaxMonsterWire);
    generation = (id >> 4) & kMaxDropGeneration;
    index = uint32_t(id & 0xf);
    return mapId != 0 && monsterWire != 0 && generation != 0;
}

std::string EncodeMonsterState(const MonsterState& s)
{
    char buf[96];
    std::snprintf(buf, sizeof buf, "m1 %u %.3f %.3f %d", s.type, double(s.x), double(s.y), s.hp);
    return buf;
}

bool DecodeMonsterState(const std::string& blob, MonsterState& out)
{
    // Locale-independent parse: "m1 <uint> <float> <float> <int>".
    if (blob.rfind("m1 ", 0) != 0) return false;
    const char* p = blob.c_str() + 3;
    char* end = nullptr;
    const unsigned long type = std::strtoul(p, &end, 10);
    if (end == p) return false;
    p = end;
    const double x = std::strtod(p, &end);
    if (end == p) return false;
    p = end;
    const double y = std::strtod(p, &end);
    if (end == p) return false;
    p = end;
    const long hp = std::strtol(p, &end, 10);
    if (end == p || *end != '\0') return false;
    if (!std::isfinite(x) || !std::isfinite(y) || type > 0xff) return false;
    out.type = uint32_t(type);
    out.x = float(x);
    out.y = float(y);
    out.hp = int32_t(hp);
    return true;
}

RegionPlan PlanRegion(const store::RegionSnapshot& snap, uint32_t mapId, uint32_t monsterCount)
{
    RegionPlan plan;
    plan.monsters.resize(monsterCount);
    std::vector<bool> seen(monsterCount, false);
    for (const auto& e : snap.entities) {
        uint32_t wire = 0;
        if (e.kind != kMonsterKind || !MonsterWireOf(mapId, e.entityId, wire) || wire > monsterCount) {
            ++plan.ignored;
            continue;
        }
        MonsterLife& m = plan.monsters[wire - 1];
        m.generation = e.generation;
        m.version = e.version;
        m.alive = e.alive;
        m.hasState = DecodeMonsterState(e.state, m.state);
        m.checkpointHp = e.alive ? e.checkpointHp : 0;  // the store reports only this life's checkpoint
        m.hasCheckpointPos = e.alive && m.checkpointHp > 0 && e.hasCheckpointPos;
        m.checkpointX = m.hasCheckpointPos ? e.checkpointX : 0.0f;
        m.checkpointY = m.hasCheckpointPos ? e.checkpointY : 0.0f;
        seen[wire - 1] = true;
    }
    for (uint32_t i = 0; i < monsterCount; i++)
        if (!seen[i]) plan.create.push_back(i + 1);
    for (const auto& g : snap.items) {
        RestoredItem r;
        r.entityId = g.entityId;
        r.generation = g.generation;
        r.itemId = g.itemId;
        r.count = g.count;
        r.lootOwner = g.lootOwner;
        r.lootPublicAtDbMs = g.lootPublicAtDbMs;
        r.hasPosition = g.x != 0.0f || g.y != 0.0f;
        r.x = g.x;
        r.y = g.y;
        uint32_t m = 0, idx = 0;
        uint64_t gen = 0;
        if (!DecodeDropEntityId(g.entityId, m, r.monsterWire, gen, idx) || m != mapId || r.monsterWire > monsterCount)
            r.monsterWire = 0;  // still restored, at a fallback position
        plan.items.push_back(r);
    }
    return plan;
}

int32_t RestoredMonsterHp(const MonsterLife& life, int32_t maxHp)
{
    const int32_t cap = maxHp < 1 ? 1 : maxHp;
    if (!life.alive || life.checkpointHp < 1) return cap;
    return life.checkpointHp < cap ? life.checkpointHp : cap;
}

bool RestoredMonsterPos(const MonsterLife& life, float mapW, float mapH, float& x, float& y)
{
    if (!life.alive || !life.hasCheckpointPos || life.checkpointHp < 1) return false;
    const float cx = life.checkpointX, cy = life.checkpointY;
    if (!std::isfinite(cx) || !std::isfinite(cy) || !(cx > 0.0f && cy > 0.0f && cx < mapW && cy < mapH)) return false;
    x = cx;
    y = cy;
    return true;
}

void MonsterMoveThrottle::Reset(size_t monsterCount) { last_.assign(monsterCount, P{}); }

void MonsterMoveThrottle::Note(size_t index, float x, float y)
{
    if (index >= last_.size()) return;
    last_[index] = P{true, x, y};
}

bool MonsterMoveThrottle::Moved(size_t index, float x, float y) const
{
    if (index >= last_.size()) return false;
    const P& p = last_[index];
    if (!p.set) return true;
    const float dx = x - p.x, dy = y - p.y;
    return dx * dx + dy * dy > threshold_ * threshold_;
}

void PlaceRestoredItem(const RestoredItem& it, float mapW, float mapH, bool haveMonster, float monsterX, float monsterY,
                       float& x, float& y)
{
    auto inside = [&](float px, float py) {
        return std::isfinite(px) && std::isfinite(py) && px > 0 && py > 0 && px < mapW && py < mapH;
    };
    if (it.hasPosition && inside(it.x, it.y)) { x = it.x; y = it.y; return; }
    if (haveMonster && inside(monsterX, monsterY)) { x = monsterX; y = monsterY; return; }
    x = mapW * 0.5f;
    y = mapH * 0.5f;
}

bool IsWorldLeaseLoss(store::WErr e)
{
    return e == store::WErr::NotOwner || e == store::WErr::StaleEpoch || e == store::WErr::ExpiredLease;
}

WriteClass Classify(store::WErr e)
{
    if (e == store::WErr::Ok) return WriteClass::Committed;
    if (IsWorldLeaseLoss(e)) return WriteClass::LeaseLost;
    if (e == store::WErr::Io) return WriteClass::Unknown;
    return WriteClass::Refused;
}

PickupAction ClassifyPickup(store::WErr e)
{
    switch (e) {
    case store::WErr::Ok: return PickupAction::Grant;
    case store::WErr::AlreadyTaken:
    case store::WErr::NotFound: return PickupAction::Gone;
    case store::WErr::InventoryFull: return PickupAction::InventoryFull;
    case store::WErr::Io: return PickupAction::Unknown;
    default: return IsWorldLeaseLoss(e) ? PickupAction::FailStop : PickupAction::Refused;
    }
}

bool GrantInMemory(bool online, bool sameCharacter, bool heldForReload, bool reloadInFlight, bool leaseLost)
{
    return online && sameCharacter && !heldForReload && !reloadInFlight && !leaseLost;
}

bool IsActorRefusal(store::WErr e)
{
    return e == store::WErr::ActorNotOwner || e == store::WErr::ActorLeaseExpired || e == store::WErr::ActorVersionMismatch;
}

GrantGate GateWorldGrant(const GrantGateInput& in)
{
    if (!in.online || in.leaseLost || !in.leaseUsable) return GrantGate::Refuse;
    const bool wait = in.held || in.fenced || in.reloadInFlight || in.savesPending || in.economyDirty || in.grantInFlight;
    if (!wait) return GrantGate::Post;
    return in.waitedMs >= in.maxWaitMs ? GrantGate::Refuse : GrantGate::Wait;
}

GrantApply DecideGrantApply(const GrantApplyInput& in)
{
    if (!in.online || in.leaseLost) return GrantApply::Nothing;
    if (!in.sameSession || in.postedEpoch == 0 || in.postedEpoch != in.currentEpoch) return GrantApply::Reload;
    if (in.held || in.reloadInFlight) return GrantApply::Reload;
    if (in.committedAfter != 0 && in.committedAfter != in.expectedBefore + 1) return GrantApply::Reload;
    if (in.memVersion != in.expectedBefore) return GrantApply::Reload;
    return GrantApply::InMemory;
}

bool KillCommittedIn(const store::RegionSnapshot& snap, uint64_t entityId, uint64_t generation)
{
    for (const auto& e : snap.entities)
        if (e.entityId == entityId) return e.generation > generation || (e.generation == generation && !e.alive);
    return false;
}

bool ItemOnGroundIn(const store::RegionSnapshot& snap, uint64_t entityId)
{
    for (const auto& g : snap.items)
        if (g.entityId == entityId) return true;
    return false;
}

bool LeaseUsable(bool lost, uint64_t nowMs, uint64_t deadlineMs, uint32_t marginMs)
{
    return !lost && nowMs + marginMs < deadlineMs;
}

uint32_t WorldLedger::DrawProcessNonce()
{
    std::random_device rd;  // CSPRNG on MSVC (RtlGenRandom) and Linux libstdc++ (getrandom / /dev/urandom)
    uint64_t x = ((uint64_t)rd() << 32) ^ (uint64_t)rd();
    x ^= (uint64_t)std::chrono::high_resolution_clock::now().time_since_epoch().count();
    // splitmix64 finalizer: spread the clock bits so a weak random_device still yields distinct nonces.
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    x ^= x >> 31;
    return (uint32_t)(x ^ (x >> 32));
}

bool WorldLedger::TryNextRequest(store::RequestId& out)
{
    if (counter_ == UINT32_MAX) return false;
    out = { boot_, ((uint64_t)nonce_ << 32) | (uint64_t)++counter_ };
    return true;
}

store::RequestId WorldLedger::NextRequest()
{
    store::RequestId r;
    if (!TryNextRequest(r)) {
        std::fprintf(stderr, "[WORLD] FATAL: world RequestId counter exhausted (boot=%llu nonce=%08x): fail-stop\n",
            (unsigned long long)boot_, (unsigned)nonce_);
        std::fflush(stderr);
        std::abort();
    }
    return r;
}

bool WorldLedger::BeginKill(const PendingKill& k)
{
    MonsterLife* m = Monster(k.monsterWire);
    if (!m || m->generation == 0 || m->killPending || !m->alive || k.generation != m->generation) return false;
    m->killPending = true;
    m->alive = false;  // dead in memory; the DB decides whether this life's kill (reward/drops) happened
    kills_.emplace(Key{k.request.hi, k.request.lo}, k);
    return true;
}

bool WorldLedger::TakeKill(const store::RequestId& r, PendingKill& out)
{
    auto it = kills_.find(Key{r.hi, r.lo});
    if (it == kills_.end()) return false;
    out = std::move(it->second);
    kills_.erase(it);
    return true;
}

PendingKill* WorldLedger::FindKill(const store::RequestId& r)
{
    auto it = kills_.find(Key{r.hi, r.lo});
    return it == kills_.end() ? nullptr : &it->second;
}

void WorldLedger::ResolveKill(uint32_t wire)
{
    if (MonsterLife* m = Monster(wire)) m->killPending = false;
}

void WorldLedger::AbortKill(uint32_t wire)
{
    if (MonsterLife* m = Monster(wire)) {
        m->killPending = false;
        m->alive = true;  // this life was never killed in the DB
    }
}

bool WorldLedger::BeginPickup(const PendingPickup& p)
{
    if (!pickupItems_.insert(p.itemWire).second) return false;
    pickups_.emplace(Key{p.request.hi, p.request.lo}, p);
    return true;
}

bool WorldLedger::TakePickup(const store::RequestId& r, PendingPickup& out)
{
    auto it = pickups_.find(Key{r.hi, r.lo});
    if (it == pickups_.end()) return false;
    out = std::move(it->second);
    pickups_.erase(it);
    return true;
}

bool ExpiryBatcher::Known(const store::ItemKey& k) const
{
    auto range = known_.equal_range(KeyOf(k));
    for (auto it = range.first; it != range.second; ++it)
        if (it->second.entityId == k.entityId && it->second.generation == k.generation) return true;
    return false;
}

bool ExpiryBatcher::Add(const store::ItemKey& k)
{
    if (k.entityId == 0 || k.generation == 0 || Known(k)) return true;
    if (known_.size() >= maxBacklog_) {
        overflowed_ = true;
        return false;
    }
    known_.emplace(KeyOf(k), k);
    queue_.push_back(k);
    return true;
}

bool ExpiryBatcher::Next(bool leaseUsable, uint64_t nowMs, const std::function<store::RequestId()>& newId,
                         store::RequestId& id, std::vector<store::ItemKey>& items)
{
    if (!leaseUsable) return false;
    if (hasBatch_) {
        if (posted_ || nowMs < notBefore_) return false;
        id = batchId_;
        items = batch_;
        return true;
    }
    if (queue_.empty()) return false;
    const size_t n = queue_.size() < maxBatch_ ? queue_.size() : maxBatch_;
    batch_.assign(queue_.begin(), queue_.begin() + std::ptrdiff_t(n));
    queue_.erase(queue_.begin(), queue_.begin() + std::ptrdiff_t(n));
    batchId_ = newId();
    hasBatch_ = true;
    posted_ = false;
    notBefore_ = 0;
    id = batchId_;
    items = batch_;
    return true;
}

ExpireAction ExpiryBatcher::OnReply(const store::RequestId& r, store::WErr e, uint64_t nowMs)
{
    if (!hasBatch_ || !posted_ || !(r == batchId_)) return ExpireAction::Stale;
    posted_ = false;
    if (e == store::WErr::Io) {
        notBefore_ = nowMs + retryDelayMs_;
        return ExpireAction::Retry;
    }
    if (IsWorldLeaseLoss(e)) return ExpireAction::FailStop;  // batch kept: nothing more is posted anyway
    for (const auto& k : batch_) {
        auto range = known_.equal_range(KeyOf(k));
        for (auto it = range.first; it != range.second; ++it)
            if (it->second.entityId == k.entityId && it->second.generation == k.generation) { known_.erase(it); break; }
    }
    batch_.clear();
    hasBatch_ = false;
    return e == store::WErr::Ok ? ExpireAction::Done : ExpireAction::Dropped;
}

bool WorldItemIndex::Add(uint32_t wire, uint64_t entityId, uint64_t generation)
{
    if (wire == 0 || wireOf_.count(entityId) || items_.count(wire)) return false;
    items_[wire] = {entityId, generation};
    wireOf_[entityId] = wire;
    return true;
}

const WorldItemIndex::Item* WorldItemIndex::Find(uint32_t wire) const
{
    auto it = items_.find(wire);
    return it == items_.end() ? nullptr : &it->second;
}

void WorldItemIndex::Forget(uint32_t wire, bool pickupPending)
{
    if (pickupPending) return;
    auto it = items_.find(wire);
    if (it == items_.end()) return;
    wireOf_.erase(it->second.entityId);
    items_.erase(it);
}

std::vector<uint32_t> WorldItemIndex::Wires() const
{
    std::vector<uint32_t> v;
    v.reserve(items_.size());
    for (const auto& kv : items_) v.push_back(kv.first);
    return v;
}

uint64_t UsableDeadline(uint64_t deadlineMs, uint32_t marginMs)
{
    return deadlineMs > marginMs ? deadlineMs - marginMs : 0;
}

uint64_t AuthorityValidUntil(uint64_t worldUsableDeadlineMs, bool registered, const RegistrationHealth& reg)
{
    if (!registered) return worldUsableDeadlineMs;
    if (reg.failed) return 0;
    return reg.deadlineMs < worldUsableDeadlineMs ? reg.deadlineMs : worldUsableDeadlineMs;
}

} // namespace mmo::core::world
