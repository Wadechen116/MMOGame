// lane twpersist: TownItemStore tests. argv[1] = scratch dir (created; DB files removed first).
// Covers: round-trip of every table, legacy migration (slots 4/5 kept losslessly), idempotent op receipts, overflow,
// corrupt rows, schema too new, repeated attach is a no-op, main user_version untouched.
// Must-fail mutants: TWP_MUTANT_NO_RECEIPT, TWP_MUTANT_GUESS_SLOT4.
#include "TownItemStore.h"
#include "EquipLayout.h"

#include "sqlite3.h"

#include <cstdio>
#include <filesystem>
#include <limits>
#include <string>
#include <vector>

using namespace mmo::persistence::town;
namespace fs = std::filesystem;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)
#define EQ(a, b) CHECK((a) == (b))

static fs::path g_dir;
static std::string Fresh(const char* name) {
    fs::path p = g_dir / name;
    std::error_code ec;
    for (const char* suf : {"", "-wal", "-shm", "-journal"}) fs::remove(fs::path(p.string() + suf), ec);
    return p.string();
}
// Tests own raw handles (tests/ is outside the T-inv opener inventory); production borrows an OpenCapped handle.
static bool Raw(const std::string& path, const char* sql) {
    sqlite3* db = nullptr;
    bool ok = sqlite3_open(path.c_str(), &db) == SQLITE_OK &&
              sqlite3_exec(db, "PRAGMA ignore_check_constraints = ON;", nullptr, nullptr, nullptr) == SQLITE_OK &&
              sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
    if (!ok) std::printf("raw sql failed: %s\n", db ? sqlite3_errmsg(db) : "open");
    sqlite3_close(db);
    return ok;
}
static long long RawInt(const std::string& path, const char* sql) {
    sqlite3* db = nullptr; sqlite3_stmt* s = nullptr; long long v = -999;
    if (sqlite3_open(path.c_str(), &db) == SQLITE_OK && sqlite3_prepare_v2(db, sql, -1, &s, nullptr) == SQLITE_OK &&
        sqlite3_step(s) == SQLITE_ROW) v = sqlite3_column_int64(s, 0);
    sqlite3_finalize(s); sqlite3_close(db);
    return v;
}
static std::string Dump(const std::string& path) {  // full schema + row-count fingerprint
    sqlite3* db = nullptr; sqlite3_stmt* s = nullptr; std::string out;
    if (sqlite3_open(path.c_str(), &db) == SQLITE_OK &&
        sqlite3_prepare_v2(db, "SELECT name, ifnull(sql,'') FROM sqlite_master ORDER BY name", -1, &s, nullptr) == SQLITE_OK)
        while (sqlite3_step(s) == SQLITE_ROW) {
            out += reinterpret_cast<const char*>(sqlite3_column_text(s, 0));
            out += reinterpret_cast<const char*>(sqlite3_column_text(s, 1));
            out += "\n";
        }
    sqlite3_finalize(s); sqlite3_close(db);
    out += "uv=" + std::to_string(RawInt(path, "PRAGMA user_version"));
    out += " dv=" + std::to_string(RawInt(path, "PRAGMA data_version"));
    return out;
}
struct Store : TownItemStore {
    sqlite3* h = nullptr;
    TwStatus Open(const std::string& path) {
        Close();
        if (sqlite3_open_v2(path.c_str(), &h, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr) !=
            SQLITE_OK) { sqlite3_close_v2(h); h = nullptr; return TwStatus::Io; }
        sqlite3_busy_timeout(h, 5000);
        return Attach(h);
    }
    void Close() { Detach(); sqlite3_close_v2(h); h = nullptr; }
    ~Store() { Close(); }
};

static ItemInstance Inst(std::uint64_t uid, std::uint64_t ch, std::uint32_t item) {
    ItemInstance i;
    i.uid = uid; i.characterId = ch; i.itemId = item; i.category = 1; i.enhanceLevel = 7; i.broken = false;
    i.socketCount = 2; i.gems = {501, 0, 0, 0}; i.expiresAtMs = 0;
    return i;
}
static bool SameInst(const ItemInstance& a, const ItemInstance& b) {
    return a.uid == b.uid && a.characterId == b.characterId && a.itemId == b.itemId && a.category == b.category &&
           a.enhanceLevel == b.enhanceLevel && a.broken == b.broken && a.socketCount == b.socketCount && a.gems == b.gems &&
           a.expiresAtMs == b.expiresAtMs;
}

static void TestRoundTrip() {
    std::string p = Fresh("rt.db");
    CHECK(Raw(p, "PRAGMA user_version = 16; CREATE TABLE characters(id INTEGER PRIMARY KEY);"));
    Store s;
    EQ(s.Open(p), TwStatus::Ok);
    EQ(s.SchemaVersion(), kTownItemsSchemaVersion);
    // wallet incl. INT64_MAX
    Wallet w{std::numeric_limits<std::int64_t>::max(), 12345};
    EQ(s.SaveWallet(7, w), TwStatus::Ok);
    Wallet r;
    EQ(s.LoadWallet(7, r), TwStatus::Ok);
    EQ(r.gold, w.gold); EQ(r.points, 12345);
    EQ(s.LoadWallet(8, r), TwStatus::Ok); EQ(r.gold, 0); EQ(r.points, 0);
    EQ(s.SaveWallet(7, Wallet{-1, 0}), TwStatus::InvalidInput);
    // instances
    std::uint64_t uid = 0;
    EQ(s.AllocateUid(uid), TwStatus::Ok); EQ(uid, 1u);
    ItemInstance a = Inst(uid, 7, 1001);
    ItemInstance m = Inst(50, 7, 9001); m.category = 3; m.socketCount = 4; m.gems = {1, 2, 3, 4}; m.broken = true;
    m.enhanceLevel = 30; m.expiresAtMs = 1700000000000LL;
    EQ(s.SaveInstance(a), TwStatus::Ok);
    EQ(s.SaveInstance(m), TwStatus::Ok);
    EQ(s.AllocateUid(uid), TwStatus::Ok); EQ(uid, 51u);  // counter stays ahead of explicit uids
    ItemInstance bad = Inst(60, 7, 1); bad.socketCount = 1; bad.gems = {1, 2, 0, 0};
    EQ(s.SaveInstance(bad), TwStatus::InvalidInput);  // gem in an undrilled socket
    bad = Inst(60, 7, 1); bad.enhanceLevel = 31;
    EQ(s.SaveInstance(bad), TwStatus::InvalidInput);
    EQ(s.SaveInstance(Inst(50, 8, 9001)), TwStatus::Conflict);  // owner change refused
    std::vector<ItemInstance> list;
    EQ(s.LoadInstances(7, list), TwStatus::Ok);
    EQ(list.size(), 2u);
    if (list.size() == 2) { CHECK(SameInst(list[0], a)); CHECK(SameInst(list[1], m)); }
    // equipment (all 17 active slots)
    EquipArray eq{};
    for (int i = 0; i < kEquipActiveSlots; ++i) eq[i] = EquipEntry{static_cast<std::uint32_t>(100 + i), 0};
    eq[0] = EquipEntry{1001, a.uid};
    eq[16] = EquipEntry{9001, 50};
    EQ(s.SaveEquipment(7, eq), TwStatus::Ok);
    EquipArray back{};
    EQ(s.LoadEquipment(7, back), TwStatus::Ok);
    bool same = true;
    for (int i = 0; i < kEquipActiveSlots; ++i) same = same && back[i].itemId == eq[i].itemId && back[i].uid == eq[i].uid;
    CHECK(same);
    EquipArray wrong = eq; wrong[1] = EquipEntry{555, a.uid};
    EQ(s.SaveEquipment(7, wrong), TwStatus::Conflict);  // uid/item mismatch
    EquipArray other{}; other[0] = EquipEntry{1001, a.uid};
    EQ(s.SaveEquipment(8, other), TwStatus::Conflict);  // not the owner
    // mounts: rental extends from expiry, permanent wins
    OwnedMountRow mr;
    EQ(s.GrantMount(7, 3, 1000, 5000, mr), TwStatus::Ok); EQ(mr.expiresAtMs, 6000);
    EQ(s.GrantMount(7, 3, 1000, 5500, mr), TwStatus::Ok); EQ(mr.expiresAtMs, 7000);
    EQ(s.GrantMount(7, 4, 0, 5000, mr), TwStatus::Ok); EQ(mr.expiresAtMs, 0);
    EQ(s.GrantMount(7, 4, 1000, 5000, mr), TwStatus::Ok); EQ(mr.expiresAtMs, 0);
    EQ(s.GrantMount(7, 5, 10, std::numeric_limits<std::int64_t>::max() - 5, mr), TwStatus::Overflow);
    std::vector<OwnedMountRow> mounts;
    EQ(s.LoadMounts(7, mounts), TwStatus::Ok);
    EQ(mounts.size(), 2u);
    if (mounts.size() == 2) { EQ(mounts[0].mountId, 3u); EQ(mounts[0].expiresAtMs, 7000); EQ(mounts[1].expiresAtMs, 0); }
    // reopen -> identical
    s.Close();
    EQ(s.Open(p), TwStatus::Ok);
    EQ(s.LoadWallet(7, r), TwStatus::Ok); EQ(r.gold, std::numeric_limits<std::int64_t>::max());
    ItemInstance got; bool found = false;
    EQ(s.LoadInstance(50, got, found), TwStatus::Ok); CHECK(found && SameInst(got, m));
    EQ(s.LoadEquipment(7, back), TwStatus::Ok); EQ(back[16].uid, 50u);
    s.Close();
    EQ(RawInt(p, "PRAGMA user_version"), 16);  // main schema pin untouched
}

static void TestReceipts() {
    std::string p = Fresh("rc.db");
    Store s;
    EQ(s.Open(p), TwStatus::Ok);
    EQ(s.SaveWallet(9, Wallet{1000, 50}), TwStatus::Ok);
    EQ(s.SaveInstance(Inst(1, 9, 2001)), TwStatus::Ok);
    OpRequest q;
    q.opId = "c9-enh-0001"; q.characterId = 9; q.kind = 1; q.goldDelta = -300; q.pointsDelta = -10;
    ItemInstance up = Inst(1, 9, 2001); up.enhanceLevel = 8; q.upserts.push_back(up);
    q.mountGrants.push_back(OwnedMountRow{2, 0});
    q.resultCode = 0; q.payload = "level=8"; q.nowMs = 100;
    OpResult out; bool replayed = true;
    EQ(s.ApplyOp(q, out, replayed), TwStatus::Ok);
    CHECK(!replayed); EQ(out.walletAfter.gold, 700); EQ(out.walletAfter.points, 40);
    // replay (crash-after-commit retry) with a DIFFERENT roll: stored result wins, nothing charged
    OpRequest retry = q; retry.upserts[0].enhanceLevel = 0; retry.upserts[0].broken = true; retry.payload = "level=0";
    OpResult out2; bool rep2 = false;
    EQ(s.ApplyOp(retry, out2, rep2), TwStatus::Ok);
    CHECK(rep2); EQ(out2.payload, std::string("level=8")); EQ(out2.walletAfter.gold, 700);
    Wallet w; EQ(s.LoadWallet(9, w), TwStatus::Ok); EQ(w.gold, 700); EQ(w.points, 40);
    ItemInstance got; bool found = false;
    EQ(s.LoadInstance(1, got, found), TwStatus::Ok); EQ(got.enhanceLevel, 8); CHECK(!got.broken);
    OpResult look; bool lf = false;
    EQ(s.LookupReceipt("c9-enh-0001", 9, 1, look, lf), TwStatus::Ok); CHECK(lf); EQ(look.payload, std::string("level=8"));
    EQ(s.LookupReceipt("c9-enh-0001", 10, 1, look, lf), TwStatus::Conflict);
    OpRequest other = q; other.characterId = 10; other.upserts.clear();
    EQ(s.ApplyOp(other, out2, rep2), TwStatus::Conflict);
    // atomicity: insufficient funds -> nothing applied, no receipt
    OpRequest poor; poor.opId = "c9-buy-2"; poor.characterId = 9; poor.kind = 2; poor.goldDelta = -701;
    poor.mountGrants.push_back(OwnedMountRow{77, 0});
    EQ(s.ApplyOp(poor, out2, rep2), TwStatus::InsufficientFunds);
    EQ(s.LookupReceipt("c9-buy-2", 9, 2, look, lf), TwStatus::Ok); CHECK(!lf);
    std::vector<OwnedMountRow> ms; EQ(s.LoadMounts(9, ms), TwStatus::Ok); EQ(ms.size(), 1u);
    // break-destroy: delete requires unequipped
    EquipArray eq{}; eq[0] = EquipEntry{2001, 1};
    EQ(s.SaveEquipment(9, eq), TwStatus::Ok);
    OpRequest brk; brk.opId = "c9-enh-3"; brk.characterId = 9; brk.kind = 1; brk.deletes.push_back(1);
    EQ(s.ApplyOp(brk, out2, rep2), TwStatus::Conflict);
    EQ(s.SaveEquipment(9, EquipArray{}), TwStatus::Ok);
    EQ(s.ApplyOp(brk, out2, rep2), TwStatus::Ok);
    EQ(s.LoadInstance(1, got, found), TwStatus::Ok); CHECK(!found);
    EQ(s.ApplyOp(brk, out2, rep2), TwStatus::Ok); CHECK(rep2);  // replay of a destroy is not NotFound
    // overflow refused
    OpRequest rich; rich.opId = "c9-gm-4"; rich.characterId = 9; rich.kind = 3;
    rich.goldDelta = std::numeric_limits<std::int64_t>::max();
    EQ(s.ApplyOp(rich, out2, rep2), TwStatus::Overflow);
    rich.goldDelta = std::numeric_limits<std::int64_t>::min();
    EQ(s.ApplyOp(rich, out2, rep2), TwStatus::InvalidInput);
    EQ(s.LoadWallet(9, w), TwStatus::Ok); EQ(w.gold, 700);
    OpRequest badId = q; badId.opId = std::string(65, 'x');
    EQ(s.ApplyOp(badId, out2, rep2), TwStatus::InvalidInput);
    badId.opId.clear();
    EQ(s.ApplyOp(badId, out2, rep2), TwStatus::InvalidInput);
    // receipts survive reopen
    s.Close();
    EQ(s.Open(p), TwStatus::Ok);
    EQ(s.ApplyOp(retry, out2, rep2), TwStatus::Ok); CHECK(rep2);
    EQ(s.LoadWallet(9, w), TwStatus::Ok); EQ(w.gold, 700); EQ(w.points, 40);
}

static void TestLegacyMigration() {
    // Cross-check the persistence slot table with the item layer's mapping.
    for (int l = 0; l < 4; ++l) EQ(LegacySlotToActive(l), mmo::items::LegacySlotToNew(l));
    EQ(LegacySlotToActive(4), -1);
    EQ(LegacySlotToActive(5), -1);
    std::string p = Fresh("legacy.db");
    CHECK(Raw(p, "PRAGMA user_version = 16;"
                 "CREATE TABLE equipment(character_id INTEGER NOT NULL, equip_slot INTEGER NOT NULL CHECK (equip_slot >= 0),"
                 " item_id INTEGER NOT NULL CHECK (item_id > 0), PRIMARY KEY (character_id, equip_slot));"
                 "INSERT INTO equipment VALUES (3,0,11),(3,1,12),(3,2,13),(3,3,14),(3,4,15),(3,5,16),(4,0,99);"));
    Store s;
    EQ(s.Open(p), TwStatus::Ok);
    EQ(s.MigrateLegacyEquipment(3, 777), TwStatus::Ok);
    EquipArray eq{};
    EQ(s.LoadEquipment(3, eq), TwStatus::Ok);
    EQ(eq[(int)mmo::items::EquipSlotId::MainHand].itemId, 11u);
    EQ(eq[(int)mmo::items::EquipSlotId::Chest].itemId, 12u);
    EQ(eq[(int)mmo::items::EquipSlotId::Head].itemId, 13u);
    EQ(eq[(int)mmo::items::EquipSlotId::OffHand].itemId, 14u);
    EQ(eq[(int)mmo::items::EquipSlotId::Hands].itemId, 0u);  // slot 4 is never guessed
    EQ(eq[(int)mmo::items::EquipSlotId::Legs].itemId, 0u);   // slot 5 is never guessed
    std::vector<LegacyOverflowRow> ovf;
    EQ(s.LoadLegacyOverflow(3, ovf), TwStatus::Ok);
    EQ(ovf.size(), 2u);
    if (ovf.size() == 2) {
        EQ(ovf[0].legacySlot, 4); EQ(ovf[0].itemId, 15u); EQ(ovf[0].migratedMs, 777);
        EQ(ovf[1].legacySlot, 5); EQ(ovf[1].itemId, 16u);
    }
    // lossless: every legacy row is in exactly one place, legacy table untouched
    EQ(RawInt(p, "SELECT count(*) FROM equipment WHERE character_id = 3"), 6);
    EQ(RawInt(p, "SELECT (SELECT count(*) FROM town_equipment WHERE character_id = 3) +"
                 " (SELECT count(*) FROM town_legacy_equip_overflow WHERE character_id = 3)"), 6);
    std::string before = Dump(p);
    EQ(s.MigrateLegacyEquipment(3, 888), TwStatus::AlreadyMigrated);
    EQ(Dump(p), before);
    // existing new-model data is never overwritten
    EquipArray pre{}; pre[0] = EquipEntry{5, 0};
    EQ(s.SaveEquipment(4, pre), TwStatus::Ok);
    EQ(s.MigrateLegacyEquipment(4, 1), TwStatus::Conflict);
    EQ(s.LoadEquipment(4, eq), TwStatus::Ok); EQ(eq[0].itemId, 5u);
    // no legacy table / no rows: marks migrated with nothing written
    EQ(s.MigrateLegacyEquipment(5, 1), TwStatus::Ok);
    EQ(s.MigrateLegacyEquipment(5, 1), TwStatus::AlreadyMigrated);
    s.Close();
    EQ(RawInt(p, "PRAGMA user_version"), 16);
}

static void TestSchemaAndCorruption() {
    // schema too new
    std::string p = Fresh("new.db");
    { Store s; EQ(s.Open(p), TwStatus::Ok); }
    CHECK(Raw(p, "UPDATE mmo_town_items_meta SET version = 4"));  // v3 is current since lane outbox
    { Store s; EQ(s.Open(p), TwStatus::SchemaTooNew); CHECK(!s.IsOpen()); }
    // repeated opens make no change
    std::string q = Fresh("repeat.db");
    CHECK(Raw(q, "PRAGMA user_version = 16;"));
    { Store s; EQ(s.Open(q), TwStatus::Ok); EQ(s.SaveWallet(1, Wallet{5, 6}), TwStatus::Ok); }
    std::string d1 = Dump(q);
    long long chg = RawInt(q, "SELECT count(*) FROM town_wallets");
    for (int i = 0; i < 3; ++i) { Store s; EQ(s.Open(q), TwStatus::Ok); EQ(s.SchemaVersion(), kTownItemsSchemaVersion); }
    EQ(Dump(q), d1);
    EQ(RawInt(q, "SELECT count(*) FROM town_wallets"), chg);
    EQ(RawInt(q, "PRAGMA user_version"), 16);
    // foreign table squatting on our names without a marker -> Corrupt
    std::string sq = Fresh("squat.db");
    CHECK(Raw(sq, "CREATE TABLE town_wallets(x);"));
    { Store s; EQ(s.Open(sq), TwStatus::Corrupt); }
    // marker with a missing table -> Corrupt
    std::string mt = Fresh("missing.db");
    { Store s; EQ(s.Open(mt), TwStatus::Ok); }
    CHECK(Raw(mt, "DROP TABLE town_mounts"));
    { Store s; EQ(s.Open(mt), TwStatus::Corrupt); }
    // corrupt rows (inserted with CHECKs disabled) are refused on attach
    const char* corrupt[] = {
        "INSERT INTO town_wallets VALUES (1, -5, 0)",
        "INSERT INTO town_wallets VALUES (1, 'x', 0)",
        "INSERT INTO town_item_instances VALUES (1, 1, 1, 0, 31, 0, 0, 0,0,0,0, 0)",
        "INSERT INTO town_item_instances VALUES (1, 1, 1, 0, 0, 0, 1, 0,9,0,0, 0)",
        "INSERT INTO town_item_instances VALUES (1, 1, 1, 9, 0, 0, 0, 0,0,0,0, 0)",
        "INSERT INTO town_equipment VALUES (1, 17, 5, 0)",
        "INSERT INTO town_equipment VALUES (1, 0, 5, 999)",
        "INSERT INTO town_mounts VALUES (1, 3, -1)",
        "INSERT INTO town_legacy_equip_overflow VALUES (1, 4, 0, 0)",
        "INSERT INTO town_op_receipts VALUES ('a', 1, 1, 0, -1, 0, '', 0)",
        "UPDATE town_uid_counter SET next_uid = 1; INSERT INTO town_item_instances VALUES (5,1,1,0,0,0,0,0,0,0,0,0)",
        "DELETE FROM town_uid_counter",
    };
    int idx = 0;
    for (const char* sql : corrupt) {
        std::string c = Fresh("corrupt.db");
        { Store s; EQ(s.Open(c), TwStatus::Ok); }
        CHECK(Raw(c, sql));
        Store s;
        TwStatus st = s.Open(c);
        if (st != TwStatus::Corrupt) std::printf("corrupt case %d -> %s\n", idx, TwStatusText(st));
        EQ(st, TwStatus::Corrupt);
        CHECK(!s.IsOpen());
        ++idx;
    }
    // null handle
    TownItemStore t;
    EQ(t.Attach(nullptr), TwStatus::InvalidInput);
    Wallet w;
    EQ(t.LoadWallet(1, w), TwStatus::NotOpen);
}

int main(int argc, char** argv) {
    g_dir = argc > 1 ? fs::path(argv[1]) : fs::temp_directory_path() / "town_item_store_tests";
    std::error_code ec;
    fs::create_directories(g_dir, ec);
    TestRoundTrip();
    TestReceipts();
    TestLegacyMigration();
    TestSchemaAndCorruption();
    std::printf("town_item_store_tests: %d passed, %d failed\n", g_pass, g_fail);
    fs::remove_all(g_dir, ec);
    return g_fail == 0 ? 0 : 1;
}
