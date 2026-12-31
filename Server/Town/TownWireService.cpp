#include "TownWireService.h"
#include "ShopService.h"
#include "SharedTownAdapter.h"
#include <TownAdvancedWire.h>
#include "TownOutbox.h"  // lane outbox

#include <algorithm>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace mmo::town {

using mmo::world::NpcDef;
using mmo::world::NpcKind;

bool SessionWalletStore::Load(int64_t characterId, uint32_t legacyGold, Wallet& out)
{
    const auto it = points_.find(characterId);
    out.gold = legacyGold;
    out.points = it == points_.end() ? 0 : it->second;
    return true;
}
bool SessionWalletStore::Commit(int64_t characterId, const Wallet& next)
{
    if (next.gold > kCurrencyMax || next.points > kCurrencyMax) return false;
    points_[characterId] = next.points;
    return true;
}

namespace {
// Shop table id = the NpcKind discriminant of the four shop kinds (never a raw cast to a service mask).
bool TableToShopKind(uint32_t table, ShopKind& out)
{
    switch (table) {
    case (uint32_t)NpcKind::WeaponShop: out = ShopKind::WeaponShop; return true;
    case (uint32_t)NpcKind::ArmorShop: out = ShopKind::ArmorShop; return true;
    case (uint32_t)NpcKind::AccessoryShop: out = ShopKind::AccessoryShop; return true;
    case (uint32_t)NpcKind::Potion: out = ShopKind::Potion; return true;
    default: return false;
    }
}
uint32_t TableOf(const NpcDef& d)
{
    ShopKind k;
    return TableToShopKind((uint32_t)d.kind, k) ? (uint32_t)d.kind : 0;
}
tw::ResultCode MapStatus(ShopStatus s)
{
    switch (s) {
    case ShopStatus::Ok: return tw::ResultCode::Ok;
    case ShopStatus::UnknownItem: case ShopStatus::NotSoldHere: case ShopStatus::EmptySlot: return tw::ResultCode::NotFound;
    case ShopStatus::NotEnoughGold: return tw::ResultCode::InsufficientGold;
    case ShopStatus::NotEnoughPoints: return tw::ResultCode::InsufficientPoints;
    case ShopStatus::NotSellable: case ShopStatus::ItemEquipped: return tw::ResultCode::Forbidden;
    case ShopStatus::InventoryFull: return tw::ResultCode::InventoryFull;
    case ShopStatus::PriceOverflow: case ShopStatus::GoldCapExceeded: case ShopStatus::BadQuantity: return tw::ResultCode::LimitExceeded;
    case ShopStatus::OnCooldown: return tw::ResultCode::Cooldown;
    default: return tw::ResultCode::InvalidRequest;
    }
}
class VectorPort final : public InventoryPort {
public:
    explicit VectorPort(const InventoryPort& src) : v_(src.SlotCount())
    { for (size_t i = 0; i < v_.size(); ++i) v_[i] = src.Get(i); }
    size_t SlotCount() const override { return v_.size(); }
    SlotValue Get(size_t i) const override { return v_[i]; }
    void Set(size_t i, SlotValue v) override { v_[i] = v; }
private:
    std::vector<SlotValue> v_;
};
}  // namespace

// Lane catinfo: an NPC kind that is known but has NO service bit yet (Goddess = 10; Codex has not assigned one).
// The DevelopmentTownV1 NpcSpawn / DialogOpen frames require a non-zero known service mask, so such an NPC is
// accepted by Configure but kept OFF the wire: no NpcSpawn, and Interact answers the existing NoService refusal.
// Any other kind without a service bit still refuses Configure.
// Lane server6: PetShop (11) is the same kind of NPC. Both are published ONLY to a DevelopmentTownV2 session, through
// the V2 frames (AdvancedKind); a V1 session never sees them.
static bool UnpublishedKnownKind(const NpcDef& d) { return d.kind == NpcKind::Goddess || d.kind == NpcKind::PetShop; }
static bool AdvancedKind(const NpcDef& d) { return d.kind == NpcKind::Goddess || d.kind == NpcKind::PetShop; }
namespace taw = TownAdvancedWire;

TownWireService::TownWireService() = default;
TownWireService::~TownWireService() = default;

bool TownWireService::LoadCatalog(const std::string& path, std::string& error)
{
    auto c = std::make_unique<mmo::items::Catalog>();
    if (!mmo::items::LoadCatalogFile(path, *c, error)) return false;
    ownedCatalog_ = std::move(c);
    return true;
}

bool TownWireService::Configure(const mmo::world::NpcRegistry* npcs, const mmo::items::Catalog* catalog,
                                IWalletStore* store, uint32_t localMap, float cellSize)
{
    if (!npcs || !catalog || !store || !(cellSize > 0)) return false;
    npcs_ = npcs; catalog_ = catalog; store_ = store; map_ = localMap; cell_ = cellSize;
    for (const NpcDef* d : npcs_->OnMap(map_)) {  // every NPC of this map must be publishable
        if (UnpublishedKnownKind(*d)) continue;
        tw::NpcSpawn s{};
        s.npcId = d->id; s.mapId = d->map; s.x = d->x; s.y = d->y;
        s.services = tw::ServicesFromNpcKind((uint32_t)d->kind); s.shopTableId = TableOf(*d);
        s.facing = d->facing; s.radius = d->radius;
        tw::NpcSpawnBody b{};
        if (!tw::MakeName(d->name, s.name) || !tw::Encode(s, b)) { npcs_ = nullptr; return false; }
    }
    if (!BuildOffers()) { npcs_ = nullptr; return false; }
    return true;
}

bool TownWireService::BuildOffers()
{
    offers_.clear();
    for (uint32_t table = 1; table <= 4; ++table) {
        ShopKind kind;
        TableToShopKind(table, kind);
        ShopService shop(*catalog_);
        auto& list = offers_[table];
        for (const uint32_t id : shop.Inventory(kind)) {
            const auto* it = catalog_->Find(id);
            tw::Offer o{};
            o.itemId = id;
            if (!tw::MakeName(it->name, o.name)) return false;
            if (!TownSharedAdapter::TryMapSubtype(it->subtype, o.itemType, o.weaponClass)) return false;
            o.requiredLevel = (uint16_t)std::max<uint32_t>(1, std::min<uint32_t>(it->levelReq, 1000));
            const uint8_t allowed = mmo::items::AllowedClasses(it->subtype);
            o.classMask = allowed ? allowed : mmo::items::kAllClasses;
            o.quantityLimit = 9999;  // ShopService::Buy bound per request
            if (it->currency == mmo::items::Currency::Gold) { o.currencies = 1; o.goldPrice = it->buyPrice; }
            else { o.currencies = 2; o.pointPrice = it->buyPrice; }
            if (!tw::Valid(o)) return false;  // the catalog must be expressible on the wire: fail closed
            list.push_back(o);
            if (list.size() > tw::kMaxOffers) return false;
        }
    }
    return true;
}

void TownWireService::Push(OutFrames& out, uint16_t opcode, const uint8_t* data, size_t n)
{
    OutFrame f;
    f.opcode = opcode;
    f.body.assign(data, data + n);
    out.push_back(std::move(f));
}

void TownWireService::RefreshUids(Sess& s, const InventoryPort& inv)
{
    const size_t n = std::min(inv.SlotCount(), s.uid.size());
    for (size_t i = 0; i < n; ++i) {
        const SlotValue cur = inv.Get(i);
        if (cur.itemId == 0 || cur.quantity == 0) { s.uid[i] = 0; s.known[i] = {}; continue; }
        if (s.uid[i] == 0 || s.known[i].itemId != cur.itemId) s.uid[i] = nextUid_++;
        s.known[i] = cur;
    }
}

void TownWireService::Open(uint32_t sid, const PlayerView& v, uint32_t legacyGold, const InventoryPort& inv)
{
    if (!Configured()) return;
    Sess s;
    s.characterId = v.characterId;
    s.walletOk = store_->Load(v.characterId, legacyGold, s.wallet);
    RefreshUids(s, inv);
    sessions_[sid] = std::move(s);
}

void TownWireService::CloseDialog(Sess& s, tw::CloseReason reason, OutFrames* out)
{
    if (!s.dialogContext) return;
    if (out) {
        tw::DialogClose c{ s.dialogNpc, s.dialogContext, reason };
        tw::DialogCloseBody b{};
        if (tw::Encode(c, b)) Push(*out, tw::kDialogCloseOpcode, b.data(), b.size());
    }
    s.dialogNpc = 0;
    s.dialogContext = 0;
    stats_.closed++;
}

void TownWireService::End(uint32_t sid, tw::CloseReason reason, OutFrames* out)
{
    auto it = sessions_.find(sid);
    if (it == sessions_.end()) return;
    CloseDialog(it->second, reason, out);
    sessions_.erase(it);
}

bool TownWireService::InRange(const PlayerView& v, uint32_t npcId) const
{
#ifdef TWIRE_MUTANT_NO_RANGE_CHECK
    const NpcDef* d = npcs_->ById(npcId);
    return d && d->map == v.map;  // mutant: distance ignored
#else
    return npcs_->CanInteract(v.x, v.y, v.map, npcId);
#endif
}

void TownWireService::Observe(uint32_t sid, const PlayerView& v, OutFrames& out)
{
    auto it = sessions_.find(sid);
    if (it == sessions_.end()) return;
    Sess& s = it->second;
    std::set<uint32_t> now;
    if (v.map == map_ && std::isfinite(v.x) && std::isfinite(v.y)) {
        const long pcx = (long)std::floor(v.x / cell_), pcy = (long)std::floor(v.y / cell_);
        for (const NpcDef* d : npcs_->OnMap(map_)) {
            if (UnpublishedKnownKind(*d) && !(s.advanced && AdvancedKind(*d))) continue;
            const long cx = (long)std::floor(d->x / cell_), cy = (long)std::floor(d->y / cell_);
            if (std::labs(cx - pcx) <= 1 && std::labs(cy - pcy) <= 1) now.insert(d->id);
        }
    }
    for (const uint32_t id : s.visible) {
        if (now.count(id)) continue;
        tw::NpcDespawnBody b{};
        if (tw::Encode(tw::NpcDespawn{ id }, b)) { Push(out, tw::kNpcDespawnOpcode, b.data(), b.size()); stats_.despawns++; }
    }
    for (const uint32_t id : now) {
        if (s.visible.count(id)) continue;
        const NpcDef* d = npcs_->ById(id);
        if (s.advanced && AdvancedKind(*d)) {  // lane server6: 1111 NpcSpawnV2 (Goddess 64 / Pet 128, table 0)
            taw::NpcSpawnV2 v2{};
            v2.npcId = d->id; v2.mapId = d->map; v2.x = d->x; v2.y = d->y;
            v2.services = taw::ServicesFromNpcKind((uint32_t)d->kind); v2.shopTableId = 0;
            v2.facing = d->facing; v2.radius = d->radius;
            taw::NpcSpawnV2Body b2{};
            if (taw::MakeName(d->name, v2.name) && taw::Encode(v2, b2)) { Push(out, taw::kNpcSpawnV2Opcode, b2.data(), b2.size()); stats_.spawns++; }
            continue;
        }
        tw::NpcSpawn sp{};
        sp.npcId = d->id; sp.mapId = d->map; sp.x = d->x; sp.y = d->y;
        sp.services = tw::ServicesFromNpcKind((uint32_t)d->kind); sp.shopTableId = TableOf(*d);
        sp.facing = d->facing; sp.radius = d->radius;
        tw::NpcSpawnBody b{};
        if (tw::MakeName(d->name, sp.name) && tw::Encode(sp, b)) { Push(out, tw::kNpcSpawnOpcode, b.data(), b.size()); stats_.spawns++; }
    }
    s.visible = std::move(now);
    if (s.dialogContext) {
        if (!v.alive) { CloseDialog(s, tw::CloseReason::Dead, &out); stats_.autoClosed++; }
        else if (!InRange(v, s.dialogNpc)) { CloseDialog(s, tw::CloseReason::OutOfRange, &out); stats_.autoClosed++; }
    }
}

void TownWireService::SyncLegacyGold(uint32_t sid, uint32_t legacyGold)
{
    auto it = sessions_.find(sid);
    if (it == sessions_.end() || !it->second.walletOk || it->second.wallet.gold == legacyGold) return;
    it->second.wallet.gold = legacyGold;
    it->second.walletRevision++;
}

TownWireService::Dedupe TownWireService::CheckDedupe(Sess& s, uint16_t opcode, uint64_t requestId, const void* body,
                                                     size_t size, OutFrames& out)
{
    for (const Cached& c : s.recent) {
        uint64_t req = 0;
        std::memcpy(&req, c.body.data() + 1, sizeof(req));  // every C2S 81..84 body: version, requestId u64 LE
        if (req != requestId) continue;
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

void TownWireService::Remember(Sess& s, uint16_t opcode, const void* body, size_t size, const OutFrames& reply)
{
    Cached c;
    c.opcode = opcode;
    c.body.assign((const uint8_t*)body, (const uint8_t*)body + size);
    c.reply = reply;
    s.recent.push_back(std::move(c));
    while (s.recent.size() > kDedupeWindow) s.recent.pop_front();
}

InteractOutcome TownWireService::Interact(uint32_t sid, const PlayerView& v, const void* body, size_t size, OutFrames& out)
{
    auto it = sessions_.find(sid);
    tw::Interact req{};
    if (it == sessions_.end() || !tw::Decode(body, size, req)) { stats_.decodeDropped++; return InteractOutcome::Dropped; }
    Sess& s = it->second;
    OutFrames reply;
    const Dedupe d = CheckDedupe(s, tw::kInteractOpcode, req.requestId, body, size, out);
    if (d == Dedupe::Replayed) return InteractOutcome::Replayed;
    if (d == Dedupe::Conflict) return InteractOutcome::Dropped;
    const NpcDef* npc = npcs_->ById(req.npcId);
    if (!npc || npc->map != v.map || v.map != map_) { stats_.interactRefused++; return InteractOutcome::UnknownNpc; }
    if (!v.alive) { stats_.interactRefused++; return InteractOutcome::Dead; }
    if (!InRange(v, req.npcId)) { stats_.interactRefused++; return InteractOutcome::OutOfRange; }
    if (s.advanced && AdvancedKind(*npc)) {  // lane server6: 1112 DialogOpenV2, no shop list / wallet
        taw::DialogOpenV2 o2{};
        o2.requestId = req.requestId; o2.npcId = npc->id; o2.contextId = nextContext_;
        o2.services = taw::ServicesFromNpcKind((uint32_t)npc->kind); o2.shopTableId = 0;
        taw::DialogOpenV2Body b2{};
        if (!taw::Encode(o2, b2)) { stats_.interactRefused++; return InteractOutcome::NoService; }
        CloseDialog(s, tw::CloseReason::Replaced, &reply);
        nextContext_++;
        s.dialogNpc = npc->id;
        s.dialogContext = o2.contextId;
        Push(reply, taw::kDialogOpenV2Opcode, b2.data(), b2.size());
        Remember(s, tw::kInteractOpcode, body, size, reply);
        out.insert(out.end(), reply.begin(), reply.end());
        stats_.interactOpened++;
        return InteractOutcome::Opened;
    }
    if (UnpublishedKnownKind(*npc)) { stats_.interactRefused++; return InteractOutcome::NoService; }
    tw::DialogOpen open{};
    open.requestId = req.requestId; open.npcId = npc->id; open.contextId = nextContext_;
    open.services = tw::ServicesFromNpcKind((uint32_t)npc->kind); open.shopTableId = TableOf(*npc);
    tw::DialogOpenBody ob{};
    if (!tw::Encode(open, ob)) { stats_.interactRefused++; return InteractOutcome::NoService; }
    CloseDialog(s, tw::CloseReason::Replaced, &reply);
    nextContext_++;
    s.dialogNpc = npc->id;
    s.dialogContext = open.contextId;
    Push(reply, tw::kDialogOpenOpcode, ob.data(), ob.size());
    if (open.services & tw::Shop) {
        tw::ShopList list{};
        list.npcId = npc->id; list.contextId = open.contextId; list.revision = 1; list.offers = offers_[open.shopTableId];
        std::vector<uint8_t> lb;
        if (tw::Encode(list, lb)) Push(reply, tw::kShopListOpcode, lb.data(), lb.size());
        tw::WalletBody wb{};
        if (s.walletOk && tw::Encode(tw::Wallet{ s.walletRevision, { s.wallet.gold, s.wallet.points } }, wb))
            Push(reply, tw::kWalletOpcode, wb.data(), wb.size());
    }
    Remember(s, tw::kInteractOpcode, body, size, reply);
    out.insert(out.end(), reply.begin(), reply.end());
    stats_.interactOpened++;
    return InteractOutcome::Opened;
}

void TownWireService::CloseRequest(uint32_t sid, const void* body, size_t size, OutFrames& out)
{
    auto it = sessions_.find(sid);
    tw::CloseRequest req{};
    if (it == sessions_.end() || !tw::Decode(body, size, req)) { stats_.decodeDropped++; return; }
    Sess& s = it->second;
    OutFrames reply;
    if (CheckDedupe(s, tw::kCloseRequestOpcode, req.requestId, body, size, out) != Dedupe::Fresh) return;
    if (s.dialogNpc == req.npcId && s.dialogContext == req.contextId)
        CloseDialog(s, tw::CloseReason::PlayerClosed, &reply);  // a stale close (other context) changes nothing
    Remember(s, tw::kCloseRequestOpcode, body, size, reply);
    out.insert(out.end(), reply.begin(), reply.end());
}

void TownWireService::PushResult(OutFrames& out, uint64_t req, uint32_t npc, uint64_t ctx, tw::Operation op,
                                 tw::ResultCode code)
{
    tw::ServiceResult r{};
    r.requestId = req; r.npcId = npc; r.contextId = ctx; r.operation = op; r.code = code;
    tw::ServiceResultBody b{};
    if (tw::Encode(r, b)) Push(out, tw::kServiceResultOpcode, b.data(), b.size());
    stats_.txRefused++;
}

void TownWireService::PushSuccess(Sess& s, OutFrames& out, uint64_t req, uint32_t npc, uint64_t ctx, tw::Operation op,
                                  int slot, const InventoryPort& inv)
{
    tw::ServiceResult r{};
    r.requestId = req; r.npcId = npc; r.contextId = ctx; r.operation = op; r.code = tw::ResultCode::Ok;
    r.inventoryRevision = s.inventoryRevision; r.walletRevision = s.walletRevision;
    r.balance = { s.wallet.gold, s.wallet.points };
    r.inventorySlot = (uint8_t)slot;
    const SlotValue cur = inv.Get((size_t)slot);
    if (cur.itemId && cur.quantity) { r.item.instanceUid = s.uid[(size_t)slot]; r.item.itemId = cur.itemId; r.item.quantity = cur.quantity; }
    tw::ServiceResultBody b{};
    if (tw::Encode(r, b)) Push(out, tw::kServiceResultOpcode, b.data(), b.size());
    tw::WalletBody wb{};
    if (tw::Encode(tw::Wallet{ s.walletRevision, r.balance }, wb)) Push(out, tw::kWalletOpcode, wb.data(), wb.size());
    // 1107 Equipment: buy/sell never touch equipment (sell from equipment is refused), so it is not sent here.
}

IWalletStore::OpLookup TownWireService::ReceiptGate(Sess& s, const IWalletStore::OpTag& tag, uint64_t req, uint32_t npc, uint64_t ctx,
                                  tw::Operation op, const InventoryPort& inv, OutFrames& reply,
                                  const std::function<void(tw::ResultCode)>& refuse, uint32_t expectItem)
{
    int slot = -1;
    switch (store_->Lookup(s.characterId, tag, slot)) {
    case IWalletStore::OpLookup::NotFound: return IWalletStore::OpLookup::NotFound;
    case IWalletStore::OpLookup::Replay:
        // Committed before (e.g. the reply was lost to a crash): answer Ok from the current state, charge nothing.
        // A Buy whose item is not in the reported slot was committed but its legacy delivery was lost (crash before
        // the character snapshot was saved): it cannot be reported Ok, and is never charged or delivered twice.
        if (expectItem != 0 && (slot < 0 || (size_t)slot >= inv.SlotCount() || inv.Get((size_t)slot).itemId != expectItem ||
                                inv.Get((size_t)slot).quantity == 0)) {
            stats_.replayUndelivered++;
            refuse(tw::ResultCode::Conflict);
            return IWalletStore::OpLookup::Conflict;
        }
        stats_.receiptReplays++;
        PushReplay(s, reply, req, npc, ctx, op, slot, inv);
        return IWalletStore::OpLookup::Replay;
    case IWalletStore::OpLookup::Conflict:
        stats_.receiptConflicts++;
        refuse(tw::ResultCode::Conflict);
        return IWalletStore::OpLookup::Conflict;
    default:
        stats_.storeErrors++;
        refuse(tw::ResultCode::Unavailable);
        return IWalletStore::OpLookup::Error;
    }
}

void TownWireService::PushReplay(Sess& s, OutFrames& out, uint64_t req, uint32_t npc, uint64_t ctx, tw::Operation op,
                                 int slot, const InventoryPort& inv)
{
    tw::ServiceResult r{};
    r.requestId = req; r.npcId = npc; r.contextId = ctx; r.operation = op; r.code = tw::ResultCode::Ok;
    r.inventoryRevision = s.inventoryRevision; r.walletRevision = s.walletRevision;
    r.balance = { s.wallet.gold, s.wallet.points };
    if (slot >= 0 && (size_t)slot < inv.SlotCount() && (size_t)slot < s.uid.size()) {
        r.inventorySlot = (uint8_t)slot;
        const SlotValue cur = inv.Get((size_t)slot);
        if (cur.itemId && cur.quantity) { r.item.instanceUid = s.uid[(size_t)slot]; r.item.itemId = cur.itemId; r.item.quantity = cur.quantity; }
    }
    tw::ServiceResultBody b{};
    if (tw::Encode(r, b)) Push(out, tw::kServiceResultOpcode, b.data(), b.size());
    tw::WalletBody wb{};
    if (tw::Encode(tw::Wallet{ s.walletRevision, r.balance }, wb)) Push(out, tw::kWalletOpcode, wb.data(), wb.size());
}

void TownWireService::Buy(uint32_t sid, const PlayerView& v, InventoryPort& inv, uint32_t& legacyGold, const void* body,
                          size_t size, OutFrames& out, std::vector<int>& changedSlots)
{
    auto it = sessions_.find(sid);
    tw::Buy req{};
    if (it == sessions_.end() || !tw::Decode(body, size, req)) { stats_.decodeDropped++; return; }
    Sess& s = it->second;
    OutFrames reply;
    const Dedupe d = CheckDedupe(s, tw::kBuyOpcode, req.requestId, body, size, out);
    if (d == Dedupe::Replayed) return;
    const auto refuse = [&](tw::ResultCode c) {
        PushResult(reply, req.requestId, req.npcId, req.contextId, tw::Operation::Buy, c);
        if (d == Dedupe::Fresh) Remember(s, tw::kBuyOpcode, body, size, reply);
        out.insert(out.end(), reply.begin(), reply.end());
    };
    if (d == Dedupe::Conflict) return refuse(tw::ResultCode::Conflict);
    if (s.dialogNpc != req.npcId || s.dialogContext != req.contextId) return refuse(tw::ResultCode::Stale);
    if (!v.alive) return refuse(tw::ResultCode::Forbidden);
    if (!InRange(v, req.npcId)) {
        refuse(tw::ResultCode::OutOfRange);
        CloseDialog(s, tw::CloseReason::OutOfRange, &out);
        return;
    }
    const NpcDef* npc = npcs_->ById(req.npcId);
    ShopKind kind;
    if (!npc || !TableToShopKind(TableOf(*npc), kind)) return refuse(tw::ResultCode::Unavailable);
    if (!s.walletOk) return refuse(tw::ResultCode::Unavailable);
    SyncLegacyGold(sid, legacyGold);
    IWalletStore::OpTag tag;
    {
        char b[96];
        std::snprintf(b, sizeof b, "tw1:%" PRId64 ":B:%" PRIu64, s.characterId, req.requestId);
        tag.opId = b;
        std::snprintf(b, sizeof b, "npc=%u item=%u qty=%u cur=%u", req.npcId, req.itemId, req.quantity,
                      (unsigned)req.currency);
        tag.fingerprint = b;
        tag.kind = IWalletStore::kOpKindBuy;
    }
#ifndef TWSTORE_MUTANT_NO_RECEIPT_ON_BUY
    const auto gate = ReceiptGate(s, tag, req.requestId, req.npcId, req.contextId, tw::Operation::Buy, inv, reply, refuse,
                                  req.itemId);
    if (gate == IWalletStore::OpLookup::Replay) {
        if (d == Dedupe::Fresh) Remember(s, tw::kBuyOpcode, body, size, reply);
        out.insert(out.end(), reply.begin(), reply.end());
        return;
    }
    if (gate != IWalletStore::OpLookup::NotFound) return;  // refused (Conflict / Unavailable) inside the gate
#endif
    const auto* item = catalog_->Find(req.itemId);
    if (!item || item->shop != kind) return refuse(tw::ResultCode::NotFound);
#ifndef TWIRE_MUTANT_TRUST_CLIENT_CURRENCY
    const auto catalogCurrency = item->currency == mmo::items::Currency::Points ? TownItemRules::Currency::Points
                                                                                 : TownItemRules::Currency::Gold;
    if (req.currency != catalogCurrency) return refuse(tw::ResultCode::InvalidRequest);
#endif
    RefreshUids(s, inv);
    VectorPort plan(inv);
    Wallet next = s.wallet;
    const TxResult tx = ShopService(*catalog_).Buy(kind, next, plan, req.itemId, (int64_t)req.quantity);
    if (tx.status != ShopStatus::Ok) return refuse(MapStatus(tx.status));
    if (next.gold > kLegacyGoldCap) return refuse(tw::ResultCode::LimitExceeded);
    int first = -1;
    for (size_t i = 0; i < inv.SlotCount() && first < 0; ++i) {
        const SlotValue a = inv.Get(i), b = plan.Get(i);
        if (a.itemId != b.itemId || a.quantity != b.quantity) first = (int)i;
    }
#ifdef TWSTORE_MUTANT_NO_RECEIPT_ON_BUY
    (void)tag;  // mutant: no receipt lookup / record on Buy (a crash retry charges again)
    if (!store_->Commit(s.characterId, next)) return refuse(tw::ResultCode::Unavailable);
#else
    tag.delivery = outbox::Encode(outbox::Diff(inv, plan));  // lane outbox: what B (the snapshot) must deliver
    tag.goldDelta = (int64_t)next.gold - (int64_t)s.wallet.gold;
    switch (store_->CommitOp(s.characterId, s.wallet, next, tag, first)) {
    case IWalletStore::OpCommit::Ok: break;
    case IWalletStore::OpCommit::Conflict: stats_.receiptConflicts++; return refuse(tw::ResultCode::Conflict);
    default: stats_.storeErrors++; return refuse(tw::ResultCode::Unavailable);  // Replayed here = raced: no change
    }
#endif
    // Commit: nothing below can fail.
    for (size_t i = 0; i < inv.SlotCount(); ++i) {
        const SlotValue a = inv.Get(i), b = plan.Get(i);
        if (a.itemId == b.itemId && a.quantity == b.quantity) continue;
        inv.Set(i, b);
        changedSlots.push_back((int)i);
    }
    s.wallet = next;
    legacyGold = (uint32_t)next.gold;
    s.walletRevision++;
    s.inventoryRevision++;
    RefreshUids(s, inv);
    PushSuccess(s, reply, req.requestId, req.npcId, req.contextId, tw::Operation::Buy, first, inv);
    Remember(s, tw::kBuyOpcode, body, size, reply);
    out.insert(out.end(), reply.begin(), reply.end());
    stats_.buyOk++;
}

void TownWireService::Sell(uint32_t sid, const PlayerView& v, InventoryPort& inv, uint32_t& legacyGold, const void* body,
                           size_t size, OutFrames& out, std::vector<int>& changedSlots)
{
    auto it = sessions_.find(sid);
    tw::Sell req{};
    if (it == sessions_.end() || !tw::Decode(body, size, req)) { stats_.decodeDropped++; return; }
    Sess& s = it->second;
    OutFrames reply;
    const Dedupe d = CheckDedupe(s, tw::kSellOpcode, req.requestId, body, size, out);
    if (d == Dedupe::Replayed) return;
    const auto refuse = [&](tw::ResultCode c) {
        PushResult(reply, req.requestId, req.npcId, req.contextId, tw::Operation::Sell, c);
        if (d == Dedupe::Fresh) Remember(s, tw::kSellOpcode, body, size, reply);
        out.insert(out.end(), reply.begin(), reply.end());
    };
    if (d == Dedupe::Conflict) return refuse(tw::ResultCode::Conflict);
#ifndef TWIRE_MUTANT_TRUST_CLIENT_CURRENCY
    // Points sell is refused before any context / inventory / wallet work (ShopService::Sell settles gold only).
    if (req.currency != TownItemRules::Currency::Gold) return refuse(tw::ResultCode::Forbidden);
#endif
    if (s.dialogNpc != req.npcId || s.dialogContext != req.contextId) return refuse(tw::ResultCode::Stale);
    if (!v.alive) return refuse(tw::ResultCode::Forbidden);
    if (!InRange(v, req.npcId)) {
        refuse(tw::ResultCode::OutOfRange);
        CloseDialog(s, tw::CloseReason::OutOfRange, &out);
        return;
    }
    const NpcDef* npc = npcs_->ById(req.npcId);
    ShopKind kind;
    if (!npc || !TableToShopKind(TableOf(*npc), kind)) return refuse(tw::ResultCode::Unavailable);
    if (!s.walletOk) return refuse(tw::ResultCode::Unavailable);
    SyncLegacyGold(sid, legacyGold);
    RefreshUids(s, inv);
    IWalletStore::OpTag tag;
    {
        char b[96];
        std::snprintf(b, sizeof b, "tw1:%" PRId64 ":S:%" PRIu64, s.characterId, req.requestId);
        tag.opId = b;
        std::snprintf(b, sizeof b, "npc=%u slot=%u qty=%u cur=%u", req.npcId, (unsigned)req.inventorySlot,
                      req.quantity, (unsigned)req.currency);
        tag.fingerprint = b;
        tag.kind = IWalletStore::kOpKindSell;
    }
    const auto gate = ReceiptGate(s, tag, req.requestId, req.npcId, req.contextId, tw::Operation::Sell, inv, reply, refuse, 0);
    if (gate == IWalletStore::OpLookup::Replay) {
        if (d == Dedupe::Fresh) Remember(s, tw::kSellOpcode, body, size, reply);
        out.insert(out.end(), reply.begin(), reply.end());
        return;
    }
    if (gate != IWalletStore::OpLookup::NotFound) return;  // refused (Conflict / Unavailable) inside the gate
    if (req.inventorySlot >= inv.SlotCount() || s.uid[req.inventorySlot] == 0) return refuse(tw::ResultCode::NotFound);
    if (s.uid[req.inventorySlot] != req.expectedInstanceUid) return refuse(tw::ResultCode::Stale);
    VectorPort plan(inv);
    Wallet next = s.wallet;
    const TxResult tx = ShopService(*catalog_).Sell(next, plan, (int)req.inventorySlot, (int64_t)req.quantity);
    if (tx.status != ShopStatus::Ok) return refuse(MapStatus(tx.status));
    if (next.gold > kLegacyGoldCap) return refuse(tw::ResultCode::LimitExceeded);
    tag.delivery = outbox::Encode(outbox::Diff(inv, plan));  // lane outbox
    tag.goldDelta = (int64_t)next.gold - (int64_t)s.wallet.gold;
    switch (store_->CommitOp(s.characterId, s.wallet, next, tag, (int)req.inventorySlot)) {
    case IWalletStore::OpCommit::Ok: break;
    case IWalletStore::OpCommit::Conflict: stats_.receiptConflicts++; return refuse(tw::ResultCode::Conflict);
    default: stats_.storeErrors++; return refuse(tw::ResultCode::Unavailable);
    }
    inv.Set(req.inventorySlot, plan.Get(req.inventorySlot));
    changedSlots.push_back((int)req.inventorySlot);
    s.wallet = next;
    legacyGold = (uint32_t)next.gold;
    s.walletRevision++;
    s.inventoryRevision++;
    RefreshUids(s, inv);
    PushSuccess(s, reply, req.requestId, req.npcId, req.contextId, tw::Operation::Sell, req.inventorySlot, inv);
    Remember(s, tw::kSellOpcode, body, size, reply);
    out.insert(out.end(), reply.begin(), reply.end());
    stats_.sellOk++;
}

uint64_t TownWireService::OpenContext(uint32_t sid) const
{ auto it = sessions_.find(sid); return it == sessions_.end() ? 0 : it->second.dialogContext; }
uint32_t TownWireService::OpenNpc(uint32_t sid) const
{ auto it = sessions_.find(sid); return it == sessions_.end() ? 0 : it->second.dialogNpc; }
uint64_t TownWireService::SlotUid(uint32_t sid, size_t slot) const
{ auto it = sessions_.find(sid); return it == sessions_.end() || slot >= it->second.uid.size() ? 0 : it->second.uid[slot]; }
void TownWireService::SetAdvanced(uint32_t sid, bool advanced)
{ auto it = sessions_.find(sid); if (it != sessions_.end()) it->second.advanced = advanced; }
bool TownWireService::ReloadWallet(uint32_t sid, uint32_t legacyGold, Wallet& out, uint64_t& revision)
{
    auto it = sessions_.find(sid);
    if (it == sessions_.end() || !store_) return false;
    Sess& s = it->second;
    Wallet w{};
    if (!store_->Load(s.characterId, legacyGold, w)) { s.walletOk = false; return false; }
    if (!s.walletOk || w.gold != s.wallet.gold || w.points != s.wallet.points) s.walletRevision++;
    s.wallet = w;
    s.walletOk = true;
    out = w;
    revision = s.walletRevision;
    return true;
}
bool TownWireService::WalletOf(uint32_t sid, Wallet& out) const
{ auto it = sessions_.find(sid); if (it == sessions_.end()) return false; out = it->second.wallet; return true; }
const std::set<uint32_t>* TownWireService::Visible(uint32_t sid) const
{ auto it = sessions_.find(sid); return it == sessions_.end() ? nullptr : &it->second.visible; }

}  // namespace mmo::town
