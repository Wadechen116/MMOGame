// PostgreSQL WorldStore contract tests (owner: Claude).
// Env MMO_PG_CONNINFO = libpq conninfo WITHOUT password (password via PGPASSWORD / PGPASSFILE).
// Unset -> exit 77 (CTest SKIP_RETURN_CODE): a skip is never counted as a pass. Set but unreachable -> FAIL.
// Each run uses its own schema mmo_test_<pid>_<ms> and drops only that schema.
#include "PgWorldStore.h"
#include "PgPartyAuthorityStore.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#ifdef _WIN32
#include <process.h>
#define MMO_GETPID _getpid
#else
#include <unistd.h>
#define MMO_GETPID getpid
#endif

using namespace mmo;
using namespace mmo::store;
using pg::Param;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

#include "world_expire_cases.h"
#include "world_lease_expiry.h"
#include "world_actor_cases.h"
#include "pg_party_authority_v15_block.h"
#include "world_hp_cases.h"
#include "world_head_cases.h"
#include "world_loot_cases.h"
#include "party_authority_store_cases.h"

template <typename T> static bool Ok(const WResult<T>& r) { return std::holds_alternative<T>(r); }
template <typename T> static WErr Err(const WResult<T>& r) { return Ok(r) ? WErr::Ok : std::get<WErr>(r); }
template <typename T> static const T& V(const WResult<T>& r) { return std::get<T>(r); }

struct Char { int64_t exp = 0, gold = 0, dataVersion = 0; std::vector<std::pair<int, std::pair<int, int>>> inv; };

static int64_t NewCharacter(pg::Conn& c, const std::string& name)
{
    auto a = c.Exec("INSERT INTO accounts(username, password_hash) VALUES($1, 'x') RETURNING id", {Param::T("acc_" + name)});
    if (!a.Ok() || a.Rows() != 1) return 0;
    auto r = c.Exec("INSERT INTO characters(account_id, name, class_id) VALUES($1, $2, 0) RETURNING id",
                    {Param::I(a.I(0, 0)), Param::T(name)});
    return (r.Ok() && r.Rows() == 1) ? r.I(0, 0) : 0;
}

static Char Load(pg::Conn& c, int64_t id)
{
    Char out;
    auto r = c.Exec("SELECT exp, gold, data_version FROM characters WHERE id=$1", {Param::I(id)});
    if (r.Ok() && r.Rows() == 1) { out.exp = r.I(0, 0); out.gold = r.I(0, 1); out.dataVersion = r.I(0, 2); }
    auto i = c.Exec("SELECT slot, item_id, count FROM inventory WHERE character_id=$1 ORDER BY slot", {Param::I(id)});
    for (int k = 0; i.Ok() && k < i.Rows(); k++) out.inv.push_back({int(i.I(k, 0)), {int(i.I(k, 1)), int(i.I(k, 2))}});
    return out;
}

static void Run(PgWorldStore& A, PgWorldStore& B)
{
    pg::Conn& c = A.Connection();
    const int64_t hero = NewCharacter(c, "Looter"), rival = NewCharacter(c, "Rival");
    CHECK(hero > 0 && rival > 0);
    const RegionKey R{1, 1, 7};
    const NodeIdentity nA{100, 1}, nB{200, 1};

    // leases
    // Long valid windows; expiry forced by the DB clock (lease_expiry::ExpireNow), no wall-clock margins.
    constexpr uint32_t kTtl = lease_expiry::kLongTtlMs;
    auto la = A.Acquire(R, nA, kTtl);
    CHECK(Ok(la) && V(la).epoch == 1 && V(la).committedSeq == 0);
    CHECK(Ok(la) && V(la).expiresAtMs == V(la).dbNowMs + kTtl);
    CHECK(Err(B.Acquire(R, nB, kTtl)) == WErr::LeaseHeld);
    CHECK(Ok(A.Acquire(R, nA, kTtl)) && V(A.Acquire(R, nA, kTtl)).epoch == 1);
    Fence fA{R, nA, 1};
    auto rn = A.Renew(fA, kTtl);
    CHECK(Ok(rn) && V(rn).expiresAtMs == V(rn).dbNowMs + kTtl);
    CHECK(Err(B.Renew(Fence{R, nB, 1}, kTtl)) == WErr::NotOwner);
    CHECK(Err(A.Renew(Fence{R, nA, 9}, kTtl)) == WErr::StaleEpoch);

    // append / idempotency / regression
    EntityState mob{5001, 2, 1, 1, true, "hp=100"};
    CHECK(Ok(A.Append(fA, {1, 1}, 0, {{0, 0, 10, "spawn"}}, {mob})));
    auto again = A.Append(fA, {1, 1}, 0, {{0, 0, 10, "spawn"}}, {mob});
    CHECK(Ok(again) && V(again) == 1);
    CHECK(Err(A.Append(fA, {1, 1}, 0, {{0, 0, 10, "different"}}, {mob})) == WErr::Conflict);
    CHECK(Err(A.Append(fA, {1, 2}, 0, {{0, 0, 11, "x"}}, {})) == WErr::Conflict);
    CHECK(Err(A.Append(fA, {1, 3}, 1, {{0, 0, 11, "x"}}, {mob})) == WErr::Conflict);  // version not increased
    mob.version = 2; mob.state = "hp=40";
    CHECK(Ok(A.Append(fA, {1, 4}, 1, {{0, 0, 11, "dmg"}}, {mob})));
    auto ev = B.ReadEvents(R, 0, 10);
    CHECK(Ok(ev) && V(ev).size() == 2 && V(ev)[1].payload == "dmg" && V(ev)[1].seq == 2);

    // kill
    KillRequest k;
    k.request = {2, 1}; k.entityId = 5001; k.generation = 1; k.killerCharacterId = hero;
    k.expReward = 50; k.goldReward = 30; k.drops = {{9001, 1, 7, 2}}; k.eventPayload = "kill"; k.finalState = "hp=0";
    auto ko = A.CommitKill(fA, 2, k);
    CHECK(Ok(ko) && V(ko).seq == 3 && !V(ko).replayed);
    auto kr = A.CommitKill(fA, 2, k);
    CHECK(Ok(kr) && V(kr).replayed);
    KillRequest k2 = k; k2.request = {2, 2}; k2.killerCharacterId = rival;
    CHECK(Err(A.CommitKill(fA, 3, k2)) == WErr::Conflict);
    Char h = Load(c, hero);
    CHECK(h.exp == 50 && h.gold == 30 && h.dataVersion == 1);

    // pickup
    PickupRequest p{{3, 1}, 9001, 1, hero, 40, "pickup"};
    auto po = A.CommitPickup(fA, 3, p);
    CHECK(Ok(po) && V(po).slot == 0 && V(po).seq == 4);
    CHECK(Err(A.CommitPickup(fA, 4, PickupRequest{{3, 2}, 9001, 1, rival, 40, ""})) == WErr::AlreadyTaken);
    CHECK(Ok(A.CommitPickup(fA, 2, p)) && V(A.CommitPickup(fA, 2, p)).replayed);
    h = Load(c, hero);
    CHECK(h.inv.size() == 1 && h.inv[0].second.first == 7 && h.inv[0].second.second == 2 && h.dataVersion == 2);

    // respawn (same id, gen 2), kill with two drops, inventory full consumes nothing
    EntityState g2 = mob; g2.generation = 2; g2.version = 1; g2.alive = true;
    CHECK(Ok(A.Append(fA, {1, 5}, 4, {{0, 0, 12, "respawn"}}, {g2})));
    KillRequest k3 = k; k3.request = {2, 9}; k3.generation = 2; k3.drops = {{9002, 1, 8, 1}, {9003, 1, 8, 1}};
    CHECK(Ok(A.CommitKill(fA, 5, k3)));
    KillRequest stale = k; stale.request = {2, 8};
    CHECK(Err(A.CommitKill(fA, 6, stale)) == WErr::Conflict);
    CHECK(Ok(A.CommitPickup(fA, 6, PickupRequest{{3, 3}, 9002, 1, rival, 40, ""})));
    CHECK(Err(A.CommitPickup(fA, 7, PickupRequest{{3, 4}, 9003, 1, hero, 1, ""})) == WErr::InventoryFull);
    CHECK(Err(A.Append(fA, {1, 20}, 7, {{0, 0, 15, "r"}}, {EntityState{5001, 2, 2, 9, true, ""}})) == WErr::Conflict);  // revive
    CHECK(Err(A.Append(fA, {1, 21}, 7, {{0, 0, 15, "c"}}, {EntityState{9003, 2, 1, 1, true, ""}})) == WErr::Conflict);  // id of item

    // concurrent pickup from two connections: exactly one winner
    {
        KillRequest k4 = k; k4.request = {2, 40}; k4.generation = 3; k4.drops = {{9100, 1, 9, 1}};
        EntityState g3 = mob; g3.generation = 3; g3.version = 1; g3.alive = true;
        CHECK(Ok(A.Append(fA, {1, 40}, 7, {{0, 0, 12, "respawn3"}}, {g3})));
        CHECK(Ok(A.CommitKill(fA, 8, k4)));
        // B shares the lease identity (same node/boot/epoch) to race inside the store; the row lock must serialize.
        WResult<PickupOutcome> ra = WErr::Io, rb = WErr::Io;
        std::thread ta([&] { ra = A.CommitPickup(fA, 9, PickupRequest{{5, 1}, 9100, 1, hero, 40, ""}); });
        std::thread tb([&] { rb = B.CommitPickup(fA, 9, PickupRequest{{5, 2}, 9100, 1, rival, 40, ""}); });
        ta.join();
        tb.join();
        CHECK(Ok(ra) != Ok(rb));
        const WErr loser = Ok(ra) ? Err(rb) : Err(ra);
        CHECK(loser == WErr::Conflict || loser == WErr::AlreadyTaken);  // seq moved on, or item gone
    }

    // nested call inside a caller transaction: rejected, caller transaction untouched
    {
        pg::Conn& cc = B.Connection();
        CHECK(cc.Run("BEGIN"));
        CHECK(cc.Run("CREATE TEMP TABLE IF NOT EXISTS tx_sentinel(v int)"));
        CHECK(cc.Run("INSERT INTO tx_sentinel VALUES (42)"));
        CHECK(Err(B.Renew(fA, 1500)) == WErr::Io);       // cannot open its own transaction
        CHECK(!cc.Idle());                                 // caller transaction still open
        auto v = cc.Exec("SELECT count(*) FROM tx_sentinel WHERE v=42");
        CHECK(v.Ok() && v.Rows() == 1 && v.I(0, 0) == 1);  // pending write still visible
        CHECK(cc.Run("COMMIT"));
        CHECK(cc.Idle());
    }

    // failover by DB clock
    CHECK(Err(B.Acquire(R, nB, kTtl)) == WErr::LeaseHeld);  // still valid right before the forced expiry
    CHECK(lease_expiry::ExpireNow(A, fA));
    auto lb = B.Acquire(R, nB, kTtl);
    CHECK(Ok(lb) && V(lb).epoch == 2 && V(lb).committedSeq == 10);
    CHECK(Err(A.Append(fA, {1, 6}, 10, {{0, 0, 13, "zombie"}}, {})) == WErr::NotOwner);
    auto snap = B.LoadRegion(R);
    CHECK(Ok(snap) && V(snap).lease.epoch == 2 && V(snap).entities.size() == 1 && !V(snap).entities[0].alive &&
          V(snap).entities[0].state == "hp=0");
    CHECK(Ok(snap) && V(snap).items.size() == 1 && V(snap).items[0].entityId == 9003);
    auto sb = B.Append(Fence{R, nB, 2}, {1, 7}, 10, {{0, 0, 14, "resume"}}, {});
    CHECK(Ok(sb) && V(sb) == 11);

    // expired owner without successor; restart new boot; release
    const RegionKey R2{1, 1, 8};
    CHECK(Ok(A.Acquire(R2, nA, kTtl)));
    CHECK(lease_expiry::ExpireNow(A, Fence{R2, nA, 1}));
    CHECK(Err(A.Append(Fence{R2, nA, 1}, {4, 1}, 0, {{0, 0, 1, "late"}}, {})) == WErr::ExpiredLease);
    CHECK(Err(A.Renew(Fence{R2, nA, 1}, kTtl)) == WErr::ExpiredLease);
    auto re = A.Acquire(R2, {100, 2}, kTtl);
    CHECK(Ok(re) && V(re).epoch == 2);
    CHECK(Ok(A.Release(Fence{R2, {100, 2}, 2})));
    auto after = B.Acquire(R2, nB, kTtl);
    CHECK(Ok(after) && V(after).epoch == 3);

    // ground item expiry + drop positions (same cases as world_store_tests)
    expire_cases::Run(A, B, rival, lease_expiry::kLongTtlMs);

    // durable monster HP checkpoint (schema v8; same cases as world_store_tests)
    {
        hp_cases::Hooks hk;
        hk.expireRegionsOnEntityUpdate = [&](bool on) {
            return on ? c.Run("CREATE OR REPLACE FUNCTION hp_expire_fn() RETURNS trigger LANGUAGE plpgsql AS"
                              " $$BEGIN UPDATE world_regions SET lease_expires_ms = 0; RETURN NEW; END$$") &&
                        c.Run("CREATE TRIGGER hp_expire AFTER UPDATE ON world_entities FOR EACH ROW EXECUTE FUNCTION hp_expire_fn()")
                      : c.Run("DROP TRIGGER hp_expire ON world_entities");
        };
        hp_cases::Run(A, B, hk, hero, lease_expiry::kLongTtlMs);
    }

    // ReadRegionHead (hot standby tail read; same cases as world_store_tests)
    {
        head_cases::Hooks hk;
        hk.withWriterLock = [&](const RegionKey& r, const std::function<void()>& fn) {
            if (!c.Run("BEGIN")) return false;
            auto l = c.Exec("SELECT committed_seq FROM world_regions WHERE world_id=$1 AND map_id=$2 AND region_id=$3 FOR UPDATE",
                            {Param::I(int64_t(r.world)), Param::I(int64_t(r.map)), Param::I(int64_t(r.region))});
            const bool locked = l.Ok() && l.Rows() == 1;
            if (locked) fn();
            return c.Run("ROLLBACK") && locked;
        };
        head_cases::Run(A, B, hk, lease_expiry::kLongTtlMs);
    }

    // actor (character lease) fence of CommitKill / CommitPickup (same cases as world_store_tests)
    {
        const std::string now = "(extract(epoch from clock_timestamp()) * 1000)::bigint";
        actor_cases::Hooks hk;
        hk.setLease = [&](int64_t ch, uint64_t node, uint64_t boot, uint64_t epoch, int64_t in) {
            return c.Run("INSERT INTO character_leases(character_id, owner_node, owner_boot, epoch, expires_db_ms) VALUES(" +
                         std::to_string(ch) + "," + std::to_string(node) + "," + std::to_string(boot) + "," + std::to_string(epoch) +
                         "," + now + "+(" + std::to_string(in) + ")) ON CONFLICT(character_id) DO UPDATE SET owner_node=excluded.owner_node,"
                         " owner_boot=excluded.owner_boot, epoch=excluded.epoch, expires_db_ms=excluded.expires_db_ms");
        };
        hk.readChar = [&](int64_t ch, actor_cases::CharRow& out) {
            auto r = c.Exec("SELECT exp, gold, data_version, (SELECT COALESCE(SUM(count),0) FROM inventory WHERE character_id=$1)"
                            " FROM characters WHERE id=$1", {Param::I(ch)});
            if (!r.Ok() || r.Rows() != 1) return false;
            out.exp = r.I(0, 0); out.gold = r.I(0, 1); out.dataVersion = r.I(0, 2); out.inventoryTotal = r.I(0, 3);
            return true;
        };
        hk.setInventorySlot = [&](int64_t ch, int slot, int item, int64_t count) {
            return c.Run("DELETE FROM inventory WHERE character_id=" + std::to_string(ch)) &&
                   c.Run("INSERT INTO inventory(character_id, slot, item_id, count) VALUES(" + std::to_string(ch) + "," +
                         std::to_string(slot) + "," + std::to_string(item) + "," + std::to_string(count) + ")");
        };
        hk.expireLeasesOnEvent = [&](bool on) {
            return on ? c.Run("CREATE OR REPLACE FUNCTION actor_expire_fn() RETURNS trigger LANGUAGE plpgsql AS"
                              " $$BEGIN UPDATE character_leases SET expires_db_ms = 0; RETURN NEW; END$$") &&
                        c.Run("CREATE TRIGGER actor_expire AFTER INSERT ON world_events FOR EACH ROW EXECUTE FUNCTION actor_expire_fn()")
                      : c.Run("DROP TRIGGER actor_expire ON world_events");
        };
        hk.allowUnfenced = [&](bool on) { A.AllowUnfencedActorsForTests(on); };
        actor_cases::Run(A, hk, hero, rival);
    }
    // loot windows (schema v13; same cases as world_loot_tests)
    {
        loot_cases::Hooks hk;
        hk.newChar = [&](const std::string& name) { return NewCharacter(c, name); };
        hk.exec = [&](const std::string& sql) { return c.Run(sql); };
        hk.scalar = [&](const std::string& sql) -> int64_t {
            auto r = c.Exec(sql);
            return r.Ok() && r.Rows() == 1 && !r.IsNull(0, 0) ? r.I(0, 0) : INT64_MIN;
        };
        hk.dbNow = "(extract(epoch from clock_timestamp()) * 1000)::bigint";
        hk.allowUnfenced = [&](bool on) { A.AllowUnfencedActorsForTests(on); B.AllowUnfencedActorsForTests(on); };
        hk.failEventInsert = [&](bool on) {
            return on ? c.Run("CREATE OR REPLACE FUNCTION loot_fail_fn() RETURNS trigger LANGUAGE plpgsql AS"
                              " $$BEGIN RAISE EXCEPTION 'loot fixture'; END$$") &&
                        c.Run("CREATE TRIGGER loot_fail BEFORE INSERT ON world_events FOR EACH ROW EXECUTE FUNCTION loot_fail_fn()")
                      : c.Run("DROP TRIGGER loot_fail ON world_events");
        };
        hk.failCasUpdate = [&](bool on) {
            return on ? c.Run("CREATE OR REPLACE FUNCTION loot_fail_cas_fn() RETURNS trigger LANGUAGE plpgsql AS"
                              " $$BEGIN RAISE EXCEPTION 'loot fixture'; END$$") &&
                        c.Run("CREATE TRIGGER loot_fail_cas BEFORE UPDATE OF taken_by ON world_ground_items FOR EACH ROW EXECUTE FUNCTION loot_fail_cas_fn()")
                      : c.Run("DROP TRIGGER loot_fail_cas ON world_ground_items");
        };
        loot_cases::Run(A, B, hk);
        hk.allowUnfenced(true);
    }
    auto ver = c.Exec("SELECT version FROM mmo_schema_version");
    CHECK(ver.Ok() && ver.Rows() == 1 && ver.I(0, 0) == 15);
}

// C3f (R-09): the default open no longer upgrades an old schema; tests that build an old schema upgrade it through the
// explicit API first (same migration SQL, same advisory lock). Failure (e.g. an injected fault) leaves it unchanged.
static void C3fExplicitUpgrade(const std::string& info)
{
    std::string e;
    auto c = pg::Conn::Open(info, e);
    if (c) mmo::store::ApplyPgSchemaUpTo(*c, 15, e);
}

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    mmo::pg::testing::SetUncappedProfileOpenAllowed(true);  // R-07 L4: uncapped Exp16/Party17/party-authority fixture opens
    const char* base = std::getenv("MMO_PG_CONNINFO");
    if (!base || !*base) {
        std::printf("SKIP: MMO_PG_CONNINFO not set (PostgreSQL contract tests not run)\n");
        return 77;
    }
    const std::string schema = "mmo_test_" + std::to_string(MMO_GETPID()) + "_" +
        std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    std::string err;
    auto admin = pg::Conn::Open(base, err);
    if (!admin) { std::printf("FAIL: cannot connect: %s\n", err.c_str()); return 1; }
    if (!admin->Run("CREATE SCHEMA " + schema)) { std::printf("FAIL: create schema: %s\n", admin->LastError().c_str()); return 1; }
    const std::string conninfo = std::string(base) + " options='-csearch_path=" + schema + "'";
    {
        auto A = PgWorldStore::Open(conninfo, err);
        auto B = A ? PgWorldStore::Open(conninfo, err) : nullptr;
        if (!A || !B) { std::printf("FAIL: open store: %s\n", err.c_str()); g_fail++; }
        else {
            A->AllowUnfencedActorsForTests(true);  // fixtures without character leases (actor_cases turns it off)
            B->AllowUnfencedActorsForTests(true);
            Run(*A, *B);
        }
    }
    admin->Run("DROP SCHEMA " + schema + " CASCADE");

    // Party authority store (schema v14; same cases as party_authority_store_tests), in its own schema.
    const std::string paSchema = schema + "_pa";
    if (!admin->Run("CREATE SCHEMA " + paSchema)) {
        std::printf("FAIL: create party authority schema: %s\n", admin->LastError().c_str());
        g_fail++;
    } else {
        const std::string paInfo = std::string(base) + " options='-csearch_path=" + paSchema + "'";
        auto fx = pg::Conn::Open(paInfo, err);
        auto first = fx ? PgPartyAuthorityStore::Open(paInfo, err) : nullptr;  // applies the schema
        if (!fx || !first) {
            std::printf("FAIL: open party authority store: %s\n", err.c_str());
            g_fail++;
        } else {
            pg::Conn& c = *fx;
            pa_cases::Hooks hk;
            hk.open = [&](partyauth::Config cfg) -> pa_cases::StorePtr {
                std::string e;
                auto s = PgPartyAuthorityStore::Open(paInfo, e, cfg);
                if (!s) { std::printf("FAIL: reopen party authority store: %s\n", e.c_str()); std::abort(); }
                return pa_cases::StorePtr(std::move(s));
            };
            hk.exec = [&](const std::string& sql) { return c.Run(sql); };
            hk.scalar = [&](const std::string& sql) -> int64_t {
                auto r = c.Exec(sql);
                return r.Ok() && r.Rows() == 1 && !r.IsNull(0, 0) ? r.I(0, 0) : INT64_MIN;
            };
            hk.dbNow = "(extract(epoch from clock_timestamp()) * 1000)::bigint";
            hk.failInsert = [&](const std::string& table, bool on) {
                return on ? c.Run("CREATE OR REPLACE FUNCTION pa_fail_fn() RETURNS trigger LANGUAGE plpgsql AS"
                                  " $$BEGIN RAISE EXCEPTION 'party authority fixture'; END$$") &&
                                c.Run("CREATE TRIGGER pa_fail_" + table + " BEFORE INSERT ON " + table +
                                      " FOR EACH ROW EXECUTE FUNCTION pa_fail_fn()")
                          : c.Run("DROP TRIGGER pa_fail_" + table + " ON " + table);
            };
            hk.silentSkip = [&](const std::string& table, const std::string& ev, bool on) {
                const std::string name = "pa_skip_" + table + "_" + ev;
                return on ? c.Run("CREATE OR REPLACE FUNCTION pa_skip_fn() RETURNS trigger LANGUAGE plpgsql AS"
                                  " $$BEGIN RETURN NULL; END$$") &&
                                c.Run("CREATE TRIGGER " + name + " BEFORE " + ev + " ON " + table +
                                      " FOR EACH ROW EXECUTE FUNCTION pa_skip_fn()")
                          : c.Run("DROP TRIGGER " + name + " ON " + table);
            };
            pa_cases::Run(hk, 3000, 25);
        }
    }
    admin->Run("DROP SCHEMA " + paSchema + " CASCADE");

    // v15 peer-authorized DAL (R5.1): shared v15 cases, real-path concurrency, K2, bounds, registry, migration.
    pa15pg::RunPgV15(base, *admin, schema);

    // v13 -> v14 upgrade: an existing v13 database gains the empty party authority tables.
    const std::string up13 = schema + "_up13";
    if (!admin->Run("CREATE SCHEMA " + up13)) {
        std::printf("FAIL: create v13 upgrade schema: %s\n", admin->LastError().c_str());
        g_fail++;
    } else {
        const std::string upInfo = std::string(base) + " options='-csearch_path=" + up13 + "'";
        auto raw = pg::Conn::Open(upInfo, err);
        if (!raw || !ApplyPgSchemaUpTo(*raw, 13, err)) {
            std::printf("FAIL: build v13 schema: %s\n", err.c_str());
            g_fail++;
        } else {
            pg::Conn& rc = *raw;
            const int64_t old = NewCharacter(rc, "Old13");
            CHECK(old > 0);
            auto t = rc.Exec("SELECT COUNT(*) FROM information_schema.tables WHERE table_schema = current_schema()"
                             " AND table_name = 'party_auth_counters'");
            CHECK(t.Ok() && t.I(0, 0) == 0);
            C3fExplicitUpgrade(upInfo);
            auto S = PgPartyAuthorityStore::Open(upInfo, err);
            CHECK(S != nullptr);
            if (S) {
                auto v = rc.Exec("SELECT version FROM mmo_schema_version");
                CHECK(v.Ok() && v.Rows() == 1 && v.I(0, 0) == 15);
                auto n = rc.Exec("SELECT COUNT(*) FROM characters WHERE name = 'Old13'");
                CHECK(n.Ok() && n.I(0, 0) == 1);
                pa_cases::CheckUpgraded(*S);
            }
        }
    }
    admin->Run("DROP SCHEMA " + up13 + " CASCADE");

    // v10 -> v11 upgrade of an existing database with world entities, in its own schema.
    const std::string upSchema = schema + "_up10";
    if (!admin->Run("CREATE SCHEMA " + upSchema)) {
        std::printf("FAIL: create v10 upgrade schema: %s\n", admin->LastError().c_str());
        g_fail++;
    } else {
        const std::string upInfo = std::string(base) + " options='-csearch_path=" + upSchema + "'";
        auto raw = pg::Conn::Open(upInfo, err);
        if (!raw || !ApplyPgSchemaUpTo(*raw, 10, err)) {
            std::printf("FAIL: build v10 schema: %s\n", err.c_str());
            g_fail++;
        } else {
            pg::Conn& rc = *raw;
            CHECK(hp_cases::SeedV10([&rc](const std::string& q) { return rc.Run(q); }, "true", "false"));
            C3fExplicitUpgrade(upInfo);
            auto S = PgWorldStore::Open(upInfo, err);
            CHECK(S != nullptr);
            if (S) {
                auto v = rc.Exec("SELECT version FROM mmo_schema_version");
                CHECK(v.Ok() && v.Rows() == 1 && v.I(0, 0) == 15);
                hp_cases::CheckAfterV11Upgrade(*S);
            }
        }
    }
    admin->Run("DROP SCHEMA " + upSchema + " CASCADE");

    // v12 -> v13 upgrade: an existing ground item (no loot columns) is public afterwards.
    const std::string up12 = schema + "_up12";
    if (!admin->Run("CREATE SCHEMA " + up12)) {
        std::printf("FAIL: create v12 upgrade schema: %s\n", admin->LastError().c_str());
        g_fail++;
    } else {
        const std::string upInfo = std::string(base) + " options='-csearch_path=" + up12 + "'";
        auto raw = pg::Conn::Open(upInfo, err);
        if (!raw || !ApplyPgSchemaUpTo(*raw, 12, err)) {
            std::printf("FAIL: build v12 schema: %s\n", err.c_str());
            g_fail++;
        } else {
            pg::Conn& rc = *raw;
            CHECK(loot_cases::SeedV12([&rc](const std::string& q) { return rc.Run(q); }));
            C3fExplicitUpgrade(upInfo);
            auto S = PgWorldStore::Open(upInfo, err);
            CHECK(S != nullptr);
            if (S) {
                auto v = rc.Exec("SELECT version FROM mmo_schema_version");
                CHECK(v.Ok() && v.Rows() == 1 && v.I(0, 0) == 15);
                const int64_t who = NewCharacter(rc, "Anyone12");
                CHECK(who > 0);
                if (who > 0) loot_cases::CheckV12Public(*S, who);
            }
        }
    }
    admin->Run("DROP SCHEMA " + up12 + " CASCADE");
    std::printf("pg_world_store_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
