// PG part of the v15 DAL tests (included by pg_world_store_tests.cpp; RunPgV15 is called from main). Every schema
// created here is <base>_pa15*, dropped at the end.
//
// Concurrency: two connections, lock_timeout 5 s (deadlock_timeout is the server default). The party op runs on store
// A; a barrier inside A's transaction (the pre-final-check hook, i.e. all of A's locks held) lets the REAL competing
// path run on its own connection: PgRegistryStore SetPolicy(disable) -> RevokeBoot, PgGameStore Acquire (takeover),
// PgGameStore fenced TransferGuildLeader (K2), and further party ops on a second PgPartyAuthorityStore. A deadlock
// (40P01) or a lock timeout (55P03) aborts one transaction: its store returns Io / Error::Io. Pass = no Io on either
// side in every iteration, I-LEAD and the presence CHECK invariants hold, and the server's deadlock counter for the
// test database (pg_stat_database.deadlocks; database-wide, the DB is shared) is reported.
#include "party_authority_v15_acceptance_cases.h"
#include "party_authority_v15_leader_grace_cases.h"
#include "PgGameStore.h"
#include "PgRegistryStore.h"

#include <atomic>
#include <thread>

namespace pa15pg {
using namespace pa15;
using mmo::persist::Error;

struct Conc {
    int iterations = 0, ioA = 0, ioB = 0, invariantFails = 0, lockWaits = 0;
};

inline void PaExplicitUpgradeV15(const std::string& info)
{
    std::string e;
    auto c = pg::Conn::Open(info, e);
    if (c) mmo::store::ApplyPgSchemaUpTo(*c, 15, e);
}

inline int64_t Pid(pg::Conn& c)
{
    auto r = c.Exec("SELECT pg_backend_pid()");
    return r.Ok() && r.Rows() == 1 ? r.I(0, 0) : 0;
}
// Polls pg_stat_activity until backend `pid` waits on a heavyweight lock (wait_event_type = 'Lock'), max `ms`.
inline bool ObserveLockWait(pg::Conn& obs, int64_t pid, int ms)
{
    for (int t = 0; t < ms; t += 5) {
        auto r = obs.Exec("SELECT wait_event_type FROM pg_stat_activity WHERE pid = $1", { pg::Param::I(pid) });
        if (r.Ok() && r.Rows() == 1 && r.Text(0, 0) == "Lock") return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}

inline bool ILeadAll(IPartyAuthorityV15& s)
{
    State st;
    if (!s.SnapshotV15ForTest(st)) return false;
    for (auto& kv : st.parties) {
        if (kv.second.party.members.empty()) return false;
        if (kv.second.pendingElection) continue;
        // R-39 Phase 0 I-LEAD: the non-pending leader is a member within grace (not a tombstone)
        auto p = st.presence.find(kv.second.party.members.front().id);
        if (p == st.presence.end() || p->second.state == PresenceState::Tombstone) return false;
    }
    for (auto& kv : st.presence)
        if (kv.second.state == PresenceState::Offline && kv.second.offlineSinceDbMs <= 0) return false;
    return true;
}

// Runs `f` and prints an explicit PASS line (with its check count) only if none of its CHECKs failed.
template <class F>
void Section(const char* name, F&& f)
{
    const int f0 = g_fail, p0 = g_pass;
    f();
    if (g_fail == f0) std::printf("  PASS %s (%d checks)\n", name, g_pass - p0);
    else std::printf("  FAIL %s (%d failed checks)\n", name, g_fail - f0);
}

inline int64_t Deadlocks(pg::Conn& c)
{
    c.Run("SELECT pg_stat_clear_snapshot()");
    auto r = c.Exec("SELECT deadlocks FROM pg_stat_database WHERE datname = current_database()");
    return r.Ok() && r.Rows() == 1 ? r.I(0, 0) : -1;
}

// Runs `first` on store A; once A holds all its locks (pre-final-check hook), starts `second` on its own connection
// (backend `bPid`) and keeps A inside its transaction until B is OBSERVED waiting on a lock in pg_stat_activity (or
// `holdMs` passed: B did not conflict with A's locks). The observation is counted in Conc::lockWaits.
template <class F1, class F2>
void Race(mmo::store::detail::PartyAuthorityStoreBase& A, F1&& first, F2&& second, Conc& c, pg::Conn& obs, int64_t bPid,
          int holdMs = 400)
{
    std::atomic<bool> inA{ false }, started{ false };
    bool waited = false;
    A.SetPreFinalCheckHookForTests([&] {
        if (inA) return;
        inA = true;
        while (!started) std::this_thread::yield();
        waited = ObserveLockWait(obs, bPid, holdMs);
    });
    bool okB = true;
    std::thread tb([&] {
        while (!inA) std::this_thread::yield();
        started = true;
        okB = second();
    });
    const bool okA = first();
    if (!inA) { inA = true; }  // A refused before its final check: release B
    tb.join();
    A.SetPreFinalCheckHookForTests({});
    ++c.iterations;
    if (!okA) ++c.ioA;
    if (!okB) ++c.ioB;
    if (waited) ++c.lockWaits;
}

struct Env15 {
    std::string base, info[2];
    std::unique_ptr<pg::Conn> fx[2];
    std::unique_ptr<PgPartyAuthorityStore> st[2];
    std::unique_ptr<PgGameStore> gs[2];
    std::unique_ptr<PgRegistryStore> rs[2];
    int slot = 0, cur = 0;
    // the current migration world (Hooks::freshAt): own schema <schema>_pa15m<N>, dropped when replaced / at the end
    pg::Conn* admin = nullptr;
    std::string schema, mInfo, mSchema;
    int migN = 0;
    bool mig = false;
    std::unique_ptr<pg::Conn> mfx;
    std::unique_ptr<PgPartyAuthorityStore> mst;
    std::unique_ptr<PgGameStore> mgs;
    std::unique_ptr<PgRegistryStore> mrs;
    pg::Conn& Fx() { return mig ? *mfx : *fx[cur]; }
    void DropMig()
    {
        mrs.reset(); mgs.reset(); mst.reset(); mfx.reset();
        if (!mSchema.empty() && admin) admin->Run("DROP SCHEMA IF EXISTS " + mSchema + " CASCADE");
        mSchema.clear();
        mig = false;
    }
};

inline bool Reset(pg::Conn& c)
{
    return c.Run("TRUNCATE party_auth_requests, party_auth_sessions, party_auth_invites, party_auth_members,"
                 " party_auth_parties, party_auth_presence, transfer_tickets, character_leases, world_regions,"
                 " region_ready_proof, registry_node_policy, registry_nodes, characters, accounts CASCADE") &&
           c.Run("UPDATE party_auth_counters SET next_party_id = 1, next_invite_id = 1, next_epoch = 1") &&
           c.Run("INSERT INTO accounts(id, username, password_hash) VALUES(1, 'v15', 'x')");
}

inline Hooks MakeHooks(Env15& e)
{
    Hooks hk;
    hk.fresh = [&e]() -> IPartyAuthorityV15* {
        const int k = e.slot;
        e.slot ^= 1;  // alternate between two schemas: at most two worlds are alive at once (the G1 pairs)
        e.cur = k;
        e.mig = false;
        e.gs[k].reset();
        e.rs[k].reset();
        CHECK(Reset(*e.fx[k]));
        std::string err;
        e.st[k] = PgPartyAuthorityStore::Open(e.info[k], err);
        if (!e.st[k]) { std::printf("FAIL: reopen v15 store: %s\n", err.c_str()); std::abort(); }
        return e.st[k].get();
    };
    hk.select = [&e](IPartyAuthorityV15* s) {
        if (e.mst && static_cast<IPartyAuthorityV15*>(e.mst.get()) == s) { e.mig = true; return; }
        for (int k = 0; k < 2; ++k) if (e.st[k] && static_cast<IPartyAuthorityV15*>(e.st[k].get()) == s) { e.cur = k; e.mig = false; }
    };
    hk.exec = [&e](const std::string& sql) {
        const bool ok = e.Fx().Run(sql);
        if (!ok && sql.find("v15") == std::string::npos) std::printf("  sql error: %s\n", e.Fx().LastError().c_str());
        return ok;
    };
    hk.scalar = [&e](const std::string& sql) -> int64_t {
        auto r = e.Fx().Exec(sql);
        return r.Ok() && r.Rows() == 1 && !r.IsNull(0, 0) ? r.I(0, 0) : INT64_MIN;
    };
    hk.game = [&e]() -> mmo::persist::IGameStore* {
        std::string err;
        std::unique_ptr<PgGameStore>& g = e.mig ? e.mgs : e.gs[e.cur];
        if (!g) g = PgGameStore::Open(e.mig ? e.mInfo : e.info[e.cur], 1000, err);
        return g.get();
    };
    hk.registry = [&e]() -> mmo::store::registry::RegistryEngine* {
        std::string err;
        std::unique_ptr<PgRegistryStore>& r = e.mig ? e.mrs : e.rs[e.cur];
        if (!r) r = PgRegistryStore::Open(e.mig ? e.mInfo : e.info[e.cur], err);
        return r.get();
    };
    hk.nowSql = "SELECT (extract(epoch from clock_timestamp()) * 1000)::bigint";
    hk.dump = [&e](const std::string& t) {
        auto r = e.Fx().Exec("SELECT t::text FROM " + t + " t ORDER BY 1");
        if (!r.Ok()) return std::string("ERR");
        std::string out;
        for (int i = 0; i < r.Rows(); ++i) out += r.Text(i, 0) + "\n";
        return out;
    };
    hk.freshAt = [&e](int version) {
        e.DropMig();
        e.mSchema = e.schema + "_pa15m" + std::to_string(e.migN++);
        if (!e.admin->Run("CREATE SCHEMA " + e.mSchema)) return false;
        e.mInfo = e.base + " options='-csearch_path=" + e.mSchema + " -clock_timeout=5000'";
        std::string err;
        e.mfx = pg::Conn::Open(e.mInfo, err);
        if (!e.mfx) return false;
        e.mig = true;
        return version == 0 || mmo::store::ApplyPgSchemaUpTo(*e.mfx, version, err);
    };
    hk.openV15 = [&e]() -> IPartyAuthorityV15* {
        std::string err;
        PaExplicitUpgradeV15(e.mInfo);  // C3f: explicit upgrade (default open no longer upgrades)
        e.mst = PgPartyAuthorityStore::Open(e.mInfo, err);
        if (!e.mst) std::printf("  pg openV15: %s\n", err.c_str());
        e.mig = true;
        return e.mst.get();
    };
    hk.schemaVersion = [&e]() -> int64_t {
        auto r = e.Fx().Exec("SELECT version FROM mmo_schema_version");
        return r.Ok() && r.Rows() == 1 ? r.I(0, 0) : -1;
    };
    hk.blobPrefix = "'\\x";
    hk.blobSuffix = "'::bytea";
    hk.boolTrue = "TRUE";
    hk.boolFalse = "FALSE";
    hk.failWrite = [&e](const std::string& t, bool on) {
        pg::Conn& c = *e.fx[e.cur];
        return on ? c.Run("CREATE OR REPLACE FUNCTION v15_fail_fn() RETURNS trigger LANGUAGE plpgsql AS"
                          " $$BEGIN RAISE EXCEPTION 'v15 fixture'; END$$") &&
                        c.Run("CREATE TRIGGER v15_fail_" + t + " BEFORE INSERT OR UPDATE OR DELETE ON " + t +
                              " FOR EACH ROW EXECUTE FUNCTION v15_fail_fn()")
                  : c.Run("DROP TRIGGER IF EXISTS v15_fail_" + t + " ON " + t);
    };
    hk.silentWrite = [&e](const std::string& t, const std::string& ev, bool on) {
        pg::Conn& c = *e.fx[e.cur];
        const std::string n = "v15_skip_" + t + "_" + ev;
        return on ? c.Run("CREATE SEQUENCE IF NOT EXISTS v15_fault_hits") &&
                        c.Run("CREATE OR REPLACE FUNCTION v15_skip_fn() RETURNS trigger LANGUAGE plpgsql AS"
                          " $$BEGIN PERFORM nextval('v15_fault_hits'); RETURN NULL; END$$") &&
                        c.Run("CREATE TRIGGER " + n + " BEFORE " + ev + " ON " + t + " FOR EACH ROW EXECUTE FUNCTION v15_skip_fn()")
                  : c.Run("DROP TRIGGER IF EXISTS " + n + " ON " + t);
    };
    hk.silentWhere = [&e](const std::string& t, const std::string& ev, const std::string& when, bool on) {
        pg::Conn& c = *e.fx[e.cur];
        const std::string n = "v15_skipw_" + t + "_" + ev;
        return on ? c.Run("CREATE SEQUENCE IF NOT EXISTS v15_fault_hits") &&
                        c.Run("CREATE OR REPLACE FUNCTION v15_skip_fn() RETURNS trigger LANGUAGE plpgsql AS"
                              " $$BEGIN PERFORM nextval('v15_fault_hits'); RETURN NULL; END$$") &&
                        c.Run("CREATE TRIGGER " + n + " BEFORE " + ev + " ON " + t + " FOR EACH ROW" +
                              (when.empty() ? "" : " WHEN (" + when + ")") + " EXECUTE FUNCTION v15_skip_fn()")
                  : c.Run("DROP TRIGGER IF EXISTS " + n + " ON " + t);
    };
    // nextval is not transactional: the count survives the rollback of the faulted op
    hk.faultHits = [&e]() -> int64_t {
        pg::Conn& c = *e.fx[e.cur];
        c.Run("CREATE SEQUENCE IF NOT EXISTS v15_fault_hits");
        auto r = c.Exec("SELECT CASE WHEN is_called THEN last_value ELSE 0 END FROM v15_fault_hits");
        return r.Ok() && r.Rows() == 1 ? r.I(0, 0) : -1;
    };
    return hk;
}

// Full dump of a table for exact unchanged-state comparisons.
inline std::string Dump(pg::Conn& c, const std::string& table)
{
    auto r = c.Exec("SELECT t::text FROM " + table + " t ORDER BY 1");
    if (!r.Ok()) return "ERR";
    std::string s;
    for (int i = 0; i < r.Rows(); ++i) s += r.Text(i, 0) + "\n";
    return s;
}

// The real competing paths during a party op (scenarios 0..5).
inline void Concurrency(Env15& e, Hooks& hk, int kIter)
{
    const char* names[] = { "Kick vs Leave (2nd PA store)", "Delivery vs Kick", "Release vs reconnect",
                            "Sweep vs reconnect", "Election vs RevokeBoot (PgRegistryStore)",
                            "Mutation vs takeover (PgGameStore Acquire)" };
    for (int sc = 0; sc < 6; ++sc) {
        Conc st;
        const int64_t d0 = Deadlocks(*e.fx[0]);
        for (int it = 0; it < kIter; ++it) {
            Pair p(hk, 100 + uint64_t(it));
            const int k = e.cur;
            auto* cur = e.st[k].get();
            std::string err;
            auto other = PgPartyAuthorityStore::Open(e.info[k], err);
            auto reg = PgRegistryStore::Open(e.info[k], err);
            auto game = PgGameStore::Open(e.info[k], 1000, err);
            if (!other || !reg || !game) { CHECK(!"open competing stores"); break; }
            other->SetClockForTestsV15([&p] { return p.mc.now; });
            Ent ent2;
            std::mt19937_64 r2(7);
            ent2.rng = &r2;
            other->SetElectionEntropy(&ent2);
            CHECK(p.Login(1, A) && p.Login(2, A) && p.Login(3, B));
            p.MakeParty({ 1, 2, 3 });
            const uint64_t g = p.G(1);
            auto ok = [](mmo::store::StoreStatus s) { return s == mmo::store::StoreStatus::Ok; };
            pg::Conn& obs = *e.fx[k];
            const int64_t pidPa = Pid(other->Connection()), pidReg = Pid(reg->Connection()), pidGame = Pid(game->Connection());
            switch (sc) {
            case 0: {
                auto a1 = p.Au(1), a3 = p.Au(3);
                Race(*cur, [&] { return ok(cur->Kick(a1, g, 3).status); }, [&] { return ok(other->Leave(a3, g).status); }, st, obs, pidPa);
                break;
            }
            case 1: {
                auto gr = cur->AuthorizeGrant(S, 2, 3);
                CHECK(gr.value.result == Result::Ok);
                auto a1 = p.Au(1);
                Race(*cur, [&] { return ok(cur->Kick(a1, g, 3).status); },
                     [&] { return ok(other->AuthorizeBoundDelivery(S, gr.value.grant).status); }, st, obs, pidPa);
                break;
            }
            case 2: {
                auto a2 = p.Au(2);
                Race(*cur, [&] { return ok(cur->ReleasePresenceAndLease(a2, ReleaseMode::Offline).status); },
                     [&] { return ok(other->FinalizeLoginPresence({ A, 2, p.s[2].epoch, 999 }).status); }, st, obs, pidPa);
                break;
            }
            case 3: {
                p.mc.now += 400000;
                uint64_t ep = 0;
                CHECK(p.m.AcquireLease(1, A, &ep) == EnvResult::Ok);
                p.Env();
                Race(*cur, [&] { return ok(cur->FinalizeLoginPresence({ A, 1, ep, 999 }).status); },
                     [&] { return ok(other->SweepExpiredBindings(A, 64).status); }, st, obs, pidPa);
                break;
            }
            case 4: {  // leader 1 (node A) releases (Leave: R-39 Phase 0, Offline no longer elects) -> election among
                       // {2 (A), 3 (B)}; node B's boot is retired meanwhile
                auto a1 = p.Au(1);
                Race(*cur, [&] { return ok(cur->ReleasePresenceAndLease(a1, ReleaseMode::Leave).status); },
                     [&] { return reg->SetPolicy(B.node, mmo::services::ControlRole::Map, false) == WErr::Ok; }, st, obs, pidReg);
                break;
            }
            case 5: {  // 2 leaves while another node takes 2's lease over (the model clock is far behind the DB clock:
                       // every fixture lease is already expired for the real GameStore -> takeover with W1)
                auto a2 = p.Au(2);
                Race(*cur, [&] { return ok(cur->Leave(a2, g).status); },
                     [&] {
                         auto r = game->AcquireCharacterLease(2, mmo::store::NodeIdentity{ 5, 55 }, 30000);
                         return r.ok() || r.error() != Error::Io;
                     }, st, obs, pidGame);
                break;
            }
            }
            if (!ILeadAll(*cur)) ++st.invariantFails;
        }
        const int64_t d1 = Deadlocks(*e.fx[0]);
        std::printf("  v15 concurrency %-44s iterations %d, B observed waiting on A's lock %d, Io A %d, Io B %d,"
                    " invariant failures %d, db deadlocks +%lld\n",
                    names[sc], st.iterations, st.lockWaits, st.ioA, st.ioB, st.invariantFails, (long long)(d1 - d0));
        CHECK(st.iterations == kIter && st.ioA == 0 && st.ioB == 0 && st.invariantFails == 0);
    }
}

// K2 through the actual DAL: party Release(A) vs fenced guild TransferLeader(B -> A), A < B, same party and guild.
// Guild path (PgGameStore fenced TransferLeader): C(B) UPDATE -> L(B) UPDATE -> G UPDATE -> ranks -> UPDATE guilds
// leader_id = A (FK KEY SHARE on C(A)). A BEFORE UPDATE trigger on guild_members sleeps 300 ms, so the guild holds
// C(B), L(B), G while the party Release (started only once the guild backend is OBSERVED in PgSleep through the
// separate fixture connection; otherwise the iteration fails) takes C(A) and then waits for C(B). Each pg::Conn is
// used by one thread only: both backend PIDs are read before the guild thread starts. With N-X (FOR
// SHARE) the guild's KEY SHARE on C(A) is compatible: both commit. The negative control (FOR UPDATE on characters)
// must produce a deadlock or a lock timeout. Attribution uses OWN-PID evidence only (the cluster is shared): `waits`
// counts iterations where the party backend was seen in pg_stat_activity with wait_event_type 'Lock' AND
// pg_blocking_pids(party) containing the guild backend; `deadlocks` / `timeouts` count iterations where either
// worker's own failed statement carried SQLSTATE 40P01 / 55P03. Returns {iterations with any Io, iterations}.
// mode 0: party ReleasePresenceAndLease(A); mode 1: party FinalizeTransferWithPresence(A) of a real issued + claimed
// ticket; mode 2: party SweepExpiredBindings (A's candidate transaction; party clock past every lease).
inline std::pair<int, int> K2(Env15& e, int iterations, bool exclusive, int64_t& deadlocks, int& waits, int* timeouts = nullptr,
                              int mode = 0)
{
    int io = 0, n = 0, to = 0;
    waits = 0;
    deadlocks = 0;
    std::string oerr;
    auto obsConn = pg::Conn::Open(e.info[0], oerr);  // observer (pg_stat_activity), used from its own thread
    if (!obsConn) { CHECK(!"observer"); return { -1, 0 }; }
    const int k = 0;
    pg::Conn& c = *e.fx[k];
    for (int it = 0; it < iterations; ++it) {
        CHECK(Reset(c));
        CHECK(c.Run("INSERT INTO characters(id, account_id, name, class_id) VALUES(11, 1, 'k2a', 0), (12, 1, 'k2b', 0);"
                    "INSERT INTO registry_nodes(node_id, active_boot, registration_epoch, role) VALUES(1, 11, 1, 3);"
                    "INSERT INTO registry_node_policy(node_id, authorized_role, enabled) VALUES(1, 3, TRUE)"));
        std::string err;
        auto pa = PgPartyAuthorityStore::Open(e.info[k], err);
        auto game = PgGameStore::Open(e.info[k], 1000, err);
        if (!pa || !game) { CHECK(!"open K2 stores"); return { -1, 0 }; }
        pa->SetCharacterLockExclusiveForTests(exclusive);
        const mmo::store::NodeIdentity node{ 1, 11 };
        auto la = game->AcquireCharacterLease(11, node, 60000);
        auto lb = game->AcquireCharacterLease(12, node, 60000);
        CHECK(la.ok() && lb.ok());
        if (!la.ok() || !lb.ok()) return { -1, 0 };
        const PeerIdentity P{ 1, 11 };
        auto ra = pa->FinalizeLoginPresence({ P, 11, la.value().epoch, 1 });
        auto rb = pa->FinalizeLoginPresence({ P, 12, lb.value().epoch, 1 });
        CHECK(ra.value.result == Result::Ok && rb.value.result == Result::Ok);
        MutationAuth aa{ P, { 11, la.value().epoch, 1, ra.value.presenceSeq }, 1 };
        MutationAuth ab{ P, { 12, lb.value().epoch, 1, rb.value.presenceSeq }, 1 };
        auto cr = pa->Create(aa, 0);
        aa.requestId++;
        auto iv = pa->Invite(aa, cr.value.generation, 12);
        auto ac = pa->Accept(ab, 0, iv.value.inviteId);
        CHECK(cr.value.result == Result::Ok && iv.value.result == Result::Ok && ac.value.result == Result::Ok);
        auto gid = game->CreateGuild(12, "k2g" + std::to_string(it));
        CHECK(gid.ok());
        if (!gid.ok()) return { -1, 0 };
        CHECK(game->AddGuildMember(gid.value(), 11, 10).ok());
        const auto tid = mmo::store::detail::FixtureId(0x7301), tatt = mmo::store::detail::FixtureId(0x7401);
        uint64_t claimEpoch = 0;
        if (mode == 1) {  // real TransferIn (issue, lease released epoch+1) and real claim by the same node
            auto rec = game->LoadCharacter(11);
            CHECK(rec.ok());
            if (!rec.ok()) return { -1, 0 };
            mmo::persist::TransferTicketIssue t;
            t.transferId = tid;
            t.ticketHash.fill(0x33);
            t.destination = { 7, rec.value().mapId == 2 ? 3u : 2u, 70 };
            t.ttlMs = 600000;
            mmo::persist::CharacterOp op;
            op.opId = 0x16001 + uint64_t(it);
            op.fingerprint = 0x16001;
            game->ArmNextOp(op);
            CHECK(game->IssueTransferTicket(rec.value(), mmo::persist::CharacterFence{ 11, node, la.value().epoch }, t).ok());
            mmo::persist::TransferClaim cl;
            cl.ticketHash = t.ticketHash;
            cl.clientAttempt = tatt;
            cl.destination = t.destination;
            auto cr2 = game->ClaimTransferTicket(cl, node, 60000);
            CHECK(cr2.ok());
            if (!cr2.ok()) return { -1, 0 };
            claimEpoch = cr2.value().lease.epoch;
        }
        CHECK(c.Run("CREATE OR REPLACE FUNCTION v15_k2_sleep() RETURNS trigger LANGUAGE plpgsql AS"
                    " $$BEGIN PERFORM pg_sleep(0.3); RETURN NEW; END$$") &&
              c.Run("CREATE TRIGGER v15_k2_sleep BEFORE UPDATE ON guild_members FOR EACH ROW EXECUTE FUNCTION v15_k2_sleep()"));
        const mmo::persist::CharacterFence fb{ 12, node, lb.value().epoch };
        // backend PIDs BEFORE any second thread touches these connections (one connection, one thread)
        const int64_t gpid = Pid(game->Connection()), ppid = Pid(pa->Connection());
        CHECK(gpid != 0 && ppid != 0);
        if (gpid == 0 || ppid == 0) return { -1, 0 };
        bool guildIo = false;
        int guildErr = 0;
        std::string guildMsg;
        std::thread tg([&] {
            auto r = game->TransferGuildLeader(gid.value(), 11, fb);
            guildIo = !r.ok();
            if (!r.ok()) { guildErr = int(r.error()); guildMsg = game->Connection().LastFailure(); }
        });
        // the guild holds C(B), L(B), G (sleeping in the guild_members trigger) once it is seen in pg_sleep
        bool barrier = false;
        for (int t = 0; t < 2000 && !barrier; t += 5) {
            auto r = c.Exec("SELECT wait_event FROM pg_stat_activity WHERE pid = $1", { pg::Param::I(gpid) });
            barrier = r.Ok() && r.Rows() == 1 && r.Text(0, 0) == "PgSleep";
            if (!barrier) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        if (!barrier) {
            tg.join();
            c.Run("DROP TRIGGER IF EXISTS v15_k2_sleep ON guild_members");
            std::printf("  K2 iteration %d: FAIL barrier: guild backend never observed in PgSleep (guild %s %s)\n", it,
                        guildIo ? "failed:" : "ok", guildMsg.c_str());
            CHECK(!"K2 PgSleep barrier");
            ++n;
            ++io;
            continue;
        }
        aa.requestId++;
        bool partyWaited = false;
        std::thread obsT([&] {
            for (int t = 0; t < 1000 && !partyWaited; t += 5) {
                auto r = obsConn->Exec("SELECT wait_event_type = 'Lock' AND $2 = ANY(pg_blocking_pids(pid))"
                                       " FROM pg_stat_activity WHERE pid = $1", { pg::Param::I(ppid), pg::Param::I(gpid) });
                partyWaited = r.Ok() && r.Rows() == 1 && r.Text(0, 0) == "t";
                if (!partyWaited) std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        });
        mmo::store::PaResult<mmo::core::partyauth::Outcome> rel;
        bool partyOk = false;
        if (mode == 0) {
            rel = pa->ReleasePresenceAndLease(aa, ReleaseMode::Offline);
            partyOk = rel.status == mmo::store::StoreStatus::Ok && rel.value.result == Result::Ok;
        } else if (mode == 1) {
            auto fr = pa->FinalizeTransferWithPresence(P, tid, tatt, TransferFence{ 11, P, claimEpoch }, 2);
            rel.status = fr.status;
            rel.value.result = fr.value.result;
            partyOk = fr.status == mmo::store::StoreStatus::Ok && fr.value.result == Result::Ok;
        } else {
            const int64_t farNow = [&] { auto q = c.Exec("SELECT (extract(epoch from clock_timestamp()) * 1000)::bigint + 100000000"); return q.I(0, 0); }();
            pa->SetClockForTestsV15([farNow] { return farNow; });
            auto sw = pa->SweepExpiredBindings(P, 64);
            rel.status = sw.status;
            rel.value.result = sw.value.result;
            // every candidate transaction committed (a failed one is only counted as skipped)
            partyOk = sw.status == mmo::store::StoreStatus::Ok && sw.value.examined >= 1 && sw.value.skipped == 0 && sw.value.integrity == 0;
            if (!partyOk && it < 2)
                std::printf("  K2 sweep report: examined %u marked %u left %u tomb %u skipped %u integrity %u exhausted %u\n", sw.value.examined,
                            sw.value.markedOffline, sw.value.left, sw.value.tombstoned, sw.value.skipped, sw.value.integrity, sw.value.exhausted);
            if (sw.status == mmo::store::StoreStatus::Ok && !partyOk) rel.status = mmo::store::StoreStatus::Io;
        }
        const std::string partyMsg = !partyOk || mode == 2 ? pa->Connection().LastFailure() : std::string();
        obsT.join();
        if (partyWaited) ++waits;
        tg.join();
        CHECK(c.Run("DROP TRIGGER v15_k2_sleep ON guild_members"));
        ++n;
        if (partyMsg.rfind("40P01", 0) == 0 || guildMsg.rfind("40P01", 0) == 0) ++deadlocks;
        if (partyMsg.rfind("55P03", 0) == 0 || guildMsg.rfind("55P03", 0) == 0) ++to;
        if (rel.status != mmo::store::StoreStatus::Ok || guildIo) {
            ++io;
            if (io <= 3)
                std::printf("  K2 iteration %d: party status %d result %d [%s], guild error %d (%s) [%s]\n", it,
                            int(rel.status), int(rel.value.result), partyMsg.c_str(), guildErr,
                            guildIo ? "guild failed" : "guild ok", guildMsg.c_str());
        }
        if (!exclusive && rel.status == mmo::store::StoreStatus::Ok) { CHECK(partyOk); CHECK(ILeadAll(*pa)); }
    }
    if (timeouts) *timeouts = to;
    return { io, n };
}

// Lease epoch MAX / MAX-1 on the real PgGameStore takeover (W1 site) + the checked-expiry helper.
inline void LeaseBounds(Env15& e)
{
    pg::Conn& c = *e.fx[0];
    int64_t out = 0;
    CHECK(!mmo::persist::lease::AddMs(INT64_MAX, 1, out));
    CHECK(!mmo::persist::lease::AddMs(INT64_MAX - 29999, 30000, out));
    CHECK(mmo::persist::lease::AddMs(INT64_MAX - 30000, 30000, out) && out == INT64_MAX);
    for (uint64_t ep : { mmo::persist::lease::kMaxEpoch - 1, mmo::persist::lease::kMaxEpoch }) {
        CHECK(Reset(c));
        CHECK(c.Run("INSERT INTO characters(id, account_id, name, class_id) VALUES(21, 1, 'lb', 0)"));
        std::string err;
        auto game = PgGameStore::Open(e.info[0], 1000, err);
        CHECK(game != nullptr);
        if (!game) return;
        CHECK(game->AcquireCharacterLease(21, mmo::store::NodeIdentity{ 1, 11 }, 1000).ok());
        CHECK(c.Run("UPDATE character_leases SET epoch = " + std::to_string(int64_t(ep)) + ", expires_db_ms = 1, party_epoch = " +
                    std::to_string(int64_t(ep)) + " WHERE character_id = 21"));
        auto t = game->AcquireCharacterLease(21, mmo::store::NodeIdentity{ 2, 21 }, 1000);
        auto r = c.Exec("SELECT epoch, party_end_db_ms FROM character_leases WHERE character_id = 21");
        CHECK(r.Ok() && r.Rows() == 1);
        if (ep == mmo::persist::lease::kMaxEpoch) {
            CHECK(!t.ok());
            CHECK(r.I(0, 0) == int64_t(ep) && r.I(0, 1) == 0);  // nothing written, no W1
        } else {
            CHECK(t.ok() && t.value().epoch == ep + 1);
            CHECK(r.I(0, 0) == int64_t(ep + 1) && r.I(0, 1) == 1);  // W1 = LEAST(expires, now)
        }
    }
}

// Registry RevokeBoot through the real PgRegistryStore (SetPolicy disable): a selective silent skip of ONE of two
// matching leases -> Io and a FULL rollback; controls: no fault -> Ok, empty matching set -> Ok.
inline void RegistryRevokeSilentZero(Env15& e)
{
    pg::Conn& c = *e.fx[0];
    const char* tables[] = { "registry_nodes", "registry_node_policy", "world_regions", "region_ready_proof", "character_leases" };
    for (int mode = 0; mode < 3; ++mode) {
        CHECK(Reset(c));
        const std::string boot = mode == 2 ? "12" : "11";
        CHECK(c.Run("INSERT INTO characters(id, account_id, name, class_id) VALUES(1, 1, 'r1', 0), (2, 1, 'r2', 0), (3, 1, 'r3', 0);"
                    "INSERT INTO registry_nodes(node_id, active_boot, registration_epoch, role) VALUES(1, 11, 1, 3);"
                    "INSERT INTO registry_node_policy(node_id, authorized_role, enabled) VALUES(1, 3, TRUE);"
                    "INSERT INTO world_regions(world_id, map_id, region_id, owner_node, owner_boot, epoch, lease_expires_ms)"
                    " VALUES(1, 1, 1, 1, 11, 1, 9000000000000);"
                    "INSERT INTO region_ready_proof(world_id, map_id, region_id, owner_node, owner_boot, owner_epoch,"
                    " registration_epoch, replayed_through, expires_db_ms) VALUES(1, 1, 1, 1, 11, 1, 1, 0, 9000000000000);"
                    "INSERT INTO character_leases(character_id, owner_node, owner_boot, epoch, expires_db_ms, party_epoch,"
                    " party_end_db_ms) VALUES(1, 1, " + boot + ", 5, 9000000000000, 5, 0), (2, 1, " + boot + ", 7, 9000000000000, 7, 0),"
                    " (3, 1, 13, 9, 9000000000000, 9, 0)"));  // SQL-02: a third, NON-matching lease (other boot)
        auto third = [&] { auto q = c.Exec("SELECT l::text FROM character_leases l WHERE character_id = 3"); return q.Ok() && q.Rows() == 1 ? q.Text(0, 0) : std::string("ERR"); };
        const std::string third0 = third();
        if (mode == 0)
            CHECK(c.Run("CREATE OR REPLACE FUNCTION v15_skip_fn() RETURNS trigger LANGUAGE plpgsql AS $$BEGIN RETURN NULL; END$$") &&
                  c.Run("CREATE TRIGGER v15_skip_one BEFORE UPDATE ON character_leases FOR EACH ROW"
                        " WHEN (OLD.character_id = 2) EXECUTE FUNCTION v15_skip_fn()"));
        std::vector<std::string> before;
        for (const char* t : tables) before.push_back(Dump(c, t));
        std::string err;
        auto reg = PgRegistryStore::Open(e.info[0], err);
        CHECK(reg != nullptr);
        if (!reg) return;
        const WErr r = reg->SetPolicy(1, mmo::services::ControlRole::Map, false);
        if (mode == 0) {
            CHECK(r == WErr::Io);
            for (std::size_t i = 0; i < 5; ++i) {
                const bool same = Dump(c, tables[i]) == before[i];
                if (!same) std::printf("  pg registry revoke rollback: %s changed\n", tables[i]);
                CHECK(same);
            }
            CHECK(c.Run("DROP TRIGGER v15_skip_one ON character_leases"));
        } else if (mode == 1) {
            CHECK(r == WErr::Ok);
            auto q = c.Exec("SELECT COUNT(*) FROM character_leases WHERE character_id IN (1, 2) AND expires_db_ms = 0 AND party_end_db_ms > 0");
            CHECK(q.Ok() && q.I(0, 0) == 2);
            CHECK(third() == third0);  // the non-matching row is untouched
        } else {
            CHECK(r == WErr::Ok);
            CHECK(Dump(c, "character_leases") == before[4]);
        }
    }
}

// v14 -> v15 migration on PG, populated: parties, invites, receipts, counters, u64 bit patterns, the claimed_db_ms
// bounds (exact bigint, saturating), one durable M surviving a reopen; a late failure rolls back everything.
inline bool SeedV14(pg::Conn& c)
{
    Hooks bh;
    bh.blobPrefix = "'\\x";
    bh.blobSuffix = "'::bytea";
    return c.Run("INSERT INTO accounts(id, username, password_hash) VALUES(1, 'm', 'x');"
                 "INSERT INTO characters(id, account_id, name, class_id) VALUES(1, 1, 'a', 0), (2, 1, 'b', 0), (3, 1, 'c', 0),"
                 " (4, 1, 'd', 0), (5, 1, 'e', 0)") &&
           c.Run(V14PopulatedSql()) && c.Run(V14ClaimedTicketsSql(bh));
}
inline void Migration(const std::string& base, pg::Conn& admin, const std::string& schema)
{
    const std::string info = base + " options='-csearch_path=" + schema + "'";
    std::string err;
    for (int failCase = 0; failCase < 2; ++failCase) {
        if (!admin.Run("CREATE SCHEMA " + schema)) { CHECK(!"create migration schema"); return; }
        {
            auto c = pg::Conn::Open(info, err);
            CHECK(c && mmo::store::ApplyPgSchemaUpTo(*c, 14, err));
            if (!c) return;
            CHECK(SeedV14(*c));
            if (failCase) CHECK(c->Run("CREATE TABLE party_auth_presence_v15(x INTEGER)"));  // the v15 step fails late
        }
        auto c = pg::Conn::Open(info, err);
        auto one = [&](const std::string& sql) -> int64_t {
            auto r = c->Exec(sql);
            return r.Ok() && r.Rows() == 1 && !r.IsNull(0, 0) ? r.I(0, 0) : INT64_MIN + 1;
        };
        std::vector<std::string> before;
        for (const char* t : kPaTables) before.push_back(Dump(*c, t));
        PaExplicitUpgradeV15(info);  // C3f: explicit upgrade (default open no longer upgrades)
        auto S = PgPartyAuthorityStore::Open(info, err);  // applies v15
        if (failCase) {
            CHECK(S == nullptr);
            std::printf("  pg migration late failure: open %s, version stays %lld\n", S ? "SUCCEEDED" : "refused",
                        (long long)one("SELECT version FROM mmo_schema_version"));
            CHECK(one("SELECT version FROM mmo_schema_version") == 14);
            bool same = true;
            for (std::size_t i = 0; i < before.size(); ++i) same = same && Dump(*c, kPaTables[i]) == before[i];
            CHECK(same);
            CHECK(one("SELECT COUNT(*) FROM information_schema.columns WHERE table_schema = current_schema()"
                      " AND table_name = 'party_auth_parties' AND column_name = 'pending_election'") == 0);
        } else {
            CHECK(S != nullptr);
            CHECK(one("SELECT version FROM mmo_schema_version") == 15);
            const int64_t M = CheckMigratedPopulated(one);
            for (int i = 0; i < 4; ++i) {
                const int64_t fb = one("SELECT finalize_by_db_ms FROM transfer_tickets WHERE op_id = " + std::to_string(i + 1));
                if (fb != ExpectedFinalizeBy(kClaimBounds[i])) std::printf("  pg migration finalize_by bound %d: got %lld\n", i, (long long)fb);
                CHECK(fb == ExpectedFinalizeBy(kClaimBounds[i]));
            }
            S.reset();
            auto S2 = PgPartyAuthorityStore::Open(info, err);  // reopen: no second migration, same M
            CHECK(S2 != nullptr);
            std::printf("  pg migration populated: version %lld, M %lld, migrated members (state 3) %lld, distinct origins %lld after reopen\n",
                        (long long)one("SELECT version FROM mmo_schema_version"), (long long)M,
                        (long long)one("SELECT COUNT(*) FROM party_auth_presence WHERE state = 3"),
                        (long long)one("SELECT COUNT(DISTINCT offline_since_db_ms) FROM party_auth_presence WHERE state = 3"));
            CHECK(one("SELECT MIN(offline_since_db_ms) FROM party_auth_presence WHERE state = 3") == M &&
                  one("SELECT MAX(offline_since_db_ms) FROM party_auth_presence WHERE state = 3") == M);
        }
        S.reset();
        c.reset();
        admin.Run("DROP SCHEMA " + schema + " CASCADE");
    }
}

// M17 (new-binary half) on PG: a schema at version 16 is refused by every store, version and data unchanged.
inline void FutureVersion(const std::string& base, pg::Conn& admin, const std::string& schema)
{
    if (!admin.Run("CREATE SCHEMA " + schema)) { CHECK(!"create future schema"); return; }
    const std::string info = base + " options='-csearch_path=" + schema + "'";
    std::string err;
    { auto s = PgPartyAuthorityStore::Open(info, err); CHECK(s != nullptr); }
    auto c = pg::Conn::Open(info, err);
    CHECK(c && c->Run("UPDATE mmo_schema_version SET version = 16"));
    if (c) {
        const std::string before = Dump(*c, "party_auth_presence") + Dump(*c, "transfer_tickets");
        std::string e1, e2, e3;
        auto w = PgWorldStore::Open(info, e1);
        auto g = PgGameStore::Open(info, 1000, e2);
        auto p = PgPartyAuthorityStore::Open(info, e3);
        std::printf("  pg future version 16: world %s, game %s, party %s [%s]\n", w ? "OPENED" : "refused", g ? "OPENED" : "refused",
                    p ? "OPENED" : "refused", e3.c_str());
        CHECK(!w && !g && !p);
        auto v = c->Exec("SELECT version FROM mmo_schema_version");
        CHECK(v.Ok() && v.Rows() == 1 && v.I(0, 0) == 16);
        CHECK(Dump(*c, "party_auth_presence") + Dump(*c, "transfer_tickets") == before);
    }
    c.reset();
    admin.Run("DROP SCHEMA " + schema + " CASCADE");
}

// ================================================================== acceptance concurrency (PG-C01..PG-C08)
// Harness rules: every backend PID is read before any second thread touches a connection (one connection, one
// thread); a wait counts only as OWN-PID evidence (pg_stat_activity.wait_event_type = 'Lock' AND the expected
// holder's PID in pg_blocking_pids(waiter)); a worker failure is diagnosed with that worker's pg::Conn::LastFailure
// SQLSTATE; a barrier that is not reached, or a wait that is not observed, fails the case.
inline bool WaitsOn(pg::Conn& obs, int64_t pid, int64_t holder, int ms = 4000)
{
    for (int t = 0; t < ms; t += 5) {
        auto r = obs.Exec("SELECT wait_event_type = 'Lock' AND $2 = ANY(pg_blocking_pids(pid)) FROM pg_stat_activity WHERE pid = $1",
                          { pg::Param::I(pid), pg::Param::I(holder) });
        if (r.Ok() && r.Rows() == 1 && r.Text(0, 0) == "t") return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}
struct RaceR { bool barrier = false, waited = false; };
// Party first: `first` runs on store A (this thread); at A's pre-final check (all of A's locks held) `second` starts
// on its own thread and must be observed blocked by A's PID; then A continues.
template <class F1, class F2>
RaceR PartyFirst(IPartyAuthorityV15& A, int64_t aPid, F1&& first, F2&& second, int64_t bPid, pg::Conn& obs)
{
    std::atomic<bool> inA{ false }, started{ false };
    RaceR r;
    A.SetPreFinalCheckHookForTests([&] {
        if (inA.exchange(true)) return;
        while (!started) std::this_thread::yield();
        r.waited = WaitsOn(obs, bPid, aPid);
    });
    std::thread tb([&] {
        while (!inA) std::this_thread::yield();
        started = true;
        second();
    });
    first();
    r.barrier = inA.exchange(true);
    tb.join();
    A.SetPreFinalCheckHookForTests({});
    return r;
}
// Other path first: an own-schema BEFORE INSERT OR UPDATE trigger on `table` gates the REAL competing transaction
// (registry / game store) on an advisory lock held by `obs`, i.e. after its earlier row locks; `first` runs on its
// thread and must be observed waiting on obs's PID (barrier); then the party op `second` starts on another thread
// and must be observed waiting on first's PID; then the gate opens.
template <class F1, class F2>
RaceR GateFirst(pg::Conn& fx, pg::Conn& obs, const std::string& table, F1&& first, int64_t firstPid, F2&& second, int64_t secondPid)
{
    RaceR r;
    const int64_t K = 1515150151;
    const int64_t obsPid = Pid(obs);
    CHECK(fx.Run("CREATE OR REPLACE FUNCTION v15_gate() RETURNS trigger LANGUAGE plpgsql AS"
                 " $$BEGIN PERFORM pg_advisory_xact_lock_shared(" + std::to_string(K) + "); RETURN NEW; END$$") &&
          fx.Run("CREATE TRIGGER v15_gate BEFORE INSERT OR UPDATE ON " + table + " FOR EACH ROW EXECUTE FUNCTION v15_gate()"));
    CHECK(obs.Run("SELECT pg_advisory_lock(" + std::to_string(K) + ")"));
    std::thread t1([&] { first(); });
    r.barrier = WaitsOn(obs, firstPid, obsPid);
    std::thread t2;
    if (r.barrier) {
        t2 = std::thread([&] { second(); });
        r.waited = WaitsOn(obs, secondPid, firstPid);
    }
    CHECK(obs.Run("SELECT pg_advisory_unlock(" + std::to_string(K) + ")"));
    t1.join();
    if (t2.joinable()) t2.join();
    else second();  // barrier failed: still run it so the iteration ends (the case fails on r.barrier)
    CHECK(fx.Run("DROP TRIGGER v15_gate ON " + table));
    return r;
}

// One concurrency iteration world: the Pair (model + store `cur` on slot k) plus a second party store, the real
// registry and game store and an observer, each on its own connection, PIDs read up front.
struct CW {
    Pair p;
    Env15& e;
    int k;
    PgPartyAuthorityStore* cur = nullptr;
    std::unique_ptr<PgPartyAuthorityStore> other;
    std::unique_ptr<PgRegistryStore> reg;
    std::unique_ptr<PgGameStore> game;
    std::unique_ptr<pg::Conn> obs;
    Ent ent2;
    std::mt19937_64 r2{ 7 };
    int64_t pidCur = 0, pidOther = 0, pidReg = 0, pidGame = 0;
    bool ok = false;
    CW(Hooks& hk, Env15& env, uint64_t seed) : p(hk, seed), e(env), k(env.cur)
    {
        cur = e.st[k].get();
        std::string err;
        other = PgPartyAuthorityStore::Open(e.info[k], err);
        reg = PgRegistryStore::Open(e.info[k], err);
        game = PgGameStore::Open(e.info[k], 1000, err);
        obs = pg::Conn::Open(e.info[k], err);
        if (!other || !reg || !game || !obs) { CHECK(!"open concurrency stores"); return; }
        other->SetClockForTestsV15([this] { return p.mc.now; });
        ent2.rng = &r2;
        other->SetElectionEntropy(&ent2);
        pidCur = Pid(cur->Connection());
        pidOther = Pid(other->Connection());
        pidReg = Pid(reg->Connection());
        pidGame = Pid(game->Connection());
        ok = pidCur && pidOther && pidReg && pidGame;
    }
    pg::Conn& fx() { return *e.fx[k]; }
    int64_t Q(const std::string& sql) { auto r = fx().Exec(sql); return r.Ok() && r.Rows() == 1 && !r.IsNull(0, 0) ? r.I(0, 0) : INT64_MIN; }
    int64_t Receipts() { return Q("SELECT COUNT(*) FROM party_auth_requests"); }
    State Snap() { State s; CHECK(other->SnapshotV15ForTest(s)); return s; }
    void Diag(const char* what, bool okA, bool okB)
    {
        if (!okA) std::printf("  %s: cur [%s]\n", what, cur->Connection().LastFailure().c_str());
        if (!okB) std::printf("  %s: other [%s] reg [%s] game [%s]\n", what, other->Connection().LastFailure().c_str(),
                              reg->Connection().LastFailure().c_str(), game->Connection().LastFailure().c_str());
    }
};
inline bool StOk(mmo::store::StoreStatus s) { return s == mmo::store::StoreStatus::Ok; }
inline void ReportRace(const char* what, int it, const RaceR& r)
{
    if (!r.barrier || !r.waited) std::printf("  %s iteration %d: barrier %d, own-PID wait observed %d\n", what, it, int(r.barrier), int(r.waited));
    CHECK(r.barrier && r.waited);
}

// PG-C01: current authorization vs Registry SetPolicy(disable) -> RevokeBoot. (a) the mutation holds L1..L6 at its
// pre-final check, the registry waits, the mutation commits (already authorized); a replay afterwards is refused.
// (b) the registry holds node A (gated after its node lock), the replay of a committed receipt waits and is then
// refused PeerUnauthorized before replay; a fresh mutation too; no receipt / state change.
inline void PgC01(Hooks& hk, Env15& e, int iters)
{
    for (int order = 0; order < 2; ++order) {
        Case("PG-C01", order == 0 ? "(a) mutation first, Registry SetPolicy(disable) observed waiting; commits authorized, replay later refused"
                                  : "(b) Registry first (gated after its node lock), receipt replay observed waiting; PeerUnauthorized, no receipt",
             [&] {
                 for (int it = 0; it < iters; ++it) {
                     CW w(hk, e, 200 + uint64_t(it));
                     if (!w.ok) return;
                     Pair& p = w.p;
                     CHECK(p.Login(1, A) && p.Login(2, A) && p.Login(3, B));
                     p.MakeParty({ 1, 2, 3 });
                     const uint64_t g = p.G(1);
                     WErr rw = WErr::Io;
                     if (order == 0) {
                         auto au = p.Au(1);
                         mmo::store::PaResult<Outcome> kr;
                         RaceR r = PartyFirst(*w.cur, w.pidCur, [&] { kr = w.cur->Kick(au, g, 3); },
                                              [&] { rw = w.reg->SetPolicy(A.node, mmo::services::ControlRole::Map, false); }, w.pidReg, *w.obs);
                         ReportRace("PG-C01a", it, r);
                         w.Diag("PG-C01a", StOk(kr.status), rw == WErr::Ok);
                         CHECK(StOk(kr.status) && kr.value.result == Result::Ok && rw == WErr::Ok);
                         auto rp = w.cur->Kick(au, g, 3);  // historical result under the revoked peer: refused
                         CHECK(StOk(rp.status) && rp.value.result == kPeerUnauthorized && !rp.value.replayed);
                     } else {
                         // a committed, known receipt: the leader kicks 3 (model and DAL), then its exact replay races
                         const MutationAuth replay = p.Au(1);
                         p.Mut("PG-C01 receipt", [&] { return p.m.Kick(replay, g, 3); }, [&] { return p.d->Kick(replay, g, 3); });
                         const uint64_t g1 = p.G(1);
                         const int64_t r0 = w.Receipts();
                         mmo::store::PaResult<Outcome> ir;
                         RaceR r = GateFirst(w.fx(), *w.obs, "registry_node_policy",
                                             [&] { rw = w.reg->SetPolicy(A.node, mmo::services::ControlRole::Map, false); }, w.pidReg,
                                             [&] { ir = w.cur->Kick(replay, g, 3); }, w.pidCur);
                         ReportRace("PG-C01b", it, r);
                         w.Diag("PG-C01b", StOk(ir.status), rw == WErr::Ok);
                         CHECK(rw == WErr::Ok && StOk(ir.status) && ir.value.result == kPeerUnauthorized && !ir.value.replayed);
                         auto fresh = w.cur->Leave(p.Au(1), g1);
                         CHECK(StOk(fresh.status) && fresh.value.result == kPeerUnauthorized);
                         CHECK(w.Receipts() == r0);
                         State st = w.Snap();
                         CHECK(st.memberOf.count(3) == 0 && st.memberOf.count(1) == 1 && st.parties.begin()->second.party.generation == g1);
                     }
                     CHECK(w.Q("SELECT COUNT(*) FROM character_leases WHERE owner_node = 1 AND expires_db_ms = 0 AND party_end_db_ms > 0") == 2);
                 }
             });
    }
}

// PG-C02: mutation vs the real takeover (PgGameStore Acquire of 2's lease by node 5; the fixture leases are already
// expired for the DB clock, live for the party clock). (a) the Leave holds its locks, Acquire waits; the Leave
// commits; afterwards the old binding cannot replay (LeaseNotOwner). (b) Acquire holds its row locks (gated at its
// lease UPDATE), the Leave waits, then returns LeaseNotOwner; the replay of the committed Accept receipt also.
inline void PgC02(Hooks& hk, Env15& e, int iters)
{
    for (int order = 0; order < 2; ++order) {
        Case("PG-C02", order == 0 ? "(a) Leave first, real Acquire takeover observed waiting; Leave commits once, old binding cannot replay"
                                  : "(b) real Acquire first (gated at its lease write), Leave observed waiting; LeaseNotOwner, no receipt",
             [&] {
                 for (int it = 0; it < iters; ++it) {
                     CW w(hk, e, 300 + uint64_t(it));
                     if (!w.ok) return;
                     Pair& p = w.p;
                     CHECK(p.Login(1, A) && p.Login(2, A));
                     p.MakeParty({ 1, 2 });
                     const uint64_t g = p.G(1), e0 = p.s[2].epoch;
                     const MutationAuth acceptReplay = p.Au(2, true);
                     const auto au = p.Au(2);
                     mmo::store::PaResult<Outcome> lr;
                     bool acq = false;
                     uint64_t newEpoch = 0;
                     auto acquire = [&] {
                         auto r = w.game->AcquireCharacterLease(2, mmo::store::NodeIdentity{ 5, 55 }, 30000);
                         acq = r.ok();
                         if (r.ok()) newEpoch = r.value().epoch;
                     };
                     const int64_t r0 = w.Receipts();
                     if (order == 0) {
                         RaceR r = PartyFirst(*w.cur, w.pidCur, [&] { lr = w.cur->Leave(au, g); }, acquire, w.pidGame, *w.obs);
                         ReportRace("PG-C02a", it, r);
                         w.Diag("PG-C02a", StOk(lr.status), acq);
                         CHECK(StOk(lr.status) && lr.value.result == Result::Ok && acq && newEpoch == e0 + 1);
                         CHECK(w.Receipts() == r0 + 1);
                         auto rp = w.cur->Leave(au, g);
                         CHECK(StOk(rp.status) && rp.value.result == kLeaseNotOwner && !rp.value.replayed);
                     } else {
                         RaceR r = GateFirst(w.fx(), *w.obs, "character_leases", acquire, w.pidGame, [&] { lr = w.cur->Leave(au, g); }, w.pidCur);
                         ReportRace("PG-C02b", it, r);
                         w.Diag("PG-C02b", StOk(lr.status), acq);
                         CHECK(acq && newEpoch == e0 + 1 && StOk(lr.status) && lr.value.result == kLeaseNotOwner);
                         auto rp = w.cur->Accept(acceptReplay, 0, 1);
                         CHECK(StOk(rp.status) && rp.value.result == kLeaseNotOwner && !rp.value.replayed);
                         CHECK(w.Receipts() == r0);
                         State st = w.Snap();
                         CHECK(st.memberOf.count(2) == 1);
                     }
                     // takeover W1: the finalized binding's first end is the old expiry; new owner / epoch
                     CHECK(w.Q("SELECT owner_node FROM character_leases WHERE character_id = 2") == 5 &&
                           w.Q("SELECT epoch FROM character_leases WHERE character_id = 2") == int64_t(e0 + 1) &&
                           w.Q("SELECT party_end_db_ms FROM character_leases WHERE character_id = 2") > 0);
                 }
             });
    }
}

// PG-C03: election (leader 1 on A releases with Leave - R-39 Phase 0: an Offline release keeps the leader; candidates 2 on B, 3 on A; entropy draw 0 picks the first eligible)
// vs Registry SetPolicy(B disable). (a) party first: the election linearizes first, its then-live winner 2 stands
// (model-checked), the later revocation does not change it. (b) registry first: 2 is excluded, 3 wins.
inline void PgC03(Hooks& hk, Env15& e, int iters)
{
    for (int order = 0; order < 2; ++order) {
        Case("PG-C03", order == 0 ? "(a) election first, Registry observed waiting; winner on the node being disabled stands"
                                  : "(b) Registry first (gated), release observed waiting; candidate on the revoked node excluded, other wins",
             [&] {
                 for (int it = 0; it < iters; ++it) {
                     CW w(hk, e, 400 + uint64_t(it));
                     if (!w.ok) return;
                     Pair& p = w.p;
                     CHECK(p.Login(1, A) && p.Login(2, B) && p.Login(3, A));
                     p.MakeParty({ 1, 2, 3 });
                     p.de.q = { 0 };
                     p.me.q = { 0 };
                     const auto au = p.Au(1);
                     mmo::store::PaResult<Outcome> rr;
                     WErr rw = WErr::Io;
                     auto disable = [&] { rw = w.reg->SetPolicy(B.node, mmo::services::ControlRole::Map, false); };
                     RaceR r = order == 0
                                   ? PartyFirst(*w.cur, w.pidCur, [&] { rr = w.cur->ReleasePresenceAndLease(au, ReleaseMode::Leave); }, disable, w.pidReg, *w.obs)
                                   : GateFirst(w.fx(), *w.obs, "registry_node_policy", disable, w.pidReg,
                                               [&] { rr = w.cur->ReleasePresenceAndLease(au, ReleaseMode::Leave); }, w.pidCur);
                     ReportRace(order == 0 ? "PG-C03a" : "PG-C03b", it, r);
                     w.Diag("PG-C03", StOk(rr.status), rw == WErr::Ok);
                     CHECK(StOk(rr.status) && rr.value.result == Result::Ok && rw == WErr::Ok);
                     State st = w.Snap();
                     CHECK(!st.parties.empty());
                     if (st.parties.empty()) continue;
                     const PartyRow& pr = st.parties.begin()->second;
                     if (order == 0) {
                         auto mr = p.m.ReleasePresenceAndLease(au, ReleaseMode::Leave);  // same entropy, registry unchanged
                         CHECK(mr.value == rr.value);
                         CHECK(!pr.pendingElection && pr.party.members.front().id == p.m.Leader(p.m.PartyOf(2)) && pr.party.members.front().id == 2);
                     } else {
                         CHECK(!pr.pendingElection && pr.party.members.front().id == 3);
                     }
                     CHECK(w.cur->LastAttemptsForTest() >= 1);
                 }
             });
    }
}

// PG-C05: AuthorizeBoundDelivery vs Kick of the recipient. (a) Kick first (holds L6 FOR UPDATE at its pre-final
// check), the delivery is observed waiting, then refused. (b) delivery first (holds L1..L6 SHARE at its FC), the Kick
// is observed waiting; the delivery is Ok at its FC instant, then the Kick commits. Reads never write: the final
// state equals the model after the Kick alone.
inline void PgC05(Hooks& hk, Env15& e, int iters)
{
    for (int order = 0; order < 2; ++order) {
        Case("PG-C05", order == 0 ? "(a) Kick first, delivery observed waiting at L6; old grant refused"
                                  : "(b) delivery first (FC barrier), Kick observed waiting at L6; delivery Ok, then Kick; no writes by reads",
             [&] {
                 for (int it = 0; it < iters; ++it) {
                     CW w(hk, e, 500 + uint64_t(it));
                     if (!w.ok) return;
                     Pair& p = w.p;
                     CHECK(p.Login(1, A) && p.Login(2, A) && p.Login(3, B));
                     p.MakeParty({ 1, 2, 3 });
                     auto gr = w.cur->AuthorizeGrant(S, 2, 3);
                     CHECK(StOk(gr.status) && gr.value.result == Result::Ok);
                     const uint64_t g = p.G(1);
                     const auto au = p.Au(1);
                     mmo::store::PaResult<Outcome> kr;
                     mmo::store::PaResult<Result> dr;
                     auto kick = [&] { kr = w.cur->Kick(au, g, 3); };
                     auto deliver = [&] { dr = w.other->AuthorizeBoundDelivery(S, gr.value.grant); };
                     RaceR r = order == 0 ? PartyFirst(*w.cur, w.pidCur, kick, deliver, w.pidOther, *w.obs)
                                          : PartyFirst(*w.other, w.pidOther, deliver, kick, w.pidCur, *w.obs);
                     ReportRace(order == 0 ? "PG-C05a" : "PG-C05b", it, r);
                     w.Diag("PG-C05", StOk(kr.status), StOk(dr.status));
                     CHECK(StOk(kr.status) && kr.value.result == Result::Ok && StOk(dr.status));
                     if (order == 0) CHECK(dr.value != Result::Ok);
                     else CHECK(dr.value == Result::Ok);
                     auto mk = p.m.Kick(au, g, 3);
                     CHECK(mk.value == kr.value);
                     p.Same("PG-C05 after");  // the delivery wrote nothing (dedupe, presence unchanged)
                 }
             });
    }
}

// PG-C06: Release vs reconnect. (a) release first (FR barrier), the same-epoch finalize waits and is refused (the
// lease was revoked); W1 and offline_since = now_f; a real Acquire (new epoch) + finalize then consumes the origin.
// (b) finalize first (new SG, same epoch), the release with the old binding waits and is refused, inert.
inline void PgC06(Hooks& hk, Env15& e, int iters)
{
    for (int order = 0; order < 2; ++order) {
        Case("PG-C06", order == 0 ? "(a) release first, reconnect observed waiting and refused; FR timestamp in W1 + origin; real re-acquire consumes it"
                                  : "(b) reconnect first, stale release observed waiting; refused, inert",
             [&] {
                 for (int it = 0; it < iters; ++it) {
                     CW w(hk, e, 600 + uint64_t(it));
                     if (!w.ok) return;
                     Pair& p = w.p;
                     CHECK(p.Login(1, A) && p.Login(2, A));
                     p.MakeParty({ 1, 2 });
                     const auto au = p.Au(2);
                     const uint64_t e0 = p.s[2].epoch;
                     mmo::store::PaResult<Outcome> rr;
                     mmo::store::PaResult<PresenceReceipt> fr;
                     auto release = [&] { rr = w.cur->ReleasePresenceAndLease(au, ReleaseMode::Offline); };
                     auto finalize = [&] { fr = w.other->FinalizeLoginPresence({ A, 2, e0, 999 }); };
                     RaceR r = order == 0 ? PartyFirst(*w.cur, w.pidCur, release, finalize, w.pidOther, *w.obs)
                                          : PartyFirst(*w.other, w.pidOther, finalize, release, w.pidCur, *w.obs);
                     ReportRace(order == 0 ? "PG-C06a" : "PG-C06b", it, r);
                     w.Diag("PG-C06", StOk(rr.status), StOk(fr.status));
                     CHECK(StOk(rr.status) && StOk(fr.status));
                     State st = w.Snap();
                     if (order == 0) {
                         CHECK(rr.value.result == Result::Ok && fr.value.result != Result::Ok);
                         CHECK(st.presence[2].state == PresenceState::Offline && st.presence[2].offlineSinceDbMs == p.mc.now);
                         CHECK(st.leases[2].partyEndDbMs == p.mc.now && st.leases[2].expiresDbMs == 0 && st.memberOf.count(2));
                         auto a2 = w.game->AcquireCharacterLease(2, Nid(A), 30000);
                         CHECK(a2.ok() && a2.value().epoch == e0 + 1);
                         auto f2 = w.other->FinalizeLoginPresence({ A, 2, e0 + 1, 1000 });
                         CHECK(StOk(f2.status) && f2.value.result == Result::Ok && !f2.value.graceExpiredLeave);
                         State s2 = w.Snap();
                         CHECK(s2.presence[2].state == PresenceState::Online && s2.presence[2].offlineSinceDbMs == 0 &&
                               s2.leases[2].partyEpoch == e0 + 1 && s2.leases[2].partyEndDbMs == 0 && s2.memberOf.count(2));
                     } else {
                         CHECK(fr.value.result == Result::Ok && rr.value.result != Result::Ok);
                         CHECK(st.presence[2].state == PresenceState::Online && st.presence[2].presenceSeq == fr.value.presenceSeq &&
                               st.leases[2].expiresDbMs > 0 && st.leases[2].partyEndDbMs == 0 && st.memberOf.count(2));
                     }
                 }
             });
    }
}

// PG-C07: sweep vs finalize CAS. 1 (map A) crashed, leader 2 (map B) renewed; 1 re-acquires on A. (b) sweep first
// (its candidate transaction holds at FC), the finalize waits; equals the model's sweep-then-finalize. (c) sweep
// paused by the plan hook (after its unlocked plan, before any lock), the finalize commits, the sweep resumes: CAS
// skip, never overwrites the new binding; equals the model's finalize alone. ((a) finalize-first is the existing
// "Sweep vs reconnect" scenario.)
inline void PgC07(Hooks& hk, Env15& e, int iters)
{
    for (int order = 1; order < 3; ++order) {
        Case("PG-C07", order == 1 ? "(b) sweep first (FC barrier), finalize observed waiting; == model sweep then finalize"
                                  : "(c) sweep paused after its plan, finalize commits; stale sweep CAS-skips, new binding kept; == model finalize",
             [&] {
                 for (int it = 0; it < iters; ++it) {
                     CW w(hk, e, 700 + uint64_t(it));
                     if (!w.ok) return;
                     Pair& p = w.p;
                     CHECK(p.Login(1, A) && p.Login(2, B));
                     p.MakeParty({ 2, 1 });
                     const int64_t X = p.m.LeaseOf(1)->expiresDbMs;
                     for (int64_t t = p.mc.now + 20000; t <= X + 100000; t += 20000) { p.mc.now = t; p.Renew(2); }
                     uint64_t ep = 0;
                     CHECK(p.m.AcquireLease(1, A, &ep) == EnvResult::Ok);
                     p.Env();
                     const PresenceClaim pc{ A, 1, ep, 999 };
                     mmo::store::PaResult<PresenceReceipt> fr;
                     mmo::store::PaResult<SweepReport> sr;
                     if (order == 1) {
                         RaceR r = PartyFirst(*w.other, w.pidOther, [&] { sr = w.other->SweepExpiredBindings(A, 64); },
                                              [&] { fr = w.cur->FinalizeLoginPresence(pc); }, w.pidCur, *w.obs);
                         ReportRace("PG-C07b", it, r);
                         auto ms = p.m.SweepExpiredBindings(A, 64);
                         auto mf = p.m.FinalizeLoginPresence(pc);
                         CHECK(StOk(sr.status) && sr.value.markedOffline == 1 && StOk(fr.status) && fr.value == mf.value);
                     } else {
                         bool fired = false;
                         w.other->SetPlanHookForTests([&](int a) {
                             if (a != 0 || fired) return;
                             fired = true;
                             fr = w.cur->FinalizeLoginPresence(pc);  // another connection; the sweep holds no lock yet
                         });
                         sr = w.other->SweepExpiredBindings(A, 64);
                         w.other->SetPlanHookForTests({});
                         CHECK(fired);
                         auto mf = p.m.FinalizeLoginPresence(pc);
                         CHECK(StOk(sr.status) && sr.value.examined == 1 && sr.value.skipped == 1 && sr.value.markedOffline == 0);
                         CHECK(StOk(fr.status) && fr.value == mf.value && fr.value.result == Result::Ok);
                     }
                     w.Diag("PG-C07", StOk(fr.status), StOk(sr.status));
                     p.Same("PG-C07 final");
                 }
             });
    }
}

// PG-C08: grant lock-set replanning. At the first L1 lock trace of an attempt (after the unlocked G1 plan, before
// any lock SQL) the recipient moves to the other map through the REAL path (GameStore Release + Acquire on another
// connection, then FinalizeLogin on the second party store). One move: the attempt's re-read finds a node outside
// its locked L1 set, rolls back, replans and authorizes on the NEW binding (2 attempts). A move at every attempt:
// Io after exactly 3 attempts, no write.
inline void PgC08(Hooks& hk, Env15& e, int iters)
{
    for (int moves = 1; moves <= 3; moves += 2) {
        Case("PG-C08", moves == 1 ? "recipient moved A->B after the grant's plan: rollback + replan, grant binds the new node"
                                  : "recipient moved at every attempt: Io after exactly 3 attempts, nothing written",
             [&] {
                 for (int it = 0; it < iters; ++it) {
                     CW w(hk, e, 800 + uint64_t(it));
                     if (!w.ok) return;
                     Pair& p = w.p;
                     p.m.RegisterNode(3, 31, kRoleMap);
                     p.Env();
                     CHECK(p.Login(1, A) && p.Login(2, A));
                     p.MakeParty({ 1, 2 });
                     int attempts = 0, done = 0, lastLv = 0;
                     uint64_t sg = 5000;
                     State afterMove;
                     PeerIdentity at = A;
                     w.cur->SetLockTraceForTests([&](int lv, int64_t, const std::string&) {
                         if (lv == 1 && lastLv != 1) {
                             ++attempts;
                             if (done < moves) {
                                 ++done;
                                 // the sender stays on A (always in the L1 set): the recipient alternates B / C
                                 const PeerIdentity to = at == B ? PeerIdentity{ 3, 31 } : B;
                                 const int64_t node = w.Q("SELECT owner_node FROM character_leases WHERE character_id = 2"),
                                               boot = w.Q("SELECT owner_boot FROM character_leases WHERE character_id = 2"),
                                               ep = w.Q("SELECT epoch FROM character_leases WHERE character_id = 2"),
                                               exp = w.Q("SELECT expires_db_ms FROM character_leases WHERE character_id = 2");
                                 if (exp > w.Q("SELECT (extract(epoch from clock_timestamp()) * 1000)::bigint"))
                                     CHECK(w.game->ReleaseCharacterLease(mmo::persist::CharacterFence{ 2, { uint64_t(node), uint64_t(boot) }, uint64_t(ep) }).ok());
                                 auto a2 = w.game->AcquireCharacterLease(2, Nid(to), 600000);
                                 CHECK(a2.ok());
                                 auto f2 = w.other->FinalizeLoginPresence({ to, 2, a2.ok() ? a2.value().epoch : 0, ++sg });
                                 CHECK(StOk(f2.status) && f2.value.result == Result::Ok);
                                 at = to;
                                 afterMove = w.Snap();
                             }
                         }
                         lastLv = lv;
                     });
                     auto gr = w.cur->AuthorizeGrant(S, 1, 2);
                     w.cur->SetLockTraceForTests(nullptr);
                     State after = w.Snap();
                     CHECK(StateDiff(afterMove, after) == nullptr);  // the grant wrote nothing
                     if (moves == 1) {
                         if (!(StOk(gr.status) && gr.value.result == Result::Ok && attempts == 2))
                             std::printf("  PG-C08 replan: status %d result %d attempts %d [%s]\n", int(gr.status), int(gr.value.result),
                                         attempts, w.cur->Connection().LastFailure().c_str());
                         CHECK(StOk(gr.status) && gr.value.result == Result::Ok && attempts == 2);
                         CHECK(gr.value.grant.recipient.node == B.node && gr.value.grant.recipient.leaseEpoch == after.presence[2].leaseEpoch);
                     } else {
                         if (!(!StOk(gr.status) && attempts == 3)) std::printf("  PG-C08 exhaustion: status %d attempts %d\n", int(gr.status), attempts);
                         CHECK(!StOk(gr.status) && attempts == 3 && done == 3);
                     }
                 }
             });
    }
}

// PG M01 / M18 structure: columns, constraints and indexes of the v15 tables (schema-qualified names stripped).
inline std::string Structure(pg::Conn& c)
{
    const char* q[3] = {
        "SELECT string_agg(table_name || '.' || column_name || ':' || data_type || ':' || is_nullable || ':' || coalesce(column_default, ''), '|'"
        " ORDER BY table_name, ordinal_position) FROM information_schema.columns WHERE table_schema = current_schema()"
        " AND (table_name LIKE 'party_auth_%' OR table_name IN ('character_leases', 'transfer_tickets', 'characters'))",
        "SELECT string_agg(conrelid::regclass::text || '.' || conname || ':' || pg_get_constraintdef(oid), '|' ORDER BY conrelid::regclass::text, conname)"
        " FROM pg_constraint WHERE connamespace = current_schema()::regnamespace",
        "SELECT string_agg(tablename || '.' || indexname || ':' || replace(indexdef, current_schema() || '.', ''), '|' ORDER BY tablename, indexname)"
        " FROM pg_indexes WHERE schemaname = current_schema()" };
    std::string out;
    for (const char* s : q) {
        auto r = c.Exec(s);
        out += (r.Ok() && r.Rows() == 1 ? r.Text(0, 0) : std::string("ERR")) + "\n";
    }
    return out;
}
inline Hooks ConnHooks(pg::Conn& c)
{
    Hooks k;
    k.exec = [&c](const std::string& sql) { return c.Run(sql); };
    k.scalar = [&c](const std::string& sql) -> int64_t { auto r = c.Exec(sql); return r.Ok() && r.Rows() == 1 && !r.IsNull(0, 0) ? r.I(0, 0) : INT64_MIN; };
    k.dump = [&c](const std::string& t) { return Dump(c, t); };
    k.blobPrefix = "'\\x";
    k.blobSuffix = "'::bytea";
    k.boolTrue = "TRUE";
    k.boolFalse = "FALSE";
    return k;
}
inline void PgMigrationStructure(const std::string& base, pg::Conn& admin, const std::string& schema)
{
    std::string err;
    int n = 0;
    auto world = [&](int version, bool rich, std::string& structure, bool reopen) -> bool {
        const std::string sch = schema + "_pa15s" + std::to_string(n++);
        if (!admin.Run("CREATE SCHEMA " + sch)) return false;
        const std::string info = base + " options='-csearch_path=" + sch + "'";
        bool ok = true;
        {
            auto c = pg::Conn::Open(info, err);
            ok = c && (version == 0 || mmo::store::ApplyPgSchemaUpTo(*c, version, err));
            if (ok && rich) { Hooks k = ConnHooks(*c); ok = c->Run(V14RichSql(k)); }
        }
        for (int open = 0; ok && open < (reopen ? 3 : 1); ++open) {
            PaExplicitUpgradeV15(info);  // C3f: explicit upgrade (default open no longer upgrades)
            auto s = PgPartyAuthorityStore::Open(info, err);
            ok = s != nullptr;
            auto c = pg::Conn::Open(info, err);
            Hooks k = ConnHooks(*c);
            CHECK(k.scalar("SELECT version FROM mmo_schema_version") == 15);
            if (!rich) {
                for (const char* t : { "party_auth_parties", "party_auth_members", "party_auth_invites", "party_auth_sessions",
                                       "party_auth_requests", "transfer_tickets", "character_leases" })
                    CHECK(k.scalar(std::string("SELECT COUNT(*) FROM ") + t) == 0);
                CHECK(k.scalar("SELECT next_party_id + next_invite_id + next_epoch FROM party_auth_counters") == 3);
                if (open == 0)
                    CHECK(c->Run("INSERT INTO party_auth_presence(character_id, state, node, boot, lease_epoch, session_gen,"
                                 " presence_seq, offline_since_db_ms, logout_intent) VALUES(9, 0, 0, 0, 0, 1, 1, 0, 0)"));
                CHECK(k.scalar("SELECT COUNT(*) FROM party_auth_presence") == 1);
            }
            if (open == 0) structure = Structure(*c);
            else CHECK(Structure(*c) == structure);
        }
        admin.Run("DROP SCHEMA " + sch + " CASCADE");
        return ok;
    };
    std::string s0, s13, s14;
    Case("M01 (pg)", "fresh 0 and 13 -> 15, reopened twice: version 15, no rows invented, no rerun/reset, identical structure", [&] {
        CHECK(world(0, false, s0, true));
        CHECK(world(13, false, s13, true));
        CHECK(!s0.empty() && s0 == s13);
    });
    Case("M18 (pg structural) + M03/M07/M08/M19 PG side", "populated 14 -> 15: columns / constraints / indexes == fresh 15; requests->sessions FK;"
         " no party FK to characters / leases / tickets", [&] {
        CHECK(world(14, true, s14, true));
        if (s14 != s0) std::printf("  M18 structure differs:\n--- fresh\n%s--- migrated\n%s", s0.c_str(), s14.c_str());
        CHECK(s14 == s0);
        CHECK(s0.find("party_auth_requests.party_auth_requests_actor_id_presence_seq_fkey:FOREIGN KEY (actor_id, presence_seq) REFERENCES party_auth_sessions(actor_id, presence_seq)") != std::string::npos);
        std::size_t fk = 0;
        for (std::size_t p = s0.find("FOREIGN KEY"); p != std::string::npos; p = s0.find("FOREIGN KEY", p + 1)) {
            const std::size_t ls = s0.rfind('|', p), le = s0.find('|', p);
            const std::string item = s0.substr(ls == std::string::npos ? 0 : ls + 1, (le == std::string::npos ? s0.size() : le) - (ls == std::string::npos ? 0 : ls + 1));
            if (item.rfind("party_auth_", 0) == 0) {
                ++fk;
                CHECK(item.find("REFERENCES characters") == std::string::npos && item.find("REFERENCES character_leases") == std::string::npos &&
                      item.find("REFERENCES transfer_tickets") == std::string::npos);
            }
        }
        std::printf("  M18 party_auth FKs: %zu\n", fk);
    });
}

// PG M16: late v15 migration failure through the public open: (1) after the presence copy (a fixture trigger on
// party_auth_parties fails the pending_election UPDATE), (2) after the ticket update (a pre-existing CHECK named
// transfer_tickets_finalize_by makes the final ADD CONSTRAINT fail). Version 14, data and structure unchanged; the
// fault removed, the retry migrates once; a reopen keeps 15 and M.
inline void PgM16(const std::string& base, pg::Conn& admin, const std::string& schema)
{
    const char* what[3] = { "", "after the presence copy", "after the ticket update" };
    for (int pt = 1; pt <= 2; ++pt) {
        Case("M16 (pg)", std::string("late failure ") + what[pt] + ": public open refused, v14 intact; retry migrates once; reopen keeps 15", [&] {
            const std::string sch = schema + "_pa15f16" + std::to_string(pt);
            if (!admin.Run("CREATE SCHEMA " + sch)) { CHECK(!"schema"); return; }
            const std::string info = base + " options='-csearch_path=" + sch + "'";
            std::string err;
            auto c = pg::Conn::Open(info, err);
            CHECK(c && mmo::store::ApplyPgSchemaUpTo(*c, 14, err));
            if (!c) return;
            Hooks k = ConnHooks(*c);
            CHECK(c->Run(V14RichSql(k)));
            if (pt == 1)
                CHECK(c->Run("CREATE FUNCTION v15_m16_fail() RETURNS trigger LANGUAGE plpgsql AS $$BEGIN RAISE EXCEPTION 'v15 m16'; END$$") &&
                      c->Run("CREATE TRIGGER v15_m16 BEFORE UPDATE ON party_auth_parties FOR EACH ROW EXECUTE FUNCTION v15_m16_fail()"));
            else
                CHECK(c->Run("ALTER TABLE transfer_tickets ADD CONSTRAINT transfer_tickets_finalize_by CHECK (true)"));
            std::vector<std::string> before;
            for (const char* t : kPaTables) before.push_back(Dump(*c, t));
            const std::string st0 = Structure(*c);
            PaExplicitUpgradeV15(info);  // C3f: explicit upgrade, fails under the fault
            { auto s = PgPartyAuthorityStore::Open(info, err); CHECK(s == nullptr); }
            CHECK(k.scalar("SELECT version FROM mmo_schema_version") == 14);
            bool same = true;
            for (std::size_t i = 0; i < before.size(); ++i) same = same && Dump(*c, kPaTables[i]) == before[i];
            CHECK(same && Structure(*c) == st0);
            if (pt == 1) CHECK(c->Run("DROP TRIGGER v15_m16 ON party_auth_parties"));
            else CHECK(c->Run("ALTER TABLE transfer_tickets DROP CONSTRAINT transfer_tickets_finalize_by"));
            PaExplicitUpgradeV15(info);  // C3f: explicit upgrade, fault removed
            { auto s = PgPartyAuthorityStore::Open(info, err); CHECK(s != nullptr); }
            CHECK(k.scalar("SELECT version FROM mmo_schema_version") == 15);
            const int64_t M = CheckMigratedPopulated(k.scalar);
            CheckMigratedRich(k, M);
            { auto s = PgPartyAuthorityStore::Open(info, err); CHECK(s != nullptr); }
            CHECK(k.scalar("SELECT COUNT(*) FROM party_auth_presence WHERE state = 3 AND offline_since_db_ms <> " + std::to_string(M)) == 0);
            c.reset();
            admin.Run("DROP SCHEMA " + sch + " CASCADE");
        });
    }
}

inline void RunPgV15(const std::string& base, pg::Conn& admin, const std::string& schema)
{
    Env15 e;
    e.base = base;
    e.admin = &admin;
    e.schema = schema;
    const std::string sch[2] = { schema + "_pa15", schema + "_pa15b" };
    bool ok = true;
    std::string err;
    for (int k = 0; k < 2 && ok; ++k) {
        ok = admin.Run("CREATE SCHEMA " + sch[k]);
        e.info[k] = base + " options='-csearch_path=" + sch[k] + " -clock_timeout=5000'";
        e.fx[k] = ok ? pg::Conn::Open(e.info[k], err) : nullptr;
        e.st[k] = e.fx[k] ? PgPartyAuthorityStore::Open(e.info[k], err) : nullptr;  // applies the schema
        ok = ok && e.st[k] != nullptr;
    }
    if (!ok) { std::printf("FAIL: v15 schemas: %s\n", err.c_str()); g_fail++; }
    else {
        Hooks hk = MakeHooks(e);
        const bool quick = std::getenv("MMO_V15_QUICK") != nullptr;  // debugging aid: only the acceptance concurrency
        if (!quick) {
            RunAll(hk, 1000);  // 3 seeds x 1000
            RunAcceptance(hk);
            RunLeaderGrace(hk, 300);  // R-39 Phase 0 leader-grace policy
            e.DropMig();
        }
        hk.fresh();
        if (!quick) Concurrency(e, hk, 60);
        const int kAccIter = 10;
        PgC01(hk, e, kAccIter);
        PgC02(hk, e, kAccIter);
        PgC03(hk, e, kAccIter);
        PgC05(hk, e, kAccIter);
        PgC06(hk, e, kAccIter);
        PgC07(hk, e, kAccIter);
        PgC08(hk, e, kAccIter);
        for (int mode = 1; mode <= 2; ++mode) {
            const char* nm = mode == 1 ? "FinalizeTransferWithPresence(A) (real issued + claimed ticket)" : "SweepExpiredBindings (A's candidate tx)";
            Case("PG-C04", std::string("K2 ") + nm + " vs fenced TransferGuildLeader(B->A), N-X: 20/20 real own-PID waits, no Io, no 40P01/55P03", [&] {
                int64_t dlm = 0;
                int wm = 0, tom = 0;
                auto r = K2(e, 20, false, dlm, wm, &tom, mode);
                std::printf("  K2 mode %d N-X: %d iterations, own-PID waits %d, Io %d, own 40P01 %lld, own 55P03 %d\n", mode, r.second, wm,
                            r.first, (long long)dlm, tom);
                CHECK(r.second == 20 && r.first == 0 && wm == 20 && dlm == 0 && tom == 0);
            });
            Case("PG-C04", std::string("K2 ") + nm + " NEGATIVE CONTROL (characters FOR UPDATE): deadlock or lock timeout reproduced", [&] {
                int64_t dlm = 0;
                int wm = 0, tom = 0;
                auto r = K2(e, 3, true, dlm, wm, &tom, mode);
                std::printf("  K2 mode %d NEGATIVE: %d iterations, own-PID waits %d, Io %d, own 40P01 %lld, own 55P03 %d\n", mode, r.second,
                            wm, r.first, (long long)dlm, tom);
                CHECK(r.second == 3 && r.first > 0 && dlm + tom > 0);
            });
        }
        int64_t dl = 0;
        int w = 0;
        int kto = 0;
        auto k2 = K2(e, 60, false, dl, w, &kto);
        std::printf("  K2 party Release(A) vs fenced guild TransferLeader(B->A), N-X FOR SHARE: %d iterations, party observed"
                    " Lock-waiting on the guild pid %d, %d with Io, own 40P01 %lld, own 55P03 %d\n", k2.second, w, k2.first,
                    (long long)dl, kto);
        CHECK(k2.second == 60 && k2.first == 0 && w == 60 && dl == 0 && kto == 0);
        if (k2.second == 60 && k2.first == 0 && w == 60 && dl == 0 && kto == 0) std::printf("  PASS K2 (60/60, real waits, no 40P01)\n");
        int64_t dlx = 0;
        int wx = 0, tox = 0;
        auto neg = K2(e, 5, true, dlx, wx, &tox);
        std::printf("  K2 NEGATIVE CONTROL (characters FOR UPDATE): %d iterations, party observed waiting %d, %d with Io,"
                    " own 40P01 %lld, own 55P03 %d\n", neg.second, wx, neg.first, (long long)dlx, tox);
        CHECK(neg.second == 5 && neg.first > 0 && dlx + tox > 0);
        if (neg.second == 5 && neg.first > 0 && dlx + tox > 0) std::printf("  PASS K2 negative control (deadlock/timeout reproduced)\n");
        Section("pg lease epoch MAX/MAX-1 takeover + AddMs bounds", [&] { LeaseBounds(e); });
        Case("SQL-02 (pg)", "registry RevokeBoot: selective 2->1 skip -> Io + full rollback; no fault -> exactly the 2 matching rows;"
             " third non-matching row untouched; empty set -> Ok", [&] { RegistryRevokeSilentZero(e); });
    }
    e.DropMig();
    for (int k = 0; k < 2; ++k) { e.gs[k].reset(); e.rs[k].reset(); e.st[k].reset(); e.fx[k].reset(); }
    for (int k = 0; k < 2; ++k) admin.Run("DROP SCHEMA IF EXISTS " + sch[k] + " CASCADE");
    Section("pg populated v14->v15 migration + late-failure rollback", [&] { Migration(base, admin, schema + "_pa15m"); });
    Section("pg future version 16 refused (new binary), unchanged", [&] { FutureVersion(base, admin, schema + "_pa15f"); });
    PgMigrationStructure(base, admin, schema);
    PgM16(base, admin, schema);
}
}  // namespace pa15pg
