// Schema17 party award on SQLite: explicit 16 -> 17 upgrade (backup, rerun, gating) + WorldStore::CommitKillParty16.
// Needs real SQLite + deploy-lock file locking (Windows / local FS). On a file system whose deployment lock is
// unsupported (WSL /mnt/c 9p) it prints NOT TESTED and exits 77. Usage: party17_sqlite_store_tests <work dir>.
// Fixtures in <work dir>/party17_<pid>/, removed on pass.
#ifdef _WIN32
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "CappedOpen.h"
#include "DeployLock.h"
#include "Exp16KillReceipt.h"
#include "Exp16Migration.h"
#include "Party17Upgrade.h"
#include "PartyAwardPlan17.h"
#include "Persistence.h"
#include "WorldStore.h"
#include "WorldStoreCommon.h"
#include "sqlite3.h"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <map>
#include <string>
#include <vector>

#ifdef _WIN32
#include <process.h>
#define MMO_GETPID _getpid
#else
#include <unistd.h>
#define MMO_GETPID getpid
#endif

using namespace mmo;
using namespace mmo::store;
using namespace mmo::persist;
namespace fs = std::filesystem;
namespace U17 = mmo::persist::party17upgrade;
using deploy::FileDeployLock;
using offline::OfflineStatus;

static int g_pass = 0, g_fail = 0;
static void Check(bool ok, const std::string& name, const std::string& d = "")
{
    if (ok) ++g_pass; else ++g_fail;
    std::printf("%s: %s%s%s\n", ok ? "PASS" : "FAIL", name.c_str(), d.empty() ? "" : " -- ", d.c_str());
    std::fflush(stdout);
}
template <typename T> static bool Ok(const WResult<T>& r) { return std::holds_alternative<T>(r); }
template <typename T> static WErr Err(const WResult<T>& r) { return Ok(r) ? WErr::Ok : std::get<WErr>(r); }
template <typename T> static const T& V(const WResult<T>& r) { return std::get<T>(r); }

static std::string g_dir;
static int g_seq = 0;
static const std::string kId = "party17_store_inst_01";
static std::string NewPath(const std::string& tag) { return g_dir + "/" + tag + "_" + std::to_string(++g_seq) + ".db"; }

static std::string Q1(sqlite3* h, const std::string& sql)
{
    sqlite3_stmt* s = nullptr;
    std::string out = "<none>";
    if (sqlite3_prepare_v2(h, sql.c_str(), -1, &s, nullptr) == SQLITE_OK && sqlite3_step(s) == SQLITE_ROW) {
        auto* t = reinterpret_cast<const char*>(sqlite3_column_text(s, 0));
        out = t ? t : "<null>";
    }
    sqlite3_finalize(s);
    return out;
}
static int64_t I1(sqlite3* h, const std::string& sql) { return std::stoll(Q1(h, sql)); }
static bool Exec(sqlite3* h, const std::string& sql) { return sqlite3_exec(h, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK; }
static std::string S(int64_t v) { return std::to_string(v); }

static std::unique_ptr<FileDeployLock> Lock(const std::string& p, deploy::LockMode m, deploy::LockStatus* out = nullptr)
{
    deploy::LockStatus st;
    std::string e;
    auto l = FileDeployLock::Acquire(p, m, st, e);
    if (out) *out = st;
    return l;
}
static std::string MakeFresh(const std::string& tag, int version)
{
    const std::string p = NewPath(tag);
    auto x = Lock(p, deploy::LockMode::Exclusive);
    std::unique_ptr<Database> db;
    const OfflineStatus s = x ? offline::InitFresh(p, *x, version, DbIdentity::Exact(kId), "party17_tests", db) : OfflineStatus::Io;
    if (s != OfflineStatus::Ok) std::printf("  InitFresh %s failed: %s\n", tag.c_str(), offline::ToString(s));
    return p;
}
struct Capped {
    std::unique_ptr<FileDeployLock> lock;
    std::unique_ptr<Database> db;
    OpenRefusal why = OpenRefusal::None;
    std::string detail;
};
static Capped OpenMode(const std::string& p, DbMode m)
{
    Capped c;
    c.db = OpenCappedAcquire(p, CapPolicy{m, DbIdentity::Exact(kId), false}, c.lock, c.why, c.detail);
    return c;
}
static int64_t NewChar(sqlite3* h, const std::string& name, int64_t level)
{
    if (!Exec(h, "INSERT INTO accounts(username, password_hash) VALUES ('acc_" + name + "', 'x')")) return 0;
    const int64_t acc = sqlite3_last_insert_rowid(h);
    if (!Exec(h, "INSERT INTO characters(account_id, name, class_id, level) VALUES (" + S(acc) + ", '" + name + "', 0, " + S(level) + ")"))
        return 0;
    return sqlite3_last_insert_rowid(h);
}
static bool GiveLease(sqlite3* h, int64_t id)
{
    return Exec(h, "INSERT INTO character_leases(character_id, owner_node, owner_boot, epoch, expires_db_ms) VALUES (" + S(id) +
                       ", 100, 1, 1, CAST(unixepoch('subsec') * 1000 AS INTEGER) + 600000)"
                       " ON CONFLICT(character_id) DO UPDATE SET owner_node = 100, owner_boot = 1, epoch = 1,"
                       " expires_db_ms = excluded.expires_db_ms");
}
static ActorFence FenceOf(sqlite3* h, int64_t id)
{
    return ActorFence{id, 100, 1, 1, I1(h, "SELECT data_version FROM characters WHERE id = " + S(id))};
}
static std::string StateOf(sqlite3* h)
{
    return Q1(h, "SELECT group_concat(id || ',' || level || ',' || exp || ',' || gold || ',' || data_version, ';') FROM (SELECT * FROM characters ORDER BY id)") +
           "#" + Q1(h, "SELECT count(*) FROM world_kills") + "#" + Q1(h, "SELECT count(*) FROM world_kill_awards") + "#" +
           Q1(h, "SELECT count(*) FROM world_kill_party") + "#" + Q1(h, "SELECT count(*) FROM world_events") + "#" +
           Q1(h, "SELECT count(*) FROM world_requests") + "#" +
           Q1(h, "SELECT group_concat(entity_id || ',' || alive || ',' || version, ';') FROM (SELECT * FROM world_entities ORDER BY entity_id)");
}

// Independent EXP model (same as party17_plan_tests; kept local so this suite stands alone).
static int64_t ModelExp(int64_t base, int64_t n, int64_t monster, int64_t own)
{
    if (base == 0) return 0;
    const int64_t d = monster - own;
    if (d <= -15) return 1;
    uint64_t pct = d < -5 ? uint64_t(150 + 10 * d) : d <= 0 ? 100 : d < 10 ? 105 : d < 20 ? 110 : d < 30 ? 120 : d < 40 ? 130 : d < 50 ? 140 : 150;
    const uint64_t v = uint64_t(base) * uint64_t(10000 - 500 * (n - 1)) * pct / 1000000ull;
    return v == 0 ? 1 : int64_t(v);
}

// ---------------- fixture: a genuine v17 DB opened through OpenCapped(V17) + WorldStore::OpenParty17 ----------------
struct Fx {
    std::string path;
    Capped c;
    std::unique_ptr<WorldStore> s;
    Fence f;
    uint64_t seq = 0;
    uint64_t nextReq = 100;
    std::vector<int64_t> ids;  // ascending
    sqlite3* h() { return c.db->Handle(); }
};
static bool Upgrade(const std::string& p)
{
    const auto r = U17::RunSqliteParty17Upgrade(p, p + ".v16.bak", "party17_tests");
    if (r.code != U17::kOk) std::printf("  upgrade %s: %d %s\n", p.c_str(), r.code, r.detail.c_str());
    return r.code == U17::kOk;
}
static bool MakeFx(Fx& x, const std::string& tag, const std::vector<int64_t>& levels)
{
    x.path = MakeFresh(tag, 16);
    if (!Upgrade(x.path)) return false;
    x.c = OpenMode(x.path, DbMode::V17);
    if (!x.c.db) { std::printf("  V17 open: %s %s\n", ToString(x.c.why), x.c.detail.c_str()); return false; }
    std::string e;
    x.s = WorldStore::OpenParty17(*x.c.db, e);
    if (!x.s) { std::printf("  OpenParty17: %s\n", e.c_str()); return false; }
    for (size_t i = 0; i < levels.size(); ++i) {
        const int64_t id = NewChar(x.h(), tag + "_c" + std::to_string(i), levels[i]);
        if (id <= 0 || !GiveLease(x.h(), id)) return false;
        x.ids.push_back(id);
    }
    x.f = Fence{RegionKey{1, 1, 1}, NodeIdentity{100, 1}, 0};
    auto l = x.s->Acquire(x.f.region, x.f.owner, 60000);
    if (!Ok(l)) return false;
    x.f.epoch = V(l).epoch;
    x.seq = V(l).committedSeq;
    return true;
}
static bool Spawn(Fx& x, uint64_t entity)
{
    EntityState mob{entity, 2, 1, 1, true, "hp=1"};
    auto r = x.s->Append(x.f, {9, x.nextReq++}, x.seq, {{0, 0, 10, "spawn"}}, {mob});
    if (!Ok(r)) return false;
    x.seq = V(r);
    return true;
}
// Builds a request from the CURRENT rows: eligible ids (ascending) with their own levels, plan from party17::BuildPlan.
static KillPartyRequest Req(Fx& x, uint64_t reqLo, uint64_t entity, int64_t killer, const std::vector<int64_t>& eligible,
                            int64_t exp, int64_t gold, int64_t monsterLevel)
{
    KillPartyRequest r;
    r.base.request = {17, reqLo};
    r.base.entityId = entity; r.base.generation = 1; r.base.killerCharacterId = killer;
    r.base.expReward = exp; r.base.goldReward = gold; r.base.eventPayload = "kill"; r.base.finalState = "hp=0";
    r.base.actor = FenceOf(x.h(), killer);
    r.monsterLevel = monsterLevel;
    std::vector<party17::Member> m;
    for (int64_t id : eligible) m.push_back({id, I1(x.h(), "SELECT level FROM characters WHERE id = " + S(id))});
    const auto plan = party17::BuildPlan(exp, gold, monsterLevel, m);
    for (const auto& l : plan.lines) r.awards.push_back({l.characterId, l.level, l.expIntended, l.goldIntended, FenceOf(x.h(), l.characterId)});
    r.eligibleN = uint8_t(r.awards.size());
    return r;
}
static Exp16KillReceipt::PreKill PreOf(sqlite3* h, int64_t id)
{
    return Exp16KillReceipt::PreKill{I1(h, "SELECT level FROM characters WHERE id = " + S(id)), I1(h, "SELECT exp FROM characters WHERE id = " + S(id)),
                                     I1(h, "SELECT gold FROM characters WHERE id = " + S(id)),
                                     I1(h, "SELECT data_version FROM characters WHERE id = " + S(id))};
}
static std::string RowOf(sqlite3* h, int64_t id)
{
    return Q1(h, "SELECT level || ',' || exp || ',' || gold || ',' || data_version FROM characters WHERE id = " + S(id));
}

// ---------------- 16 -> 17 migration: backup, rerun, gating ----------------
static void TestMigration()
{
    const std::string p = MakeFresh("mig", 16);
    std::string before16, kills16;
    {
        auto c = OpenMode(p, DbMode::V16);
        if (!c.db) { Check(false, "mig/v16-open", c.detail); return; }
        const int64_t a = NewChar(c.db->Handle(), "mig_a", 7), b = NewChar(c.db->Handle(), "mig_b", 900);
        Exec(c.db->Handle(), "UPDATE characters SET exp = 1234, gold = 55 WHERE id = " + S(a));
        Check(a > 0 && b > 0, "mig/fixture-chars");
        before16 = Q1(c.db->Handle(), "SELECT group_concat(id||','||level||','||exp||','||gold||','||data_version||','||exp_curve_version, ';') FROM characters");
        kills16 = Q1(c.db->Handle(), "SELECT count(*) FROM world_kills");
        // v16 opener on a v16 file: fine; V17 opener on it: BelowRequired; OpenParty17 on a V16 handle: refused.
        std::string e;
        Check(!WorldStore::OpenParty17(*c.db, e), "mig/OpenParty17-on-V16-handle-refused", e);
        auto s16 = WorldStore::Open(*c.db, ExperienceProfile::Exp16, e);
        KillPartyRequest any;
        Check(s16 && V(s16->CommitKillParty16(Fence{}, 0, any)).status == PartyKillStatus::Unsupported,
              "mig/v16-store-CommitKillParty16-Unsupported");
    }
    {
        auto c = OpenMode(p, DbMode::V17);
        Check(!c.db && c.why == OpenRefusal::BelowRequired, "mig/V17-open-on-v16-BelowRequired", ToString(c.why));
    }
    const std::string bak = p + ".v16.bak";
    const auto r = U17::RunSqliteParty17Upgrade(p, bak, "party17_tests");
    Check(r.code == U17::kOk && r.backupSha256.size() == 64 && r.backupBytes > 0, "mig/upgrade-ok", r.detail);
    // Backup: exists, hashes to the reported digest (re-hashed independently via SQLite? -> compare user_version + data).
    {
        sqlite3* b = nullptr;
        const std::string uri = "file:" + bak + "?mode=ro&immutable=1";
        const bool opened = sqlite3_open_v2(uri.c_str(), &b, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr) == SQLITE_OK;
        Check(opened && Q1(b, "PRAGMA user_version") == "16" &&
                  Q1(b, "SELECT group_concat(id||','||level||','||exp||','||gold||','||data_version||','||exp_curve_version, ';') FROM characters") == before16 &&
                  Q1(b, "SELECT count(*) FROM sqlite_schema WHERE name = 'mmo_party17'") == "0",
              "mig/backup-is-the-v16-file");
        sqlite3_close_v2(b);
    }
    {
        auto c = OpenMode(p, DbMode::V17);
        Check(c.db != nullptr, "mig/V17-open-on-v17", c.detail);
        if (c.db) {
            sqlite3* h = c.db->Handle();
            Check(Q1(h, "PRAGMA user_version") == "17", "mig/user_version-17");
            Check(Q1(h, "SELECT group_concat(id||','||level||','||exp||','||gold||','||data_version||','||exp_curve_version, ';') FROM characters") == before16 &&
                      Q1(h, "SELECT count(*) FROM world_kills") == kills16,
                  "mig/additive-existing-rows-unchanged");
            Check(Q1(h, "SELECT backup_sha256 FROM mmo_party17") == r.backupSha256, "mig/marker-records-backup-digest");
            std::string e;
            Check(!WorldStore::Open(*c.db, ExperienceProfile::Exp16, e), "mig/Exp16-Open-on-V17-handle-refused", e);
            Check(WorldStore::OpenParty17(*c.db, e) != nullptr, "mig/OpenParty17-accepted", e);
        }
    }
    {
        auto c = OpenMode(p, DbMode::V16);
        Check(!c.db && c.why == OpenRefusal::NewerThanBuild, "mig/V16-open-on-v17-refused", ToString(c.why));
        auto d = Database::Open(p);
        Check(!d.ok(), "mig/default-open-refuses-v17");
    }
    // Rerun: genuine v17 -> AlreadyMigrated, no new backup, nothing changed.
    {
        const auto r2 = U17::RunSqliteParty17Upgrade(p, p + ".second.bak", "party17_tests");
        Check(r2.code == U17::kAlreadyMigrated && !fs::exists(fs::u8path(p + ".second.bak")), "mig/rerun-already-migrated-no-backup", r2.detail);
        const auto r3 = U17::RunSqliteParty17Upgrade(p, bak, "party17_tests");
        Check(r3.code == U17::kUsage, "mig/existing-backup-never-overwritten", r3.detail);
    }
    // Lock held by a "server" (shared): the upgrade refuses LockBusy and touches nothing.
    {
        const std::string q = MakeFresh("busy", 16);
        auto shared = Lock(q, deploy::LockMode::Shared);
        const auto rb = U17::RunSqliteParty17Upgrade(q, q + ".bak", "party17_tests");
        Check(shared && rb.code == U17::kLockBusy && !fs::exists(fs::u8path(q + ".bak")), "mig/lock-busy-refused", rb.detail);
    }
    // v15 file: refused, unchanged.
    {
        const std::string q = MakeFresh("v15", 15);
        const auto rv = U17::RunSqliteParty17Upgrade(q, q + ".bak", "party17_tests");
        auto c = OpenMode(q, DbMode::V15);
        Check(rv.code == U17::kNotChanged && c.db && c.db->SchemaVersion() == 15 && !fs::exists(fs::u8path(q + ".bak")),
              "mig/v15-refused-unchanged", rv.detail);
    }
    // Tampered v17 (an immutability trigger dropped / an extra index): rerun refuses, V17 open refuses.
    const char* tamper[] = {"DROP TRIGGER world_kill_awards_no_delete", "CREATE INDEX ix_mut ON world_kill_awards(role)",
                            "DROP TRIGGER mmo_party17_no_delete; DELETE FROM mmo_party17"};
    for (const char* t : tamper) {
        const std::string q = MakeFresh("tamper", 16);
        if (!Upgrade(q)) { Check(false, std::string("mig/tamper-setup ") + t); continue; }
        {
            sqlite3* raw = nullptr;
            sqlite3_open_v2(q.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr);
            Exec(raw, t);
            sqlite3_close_v2(raw);
        }
        const auto rt = U17::RunSqliteParty17Upgrade(q, q + ".again.bak", "party17_tests");
        auto c = OpenMode(q, DbMode::V17);
        Check(rt.code == U17::kNotChanged && !c.db && (c.why == OpenRefusal::ProfileMismatch), std::string("mig/tampered-v17-refused: ") + t,
              std::to_string(rt.code) + " " + ToString(c.why));
    }
    // Direct API: a missing / malformed backup digest refuses before any statement.
    {
        const std::string q = MakeFresh("nodigest", 16);
        auto x = Lock(q, deploy::LockMode::Exclusive);
        std::unique_ptr<Database> db;
        const bool o = x && offline::OpenOffline(q, *x, db) == OfflineStatus::Ok;
        Check(o && offline::MigrateV16ToV17(*db, q, *x, "t", "") == OfflineStatus::InvalidId &&
                  offline::MigrateV16ToV17(*db, q, *x, "t", std::string(64, 'G')) == OfflineStatus::InvalidId && db->SchemaVersion() == 16,
              "mig/direct-api-digest-required");
    }
}

// ---------------- quiescence gate (Codex party-live-readiness Medium) ----------------
// Same semantics as MigrateV15ToV16: an active lease or a ticket in flight (claimed; issued and unexpired) refuses
// and the DB file stays byte-identical; an expired lease / an expired issued ticket is allowed.
static std::string FileBytes(const std::string& p)
{
    std::FILE* f = std::fopen(p.c_str(), "rb");
    if (!f) return "<missing>";
    std::string out;
    char buf[65536];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
    std::fclose(f);
    return out;
}
static bool RawExec(const std::string& p, const std::string& sql)
{
    sqlite3* raw = nullptr;
    bool ok = sqlite3_open_v2(p.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK && Exec(raw, "PRAGMA foreign_keys = ON") &&
              Exec(raw, sql) && Exec(raw, "PRAGMA wal_checkpoint(TRUNCATE)");
    sqlite3_close_v2(raw);
    return ok;
}
static const char* kTicketCols =
    "INSERT INTO transfer_tickets(transfer_id, character_id, account_id, op_id, fingerprint, source_node, source_boot, source_epoch,"
    " dest_world, dest_map, dest_region, result_data_version, ticket_hash, issued_db_ms, expires_db_ms, state, claim_attempt,"
    " finalize_by_db_ms) VALUES ";
static void TestQuiescence()
{
    const std::string nowMs = "CAST(unixepoch('subsec') * 1000 AS INTEGER)";
    auto fixture = [&](const std::string& tag, int64_t& ch) {
        const std::string p = MakeFresh(tag, 16);
        sqlite3* raw = nullptr;
        sqlite3_open_v2(p.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr);
        ch = NewChar(raw, "q_" + tag, 5);
        Exec(raw, "PRAGMA wal_checkpoint(TRUNCATE)");
        sqlite3_close_v2(raw);
        return p;
    };
    // Direct API (MigrateV16ToV17): refusal status + byte-identical main file, no -wal content left behind.
    auto direct = [&](const std::string& p, OfflineStatus& st) {
        const std::string before = FileBytes(p);
        auto x = Lock(p, deploy::LockMode::Exclusive);
        std::unique_ptr<Database> db;
        st = OfflineStatus::Io;
        if (x && offline::OpenOffline(p, *x, db) == OfflineStatus::Ok) st = offline::MigrateV16ToV17(*db, p, *x, "q", std::string(64, 'a'));
        db.reset();
        x.reset();
        std::error_code ec;
        const auto walBytes = fs::exists(fs::u8path(p + "-wal")) ? fs::file_size(fs::u8path(p + "-wal"), ec) : 0;
        return FileBytes(p) == before && walBytes == 0;
    };
    {
        int64_t ch = 0;
        const std::string p = fixture("q_lease", ch);
        Check(ch > 0 && RawExec(p, "INSERT INTO character_leases(character_id, owner_node, owner_boot, epoch, expires_db_ms) VALUES (" + S(ch) +
                                       ", 100, 1, 1, " + nowMs + " + 600000)"), "q/fixture-active-lease");
        OfflineStatus st;
        const bool same = direct(p, st);
        Check(st == OfflineStatus::ActiveLeases && same, "q/direct-active-lease-refused-byte-identical", offline::ToString(st));
        const auto r = U17::RunSqliteParty17Upgrade(p, p + ".bak", "party17_tests");
        auto c = OpenMode(p, DbMode::V16);
        Check(r.code == U17::kNotChanged && r.detail.find("ActiveLeases") != std::string::npos && c.db && c.db->SchemaVersion() == 16,
              "q/upgrade-active-lease-refused-still-v16", r.detail);
        c = Capped{};
        // Expired lease (DB clock): allowed, exactly like 15 -> 16.
        Check(RawExec(p, "UPDATE character_leases SET expires_db_ms = " + nowMs + " - 1000"), "q/fixture-lease-expired");
        const auto r2 = U17::RunSqliteParty17Upgrade(p, p + ".bak2", "party17_tests");
        Check(r2.code == U17::kOk, "q/expired-lease-allowed-control", r2.detail);
    }
    {
        int64_t ch = 0;
        const std::string p = fixture("q_tk", ch);
        // Issued (state 0) and unexpired.
        Check(RawExec(p, std::string(kTicketCols) + "(randomblob(16), " + S(ch) + ", 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, randomblob(32), 1, " +
                             nowMs + " + 600000, 0, NULL, 0)"), "q/fixture-issued-unexpired-ticket");
        OfflineStatus st;
        bool same = direct(p, st);
        Check(st == OfflineStatus::TransfersInFlight && same, "q/direct-issued-unexpired-ticket-refused-byte-identical", offline::ToString(st));
        // Claimed (state 1), issue clock long expired: still in flight.
        Check(RawExec(p, "DELETE FROM transfer_tickets; " + std::string(kTicketCols) + "(randomblob(16), " + S(ch) +
                             ", 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, randomblob(32), 1, 2, 1, randomblob(16), " + nowMs + " + 30000)"),
              "q/fixture-claimed-ticket");
        same = direct(p, st);
        Check(st == OfflineStatus::TransfersInFlight && same, "q/direct-claimed-ticket-refused-byte-identical", offline::ToString(st));
        const auto r = U17::RunSqliteParty17Upgrade(p, p + ".bak", "party17_tests");
        Check(r.code == U17::kNotChanged && r.detail.find("TransfersInFlight") != std::string::npos, "q/upgrade-claimed-ticket-refused", r.detail);
        // Expired issued ticket: allowed.
        Check(RawExec(p, "DELETE FROM transfer_tickets; " + std::string(kTicketCols) + "(randomblob(16), " + S(ch) +
                             ", 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, randomblob(32), 1, 2, 0, NULL, 0)"), "q/fixture-expired-issued-ticket");
        const auto r2 = U17::RunSqliteParty17Upgrade(p, p + ".bak2", "party17_tests");
        Check(r2.code == U17::kOk, "q/expired-issued-ticket-allowed-control", r2.detail);
    }
}

// ---------------- CHECK constraints / immutability ----------------
static void TestChecks(Fx& x)
{
    sqlite3* h = x.h();
    auto rejects = [&](const std::string& name, const std::string& sql) { Check(!Exec(h, sql), "check/" + name); };
    const std::string pre = "INSERT INTO world_kill_awards(world_id, entity_id, generation, character_id, role, exp_intended, exp_applied,"
                            " gold_intended, gold_applied, level_after, exp_after, gold_after, data_version_after) VALUES (9, 9, 1, ";
    Check(Exec(h, pre + "1, 1, 10, 10, 5, 5, 1, 0, 0, 1)"), "check/valid-row-accepted-control");
    rejects("exp-applied-above-intended", pre + "2, 1, 10, 11, 5, 5, 1, 0, 0, 1)");
    rejects("gold-applied-above-intended", pre + "3, 1, 10, 10, 5, 6, 1, 0, 0, 1)");
    rejects("gold-intended-above-u32", pre + "4, 1, 10, 10, 4294967296, 0, 1, 0, 0, 1)");
    rejects("gold-after-above-u32", pre + "5, 1, 10, 10, 5, 5, 1, 0, 4294967296, 1)");
    rejects("negative-exp", pre + "6, 1, -1, 0, 5, 5, 1, 0, 0, 1)");
    rejects("role-4", pre + "7, 4, 0, 0, 0, 0, 1, 0, 0, 1)");
    rejects("killer-only-with-gold", pre + "8, 2, 0, 0, 5, 5, 1, 0, 0, 1)");
    rejects("fallback-with-exp", pre + "10, 3, 5, 5, 5, 5, 1, 0, 0, 1)");
    rejects("level-1001", pre + "11, 1, 0, 0, 0, 0, 1001, 0, 0, 1)");
    rejects("data-version-0", pre + "12, 1, 0, 0, 0, 0, 1, 0, 0, 0)");
    rejects("non-integer-exp", pre + "13, 1, 'x', 0, 0, 0, 1, 0, 0, 1)");
    rejects("duplicate-pk", pre + "1, 1, 10, 10, 5, 5, 1, 0, 0, 1)");
    rejects("update-receipt", "UPDATE world_kill_awards SET exp_applied = 0 WHERE world_id = 9");
    rejects("delete-receipt", "DELETE FROM world_kill_awards WHERE world_id = 9");
    const std::string hp = "INSERT INTO world_kill_party(world_id, entity_id, generation, award_mode, party_id, party_generation, eligible_n,"
                           " monster_level, base_exp, base_gold, participants) VALUES (9, ";
    Check(Exec(h, hp + "9, 1, 1, 0, 0, 7, 10, 1, 1, 8)"), "check/valid-header-accepted-control");
    rejects("eligible-n-8", hp + "10, 1, 1, 0, 0, 8, 10, 1, 1, 8)");
    rejects("award-mode-2", hp + "11, 1, 2, 0, 0, 1, 10, 1, 1, 1)");
    rejects("party-generation-on-localroster", hp + "12, 1, 1, 0, 5, 1, 10, 1, 1, 1)");
    rejects("monster-level-0", hp + "13, 1, 1, 0, 0, 1, 0, 1, 1, 1)");
    rejects("base-gold-above-u32", hp + "14, 1, 1, 0, 0, 1, 10, 1, 4294967296, 1)");
    rejects("participants-9", hp + "15, 1, 1, 0, 0, 1, 10, 1, 1, 9)");
    rejects("update-header", "UPDATE world_kill_party SET eligible_n = 1 WHERE world_id = 9");
    rejects("second-marker", "INSERT INTO mmo_party17(k, schema_version, backup_sha256, migrated_by, migrated_db_ms) VALUES (1, 17, NULL, 'x', 1)");
    rejects("update-marker", "UPDATE mmo_party17 SET migrated_by = 'y'");
    // Clean the forged control rows (immutability triggers dropped and recreated with the exact canonical text would
    // change nothing; simpler: leave them, they are on world 9 which no test reads).
}

// ---------------- n = 1..7 commit + replay ----------------
static void TestCommitN()
{
    for (int n = 1; n <= 7; ++n) {
        Fx x;
        // 8 characters: 7 potential recipients with varied levels + one outsider (index 7).
        if (!MakeFx(x, "n" + std::to_string(n), {10, 25, 3, 40, 12, 60, 18, 15})) { Check(false, "n" + std::to_string(n) + "/fixture"); continue; }
        sqlite3* h = x.h();
        Exec(h, "UPDATE characters SET gold = 100 * id");
        std::vector<int64_t> elig(x.ids.begin(), x.ids.begin() + n);
        const bool killerEligible = n % 2 == 1;
        const int64_t killer = killerEligible ? elig[size_t(n / 2)] : x.ids[7];
        const int64_t baseExp = 21 + 1000 * n, baseGold = 1000 + n;  // gold % n != 0 for every n > 1
        const int64_t mon = 20;
        const uint64_t ent = 7000 + uint64_t(n);
        if (!Spawn(x, ent)) { Check(false, "n" + std::to_string(n) + "/spawn"); continue; }
        // Expected values from the independent model, computed BEFORE the commit.
        std::map<int64_t, Exp16KillReceipt::After> want;
        std::map<int64_t, int64_t> wantExp, wantGold;
        const auto curve = Exp16Migration::BuildNewCurve();
        for (int i = 0; i < n; ++i) {
            const int64_t id = elig[size_t(i)];
            wantExp[id] = ModelExp(baseExp, n, mon, I1(h, "SELECT level FROM characters WHERE id = " + S(id)));
            wantGold[id] = baseGold / n + (i < baseGold % n ? 1 : 0);
        }
        if (!killerEligible) { wantExp[killer] = 0; wantGold[killer] = 0; }
        for (const auto& kv : wantExp) want[kv.first] = Exp16KillReceipt::Compute(curve, PreOf(h, kv.first), kv.second, wantGold[kv.first]).after;
        const std::string outsider = RowOf(h, killerEligible ? x.ids[7] : x.ids[6]);
        std::vector<std::pair<char, int64_t>> trace;
        x.s->SetLockTraceForTests([&](char k, int64_t id) { trace.push_back({k, id}); });
        const KillPartyRequest rq = Req(x, 1, ent, killer, elig, baseExp, baseGold, mon);
        auto r = x.s->CommitKillParty16(x.f, x.seq, rq);
        const std::string tag = "n" + std::to_string(n) + (killerEligible ? "/killer-eligible" : "/killer-not-eligible");
        Check(Ok(r) && V(r).status == PartyKillStatus::Committed, tag + "/committed", Ok(r) ? "" : ToString(Err(r)));
        if (!Ok(r) || V(r).status != PartyKillStatus::Committed) continue;
        x.seq = V(r).seq;
        bool rowsOk = V(r).lines.size() == want.size();
        int64_t goldSum = 0;
        for (const auto& l : V(r).lines) {
            const auto& w = want[l.characterId];
            rowsOk = rowsOk && l.expIntended == wantExp[l.characterId] && l.goldIntended == wantGold[l.characterId] &&
                     l.after.levelAfter == w.levelAfter && l.after.expAfter == w.expAfter && l.after.goldAfter == w.goldAfter &&
                     l.after.dataVersionAfter == w.dataVersionAfter &&
                     RowOf(h, l.characterId) == S(w.levelAfter) + "," + S(w.expAfter) + "," + S(w.goldAfter) + "," + S(w.dataVersionAfter);
            goldSum += l.goldApplied;
        }
        Check(rowsOk, tag + "/every-row-equals-independent-model");
        Check(goldSum == baseGold, tag + "/gold-split-sums-to-base");
        Check(I1(h, "SELECT count(*) FROM world_kill_awards WHERE entity_id = " + S(int64_t(ent))) == int64_t(want.size()) &&
                  I1(h, "SELECT eligible_n FROM world_kill_party WHERE entity_id = " + S(int64_t(ent))) == n &&
                  I1(h, "SELECT count(*) FROM world_kill_awards WHERE entity_id = " + S(int64_t(ent)) + " AND role = 2") == (killerEligible ? 0 : 1),
              tag + "/receipts");
        Check(RowOf(h, killerEligible ? x.ids[7] : x.ids[6]) == outsider || (!killerEligible && n == 7), tag + "/outsider-untouched");
        // Lock trace: all characters rows ascending, then all leases ascending (grouped, never interleaved).
        bool traceOk = trace.size() == 2 * want.size();
        size_t i = 0;
        for (const auto& kv : want) { traceOk = traceOk && trace[i] == std::make_pair('c', kv.first); ++i; }
        for (const auto& kv : want) { traceOk = traceOk && trace[i] == std::make_pair('l', kv.first); ++i; }
        Check(traceOk, tag + "/lock-order-grouped-ascending");
        // Replay by the same RequestId: Replayed + mustReload, nothing granted twice, historical = stored receipts.
        const std::string after = StateOf(h);
        auto rp = x.s->CommitKillParty16(x.f, x.seq, rq);
        Check(Ok(rp) && V(rp).status == PartyKillStatus::Replayed && V(rp).mustReload && V(rp).lines.empty() &&
                  V(rp).historical.size() == want.size() && StateOf(h) == after,
              tag + "/replay-grants-nothing-twice");
        // A retry with refreshed fences (data_version moved on) is the SAME request: still Replayed, not re-applied.
        auto rq2 = Req(x, 1, ent, killer, elig, baseExp, baseGold, mon);
        rq2.awards = rq.awards;  // same plan; only fences differ
        for (auto& l : rq2.awards) l.fence = FenceOf(h, l.characterId);
        rq2.base.actor = FenceOf(h, killer);
        for (auto& l : rq2.awards) if (l.characterId == killer) l.fence = rq2.base.actor;
        auto rp2 = x.s->CommitKillParty16(x.f, x.seq, rq2);
        Check(Ok(rp2) && V(rp2).status == PartyKillStatus::Replayed && StateOf(h) == after, tag + "/replay-new-fences-still-replayed");
        if (n == 7) TestChecks(x);
    }
}

// ---------------- refusals: one stale member rolls back everyone ----------------
static void TestStale()
{
    Fx x;
    if (!MakeFx(x, "stale", {10, 11, 12, 13, 14, 15, 16})) { Check(false, "stale/fixture"); return; }
    sqlite3* h = x.h();
    if (!Spawn(x, 8001)) { Check(false, "stale/spawn"); return; }
    struct Mode { const char* name; WErr want; };
    const Mode modes[] = {{"lease-other-owner", WErr::ActorNotOwner}, {"lease-expired", WErr::ActorLeaseExpired},
                          {"lease-missing", WErr::ActorNotOwner}, {"data-version-moved", WErr::ActorVersionMismatch},
                          {"level-moved", WErr::ActorVersionMismatch}};
    uint64_t req = 10;
    for (const auto& m : modes) {
        for (size_t idx = 0; idx < x.ids.size(); ++idx) {
            const int64_t victim = x.ids[idx];
            const KillPartyRequest rq = Req(x, ++req, 8001, x.ids[0], x.ids, 7000, 701, 14);
            const std::string mode = m.name;
            if (mode == "lease-other-owner") Exec(h, "UPDATE character_leases SET owner_node = 200 WHERE character_id = " + S(victim));
            if (mode == "lease-expired") Exec(h, "UPDATE character_leases SET expires_db_ms = 1 WHERE character_id = " + S(victim));
            if (mode == "lease-missing") Exec(h, "DELETE FROM character_leases WHERE character_id = " + S(victim));
            if (mode == "data-version-moved") Exec(h, "UPDATE characters SET data_version = data_version + 1 WHERE id = " + S(victim));
            if (mode == "level-moved") Exec(h, "UPDATE characters SET level = level + 1 WHERE id = " + S(victim));
            const std::string before = StateOf(h);
            auto r = x.s->CommitKillParty16(x.f, x.seq, rq);
            Check(Ok(r) && V(r).status == PartyKillStatus::FenceFailed && V(r).failedCharacterId == victim && V(r).failure == m.want &&
                      StateOf(h) == before,
                  std::string("stale/") + m.name + "/member" + std::to_string(idx) + "-rolls-back-everyone",
                  Ok(r) ? std::to_string(int(V(r).status)) + " " + ToString(V(r).failure) : ToString(Err(r)));
            // Restore.
            GiveLease(h, victim);
            if (mode == "level-moved") Exec(h, "UPDATE characters SET level = level - 1 WHERE id = " + S(victim));
        }
    }
    // Fresh clock before COMMIT: a member's lease expires AFTER the first lease check (temp trigger fires on that
    // member's receipt insert) -> the final re-check refuses and everything rolls back.
    {
        const int64_t victim = x.ids[5];
        Exec(h, "CREATE TEMP TRIGGER expire_mid AFTER INSERT ON main.world_kill_awards WHEN NEW.character_id = " + S(victim) +
                    " BEGIN UPDATE character_leases SET expires_db_ms = 1 WHERE character_id = " + S(victim) + "; END");
        const std::string before = StateOf(h);
        auto r = x.s->CommitKillParty16(x.f, x.seq, Req(x, ++req, 8001, x.ids[0], x.ids, 7000, 701, 14));
        Check(Ok(r) && V(r).status == PartyKillStatus::FenceFailed && V(r).failedCharacterId == victim &&
                  V(r).failure == WErr::ActorLeaseExpired && StateOf(h) == before &&
                  I1(h, "SELECT expires_db_ms FROM character_leases WHERE character_id = " + S(victim)) > 1,
              "stale/precommit-fresh-clock-recheck-rolls-back");
        Exec(h, "DROP TRIGGER temp.expire_mid");
    }
    // Control: with everything restored the same entity commits (the failed attempts consumed nothing).
    auto ok = x.s->CommitKillParty16(x.f, x.seq, Req(x, ++req, 8001, x.ids[0], x.ids, 7000, 701, 14));
    Check(Ok(ok) && V(ok).status == PartyKillStatus::Committed, "stale/control-commits-after-restore");
    if (Ok(ok) && V(ok).status == PartyKillStatus::Committed) x.seq = V(ok).seq;
}

// ---------------- conflict / unsupported / invalid / empty / caps ----------------
static void TestMisc()
{
    Fx x;
    if (!MakeFx(x, "misc", {10, 20, 30, 1000, 5})) { Check(false, "misc/fixture"); return; }
    sqlite3* h = x.h();
    const auto& id = x.ids;
    // Conflict: same RequestId, different plan (one member fewer). Never re-keyed by the store; nothing written.
    if (!Spawn(x, 9001)) { Check(false, "misc/spawn"); return; }
    const KillPartyRequest a = Req(x, 1, 9001, id[0], {id[0], id[1], id[2]}, 500, 90, 20);
    auto ca = x.s->CommitKillParty16(x.f, x.seq, a);
    Check(Ok(ca) && V(ca).status == PartyKillStatus::Committed, "misc/first-commit");
    if (Ok(ca)) x.seq = V(ca).seq;
    std::string before = StateOf(h);
    auto cb = x.s->CommitKillParty16(x.f, x.seq, Req(x, 1, 9001, id[0], {id[0], id[1]}, 500, 90, 20));
    Check(Ok(cb) && V(cb).status == PartyKillStatus::Conflict && StateOf(h) == before, "misc/same-id-other-plan-Conflict");
    auto cl = x.s->CommitKillParty16(x.f, x.seq, Req(x, 1, 9001, id[0], {id[0], id[1], id[2]}, 500, 90, 21));
    Check(Ok(cl) && V(cl).status == PartyKillStatus::Conflict && StateOf(h) == before, "misc/same-id-other-monster-level-Conflict");
    KillRequest plain = a.base;
    plain.actor = FenceOf(h, id[0]);
    auto pk = x.s->CommitKill(x.f, x.seq, plain);
    Check(Err(pk) == WErr::Conflict && StateOf(h) == before, "misc/party-id-reused-by-plain-kill-Conflict");
    // Durable mode: Unsupported, nothing written.
    if (!Spawn(x, 9002)) { Check(false, "misc/spawn2"); return; }
    before = StateOf(h);
    auto d = Req(x, 2, 9002, id[0], {id[0]}, 10, 1, 5);
    d.mode = uint8_t(PartyAwardMode::Durable);
    d.partyId = 3; d.expectedPartyGeneration = 4;
    auto du = x.s->CommitKillParty16(x.f, x.seq, d);
    Check(Ok(du) && V(du).status == PartyKillStatus::Unsupported && StateOf(h) == before, "misc/durable-Unsupported");
    // Forged plan (double floor), unsorted lines, foreign mode: InvalidInput before any write.
    auto forged = Req(x, 3, 9002, id[0], {id[0], id[1]}, 21, 0, 11);
    forged.awards[0].expIntended -= 1;
    Check(Err(x.s->CommitKillParty16(x.f, x.seq, forged)) == WErr::InvalidInput && StateOf(h) == before, "misc/forged-line-InvalidInput");
    auto uns = Req(x, 4, 9002, id[0], {id[0], id[1]}, 21, 0, 11);
    std::swap(uns.awards[0], uns.awards[1]);
    Check(Err(x.s->CommitKillParty16(x.f, x.seq, uns)) == WErr::InvalidInput && StateOf(h) == before, "misc/unsorted-InvalidInput");
    // Empty eligible set: the killer gets ALL the gold and no EXP (user decision); role 3 receipt.
    const auto preK = PreOf(h, id[4]);
    auto em = x.s->CommitKillParty16(x.f, x.seq, Req(x, 5, 9002, id[4], {}, 500, 77, 5));
    Check(Ok(em) && V(em).status == PartyKillStatus::Committed && V(em).lines.size() == 1 && V(em).lines[0].goldApplied == 77 &&
              V(em).lines[0].expApplied == 0 && I1(h, "SELECT gold FROM characters WHERE id = " + S(id[4])) == preK.gold + 77 &&
              I1(h, "SELECT exp FROM characters WHERE id = " + S(id[4])) == preK.exp &&
              I1(h, "SELECT role FROM world_kill_awards WHERE entity_id = 9002") == 3 &&
              I1(h, "SELECT eligible_n FROM world_kill_party WHERE entity_id = 9002") == 0,
          "misc/empty-eligible-killer-gets-gold-no-exp");
    if (Ok(em)) x.seq = V(em).seq;
    // Caps: gold at UINT32_MAX - 4 receives 5 of its share 10 (the rest is NOT moved); EXP at level 1000 near INT64_MAX.
    if (!Spawn(x, 9003)) { Check(false, "misc/spawn3"); return; }
    Exec(h, "UPDATE characters SET gold = 4294967290 WHERE id = " + S(id[1]));
    Exec(h, "UPDATE characters SET exp = 9223372036854775800 WHERE id = " + S(id[3]));
    const int64_t g2 = I1(h, "SELECT gold FROM characters WHERE id = " + S(id[2]));
    auto cp = x.s->CommitKillParty16(x.f, x.seq, Req(x, 6, 9003, id[1], {id[1], id[2], id[3]}, 3000000, 30, 1000));
    bool capOk = Ok(cp) && V(cp).status == PartyKillStatus::Committed && V(cp).lines.size() == 3;
    if (capOk) {
        const auto& l = V(cp).lines;
        capOk = l[0].goldIntended == 10 && l[0].goldApplied == 5 && l[0].after.goldAfter == 4294967295LL &&
                l[1].goldApplied == 10 && I1(h, "SELECT gold FROM characters WHERE id = " + S(id[2])) == g2 + 10 &&
                l[2].expIntended > 7 && l[2].expApplied == 7 && l[2].after.expCapped == 1 &&
                l[2].after.expAfter == (std::numeric_limits<int64_t>::max)() &&
                I1(h, "SELECT gold_intended - gold_applied FROM world_kill_awards WHERE entity_id = 9003 AND character_id = " + S(id[1])) == 5;
        if (!capOk)
            std::printf("  caps: g %lld/%lld exp %lld/%lld capped %lld after %lld\n", (long long)l[0].goldIntended, (long long)l[0].goldApplied,
                        (long long)l[2].expIntended, (long long)l[2].expApplied, (long long)l[2].after.expCapped, (long long)l[2].after.expAfter);
    }
    Check(capOk, "misc/caps-gold-u32-and-exp-int64-recorded-not-moved");
    if (Ok(cp)) x.seq = V(cp).seq;
    // Death never deducts: a zero-EXP monster leaves EXP untouched (never negative).
    if (!Spawn(x, 9004)) { Check(false, "misc/spawn4"); return; }
    const auto p0 = PreOf(h, id[0]);
    auto z = x.s->CommitKillParty16(x.f, x.seq, Req(x, 7, 9004, id[0], {id[0]}, 0, 0, 5));
    Check(Ok(z) && V(z).status == PartyKillStatus::Committed && I1(h, "SELECT exp FROM characters WHERE id = " + S(id[0])) == p0.exp,
          "misc/zero-exp-never-deducts");
}

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string base = argc > 1 ? argv[1] : ".";
    g_dir = base + "/party17_" + std::to_string(MMO_GETPID());
    std::error_code ec;
    fs::create_directories(fs::u8path(g_dir), ec);
    {
        deploy::LockStatus st = deploy::LockStatus::Error;
        auto probe = Lock(g_dir + "/probe.db", deploy::LockMode::Exclusive, &st);
        if (!probe && st == deploy::LockStatus::Unsupported) {
            std::printf("NOT TESTED: deployment lock unsupported on this file system (%s); run on Windows / local FS\n", g_dir.c_str());
            probe.reset();
            fs::remove_all(fs::u8path(g_dir), ec);
            return 77;
        }
    }
    TestMigration();
    TestQuiescence();
    TestCommitN();
    TestStale();
    TestMisc();
    std::printf("party17_sqlite_store_tests: %d passed, %d failed\n", g_pass, g_fail);
    if (g_fail == 0) fs::remove_all(fs::u8path(g_dir), ec);
    else std::printf("kept fixtures in %s\n", g_dir.c_str());
    return g_fail == 0 ? 0 : 1;
}
