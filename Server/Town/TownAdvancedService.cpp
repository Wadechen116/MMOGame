#include "TownAdvancedService.h"
#include "../World/NpcRegistry.h"
#include "../Persistence/TownItemStore.h"

#include <algorithm>
#include <cstring>
#include <string>

namespace mmo::town {

namespace taw = TownAdvancedWire;
namespace comp = mmo::items::companions;
namespace pt = mmo::persistence::town;
using mmo::world::NpcKind;

namespace {
// Explicit name-by-name adapters (never a cast of an evolving server enum).
taw::GoddessCode MapGoddess(GoddessResult r)
{
    switch (r) {
    case GoddessResult::Ok: return taw::GoddessCode::Ok;
    case GoddessResult::UnknownNpc: return taw::GoddessCode::UnknownNpc;
    case GoddessResult::NotGoddess: return taw::GoddessCode::NotGoddess;
    case GoddessResult::WrongMap: return taw::GoddessCode::WrongMap;
    case GoddessResult::OutOfRange: return taw::GoddessCode::OutOfRange;
    case GoddessResult::BadPosition: return taw::GoddessCode::BadPosition;
    case GoddessResult::Dead: return taw::GoddessCode::Dead;
    case GoddessResult::InCombat: return taw::GoddessCode::InCombat;
    case GoddessResult::OnCooldown: return taw::GoddessCode::OnCooldown;
    case GoddessResult::NothingToRestore: return taw::GoddessCode::NothingToRestore;
    case GoddessResult::NotEnoughGold: return taw::GoddessCode::NotEnoughGold;
    case GoddessResult::BadState: return taw::GoddessCode::BadState;
    }
    return taw::GoddessCode::BadState;
}
taw::PetCode MapPet(comp::PetResult r)
{
    switch (r) {
    case comp::PetResult::Ok: return taw::PetCode::Ok;
    case comp::PetResult::UnknownPet: return taw::PetCode::UnknownPet;
    case comp::PetResult::NotAPet: return taw::PetCode::NotAPet;
    case comp::PetResult::TenureNotOffered: return taw::PetCode::TenureNotOffered;
    case comp::PetResult::AlreadyPermanent: return taw::PetCode::AlreadyPermanent;
    case comp::PetResult::BadClock: return taw::PetCode::BadClock;
    case comp::PetResult::NotOwned: return taw::PetCode::NotOwned;
    case comp::PetResult::Expired: return taw::PetCode::Expired;
    case comp::PetResult::Dead: return taw::PetCode::Dead;
    case comp::PetResult::AlreadySummoned: return taw::PetCode::AlreadySummoned;
    case comp::PetResult::NotSummoned: return taw::PetCode::NotSummoned;
    case comp::PetResult::TooMany: return taw::PetCode::TooMany;
    case comp::PetResult::BadUid: return taw::PetCode::BadUid;
    }
    return taw::PetCode::Unavailable;
}
uint64_t ReqIdOf(const void* body)  // every C2S 85..88 body: version u8, requestId u64 LE
{
    const auto* b = static_cast<const uint8_t*>(body);
    uint64_t v = 0;
    for (int i = 7; i >= 0; --i) v = (v << 8) | b[1 + i];
    return v;
}
std::string BuyFingerprint(const taw::PetBuy& r)
{
    return "fp=" + std::to_string(r.catalogId) + "/" + std::to_string((unsigned)r.tenure) + "/" +
           std::to_string((unsigned)r.currency) + "|";
}
bool ParseUid(const std::string& payload, uint64_t& uid)
{
    const size_t at = payload.find(" uid=");
    if (at == std::string::npos) return false;
    size_t i = at + 5;
    uint64_t v = 0;
    size_t digits = 0;
    for (; i < payload.size() && payload[i] >= '0' && payload[i] <= '9' && digits < 19; ++i, ++digits)
        v = v * 10 + (uint64_t)(payload[i] - '0');
    if (!digits || v == 0) return false;
    uid = v;
    return true;
}
}  // namespace

bool TownAdvancedService::Configure(const mmo::world::NpcRegistry* npcs, const comp::CompanionCatalog* catalog,
                                    pt::TownItemStore* store, uint32_t localMap)
{
    if (!npcs || !catalog || !store) return false;
    npcs_ = npcs; catalog_ = catalog; store_ = store; map_ = localMap;
    return true;
}

void TownAdvancedService::Push(OutFrames& out, uint16_t opcode, const uint8_t* data, size_t n)
{
    OutFrame f;
    f.opcode = opcode;
    f.body.assign(data, data + n);
    out.push_back(std::move(f));
}

TownAdvancedService::Dedupe TownAdvancedService::CheckDedupe(Sess& s, uint16_t opcode, uint64_t requestId,
                                                             const void* body, size_t size, OutFrames& out)
{
    for (const Cached& c : s.recent) {
        if (ReqIdOf(c.body.data()) != requestId) continue;
        if (c.opcode == opcode && c.body.size() == size && std::memcmp(c.body.data(), body, size) == 0) {
            out.insert(out.end(), c.reply.begin(), c.reply.end());
            stats_.replays++;
            return Dedupe::Replayed;
        }
        stats_.conflicts++;
        return Dedupe::Conflict;
    }
    return Dedupe::Fresh;
}

void TownAdvancedService::Remember(Sess& s, uint16_t opcode, const void* body, size_t size, const OutFrames& reply)
{
    Cached c;
    c.opcode = opcode;
    c.body.assign((const uint8_t*)body, (const uint8_t*)body + size);
    c.reply = reply;
    s.recent.push_back(std::move(c));
    while (s.recent.size() > kDedupeWindow) s.recent.pop_front();
}

bool TownAdvancedService::PushRoster(const Sess& s, uint64_t nowMs, OutFrames& out)
{
    if (!s.rosterOk) return false;
    taw::PetRoster r;
    r.revision = s.rosterRevision;
    r.serverEpochMs = nowMs;
    const auto* active = s.roster.Summoned(nowMs);
    r.activeUid = active ? active->instanceUid : 0;
    r.pets = s.roster.Owned();
    for (auto& p : r.pets) p.kind = CompanionEffects::CompanionKind::Pet;
    std::vector<uint8_t> b;
    if (!taw::Encode(r, b)) { stats_.storeErrors++; return false; }  // invalid owner data: refused, never normalized
    Push(out, taw::kPetRosterOpcode, b.data(), b.size());
    stats_.rosterSent++;
    return true;
}

void TownAdvancedService::Open(uint32_t sid, int64_t characterId, uint64_t nowMs, OutFrames& out)
{
    if (!Configured()) return;
    Sess s;
    s.characterId = characterId;
    std::vector<pt::OwnedPetRow> rows;
    s.rosterOk = characterId > 0 && store_->IsOpen() &&
                 store_->LoadPets((uint64_t)characterId, rows) == pt::TwStatus::Ok && s.roster.LoadFrom(rows);
    if (!s.rosterOk) stats_.storeErrors++;
    PushRoster(s, nowMs, out);
    sessions_[sid] = std::move(s);
}

uint64_t TownAdvancedService::RosterRevision(uint32_t sid) const
{ auto it = sessions_.find(sid); return it == sessions_.end() ? 0 : it->second.rosterRevision; }
const comp::PetRoster* TownAdvancedService::Roster(uint32_t sid) const
{ auto it = sessions_.find(sid); return it == sessions_.end() ? nullptr : &it->second.roster; }

// ------------------------------------------------------------------------------------------------ Goddess
void TownAdvancedService::Restore(uint32_t sid, const GoddessSubject& subject, uint32_t openNpc, uint64_t openCtx,
                                  const void* body, size_t size, uint64_t nowMs, OutFrames& out, GoddessOutcome& applied)
{
    applied = GoddessOutcome{};
    auto it = sessions_.find(sid);
    taw::GoddessRestore req{};
    if (it == sessions_.end() || !taw::Decode(body, size, req)) { stats_.dropped++; return; }
    Sess& s = it->second;
    // Replayed: the first reply bytes are appended, no second effect. Conflict: dropped (no effect).
    if (CheckDedupe(s, taw::kGoddessRestoreOpcode, req.requestId, body, size, out) != Dedupe::Fresh) return;
    taw::GoddessResult res{};
    res.requestId = req.requestId; res.npcId = req.npcId; res.contextId = req.contextId;
    if (openNpc != req.npcId || openCtx != req.contextId) {
        res.code = taw::GoddessCode::Stale;
    } else {
        const GoddessOutcome o = goddess_.Bless(*npcs_, req.npcId, subject, nowMs);
        res.code = MapGoddess(o.result);
        if (o.result == GoddessResult::Ok) {
            res.clearedAilments = o.cleared & taw::kKnownAilments;
            res.retryAfterMs = (uint32_t)kGoddessCooldownMs;
            applied = o;
            stats_.goddessOk++;
        } else {
            if ((o.result == GoddessResult::OnCooldown || o.result == GoddessResult::InCombat) && o.retryAtMs > nowMs)
                res.retryAfterMs = (uint32_t)std::min<uint64_t>(o.retryAtMs - nowMs, 0xFFFFFFFFull);
            stats_.goddessRefused++;
        }
    }
    OutFrames reply;
    taw::GoddessResultBody b{};
    if (taw::Encode(res, b)) Push(reply, taw::kGoddessResultOpcode, b.data(), b.size());
    Remember(s, taw::kGoddessRestoreOpcode, body, size, reply);
    out.insert(out.end(), reply.begin(), reply.end());
}

// ------------------------------------------------------------------------------------------------ Pets
void TownAdvancedService::AppendCatalog(uint32_t npcId, uint64_t contextId, OutFrames& out) const
{
    if (!Configured()) return;
    taw::PetCatalog c;
    c.npcId = npcId; c.contextId = contextId; c.revision = 1;
    for (const auto& kv : catalog_->All()) {
        const comp::CompanionDef& d = kv.second;
        if (d.entry.kind != CompanionEffects::CompanionKind::Pet) continue;
        if (d.currency != mmo::items::Currency::Points) continue;  // gold pets: not offered (gold authority decision)
        taw::CatalogEntry e;
        e.catalogId = d.entry.id;
        std::string name = d.name;
        std::replace(name.begin(), name.end(), '_', ' ');
        if (!taw::MakeName(name, e.name)) continue;
        e.currency = TownItemRules::Currency::Points;
        e.price7 = d.price7; e.price30 = d.price30; e.pricePermanent = d.pricePerm;
        e.effects = d.entry.effects;
        if (c.entries.size() >= taw::kMaxCatalogEntries) break;
        c.entries.push_back(std::move(e));
    }
    std::vector<uint8_t> b;
    if (taw::Encode(c, b)) Push(out, taw::kPetCatalogOpcode, b.data(), b.size());
}

void TownAdvancedService::Buy(uint32_t sid, const AdvPlayer& p, uint32_t openNpc, uint64_t openCtx, const void* body,
                              size_t size, uint64_t nowMs, const WalletReload& wallet, OutFrames& out)
{
    auto it = sessions_.find(sid);
    taw::PetBuy req{};
    if (it == sessions_.end() || !taw::Decode(body, size, req)) { stats_.dropped++; return; }
    Sess& s = it->second;
    taw::PetResult res{};
    res.requestId = req.requestId; res.operation = taw::PetOperation::Buy;
    res.npcId = req.npcId; res.contextId = req.contextId; res.catalogId = req.catalogId;
    OutFrames reply;
    auto finish = [&](taw::PetCode code) {
        if (code != taw::PetCode::Ok) {
            res.code = code;
            res.instanceUid = 0; res.rosterRevision = 0; res.walletRevision = 0; res.balance = {};
            stats_.petRefused++;
        }
        taw::PetResultBody b{};
        if (taw::Encode(res, b)) Push(reply, taw::kPetResultOpcode, b.data(), b.size());
        Remember(s, taw::kPetBuyOpcode, body, size, reply);
        out.insert(out.end(), reply.begin(), reply.end());
    };
    const Dedupe d = CheckDedupe(s, taw::kPetBuyOpcode, req.requestId, body, size, out);
    if (d == Dedupe::Replayed) return;
    if (d == Dedupe::Conflict) {  // not remembered: the first request's reply stays the replay
        res.code = taw::PetCode::Conflict;
        taw::PetResultBody b{};
        if (taw::Encode(res, b)) Push(out, taw::kPetResultOpcode, b.data(), b.size());
        stats_.petRefused++;
        return;
    }
    if (!s.rosterOk || !store_->IsOpen()) return finish(taw::PetCode::Unavailable);
    if (openNpc != req.npcId || openCtx != req.contextId) return finish(taw::PetCode::Stale);
    const mmo::world::NpcDef* npc = npcs_->ById(req.npcId);
    if (!npc || npc->map != map_ || p.map != map_) return finish(taw::PetCode::UnknownNpc);
    if (npc->kind != NpcKind::PetShop) return finish(taw::PetCode::Forbidden);
    if (!p.alive) return finish(taw::PetCode::Dead);
    if (!npcs_->CanInteract(p.x, p.y, p.map, req.npcId)) return finish(taw::PetCode::OutOfRange);

    const std::string opId = "tw2:" + std::to_string(s.characterId) + ":PB:" + std::to_string(req.requestId);
    const std::string fp = BuyFingerprint(req);
    auto succeed = [&](uint64_t uid) {
        Wallet w{};
        uint64_t rev = 0;
        if (!wallet || !wallet(w, rev) || !rev) { stats_.storeErrors++; return finish(taw::PetCode::Unavailable); }
        res.code = taw::PetCode::Ok;
        res.instanceUid = uid;
        res.rosterRevision = s.rosterRevision;
        res.walletRevision = rev;
        res.balance = { w.gold, w.points };
        PushRoster(s, nowMs, reply);
        finish(taw::PetCode::Ok);
    };
    // Receipt first: a committed buy (reply lost, other session, restart) is replayed, never charged again.
    {
        pt::OpResult prior;
        bool found = false;
        const auto st = store_->LookupReceipt(opId, (uint64_t)s.characterId, comp::kOpKindPetPurchase, prior, found);
        if (st == pt::TwStatus::Conflict) return finish(taw::PetCode::Conflict);
        if (st != pt::TwStatus::Ok) { stats_.storeErrors++; return finish(taw::PetCode::Unavailable); }
        if (found) {
            uint64_t uid = 0;
            if (prior.payload.compare(0, fp.size(), fp) != 0) return finish(taw::PetCode::Conflict);
            if (!ParseUid(prior.payload, uid) || !s.roster.Find(uid)) { stats_.storeErrors++; return finish(taw::PetCode::Unavailable); }
            stats_.petReceiptReplays++;
            return succeed(uid);
        }
    }
    const comp::CompanionDef* def = catalog_->Find(req.catalogId);
    if (!def) return finish(taw::PetCode::UnknownPet);
    if (def->entry.kind != CompanionEffects::CompanionKind::Pet) return finish(taw::PetCode::NotAPet);
    if (def->currency != mmo::items::Currency::Points) return finish(taw::PetCode::Unavailable);  // gold pets disabled
    if (req.currency != TownItemRules::Currency::Points) return finish(taw::PetCode::Forbidden);
    bool owned = false;
    for (const auto& o : s.roster.Owned()) if (o.catalogId == req.catalogId) owned = true;
    {   // cheap refusals before a uid is allocated
        const auto probe = s.roster.PlanPurchase(*catalog_, req.catalogId, req.tenure, nowMs, owned ? 0 : ~0ull >> 1);
        if (probe.result != comp::PetResult::Ok && probe.result != comp::PetResult::BadUid)
            return finish(MapPet(probe.result));
    }
    pt::Wallet pw;
    if (store_->LoadWallet((uint64_t)s.characterId, pw) != pt::TwStatus::Ok) { stats_.storeErrors++; return finish(taw::PetCode::Unavailable); }
    uint64_t newUid = 0;
    if (!owned && store_->AllocateUid(newUid) != pt::TwStatus::Ok) { stats_.storeErrors++; return finish(taw::PetCode::Unavailable); }
    const comp::PurchasePlan plan = s.roster.PlanPurchase(*catalog_, req.catalogId, req.tenure, nowMs, newUid);
    if (plan.result != comp::PetResult::Ok) return finish(MapPet(plan.result));
    if (plan.currency != mmo::items::Currency::Points) return finish(taw::PetCode::Unavailable);
    if (pw.points < (int64_t)plan.price) return finish(taw::PetCode::InsufficientPoints);
    pt::OpRequest q;
    if (!comp::BuildPetPurchaseOp(plan, (uint64_t)s.characterId, opId, (int64_t)nowMs, q))
        return finish(taw::PetCode::Unavailable);
    if (q.goldDelta != 0) return finish(taw::PetCode::Unavailable);  // never debit the shadow wallet gold
    q.payload = fp + q.payload;
    pt::OpResult r;
    bool replayed = false;
    const auto st = store_->ApplyOp(q, r, replayed);
    if (st == pt::TwStatus::InsufficientFunds) return finish(taw::PetCode::InsufficientPoints);
    if (st == pt::TwStatus::Conflict) return finish(taw::PetCode::Conflict);
    if (st != pt::TwStatus::Ok) { stats_.storeErrors++; return finish(taw::PetCode::Unavailable); }
    if (replayed) {  // raced receipt: report the stored one
        uint64_t uid = 0;
        if (r.payload.compare(0, fp.size(), fp) != 0) return finish(taw::PetCode::Conflict);
        if (!ParseUid(r.payload, uid) || !s.roster.Find(uid)) { stats_.storeErrors++; return finish(taw::PetCode::Unavailable); }
        stats_.petReceiptReplays++;
        return succeed(uid);
    }
    if (s.roster.Commit(plan) != comp::PetResult::Ok) { stats_.storeErrors++; return finish(taw::PetCode::Unavailable); }
    s.rosterRevision++;
    stats_.petBuyOk++;
    succeed(plan.record.instanceUid);
}

void TownAdvancedService::Summon(uint32_t sid, bool alive, const void* body, size_t size, uint64_t nowMs, OutFrames& out)
{
    auto it = sessions_.find(sid);
    taw::PetSummon req{};
    if (it == sessions_.end() || !taw::Decode(body, size, req)) { stats_.dropped++; return; }
    Sess& s = it->second;
    taw::PetResult res{};
    res.requestId = req.requestId; res.operation = taw::PetOperation::Summon; res.instanceUid = req.instanceUid;
    OutFrames reply;
    auto finish = [&](taw::PetCode code) {
        res.code = code;
        if (code != taw::PetCode::Ok) { res.rosterRevision = 0; stats_.petRefused++; }
        taw::PetResultBody b{};
        if (taw::Encode(res, b)) Push(reply, taw::kPetResultOpcode, b.data(), b.size());
        Remember(s, taw::kPetSummonOpcode, body, size, reply);
        out.insert(out.end(), reply.begin(), reply.end());
    };
    const Dedupe d = CheckDedupe(s, taw::kPetSummonOpcode, req.requestId, body, size, out);
    if (d == Dedupe::Replayed) return;
    if (d == Dedupe::Conflict) {
        res.code = taw::PetCode::Conflict;
        taw::PetResultBody b{};
        if (taw::Encode(res, b)) Push(out, taw::kPetResultOpcode, b.data(), b.size());
        return;
    }
    if (!s.rosterOk || !store_->IsOpen()) return finish(taw::PetCode::Unavailable);
    if (req.expectedRosterRevision != s.rosterRevision) return finish(taw::PetCode::Stale);
    comp::PetRoster next = s.roster;
    const comp::PetResult r = next.Summon(req.instanceUid, nowMs, alive);
    if (r != comp::PetResult::Ok) return finish(MapPet(r));
    if (store_->SetSummonedPet((uint64_t)s.characterId, req.instanceUid) != pt::TwStatus::Ok)
    { stats_.storeErrors++; return finish(taw::PetCode::Unavailable); }
    s.roster = std::move(next);
    s.rosterRevision++;
    res.rosterRevision = s.rosterRevision;
    stats_.summonOk++;
    PushRoster(s, nowMs, reply);
    finish(taw::PetCode::Ok);
}

void TownAdvancedService::Dismiss(uint32_t sid, const void* body, size_t size, uint64_t nowMs, OutFrames& out)
{
    auto it = sessions_.find(sid);
    taw::PetDismiss req{};
    if (it == sessions_.end() || !taw::Decode(body, size, req)) { stats_.dropped++; return; }
    Sess& s = it->second;
    taw::PetResult res{};
    res.requestId = req.requestId; res.operation = taw::PetOperation::Dismiss; res.instanceUid = req.instanceUid;
    OutFrames reply;
    auto finish = [&](taw::PetCode code) {
        res.code = code;
        if (code != taw::PetCode::Ok) { res.rosterRevision = 0; stats_.petRefused++; }
        taw::PetResultBody b{};
        if (taw::Encode(res, b)) Push(reply, taw::kPetResultOpcode, b.data(), b.size());
        Remember(s, taw::kPetDismissOpcode, body, size, reply);
        out.insert(out.end(), reply.begin(), reply.end());
    };
    const Dedupe d = CheckDedupe(s, taw::kPetDismissOpcode, req.requestId, body, size, out);
    if (d == Dedupe::Replayed) return;
    if (d == Dedupe::Conflict) {
        res.code = taw::PetCode::Conflict;
        taw::PetResultBody b{};
        if (taw::Encode(res, b)) Push(out, taw::kPetResultOpcode, b.data(), b.size());
        return;
    }
    if (!s.rosterOk || !store_->IsOpen()) return finish(taw::PetCode::Unavailable);
    if (req.expectedRosterRevision != s.rosterRevision) return finish(taw::PetCode::Stale);
    if (!s.roster.Find(req.instanceUid)) return finish(taw::PetCode::NotOwned);
    // A dismiss names the exact summoned uid: it never dismisses a different, newer pet.
    if (s.roster.SummonedUid() != req.instanceUid) return finish(taw::PetCode::NotSummoned);
    if (store_->SetSummonedPet((uint64_t)s.characterId, 0) != pt::TwStatus::Ok)
    { stats_.storeErrors++; return finish(taw::PetCode::Unavailable); }
    s.roster.Dismiss();
    s.rosterRevision++;
    res.rosterRevision = s.rosterRevision;
    stats_.dismissOk++;
    PushRoster(s, nowMs, reply);
    finish(taw::PetCode::Ok);
}

void TownAdvancedService::Tick(uint32_t sid, uint64_t nowMs, OutFrames& out)
{
    auto it = sessions_.find(sid);
    if (it == sessions_.end() || !it->second.rosterOk) return;
    Sess& s = it->second;
    if (!s.roster.SummonedUid() || s.roster.Summoned(nowMs)) return;
    if (store_->SetSummonedPet((uint64_t)s.characterId, 0) != pt::TwStatus::Ok) { stats_.storeErrors++; return; }
    s.roster.Tick(nowMs);
    s.rosterRevision++;
    PushRoster(s, nowMs, out);
}

}  // namespace mmo::town
