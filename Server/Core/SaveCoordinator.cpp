#include "SaveCoordinator.h"

#include <algorithm>
#include <cstdio>
#include <fstream>

namespace mmo::core {

void SaveCoordinator::Post(Pending& p)
{
    if (lost_.count(p.rec.id)) {
        p.needsPost = false;  // never written as owned again; dropped by the caller
        return;
    }
    if (fences_.count(p.rec.id) || holds_.count(p.rec.id)) {
        p.needsPost = true;  // held until the paid transaction is answered / the stale character is reloaded
        return;
    }
    p.needsPost = !svc_.PostSave(p.version, p.rec);
    if (p.needsPost) std::printf("[PERSIST] save budget full, will retry character=%lld\n", (long long)p.rec.id);
}

void SaveCoordinator::Save(persist::CharacterRecord rec)
{
    if (lost_.count(rec.id)) return;  // lease lost: in-memory state is no longer authoritative
    Pending& p = pending_[rec.id];
    p.rec = std::move(rec);
    p.version = ++version_;
    p.failures = 0;
    p.nextRetry = 0;
    Post(p);
}

void SaveCoordinator::OnSaveReply(const persist::Reply& rep, uint64_t now)
{
    auto it = pending_.find(rep.character.id);
    if (it == pending_.end() || it->second.version != rep.ticket) return;  // superseded by a newer snapshot
    if (rep.error == persist::Error::Ok) {
        const int64_t id = rep.character.id;
        pending_.erase(it);
        TryRelease(id);
        return;
    }
    if (rep.error == persist::Error::NotOwner || rep.error == persist::Error::LeaseExpired) {
        std::printf("[PERSIST] LEASE LOST character=%lld '%s' (%s): snapshot dropped, never retried\n",
                    (long long)rep.character.id, it->second.rec.name.c_str(), persist::ToString(rep.error));
        OnLeaseLost(rep.character.id, it->second.rec.accountId);
        return;
    }
    if (rep.error == persist::Error::StaleSnapshot) {
        // A grant was committed in the DB after this snapshot was taken (WorldStore kill/pickup). Retrying would
        // fail forever and overwriting would erase the grant: drop it and let the owner reload the character.
        std::printf("[PERSIST] STALE SNAPSHOT character=%lld '%s': dropped, owner must reload\n",
                    (long long)rep.character.id, it->second.rec.name.c_str());
        if (holds_.emplace(rep.character.id, it->second.rec.accountId).second) stale_.push_back(rep.character.id);
        pending_.erase(it);
        return;
    }
    Pending& p = it->second;
    p.failures++;
    p.needsPost = true;
    uint64_t backoff = std::min<uint64_t>(30000, 1000ull << std::min(p.failures, 5));
    p.nextRetry = now + backoff;
    std::printf("[PERSIST] SAVE FAILED character=%lld '%s' attempt=%d: %s (retry in %llums)\n", (long long)rep.character.id,
                p.rec.name.c_str(), p.failures, persist::ToString(rep.error), (unsigned long long)backoff);
}

void SaveCoordinator::Retry(uint64_t now, bool ignoreBackoff)
{
    for (auto it = releasing_.begin(); it != releasing_.end();) {
        const int64_t id = (it++)->first;  // TryRelease may erase the current element
        TryRelease(id);
    }
    for (auto& kv : pending_) {
        Pending& p = kv.second;
        if (!p.needsPost || (!ignoreBackoff && now < p.nextRetry) || fences_.count(kv.first) ||
            holds_.count(kv.first))
            continue;
        if (!svc_.PostSave(p.version, p.rec)) return;  // budget full: try again later
        p.needsPost = false;
    }
}

bool SaveCoordinator::AccountHasUnsafeSave(int64_t accountId) const
{
    for (const auto& kv : pending_)
        if (kv.second.rec.accountId == accountId && (kv.second.needsPost || kv.second.failures > 0)) return true;
    for (const auto& kv : holds_)
        if (kv.second == accountId) return true;
    for (const auto& kv : releasing_)
        if (kv.second == accountId) return true;
    return false;
}

void SaveCoordinator::HoldForReload(int64_t characterDbId, int64_t accountId)
{
    if (holds_.emplace(characterDbId, accountId).second) stale_.push_back(characterDbId);
}

void SaveCoordinator::EndReload(int64_t characterDbId)
{
    holds_.erase(characterDbId);
    pending_.erase(characterDbId);
    TryRelease(characterDbId);
}

void SaveCoordinator::OnLeaseLost(int64_t characterDbId, int64_t accountId)
{
    pending_.erase(characterDbId);
    releasing_.erase(characterDbId);
    if (lost_.emplace(characterDbId, accountId).second) lostQueue_.push_back(characterDbId);
}

void SaveCoordinator::ReleaseWhenSaved(int64_t characterDbId, int64_t accountId)
{
    if (lost_.count(characterDbId)) return;
    releasing_[characterDbId] = accountId;
    TryRelease(characterDbId);
}

void SaveCoordinator::TryRelease(int64_t characterDbId)
{
    auto it = releasing_.find(characterDbId);
    if (it == releasing_.end() || pending_.count(characterDbId) || holds_.count(characterDbId) ||
        fences_.count(characterDbId))
        return;
    if (svc_.PostRelease(0, characterDbId)) releasing_.erase(it);  // budget full: Retry() posts it later
}

void SaveCoordinator::BeginFence(int64_t characterDbId)
{
    fences_[characterDbId] = version_;
}

void SaveCoordinator::EndFence(int64_t characterDbId, bool committed, int64_t cost)
{
    auto f = fences_.find(characterDbId);
    if (f == fences_.end()) return;
    const uint64_t fenceVersion = f->second;
    fences_.erase(f);
    auto it = pending_.find(characterDbId);
    if (it == pending_.end()) {
        TryRelease(characterDbId);
        return;
    }
    Pending& p = it->second;
    if (p.version <= fenceVersion) {
        if (committed) {
            pending_.erase(it);  // the transaction committed a newer record of this character
            TryRelease(characterDbId);
            return;
        }
    } else if (!committed) {
        p.rec.gold += cost;  // taken after paying; the payment never reached the DB
        p.version = ++version_;
    }
    p.failures = 0;
    p.nextRetry = 0;
    Post(p);
}

bool SaveCoordinator::WriteQuarantine(const std::string& path) const
{
    std::ofstream f(path, std::ios::out | std::ios::trunc);
    if (!f) return false;
    f << "# MMOGame unsaved character snapshots (format v1): id account name class level exp hp mp gold map x y"
         " | inv slot:item:count ... | eq slot:item ...\n";
    f.setf(std::ios::fixed);
    f.precision(3);
    for (const auto& kv : holds_)
        f << "# unresolved-stale character=" << kv.first
          << " reason=snapshot refused as StaleSnapshot and not reconciled; DB row is authoritative\n";
    for (const auto& kv : lost_)
        f << "# lease-lost character=" << kv.first
          << " reason=character lease lost (taken over / expired); in-memory state not authoritative, not saved\n";
    for (const auto& kv : pending_) {
        if (holds_.count(kv.first) || lost_.count(kv.first)) continue;  // stale / lost: never quarantined as data
        const auto& r = kv.second.rec;
        f << r.id << ' ' << r.accountId << ' ' << r.name << ' ' << r.classId << ' ' << r.level << ' ' << r.exp << ' '
          << r.hp << ' ' << r.mp << ' ' << r.gold << ' ' << r.mapId << ' ' << r.x << ' ' << r.y << " |";
        for (const auto& i : r.inventory) f << ' ' << i.slot << ':' << i.itemId << ':' << i.count;
        f << " |";
        for (const auto& e : r.equipment) f << ' ' << e.equipSlot << ':' << e.itemId;
        f << '\n';
    }
    f.close();
    return bool(f);
}

} // namespace mmo::core
