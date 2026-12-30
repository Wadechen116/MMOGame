// Lane twire (2026-12-30): TownWireService (DevelopmentTownV1 server logic) against the real data tables.
// Usage: town_wire_service_tests <Server/Data dir>
// Proves: NpcSpawn bytes == Shared codec + hand golden; AOI enter/leave; out-of-range interact refused; dialog open
// (1102 + 1104 + 1106); buy with gold (1105 Ok then 1106); duplicate request id replays identical bytes without a
// second charge; same id different body -> Conflict; insufficient gold; currency mismatch; points sell refused before
// any transaction; gold sell; stale context; uid fencing; auto-close on leaving range; End -> WorldChanged close.
// Mutants (WILL_FAIL): TWIRE_MUTANT_NO_RANGE_CHECK, TWIRE_MUTANT_TRUST_CLIENT_CURRENCY.
#include "TownWireService.h"
#include "ItemCatalog.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace mmo::town;
namespace tw = TownServicesWire;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

struct Slot { uint32_t itemId = 0; uint32_t quantity = 0; };

static std::vector<uint8_t> Body(const tw::Interact& v) { tw::InteractBody b{}; tw::Encode(v, b); return { b.begin(), b.end() }; }
static std::vector<uint8_t> Body(const tw::CloseRequest& v) { tw::CloseRequestBody b{}; tw::Encode(v, b); return { b.begin(), b.end() }; }
static std::vector<uint8_t> Body(const tw::Buy& v) { tw::BuyBody b{}; tw::Encode(v, b); return { b.begin(), b.end() }; }
static std::vector<uint8_t> Body(const tw::Sell& v) { tw::SellBody b{}; tw::Encode(v, b); return { b.begin(), b.end() }; }

static const OutFrame* Find(const OutFrames& f, uint16_t op)
{
    for (const auto& x : f) if (x.opcode == op) return &x;
    return nullptr;
}
static tw::ServiceResult Result(const OutFrames& f)
{
    tw::ServiceResult r{};
    const OutFrame* x = Find(f, tw::kServiceResultOpcode);
    if (x) tw::Decode(x->body.data(), x->body.size(), r);
    return r;
}
static bool SameFrames(const OutFrames& a, const OutFrames& b)
{
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) if (a[i].opcode != b[i].opcode || a[i].body != b[i].body) return false;
    return true;
}

int main(int argc, char** argv)
{
    if (argc < 2) { std::printf("usage: town_wire_service_tests <Server/Data dir>\n"); return 2; }
    const std::string dir = argv[1];
    mmo::world::NpcRegistry npcs;
    mmo::world::NpcRegistry::Config cfg;
    cfg.mapSizes[3] = { 200.0f, 200.0f };
    CHECK(npcs.LoadFile(dir + "/town_npcs.txt", cfg).ok());
    mmo::items::Catalog catalog;
    std::string err;
    CHECK(mmo::items::LoadCatalogFile(dir + "/item_catalog_town.txt", catalog, err));
    SessionWalletStore store;
    TownWireService svc;
    store.SetPoints(42, 100000);  // before Open: Load seeds the session wallet
    CHECK(!svc.Configure(nullptr, &catalog, &store, 3, 16.0f));
    CHECK(svc.Configure(&npcs, &catalog, &store, 3, 16.0f));

    Slot inv[50]{};
    ArrayInventoryPort<Slot> port(inv, 50);
    uint32_t gold = 1000;
    const uint32_t sid = 7;
    PlayerView v; v.characterId = 42; v.map = 3; v.x = 40; v.y = 40;
    svc.Open(sid, v, gold, port);

    // ---- AOI spawn + golden ----
    OutFrames out;
    svc.Observe(sid, v, out);
    const OutFrame* sp = Find(out, tw::kNpcSpawnOpcode);
    CHECK(sp && sp->body.size() == tw::kNpcSpawnSize);
    if (sp) {
        tw::NpcSpawn e{}; e.npcId = 1001; e.mapId = 3; e.x = 40; e.y = 38; e.services = tw::Shop; e.shopTableId = 1;
        e.facing = 90; e.radius = 3; tw::MakeName("Armsmaster Kael", e.name);
        tw::NpcSpawnBody g{};
        CHECK(tw::Encode(e, g));
        CHECK(std::memcmp(g.data(), sp->body.data(), g.size()) == 0);
        const uint8_t head[25] = { 0x01, 0xe9, 0x03, 0, 0, 0x03, 0, 0, 0, 0x00, 0x00, 0x20, 0x42, 0x00, 0x00, 0x18, 0x42,
                                   0x01, 0, 0, 0, 0x01, 0, 0, 0 };
        CHECK(std::memcmp(head, sp->body.data(), 25) == 0);
        CHECK(sp->body[58] == 90 && sp->body[59] == 0);                            // facing u16 @58
        CHECK(sp->body[60] == 0 && sp->body[61] == 0 && sp->body[62] == 0x40 && sp->body[63] == 0x40);  // radius 3.0f
        CHECK(std::strcmp((const char*)sp->body.data() + 25, "Armsmaster Kael") == 0);
    }
    CHECK(svc.Visible(sid) && svc.Visible(sid)->count(1001) == 1);
    out.clear();
    svc.Observe(sid, v, out);
    CHECK(out.empty());  // no re-spawn while nothing changes

    // ---- out-of-range interact ----
    PlayerView far = v; far.x = 45; far.y = 50;  // 13 tiles from 1001 (radius 3)
    out.clear();
    CHECK(svc.Interact(sid, far, Body(tw::Interact{ 1, 1001 }).data(), tw::kInteractSize, out) == InteractOutcome::OutOfRange);
    CHECK(out.empty() && svc.OpenContext(sid) == 0);
    out.clear();
    CHECK(svc.Interact(sid, v, Body(tw::Interact{ 2, 9999 }).data(), tw::kInteractSize, out) == InteractOutcome::UnknownNpc);
    // malformed body (bad version) dropped
    auto bad = Body(tw::Interact{ 3, 1001 }); bad[0] = 2;
    CHECK(svc.Interact(sid, v, bad.data(), bad.size(), out) == InteractOutcome::Dropped && out.empty());

    // ---- open dialog ----
    out.clear();
    CHECK(svc.Interact(sid, v, Body(tw::Interact{ 10, 1001 }).data(), tw::kInteractSize, out) == InteractOutcome::Opened);
    CHECK(out.size() == 3 && out[0].opcode == tw::kDialogOpenOpcode && out[1].opcode == tw::kShopListOpcode &&
          out[2].opcode == tw::kWalletOpcode);
    const uint64_t ctx = svc.OpenContext(sid);
    CHECK(ctx != 0 && svc.OpenNpc(sid) == 1001);
    tw::ShopList list;
    CHECK(out.size() > 1 && tw::Decode(out[1].body.data(), out[1].body.size(), list) && list.offers.size() == 13);

    // ---- buy with gold ----
    const auto buy1 = Body(tw::Buy{ 20, 1001, ctx, 2001, 1, TownItemRules::Currency::Gold });
    OutFrames first;
    std::vector<int> changed;
    svc.Buy(sid, v, port, gold, buy1.data(), buy1.size(), first, changed);
    tw::ServiceResult r = Result(first);
    CHECK(r.code == tw::ResultCode::Ok && r.operation == tw::Operation::Buy && r.inventorySlot == 0);
    CHECK(first.size() == 2 && first[0].opcode == tw::kServiceResultOpcode && first[1].opcode == tw::kWalletOpcode);
    CHECK(gold == 880 && inv[0].itemId == 2001 && inv[0].quantity == 1 && changed.size() == 1);
    CHECK(r.balance.gold == 880 && r.item.itemId == 2001 && r.item.instanceUid == svc.SlotUid(sid, 0) && r.item.instanceUid);

    // ---- duplicate request id: identical replay, no second charge ----
    OutFrames again;
    changed.clear();
    svc.Buy(sid, v, port, gold, buy1.data(), buy1.size(), again, changed);
    CHECK(SameFrames(first, again) && gold == 880 && inv[1].itemId == 0 && changed.empty());
    // same id, different body -> Conflict, nothing changes
    const auto buyConflict = Body(tw::Buy{ 20, 1001, ctx, 2001, 2, TownItemRules::Currency::Gold });
    out.clear();
    svc.Buy(sid, v, port, gold, buyConflict.data(), buyConflict.size(), out, changed);
    CHECK(Result(out).code == tw::ResultCode::Conflict && gold == 880 && inv[1].itemId == 0);

    // ---- insufficient gold ----
    out.clear();
    const auto poor = Body(tw::Buy{ 21, 1001, ctx, 2003, 5, TownItemRules::Currency::Gold });  // 1500 > 880
    svc.Buy(sid, v, port, gold, poor.data(), poor.size(), out, changed);
    r = Result(out);
    CHECK(r.code == tw::ResultCode::InsufficientGold && r.walletRevision == 0 && r.inventorySlot == 255);
    CHECK(out.size() == 1 && gold == 880 && inv[1].itemId == 0);

    // ---- currency mismatch (gold item requested with points) ----
    out.clear();
    const auto mism = Body(tw::Buy{ 22, 1001, ctx, 2001, 1, TownItemRules::Currency::Points });
    svc.Buy(sid, v, port, gold, mism.data(), mism.size(), out, changed);
    CHECK(Result(out).code == tw::ResultCode::InvalidRequest);
    CHECK(gold == 880 && inv[1].itemId == 0);

    // ---- points sell refused before any transaction ----
    const uint64_t uid0 = svc.SlotUid(sid, 0);
    out.clear();
    const auto psell = Body(tw::Sell{ 23, 1001, ctx, 0, uid0, 1, TownItemRules::Currency::Points });
    svc.Sell(sid, v, port, gold, psell.data(), psell.size(), out, changed);
    CHECK(Result(out).code == tw::ResultCode::Forbidden);
    CHECK(gold == 880 && inv[0].itemId == 2001);
    // stale uid
    out.clear();
    const auto ssell = Body(tw::Sell{ 24, 1001, ctx, 0, uid0 + 777, 1, TownItemRules::Currency::Gold });
    svc.Sell(sid, v, port, gold, ssell.data(), ssell.size(), out, changed);
    CHECK(Result(out).code == tw::ResultCode::Stale && inv[0].itemId == 2001);
    // stale context
    out.clear();
    const auto sctx = Body(tw::Buy{ 25, 1001, ctx + 1, 2001, 1, TownItemRules::Currency::Gold });
    svc.Buy(sid, v, port, gold, sctx.data(), sctx.size(), out, changed);
    CHECK(Result(out).code == tw::ResultCode::Stale && gold == 880);
    // gold sell
    out.clear();
    changed.clear();
    const auto gsell = Body(tw::Sell{ 26, 1001, ctx, 0, uid0, 1, TownItemRules::Currency::Gold });
    svc.Sell(sid, v, port, gold, gsell.data(), gsell.size(), out, changed);
    r = Result(out);
    CHECK(r.code == tw::ResultCode::Ok && r.operation == tw::Operation::Sell && r.inventorySlot == 0);
    CHECK(gold == 910 && inv[0].itemId == 0 && changed.size() == 1 && r.item.itemId == 0);

    // ---- out-of-range buy refused (moved away without a tick) ----
    out.clear();
    const auto farBuy = Body(tw::Buy{ 27, 1001, ctx, 2001, 1, TownItemRules::Currency::Gold });
    svc.Buy(sid, far, port, gold, farBuy.data(), farBuy.size(), out, changed);
    CHECK(Result(out).code == tw::ResultCode::OutOfRange && gold == 910 && svc.OpenContext(sid) == 0);

    // ---- auto close on leaving range ----
    out.clear();
    CHECK(svc.Interact(sid, v, Body(tw::Interact{ 30, 1001 }).data(), tw::kInteractSize, out) == InteractOutcome::Opened);
    const uint64_t ctx2 = svc.OpenContext(sid);
    CHECK(ctx2 > ctx);
    PlayerView away = v; away.x = 150; away.y = 150;
    out.clear();
    svc.Observe(sid, away, out);
    const OutFrame* cl = Find(out, tw::kDialogCloseOpcode);
    tw::DialogClose dc{};
    CHECK(cl && tw::Decode(cl->body.data(), cl->body.size(), dc) && dc.reason == tw::CloseReason::OutOfRange &&
          dc.contextId == ctx2 && dc.npcId == 1001);
    CHECK(svc.OpenContext(sid) == 0 && Find(out, tw::kNpcDespawnOpcode) && svc.Visible(sid)->empty());

    // ---- player close + End(WorldChanged) ----
    out.clear();
    CHECK(svc.Interact(sid, v, Body(tw::Interact{ 31, 1001 }).data(), tw::kInteractSize, out) == InteractOutcome::Opened);
    const uint64_t ctx3 = svc.OpenContext(sid);
    out.clear();
    svc.CloseRequest(sid, Body(tw::CloseRequest{ 32, 1001, ctx3 + 5 }).data(), tw::kCloseRequestSize, out);
    CHECK(out.empty() && svc.OpenContext(sid) == ctx3);  // stale close changes nothing
    svc.CloseRequest(sid, Body(tw::CloseRequest{ 33, 1001, ctx3 }).data(), tw::kCloseRequestSize, out);
    CHECK(out.size() == 1 && out[0].opcode == tw::kDialogCloseOpcode && svc.OpenContext(sid) == 0);
    out.clear();
    CHECK(svc.Interact(sid, v, Body(tw::Interact{ 34, 1001 }).data(), tw::kInteractSize, out) == InteractOutcome::Opened);
    out.clear();
    svc.End(sid, tw::CloseReason::WorldChanged, &out);
    CHECK(out.size() == 1 && tw::Decode(out[0].body.data(), out[0].body.size(), dc) && dc.reason == tw::CloseReason::WorldChanged);
    CHECK(!svc.Has(sid));

    // ---- points buy (AccessoryShop wings) ----
    svc.Open(sid, v, gold, port);
    PlayerView acc = v; acc.x = 60; acc.y = 40;  // NPC 1003 at (60, 38)
    out.clear();
    CHECK(svc.Interact(sid, acc, Body(tw::Interact{ 40, 1003 }).data(), tw::kInteractSize, out) == InteractOutcome::Opened);
    uint32_t wings = 0;
    for (const auto& [id, it] : catalog.items)
        if (it.shop == mmo::items::ShopKind::AccessoryShop && it.currency == mmo::items::Currency::Points) { wings = id; break; }
    CHECK(wings != 0);
    out.clear();
    const auto pbuy = Body(tw::Buy{ 41, 1003, svc.OpenContext(sid), wings, 1, TownItemRules::Currency::Points });
    svc.Buy(sid, acc, port, gold, pbuy.data(), pbuy.size(), out, changed);
    r = Result(out);
    Wallet w{};
    CHECK(r.code == tw::ResultCode::Ok && svc.WalletOf(sid, w) && w.points < 100000 && gold == 910);

    std::printf("town_wire_service_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
