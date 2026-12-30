// Lane twstore (2026-12-31): TownWireService + DbWalletStore + TownItemStore on a real SQLite file.
// Usage: town_wallet_store_tests <scratch dir> <Server/Data dir>
// Proves: points persist across a restart (connection closed, store re-attached, fresh service); gold is never stored
// (town_wallets.gold stays 0, legacy gold authoritative); every Buy/Sell writes a receipt; after a restart a retry with
// the same request id never charges again: a committed+delivered buy replays Ok (item in its slot), a buy whose reply
// AND legacy delivery died in the crash (commit durable) answers Conflict (no charge, no second delivery); same request
// id + other body -> Conflict, no charge; a sell retry replays too;
// detached store -> Unavailable; receipt payload codec.
// Mutant (WILL_FAIL): TWSTORE_MUTANT_NO_RECEIPT_ON_BUY (crash retry charges a second time).
#include "TownWireService.h"
#include "DbWalletStore.h"
#include "TownItemStore.h"
#include "ItemCatalog.h"
#include "sqlite3.h"

#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

using namespace mmo::town;
namespace tw = TownServicesWire;
namespace pt = mmo::persistence::town;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

struct Slot { uint32_t itemId = 0; uint32_t quantity = 0; };

template <class B, class T> static std::vector<uint8_t> Enc(const T& v) { B b{}; tw::Encode(v, b); return { b.begin(), b.end() }; }
static const OutFrame* Find(const OutFrames& f, uint16_t op)
{
    for (const auto& x : f) if (x.opcode == op) return &x;
    return nullptr;
}
static tw::ServiceResult Result(const OutFrames& f)
{
    tw::ServiceResult r{};
    r.code = tw::ResultCode::NotFound;
    const OutFrame* x = Find(f, tw::kServiceResultOpcode);
    if (x) tw::Decode(x->body.data(), x->body.size(), r);
    return r;
}

// Models the process dying right after the DB commit: the commit is durable, but the caller sees a failure, so nothing
// is applied in memory and no Ok reply leaves the server.
class CrashAfterCommit final : public IWalletStore {
public:
    explicit CrashAfterCommit(IWalletStore& inner) : in_(inner) {}
    bool crash = false;
    bool Load(int64_t c, uint32_t g, Wallet& out) override { return in_.Load(c, g, out); }
    bool Commit(int64_t c, const Wallet& n) override { const bool ok = in_.Commit(c, n); return crash ? false : ok; }
    OpLookup Lookup(int64_t c, const OpTag& t, int& slot) override { return in_.Lookup(c, t, slot); }
    OpCommit CommitOp(int64_t c, const Wallet& p, const Wallet& n, const OpTag& t, int slot) override
    { const OpCommit r = in_.CommitOp(c, p, n, t, slot); return crash ? OpCommit::Failed : r; }
private:
    IWalletStore& in_;
};

// One "server process": connection + store + wallet + service.
struct Proc {
    sqlite3* db = nullptr;
    pt::TownItemStore items;
    std::unique_ptr<DbWalletStore> wallet;
    std::unique_ptr<CrashAfterCommit> crash;
    TownWireService svc;
    bool ok = false;
    Proc(const std::string& path, const mmo::world::NpcRegistry& npcs, const mmo::items::Catalog& cat)
    {
        if (sqlite3_open(path.c_str(), &db) != SQLITE_OK) return;
        if (items.Attach(db) != pt::TwStatus::Ok) return;
        wallet = std::make_unique<DbWalletStore>(&items);
        wallet->clockMs = [] { return int64_t(1700000000000); };
        crash = std::make_unique<CrashAfterCommit>(*wallet);
        ok = svc.Configure(&npcs, &cat, crash.get(), 3, 16.0f);
    }
    ~Proc() { items.Detach(); if (db) sqlite3_close(db); }
};

static int64_t ReceiptCount(sqlite3* db)
{
    sqlite3_stmt* s = nullptr;
    int64_t n = -1;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM town_op_receipts", -1, &s, nullptr) == SQLITE_OK && sqlite3_step(s) == SQLITE_ROW)
        n = sqlite3_column_int64(s, 0);
    sqlite3_finalize(s);
    return n;
}

static uint64_t OpenShop(TownWireService& svc, uint32_t sid, const PlayerView& v, uint32_t npc, uint64_t req)
{
    OutFrames out;
    const auto body = Enc<tw::InteractBody>(tw::Interact{ req, npc });
    svc.Interact(sid, v, body.data(), body.size(), out);
    return svc.OpenContext(sid);
}

int main(int argc, char** argv)
{
    if (argc < 3) { std::printf("usage: town_wallet_store_tests <scratch dir> <Server/Data dir>\n"); return 2; }
    std::filesystem::create_directories(argv[1]);
#ifdef TWSTORE_MUTANT_NO_RECEIPT_ON_BUY
    const std::string path = std::string(argv[1]) + "/twstore_wallet_m1.db";
#else
    const std::string path = std::string(argv[1]) + "/twstore_wallet.db";
#endif
    for (const char* sfx : { "", "-wal", "-shm", "-journal" }) std::remove((path + sfx).c_str());
    const std::string data = argv[2];
    mmo::world::NpcRegistry npcs;
    mmo::world::NpcRegistry::Config cfg;
    cfg.mapSizes[3] = { 200.0f, 200.0f };
    CHECK(npcs.LoadFile(data + "/town_npcs.txt", cfg).ok());
    mmo::items::Catalog cat;
    std::string err;
    CHECK(mmo::items::LoadCatalogFile(data + "/item_catalog_town.txt", cat, err));
    const auto* mantle = cat.Find(2201);  // Mothwing Mantle: AccessoryShop (npc 1003), 300 points
    CHECK(mantle && mantle->currency == mmo::items::Currency::Points && mantle->buyPrice == 300);

    // payload codec
    {
        std::string fp; int slot = 0;
        CHECK(DbWalletStore::DecodePayload(DbWalletStore::EncodePayload("npc=1 item=2", 7), fp, slot) && fp == "npc=1 item=2" && slot == 7);
        CHECK(!DbWalletStore::DecodePayload("garbage", fp, slot) && !DbWalletStore::DecodePayload("x|slot=999", fp, slot) &&
              !DbWalletStore::DecodePayload("x|slot=1a", fp, slot));
    }

    const int64_t kChar = 42;
    const uint32_t sid = 7;
    PlayerView v; v.characterId = kChar; v.map = 3; v.x = 60; v.y = 40;
    Slot inv[50]{};
    ArrayInventoryPort<Slot> port(inv, 50);
    uint32_t gold = 1000;

    // ---- process 1: grant points, buy one mantle with points (receipt), then a buy whose reply is lost to a crash ----
    {
        Proc p(path, npcs, cat);
        CHECK(p.ok);
        CHECK(p.items.SaveWallet((uint64_t)kChar, pt::Wallet{ 0, 1000 }) == pt::TwStatus::Ok);
        p.svc.Open(sid, v, gold, port);
        Wallet w;
        CHECK(p.svc.WalletOf(sid, w) && w.points == 1000 && w.gold == 1000);
        uint64_t ctx = OpenShop(p.svc, sid, v, 1003, 1);
        CHECK(ctx != 0);
        OutFrames out; std::vector<int> changed;
        auto b = Enc<tw::BuyBody>(tw::Buy{ 100, 1003, ctx, 2201, 1, TownItemRules::Currency::Points });
        p.svc.Buy(sid, v, port, gold, b.data(), b.size(), out, changed);
        CHECK(Result(out).code == tw::ResultCode::Ok && changed.size() == 1 && inv[0].itemId == 2201);
        CHECK(p.svc.WalletOf(sid, w) && w.points == 700 && gold == 1000);
        CHECK(ReceiptCount(p.db) == 1);
        pt::Wallet dbw;
        CHECK(p.items.LoadWallet((uint64_t)kChar, dbw) == pt::TwStatus::Ok && dbw.points == 700 && dbw.gold == 0);

        // crash between commit and reply: request 101
        p.crash->crash = true;
        out.clear(); changed.clear();
        b = Enc<tw::BuyBody>(tw::Buy{ 101, 1003, ctx, 2201, 1, TownItemRules::Currency::Points });
        p.svc.Buy(sid, v, port, gold, b.data(), b.size(), out, changed);
        CHECK(Result(out).code != tw::ResultCode::Ok && changed.empty());  // no Ok left the "process"
        CHECK(p.items.LoadWallet((uint64_t)kChar, dbw) == pt::TwStatus::Ok && dbw.points == 400);  // durable commit
    }  // process gone (connection closed)

    // ---- process 2 (restart): points survived; retry of 101 replays, charges nothing ----
    {
        Proc p(path, npcs, cat);
        CHECK(p.ok);
        p.svc.Open(sid, v, gold, port);
        Wallet w;
        CHECK(p.svc.WalletOf(sid, w) && w.points == 400);  // points persisted across the restart
        const uint64_t ctx = OpenShop(p.svc, sid, v, 1003, 1);  // new process: new context
        // (a) req 100 committed AND delivered (slot 0 holds the mantle), reply lost: replay Ok, charge nothing
        OutFrames out; std::vector<int> changed;
        auto b = Enc<tw::BuyBody>(tw::Buy{ 100, 1003, ctx, 2201, 1, TownItemRules::Currency::Points });
        p.svc.Buy(sid, v, port, gold, b.data(), b.size(), out, changed);
        const auto r = Result(out);
        CHECK(r.code == tw::ResultCode::Ok && r.balance.points == 400 && r.inventorySlot == 0 && r.item.itemId == 2201 &&
              changed.empty());
        CHECK(p.svc.Stats().receiptReplays == 1);
        // (b) req 101 committed but its delivery died with process 1: never charged again, never delivered twice,
        // and not reported Ok (Conflict): the residual window documented in RESULT.md
        out.clear();
        b = Enc<tw::BuyBody>(tw::Buy{ 101, 1003, ctx, 2201, 1, TownItemRules::Currency::Points });
        p.svc.Buy(sid, v, port, gold, b.data(), b.size(), out, changed);
        CHECK(Result(out).code == tw::ResultCode::Conflict && changed.empty() && inv[1].itemId == 0);
        CHECK(p.svc.WalletOf(sid, w) && w.points == 400);
        pt::Wallet dbw;
        CHECK(p.items.LoadWallet((uint64_t)kChar, dbw) == pt::TwStatus::Ok && dbw.points == 400);  // not charged twice
        CHECK(p.svc.Stats().replayUndelivered == 1);
        CHECK(ReceiptCount(p.db) == 2);
        // same request id, other body (qty 2) -> Conflict, nothing charged
        out.clear();
        b = Enc<tw::BuyBody>(tw::Buy{ 101, 1003, ctx, 2201, 2, TownItemRules::Currency::Points });
        p.svc.Buy(sid, v, port, gold, b.data(), b.size(), out, changed);
        CHECK(Result(out).code == tw::ResultCode::Conflict && changed.empty());
        CHECK(p.items.LoadWallet((uint64_t)kChar, dbw) == pt::TwStatus::Ok && dbw.points == 400);
        // a fresh gold buy (2001, 120 gold): receipt written, gold from the legacy value only, DB gold column stays 0
        PlayerView vw = v; vw.x = 40; vw.y = 40;
        const uint64_t ctx2 = OpenShop(p.svc, sid, vw, 1001, 2);
        CHECK(ctx2 != 0);
        out.clear(); changed.clear();
        b = Enc<tw::BuyBody>(tw::Buy{ 102, 1001, ctx2, 2001, 1, TownItemRules::Currency::Gold });
        p.svc.Buy(sid, vw, port, gold, b.data(), b.size(), out, changed);
        CHECK(Result(out).code == tw::ResultCode::Ok && gold == 880 && changed.size() == 1);
        const int sold = changed.empty() ? 0 : changed[0];
        CHECK(p.items.LoadWallet((uint64_t)kChar, dbw) == pt::TwStatus::Ok && dbw.gold == 0 && dbw.points == 400);
        CHECK(ReceiptCount(p.db) == 3);
        // sell it with a crash after commit, then retry after a restart below
        p.crash->crash = true;
        out.clear(); changed.clear();
        const auto sb = Enc<tw::SellBody>(tw::Sell{ 200, 1001, ctx2, (uint8_t)sold, p.svc.SlotUid(sid, (size_t)sold), 1,
                                                    TownItemRules::Currency::Gold });
        p.svc.Sell(sid, vw, port, gold, sb.data(), sb.size(), out, changed);
        CHECK(Result(out).code != tw::ResultCode::Ok && gold == 880 && inv[sold].itemId == 2001);
        CHECK(ReceiptCount(p.db) == 4);
    }

    // ---- process 3: sell retry replays (no second credit, item untouched by the replay) ----
    {
        Proc p(path, npcs, cat);
        CHECK(p.ok);
        PlayerView vw = v; vw.x = 40; vw.y = 40;
        p.svc.Open(sid, vw, gold, port);
        const uint64_t ctx = OpenShop(p.svc, sid, vw, 1001, 1);
        int slot = -1;
        for (int i = 0; i < 50; ++i) if (inv[i].itemId == 2001) slot = i;
        OutFrames out; std::vector<int> changed;
        const auto sb = Enc<tw::SellBody>(tw::Sell{ 200, 1001, ctx, (uint8_t)slot, p.svc.SlotUid(sid, (size_t)slot), 1,
                                                    TownItemRules::Currency::Gold });
        p.svc.Sell(sid, vw, port, gold, sb.data(), sb.size(), out, changed);
        CHECK(Result(out).code == tw::ResultCode::Ok && gold == 880 && changed.empty());
        CHECK(p.svc.Stats().receiptReplays == 1 && ReceiptCount(p.db) == 4);
        // detached store: Buy refused Unavailable (fail closed), nothing written
        p.items.Detach();
        out.clear();
        const auto b = Enc<tw::BuyBody>(tw::Buy{ 300, 1001, ctx, 2001, 1, TownItemRules::Currency::Gold });
        p.svc.Buy(sid, vw, port, gold, b.data(), b.size(), out, changed);
        CHECK(Result(out).code == tw::ResultCode::Unavailable && gold == 880);
    }

    for (const char* sfx : { "", "-wal", "-shm", "-journal" }) std::remove((path + sfx).c_str());
    std::printf("town_wallet_store_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
