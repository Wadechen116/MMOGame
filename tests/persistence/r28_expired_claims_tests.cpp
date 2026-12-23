// R-28 option (b): --invalidate-expired-claims on mmo_exp16_upgrade (15 -> 16) and mmo_party17_upgrade (16 -> 17),
// SQLite and PostgreSQL. Contract: build-reports/r28-quiescence-design-20261223/DECISION-ADDENDUM.md.
//   r28_expired_claims_tests pure               - claims::Evaluate unit cases (every guard, both directions)
//   r28_expired_claims_tests sqlite <work dir>  - real files, real deployment locks, tickets made by the REAL
//                                                 SqliteGameStore Issue/Claim/Release APIs (the r28 RESULT.md
//                                                 reproduction); fixtures in <work dir>/r28_<pid>/, removed on pass
//   r28_expired_claims_tests pg                 - real PostgreSQL on private schemas mmo_test_r28_<pid>_<n>, tickets
//                                                 by the REAL PgGameStore; needs MMO_PG_CONNINFO, else 77 NOT TESTED
// Time: the r28 reproduction waited 40 s. Most cases age the stranded ticket with a raw, explicit DB-clock shift of
// its timestamps (issued/expires and/or claimed/finalize_by and/or the claim lease expiry) so every case is
// deterministic; one case per backend waits the real 30 s finalize window with no shift at all.
// Mutants: a build with -DMMO_R28_MUTANT=1..10 must FAIL (pure catches 1-8 and 10, sqlite/pg catch 1-10).
// Ticket ids: every CLI outcome (dry run, success, refusal, unknown) must print the exact id set on its own line.
#ifdef _WIN32
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "CappedOpen.h"
#include "Crypto.h"
#include "DeployLock.h"
#include "ExpiredClaimPolicy.h"
#include "Exp16UpgradeCli.h"
#include "Party17UpgradeCli.h"
#include "Persistence.h"
#include "SqliteGameStore.h"
#include "sqlite3.h"
#ifdef MMO_R28_HAVE_PG
#include "PgCappedOpen.h"
#include "PgConn.h"
#include "PgExp16Upgrade.h"
#include "PgGameStore.h"
#include "PgParty17Upgrade.h"
#include "PgWorldStore.h"
#endif

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <process.h>
#define MMO_GETPID _getpid
#else
#include <unistd.h>
#define MMO_GETPID getpid
#endif

using namespace mmo;
using namespace mmo::persist;
namespace fs = std::filesystem;
namespace cl = mmo::persist::claims;
namespace e16 = mmo::tools::exp16cli;
namespace p17 = mmo::tools::party17cli;
using offline::OfflineStatus;

static int g_pass = 0, g_fail = 0;
static void Check(bool ok, const std::string& name, const std::string& detail = "")
{
    if (ok) { ++g_pass; std::printf("PASS: %s\n", name.c_str()); }
    else { ++g_fail; std::printf("FAIL: %s\n----- detail -----\n%s\n------------------\n", name.c_str(), detail.c_str()); }
    std::fflush(stdout);
}
static bool Has(const std::string& s, const std::string& x) { return s.find(x) != std::string::npos; }

// The expected console line, built independently of claims::TicketIdLine. `ids` must be given in sorted order.
static std::string IdLine(const std::string& label, const std::vector<std::string>& ids)
{
    std::string s = "  expired-claim ticket ids " + label + ": " + std::to_string(ids.size()) + " [";
    for (std::size_t i = 0; i < ids.size(); ++i) s += (i ? "," : "") + ids[i];
    return s + "]\n";
}

// PostgreSQL result -> console mapping of both CLIs (no server): the exact ids on every outcome.
template <class View, class Map>
static void PgMappingIds(const std::string& cli, Map map)
{
    const std::vector<std::string> ids{std::string(32, 'a'), std::string(32, 'b')};
    auto run = [&](const View& v, int& code) {
        std::ostringstream o;
        code = map(v, o);
        return o.str();
    };
    int code = 0;
    View u;
    u.outcome = View::Unknown;
    u.claimsScanned = true;
    u.claimedTickets = ids;
    u.invalidatedClaims = {ids[1], ids[0]};  // printed sorted
    std::string out = run(u, code);
    Check(code == 40 && Has(out, IdLine("unknown-expected-invalidated", ids)), cli + "-map-unknown-exact-ids", out);
    View z;
    z.outcome = View::Unknown;
    out = run(z, code);
    Check(code == 40 && Has(out, IdLine("unknown-expected-invalidated", {})), cli + "-map-unknown-zero-tickets", out);
    View bad = u;
    bad.outcome = View::Committed;  // ok == false, not poisoned: inconsistent report -> 40
    out = run(bad, code);
    Check(code == 40 && Has(out, IdLine("unknown-expected-invalidated", ids)), cli + "-map-inconsistent-commit-exact-ids", out);
    View poisoned = bad;
    poisoned.connectionPoisoned = true;
    out = run(poisoned, code);
    Check(code == 30 && Has(out, IdLine("invalidated", ids)), cli + "-map-committed-cleanup-failed-exact-ids", out);
    View ref = u;
    ref.outcome = View::NotCommitted;
    ref.invalidatedClaims.clear();
    out = run(ref, code);
    Check(code == 50 && Has(out, IdLine("not-invalidated", ids)), cli + "-map-refusal-exact-ids", out);
}

// ============================================================================================== pure policy
static cl::ClaimedTicket GoodTicket(int64_t now, const std::string& id = "aa")
{
    cl::ClaimedTicket t;
    t.transferIdHex = id;
    t.characterId = 7;
    t.claimedDbMs = now - 60000;
    t.finalizeByDbMs = now - 30000;
    t.expiresDbMs = now - 50000;
    t.attemptOk = true;
    t.claimNode = 2; t.claimBoot = 2; t.claimEpoch = 3;
    t.leaseExists = true;
    t.leaseNode = 2; t.leaseBoot = 2; t.leaseEpoch = 3; t.leaseExpiresDbMs = 0;  // released
    return t;
}
static int MainPure()
{
    const int64_t now = 1'800'000'000'000;
    auto eval = [&](std::vector<cl::ClaimedTicket> v, int64_t leases = 0, int64_t issued = 0, int64_t n = 0) {
        cl::Input in;
        in.nowDbMs = n ? n : now;
        in.liveLeases = leases;
        in.liveIssued = issued;
        in.claimed = std::move(v);
        return cl::Evaluate(in);
    };
    using V = cl::Verdict;
    Check(eval({}).verdict == V::Clean, "P-empty-clean");
    {
        auto p = eval({GoodTicket(now)});
        Check(p.verdict == V::Eligible && p.eligible.size() == 1, "P-released-lease0-eligible");
    }
    {
        auto t = GoodTicket(now); t.leaseExpiresDbMs = now - 1;
        Check(eval({t}).verdict == V::Eligible, "P-expired-matching-lease-eligible");
    }
    {
        auto t = GoodTicket(now); t.leaseExpiresDbMs = now;  // equality = not live (expires > now is live)
        Check(eval({t}).verdict == V::Eligible, "P-lease-expiry-equal-now-not-live");
    }
    {
        auto t = GoodTicket(now); t.expiresDbMs = now + 1;
        Check(eval({t}).verdict == V::Blocked, "P-ttl-not-passed-blocked");  // mutant 1
        t.expiresDbMs = now;
        Check(eval({t}).verdict == V::Eligible, "P-ttl-equal-now-passed");
    }
    {
        auto t = GoodTicket(now); t.finalizeByDbMs = now + 1;
        Check(eval({t}).verdict == V::Blocked, "P-finalize-by-not-passed-blocked");  // mutant 2
    }
    Check(eval({GoodTicket(now)}, 1).verdict == V::Blocked, "P-global-live-lease-blocked");    // mutant 3
    Check(eval({}, 1).verdict == V::Blocked, "P-global-live-lease-no-claims-blocked");
    Check(eval({GoodTicket(now)}, 0, 1).verdict == V::Blocked, "P-live-issued-blocked");        // mutant 4
    {
        auto t = GoodTicket(now); t.leaseEpoch = 4;
        Check(eval({t}).verdict == V::Integrity, "P-fence-epoch-mismatch-integrity");  // mutant 5
        t = GoodTicket(now); t.leaseNode = 9;
        Check(eval({t}).verdict == V::Integrity, "P-fence-node-mismatch-integrity");
        t = GoodTicket(now); t.leaseBoot = 9;
        Check(eval({t}).verdict == V::Integrity, "P-fence-boot-mismatch-integrity");
    }
    {
        auto t = GoodTicket(now); t.attemptOk = false;
        Check(eval({t}).verdict == V::Integrity, "P-attempt-missing-integrity");  // mutant 6
        t = GoodTicket(now); t.claimEpoch = 0; t.leaseEpoch = 0;
        Check(eval({t}).verdict == V::Integrity, "P-claim-epoch0-integrity");
        t = GoodTicket(now); t.finalizeByDbMs = t.claimedDbMs - 1;
        Check(eval({t}).verdict == V::Integrity, "P-finalize-before-claim-integrity");
        t = GoodTicket(now); t.claimedDbMs = 0;
        Check(eval({t}).verdict == V::Integrity, "P-claimed0-integrity");
    }
    {
        auto t = GoodTicket(now); t.leaseExists = false;
        Check(eval({t}).verdict == V::Integrity, "P-missing-lease-integrity");  // mutant 7
    }
    {
        auto t = GoodTicket(now); t.leaseExpiresDbMs = now + 5000;  // live matching claim lease, counted 0 globally here
        Check(eval({t}).verdict == V::Blocked, "P-matching-claim-lease-live-blocked");  // mutant 8
    }
    {
        auto bad = GoodTicket(now, "bb"); bad.finalizeByDbMs = now + 10;
        auto p = eval({GoodTicket(now), bad});
        Check(p.verdict == V::Blocked && p.eligible.empty(), "P-mixed-eligible-blocked-refuses-all");
        auto bad2 = GoodTicket(now, "cc"); bad2.leaseEpoch = 99;
        auto q = eval({GoodTicket(now), bad, bad2});
        Check(q.verdict == V::Integrity && q.eligible.empty(), "P-integrity-outranks-blocked");
    }
    Check(eval({GoodTicket(now)}, 0, 0, -5).verdict == V::Integrity, "P-nonpositive-clock-integrity");
    {
        cl::Input in; in.nowDbMs = now; in.claimed = {GoodTicket(now, "abcd")};
        auto p = cl::Evaluate(in);
        Check(Has(p.Summary(in), "eligible: ticket abcd") && Has(p.Summary(in), "verdict=Eligible"), "P-summary-lists-eligible", p.Summary(in));
    }
    PgMappingIds<e16::PgResultView>("exp16", [](const e16::PgResultView& v, std::ostream& o) { return e16::MapPgResult(v, o); });
    PgMappingIds<p17::PgView>("party17", [](const p17::PgView& v, std::ostream& o) { return p17::MapPgResult(v, o); });
    std::printf("SUMMARY: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}

// ============================================================================================== SQLite
static std::string g_dir;
static int g_seq = 0;
static std::string NewPath(const std::string& tag) { return g_dir + "/" + tag + "_" + std::to_string(++g_seq) + ".db"; }
static bool Exists(const std::string& p) { std::error_code ec; return fs::exists(fs::u8path(p), ec); }
static std::string Bytes(const std::string& p)
{
    std::ifstream in(fs::u8path(p), std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}
static std::string Sha(const std::string& p)
{
    const std::string b = Bytes(p);
    auto d = crypto::Sha256(reinterpret_cast<const uint8_t*>(b.data()), b.size());
    return crypto::ToHex(d.data(), d.size());
}
static std::string Listing()
{
    std::set<std::string> names;
    for (const auto& e : fs::directory_iterator(fs::u8path(g_dir))) names.insert(e.path().filename().u8string());
    std::string s;
    for (const auto& n : names) s += n + "\n";
    return s;
}
// Folds any WAL content into the main file and closes (the last close removes -wal/-shm). Logical content is
// unchanged, so a write by the code under test still shows up as a different main-file hash.
static void Settle(const std::string& p)
{
    sqlite3* h = nullptr;
    if (sqlite3_open_v2(p.c_str(), &h, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK) {
        sqlite3_busy_timeout(h, 5000);
        sqlite3_exec(h, "PRAGMA wal_checkpoint(TRUNCATE)", nullptr, nullptr, nullptr);
    }
    sqlite3_close_v2(h);
}
// Whole-file evidence: db sha + sidecars + directory listing (after Settle).
static std::string Snapshot(const std::string& p)
{
    Settle(p);
    std::string s = Sha(p);
    for (const char* sfx : {"-wal", "-shm", "-journal"}) s += Exists(p + sfx) ? std::string("|1") + sfx : std::string("|0") + sfx;
    return s + "#" + Listing();
}

struct Raw {
    sqlite3* h = nullptr;
    explicit Raw(const std::string& p, bool ro = false)
    {
        sqlite3_open_v2(p.c_str(), &h, ro ? SQLITE_OPEN_READONLY : SQLITE_OPEN_READWRITE, nullptr);
        sqlite3_busy_timeout(h, 5000);
    }
    ~Raw() { sqlite3_close_v2(h); }
    std::string Exec(const std::string& sql)
    {
        char* err = nullptr;
        int rc = sqlite3_exec(h, sql.c_str(), nullptr, nullptr, &err);
        std::string m = rc == SQLITE_OK ? "" : (err ? err : "error");
        sqlite3_free(err);
        return m;
    }
    std::string Text(const std::string& sql)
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
    // Every row of `table` (ORDER BY rowid), every column except `skip`, typed + quoted.
    std::string Dump(const std::string& table, const std::set<std::string>& skip = {})
    {
        sqlite3_stmt* s = nullptr;
        std::string out;
        if (sqlite3_prepare_v2(h, ("SELECT * FROM " + table + " ORDER BY rowid").c_str(), -1, &s, nullptr) != SQLITE_OK)
            return "<prepare " + table + " failed>";
        while (sqlite3_step(s) == SQLITE_ROW) {
            for (int i = 0; i < sqlite3_column_count(s); ++i) {
                const std::string n = sqlite3_column_name(s, i);
                if (skip.count(n)) continue;
                const int ty = sqlite3_column_type(s, i);
                out += n + ":" + std::to_string(ty) + "=";
                if (ty == SQLITE_BLOB) {
                    const auto* b = static_cast<const unsigned char*>(sqlite3_column_blob(s, i));
                    char buf[3];
                    for (int k = 0; k < sqlite3_column_bytes(s, i); ++k) { std::snprintf(buf, 3, "%02x", b[k]); out += buf; }
                } else if (ty != SQLITE_NULL) {
                    out += reinterpret_cast<const char*>(sqlite3_column_text(s, i));
                }
                out += "|";
            }
            out += "\n";
        }
        sqlite3_finalize(s);
        return out;
    }
};

static const std::string kId = "r28_impl_test_instance_01";
static const store::NodeIdentity kSrc{1, 1}, kDst{2, 2};

struct TicketSpec {
    uint8_t fill = 0x31;
    bool release = true;          // the target released its claim lease (GameServer session end: expiry 0)
    uint32_t leaseTtl = 3000;     // claim lease TTL
    bool ageTtl = true;           // shift issued/expires back 120 s (original ticket TTL passed)
    bool ageFinalize = true;      // shift claimed/finalize_by back 120 s (finalize window passed)
    bool ageLease = true;         // (not released) shift the claim lease expiry back 120 s
};
struct StuckTicket { std::string hex; CharacterId cid = 0; CharacterFence claimFence; TransferAttempt attempt{}; TransferId tid{}; };
struct Fixture { std::string path; int version = 0; std::vector<StuckTicket> tickets; bool ok = false; };

static std::string HexOf(const uint8_t* b, std::size_t n)
{
    std::string s;
    char buf[3];
    for (std::size_t i = 0; i < n; ++i) { std::snprintf(buf, 3, "%02x", b[i]); s += buf; }
    return s;
}

struct StoreSession { std::unique_ptr<deploy::FileDeployLock> lock; std::unique_ptr<SqliteGameStore> st; };
static StoreSession OpenStore(const std::string& p, int v)
{
    StoreSession s;
    OpenRefusal why;
    std::string d, pe;
    const DbMode m = v == 15 ? DbMode::V15 : v == 16 ? DbMode::V16 : DbMode::V17;
    auto db = OpenCappedAcquire(p, CapPolicy{m, DbIdentity::Exact(kId), false}, s.lock, why, d);
    if (!db) { std::printf("  open v%d failed: %s %s\n", v, ToString(why), d.c_str()); return s; }
    if (m == DbMode::V15) s.st = SqliteGameStore::FromCapped(std::move(db), 1000);
    else if (m == DbMode::V16) s.st = SqliteGameStore::OpenProfile(std::move(db), store::ExperienceProfile::Exp16, 1000, pe);
    else s.st = SqliteGameStore::OpenParty17(std::move(db), 1000, pe);
    if (!s.st) std::printf("  store open v%d failed: %s\n", v, pe.c_str());
    return s;
}

// The r28 RESULT.md reproduction through the real APIs: login (lease node1) -> IssueTransferTicket -> target
// ClaimTransferTicket (node2) -> no Finalize -> session end ReleaseCharacterLease(claim fence) [optional].
static Fixture MakeStuck(const std::string& tag, int version, const std::vector<TicketSpec>& specs, bool liveIssued = false)
{
    Fixture f;
    f.version = version;
    f.path = NewPath(tag);
    {
        deploy::LockStatus ls;
        std::string e;
        auto x = deploy::FileDeployLock::Acquire(f.path, deploy::LockMode::Exclusive, ls, e);
        std::unique_ptr<Database> db;
        const OfflineStatus st = x ? offline::InitFresh(f.path, *x, version, DbIdentity::Exact(kId), "r28_tests", db) : OfflineStatus::Io;
        if (st != OfflineStatus::Ok) { std::printf("  InitFresh %s: %s\n", tag.c_str(), offline::ToString(st)); return f; }
    }
    auto s = OpenStore(f.path, version);
    if (!s.st) return f;
    auto acct = s.st->CreateAccount("r28acct", "password1");
    if (!acct) { std::printf("  CreateAccount failed\n"); return f; }
    auto one = [&](const std::string& name, uint8_t fill, uint32_t ttl, CharacterId& cid, StuckTicket* out, const TicketSpec* sp) -> bool {
        auto id = s.st->CreateCharacter(acct.value(), name, 1);
        if (!id) { std::printf("  CreateCharacter %s failed\n", name.c_str()); return false; }
        cid = id.value();
        {
            Raw r(f.path);
            const std::string err = r.Exec("INSERT INTO inventory(character_id, slot, item_id, count) VALUES (" + std::to_string(cid) +
                                           ", 0, 1001, 5), (" + std::to_string(cid) + ", 1, 1002, 1);"
                                           "INSERT INTO equipment(character_id, equip_slot, item_id) VALUES (" + std::to_string(cid) + ", 0, 2001);");
            if (!err.empty()) { std::printf("  item seed failed: %s\n", err.c_str()); return false; }
        }
        auto l = s.st->AcquireCharacterLease(cid, kSrc, 600000);
        auto rec = s.st->LoadCharacter(cid);
        if (!l || !rec) { std::printf("  lease/load failed\n"); return false; }
        TransferTicketIssue t;
        t.transferId.fill(fill);
        t.ticketHash.fill(uint8_t(fill ^ 0x80));
        t.destination = {1, 2, 1};
        t.ttlMs = ttl;
        auto is = s.st->IssueTransferTicket(rec.value(), CharacterFence{cid, l.value().owner, l.value().epoch}, t);
        if (!is) { std::printf("  Issue failed: %s\n", ToString(is.error())); return false; }
        if (!out) return true;  // live issued ticket only
        TransferClaim c;
        c.ticketHash = t.ticketHash;
        c.clientAttempt.fill(uint8_t(fill + 1));
        c.destination = t.destination;
        auto cr = s.st->ClaimTransferTicket(c, kDst, sp->leaseTtl);
        if (!cr) { std::printf("  Claim failed: %s\n", ToString(cr.error())); return false; }
        out->cid = cid;
        out->tid = t.transferId;
        out->attempt = c.clientAttempt;
        out->hex = HexOf(t.transferId.data(), t.transferId.size());
        out->claimFence = CharacterFence{cid, kDst, cr.value().lease.epoch};
        if (sp->release) {
            auto rl = s.st->ReleaseCharacterLease(out->claimFence);
            if (!rl) { std::printf("  Release failed: %s\n", ToString(rl.error())); return false; }
        }
        return true;
    };
    for (std::size_t i = 0; i < specs.size(); ++i) {
        StuckTicket st;
        CharacterId cid = 0;
        if (!one("R28c" + std::to_string(i), specs[i].fill, 3000, cid, &st, &specs[i])) return f;
        f.tickets.push_back(st);
    }
    if (liveIssued) {
        CharacterId cid = 0;
        if (!one("R28issued", 0x71, 300000, cid, nullptr, nullptr)) return f;
    }
    s = StoreSession{};
    // Explicit DB-clock aging (see the header): only timestamps, never state / fences.
    {
        Raw r(f.path);
        for (std::size_t i = 0; i < specs.size(); ++i) {
            const auto& sp = specs[i];
            const std::string w = " WHERE transfer_id = X'" + f.tickets[i].hex + "'";
            std::string err;
            if (sp.ageTtl) err += r.Exec("UPDATE transfer_tickets SET issued_db_ms = issued_db_ms - 120000, expires_db_ms = expires_db_ms - 120000" + w);
            if (sp.ageFinalize) err += r.Exec("UPDATE transfer_tickets SET claimed_db_ms = claimed_db_ms - 120000, finalize_by_db_ms = finalize_by_db_ms - 120000" + w);
            if (!sp.release && sp.ageLease)
                err += r.Exec("UPDATE character_leases SET expires_db_ms = expires_db_ms - 120000 WHERE character_id = " + std::to_string(f.tickets[i].cid));
            if (!err.empty()) { std::printf("  aging failed: %s\n", err.c_str()); return f; }
        }
    }
    Settle(f.path);
    f.ok = true;
    return f;
}

struct Run { int code = -1; std::string out, err; };
static Run Cli(int version, std::vector<std::string> args)
{
    Run r;
    std::ostringstream o, e;
    r.code = version == 15 ? e16::RunExp16UpgradeCli(args, o, e) : p17::RunParty17UpgradeCli(args, o, e);
    r.out = o.str();
    r.err = e.str();
    return r;
}
static std::vector<std::string> UpArgs(const std::string& db, const std::string& backup, bool flag)
{
    std::vector<std::string> a{"--backend", "sqlite", "--db", db, "--backup-out", backup, "--i-have-stopped-all-servers"};
    if (flag) a.push_back("--invalidate-expired-claims");
    return a;
}
static std::vector<std::string> DryArgs(const std::string& db, bool flag)
{
    std::vector<std::string> a{"--backend", "sqlite", "--db", db, "--dry-run"};
    if (flag) a.push_back("--invalidate-expired-claims");
    return a;
}
static std::string UserVersion(const std::string& p) { Raw r(p, true); return r.Text("PRAGMA user_version"); }
static std::string TicketState(const std::string& p, const std::string& hex)
{
    Raw r(p, true);
    return r.Text("SELECT state FROM transfer_tickets WHERE transfer_id = X'" + hex + "'");
}
static int64_t DbNow(const std::string& p)
{
    Raw r(p, true);
    return std::atoll(r.Text("SELECT CAST(unixepoch('subsec') * 1000 AS INTEGER)").c_str());
}

struct RowImage { std::string chars, chars16, inv, eq, leases, tickets, ticketsFull, applied, party; };
static RowImage Image(const std::string& p)
{
    Raw r(p, true);
    RowImage m;
    m.chars = r.Dump("characters");
    m.chars16 = r.Dump("characters", {"exp", "data_version", "exp_curve_version"});
    m.inv = r.Dump("inventory");
    m.eq = r.Dump("equipment");
    m.leases = r.Dump("character_leases");
    m.tickets = r.Dump("transfer_tickets", {"state", "ended_db_ms"});
    m.ticketsFull = r.Dump("transfer_tickets");
    m.applied = r.Dump("character_applied_ops");
    m.party = r.Dump("party_auth_presence") + r.Dump("party_auth_members") + r.Dump("party_auth_sessions");
    return m;
}

static void SqliteVersionSuite(int v)
{
    const std::string V = "v" + std::to_string(v) + "-";
    const std::string target = std::to_string(v + 1);
    const std::string from = std::to_string(v);

    // ---- main case: one stranded claim (released lease 0), default refusal, dry runs, opt-in success, rerun 10.
    Fixture f = MakeStuck(V + "main", v, {TicketSpec{}});
    Check(f.ok && TicketState(f.path, f.tickets[0].hex) == "1", V + "fixture-stuck-claimed-state1");
    if (!f.ok) return;
    {   // The stranded claim cannot finish or be re-claimed by the old target (r28 RESULT.md §2), before any upgrade.
        auto s = OpenStore(f.path, v);
        const StuckTicket& t = f.tickets[0];
        auto fz = s.st ? s.st->FinalizeTransferClaim(t.tid, t.attempt, t.claimFence) : Result<Unit>(Error::Io);
        TransferClaim c;
        c.ticketHash.fill(uint8_t(0x31 ^ 0x80));
        c.clientAttempt = t.attempt;
        c.destination = {1, 2, 1};
        auto rc = s.st ? s.st->ClaimTransferTicket(c, kDst, 3000) : Result<TransferClaimResult>(Error::Io);
        Check(!fz.ok() && !rc.ok(), V + "stuck-finalize-and-reclaim-refused-before",
              std::string(fz.ok() ? "finalize ok" : ToString(fz.error())) + " / " + (rc.ok() ? "claim ok" : ToString(rc.error())));
    }
    Check(TicketState(f.path, f.tickets[0].hex) == "1", V + "still-state1-after-failed-finalize");
    const RowImage pre = Image(f.path);
    const std::string s0 = Snapshot(f.path);
    {
        Run r = Cli(v, UpArgs(f.path, f.path + ".bak-noflag", false));
        Check(r.code == 20 && Snapshot(f.path) == s0 && !Exists(f.path + ".bak-noflag"), V + "no-flag-exit-20-nothing-written",
              r.out + "\nbefore " + s0 + "\nafter  " + Snapshot(f.path));
        Run d = Cli(v, DryArgs(f.path, false));
        Check(d.code == 20 && Snapshot(f.path) == s0 && Has(d.out, "eligible: ticket " + f.tickets[0].hex) && Has(d.out, "NOT enabled"),
              V + "dry-run-no-flag-20-lists-eligible", d.out);
        Run df = Cli(v, DryArgs(f.path, true));
        Check(df.code == 0 && Snapshot(f.path) == s0 && Has(df.out, "eligible: ticket " + f.tickets[0].hex) && Has(df.out, "NOT EXECUTED"),
              V + "dry-run-flag-0-lists-eligible-not-executed", df.out);
    }
    const int64_t before = DbNow(f.path);
    Run ok = Cli(v, UpArgs(f.path, f.path + ".bak", true));
    const RowImage post = Image(f.path);
    Check(ok.code == 0 && UserVersion(f.path) == target && Has(ok.out, f.tickets[0].hex), V + "flag-exit-0-migrated", ok.out);
    Check(TicketState(f.path, f.tickets[0].hex) == "3", V + "flag-ticket-state3");
    {
        Raw r(f.path, true);
        const int64_t ended = std::atoll(r.Text("SELECT ended_db_ms FROM transfer_tickets WHERE transfer_id = X'" + f.tickets[0].hex + "'").c_str());
        Check(ended >= before && ended <= DbNow(f.path), V + "flag-ended-is-db-now", std::to_string(ended) + " vs " + std::to_string(before));
    }
    Check(post.tickets == pre.tickets, V + "flag-other-ticket-columns-unchanged", pre.tickets + "\n" + post.tickets);
    Check(post.leases == pre.leases, V + "flag-lease-rows-byte-identical", pre.leases + "\n" + post.leases);
    Check(post.inv == pre.inv && post.eq == pre.eq && !pre.inv.empty() && !pre.eq.empty(), V + "flag-item-rows-byte-identical");
    Check(post.applied == pre.applied && post.party == pre.party, V + "flag-receipt-and-party-rows-unchanged");
    if (v == 16) Check(post.chars == pre.chars, V + "flag-character-rows-byte-identical", pre.chars + "\n" + post.chars);
    else Check(post.chars16 == pre.chars16, V + "flag-character-rows-identical-except-exp16-migration-columns", pre.chars16 + "\n" + post.chars16);
    Check(Exists(f.path + ".bak") && TicketState(f.path + ".bak", f.tickets[0].hex) == "1" && UserVersion(f.path + ".bak") == from,
          V + "verified-backup-is-pre-invalidation");
    {   // After: both finalize paths of the old claim stay impossible; the ticket stays 3.
        auto s = OpenStore(f.path, v + 1);
        const StuckTicket& t = f.tickets[0];
        auto fz = s.st ? s.st->FinalizeTransferClaim(t.tid, t.attempt, t.claimFence) : Result<Unit>(Error::Io);
        Check(s.st && !fz.ok(), V + "after-gamestore-finalize-refused", fz.ok() ? "ok" : ToString(fz.error()));
    }
    Check(TicketState(f.path, f.tickets[0].hex) == "3", V + "after-still-state3");
    {
        const std::string s1 = Snapshot(f.path);
        Run again = Cli(v, UpArgs(f.path, f.path + ".bak2", true));
        Check(again.code == 10 && Snapshot(f.path) == s1 && !Exists(f.path + ".bak2"), V + "rerun-flag-exit-10-no-writes", again.out);
        Run dagain = Cli(v, DryArgs(f.path, true));
        Check(dagain.code == 10 && Snapshot(f.path) == s1, V + "rerun-dry-run-10", dagain.out);
    }

    // ---- finalize_by not yet passed (TTL passed, lease released) -> 20, nothing written.
    {
        TicketSpec sp; sp.ageFinalize = false;
        Fixture g = MakeStuck(V + "fin", v, {sp});
        const std::string sg = Snapshot(g.path);
        Run d = Cli(v, DryArgs(g.path, true));
        Run r = Cli(v, UpArgs(g.path, g.path + ".bak", true));
        Check(g.ok && d.code == 20 && Has(d.out, "finalize_by not passed"), V + "finalize-by-live-dry-run-20-lists-blocker", d.out);
        Check(g.ok && r.code == 20 && TicketState(g.path, g.tickets[0].hex) == "1" && UserVersion(g.path) == from &&
                  !Exists(g.path + ".bak"), V + "finalize-by-live-exit-20-unchanged", r.out);
        (void)sg;
    }
    // ---- ticket TTL not passed but finalize_by passed -> 20.
    {
        TicketSpec sp; sp.ageTtl = false;
        Fixture g = MakeStuck(V + "ttl", v, {sp});
        { Raw r(g.path); r.Exec("UPDATE transfer_tickets SET expires_db_ms = expires_db_ms + 600000 WHERE state = 1"); }
        Run r = Cli(v, UpArgs(g.path, g.path + ".bak", true));
        Check(g.ok && r.code == 20 && TicketState(g.path, g.tickets[0].hex) == "1" && UserVersion(g.path) == from,
              V + "ticket-ttl-live-exit-20-unchanged", r.out);
    }
    // ---- live matching claim lease (not released, not aged) -> 20.
    {
        TicketSpec sp; sp.release = false; sp.ageLease = false; sp.leaseTtl = 600000;
        Fixture g = MakeStuck(V + "lease", v, {sp});
        const std::string sg = Snapshot(g.path);
        Run r = Cli(v, UpArgs(g.path, g.path + ".bak", true));
        Check(g.ok && r.code == 20 && Snapshot(g.path) == sg, V + "live-claim-lease-exit-20-nothing-written", r.out);
    }
    // ---- expired (not released) matching claim lease -> eligible.
    {
        TicketSpec sp; sp.release = false;
        Fixture g = MakeStuck(V + "expl", v, {sp});
        Run r = Cli(v, UpArgs(g.path, g.path + ".bak", true));
        Check(g.ok && r.code == 0 && TicketState(g.path, g.tickets[0].hex) == "3" && UserVersion(g.path) == target,
              V + "expired-claim-lease-exit-0", r.out);
    }
    // ---- live lease of another character (global) -> 20.
    {
        Fixture g = MakeStuck(V + "glease", v, {TicketSpec{}});
        {
            Raw r(g.path);
            r.Exec("INSERT INTO characters(account_id, name, class_id, level) SELECT account_id, 'Other', 1, 1 FROM characters LIMIT 1");
            r.Exec("INSERT INTO character_leases(character_id, owner_node, owner_boot, epoch, expires_db_ms) SELECT id, 5, 5, 1,"
                   " CAST(unixepoch('subsec') * 1000 AS INTEGER) + 600000 FROM characters WHERE name = 'Other'");
        }
        const std::string sg = Snapshot(g.path);
        Run r = Cli(v, UpArgs(g.path, g.path + ".bak", true));
        Check(g.ok && r.code == 20 && Snapshot(g.path) == sg, V + "global-live-lease-exit-20-nothing-written", r.out);
    }
    // ---- live issued ticket -> 20.
    {
        Fixture g = MakeStuck(V + "issued", v, {TicketSpec{}}, true);
        const std::string sg = Snapshot(g.path);
        Run d = Cli(v, DryArgs(g.path, true));
        Run r = Cli(v, UpArgs(g.path, g.path + ".bak", true));
        Check(g.ok && d.code == 20 && Has(d.out, "live issued"), V + "live-issued-dry-run-20-lists-blocker", d.out);
        Check(g.ok && r.code == 20 && Snapshot(g.path) == sg, V + "live-issued-exit-20-nothing-written", r.out);
    }
    // ---- fence mismatch (lease epoch differs from the claim fence) -> 50; missing lease -> 50; missing attempt -> 50.
    {
        Fixture g = MakeStuck(V + "fence", v, {TicketSpec{}});
        { Raw r(g.path); r.Exec("UPDATE character_leases SET epoch = epoch + 1"); }
        const std::string sg = Snapshot(g.path);
        Run d = Cli(v, DryArgs(g.path, true));
        Run r = Cli(v, UpArgs(g.path, g.path + ".bak", true));
        Check(g.ok && d.code == 50 && Has(d.out, "differs from the claim fence"), V + "fence-mismatch-dry-run-50", d.out);
        Check(g.ok && r.code == 50 && Snapshot(g.path) == sg, V + "fence-mismatch-exit-50-nothing-written", r.out);
        Run n = Cli(v, UpArgs(g.path, g.path + ".bak-nf", false));
        Check(n.code == 20, V + "fence-mismatch-without-flag-still-20", n.out);
    }
    {
        Fixture g = MakeStuck(V + "nolease", v, {TicketSpec{}});
        { Raw r(g.path); r.Exec("DELETE FROM character_leases"); }
        const std::string sg = Snapshot(g.path);
        Run r = Cli(v, UpArgs(g.path, g.path + ".bak", true));
        Check(g.ok && r.code == 50 && Snapshot(g.path) == sg, V + "missing-lease-exit-50-nothing-written", r.out);
    }
    {
        Fixture g = MakeStuck(V + "noatt", v, {TicketSpec{}});
        { Raw r(g.path); r.Exec("UPDATE transfer_tickets SET claim_attempt = NULL WHERE state = 1"); }
        const std::string sg = Snapshot(g.path);
        Run r = Cli(v, UpArgs(g.path, g.path + ".bak", true));
        Check(g.ok && r.code == 50 && Snapshot(g.path) == sg, V + "missing-attempt-exit-50-nothing-written", r.out);
    }
    // ---- mixed eligible + ineligible -> 20, neither ticket changed.
    {
        TicketSpec a; a.fill = 0x31;
        TicketSpec b; b.fill = 0x41; b.ageFinalize = false;
        Fixture g = MakeStuck(V + "mixed", v, {a, b});
        const std::string sg = Snapshot(g.path);
        Run r = Cli(v, UpArgs(g.path, g.path + ".bak", true));
        Check(g.ok && r.code == 20 && Snapshot(g.path) == sg, V + "mixed-eligible-ineligible-exit-20-atomic-refusal", r.out);
    }
    // ---- failure injected after the invalidation, before COMMIT: full rollback (ticket 1, schema unchanged).
    {
        TicketSpec a; a.fill = 0x31;
        TicketSpec b; b.fill = 0x51;
        Fixture g = MakeStuck(V + "fault", v, {a, b});
        const RowImage gi = Image(g.path);
        offline::exp16::SetFaultForTest(offline::exp16::Fault::AfterClaimInvalidation);
        Run r = Cli(v, UpArgs(g.path, g.path + ".bak", true));
        offline::exp16::SetFaultForTest(offline::exp16::Fault::None);
        const RowImage ga = Image(g.path);
        Check(g.ok && r.code == 50 && UserVersion(g.path) == from && TicketState(g.path, g.tickets[0].hex) == "1" &&
                  TicketState(g.path, g.tickets[1].hex) == "1" && ga.ticketsFull == gi.ticketsFull && ga.chars == gi.chars &&
                  ga.leases == gi.leases && Exists(g.path + ".bak") && Has(r.out, "fault injected after the claimed-ticket invalidation"),
              V + "fault-after-invalidation-full-rollback", r.out);
        Run r2 = Cli(v, UpArgs(g.path, g.path + ".bak2", true));
        Check(r2.code == 0 && TicketState(g.path, g.tickets[0].hex) == "3" && TicketState(g.path, g.tickets[1].hex) == "3" &&
                  UserVersion(g.path) == target, V + "after-rollback-rerun-exit-0", r2.out);
    }
    // ---- exact ticket ids on every SQLite CLI outcome (two tickets; listed in hex order).
    {
        TicketSpec a; a.fill = 0x31;
        TicketSpec b; b.fill = 0x51;
        Fixture g = MakeStuck(V + "ids", v, {a, b});
        Check(g.ok, V + "ids-fixture");
        if (g.ok) {
            const std::vector<std::string> ids{g.tickets[0].hex, g.tickets[1].hex};
            Run d = Cli(v, DryArgs(g.path, true));
            Check(d.code == 0 && Has(d.out, IdLine("would-invalidate", ids)), V + "ids-dry-run", d.out);
            e16::testing::SetAfterBackupCopyHook([](const std::string& p) {
                std::ofstream(fs::u8path(p), std::ios::binary | std::ios::app) << 'x';
            });
            Run bf = Cli(v, UpArgs(g.path, g.path + ".bak-bad", true));
            e16::testing::SetAfterBackupCopyHook(nullptr);
            Check(bf.code == 4 && Has(bf.out, IdLine("not-invalidated", ids)), V + "ids-backup-failed", bf.out);
            offline::exp16::SetFaultForTest(offline::exp16::Fault::AfterClaimInvalidation);
            Run fr = Cli(v, UpArgs(g.path, g.path + ".bak", true));
            offline::exp16::SetFaultForTest(offline::exp16::Fault::None);
            Check(fr.code == 50 && Has(fr.out, IdLine("not-invalidated", ids)) && !Has(fr.out, "ids invalidated:"),
                  V + "ids-rolled-back-in-transaction", fr.out);
            Run s = Cli(v, UpArgs(g.path, g.path + ".bak2", true));
            Check(s.code == 0 && Has(s.out, IdLine("invalidated", ids)), V + "ids-success", s.out);
        }
    }
    {
        TicketSpec a; a.fill = 0x31;
        TicketSpec b; b.fill = 0x41; b.ageFinalize = false;
        Fixture g = MakeStuck(V + "idsref", v, {a, b});
        Check(g.ok, V + "ids-refusal-fixture");
        if (g.ok) {
            const std::vector<std::string> ids{g.tickets[0].hex, g.tickets[1].hex};
            Run d = Cli(v, DryArgs(g.path, true));
            Check(d.code == 20 && Has(d.out, IdLine("not-invalidated", ids)), V + "ids-dry-run-refusal", d.out);
            Run r = Cli(v, UpArgs(g.path, g.path + ".bak", true));
            Check(r.code == 20 && Has(r.out, IdLine("not-invalidated", ids)), V + "ids-pre-check-refusal", r.out);
            if (v == 16) {  // the library's in-transaction gate refuses (CLI pre-check skipped)
                p17::testing::SetSkipSqlitePrecheck(true);
                Run t = Cli(v, UpArgs(g.path, g.path + ".bak-tx", true));
                p17::testing::SetSkipSqlitePrecheck(false);
                Check(t.code == 20 && Has(t.out, IdLine("not-invalidated", ids)), V + "ids-in-transaction-refusal", t.out);
            }
        }
    }
    {
        Fixture g = MakeStuck(V + "ids0", v, {});
        Run d = Cli(v, DryArgs(g.path, true));
        Check(g.ok && d.code == 0 && Has(d.out, IdLine("would-invalidate", {})), V + "ids-zero-dry-run", d.out);
        Run s = Cli(v, UpArgs(g.path, g.path + ".bak", true));
        Check(s.code == 0 && Has(s.out, IdLine("invalidated", {})), V + "ids-zero-success", s.out);
    }
    // ---- default library options stay the old gate (direct API, no CLI).
    {
        Fixture g = MakeStuck(V + "lib", v, {TicketSpec{}});
        deploy::LockStatus ls;
        std::string e;
        auto x = deploy::FileDeployLock::Acquire(g.path, deploy::LockMode::Exclusive, ls, e);
        std::unique_ptr<Database> h;
        OfflineStatus s = x ? offline::OpenOffline(g.path, *x, h) : OfflineStatus::Io;
        const std::string digest(64, 'a');
        if (s == OfflineStatus::Ok) {
            if (v == 15) {
                offline::Exp16UpgradeReport rep;
                s = offline::MigrateV15ToV16(*h, g.path, *x, "r28_tests", digest, &rep);
            } else {
                std::string why;
                s = offline::MigrateV16ToV17(*h, g.path, *x, "r28_tests", digest, &why);
            }
        }
        h.reset();
        Check((v == 15 ? s == OfflineStatus::Exp16Refused : s == OfflineStatus::TransfersInFlight) && TicketState(g.path, g.tickets[0].hex) == "1",
              V + "library-default-options-refuse", offline::ToString(s));
    }
}

static void SqliteRealWait()
{
    // No timestamp shift at all: lease TTL 3 s expires by itself (not released), ticket TTL 3 s, finalize window 30 s.
    TicketSpec sp;
    sp.release = false;
    sp.ageTtl = sp.ageFinalize = sp.ageLease = false;
    Fixture a = MakeStuck("real15", 15, {sp});
    Fixture b = MakeStuck("real16", 16, {sp});
    Run early = Cli(15, UpArgs(a.path, a.path + ".bak-early", true));
    Check(a.ok && b.ok && early.code == 20, "REAL-before-deadlines-exit-20", early.out);
    std::printf("  waiting 32 s of real time (finalize window 30 s)...\n");
    std::fflush(stdout);
    std::this_thread::sleep_for(std::chrono::seconds(32));
    Run n = Cli(15, UpArgs(a.path, a.path + ".bak-noflag", false));
    Check(n.code == 20, "REAL-v15-no-flag-still-20", n.out);
    Run ra = Cli(15, UpArgs(a.path, a.path + ".bak", true));
    Run rb = Cli(16, UpArgs(b.path, b.path + ".bak", true));
    Check(ra.code == 0 && TicketState(a.path, a.tickets[0].hex) == "3" && UserVersion(a.path) == "16", "REAL-v15-flag-exit-0", ra.out);
    Check(rb.code == 0 && TicketState(b.path, b.tickets[0].hex) == "3" && UserVersion(b.path) == "17", "REAL-v16-flag-exit-0", rb.out);
}

static int MainSqlite(const std::string& work)
{
    g_dir = work + "/r28_" + std::to_string(MMO_GETPID());
    std::error_code ec;
    fs::remove_all(fs::u8path(g_dir), ec);
    fs::create_directories(fs::u8path(g_dir));
    SqliteVersionSuite(15);
    SqliteVersionSuite(16);
    SqliteRealWait();
    std::printf("SUMMARY: %d passed, %d failed\n", g_pass, g_fail);
    if (g_fail == 0) fs::remove_all(fs::u8path(g_dir), ec);
    else std::printf("fixtures kept in %s\n", g_dir.c_str());
    return g_fail == 0 ? 0 : 1;
}

// ============================================================================================== PostgreSQL
#ifdef MMO_R28_HAVE_PG
static std::string Kv(const std::string& ci, const std::string& key)
{
    std::size_t p = 0;
    while (p < ci.size()) {
        while (p < ci.size() && ci[p] == ' ') ++p;
        std::size_t e = ci.find(' ', p);
        if (e == std::string::npos) e = ci.size();
        const std::string tok = ci.substr(p, e - p);
        if (tok.rfind(key + "=", 0) == 0) return tok.substr(key.size() + 1);
        p = e;
    }
    return "";
}
static std::string Q1(pg::Conn& c, const std::string& q)
{
    auto r = c.Exec(q);
    return (r.Ok() && r.Rows() == 1 && !r.IsNull(0, 0)) ? r.Text(0, 0) : "<null/err>";
}

struct PgFx { std::string schema, id, spec, conninfo; int version = 0; std::vector<StuckTicket> tickets; bool ok = false; };

static int MainPg()
{
    const char* env = std::getenv("MMO_PG_CONNINFO");
    if (!env || !*env) {
        std::printf("NOT TESTED: r28 PG cases (MMO_PG_CONNINFO not set)\n");
        return 77;
    }
    const std::string base = env;
    std::string e;
    auto admin = pg::Conn::Open(base, e);
    if (!admin) { std::printf("FAIL: cannot connect: %s\n", e.c_str()); return 1; }
    g_dir = (fs::temp_directory_path() / ("r28_pg_" + std::to_string(MMO_GETPID()))).u8string();
    fs::create_directories(fs::u8path(g_dir));
    const std::string dump = g_dir + "/dump.sql";
    { std::ofstream o(fs::u8path(dump), std::ios::binary); o << "-- operator pg_dump stand-in\n"; }
    std::string sha;
    e16::Sha256File(dump, sha, e);
    std::vector<std::string> schemas;
    int seq = 0;

    // v15 (+ identity) [-> 16 by the real explicit upgrade] then the r28 reproduction through the real PgGameStore.
    auto make = [&](const std::string& tag, int version, const std::vector<TicketSpec>& specs, bool liveIssued = false) {
        PgFx f;
        f.version = version;
        ++seq;
        f.schema = "mmo_test_r28_" + std::to_string(MMO_GETPID()) + "_" + std::to_string(seq) + "_" + tag;
        f.id = "r28pg_" + std::to_string(MMO_GETPID()) + "_" + std::to_string(seq);
        schemas.push_back(f.schema);
        admin->Run("CREATE SCHEMA " + f.schema);
        f.conninfo = base + " options='-csearch_path=" + f.schema + "'";
        std::string err;
        {
            auto c = pg::Conn::Open(f.conninfo, err);
            if (!c || !store::ApplyPgSchemaUpTo(*c, 15, err)) { std::printf("  build v15 failed: %s\n", err.c_str()); return f; }
        }
        admin->Run("CREATE TABLE " + f.schema + ".mmo_db_identity (k INTEGER PRIMARY KEY CHECK (k = 1), db_instance_id TEXT NOT NULL, created_by TEXT NOT NULL)");
        admin->Exec("INSERT INTO " + f.schema + ".mmo_db_identity VALUES (1, $1, 'r28')", {pg::Param::T(f.id)});
        f.spec = "host=" + Kv(base, "host") + " port=" + Kv(base, "port") + " dbname=" + Kv(base, "dbname") + " schema=" + f.schema +
                 " identity=" + f.id + (Kv(base, "user").empty() ? "" : " user=" + Kv(base, "user"));
        if (version == 16) {
            PgTarget t;
            deploy::LockStatus ls;
            if (!ParsePgTarget(f.spec, t, err)) { std::printf("  target: %s\n", err.c_str()); return f; }
            auto s = DeploymentSession::Acquire(t, deploy::LockMode::Exclusive, ls, err);
            store::PgExp16Report rep;
            if (!s || !store::UpgradePgSchemaExplicit(*s, 16, true, rep, err)) { std::printf("  upgrade16 failed: %s\n", err.c_str()); return f; }
        }
        std::unique_ptr<store::PgGameStore> st =
            version == 15 ? store::PgGameStore::Open(f.conninfo, 1000, err)
                          : store::PgGameStore::Open(f.conninfo, 1000, store::ExperienceProfile::Exp16, err);
        if (!st) { std::printf("  PgGameStore open failed: %s\n", err.c_str()); return f; }
        auto acct = st->CreateAccount("r28acct", "password1");
        if (!acct) { std::printf("  CreateAccount failed\n"); return f; }
        auto one = [&](const std::string& name, uint8_t fill, uint32_t ttl, StuckTicket* out, const TicketSpec* sp) -> bool {
            auto id = st->CreateCharacter(acct.value(), name, 1);
            if (!id) { std::printf("  CreateCharacter failed\n"); return false; }
            const CharacterId cid = id.value();
            admin->Run("INSERT INTO " + f.schema + ".inventory(character_id, slot, item_id, count) VALUES (" + std::to_string(cid) +
                       ", 0, 1001, 5), (" + std::to_string(cid) + ", 1, 1002, 1)");
            admin->Run("INSERT INTO " + f.schema + ".equipment(character_id, equip_slot, item_id) VALUES (" + std::to_string(cid) + ", 0, 2001)");
            auto l = st->AcquireCharacterLease(cid, kSrc, 600000);
            auto rec = st->LoadCharacter(cid);
            if (!l || !rec) { std::printf("  lease/load failed\n"); return false; }
            TransferTicketIssue t;
            t.transferId.fill(fill);
            t.ticketHash.fill(uint8_t(fill ^ 0x80));
            t.destination = {1, 2, 1};
            t.ttlMs = ttl;
            auto is = st->IssueTransferTicket(rec.value(), CharacterFence{cid, l.value().owner, l.value().epoch}, t);
            if (!is) { std::printf("  Issue failed: %s\n", ToString(is.error())); return false; }
            if (!out) return true;
            TransferClaim c;
            c.ticketHash = t.ticketHash;
            c.clientAttempt.fill(uint8_t(fill + 1));
            c.destination = t.destination;
            auto cr = st->ClaimTransferTicket(c, kDst, sp->leaseTtl);
            if (!cr) { std::printf("  Claim failed: %s\n", ToString(cr.error())); return false; }
            out->cid = cid;
            out->tid = t.transferId;
            out->attempt = c.clientAttempt;
            out->hex = HexOf(t.transferId.data(), t.transferId.size());
            out->claimFence = CharacterFence{cid, kDst, cr.value().lease.epoch};
            if (sp->release) {
                auto rl = st->ReleaseCharacterLease(out->claimFence);
                if (!rl) { std::printf("  Release failed: %s\n", ToString(rl.error())); return false; }
            }
            return true;
        };
        for (std::size_t i = 0; i < specs.size(); ++i) {
            StuckTicket stt;
            if (!one("R28c" + std::to_string(i), specs[i].fill, 3000, &stt, &specs[i])) return f;
            f.tickets.push_back(stt);
        }
        if (liveIssued && !one("R28issued", 0x71, 300000, nullptr, nullptr)) return f;
        st.reset();
        for (std::size_t i = 0; i < specs.size(); ++i) {
            const auto& sp = specs[i];
            const std::string w = " WHERE transfer_id = decode('" + f.tickets[i].hex + "', 'hex')";
            bool ok = true;
            if (sp.ageTtl) ok = ok && admin->Run("UPDATE " + f.schema + ".transfer_tickets SET issued_db_ms = issued_db_ms - 120000, expires_db_ms = expires_db_ms - 120000" + w);
            if (sp.ageFinalize) ok = ok && admin->Run("UPDATE " + f.schema + ".transfer_tickets SET claimed_db_ms = claimed_db_ms - 120000, finalize_by_db_ms = finalize_by_db_ms - 120000" + w);
            if (!sp.release && sp.ageLease)
                ok = ok && admin->Run("UPDATE " + f.schema + ".character_leases SET expires_db_ms = expires_db_ms - 120000 WHERE character_id = " +
                                      std::to_string(f.tickets[i].cid));
            if (!ok) { std::printf("  aging failed\n"); return f; }
        }
        f.ok = true;
        return f;
    };
    auto args = [&](const PgFx& f, bool flag) {
        std::vector<std::string> a{"--backend", "pg", "--pg-target", f.spec, "--pg-schema", f.schema, "--pg-backup", dump,
                                   "--pg-backup-sha256", sha, "--i-have-stopped-all-servers"};
        if (flag) a.push_back("--invalidate-expired-claims");
        return a;
    };
    auto version = [&](const PgFx& f) { return Q1(*admin, "SELECT version FROM " + f.schema + ".mmo_schema_version"); };
    auto state = [&](const PgFx& f, const std::string& hex) {
        return Q1(*admin, "SELECT state FROM " + f.schema + ".transfer_tickets WHERE transfer_id = decode('" + hex + "', 'hex')");
    };
    auto md5 = [&](const PgFx& f, const std::string& table, const std::string& minus) {
        return Q1(*admin, "SELECT coalesce(md5(string_agg(x, ';' ORDER BY x)), '-') FROM (SELECT (to_jsonb(t)" + minus + ")::text AS x FROM " +
                              f.schema + "." + table + " t) q");
    };
    struct PgImage { std::string chars, chars16, inv, eq, leases, tickets, ticketsFull, party, all; };
    auto image = [&](const PgFx& f) {
        PgImage m;
        m.chars = md5(f, "characters", "");
        m.chars16 = md5(f, "characters", " - 'exp' - 'data_version' - 'exp_curve_version'");
        m.inv = md5(f, "inventory", "");
        m.eq = md5(f, "equipment", "");
        m.leases = md5(f, "character_leases", "");
        m.tickets = md5(f, "transfer_tickets", " - 'state' - 'ended_db_ms'");
        m.ticketsFull = md5(f, "transfer_tickets", "");
        m.party = md5(f, "party_auth_presence", "") + md5(f, "party_auth_members", "");
        m.all = m.chars + m.inv + m.eq + m.leases + m.ticketsFull + m.party + "#" + version(f) +
                Q1(*admin, "SELECT count(*) FROM information_schema.tables WHERE table_schema = '" + f.schema + "'");
        return m;
    };
    auto cli = [&](int v, const std::vector<std::string>& a) { return Cli(v, a); };

    for (int v : {15, 16}) {
        const std::string V = "PG-v" + std::to_string(v) + "-";
        const std::string from = std::to_string(v), target = std::to_string(v + 1);
        PgFx f = make("main", v, {TicketSpec{}});
        Check(f.ok && state(f, f.tickets[0].hex) == "1", V + "fixture-stuck-claimed-state1");
        if (!f.ok) continue;
        const PgImage pre = image(f);
        Run n = cli(v, args(f, false));
        Check(n.code == 20 && image(f).all == pre.all, V + "no-flag-exit-20-nothing-written", n.out);
        Run ok = cli(v, args(f, true));
        const PgImage post = image(f);
        Check(ok.code == 0 && version(f) == target && Has(ok.out, "1 expired claimed ticket(s) invalidated"), V + "flag-exit-0-migrated", ok.out);
        Check(state(f, f.tickets[0].hex) == "3" &&
                  Q1(*admin, "SELECT (ended_db_ms > claimed_db_ms)::text FROM " + f.schema + ".transfer_tickets WHERE state = 3") == "true",
              V + "flag-ticket-state3-ended-set");
        Check(post.tickets == pre.tickets && post.leases == pre.leases && post.inv == pre.inv && post.eq == pre.eq && post.party == pre.party,
              V + "flag-ticket-other-columns-lease-item-party-rows-identical");
        if (v == 16) Check(post.chars == pre.chars, V + "flag-character-rows-identical");
        else Check(post.chars16 == pre.chars16, V + "flag-character-rows-identical-except-exp16-columns");
        Run again = cli(v, args(f, true));
        Check(again.code == 10 && image(f).all == post.all, V + "rerun-flag-exit-10-no-writes", again.out);

        {
            TicketSpec sp; sp.ageFinalize = false;
            PgFx g = make("fin", v, {sp});
            const PgImage gi = image(g);
            Run r = cli(v, args(g, true));
            Check(g.ok && r.code == 20 && image(g).all == gi.all && Has(r.out, "finalize_by not passed"), V + "finalize-by-live-exit-20", r.out);
        }
        {
            TicketSpec sp; sp.release = false; sp.ageLease = false; sp.leaseTtl = 600000;
            PgFx g = make("lease", v, {sp});
            const PgImage gi = image(g);
            Run r = cli(v, args(g, true));
            Check(g.ok && r.code == 20 && image(g).all == gi.all, V + "live-claim-lease-exit-20", r.out);
        }
        {
            PgFx g = make("issued", v, {TicketSpec{}}, true);
            const PgImage gi = image(g);
            Run r = cli(v, args(g, true));
            Check(g.ok && r.code == 20 && image(g).all == gi.all && Has(r.out, "live issued"), V + "live-issued-exit-20", r.out);
        }
        {
            PgFx g = make("fence", v, {TicketSpec{}});
            admin->Run("UPDATE " + g.schema + ".character_leases SET epoch = epoch + 1");
            const PgImage gi = image(g);
            Run r = cli(v, args(g, true));
            Check(g.ok && r.code == 50 && image(g).all == gi.all && Has(r.out, "differs from the claim fence"), V + "fence-mismatch-exit-50", r.out);
        }
        {
            TicketSpec sp; sp.ageTtl = false;
            PgFx g = make("ttl", v, {sp});
            admin->Run("UPDATE " + g.schema + ".transfer_tickets SET expires_db_ms = expires_db_ms + 600000 WHERE state = 1");
            const PgImage gi = image(g);
            Run r = cli(v, args(g, true));
            Check(g.ok && r.code == 20 && image(g).all == gi.all && Has(r.out, "TTL not passed"), V + "ticket-ttl-live-exit-20", r.out);
        }
        {
            PgFx g = make("glease", v, {TicketSpec{}});
            admin->Run("INSERT INTO " + g.schema + ".characters(account_id, name, class_id, level) SELECT account_id, 'Other', 1, 1 FROM " +
                       g.schema + ".characters LIMIT 1");
            admin->Run("INSERT INTO " + g.schema + ".character_leases(character_id, owner_node, owner_boot, epoch, expires_db_ms) SELECT id, 5, 5, 1,"
                       " (extract(epoch from clock_timestamp()) * 1000)::bigint + 600000 FROM " + g.schema + ".characters WHERE name = 'Other'");
            const PgImage gi = image(g);
            Run r = cli(v, args(g, true));
            Check(g.ok && r.code == 20 && image(g).all == gi.all && Has(r.out, "live character lease"), V + "global-live-lease-exit-20", r.out);
        }
        {
            PgFx g = make("noatt", v, {TicketSpec{}});
            admin->Run("UPDATE " + g.schema + ".transfer_tickets SET claim_attempt = NULL WHERE state = 1");
            const PgImage gi = image(g);
            Run r = cli(v, args(g, true));
            Check(g.ok && r.code == 50 && image(g).all == gi.all && Has(r.out, "illegal claim metadata"), V + "missing-attempt-exit-50", r.out);
        }
        {
            PgFx g = make("nolease", v, {TicketSpec{}});
            admin->Run("DELETE FROM " + g.schema + ".character_leases");
            const PgImage gi = image(g);
            Run r = cli(v, args(g, true));
            Check(g.ok && r.code == 50 && image(g).all == gi.all && Has(r.out, "no lease row"), V + "missing-lease-exit-50", r.out);
        }
        {
            TicketSpec a; a.fill = 0x31;
            TicketSpec b; b.fill = 0x41; b.ageFinalize = false;
            PgFx g = make("mixed", v, {a, b});
            const PgImage gi = image(g);
            Run r = cli(v, args(g, true));
            Check(g.ok && r.code == 20 && image(g).all == gi.all, V + "mixed-exit-20-atomic-refusal", r.out);
            Check(g.ok && Has(r.out, IdLine("not-invalidated", {g.tickets[0].hex, g.tickets[1].hex})), V + "ids-refusal", r.out);
        }
        {
            TicketSpec a; a.fill = 0x31;
            TicketSpec b; b.fill = 0x51;
            PgFx g = make("fault", v, {a, b});
            const PgImage gi = image(g);
            store::exp16_testing::SetFault(store::exp16_testing::Fault::AfterClaimInvalidation);
            Run r = cli(v, args(g, true));
            const int hits = store::exp16_testing::FaultHits();
            store::exp16_testing::SetFault(store::exp16_testing::Fault::None);
            Check(g.ok && r.code == 50 && hits == 1 && image(g).all == gi.all && state(g, g.tickets[0].hex) == "1" &&
                      state(g, g.tickets[1].hex) == "1" && version(g) == from, V + "fault-after-invalidation-full-rollback", r.out);
            Check(Has(r.out, IdLine("not-invalidated", {g.tickets[0].hex, g.tickets[1].hex})), V + "ids-rolled-back", r.out);
            Run r2 = cli(v, args(g, true));
            Check(r2.code == 0 && state(g, g.tickets[0].hex) == "3" && state(g, g.tickets[1].hex) == "3" && version(g) == target,
                  V + "after-rollback-rerun-exit-0", r2.out);
            Check(Has(r2.out, IdLine("invalidated", {g.tickets[0].hex, g.tickets[1].hex})), V + "ids-success", r2.out);
        }
        {   // COMMIT acknowledgement lost and no re-probe: UNKNOWN names exactly the two expected tickets.
            TicketSpec a; a.fill = 0x31;
            TicketSpec b; b.fill = 0x51;
            PgFx g = make("unknown", v, {a, b});
            store::exp16_testing::SetFault(store::exp16_testing::Fault::CommitLostNoProbe);
            Run r = cli(v, args(g, true));
            store::exp16_testing::SetFault(store::exp16_testing::Fault::None);
            Check(g.ok && r.code == 40 && Has(r.out, IdLine("unknown-expected-invalidated", {g.tickets[0].hex, g.tickets[1].hex})),
                  V + "ids-unknown", r.out);
        }
    }
    // Lost COMMIT acknowledgement (15 -> 16 seams): the re-probe decides on BOTH the schema and the ticket outcome.
    {
        PgFx g = make("acklost", 15, {TicketSpec{}});
        store::exp16_testing::SetFault(store::exp16_testing::Fault::CommitAckLost);
        Run r = cli(15, args(g, true));
        store::exp16_testing::SetFault(store::exp16_testing::Fault::None);
        Check(g.ok && r.code == 0 && Has(r.out, "re-probe") && version(g) == "16" && state(g, g.tickets[0].hex) == "3",
              "PG-commit-ack-lost-reprobe-committed-schema-and-ticket", r.out);
    }
    {
        PgFx g = make("nocommit", 15, {TicketSpec{}});
        const PgImage gi = image(g);
        store::exp16_testing::SetFault(store::exp16_testing::Fault::CommitLostNoCommit);
        Run r = cli(15, args(g, true));
        store::exp16_testing::SetFault(store::exp16_testing::Fault::None);
        Check(g.ok && r.code == 50 && image(g).all == gi.all && state(g, g.tickets[0].hex) == "1",
              "PG-commit-lost-no-commit-reprobe-not-committed", r.out);
    }
    {
        PgFx g = make("noprobe", 15, {TicketSpec{}});
        store::exp16_testing::SetFault(store::exp16_testing::Fault::CommitLostNoProbe);
        Run r = cli(15, args(g, true));
        store::exp16_testing::SetFault(store::exp16_testing::Fault::None);
        Check(g.ok && r.code == 40, "PG-commit-lost-no-probe-exit-40-unknown", r.out);
    }
    {   // Re-probe consistency: schema says committed (16) but the expected ticket is still 1 -> Unknown, not Committed.
        PgFx g = make("disagree", 15, {TicketSpec{}});
        Run r = cli(15, args(g, false));  // 20
        admin->Run("UPDATE " + g.schema + ".transfer_tickets SET state = 3, ended_db_ms = 1 WHERE state = 1");
        Run up = cli(15, args(g, false));  // now plain upgrade (the ticket is already 3) -> 16
        admin->Run("UPDATE " + g.schema + ".transfer_tickets SET state = 1, ended_db_ms = 0");
        PgTarget t;
        deploy::LockStatus ls;
        std::string err, d;
        ParsePgTarget(g.spec, t, err);
        auto s = DeploymentSession::Acquire(t, deploy::LockMode::Exclusive, ls, err);
        const auto o = s ? store::exp16_testing::RunReprobeWithTickets(*s, {g.tickets[0].hex}, d) : store::PgExp16Outcome::Committed;
        const auto o2 = s ? store::exp16_testing::RunReprobe(*s, d) : store::PgExp16Outcome::Unknown;
        Check(g.ok && r.code == 20 && up.code == 0 && o == store::PgExp16Outcome::Unknown && o2 == store::PgExp16Outcome::Committed,
              "PG-reprobe-schema-ticket-disagree-unknown", d);
    }
    // Real time, no timestamp shift (claim lease 3 s not released, ticket TTL 3 s, finalize window 30 s).
    {
        TicketSpec sp;
        sp.release = false;
        sp.ageTtl = sp.ageFinalize = sp.ageLease = false;
        PgFx a = make("real15", 15, {sp});
        PgFx b = make("real16", 16, {sp});
        Run early = cli(16, args(b, true));
        Check(a.ok && b.ok && early.code == 20, "PG-REAL-before-deadlines-exit-20", early.out);
        std::printf("  waiting 32 s of real time (finalize window 30 s)...\n");
        std::fflush(stdout);
        std::this_thread::sleep_for(std::chrono::seconds(32));
        Run ra = cli(15, args(a, true));
        Run rb = cli(16, args(b, true));
        Check(ra.code == 0 && state(a, a.tickets[0].hex) == "3" && version(a) == "16", "PG-REAL-v15-flag-exit-0", ra.out);
        Check(rb.code == 0 && state(b, b.tickets[0].hex) == "3" && version(b) == "17", "PG-REAL-v16-flag-exit-0", rb.out);
    }

    int dropped = 0;
    for (const auto& s : schemas)
        if (admin->Run("DROP SCHEMA IF EXISTS " + s + " CASCADE")) ++dropped;
    Check(dropped == int(schemas.size()), "PG-cleanup-own-schemas-dropped");
    { std::error_code ec; fs::remove_all(fs::u8path(g_dir), ec); }
    std::printf("SUMMARY: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
#endif

int main(int argc, char** argv)
{
    const std::string mode = argc > 1 ? argv[1] : "";
    if (mode == "pure") return MainPure();
    if (mode == "sqlite") return MainSqlite(argc > 2 ? argv[2] : ".");
    if (mode == "pg") {
#ifdef MMO_R28_HAVE_PG
    mmo::pg::testing::SetUncappedProfileOpenAllowed(true);  // R-07 L4: uncapped Exp16/Party17/party-authority fixture opens
        return MainPg();
#else
        std::printf("NOT TESTED: built without PostgreSQL\n");
        return 77;
#endif
    }
    std::printf("usage: r28_expired_claims_tests pure | sqlite <work dir> | pg\n");
    return 2;
}
