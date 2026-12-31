// Town item model persistence (owner: Claude). Lane twpersist 2026-12-30. See TownItemStore.h.
// Test-only mutants (never set in production): TWP_MUTANT_NO_RECEIPT (ApplyOp neither checks nor writes receipts, so a
// replay charges again), OUTBOX_MUTANT_DOUBLE_DELIVER (ListUndeliveredOutbox ignores the delivered flag, so a delivered
// Buy / Sell is replayed again on every world entry), TWP_MUTANT_GUESS_SLOT4 (legacy slot 4 is guessed as Hands instead of kept in overflow).
#include "TownItemStore.h"
#include "TownOutboxMark.h"

#include "sqlite3.h"

#include <algorithm>
#include <limits>

namespace mmo::persistence::town {
namespace {

constexpr const char* kSchemaDdl =
    "CREATE TABLE mmo_town_items_meta("
    " k INTEGER PRIMARY KEY CHECK (k = 1),"
    " version INTEGER NOT NULL CHECK (typeof(version) = 'integer' AND version >= 1));"
    "CREATE TABLE town_wallets("
    " character_id INTEGER PRIMARY KEY CHECK (typeof(character_id) = 'integer' AND character_id >= 1),"
    " gold INTEGER NOT NULL CHECK (typeof(gold) = 'integer' AND gold >= 0),"
    " points INTEGER NOT NULL CHECK (typeof(points) = 'integer' AND points >= 0));"
    "CREATE TABLE town_uid_counter("
    " k INTEGER PRIMARY KEY CHECK (k = 1),"
    " next_uid INTEGER NOT NULL CHECK (typeof(next_uid) = 'integer' AND next_uid >= 1));"
    "INSERT INTO town_uid_counter(k, next_uid) VALUES (1, 1);"
    "CREATE TABLE town_item_instances("
    " uid INTEGER PRIMARY KEY CHECK (typeof(uid) = 'integer' AND uid >= 1),"
    " character_id INTEGER NOT NULL CHECK (typeof(character_id) = 'integer' AND character_id >= 1),"
    " item_id INTEGER NOT NULL CHECK (typeof(item_id) = 'integer' AND item_id BETWEEN 1 AND 4294967295),"
    " category INTEGER NOT NULL CHECK (typeof(category) = 'integer' AND category BETWEEN 0 AND 3),"
    " enhance_level INTEGER NOT NULL CHECK (typeof(enhance_level) = 'integer' AND enhance_level BETWEEN 0 AND 30),"
    " broken INTEGER NOT NULL CHECK (broken IN (0, 1)),"
    " socket_count INTEGER NOT NULL CHECK (typeof(socket_count) = 'integer' AND socket_count BETWEEN 0 AND 4),"
    " gem0 INTEGER NOT NULL CHECK (typeof(gem0) = 'integer' AND gem0 BETWEEN 0 AND 4294967295 AND (socket_count > 0 OR gem0 = 0)),"
    " gem1 INTEGER NOT NULL CHECK (typeof(gem1) = 'integer' AND gem1 BETWEEN 0 AND 4294967295 AND (socket_count > 1 OR gem1 = 0)),"
    " gem2 INTEGER NOT NULL CHECK (typeof(gem2) = 'integer' AND gem2 BETWEEN 0 AND 4294967295 AND (socket_count > 2 OR gem2 = 0)),"
    " gem3 INTEGER NOT NULL CHECK (typeof(gem3) = 'integer' AND gem3 BETWEEN 0 AND 4294967295 AND (socket_count > 3 OR gem3 = 0)),"
    " expires_at_ms INTEGER NOT NULL CHECK (typeof(expires_at_ms) = 'integer' AND expires_at_ms >= 0));"
    "CREATE INDEX town_item_instances_owner ON town_item_instances(character_id);"
    "CREATE TABLE town_equipment("
    " character_id INTEGER NOT NULL CHECK (typeof(character_id) = 'integer' AND character_id >= 1),"
    " slot INTEGER NOT NULL CHECK (typeof(slot) = 'integer' AND slot BETWEEN 0 AND 19),"
    " item_id INTEGER NOT NULL CHECK (typeof(item_id) = 'integer' AND item_id BETWEEN 1 AND 4294967295),"
    " uid INTEGER NOT NULL CHECK (typeof(uid) = 'integer' AND uid >= 0),"
    " PRIMARY KEY (character_id, slot)) WITHOUT ROWID;"
    "CREATE UNIQUE INDEX town_equipment_uid ON town_equipment(uid) WHERE uid > 0;"
    "CREATE TABLE town_mounts("
    " character_id INTEGER NOT NULL CHECK (typeof(character_id) = 'integer' AND character_id >= 1),"
    " mount_id INTEGER NOT NULL CHECK (typeof(mount_id) = 'integer' AND mount_id BETWEEN 1 AND 4294967295),"
    " expires_at_ms INTEGER NOT NULL CHECK (typeof(expires_at_ms) = 'integer' AND expires_at_ms >= 0),"
    " PRIMARY KEY (character_id, mount_id)) WITHOUT ROWID;"
    "CREATE TABLE town_legacy_migrated("
    " character_id INTEGER PRIMARY KEY CHECK (typeof(character_id) = 'integer' AND character_id >= 1),"
    " migrated_ms INTEGER NOT NULL CHECK (typeof(migrated_ms) = 'integer' AND migrated_ms >= 0));"
    "CREATE TABLE town_legacy_equip_overflow("
    " character_id INTEGER NOT NULL CHECK (typeof(character_id) = 'integer' AND character_id >= 1),"
    " legacy_slot INTEGER NOT NULL CHECK (typeof(legacy_slot) = 'integer' AND legacy_slot >= 0),"
    " item_id INTEGER NOT NULL CHECK (typeof(item_id) = 'integer' AND item_id >= 1),"
    " migrated_ms INTEGER NOT NULL CHECK (typeof(migrated_ms) = 'integer' AND migrated_ms >= 0),"
    " PRIMARY KEY (character_id, legacy_slot)) WITHOUT ROWID;"
    "CREATE TABLE town_op_receipts("
    " op_id TEXT PRIMARY KEY CHECK (typeof(op_id) = 'text' AND length(op_id) BETWEEN 1 AND 64),"
    " character_id INTEGER NOT NULL CHECK (typeof(character_id) = 'integer' AND character_id >= 1),"
    " kind INTEGER NOT NULL CHECK (typeof(kind) = 'integer' AND kind BETWEEN 0 AND 65535),"
    " result_code INTEGER NOT NULL CHECK (typeof(result_code) = 'integer' AND result_code BETWEEN -2147483648 AND 2147483647),"
    " gold_after INTEGER NOT NULL CHECK (typeof(gold_after) = 'integer' AND gold_after >= 0),"
    " points_after INTEGER NOT NULL CHECK (typeof(points_after) = 'integer' AND points_after >= 0),"
    " payload TEXT NOT NULL CHECK (typeof(payload) = 'text' AND length(CAST(payload AS BLOB)) <= 1024),"
    " created_ms INTEGER NOT NULL CHECK (typeof(created_ms) = 'integer' AND created_ms >= 0)) WITHOUT ROWID;"
    "INSERT INTO mmo_town_items_meta(k, version) VALUES (1, 1);";

// v1 -> v2 (lane comp): pet ownership. Runs inside the same transaction as the version check.
constexpr const char* kV2Ddl =
    "CREATE TABLE town_pets("
    " uid INTEGER PRIMARY KEY CHECK (typeof(uid) = 'integer' AND uid >= 1),"
    " character_id INTEGER NOT NULL CHECK (typeof(character_id) = 'integer' AND character_id >= 1),"
    " catalog_id INTEGER NOT NULL CHECK (typeof(catalog_id) = 'integer' AND catalog_id BETWEEN 1 AND 4294967295),"
    " tenure INTEGER NOT NULL CHECK (typeof(tenure) = 'integer' AND tenure IN (0, 7, 30)),"
    " expires_at_ms INTEGER NOT NULL CHECK (typeof(expires_at_ms) = 'integer' AND expires_at_ms >= 0"
    "  AND ((tenure = 0) = (expires_at_ms = 0))),"
    " summoned INTEGER NOT NULL CHECK (summoned IN (0, 1)));"
    "CREATE INDEX town_pets_owner ON town_pets(character_id);"
    "CREATE UNIQUE INDEX town_pets_one_summoned ON town_pets(character_id) WHERE summoned = 1;"
    "UPDATE mmo_town_items_meta SET version = 2 WHERE k = 1;";

// v2 -> v3 (lane outbox, R-64): the delivery outbox. Runs inside the same transaction as the version check; a failure
// of any statement rolls the whole upgrade back (version stays 2, no table).
constexpr const char* kV3Ddl =
    "CREATE TABLE town_outbox("
    " op_id TEXT PRIMARY KEY CHECK (typeof(op_id) = 'text' AND length(op_id) BETWEEN 1 AND 64),"
    " character_id INTEGER NOT NULL CHECK (typeof(character_id) = 'integer' AND character_id >= 1),"
    " seq INTEGER NOT NULL UNIQUE CHECK (typeof(seq) = 'integer' AND seq >= 1),"
    " kind INTEGER NOT NULL CHECK (typeof(kind) = 'integer' AND kind BETWEEN 0 AND 65535),"
    " gold_delta INTEGER NOT NULL CHECK (typeof(gold_delta) = 'integer' AND gold_delta BETWEEN -4294967295 AND 4294967295),"
    " delivery TEXT NOT NULL CHECK (typeof(delivery) = 'text' AND length(CAST(delivery AS BLOB)) <= 1024),"
    " delivered INTEGER NOT NULL CHECK (delivered IN (0, 1)),"
    " created_ms INTEGER NOT NULL CHECK (typeof(created_ms) = 'integer' AND created_ms >= 0)) WITHOUT ROWID;"
    "CREATE INDEX town_outbox_pending ON town_outbox(character_id, delivered, seq);"
    "UPDATE mmo_town_items_meta SET version = 3 WHERE k = 1;";
constexpr std::int64_t kMaxOutboxGold = 4294967295LL;  // legacy gold is uint32: |delta| fits

const char* const kOwnTables[] = {"town_wallets", "town_uid_counter", "town_item_instances", "town_equipment",
                                  "town_mounts", "town_legacy_migrated", "town_legacy_equip_overflow",
                                  "town_op_receipts"};

struct Stmt {
    sqlite3_stmt* s = nullptr;
    int prep = SQLITE_ERROR;
    Stmt(sqlite3* db, const char* sql) { prep = sqlite3_prepare_v2(db, sql, -1, &s, nullptr); }
    ~Stmt() { sqlite3_finalize(s); }
    bool ok() const { return prep == SQLITE_OK && s; }
    Stmt(const Stmt&) = delete;
    Stmt& operator=(const Stmt&) = delete;
};

bool Exec(sqlite3* db, const char* sql) { return sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK; }

struct Txn {
    sqlite3* db;
    bool done = false;
    bool began;
    explicit Txn(sqlite3* d) : db(d) { began = Exec(db, "BEGIN IMMEDIATE"); }
    bool Commit() { done = true; return Exec(db, "COMMIT"); }
    ~Txn() { if (began && !done) Exec(db, "ROLLBACK"); }
};

bool TableExists(sqlite3* db, const char* name, bool& exists) {
    Stmt s(db, "SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name = ?1");
    if (!s.ok()) return false;
    sqlite3_bind_text(s.s, 1, name, -1, SQLITE_STATIC);
    if (sqlite3_step(s.s) != SQLITE_ROW) return false;
    exists = sqlite3_column_int64(s.s, 0) == 1;
    return true;
}

bool IntCol(sqlite3_stmt* s, int i, std::int64_t& v) {
    if (sqlite3_column_type(s, i) != SQLITE_INTEGER) return false;
    v = sqlite3_column_int64(s, i);
    return true;
}

constexpr std::uint64_t kMaxId = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
bool ValidChar(std::uint64_t c) { return c >= 1 && c <= kMaxId; }
void B(sqlite3_stmt* s, int i, std::int64_t v) { sqlite3_bind_int64(s, i, v); }
void BU(sqlite3_stmt* s, int i, std::uint64_t v) { sqlite3_bind_int64(s, i, static_cast<sqlite3_int64>(v)); }

// ---- instances
constexpr const char* kInstCols =
    "uid, character_id, item_id, category, enhance_level, broken, socket_count, gem0, gem1, gem2, gem3, expires_at_ms";
bool ReadInstance(sqlite3_stmt* s, ItemInstance& r) {
    std::int64_t v[12];
    for (int i = 0; i < 12; ++i)
        if (!IntCol(s, i, v[i])) return false;
    if (v[0] < 1 || v[1] < 1 || v[2] < 1 || v[2] > 0xFFFFFFFFLL || v[3] < 0 || v[3] >= kForgeCategoryCount || v[4] < 0 ||
        v[4] > kMaxEnhanceLevel || (v[5] != 0 && v[5] != 1) || v[6] < 0 || v[6] > kMaxSockets || v[11] < 0)
        return false;
    ItemInstance t;
    t.uid = static_cast<std::uint64_t>(v[0]);
    t.characterId = static_cast<std::uint64_t>(v[1]);
    t.itemId = static_cast<std::uint32_t>(v[2]);
    t.category = static_cast<std::uint8_t>(v[3]);
    t.enhanceLevel = static_cast<std::uint8_t>(v[4]);
    t.broken = v[5] == 1;
    t.socketCount = static_cast<std::uint8_t>(v[6]);
    for (int g = 0; g < kMaxSockets; ++g) {
        if (v[7 + g] < 0 || v[7 + g] > 0xFFFFFFFFLL) return false;
        t.gems[g] = static_cast<std::uint32_t>(v[7 + g]);
    }
    t.expiresAtMs = v[11];
    if (!ValidInstance(t)) return false;
    r = t;
    return true;
}

TwStatus ReadInstanceByUid(sqlite3* db, std::uint64_t uid, ItemInstance& out, bool& found) {
    found = false;
    std::string sql = std::string("SELECT ") + kInstCols + " FROM town_item_instances WHERE uid = ?1";
    Stmt s(db, sql.c_str());
    if (!s.ok()) return TwStatus::Io;
    BU(s.s, 1, uid);
    int rc = sqlite3_step(s.s);
    if (rc == SQLITE_DONE) return TwStatus::Ok;
    if (rc != SQLITE_ROW) return TwStatus::Io;
    if (!ReadInstance(s.s, out)) return TwStatus::Corrupt;
    found = true;
    return TwStatus::Ok;
}

TwStatus WriteInstance(sqlite3* db, const ItemInstance& i) {
    ItemInstance cur;
    bool found = false;
    TwStatus st = ReadInstanceByUid(db, i.uid, cur, found);
    if (st != TwStatus::Ok) return st;
    if (found && cur.characterId != i.characterId) return TwStatus::Conflict;  // ownership moves are not upserts
    std::string sql = std::string("INSERT OR REPLACE INTO town_item_instances(") + kInstCols +
                      ") VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12)";
    Stmt s(db, sql.c_str());
    if (!s.ok()) return TwStatus::Io;
    BU(s.s, 1, i.uid); BU(s.s, 2, i.characterId); B(s.s, 3, i.itemId); B(s.s, 4, i.category); B(s.s, 5, i.enhanceLevel);
    B(s.s, 6, i.broken ? 1 : 0); B(s.s, 7, i.socketCount);
    for (int g = 0; g < kMaxSockets; ++g) B(s.s, 8 + g, i.gems[g]);
    B(s.s, 12, i.expiresAtMs);
    if (sqlite3_step(s.s) != SQLITE_DONE) return TwStatus::Io;
    // Keep the uid counter ahead of every stored uid so AllocateUid never reuses one.
    Stmt c(db, "UPDATE town_uid_counter SET next_uid = ?1 WHERE k = 1 AND next_uid <= ?2");
    if (!c.ok()) return TwStatus::Io;
    if (i.uid >= kMaxId) return TwStatus::Overflow;
    BU(c.s, 1, i.uid + 1); BU(c.s, 2, i.uid);
    return sqlite3_step(c.s) == SQLITE_DONE ? TwStatus::Ok : TwStatus::Io;
}

// ---- wallet
TwStatus ReadWallet(sqlite3* db, std::uint64_t c, Wallet& out) {
    Stmt s(db, "SELECT gold, points FROM town_wallets WHERE character_id = ?1");
    if (!s.ok()) return TwStatus::Io;
    BU(s.s, 1, c);
    int rc = sqlite3_step(s.s);
    if (rc == SQLITE_DONE) { out = Wallet{}; return TwStatus::Ok; }
    if (rc != SQLITE_ROW) return TwStatus::Io;
    std::int64_t g = 0, p = 0;
    if (!IntCol(s.s, 0, g) || !IntCol(s.s, 1, p) || g < 0 || p < 0) return TwStatus::Corrupt;
    out.gold = g;
    out.points = p;
    return TwStatus::Ok;
}

TwStatus WriteWallet(sqlite3* db, std::uint64_t c, const Wallet& w) {
    Stmt s(db, "INSERT INTO town_wallets(character_id, gold, points) VALUES (?1, ?2, ?3) ON CONFLICT(character_id)"
               " DO UPDATE SET gold = excluded.gold, points = excluded.points");
    if (!s.ok()) return TwStatus::Io;
    BU(s.s, 1, c); B(s.s, 2, w.gold); B(s.s, 3, w.points);
    return sqlite3_step(s.s) == SQLITE_DONE ? TwStatus::Ok : TwStatus::Io;
}

// Applies a signed delta to a 0..INT64_MAX balance without wrapping.
TwStatus AddBalance(std::int64_t cur, std::int64_t delta, std::int64_t& out) {
    if (delta == std::numeric_limits<std::int64_t>::min()) return TwStatus::InvalidInput;
    if (delta < 0 && cur < -delta) return TwStatus::InsufficientFunds;
    if (delta > 0 && cur > kMaxBalance - delta) return TwStatus::Overflow;
    out = cur + delta;
    return TwStatus::Ok;
}

// ---- mounts
TwStatus ReadMount(sqlite3* db, std::uint64_t c, std::uint32_t m, OwnedMountRow& out, bool& found) {
    found = false;
    Stmt s(db, "SELECT mount_id, expires_at_ms FROM town_mounts WHERE character_id = ?1 AND mount_id = ?2");
    if (!s.ok()) return TwStatus::Io;
    BU(s.s, 1, c); B(s.s, 2, m);
    int rc = sqlite3_step(s.s);
    if (rc == SQLITE_DONE) return TwStatus::Ok;
    if (rc != SQLITE_ROW) return TwStatus::Io;
    std::int64_t id = 0, e = 0;
    if (!IntCol(s.s, 0, id) || !IntCol(s.s, 1, e) || id < 1 || id > 0xFFFFFFFFLL || e < 0) return TwStatus::Corrupt;
    out.mountId = static_cast<std::uint32_t>(id);
    out.expiresAtMs = e;
    found = true;
    return TwStatus::Ok;
}

// Merge: permanent (0) wins, otherwise the later expiry.
TwStatus MergeMount(sqlite3* db, std::uint64_t c, const OwnedMountRow& g, OwnedMountRow& out) {
    OwnedMountRow cur;
    bool found = false;
    TwStatus st = ReadMount(db, c, g.mountId, cur, found);
    if (st != TwStatus::Ok) return st;
    OwnedMountRow next = g;
    if (found && (cur.expiresAtMs == 0 || g.expiresAtMs == 0)) next.expiresAtMs = 0;
    else if (found) next.expiresAtMs = std::max(cur.expiresAtMs, g.expiresAtMs);
    Stmt s(db, "INSERT OR REPLACE INTO town_mounts(character_id, mount_id, expires_at_ms) VALUES (?1, ?2, ?3)");
    if (!s.ok()) return TwStatus::Io;
    BU(s.s, 1, c); B(s.s, 2, next.mountId); B(s.s, 3, next.expiresAtMs);
    if (sqlite3_step(s.s) != SQLITE_DONE) return TwStatus::Io;
    out = next;
    return TwStatus::Ok;
}

// ---- pets (v2)
bool ReadPet(sqlite3_stmt* s, OwnedPetRow& r) {
    std::int64_t v[5];
    for (int i = 0; i < 5; ++i)
        if (!IntCol(s, i, v[i])) return false;
    if (v[0] < 1 || v[1] < 1 || v[1] > 0xFFFFFFFFLL || (v[2] != 0 && v[2] != 7 && v[2] != 30) || v[3] < 0 ||
        (v[4] != 0 && v[4] != 1))
        return false;
    r.uid = static_cast<std::uint64_t>(v[0]);
    r.catalogId = static_cast<std::uint32_t>(v[1]);
    r.tenureDays = static_cast<std::uint8_t>(v[2]);
    r.expiresAtMs = v[3];
    r.summoned = v[4] == 1;
    return ValidPetRow(r);
}

// Insert or update one pet. The uid must already be allocated (behind the counter); an owner change is a Conflict.
TwStatus UpsertPet(sqlite3* db, std::uint64_t c, const OwnedPetRow& p) {
    Stmt cnt(db, "SELECT next_uid FROM town_uid_counter WHERE k = 1");
    if (!cnt.ok() || sqlite3_step(cnt.s) != SQLITE_ROW) return TwStatus::Io;
    if (static_cast<std::uint64_t>(sqlite3_column_int64(cnt.s, 0)) <= p.uid) return TwStatus::InvalidInput;
    Stmt own(db, "SELECT character_id FROM town_pets WHERE uid = ?1");
    if (!own.ok()) return TwStatus::Io;
    BU(own.s, 1, p.uid);
    int rc = sqlite3_step(own.s);
    if (rc == SQLITE_ROW) {
        if (static_cast<std::uint64_t>(sqlite3_column_int64(own.s, 0)) != c) return TwStatus::Conflict;
        Stmt u(db, "UPDATE town_pets SET catalog_id = ?2, tenure = ?3, expires_at_ms = ?4 WHERE uid = ?1");
        if (!u.ok()) return TwStatus::Io;
        BU(u.s, 1, p.uid); B(u.s, 2, p.catalogId); B(u.s, 3, p.tenureDays); B(u.s, 4, p.expiresAtMs);
        return sqlite3_step(u.s) == SQLITE_DONE ? TwStatus::Ok : TwStatus::Io;
    }
    if (rc != SQLITE_DONE) return TwStatus::Io;
    Stmt i(db, "INSERT INTO town_pets(uid, character_id, catalog_id, tenure, expires_at_ms, summoned)"
               " VALUES (?1, ?2, ?3, ?4, ?5, 0)");
    if (!i.ok()) return TwStatus::Io;
    BU(i.s, 1, p.uid); BU(i.s, 2, c); B(i.s, 3, p.catalogId); B(i.s, 4, p.tenureDays); B(i.s, 5, p.expiresAtMs);
    return sqlite3_step(i.s) == SQLITE_DONE ? TwStatus::Ok : TwStatus::Io;
}

// ---- receipts
TwStatus ReadReceipt(sqlite3* db, const std::string& opId, std::uint64_t& ch, std::int64_t& kind, OpResult& out,
                     bool& found) {
    found = false;
    Stmt s(db, "SELECT character_id, kind, result_code, gold_after, points_after, payload FROM town_op_receipts"
               " WHERE op_id = ?1");
    if (!s.ok()) return TwStatus::Io;
    sqlite3_bind_text(s.s, 1, opId.data(), static_cast<int>(opId.size()), SQLITE_TRANSIENT);
    int rc = sqlite3_step(s.s);
    if (rc == SQLITE_DONE) return TwStatus::Ok;
    if (rc != SQLITE_ROW) return TwStatus::Io;
    std::int64_t c = 0, k = 0, code = 0, g = 0, p = 0;
    if (!IntCol(s.s, 0, c) || !IntCol(s.s, 1, k) || !IntCol(s.s, 2, code) || !IntCol(s.s, 3, g) || !IntCol(s.s, 4, p) ||
        sqlite3_column_type(s.s, 5) != SQLITE_TEXT || c < 1 || k < 0 || k > 65535 ||
        code < std::numeric_limits<std::int32_t>::min() || code > std::numeric_limits<std::int32_t>::max() || g < 0 ||
        p < 0)
        return TwStatus::Corrupt;
    const unsigned char* txt = sqlite3_column_text(s.s, 5);
    int n = sqlite3_column_bytes(s.s, 5);
    if (n < 0 || static_cast<std::size_t>(n) > kMaxPayloadLen) return TwStatus::Corrupt;
    ch = static_cast<std::uint64_t>(c);
    kind = k;
    out.code = static_cast<std::int32_t>(code);
    out.walletAfter = Wallet{g, p};
    out.payload.assign(txt ? reinterpret_cast<const char*>(txt) : "", static_cast<std::size_t>(n));
    found = true;
    return TwStatus::Ok;
}

bool ValidOpId(const std::string& id) { return !id.empty() && id.size() <= kMaxOpIdLen; }

TwStatus CountBad(sqlite3* db, const char* sql) {
    Stmt s(db, sql);
    if (!s.ok()) return TwStatus::Io;
    if (sqlite3_step(s.s) != SQLITE_ROW) return TwStatus::Io;
    return sqlite3_column_int64(s.s, 0) == 0 ? TwStatus::Ok : TwStatus::Corrupt;
}

}  // namespace

const char* TwStatusText(TwStatus s) {
    switch (s) {
    case TwStatus::Ok: return "Ok";
    case TwStatus::NotOpen: return "NotOpen";
    case TwStatus::Io: return "Io";
    case TwStatus::Corrupt: return "Corrupt";
    case TwStatus::SchemaTooNew: return "SchemaTooNew";
    case TwStatus::InvalidInput: return "InvalidInput";
    case TwStatus::Overflow: return "Overflow";
    case TwStatus::InsufficientFunds: return "InsufficientFunds";
    case TwStatus::NotFound: return "NotFound";
    case TwStatus::Conflict: return "Conflict";
    case TwStatus::AlreadyMigrated: return "AlreadyMigrated";
    case TwStatus::TooManyRows: return "TooManyRows";
    }
    return "?";
}

int LegacySlotToActive(int legacySlot) {
    switch (legacySlot) {
    case 0: return 0;  // Weapon -> MainHand
    case 1: return 3;  // Armor  -> Chest
    case 2: return 2;  // Helmet -> Head
    case 3: return 1;  // Shield -> OffHand
#ifdef TWP_MUTANT_GUESS_SLOT4
    case 4: return 4;  // mutant: guesses Hands
#endif
    default: return -1;  // 4/5: unknown meaning, never guessed
    }
}

bool ValidInstance(const ItemInstance& i) {
    if (i.uid < 1 || i.uid > kMaxId || !ValidChar(i.characterId) || i.itemId < 1 || i.category >= kForgeCategoryCount ||
        i.enhanceLevel > kMaxEnhanceLevel || i.socketCount > kMaxSockets || i.expiresAtMs < 0)
        return false;
    for (int g = i.socketCount; g < kMaxSockets; ++g)
        if (i.gems[g] != 0) return false;
    return true;
}

bool ValidPetRow(const OwnedPetRow& p) {
    if (p.uid < 1 || p.uid > kMaxId || p.catalogId < 1 || p.expiresAtMs < 0) return false;
    if (p.tenureDays != 0 && p.tenureDays != 7 && p.tenureDays != 30) return false;
    return (p.tenureDays == 0) == (p.expiresAtMs == 0);
}

TwStatus TownItemStore::Attach(sqlite3* borrowed) {
    Detach();
    if (!borrowed) return TwStatus::InvalidInput;
    db_ = borrowed;
    TwStatus st = Upgrade_();
    if (st == TwStatus::Ok) st = VerifyAll_();
    if (st != TwStatus::Ok) Detach();
    return st;
}

int TownItemStore::SchemaVersion(TwStatus* st) const {
    auto set = [&](TwStatus s) { if (st) *st = s; };
    if (!db_) { set(TwStatus::NotOpen); return -1; }
    bool has = false;
    if (!TableExists(db_, "mmo_town_items_meta", has)) { set(TwStatus::Io); return -1; }
    if (!has) { set(TwStatus::Ok); return 0; }
    Stmt s(db_, "SELECT version, (SELECT count(*) FROM mmo_town_items_meta) FROM mmo_town_items_meta WHERE k = 1");
    if (!s.ok()) { set(TwStatus::Io); return -1; }
    std::int64_t v = 0, n = 0;
    if (sqlite3_step(s.s) != SQLITE_ROW || !IntCol(s.s, 0, v) || !IntCol(s.s, 1, n) || n != 1 || v < 1) {
        set(TwStatus::Corrupt);
        return -1;
    }
    if (v > kTownItemsSchemaVersion) { set(TwStatus::SchemaTooNew); return static_cast<int>(v > 1000 ? 1000 : v); }
    set(TwStatus::Ok);
    return static_cast<int>(v);
}

TwStatus TownItemStore::Upgrade_() {
    Txn t(db_);
    if (!t.began) return TwStatus::Io;
    TwStatus st = TwStatus::Ok;
    int v = SchemaVersion(&st);
    if (st != TwStatus::Ok) return st;
    int present = 0;
    for (const char* name : kOwnTables) {
        bool e = false;
        if (!TableExists(db_, name, e)) return TwStatus::Io;
        present += e ? 1 : 0;
    }
    constexpr int kAll = static_cast<int>(sizeof(kOwnTables) / sizeof(kOwnTables[0]));
    bool pets = false, outbox = false;
    if (!TableExists(db_, "town_pets", pets)) return TwStatus::Io;
    if (!TableExists(db_, "town_outbox", outbox)) return TwStatus::Io;
    if (v == 0 && (present != 0 || pets || outbox)) return TwStatus::Corrupt;  // tables without our marker are not ours
    if (v >= 1 && present != kAll) return TwStatus::Corrupt;         // marker must agree with its tables
    if (v == 1 && pets) return TwStatus::Corrupt;                    // v2 table under a v1 marker
    if (v >= 2 && !pets) return TwStatus::Corrupt;
    if (v <= 2 && outbox) return TwStatus::Corrupt;                  // v3 table under an older marker
    if (v == 3 && !outbox) return TwStatus::Corrupt;
    if (v == kTownItemsSchemaVersion) return TwStatus::Ok;            // idempotent: no write
    if (v == 0 && !Exec(db_, kSchemaDdl)) return TwStatus::Io;        // v0 -> v1
    if (v <= 1 && !Exec(db_, kV2Ddl)) return TwStatus::Io;           // v1 -> v2
    if (!Exec(db_, kV3Ddl)) return TwStatus::Io;                      // v2 -> v3 (any failure: Txn rolls back)
    return t.Commit() ? TwStatus::Ok : TwStatus::Io;
}

TwStatus TownItemStore::VerifyAll_() const {
    // uid counter: exactly one row, ahead of every stored uid.
    TwStatus st = CountBad(db_, "SELECT (SELECT count(*) FROM town_uid_counter) != 1 OR EXISTS (SELECT 1 FROM"
                                " town_uid_counter c, town_item_instances i WHERE i.uid >= c.next_uid)");
    if (st != TwStatus::Ok) return st;
    {
        Stmt s(db_, "SELECT character_id, gold, points FROM town_wallets");
        if (!s.ok()) return TwStatus::Io;
        for (;;) {
            int rc = sqlite3_step(s.s);
            if (rc == SQLITE_DONE) break;
            if (rc != SQLITE_ROW) return TwStatus::Io;
            std::int64_t c = 0, g = 0, p = 0;
            if (!IntCol(s.s, 0, c) || !IntCol(s.s, 1, g) || !IntCol(s.s, 2, p) || c < 1 || g < 0 || p < 0)
                return TwStatus::Corrupt;
        }
    }
    {
        std::string sql = std::string("SELECT ") + kInstCols + " FROM town_item_instances";
        Stmt s(db_, sql.c_str());
        if (!s.ok()) return TwStatus::Io;
        for (;;) {
            int rc = sqlite3_step(s.s);
            if (rc == SQLITE_DONE) break;
            if (rc != SQLITE_ROW) return TwStatus::Io;
            ItemInstance i;
            if (!ReadInstance(s.s, i)) return TwStatus::Corrupt;
        }
    }
    // Equipment: active slots only; a uid must exist, be owned by the same character and carry the same item id.
    st = CountBad(db_, "SELECT count(*) FROM town_equipment e WHERE typeof(e.character_id) != 'integer'"
                       " OR e.character_id < 1 OR typeof(e.slot) != 'integer' OR e.slot NOT BETWEEN 0 AND 16"
                       " OR typeof(e.item_id) != 'integer' OR e.item_id < 1 OR typeof(e.uid) != 'integer' OR e.uid < 0"
                       " OR (e.uid > 0 AND NOT EXISTS (SELECT 1 FROM town_item_instances i WHERE i.uid = e.uid"
                       "  AND i.character_id = e.character_id AND i.item_id = e.item_id))");
    if (st != TwStatus::Ok) return st;
    st = CountBad(db_, "SELECT count(*) FROM town_mounts WHERE typeof(character_id) != 'integer' OR character_id < 1"
                       " OR typeof(mount_id) != 'integer' OR mount_id < 1 OR typeof(expires_at_ms) != 'integer'"
                       " OR expires_at_ms < 0");
    if (st != TwStatus::Ok) return st;
    st = CountBad(db_, "SELECT count(*) FROM town_legacy_equip_overflow WHERE typeof(legacy_slot) != 'integer'"
                       " OR legacy_slot < 0 OR typeof(item_id) != 'integer' OR item_id < 1"
                       " OR typeof(migrated_ms) != 'integer' OR migrated_ms < 0");
    if (st != TwStatus::Ok) return st;
    st = CountBad(db_, "SELECT count(*) FROM town_legacy_migrated WHERE typeof(migrated_ms) != 'integer'"
                       " OR migrated_ms < 0");
    if (st != TwStatus::Ok) return st;
    // v2 pets: field shapes, permanent <=> expiry 0, uid behind the shared counter, at most one summoned per owner.
    st = CountBad(db_, "SELECT count(*) FROM town_pets p WHERE typeof(p.uid) != 'integer' OR p.uid < 1"
                       " OR typeof(p.character_id) != 'integer' OR p.character_id < 1 OR typeof(p.catalog_id) != 'integer'"
                       " OR p.catalog_id NOT BETWEEN 1 AND 4294967295 OR typeof(p.tenure) != 'integer'"
                       " OR p.tenure NOT IN (0, 7, 30) OR typeof(p.expires_at_ms) != 'integer' OR p.expires_at_ms < 0"
                       " OR ((p.tenure = 0) != (p.expires_at_ms = 0)) OR p.summoned NOT IN (0, 1)"
                       " OR p.uid >= (SELECT next_uid FROM town_uid_counter WHERE k = 1)"
                       " OR (p.summoned = 1 AND (SELECT count(*) FROM town_pets q WHERE q.character_id = p.character_id"
                       "  AND q.summoned = 1) > 1)");
    if (st != TwStatus::Ok) return st;
    // v3 outbox: field shapes, and every row belongs to a receipt of the same character and kind.
    st = CountBad(db_, "SELECT count(*) FROM town_outbox o WHERE typeof(o.op_id) != 'text' OR length(o.op_id) NOT"
                       " BETWEEN 1 AND 64 OR typeof(o.character_id) != 'integer' OR o.character_id < 1"
                       " OR typeof(o.seq) != 'integer' OR o.seq < 1 OR typeof(o.kind) != 'integer'"
                       " OR o.kind NOT BETWEEN 0 AND 65535 OR typeof(o.gold_delta) != 'integer'"
                       " OR o.gold_delta NOT BETWEEN -4294967295 AND 4294967295 OR typeof(o.delivery) != 'text'"
                       " OR length(CAST(o.delivery AS BLOB)) > 1024 OR o.delivered NOT IN (0, 1)"
                       " OR typeof(o.created_ms) != 'integer' OR o.created_ms < 0"
                       " OR NOT EXISTS (SELECT 1 FROM town_op_receipts r WHERE r.op_id = o.op_id"
                       "  AND r.character_id = o.character_id AND r.kind = o.kind)");
    if (st != TwStatus::Ok) return st;
    return CountBad(db_, "SELECT count(*) FROM town_op_receipts WHERE typeof(op_id) != 'text' OR length(op_id) NOT"
                         " BETWEEN 1 AND 64 OR typeof(character_id) != 'integer' OR character_id < 1"
                         " OR typeof(kind) != 'integer' OR kind NOT BETWEEN 0 AND 65535"
                         " OR typeof(result_code) != 'integer' OR typeof(gold_after) != 'integer' OR gold_after < 0"
                         " OR typeof(points_after) != 'integer' OR points_after < 0 OR typeof(payload) != 'text'"
                         " OR length(CAST(payload AS BLOB)) > 1024 OR typeof(created_ms) != 'integer' OR created_ms < 0");
}

// ---------------------------------------------------------------- wallet
TwStatus TownItemStore::LoadWallet(std::uint64_t c, Wallet& out) const {
    if (!db_) return TwStatus::NotOpen;
    if (!ValidChar(c)) return TwStatus::InvalidInput;
    return ReadWallet(db_, c, out);
}

TwStatus TownItemStore::SaveWallet(std::uint64_t c, const Wallet& w) {
    if (!db_) return TwStatus::NotOpen;
    if (!ValidChar(c) || w.gold < 0 || w.points < 0) return TwStatus::InvalidInput;
    return WriteWallet(db_, c, w);  // single statement: atomic on its own
}

// ---------------------------------------------------------------- instances
TwStatus TownItemStore::LoadInstance(std::uint64_t uid, ItemInstance& out, bool& found) const {
    found = false;
    if (!db_) return TwStatus::NotOpen;
    if (uid < 1 || uid > kMaxId) return TwStatus::InvalidInput;
    return ReadInstanceByUid(db_, uid, out, found);
}

TwStatus TownItemStore::LoadInstances(std::uint64_t c, std::vector<ItemInstance>& out) const {
    out.clear();
    if (!db_) return TwStatus::NotOpen;
    if (!ValidChar(c)) return TwStatus::InvalidInput;
    std::string sql = std::string("SELECT ") + kInstCols +
                      " FROM town_item_instances WHERE character_id = ?1 ORDER BY uid LIMIT ?2";
    Stmt s(db_, sql.c_str());
    if (!s.ok()) return TwStatus::Io;
    BU(s.s, 1, c);
    B(s.s, 2, static_cast<std::int64_t>(kMaxRowsPerCharacter) + 1);
    std::vector<ItemInstance> rows;
    for (;;) {
        int rc = sqlite3_step(s.s);
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_ROW) return TwStatus::Io;
        if (rows.size() >= kMaxRowsPerCharacter) return TwStatus::TooManyRows;
        ItemInstance i;
        if (!ReadInstance(s.s, i)) return TwStatus::Corrupt;
        rows.push_back(i);
    }
    out.swap(rows);
    return TwStatus::Ok;
}

TwStatus TownItemStore::SaveInstance(const ItemInstance& i) {
    if (!db_) return TwStatus::NotOpen;
    if (!ValidInstance(i)) return TwStatus::InvalidInput;
    Txn t(db_);
    if (!t.began) return TwStatus::Io;
    TwStatus st = WriteInstance(db_, i);
    if (st != TwStatus::Ok) return st;
    return t.Commit() ? TwStatus::Ok : TwStatus::Io;
}

TwStatus TownItemStore::AllocateUid(std::uint64_t& uid) {
    if (!db_) return TwStatus::NotOpen;
    Txn t(db_);
    if (!t.began) return TwStatus::Io;
    Stmt s(db_, "SELECT next_uid FROM town_uid_counter WHERE k = 1");
    if (!s.ok()) return TwStatus::Io;
    if (sqlite3_step(s.s) != SQLITE_ROW) return TwStatus::Corrupt;
    std::int64_t next = 0;
    if (!IntCol(s.s, 0, next) || next < 1) return TwStatus::Corrupt;
    if (next == std::numeric_limits<std::int64_t>::max()) return TwStatus::Overflow;  // never wraps
    Stmt u(db_, "UPDATE town_uid_counter SET next_uid = ?1 WHERE k = 1");
    if (!u.ok()) return TwStatus::Io;
    B(u.s, 1, next + 1);
    if (sqlite3_step(u.s) != SQLITE_DONE) return TwStatus::Io;
    if (!t.Commit()) return TwStatus::Io;
    uid = static_cast<std::uint64_t>(next);
    return TwStatus::Ok;
}

// ---------------------------------------------------------------- equipment
TwStatus TownItemStore::LoadEquipment(std::uint64_t c, EquipArray& out) const {
    if (!db_) return TwStatus::NotOpen;
    if (!ValidChar(c)) return TwStatus::InvalidInput;
    Stmt s(db_, "SELECT slot, item_id, uid FROM town_equipment WHERE character_id = ?1 ORDER BY slot");
    if (!s.ok()) return TwStatus::Io;
    BU(s.s, 1, c);
    EquipArray eq{};
    for (int guard = 0; guard <= kEquipStorageSlots; ++guard) {
        int rc = sqlite3_step(s.s);
        if (rc == SQLITE_DONE) { out = eq; return TwStatus::Ok; }
        if (rc != SQLITE_ROW) return TwStatus::Io;
        std::int64_t slot = 0, item = 0, uid = 0;
        if (!IntCol(s.s, 0, slot) || !IntCol(s.s, 1, item) || !IntCol(s.s, 2, uid) || slot < 0 ||
            slot >= kEquipActiveSlots || item < 1 || item > 0xFFFFFFFFLL || uid < 0)
            return TwStatus::Corrupt;
        eq[static_cast<std::size_t>(slot)] = EquipEntry{static_cast<std::uint32_t>(item), static_cast<std::uint64_t>(uid)};
    }
    return TwStatus::Corrupt;  // more rows than storage slots
}

TwStatus TownItemStore::SaveEquipment(std::uint64_t c, const EquipArray& eq) {
    if (!db_) return TwStatus::NotOpen;
    if (!ValidChar(c)) return TwStatus::InvalidInput;
    for (const auto& e : eq)
        if ((e.itemId == 0 && e.uid != 0) || e.uid > kMaxId) return TwStatus::InvalidInput;
    Txn t(db_);
    if (!t.began) return TwStatus::Io;
    for (const auto& e : eq) {
        if (e.uid == 0) continue;
        ItemInstance inst;
        bool found = false;
        TwStatus st = ReadInstanceByUid(db_, e.uid, inst, found);
        if (st != TwStatus::Ok) return st;
        if (!found) return TwStatus::NotFound;
        if (inst.characterId != c || inst.itemId != e.itemId) return TwStatus::Conflict;
    }
    Stmt d(db_, "DELETE FROM town_equipment WHERE character_id = ?1");
    if (!d.ok()) return TwStatus::Io;
    BU(d.s, 1, c);
    if (sqlite3_step(d.s) != SQLITE_DONE) return TwStatus::Io;
    Stmt ins(db_, "INSERT INTO town_equipment(character_id, slot, item_id, uid) VALUES (?1, ?2, ?3, ?4)");
    if (!ins.ok()) return TwStatus::Io;
    for (int slot = 0; slot < kEquipActiveSlots; ++slot) {
        const EquipEntry& e = eq[static_cast<std::size_t>(slot)];
        if (e.itemId == 0) continue;
        sqlite3_reset(ins.s);
        BU(ins.s, 1, c); B(ins.s, 2, slot); B(ins.s, 3, e.itemId); BU(ins.s, 4, e.uid);
        int rc = sqlite3_step(ins.s);
        if (rc == SQLITE_CONSTRAINT) return TwStatus::Conflict;  // the same uid equipped twice (any character)
        if (rc != SQLITE_DONE) return TwStatus::Io;
    }
    return t.Commit() ? TwStatus::Ok : TwStatus::Io;
}

// ---------------------------------------------------------------- mounts
TwStatus TownItemStore::LoadMounts(std::uint64_t c, std::vector<OwnedMountRow>& out) const {
    out.clear();
    if (!db_) return TwStatus::NotOpen;
    if (!ValidChar(c)) return TwStatus::InvalidInput;
    Stmt s(db_, "SELECT mount_id, expires_at_ms FROM town_mounts WHERE character_id = ?1 ORDER BY mount_id LIMIT ?2");
    if (!s.ok()) return TwStatus::Io;
    BU(s.s, 1, c);
    B(s.s, 2, static_cast<std::int64_t>(kMaxRowsPerCharacter) + 1);
    std::vector<OwnedMountRow> rows;
    for (;;) {
        int rc = sqlite3_step(s.s);
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_ROW) return TwStatus::Io;
        if (rows.size() >= kMaxRowsPerCharacter) return TwStatus::TooManyRows;
        std::int64_t id = 0, e = 0;
        if (!IntCol(s.s, 0, id) || !IntCol(s.s, 1, e) || id < 1 || id > 0xFFFFFFFFLL || e < 0) return TwStatus::Corrupt;
        rows.push_back(OwnedMountRow{static_cast<std::uint32_t>(id), e});
    }
    out.swap(rows);
    return TwStatus::Ok;
}

TwStatus TownItemStore::GrantMount(std::uint64_t c, std::uint32_t mountId, std::int64_t durationMs, std::int64_t nowMs,
                                   OwnedMountRow& out) {
    if (!db_) return TwStatus::NotOpen;
    if (!ValidChar(c) || mountId == 0 || durationMs < 0 || nowMs < 0) return TwStatus::InvalidInput;
    Txn t(db_);
    if (!t.began) return TwStatus::Io;
    OwnedMountRow cur;
    bool found = false;
    TwStatus st = ReadMount(db_, c, mountId, cur, found);
    if (st != TwStatus::Ok) return st;
    OwnedMountRow g{mountId, 0};
    if (durationMs > 0) {
        std::int64_t base = (found && cur.expiresAtMs > nowMs) ? cur.expiresAtMs : nowMs;
        if (base > std::numeric_limits<std::int64_t>::max() - durationMs) return TwStatus::Overflow;
        g.expiresAtMs = base + durationMs;
    }
    if ((st = MergeMount(db_, c, g, out)) != TwStatus::Ok) return st;
    return t.Commit() ? TwStatus::Ok : TwStatus::Io;
}

// ---------------------------------------------------------------- legacy migration
TwStatus TownItemStore::MigrateLegacyEquipment(std::uint64_t c, std::int64_t nowMs) {
    if (!db_) return TwStatus::NotOpen;
    if (!ValidChar(c) || nowMs < 0) return TwStatus::InvalidInput;
    Txn t(db_);
    if (!t.began) return TwStatus::Io;
    {
        Stmt s(db_, "SELECT count(*) FROM town_legacy_migrated WHERE character_id = ?1");
        if (!s.ok()) return TwStatus::Io;
        BU(s.s, 1, c);
        if (sqlite3_step(s.s) != SQLITE_ROW) return TwStatus::Io;
        if (sqlite3_column_int64(s.s, 0) != 0) return TwStatus::AlreadyMigrated;
    }
    bool hasLegacy = false;
    if (!TableExists(db_, "equipment", hasLegacy)) return TwStatus::Io;
    struct Row { std::int64_t slot, item; };
    std::vector<Row> rows;
    if (hasLegacy) {
        Stmt s(db_, "SELECT equip_slot, item_id FROM equipment WHERE character_id = ?1 ORDER BY equip_slot LIMIT 65");
        if (!s.ok()) return TwStatus::Io;
        BU(s.s, 1, c);
        for (;;) {
            int rc = sqlite3_step(s.s);
            if (rc == SQLITE_DONE) break;
            if (rc != SQLITE_ROW) return TwStatus::Io;
            if (rows.size() >= 64) return TwStatus::TooManyRows;
            Row r{0, 0};
            if (!IntCol(s.s, 0, r.slot) || !IntCol(s.s, 1, r.item) || r.slot < 0 || r.item < 1 || r.item > 0xFFFFFFFFLL)
                return TwStatus::Corrupt;
            rows.push_back(r);
        }
    }
    Stmt occ(db_, "SELECT count(*) FROM town_equipment WHERE character_id = ?1 AND slot = ?2");
    Stmt ins(db_, "INSERT INTO town_equipment(character_id, slot, item_id, uid) VALUES (?1, ?2, ?3, 0)");
    Stmt ovf(db_, "INSERT INTO town_legacy_equip_overflow(character_id, legacy_slot, item_id, migrated_ms)"
                  " VALUES (?1, ?2, ?3, ?4)");
    if (!occ.ok() || !ins.ok() || !ovf.ok()) return TwStatus::Io;
    for (const Row& r : rows) {
        int target = r.slot < kLegacyEquipSlots ? LegacySlotToActive(static_cast<int>(r.slot)) : -1;
        if (target >= 0) {
            sqlite3_reset(occ.s);
            BU(occ.s, 1, c); B(occ.s, 2, target);
            if (sqlite3_step(occ.s) != SQLITE_ROW) return TwStatus::Io;
            if (sqlite3_column_int64(occ.s, 0) != 0) return TwStatus::Conflict;  // never overwrite new-model data
            sqlite3_reset(ins.s);
            BU(ins.s, 1, c); B(ins.s, 2, target); B(ins.s, 3, r.item);
            if (sqlite3_step(ins.s) != SQLITE_DONE) return TwStatus::Io;
        } else {
            sqlite3_reset(ovf.s);
            BU(ovf.s, 1, c); B(ovf.s, 2, r.slot); B(ovf.s, 3, r.item); B(ovf.s, 4, nowMs);
            if (sqlite3_step(ovf.s) != SQLITE_DONE) return TwStatus::Io;
        }
    }
    Stmt m(db_, "INSERT INTO town_legacy_migrated(character_id, migrated_ms) VALUES (?1, ?2)");
    if (!m.ok()) return TwStatus::Io;
    BU(m.s, 1, c); B(m.s, 2, nowMs);
    if (sqlite3_step(m.s) != SQLITE_DONE) return TwStatus::Io;
    return t.Commit() ? TwStatus::Ok : TwStatus::Io;
}

TwStatus TownItemStore::LoadLegacyOverflow(std::uint64_t c, std::vector<LegacyOverflowRow>& out) const {
    out.clear();
    if (!db_) return TwStatus::NotOpen;
    if (!ValidChar(c)) return TwStatus::InvalidInput;
    Stmt s(db_, "SELECT legacy_slot, item_id, migrated_ms FROM town_legacy_equip_overflow WHERE character_id = ?1"
                " ORDER BY legacy_slot LIMIT 65");
    if (!s.ok()) return TwStatus::Io;
    BU(s.s, 1, c);
    std::vector<LegacyOverflowRow> rows;
    for (;;) {
        int rc = sqlite3_step(s.s);
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_ROW) return TwStatus::Io;
        if (rows.size() >= 64) return TwStatus::TooManyRows;
        std::int64_t slot = 0, item = 0, ms = 0;
        if (!IntCol(s.s, 0, slot) || !IntCol(s.s, 1, item) || !IntCol(s.s, 2, ms) || slot < 0 || slot > 0x7FFFFFFF ||
            item < 1 || item > 0xFFFFFFFFLL || ms < 0)
            return TwStatus::Corrupt;
        rows.push_back(LegacyOverflowRow{c, static_cast<int>(slot), static_cast<std::uint32_t>(item), ms});
    }
    out.swap(rows);
    return TwStatus::Ok;
}

// ---------------------------------------------------------------- idempotent ops
TwStatus TownItemStore::LookupReceipt(const std::string& opId, std::uint64_t c, std::uint16_t kind, OpResult& out,
                                      bool& found) const {
    found = false;
    if (!db_) return TwStatus::NotOpen;
    if (!ValidOpId(opId) || !ValidChar(c)) return TwStatus::InvalidInput;
    std::uint64_t rc = 0;
    std::int64_t rk = 0;
    OpResult r;
    bool f = false;
    TwStatus st = ReadReceipt(db_, opId, rc, rk, r, f);
    if (st != TwStatus::Ok) return st;
    if (!f) return TwStatus::Ok;
    if (rc != c || rk != kind) return TwStatus::Conflict;
    out = r;
    found = true;
    return TwStatus::Ok;
}

// ---------------------------------------------------------------- pets (v2)
TwStatus TownItemStore::LoadPets(std::uint64_t c, std::vector<OwnedPetRow>& out) const {
    out.clear();
    if (!db_) return TwStatus::NotOpen;
    if (!ValidChar(c)) return TwStatus::InvalidInput;
    Stmt s(db_, "SELECT uid, catalog_id, tenure, expires_at_ms, summoned FROM town_pets WHERE character_id = ?1"
                " ORDER BY uid LIMIT ?2");
    if (!s.ok()) return TwStatus::Io;
    BU(s.s, 1, c);
    B(s.s, 2, static_cast<std::int64_t>(kMaxRowsPerCharacter) + 1);
    std::vector<OwnedPetRow> rows;
    for (;;) {
        int rc = sqlite3_step(s.s);
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_ROW) return TwStatus::Io;
        if (rows.size() >= kMaxRowsPerCharacter) return TwStatus::TooManyRows;
        OwnedPetRow r;
        if (!ReadPet(s.s, r)) return TwStatus::Corrupt;
        rows.push_back(r);
    }
    out.swap(rows);
    return TwStatus::Ok;
}

TwStatus TownItemStore::SetSummonedPet(std::uint64_t c, std::uint64_t uid) {
    if (!db_) return TwStatus::NotOpen;
    if (!ValidChar(c) || uid > kMaxId) return TwStatus::InvalidInput;
    Txn t(db_);
    if (!t.began) return TwStatus::Io;
    if (uid) {
        Stmt f(db_, "SELECT count(*) FROM town_pets WHERE uid = ?1 AND character_id = ?2");
        if (!f.ok()) return TwStatus::Io;
        BU(f.s, 1, uid); BU(f.s, 2, c);
        if (sqlite3_step(f.s) != SQLITE_ROW) return TwStatus::Io;
        if (sqlite3_column_int64(f.s, 0) != 1) return TwStatus::NotFound;
    }
    Stmt clr(db_, "UPDATE town_pets SET summoned = 0 WHERE character_id = ?1 AND summoned = 1");
    if (!clr.ok()) return TwStatus::Io;
    BU(clr.s, 1, c);
    if (sqlite3_step(clr.s) != SQLITE_DONE) return TwStatus::Io;
    if (uid) {
        Stmt set(db_, "UPDATE town_pets SET summoned = 1 WHERE uid = ?1 AND character_id = ?2");
        if (!set.ok()) return TwStatus::Io;
        BU(set.s, 1, uid); BU(set.s, 2, c);
        if (sqlite3_step(set.s) != SQLITE_DONE) return TwStatus::Io;
    }
    return t.Commit() ? TwStatus::Ok : TwStatus::Io;
}

TwStatus TownItemStore::ApplyOp(const OpRequest& q, OpResult& out, bool& replayed) {
    replayed = false;
    if (!db_) return TwStatus::NotOpen;
    if (!ValidOpId(q.opId) || !ValidChar(q.characterId) || q.payload.size() > kMaxPayloadLen || q.nowMs < 0 ||
        q.upserts.size() + q.deletes.size() + q.mountGrants.size() + q.petGrants.size() > kMaxOpChanges ||
        q.goldDelta == std::numeric_limits<std::int64_t>::min() ||
        q.pointsDelta == std::numeric_limits<std::int64_t>::min() ||
        (q.outbox && (q.outboxDelivery.size() > kMaxOutboxDeliveryLen || q.outboxGoldDelta < -kMaxOutboxGold ||
                      q.outboxGoldDelta > kMaxOutboxGold)))
        return TwStatus::InvalidInput;
    for (const auto& i : q.upserts)
        if (!ValidInstance(i) || i.characterId != q.characterId) return TwStatus::InvalidInput;
    for (auto uid : q.deletes)
        if (uid < 1 || uid > kMaxId) return TwStatus::InvalidInput;
    for (const auto& m : q.mountGrants)
        if (m.mountId == 0 || m.expiresAtMs < 0) return TwStatus::InvalidInput;
    for (const auto& p : q.petGrants)
        if (!ValidPetRow(p)) return TwStatus::InvalidInput;

    Txn t(db_);
    if (!t.began) return TwStatus::Io;
    TwStatus st = TwStatus::Ok;
#ifndef TWP_MUTANT_NO_RECEIPT
    {
        std::uint64_t rc = 0;
        std::int64_t rk = 0;
        OpResult prior;
        bool found = false;
        if ((st = ReadReceipt(db_, q.opId, rc, rk, prior, found)) != TwStatus::Ok) return st;
        if (found) {
            if (rc != q.characterId || rk != q.kind) return TwStatus::Conflict;
            out = prior;
            replayed = true;
            return TwStatus::Ok;  // nothing charged, nothing re-applied (empty txn rolls back)
        }
    }
#endif
    Wallet w;
    if ((st = ReadWallet(db_, q.characterId, w)) != TwStatus::Ok) return st;
    Wallet nw;
    if ((st = AddBalance(w.gold, q.goldDelta, nw.gold)) != TwStatus::Ok) return st;
    if ((st = AddBalance(w.points, q.pointsDelta, nw.points)) != TwStatus::Ok) return st;
    if ((q.goldDelta != 0 || q.pointsDelta != 0) && (st = WriteWallet(db_, q.characterId, nw)) != TwStatus::Ok)
        return st;
    for (const auto& i : q.upserts)
        if ((st = WriteInstance(db_, i)) != TwStatus::Ok) return st;
    for (auto uid : q.deletes) {
        ItemInstance cur;
        bool found = false;
        if ((st = ReadInstanceByUid(db_, uid, cur, found)) != TwStatus::Ok) return st;
        if (!found) return TwStatus::NotFound;
        if (cur.characterId != q.characterId) return TwStatus::Conflict;
        Stmt e(db_, "SELECT count(*) FROM town_equipment WHERE uid = ?1");
        if (!e.ok()) return TwStatus::Io;
        BU(e.s, 1, uid);
        if (sqlite3_step(e.s) != SQLITE_ROW) return TwStatus::Io;
        if (sqlite3_column_int64(e.s, 0) != 0) return TwStatus::Conflict;  // unequip first (same caller txn order)
        Stmt d(db_, "DELETE FROM town_item_instances WHERE uid = ?1");
        if (!d.ok()) return TwStatus::Io;
        BU(d.s, 1, uid);
        if (sqlite3_step(d.s) != SQLITE_DONE) return TwStatus::Io;
    }
    for (const auto& m : q.mountGrants) {
        OwnedMountRow merged;
        if ((st = MergeMount(db_, q.characterId, m, merged)) != TwStatus::Ok) return st;
    }
    for (const auto& p : q.petGrants)
        if ((st = UpsertPet(db_, q.characterId, p)) != TwStatus::Ok) return st;
    OpResult r;
    r.code = q.resultCode;
    r.walletAfter = nw;
    r.payload = q.payload;
#ifndef TWP_MUTANT_NO_RECEIPT
    Stmt ins(db_, "INSERT INTO town_op_receipts(op_id, character_id, kind, result_code, gold_after, points_after,"
                  " payload, created_ms) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8)");
    if (!ins.ok()) return TwStatus::Io;
    sqlite3_bind_text(ins.s, 1, q.opId.data(), static_cast<int>(q.opId.size()), SQLITE_TRANSIENT);
    BU(ins.s, 2, q.characterId); B(ins.s, 3, q.kind); B(ins.s, 4, r.code); B(ins.s, 5, nw.gold); B(ins.s, 6, nw.points);
    sqlite3_bind_text(ins.s, 7, q.payload.data(), static_cast<int>(q.payload.size()), SQLITE_TRANSIENT);
    B(ins.s, 8, q.nowMs);
    if (sqlite3_step(ins.s) != SQLITE_DONE) return TwStatus::Io;
#endif
    if (q.outbox) {
        // Lane outbox: the undelivered delivery row commits with the receipt (same transaction, same op id).
        Stmt ob(db_, "INSERT INTO town_outbox(op_id, character_id, seq, kind, gold_delta, delivery, delivered, created_ms)"
                     " VALUES (?1, ?2, (SELECT COALESCE(MAX(seq), 0) + 1 FROM town_outbox), ?3, ?4, ?5, 0, ?6)");
        if (!ob.ok()) return TwStatus::Io;
        sqlite3_bind_text(ob.s, 1, q.opId.data(), static_cast<int>(q.opId.size()), SQLITE_TRANSIENT);
        BU(ob.s, 2, q.characterId); B(ob.s, 3, q.kind); B(ob.s, 4, q.outboxGoldDelta);
        sqlite3_bind_text(ob.s, 5, q.outboxDelivery.data(), static_cast<int>(q.outboxDelivery.size()), SQLITE_TRANSIENT);
        B(ob.s, 6, q.nowMs);
        if (sqlite3_step(ob.s) != SQLITE_DONE) return TwStatus::Io;
    }
    if (!t.Commit()) return TwStatus::Io;
    out = r;
    return TwStatus::Ok;
}

// ---------------------------------------------------------------- outbox (v3)
namespace {
constexpr const char* kOutboxCols = "op_id, character_id, seq, kind, gold_delta, delivery, delivered, created_ms";
bool ReadOutbox(sqlite3_stmt* s, OutboxEntry& e) {
    std::int64_t c = 0, seq = 0, k = 0, g = 0, d = 0, ms = 0;
    if (sqlite3_column_type(s, 0) != SQLITE_TEXT || !IntCol(s, 1, c) || !IntCol(s, 2, seq) || !IntCol(s, 3, k) ||
        !IntCol(s, 4, g) || sqlite3_column_type(s, 5) != SQLITE_TEXT || !IntCol(s, 6, d) || !IntCol(s, 7, ms))
        return false;
    const int idn = sqlite3_column_bytes(s, 0);
    const int dn = sqlite3_column_bytes(s, 5);
    if (c < 1 || seq < 1 || k < 0 || k > 65535 || g < -kMaxOutboxGold || g > kMaxOutboxGold || (d != 0 && d != 1) ||
        ms < 0 || idn < 1 || static_cast<std::size_t>(idn) > kMaxOpIdLen || dn < 0 ||
        static_cast<std::size_t>(dn) > kMaxOutboxDeliveryLen)
        return false;
    const unsigned char* id = sqlite3_column_text(s, 0);
    const unsigned char* dv = sqlite3_column_text(s, 5);
    e.opId.assign(id ? reinterpret_cast<const char*>(id) : "", static_cast<std::size_t>(idn));
    e.characterId = static_cast<std::uint64_t>(c);
    e.seq = seq;
    e.kind = static_cast<std::uint16_t>(k);
    e.goldDelta = g;
    e.delivery.assign(dv ? reinterpret_cast<const char*>(dv) : "", static_cast<std::size_t>(dn));
    e.delivered = d == 1;
    e.createdMs = ms;
    return true;
}
}  // namespace

TwStatus TownItemStore::ListUndeliveredOutbox(std::uint64_t c, std::vector<OutboxEntry>& out) const {
    out.clear();
    if (!db_) return TwStatus::NotOpen;
    if (!ValidChar(c)) return TwStatus::InvalidInput;
#ifdef OUTBOX_MUTANT_DOUBLE_DELIVER
    const std::string sql = std::string("SELECT ") + kOutboxCols +
                            " FROM town_outbox WHERE character_id = ?1 ORDER BY seq LIMIT ?2";  // mutant: flag ignored
#else
    const std::string sql = std::string("SELECT ") + kOutboxCols +
                            " FROM town_outbox WHERE character_id = ?1 AND delivered = 0 ORDER BY seq LIMIT ?2";
#endif
    Stmt s(db_, sql.c_str());
    if (!s.ok()) return TwStatus::Io;
    BU(s.s, 1, c);
    B(s.s, 2, static_cast<std::int64_t>(kMaxRowsPerCharacter) + 1);
    std::vector<OutboxEntry> rows;
    for (;;) {
        const int rc = sqlite3_step(s.s);
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_ROW) return TwStatus::Io;
        OutboxEntry e;
        if (!ReadOutbox(s.s, e) || e.characterId != c) return TwStatus::Corrupt;
        if (rows.size() >= kMaxRowsPerCharacter) return TwStatus::TooManyRows;
        rows.push_back(std::move(e));
    }
    out.swap(rows);
    return TwStatus::Ok;
}

TwStatus TownItemStore::LoadOutboxEntry(const std::string& opId, OutboxEntry& out, bool& found) const {
    found = false;
    if (!db_) return TwStatus::NotOpen;
    if (!ValidOpId(opId)) return TwStatus::InvalidInput;
    const std::string sql = std::string("SELECT ") + kOutboxCols + " FROM town_outbox WHERE op_id = ?1";
    Stmt s(db_, sql.c_str());
    if (!s.ok()) return TwStatus::Io;
    sqlite3_bind_text(s.s, 1, opId.data(), static_cast<int>(opId.size()), SQLITE_TRANSIENT);
    const int rc = sqlite3_step(s.s);
    if (rc == SQLITE_DONE) return TwStatus::Ok;
    if (rc != SQLITE_ROW) return TwStatus::Io;
    if (!ReadOutbox(s.s, out)) return TwStatus::Corrupt;
    found = true;
    return TwStatus::Ok;
}

TwStatus TownItemStore::MarkOutboxDelivered(std::uint64_t c, const std::vector<std::string>& opIds) {
    if (!db_) return TwStatus::NotOpen;
    if (!ValidChar(c) || opIds.size() > kMaxOutboxMarksPerSave) return TwStatus::InvalidInput;
    for (const auto& id : opIds)
        if (!ValidOpId(id)) return TwStatus::InvalidInput;
    Txn t(db_);
    if (!t.began) return TwStatus::Io;
    switch (MarkTownOutboxDeliveredIn(db_, static_cast<std::int64_t>(c), opIds)) {
    case OutboxMarkResult::Ok: break;
    case OutboxMarkResult::Io: return TwStatus::Io;
    default: return TwStatus::NotFound;  // dtor rolls back every mark of this call
    }
    return t.Commit() ? TwStatus::Ok : TwStatus::Io;
}

}  // namespace mmo::persistence::town
