// Lane outbox (2026-12-31, risk R-64): town Buy / Sell delivery outbox on a real SQLite file (owner: Claude).
// Usage: town_outbox_tests <scratch dir>
// Proves, with the real CharacterRepo::Save (transaction B) and TownItemStore::ApplyOp (transaction A):
//   - crash after A, before B: the restart replay delivers the item and the gold delta exactly once;
//   - a crash DURING the replay (snapshot never durable) replays again onto the same row: still exactly once;
//   - a second (and third) restart delivers nothing again; the normal path (A, then B with marks) leaves no pending row;
//   - the marks commit atomically with the snapshot: an unknown op id rolls the whole snapshot back;
//   - Sell replay credits gold and removes the item; a Sell whose item never became durable is Void (no gold);
//   - planner bounds: gold shortfall -> 0, overflow capped, no room -> Blocked (row kept), strict codec;
//   - schema v2 -> v3 upgrade (data kept, user_version untouched), failed upgrade rolls back to v2, marker/table mismatch
//     -> Corrupt.
// Mutant (WILL_FAIL): OUTBOX_MUTANT_DOUBLE_DELIVER (ListUndeliveredOutbox ignores the delivered flag).
#include "TownOutbox.h"
#include "TownItemStore.h"
#include "Persistence.h"
#include "sqlite3.h"

#include <array>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

namespace pt = mmo::persistence::town;
namespace ob = mmo::town::outbox;
namespace ps = mmo::persist;
using mmo::town::SlotValue;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

constexpr std::size_t kSlots = 20;
class Inv final : public mmo::town::InventoryPort {
public:
    std::array<SlotValue, kSlots> v{};
    std::size_t SlotCount() const override { return kSlots; }
    SlotValue Get(std::size_t i) const override { return v[i]; }
    void Set(std::size_t i, SlotValue x) override { v[i] = x; }
};

static bool Same(const Inv& a, const Inv& b)
{
    for (std::size_t i = 0; i < kSlots; ++i)
        if (a.v[i].itemId != b.v[i].itemId || a.v[i].quantity != b.v[i].quantity) return false;
    return true;
}

static std::filesystem::path g_dir;
static std::string Fresh(const char* name)
{
    const auto p = (g_dir / name).string();
    for (const char* s : { "", "-wal", "-shm" }) std::filesystem::remove(p + s);
    return p;
}
static long long RawInt(sqlite3* h, const char* sql)
{
    sqlite3_stmt* st = nullptr;
    long long v = -1;
    if (sqlite3_prepare_v2(h, sql, -1, &st, nullptr) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    return v;
}

// ---- record <-> inventory ----
static Inv InvOf(const ps::CharacterRecord& r)
{
    Inv i;
    for (const auto& s : r.inventory) i.v[(std::size_t)s.slot] = { (uint32_t)s.itemId, (uint32_t)s.count };
    return i;
}
static void Store(ps::CharacterRecord& r, const Inv& i)
{
    r.inventory.clear();
    for (std::size_t k = 0; k < kSlots; ++k)
        if (i.v[k].itemId) r.inventory.push_back({ (int32_t)k, (int32_t)i.v[k].itemId, (int32_t)i.v[k].quantity });
}

// One process lifetime: main DB + town store on the same file (store borrows the handle).
struct Proc {
    std::unique_ptr<ps::Database> db;
    pt::TownItemStore town;
    bool Open(const std::string& path)
    {
        auto d = ps::Database::Open(path);
        if (!d) return false;
        db = std::move(d.value());
        return town.Attach(db->Handle()) == pt::TwStatus::Ok;
    }
    ps::CharacterRecord Load(int64_t id)
    {
        ps::CharacterRepo cr(*db);
        auto r = cr.Load(id);
        return r ? r.value() : ps::CharacterRecord{};
    }
    // Transaction A of a Buy / Sell: points + receipt + undelivered outbox row. Returns the op id.
    bool CommitA(int64_t ch, const std::string& opId, uint16_t kind, int64_t pointsDelta, const Inv& before,
                 const Inv& after, int64_t goldDelta)
    {
        pt::OpRequest q;
        q.opId = opId;
        q.characterId = (uint64_t)ch;
        q.kind = kind;
        q.pointsDelta = pointsDelta;
        q.payload = "fp|slot=0";
        q.nowMs = 1000;
        q.outbox = true;
        q.outboxGoldDelta = goldDelta;
        q.outboxDelivery = ob::Encode(ob::Diff(before, after));
        pt::OpResult r;
        bool replayed = false;
        return town.ApplyOp(q, r, replayed) == pt::TwStatus::Ok && !replayed;
    }
    // World entry with town ON: replay every undelivered row onto the loaded row. save=false models a crash before the
    // replay snapshot is durable. Returns the number of rows applied.
    int Enter(int64_t ch, bool save, ps::CharacterRecord* outRec = nullptr)
    {
        ps::CharacterRecord rec = Load(ch);
        std::vector<pt::OutboxEntry> rows;
        if (town.ListUndeliveredOutbox((uint64_t)ch, rows) != pt::TwStatus::Ok) return -1;
        Inv inv = InvOf(rec);
        uint32_t gold = (uint32_t)rec.gold;
        int applied = 0;
        for (const auto& row : rows) {
            const auto r = ob::Apply(inv, gold, row.goldDelta, row.delivery);
            if (r.outcome == ob::Outcome::Applied || r.outcome == ob::Outcome::Void) rec.townDeliveredOps.push_back(row.opId);
            if (r.outcome == ob::Outcome::Applied) ++applied;
        }
        Store(rec, inv);
        rec.gold = gold;
        if (save && !rec.townDeliveredOps.empty()) {
            ps::CharacterRepo cr(*db);
            if (!cr.Save(rec)) return -2;
        }
        if (outRec) *outRec = rec;
        return applied;
    }
    size_t Pending(int64_t ch)
    {
        std::vector<pt::OutboxEntry> rows;
        return town.ListUndeliveredOutbox((uint64_t)ch, rows) == pt::TwStatus::Ok ? rows.size() : 9999;
    }
};

static void TestPlanner()
{
    // codec: strict
    std::vector<ob::SlotChange> v;
    CHECK(ob::Decode("", kSlots, v) && v.empty());
    CHECK(ob::Decode("3:0:0:2001:1;", kSlots, v) && v.size() == 1 && v[0].slot == 3 && v[0].after.itemId == 2001);
    CHECK(!ob::Decode("3:0:0:2001:1", kSlots, v));          // missing terminator
    CHECK(!ob::Decode("20:0:0:2001:1;", kSlots, v));        // slot out of range
    CHECK(!ob::Decode("1:0:0:5:1;1:0:0:5:1;", kSlots, v));  // slot twice
    CHECK(!ob::Decode("1:0:0:0:0;", kSlots, v));            // no change
    CHECK(!ob::Decode("1:0:3:5:1;", kSlots, v));            // item 0 with qty
    CHECK(!ob::Decode("1:0:0:99999999999:1;", kSlots, v));  // > uint32
    CHECK(!ob::Decode("1:-1:0:5:1;", kSlots, v));
    // buy into an occupied slot -> first empty slot
    Inv i;
    i.v[0] = { 7, 1 };
    uint32_t gold = 100;
    auto r = ob::Apply(i, gold, -40, "0:0:0:2001:1;");
    CHECK(r.outcome == ob::Outcome::Applied && i.v[0].itemId == 7 && i.v[1].itemId == 2001 && gold == 60);
    // stack add to the same item
    r = ob::Apply(i, gold, -10, "1:2001:1:2001:3;");
    CHECK(r.outcome == ob::Outcome::Applied && i.v[1].quantity == 3 && gold == 50);
    // shortfall -> 0
    r = ob::Apply(i, gold, -80, "2:0:0:9:1;");
    CHECK(r.outcome == ob::Outcome::Applied && gold == 0 && r.goldShortfall == 30 && i.v[2].itemId == 9);
    // overflow capped
    uint32_t big = 0xFFFFFFF0u;
    r = ob::Apply(i, big, 0x20, "2:9:1:0:0;");
    CHECK(r.outcome == ob::Outcome::Applied && big == 0xFFFFFFFFu && r.goldOverflow == 0x11 && i.v[2].itemId == 0);
    // sell of an item not held -> Void, nothing changed
    Inv before = i;
    gold = 5;
    r = ob::Apply(i, gold, 50, "4:33:1:0:0;");
    CHECK(r.outcome == ob::Outcome::Void && gold == 5 && Same(i, before));
    // full inventory -> Blocked, nothing changed
    Inv full;
    for (auto& s : full.v) s = { 1, 1 };
    gold = 10;
    r = ob::Apply(full, gold, -5, "0:0:0:2001:1;");
    CHECK(r.outcome == ob::Outcome::Blocked && gold == 10 && full.v[0].itemId == 1);
    r = ob::Apply(full, gold, -5, "garbage");
    CHECK(r.outcome == ob::Outcome::Invalid && gold == 10);
}

static void TestCrashReplay()
{
    const std::string path = Fresh("outbox_crash.db");
    int64_t ch = 0;
    {
        Proc p;
        CHECK(p.Open(path));
        ps::AccountRepo ar(*p.db, 1000);
        auto acc = ar.Create("outboxer", "password1");
        CHECK(acc.ok());
        ps::CharacterRepo cr(*p.db);
        auto c = cr.Create(acc.value(), "Outboxer", 0);
        CHECK(c.ok());
        ch = c.value();
        auto rec = p.Load(ch);
        rec.gold = 500;
        rec.inventory.clear();  // known start state
        CHECK(cr.Save(rec).ok());
        CHECK(p.town.SaveWallet((uint64_t)ch, pt::Wallet{ 0, 1000 }) == pt::TwStatus::Ok);
        // Buy 2001 for 120 gold (+ a points buy 2201 for 300 points): A commits, then the process dies before B.
        Inv b0 = InvOf(rec), b1 = b0;
        b1.v[0] = { 2001, 1 };
        CHECK(p.CommitA(ch, "tw1:1:B:10", 0x7401, 0, b0, b1, -120));
        Inv b2 = b1;
        b2.v[1] = { 2201, 1 };
        CHECK(p.CommitA(ch, "tw1:1:B:11", 0x7401, -300, b1, b2, 0));
        CHECK(p.Pending(ch) == 2);
    }  // crash: no snapshot
    {
        Proc p;  // restart 1: the replay itself crashes before its snapshot is durable
        CHECK(p.Open(path));
        CHECK(p.Enter(ch, false) == 2);
        CHECK(p.Pending(ch) == 2);
        auto rec = p.Load(ch);
        CHECK(rec.gold == 500 && rec.inventory.empty());  // nothing durable yet
    }
    {
        Proc p;  // restart 2: replay + snapshot (marks in the same transaction)
        CHECK(p.Open(path));
        CHECK(p.Enter(ch, true) == 2);
        CHECK(p.Pending(ch) == 0);
        auto rec = p.Load(ch);
        CHECK(rec.gold == 380);
        CHECK(rec.inventory.size() == 2);
        Inv i = InvOf(rec);
        CHECK(i.v[0].itemId == 2001 && i.v[0].quantity == 1 && i.v[1].itemId == 2201 && i.v[1].quantity == 1);
        pt::Wallet w;
        CHECK(p.town.LoadWallet((uint64_t)ch, w) == pt::TwStatus::Ok && w.points == 700 && w.gold == 0);
        pt::OutboxEntry e;
        bool found = false;
        CHECK(p.town.LoadOutboxEntry("tw1:1:B:10", e, found) == pt::TwStatus::Ok && found && e.delivered && e.seq == 1 &&
              e.goldDelta == -120);
    }
    for (int round = 0; round < 2; ++round) {
        Proc p;  // restart 3, 4: nothing is delivered again
        CHECK(p.Open(path));
        CHECK(p.Enter(ch, true) == 0);
        auto rec = p.Load(ch);
        Inv i = InvOf(rec);
        CHECK(rec.gold == 380 && i.v[0].quantity == 1 && i.v[1].quantity == 1 && rec.inventory.size() == 2);
    }
    {
        Proc p;  // normal path: A then B carrying the mark -> no pending row
        CHECK(p.Open(path));
        auto rec = p.Load(ch);
        Inv b0 = InvOf(rec), b1 = b0;
        b1.v[2] = { 2002, 1 };
        CHECK(p.CommitA(ch, "tw1:1:B:12", 0x7401, 0, b0, b1, -80));
        CHECK(p.Pending(ch) == 1);
        Store(rec, b1);
        rec.gold -= 80;
        rec.townDeliveredOps = { "tw1:1:B:12" };
        ps::CharacterRepo cr(*p.db);
        CHECK(cr.Save(rec).ok());
        CHECK(p.Pending(ch) == 0);
        CHECK(p.Enter(ch, true) == 0);
        CHECK(p.Load(ch).gold == 300);
        // atomicity: an unknown mark rolls the whole snapshot back (gold unchanged)
        auto bad = p.Load(ch);
        bad.gold = 1;
        bad.townDeliveredOps = { "tw1:1:B:404" };
        CHECK(cr.Save(bad).error() == ps::Error::InvalidInput);
        CHECK(p.Load(ch).gold == 300);
        // MarkOutboxDelivered (own transaction): all-or-nothing
        CHECK(p.town.MarkOutboxDelivered((uint64_t)ch, { "tw1:1:B:12", "nope" }) == pt::TwStatus::NotFound);
    }
    {
        Proc p;  // Sell crash: A (sell 2001 for +60) then crash; restart credits once, removes the item
        CHECK(p.Open(path));
        auto rec = p.Load(ch);
        Inv s0 = InvOf(rec), s1 = s0;
        s1.v[0] = {};
        CHECK(p.CommitA(ch, "tw1:1:S:13", 0x7402, 0, s0, s1, 60));
        // and a sell of an item that was never durable (slot 9 held 77 only in memory)
        Inv g0 = s1, g1 = s1;
        g0.v[9] = { 77, 1 };
        CHECK(p.CommitA(ch, "tw1:1:S:14", 0x7402, 0, g0, g1, 15));
    }
    {
        Proc p;
        CHECK(p.Open(path));
        CHECK(p.Enter(ch, true) == 1);  // 13 applied, 14 void (both marked)
        CHECK(p.Pending(ch) == 0);
        auto rec = p.Load(ch);
        Inv i = InvOf(rec);
        CHECK(rec.gold == 360 && i.v[0].itemId == 0 && i.v[9].itemId == 0 && i.v[2].itemId == 2002);
    }
    {
        Proc p;
        CHECK(p.Open(path));
        CHECK(p.Enter(ch, true) == 0);
        CHECK(p.Load(ch).gold == 360);
        CHECK(RawInt(p.db->Handle(), "SELECT count(*) FROM town_outbox WHERE delivered = 0") == 0);
        CHECK(RawInt(p.db->Handle(), "SELECT count(*) FROM town_outbox") == 5);
        CHECK(RawInt(p.db->Handle(), "SELECT count(*) FROM town_op_receipts") == 5);
    }
}

static void TestUpgrade()
{
    // v2 -> v3: data kept, user_version untouched, idempotent
    const std::string p2 = Fresh("outbox_v2.db");
    sqlite3* h = nullptr;
    CHECK(sqlite3_open(p2.c_str(), &h) == SQLITE_OK);
    {
        pt::TownItemStore s;
        CHECK(s.Attach(h) == pt::TwStatus::Ok);
        CHECK(s.SaveWallet(4, pt::Wallet{ 0, 55 }) == pt::TwStatus::Ok);
    }
    CHECK(sqlite3_exec(h, "DROP TABLE town_outbox; UPDATE mmo_town_items_meta SET version = 2; PRAGMA user_version = 16;",
                       nullptr, nullptr, nullptr) == SQLITE_OK);
    {
        pt::TownItemStore s;
        CHECK(s.Attach(h) == pt::TwStatus::Ok);
        CHECK(s.SchemaVersion() == 3);
        pt::Wallet w;
        CHECK(s.LoadWallet(4, w) == pt::TwStatus::Ok && w.points == 55);
        CHECK(RawInt(h, "PRAGMA user_version") == 16);
        CHECK(RawInt(h, "SELECT count(*) FROM sqlite_master WHERE name = 'town_outbox'") == 1);
        pt::TownItemStore again;
        CHECK(again.Attach(h) == pt::TwStatus::Ok && again.SchemaVersion() == 3);
    }
    // failed upgrade: a foreign index already owns the name the v3 DDL creates after its CREATE TABLE -> rollback
    CHECK(sqlite3_exec(h, "DROP TABLE town_outbox; UPDATE mmo_town_items_meta SET version = 2;"
                          "CREATE INDEX town_outbox_pending ON town_wallets(points);",
                       nullptr, nullptr, nullptr) == SQLITE_OK);
    {
        pt::TownItemStore s;
        CHECK(s.Attach(h) == pt::TwStatus::Io);
        CHECK(!s.IsOpen());
        CHECK(RawInt(h, "SELECT version FROM mmo_town_items_meta WHERE k = 1") == 2);
        CHECK(RawInt(h, "SELECT count(*) FROM sqlite_master WHERE name = 'town_outbox'") == 0);  // CREATE TABLE undone
        CHECK(RawInt(h, "SELECT points FROM town_wallets WHERE character_id = 4") == 55);
        CHECK(sqlite3_get_autocommit(h) != 0);  // no transaction left open
    }
    CHECK(sqlite3_exec(h, "DROP INDEX town_outbox_pending;", nullptr, nullptr, nullptr) == SQLITE_OK);
    {
        pt::TownItemStore s;
        CHECK(s.Attach(h) == pt::TwStatus::Ok && s.SchemaVersion() == 3);  // retried upgrade succeeds
    }
    // marker / table mismatch
    CHECK(sqlite3_exec(h, "UPDATE mmo_town_items_meta SET version = 2;", nullptr, nullptr, nullptr) == SQLITE_OK);
    { pt::TownItemStore s; CHECK(s.Attach(h) == pt::TwStatus::Corrupt); }
    CHECK(sqlite3_exec(h, "UPDATE mmo_town_items_meta SET version = 3; DROP TABLE town_outbox;", nullptr, nullptr,
                       nullptr) == SQLITE_OK);
    { pt::TownItemStore s; CHECK(s.Attach(h) == pt::TwStatus::Corrupt); }
    CHECK(sqlite3_exec(h, "UPDATE mmo_town_items_meta SET version = 4;", nullptr, nullptr, nullptr) == SQLITE_OK);
    { pt::TownItemStore s; CHECK(s.Attach(h) == pt::TwStatus::SchemaTooNew); }
    sqlite3_close(h);
    // fresh -> v3 directly; an outbox row without its receipt is Corrupt
    const std::string p0 = Fresh("outbox_v0.db");
    CHECK(sqlite3_open(p0.c_str(), &h) == SQLITE_OK);
    { pt::TownItemStore s; CHECK(s.Attach(h) == pt::TwStatus::Ok && s.SchemaVersion() == 3); }
    CHECK(sqlite3_exec(h, "INSERT INTO town_outbox VALUES('x', 1, 1, 1, 0, '', 0, 0);", nullptr, nullptr, nullptr) == SQLITE_OK);
    { pt::TownItemStore s; CHECK(s.Attach(h) == pt::TwStatus::Corrupt); }
    sqlite3_close(h);
}

int main(int argc, char** argv)
{
    g_dir = argc > 1 ? std::filesystem::path(argv[1]) : std::filesystem::path("town_outbox_tests_db");
    std::error_code ec;
    std::filesystem::create_directories(g_dir, ec);
    TestPlanner();
    TestCrashReplay();
    TestUpgrade();
    std::filesystem::remove_all(g_dir, ec);
    std::printf("town_outbox_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
