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
#include "party_authority_v15_cases.h"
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
        auto p = st.presence.find(kv.second.party.members.front().id);
        if (p == st.presence.end() || p->second.state != PresenceState::Online) return false;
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
    int slot = 0, cur = 0;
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
        CHECK(Reset(*e.fx[k]));
        std::string err;
        e.st[k] = PgPartyAuthorityStore::Open(e.info[k], err);
        if (!e.st[k]) { std::printf("FAIL: reopen v15 store: %s\n", err.c_str()); std::abort(); }
        return e.st[k].get();
    };
    hk.select = [&e](IPartyAuthorityV15* s) {
        for (int k = 0; k < 2; ++k) if (e.st[k] && static_cast<IPartyAuthorityV15*>(e.st[k].get()) == s) e.cur = k;
    };
    hk.exec = [&e](const std::string& sql) {
        const bool ok = e.fx[e.cur]->Run(sql);
        if (!ok && sql.find("v15") == std::string::npos) std::printf("  sql error: %s\n", e.fx[e.cur]->LastError().c_str());
        return ok;
    };
    hk.scalar = [&e](const std::string& sql) -> int64_t {
        auto r = e.fx[e.cur]->Exec(sql);
        return r.Ok() && r.Rows() == 1 && !r.IsNull(0, 0) ? r.I(0, 0) : INT64_MIN;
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
            case 4: {  // leader 1 (node A) releases -> election among {2 (A), 3 (B)}; node B's boot is retired meanwhile
                auto a1 = p.Au(1);
                Race(*cur, [&] { return ok(cur->ReleasePresenceAndLease(a1, ReleaseMode::Offline).status); },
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
inline std::pair<int, int> K2(Env15& e, int iterations, bool exclusive, int64_t& deadlocks, int& waits, int* timeouts = nullptr)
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
        auto rel = pa->ReleasePresenceAndLease(aa, ReleaseMode::Offline);
        const std::string partyMsg = rel.status != mmo::store::StoreStatus::Ok ? pa->Connection().LastFailure() : std::string();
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
        if (!exclusive && rel.status == mmo::store::StoreStatus::Ok) CHECK(ILeadAll(*pa));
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
        CHECK(c.Run("INSERT INTO characters(id, account_id, name, class_id) VALUES(1, 1, 'r1', 0), (2, 1, 'r2', 0);"
                    "INSERT INTO registry_nodes(node_id, active_boot, registration_epoch, role) VALUES(1, 11, 1, 3);"
                    "INSERT INTO registry_node_policy(node_id, authorized_role, enabled) VALUES(1, 3, TRUE);"
                    "INSERT INTO world_regions(world_id, map_id, region_id, owner_node, owner_boot, epoch, lease_expires_ms)"
                    " VALUES(1, 1, 1, 1, 11, 1, 9000000000000);"
                    "INSERT INTO region_ready_proof(world_id, map_id, region_id, owner_node, owner_boot, owner_epoch,"
                    " registration_epoch, replayed_through, expires_db_ms) VALUES(1, 1, 1, 1, 11, 1, 1, 0, 9000000000000);"
                    "INSERT INTO character_leases(character_id, owner_node, owner_boot, epoch, expires_db_ms, party_epoch,"
                    " party_end_db_ms) VALUES(1, 1, " + boot + ", 5, 9000000000000, 5, 0), (2, 1, " + boot + ", 7, 9000000000000, 7, 0)"));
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
            auto q = c.Exec("SELECT COUNT(*) FROM character_leases WHERE expires_db_ms = 0 AND party_end_db_ms > 0");
            CHECK(q.Ok() && q.I(0, 0) == 2);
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

inline void RunPgV15(const std::string& base, pg::Conn& admin, const std::string& schema)
{
    Env15 e;
    e.base = base;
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
        RunAll(hk, 1000);  // 3 seeds x 1000
        Concurrency(e, hk, 60);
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
        Section("pg registry RevokeBoot selective skip -> full rollback; no-fault and empty-set controls",
                [&] { RegistryRevokeSilentZero(e); });
    }
    for (int k = 0; k < 2; ++k) { e.st[k].reset(); e.fx[k].reset(); }
    for (int k = 0; k < 2; ++k) admin.Run("DROP SCHEMA IF EXISTS " + sch[k] + " CASCADE");
    Section("pg populated v14->v15 migration + late-failure rollback", [&] { Migration(base, admin, schema + "_pa15m"); });
    Section("pg future version 16 refused (new binary), unchanged", [&] { FutureVersion(base, admin, schema + "_pa15f"); });
}
}  // namespace pa15pg
