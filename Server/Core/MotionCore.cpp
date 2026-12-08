#include "MotionCore.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace mmo::motion {

bool MotionSession::Enable(uint16_t version)
{
    if (version != ProtocolVersion) return false;
    version_ = version; enabled_ = true; lastSeq_ = 0; queue_.clear();
    return true;
}

void MotionSession::Disable() { enabled_ = false; version_ = 0; queue_.clear(); }

PushResult MotionSession::Push(const C2S_MoveInput& input)
{
    if (!enabled_) return PushResult::Disabled;
    if (!MotionRules::Valid(input)) return PushResult::Invalid;
    if (input.seq <= lastSeq_ || (!queue_.empty() && input.seq <= queue_.back().seq)) return PushResult::Stale;
    bool dropped = false;
    if (queue_.size() >= MaxQueuedInputs) { queue_.pop_front(); dropped = true; }
    queue_.push_back(input);
    return dropped ? PushResult::QueuedDroppedOldest : PushResult::Queued;
}

std::optional<PoppedInput> MotionSession::PopForTick()
{
    if (!enabled_ || queue_.empty()) return std::nullopt;
    C2S_MoveInput in = queue_.front();
    queue_.pop_front();
    lastSeq_ = in.seq;
    return PoppedInput{in, in.seq};
}

size_t MotionSession::DropQueued()
{
    const size_t n = queue_.size();
    if (n) lastSeq_ = queue_.back().seq;
    queue_.clear();
    return n;
}

bool Quantize(float value, int32_t& out)
{
    if (!std::isfinite(value) || std::abs(value) > 1e7f) return false;
    const double scaled = double(value) * QuantScale;
    const long long q = std::llround(scaled);
    if (q < -640000000LL || q > 640000000LL) return false;
    out = int32_t(q);
    return true;
}

bool QuantizePosition(float x, float y, int32_t& qx, int32_t& qy)
{
    if (!MotionRules::Position(x, y)) return false;
    int32_t a = 0, b = 0;
    if (!Quantize(x, a) || !Quantize(y, b)) return false;
    qx = a; qy = b;
    return true;
}

const char* ToString(SnapshotError e)
{
    switch (e) {
    case SnapshotError::None: return "none";
    case SnapshotError::TooManyEntities: return "too many entities (>64 parts x 200)";
    case SnapshotError::InvalidEntity: return "invalid entity";
    case SnapshotError::DuplicateEntity: return "duplicate entity";
    case SnapshotError::ValidatorRejected: return "validator rejected part";
    }
    return "?";
}

static uint64_t Key(uint8_t kind, uint32_t id) { return (uint64_t(kind) << 32) | id; }

static bool Same(const MotionEntity& a, const MotionEntity& b)
{ return a.qx == b.qx && a.qy == b.qy && a.direction == b.direction && a.state == b.state; }

// MotionRules::Snapshot minus its O(count^2) per-part duplicate scan. Duplicates are already rejected for the whole
// snapshot (all parts) by the sorted-key check in BuildInto, which is strictly stronger than the per-part scan; the
// header, size and per-entity rules are re-checked here on the exact bytes. The randomized equivalence test compares
// every result against the reference builder, which calls MotionRules::Snapshot itself.
static bool PartWellFormed(const char* bytes, size_t size)
{
    if (size < sizeof(S2C_WorldSnapshot)) return false;
    S2C_WorldSnapshot p{}; std::memcpy(&p, bytes, sizeof p);
    if (p.flags > 1 || p.count > MotionRules::MaxEntitiesPerPart || !p.partCount || p.partCount > MotionRules::MaxParts ||
        p.partIndex >= p.partCount || size != sizeof p + size_t(p.count) * sizeof(MotionEntity)) return false;
    for (size_t i = 0; i < p.count; ++i) {
        MotionEntity e;
        std::memcpy(&e, bytes + sizeof p + i * sizeof(MotionEntity), sizeof(MotionEntity));
        if (!MotionRules::Valid(e)) return false;
    }
    return true;
}

size_t SnapshotBuilder::LastSentCount(uint32_t observerId) const
{
    auto it = lastSent_.find(observerId);
    return it == lastSent_.end() ? 0 : it->second.size();
}

SnapshotBuilder::Prepared SnapshotBuilder::Prepare(const AoiEntity& a)
{
    Prepared p{};
    MotionEntity e{};
    e.id = a.id; e.kind = a.kind; e.direction = a.direction; e.state = a.state;
    int32_t qx = 0, qy = 0; // locals: MotionEntity is packed, never bind references to its fields
    const bool quantized = QuantizePosition(a.x, a.y, qx, qy);
    e.qx = qx; e.qy = qy;
    p.q = e; p.key = Key(e.kind, e.id);
    p.valid = quantized && MotionRules::Valid(e);
    return p;
}

bool SnapshotBuilder::BuildInto(uint32_t observerId, ServerTick tick, const AoiEntity* aoi, size_t count,
                                bool keyframe, SnapshotResult& r)
{
    if (count > MaxSnapshotEntities) return BuildPreparedInto(observerId, tick, nullptr, count, keyframe, r);
    prep_.resize(count);
    for (size_t i = 0; i < count; ++i) prep_[i] = Prepare(aoi[i]);
    return BuildPreparedInto(observerId, tick, prep_.data(), count, keyframe, r);
}

bool SnapshotBuilder::BuildPreparedInto(uint32_t observerId, ServerTick tick, const Prepared* aoi, size_t count,
                                        bool keyframe, SnapshotResult& r)
{
    r.error = SnapshotError::None; r.entityCount = 0;
    if (!r.parts.empty() && spare_.capacity() < r.parts[0].capacity()) spare_.swap(r.parts[0]); // recycle the buffer
    r.parts.clear();
    auto prevIt = lastSent_.find(observerId);
    if (prevIt == lastSent_.end()) keyframe = true;
    r.keyframe = keyframe;
    if (count > MaxSnapshotEntities) { r.error = SnapshotError::TooManyEntities; return false; }

    // Fast path (the common case: AOI views are key-sorted and fit one part): every entity valid and keys strictly
    // increasing means no duplicate and no invalid entity, so one pass diffs, writes the part and stages last-sent.
    // Any other input takes the general path below, which produces the same bytes.
    // Sorted + valid input larger than one part skips pass 1 (validation, sort and duplicate scan) below: it has no
    // duplicate and no invalid entity, and its AOI order already is key order.
    bool presorted = true;
    for (size_t i = 0; i < count && presorted; ++i)
        presorted = aoi[i].valid && (i == 0 || aoi[i - 1].key < aoi[i].key);
    if (count <= MotionRules::MaxEntitiesPerPart) {
        const bool fast = presorted;
        if (fast) {
            const Slot* pv = keyframe ? nullptr : prevIt->second.data();
            const size_t pn = keyframe ? 0 : prevIt->second.size();
            spare_.resize(sizeof(S2C_WorldSnapshot) + count * sizeof(MotionEntity));
            char* dst = spare_.data() + sizeof(S2C_WorldSnapshot);
            next_.resize(count);
            size_t out = 0, p = 0;
            for (size_t i = 0; i < count; ++i) {
                const uint64_t key = aoi[i].key;
                next_[i] = Slot{ key, aoi[i].q };
                if (!keyframe) {
                    while (p < pn && pv[p].key < key) ++p;
                    if (p < pn && pv[p].key == key && Same(pv[p].e, aoi[i].q)) continue; // unchanged
                }
                std::memcpy(dst + out * sizeof(MotionEntity), &aoi[i].q, sizeof(MotionEntity));
                ++out;
            }
            if (out != 0 || keyframe) { // empty keyframe: one part with count 0; empty delta: no part
                S2C_WorldSnapshot h{};
                h.serverTick = tick; h.count = uint16_t(out); h.flags = keyframe ? 1 : 0;
                h.partIndex = 0; h.partCount = 1;
                spare_.resize(sizeof h + out * sizeof(MotionEntity));
                std::memcpy(spare_.data(), &h, sizeof h);
                if (!PartWellFormed(spare_.data(), spare_.size())) { r.error = SnapshotError::ValidatorRejected; return false; }
                r.parts.emplace_back();
                r.parts[0].swap(spare_);
            }
            r.entityCount = out;
            std::vector<Slot>& last = prevIt == lastSent_.end() ? lastSent_[observerId] : prevIt->second;
            last.swap(next_);
            return true;
        }
    }

    items_.clear();
    if (presorted) {
        items_.resize(count);
        for (size_t i = 0; i < count; ++i) items_[i] = Item{ aoi[i].key, uint32_t(i) };
    } else {
    // Pass 1 (AOI order): stop at the first invalid entity; collect keys before it.
    size_t limit = count;
    bool sorted = true;
    for (size_t i = 0; i < count; ++i) {
        if (!aoi[i].valid) { limit = i; break; }
        if (!items_.empty() && aoi[i].key <= items_.back().key) sorted = false;
        items_.push_back({ aoi[i].key, uint32_t(i) });
    }
    // Duplicates: the reference algorithm reports whichever comes first in AOI order (a duplicate's second
    // occurrence vs the first invalid entity), so find the earliest second occurrence among entities before `limit`.
    if (!sorted) std::sort(items_.begin(), items_.end(),
              [](const Item& x, const Item& y) { return x.key != y.key ? x.key < y.key : x.idx < y.idx; });
    size_t firstDup = SIZE_MAX;
    for (size_t j = 1; j < items_.size(); ++j)
        if (items_[j].key == items_[j - 1].key) {
            // items_[j] is the second occurrence of its key (sorted by idx within a key).
            firstDup = std::min<size_t>(firstDup, items_[j].idx);
            while (j + 1 < items_.size() && items_[j + 1].key == items_[j].key) ++j; // skip the rest of the group
        }
    if (firstDup != SIZE_MAX) { r.error = SnapshotError::DuplicateEntity; return false; }
    if (limit != count) { r.error = SnapshotError::InvalidEntity; return false; }
    }

    // Changed flags: linear merge of the sorted current keys against the sorted last-sent slots.
    changed_.assign(count, 1);
    if (!keyframe) {
        const std::vector<Slot>& prev = prevIt->second;
        size_t p = 0;
        for (const Item& it : items_) {
            while (p < prev.size() && prev[p].key < it.key) ++p;
            if (p < prev.size() && prev[p].key == it.key && Same(prev[p].e, aoi[it.idx].q)) changed_[it.idx] = 0;
        }
    }
    size_t outCount = 0;
    for (size_t i = 0; i < count; ++i) outCount += changed_[i];

    const size_t per = MotionRules::MaxEntitiesPerPart;
    // A keyframe is always sent, even when empty (one part, count 0): it is the client's first snapshot and the
    // signal that clears its cache when the last entity left the AOI. An empty delta is still omitted.
    const size_t partCount = outCount == 0 ? (keyframe ? 1 : 0) : (outCount + per - 1) / per;
    r.parts.resize(partCount);
    size_t src = 0;
    for (size_t pi = 0; pi < partCount; ++pi) {
        const size_t n = std::min(per, outCount - pi * per);
        S2C_WorldSnapshot h{};
        h.serverTick = tick; h.count = uint16_t(n); h.flags = keyframe ? 1 : 0;
        h.partIndex = uint16_t(pi); h.partCount = uint16_t(partCount);
        std::vector<char>& bytes = r.parts[pi];
        bytes.resize(sizeof h + n * sizeof(MotionEntity));
        std::memcpy(bytes.data(), &h, sizeof h);
        char* dst = bytes.data() + sizeof h;
        for (size_t k = 0; k < n; ++src) {
            if (!changed_[src]) continue;
            std::memcpy(dst + k * sizeof(MotionEntity), &aoi[src].q, sizeof(MotionEntity));
            ++k;
        }
        if (!PartWellFormed(bytes.data(), bytes.size())) {
            r.parts.clear(); r.error = SnapshotError::ValidatorRejected; return false;
        }
    }
    r.entityCount = outCount;

    // Commit: last-sent becomes exactly the current AOI (entities that left the AOI are dropped here).
    next_.resize(items_.size());
    for (size_t j = 0; j < items_.size(); ++j) next_[j] = Slot{ items_[j].key, aoi[items_[j].idx].q };
    std::vector<Slot>& dst = prevIt == lastSent_.end() ? lastSent_[observerId] : prevIt->second;
    dst.swap(next_);
    return true;
}

bool BuildMotionReady(ServerTick tick, uint32_t serverTimeMs, uint16_t tickHz, S2C_MotionReady& out)
{
    S2C_MotionReady p{};
    p.version = ProtocolVersion; p.tickHz = tickHz; p.serverTick = tick; p.serverTimeMs = serverTimeMs;
    if (!MotionRules::Valid(p)) return false;
    out = p; return true;
}

bool BuildSelfAck(uint32_t ackSeq, ServerTick tick, float x, float y, uint8_t flags, S2C_SelfAck& out)
{
    S2C_SelfAck p{};
    p.ackSeq = ackSeq; p.serverTick = tick; p.x = x; p.y = y; p.flags = flags;
    if (!MotionRules::Valid(p)) return false;
    out = p; return true;
}

bool BuildActionResult(uint32_t castSeq, ActionResultCode result, ServerTick tick, uint32_t cooldownRemainMs,
                       S2C_ActionResult& out)
{
    S2C_ActionResult p{};
    p.castSeq = castSeq; p.result = uint8_t(result); p.serverTick = tick;
    p.cooldownRemainMs = uint16_t(std::min<uint32_t>(cooldownRemainMs, 65535u));
    if (!MotionRules::Valid(p)) return false;
    out = p; return true;
}

bool BuildCombatEvent(ServerTick tick, uint32_t attackerId, uint32_t targetId, int32_t damage, uint8_t flags,
                      int32_t targetHp, S2C_CombatEvent& out)
{
    S2C_CombatEvent p{};
    p.serverTick = tick; p.attackerId = attackerId; p.targetId = targetId; p.damage = damage; p.flags = flags;
    p.targetHp = targetHp < 0 ? 0 : targetHp;
    if (!MotionRules::Valid(p)) return false;
    out = p; return true;
}

S2C_TimeSync BuildTimeSync(uint32_t clientTimeMs, ServerTick tick, uint32_t serverTimeMs)
{
    S2C_TimeSync p{};
    p.clientTimeMs = clientTimeMs; p.serverTick = tick; p.serverTimeMs = serverTimeMs;
    return p;
}

} // namespace mmo::motion
