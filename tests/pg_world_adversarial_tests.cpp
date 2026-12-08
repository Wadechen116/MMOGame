// Real PostgreSQL fault/concurrency tests. Own isolated schema only; no daemon termination.
// MMO_PG_CONNINFO unset -> 77; configured but unavailable/injection unsuccessful -> failure.
#include "PgWorldStore.h"
#include "PgGameStore.h"
#include "PgRegistryStore.h"

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

using namespace mmo;
using namespace mmo::store;
using pg::Param;
using Clock = std::chrono::steady_clock;

namespace {
int checks = 0;
void Check(bool ok, const char* expression, int line)
{
    if (!ok) throw std::runtime_error("line " + std::to_string(line) + ": " + expression);
    ++checks;
}
#define REQUIRE(c) Check(bool(c), #c, __LINE__)

template<class T> bool Ok(const WResult<T>& r) { return std::holds_alternative<T>(r); }
template<class T> WErr Error(const WResult<T>& r) { return Ok(r) ? WErr::Ok : std::get<WErr>(r); }
template<class T> const T& Value(const WResult<T>& r) { return std::get<T>(r); }

int64_t Scalar(pg::Conn& c, const std::string& sql, const std::vector<Param>& params = {})
{
    auto r = c.Exec(sql, params);
    REQUIRE(r.Ok() && r.Rows() == 1 && !r.IsNull(0, 0));
    return r.I(0, 0);
}

std::unique_ptr<PgWorldStore> Open(const std::string& conninfo)
{
    std::string error;
    auto store = PgWorldStore::Open(conninfo, error);
    // Never log raw libpq errors / conninfo: tests may be supplied credentials by a runner.
    if (!store) throw std::runtime_error("could not open isolated PostgreSQL store");
    // Legacy region-transaction fixtures deliberately bypass actor leases only here.
    store->AllowUnfencedActorsForTests(true);
    return store;
}

int64_t Character(pg::Conn& c, const std::string& name)
{
    const int64_t account = Scalar(c,
        "INSERT INTO accounts(username,password_hash) VALUES($1,'test-only') RETURNING id", {Param::T(name)});
    return Scalar(c, "INSERT INTO characters(account_id,name,class_id) VALUES($1,$2,0) RETURNING id",
        {Param::I(account), Param::T(name)});
}

struct Balances {
    int64_t exp, gold, version, items;
    bool operator==(const Balances& other) const
    { return exp == other.exp && gold == other.gold && version == other.version && items == other.items; }
};
Balances Load(pg::Conn& c, int64_t id)
{
    auto r = c.Exec("SELECT exp,gold,data_version,"
        "(SELECT COALESCE(sum(count),0) FROM inventory WHERE character_id=$1) FROM characters WHERE id=$1",
        {Param::I(id)});
    REQUIRE(r.Ok() && r.Rows() == 1);
    return {r.I(0,0), r.I(0,1), r.I(0,2), r.I(0,3)};
}

struct Fixture {
    std::string conninfo;
    std::unique_ptr<PgWorldStore> store;
    RegionKey region;
    Fence fence;
    uint64_t mob, drop;
    int64_t hero, rival;
    explicit Fixture(const std::string& connection, uint64_t caseId)
        : conninfo(connection), store(Open(connection)), region{100,1,caseId},
          fence{region,{10,1},1}, mob(caseId*100+1), drop(caseId*100+2),
          hero(Character(store->Connection(), "hero"+std::to_string(caseId))),
          rival(Character(store->Connection(), "rival"+std::to_string(caseId)))
    {
        auto lease = store->Acquire(region, fence.owner, 30000);
        REQUIRE(Ok(lease) && Value(lease).epoch == 1);
        auto spawn = store->Append(fence, {caseId,1}, 0, {{0,0,10,"spawn"}},
            {{mob,2,1,1,true,"hp=100"}});
        REQUIRE(Ok(spawn) && Value(spawn) == 1);
    }
    KillRequest Kill() const
    {
        KillRequest k;
        k.request = {region.region,2}; k.entityId = mob; k.generation = 1;
        k.killerCharacterId = hero; k.expReward = 50; k.goldReward = 30;
        k.drops = {{drop,1,7,2}}; k.finalState = "hp=0"; k.eventPayload = "kill";
        return k;
    }
    PickupRequest Pickup(int64_t actor, uint64_t requestLo) const
    {
        PickupRequest p;
        p.request = {region.region,requestLo}; p.entityId = drop; p.generation = 1;
        p.characterId = actor; p.maxSlots = 40; p.eventPayload = "pickup";
        return p;
    }
    void Killed()
    {
        auto k = store->CommitKill(fence,1,Kill());
        REQUIRE(Ok(k) && !Value(k).replayed && Value(k).seq == 2);
    }
    void World(uint64_t seq, bool alive, size_t items)
    {
        auto snapshot = store->LoadRegion(region);
        REQUIRE(Ok(snapshot));
        const auto& s = Value(snapshot);
        REQUIRE(s.lease.committedSeq == seq && s.entities.size() == 1 && s.items.size() == items);
        REQUIRE(s.entities[0].entityId == mob && s.entities[0].generation == 1);
        REQUIRE(s.entities[0].alive == alive && s.entities[0].version == (alive ? 1u : 2u));
        REQUIRE(s.entities[0].state == (alive ? "hp=100" : "hp=0"));
        if (items) REQUIRE(s.items[0].entityId == drop && s.items[0].count == 2);
        auto events = store->ReadEvents(region,0,100);
        REQUIRE(Ok(events) && Value(events).size() == seq);
        for (size_t i = 0; i < Value(events).size(); ++i) REQUIRE(Value(events)[i].seq == i+1);
    }
    int64_t Requests()
    { return Scalar(store->Connection(), "SELECT count(*) FROM world_requests WHERE request_hi=$1", {Param::I(int64_t(region.region))}); }
    int64_t TakenBy()
    { return Scalar(store->Connection(), "SELECT taken_by FROM world_ground_items WHERE world_id=100 AND entity_id=$1", {Param::I(int64_t(drop))}); }
};

// Gate arrival is reported on failure too. No connection crosses a thread boundary.
struct Gate {
    std::mutex mutex;
    std::condition_variable cv;
    int ready = 0;
    bool start = false;
    bool Arrive()
    {
        std::unique_lock<std::mutex> lock(mutex);
        ++ready; cv.notify_all();
        return cv.wait_for(lock,std::chrono::seconds(10),[&]{return start;});
    }
    void FailedArrival()
    { std::lock_guard<std::mutex> lock(mutex); ++ready; cv.notify_all(); }
    bool Start(int expected)
    {
        std::unique_lock<std::mutex> lock(mutex);
        const bool all = cv.wait_for(lock,std::chrono::seconds(10),[&]{return ready == expected;});
        start = true; cv.notify_all();
        return all;
    }
};
struct Join {
    std::thread& thread;
    ~Join() { if (thread.joinable()) thread.join(); }
};

void Race(const std::string& conninfo)
{
    Fixture f(conninfo,1); f.Killed();
    Gate gate;
    std::array<WResult<PickupOutcome>,2> results{WErr::Io,WErr::Io};
    std::array<std::exception_ptr,2> errors;
    const std::array<PickupRequest,2> requests{f.Pickup(f.hero,3),f.Pickup(f.rival,4)};
    auto worker = [&](size_t index) {
        bool arrived = false;
        try {
            auto own = Open(conninfo);
            arrived = true;
            if (!gate.Arrive()) throw std::runtime_error("pickup gate timed out");
            results[index] = own->CommitPickup(f.fence,2,requests[index]);
        } catch (...) {
            errors[index] = std::current_exception();
            if (!arrived) gate.FailedArrival();
        }
    };
    std::thread first(worker,0); Join firstJoin{first};
    std::thread second(worker,1); Join secondJoin{second};
    const bool started = gate.Start(2);
    first.join(); second.join();
    REQUIRE(started);
    for (const auto& error : errors) if (error) std::rethrow_exception(error);
    REQUIRE(Ok(results[0]) != Ok(results[1]));
    const size_t winner = Ok(results[0]) ? 0 : 1, loser = 1-winner;
    REQUIRE(Value(results[winner]).seq == 3 && !Value(results[winner]).replayed);
    REQUIRE(Error(results[loser]) == WErr::Conflict || Error(results[loser]) == WErr::AlreadyTaken);
    auto after = f.store->CommitPickup(f.fence,3,requests[loser]);
    REQUIRE(Error(after) == WErr::AlreadyTaken);
    REQUIRE(f.TakenBy() == requests[winner].characterId);
    REQUIRE((Load(f.store->Connection(),f.hero) == Balances{50,30,winner == 0 ? 2 : 1,winner == 0 ? 2 : 0}));
    REQUIRE((Load(f.store->Connection(),f.rival) == Balances{0,0,winner == 1 ? 1 : 0,winner == 1 ? 2 : 0}));
    REQUIRE(f.Requests() == 3);
    REQUIRE(Scalar(f.store->Connection(), "SELECT count(*) FROM inventory WHERE item_id=7 AND character_id IN ($1,$2)",
        {Param::I(f.hero),Param::I(f.rival)}) == 1);
    f.World(3,false,0);
    f.store.reset(); f.store = Open(conninfo);
    auto replay = f.store->CommitPickup(f.fence,2,requests[winner]);
    REQUIRE(Ok(replay) && Value(replay).replayed && Value(replay).seq == 3 && Value(replay).slot == 0);
    REQUIRE(f.Requests() == 3 && f.TakenBy() == requests[winner].characterId);
    REQUIRE((Load(f.store->Connection(),f.hero) == Balances{50,30,winner == 0 ? 2 : 1,winner == 0 ? 2 : 0}));
    REQUIRE((Load(f.store->Connection(),f.rival) == Balances{0,0,winner == 1 ? 1 : 0,winner == 1 ? 2 : 0}));
    f.World(3,false,0);
}

void LateRollback(const std::string& conninfo)
{
    Fixture f(conninfo,2);
    auto& c = f.store->Connection();
    // A nontransactional sequence proves the late trigger actually fired even though the write rolls back.
    REQUIRE(c.Run("CREATE SEQUENCE injected_requests; CREATE FUNCTION reject_request() RETURNS trigger LANGUAGE plpgsql AS $$ "
        "BEGIN IF NEW.request_hi=2 THEN PERFORM nextval('injected_requests'); "
        "RAISE EXCEPTION 'injected late request failure' USING ERRCODE='P0001'; END IF; RETURN NEW; END $$; "
        "CREATE TRIGGER reject_request BEFORE INSERT ON world_requests FOR EACH ROW EXECUTE FUNCTION reject_request()"));
    auto kill = f.store->CommitKill(f.fence,1,f.Kill());
    REQUIRE(Error(kill) == WErr::Io);
    REQUIRE(Scalar(c,"SELECT CASE WHEN is_called THEN last_value ELSE -1 END FROM injected_requests") == 1);
    REQUIRE((Load(c,f.hero) == Balances{0,0,0,0}));
    REQUIRE(Scalar(c,"SELECT count(*) FROM world_kills WHERE world_id=100 AND entity_id=$1",{Param::I(int64_t(f.mob))}) == 0);
    REQUIRE(Scalar(c,"SELECT count(*) FROM world_ground_items WHERE world_id=100 AND entity_id=$1",{Param::I(int64_t(f.drop))}) == 0);
    REQUIRE(f.Requests() == 1);
    f.World(1,true,0);
    REQUIRE(c.Run("DROP TRIGGER reject_request ON world_requests"));
    f.Killed();
    REQUIRE((Load(c,f.hero) == Balances{50,30,1,0}));
    REQUIRE(c.Run("CREATE TRIGGER reject_request BEFORE INSERT ON world_requests FOR EACH ROW EXECUTE FUNCTION reject_request()"));
    const auto pickupRequest = f.Pickup(f.hero,3);
    auto pickup = f.store->CommitPickup(f.fence,2,pickupRequest);
    REQUIRE(Error(pickup) == WErr::Io);
    REQUIRE(Scalar(c,"SELECT CASE WHEN is_called THEN last_value ELSE -1 END FROM injected_requests") == 2);
    REQUIRE((Load(c,f.hero) == Balances{50,30,1,0}));
    REQUIRE(f.TakenBy() == 0 && f.Requests() == 2);
    f.World(2,false,1);
    REQUIRE(c.Run("DROP TRIGGER reject_request ON world_requests"));
    pickup = f.store->CommitPickup(f.fence,2,pickupRequest);
    REQUIRE(Ok(pickup) && !Value(pickup).replayed && Value(pickup).seq == 3);
    auto replay = f.store->CommitPickup(f.fence,2,pickupRequest);
    REQUIRE(Ok(replay) && Value(replay).replayed);
    REQUIRE((Load(c,f.hero) == Balances{50,30,2,2}));
    REQUIRE(f.TakenBy() == f.hero && f.Requests() == 3);
    f.World(3,false,0);
}

void SlowExpiry(const std::string& conninfo)
{
    Fixture f(conninfo,3);
    auto& c = f.store->Connection();
    REQUIRE(c.Run("CREATE SEQUENCE slow_updates; CREATE FUNCTION slow_character() RETURNS trigger LANGUAGE plpgsql AS $$ "
        "BEGIN PERFORM nextval('slow_updates'); PERFORM pg_sleep(0.35); RETURN NEW; END $$; "
        "CREATE TRIGGER slow_character BEFORE UPDATE ON characters FOR EACH ROW EXECUTE FUNCTION slow_character()"));
    auto lease = f.store->Renew(f.fence,150);
    REQUIRE(Ok(lease));
    auto killed = f.store->CommitKill(f.fence,1,f.Kill());
    REQUIRE(Error(killed) == WErr::ExpiredLease);
    REQUIRE(Scalar(c,"SELECT CASE WHEN is_called THEN last_value ELSE -1 END FROM slow_updates") == 1);
    REQUIRE(Scalar(c,"SELECT (extract(epoch FROM clock_timestamp())*1000)::bigint") >= Value(lease).expiresAtMs);
    REQUIRE((Load(c,f.hero) == Balances{0,0,0,0}));
    REQUIRE(f.Requests() == 1);
    REQUIRE(Scalar(c,"SELECT count(*) FROM world_kills WHERE world_id=100 AND entity_id=$1",{Param::I(int64_t(f.mob))}) == 0);
    REQUIRE(Scalar(c,"SELECT count(*) FROM world_ground_items WHERE world_id=100 AND entity_id=$1",{Param::I(int64_t(f.drop))}) == 0);
    f.World(1,true,0);
    REQUIRE(c.Run("DROP TRIGGER slow_character ON characters"));
    const NodeIdentity replacement{20,1};
    auto successor = f.store->Acquire(f.region,replacement,30000);
    REQUIRE(Ok(successor) && Value(successor).epoch == 2 && Value(successor).committedSeq == 1);
    const Fence newFence{f.region,replacement,2};
    killed = f.store->CommitKill(newFence,1,f.Kill());
    REQUIRE(Ok(killed) && !Value(killed).replayed && Value(killed).seq == 2);
    auto replay = f.store->CommitKill(newFence,1,f.Kill());
    REQUIRE(Ok(replay) && Value(replay).replayed);
    REQUIRE((Load(c,f.hero) == Balances{50,30,1,0}));
    REQUIRE(f.Requests() == 2);
    f.World(2,false,1);
}

// The final UPDATE's WHERE predicate passes BEFORE an AFTER trigger runs. A fresh clock must be
// checked after that statement, even when the character's independently valid actor lease outlives the region.
void FinalSequenceUpdateExpiry(const std::string& conninfo)
{
    Fixture f(conninfo,9);
    auto& c = f.store->Connection();
    std::string error;
    auto game = PgGameStore::Open(conninfo,1000,error);
    REQUIRE(game != nullptr);
    auto actorLease = game->AcquireCharacterLease(f.hero,f.fence.owner,30000);
    REQUIRE(actorLease.ok());
    auto strict = PgWorldStore::Open(conninfo,error); // No unfenced-actor test override.
    REQUIRE(strict != nullptr);
    auto request = f.Kill();
    request.actor = {f.hero,f.fence.owner.node,f.fence.owner.boot,actorLease.value().epoch,0};
    REQUIRE(c.Run("CREATE SEQUENCE slow_final_sequence_updates; "
        "CREATE FUNCTION slow_final_sequence_update() RETURNS trigger LANGUAGE plpgsql AS $$ "
        "BEGIN PERFORM nextval('slow_final_sequence_updates'); PERFORM pg_sleep(0.35); RETURN NEW; END $$; "
        "CREATE TRIGGER slow_final_sequence_update AFTER UPDATE OF committed_seq ON world_regions FOR EACH ROW "
        "WHEN (NEW.world_id=100 AND NEW.map_id=1 AND NEW.region_id=9 AND NEW.committed_seq>OLD.committed_seq) "
        "EXECUTE FUNCTION slow_final_sequence_update()"));
    auto lease = f.store->Renew(f.fence,150);
    REQUIRE(Ok(lease));
    auto killed = strict->CommitKill(f.fence,1,request);
    // A nontransactional sequence proves this reached the FINAL region update (even after rollback).
    REQUIRE(Scalar(c,"SELECT CASE WHEN is_called THEN last_value ELSE -1 END FROM slow_final_sequence_updates") == 1);
    REQUIRE(Scalar(c,"SELECT (extract(epoch FROM clock_timestamp())*1000)::bigint") >= Value(lease).expiresAtMs);
    REQUIRE(Scalar(c,"SELECT (expires_db_ms>(extract(epoch FROM clock_timestamp())*1000)::bigint)::int"
        " FROM character_leases WHERE character_id=$1",{Param::I(f.hero)}) == 1);
    REQUIRE(Error(killed) == WErr::ExpiredLease);
    REQUIRE((Load(c,f.hero) == Balances{0,0,0,0}));
    REQUIRE((Load(c,f.rival) == Balances{0,0,0,0}));
    REQUIRE(f.Requests() == 1);
    REQUIRE(Scalar(c,"SELECT count(*) FROM world_kills WHERE world_id=100 AND entity_id=$1",{Param::I(int64_t(f.mob))}) == 0);
    REQUIRE(Scalar(c,"SELECT count(*) FROM world_ground_items WHERE world_id=100 AND entity_id=$1",{Param::I(int64_t(f.drop))}) == 0);
    f.World(1,true,0); // Original live entity/state/version, sequence and sole spawn event all survive.
    REQUIRE(c.Run("DROP TRIGGER slow_final_sequence_update ON world_regions"));
}

void OwnConnectionLoss(const std::string& conninfo)
{
    Fixture f(conninfo,4); f.Killed();
    const auto pickup = f.Pickup(f.hero,3);
    auto committed = f.store->CommitPickup(f.fence,2,pickup);
    REQUIRE(Ok(committed) && !Value(committed).replayed);
    std::string error;
    auto controller = pg::Conn::Open(conninfo,error);
    REQUIRE(controller != nullptr);
    auto& c = f.store->Connection();
    const int64_t ownedPid = Scalar(c,"SELECT pg_backend_pid()");
    auto originalSchema = c.Exec("SELECT current_schema()");
    REQUIRE(originalSchema.Ok() && originalSchema.Rows() == 1);
    const std::string expectedSchema = originalSchema.Text(0,0);
    REQUIRE(ownedPid != Scalar(*controller,"SELECT pg_backend_pid()"));
    // This PID came directly from this fixture's store, never a broad activity query.
    auto stopped = controller->Exec("SELECT pg_terminate_backend($1::integer,1000)",{Param::I(ownedPid)});
    REQUIRE(stopped.Ok() && stopped.Rows() == 1 && stopped.Text(0,0) == "t");
    auto lost = f.store->CommitPickup(f.fence,2,pickup);
    REQUIRE(Error(lost) == WErr::Io);
    REQUIRE(c.Healthy() && c.Idle());
    REQUIRE(Scalar(c,"SELECT pg_backend_pid()") != ownedPid);
    auto ns = c.Exec("SELECT current_schema()");
    REQUIRE(ns.Ok() && ns.Rows() == 1 && ns.Text(0,0) == expectedSchema);
    REQUIRE(Scalar(c,"SELECT count(*) FROM world_regions WHERE world_id=100 AND map_id=1 AND region_id=4") == 1);
    auto settings = c.Exec("SELECT current_setting('statement_timeout'),current_setting('lock_timeout')");
    REQUIRE(settings.Ok() && settings.Rows() == 1 && settings.Text(0,0) == "6s" && settings.Text(0,1) == "4s");
    auto replay = f.store->CommitPickup(f.fence,2,pickup);
    REQUIRE(Ok(replay) && Value(replay).replayed && Value(replay).seq == 3);
    REQUIRE((Load(c,f.hero) == Balances{50,30,2,2}));
    REQUIRE(f.Requests() == 3 && f.TakenBy() == f.hero);
    f.World(3,false,0);
    // An uncommitted operation after a second loss must also be safely retryable.
    const auto pending = f.Pickup(f.rival,4);
    const int64_t secondPid = Scalar(c,"SELECT pg_backend_pid()");
    auto stoppedAgain = controller->Exec("SELECT pg_terminate_backend($1::integer,1000)",{Param::I(secondPid)});
    REQUIRE(stoppedAgain.Ok() && stoppedAgain.Rows() == 1 && stoppedAgain.Text(0,0) == "t");
    REQUIRE(Error(f.store->CommitPickup(f.fence,3,pending)) == WErr::Io);
    REQUIRE(Error(f.store->CommitPickup(f.fence,3,pending)) == WErr::AlreadyTaken);
    REQUIRE((Load(c,f.rival) == Balances{0,0,0,0}));
    REQUIRE(f.Requests() == 3);
}

void LockWaitClock(const std::string& conninfo)
{
    Fixture f(conninfo,5);
    auto& c = f.store->Connection();
    Gate gate;
    int64_t workerPid = 0;
    WResult<Lease> result = WErr::Io;
    std::exception_ptr error;
    // Worker opens/migrates before the short lease starts; gate publishes its PID.
    std::thread worker([&] {
        bool arrived = false;
        try {
            auto own = Open(conninfo);
            auto pid = own->Connection().Exec("SELECT pg_backend_pid()");
            if (!pid.Ok() || pid.Rows() != 1) throw std::runtime_error("worker PID unavailable");
            workerPid = pid.I(0,0);
            arrived = true;
            if (!gate.Arrive()) throw std::runtime_error("lock test gate timed out");
            result = own->Acquire(f.region,{20,2},30000);
        } catch (...) { error = std::current_exception(); if (!arrived) gate.FailedArrival(); }
    });
    Join joined{worker};
    {
        // Lock transaction must end before the join guard on every exception path.
        std::unique_lock<std::mutex> lock(gate.mutex);
        REQUIRE(gate.cv.wait_for(lock,std::chrono::seconds(10),[&]{return gate.ready == 1;}));
    }
    REQUIRE(workerPid > 0);
    auto lease = f.store->Renew(f.fence,1500);
    REQUIRE(Ok(lease));
    bool observed = false;
    {
        pg::Tx held(c);
        REQUIRE(held.begun());
        auto locked = c.Exec("SELECT region_id FROM world_regions WHERE world_id=100 AND map_id=1 AND region_id=5 FOR UPDATE");
        REQUIRE(locked.Ok() && locked.Rows() == 1);
        REQUIRE(gate.Start(1));
        const auto deadline = Clock::now()+std::chrono::seconds(3);
        while (Clock::now() < deadline) {
            // Clear the statistics snapshot in this transaction before each observation.
            REQUIRE(c.Run("SELECT pg_stat_clear_snapshot()"));
            auto waiting = c.Exec("SELECT wait_event_type FROM pg_stat_activity WHERE pid=$1",{Param::I(workerPid)});
            REQUIRE(waiting.Ok() && waiting.Rows() == 1);
            if (!waiting.IsNull(0,0) && waiting.Text(0,0) == "Lock") { observed = true; break; }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        REQUIRE(observed);
        REQUIRE(c.Run("SELECT pg_sleep(1.65)"));
        REQUIRE(Scalar(c,"SELECT (extract(epoch FROM clock_timestamp())*1000)::bigint") >= Value(lease).expiresAtMs);
        // No world mutation: a stale projected clock cannot be masked by a changed tuple.
        REQUIRE(held.Commit());
    }
    worker.join();
    if (error) std::rethrow_exception(error);
    REQUIRE(Ok(result));
    REQUIRE(Value(result).epoch == 2 && Value(result).committedSeq == 1);
    REQUIRE(Value(result).dbNowMs >= Value(lease).expiresAtMs);
    REQUIRE(Value(result).owner.node == 20 && Value(result).owner.boot == 2);
    REQUIRE(Error(f.store->Append(f.fence,{5,9},1,{{0,0,11,"old owner"}},{})) == WErr::NotOwner);
    f.World(1,true,0);
}

// A rejected nested operation must not end a transaction that belongs to its caller.
// In particular, guarding only begun_ is insufficient: a BEGIN attempted on a broken connection still needs
// owned cleanup/reset (covered separately by OwnConnectionLoss).
void NestedTransactionOwnership(const std::string& conninfo)
{
    Fixture f(conninfo,6);
    auto& c = f.store->Connection();
    std::string error;
    auto observer = pg::Conn::Open(conninfo,error);
    REQUIRE(observer != nullptr);
    auto count = [](pg::Conn& connection, const std::string& name) {
        return Scalar(connection,"SELECT count(*) FROM accounts WHERE username=$1",{Param::T(name)});
    };
    {
        pg::Tx caller(c);
        REQUIRE(caller.begun());
        REQUIRE(c.Exec("INSERT INTO accounts(username,password_hash) VALUES($1,'sentinel')",
            {Param::T("nested_rollback")}).Ok());
        REQUIRE(Error(f.store->Acquire(f.region,{30,1},30000)) == WErr::Io);
        REQUIRE(c.Healthy() && !c.Idle() && !c.InFailedTx());
        REQUIRE(count(c,"nested_rollback") == 1);
        REQUIRE(count(*observer,"nested_rollback") == 0);  // nested call did not commit either
        REQUIRE(Error(f.store->CommitKill(f.fence,1,f.Kill())) == WErr::Io);
        REQUIRE(c.Healthy() && !c.Idle() && !c.InFailedTx());
        REQUIRE(count(c,"nested_rollback") == 1);
        REQUIRE(c.Run("ROLLBACK"));
        REQUIRE(c.Idle());
    }
    REQUIRE(count(c,"nested_rollback") == 0 && count(*observer,"nested_rollback") == 0);
    f.World(1,true,0);
    REQUIRE(f.Requests() == 1);
    {
        pg::Tx caller(c);
        REQUIRE(caller.begun());
        REQUIRE(c.Exec("INSERT INTO accounts(username,password_hash) VALUES($1,'sentinel')",
            {Param::T("nested_commit")}).Ok());
        REQUIRE(Error(f.store->Append(f.fence,{6,9},1,{{0,0,11,"nested"}},{})) == WErr::Io);
        REQUIRE(c.Healthy() && !c.Idle() && !c.InFailedTx());
        REQUIRE(count(c,"nested_commit") == 1);
        REQUIRE(count(*observer,"nested_commit") == 0);
        REQUIRE(Error(f.store->Renew(f.fence,30000)) == WErr::Io);
        REQUIRE(Error(f.store->Release(f.fence)) == WErr::Io);
        REQUIRE(Error(f.store->CommitPickup(f.fence,1,f.Pickup(f.hero,10))) == WErr::Io);
        REQUIRE(c.Healthy() && !c.Idle() && !c.InFailedTx());
        REQUIRE(count(c,"nested_commit") == 1);
        REQUIRE(caller.Commit());
    }
    REQUIRE(c.Idle());
    REQUIRE(count(c,"nested_commit") == 1 && count(*observer,"nested_commit") == 1);
    f.World(1,true,0);
    REQUIRE(f.Requests() == 1);
    {
        pg::Tx caller(c);
        REQUIRE(caller.begun());
        REQUIRE(!c.Exec("SELECT 1/0").Ok());
        REQUIRE(c.InFailedTx());
        REQUIRE(Error(f.store->Acquire(f.region,{30,1},30000)) == WErr::Io);
        REQUIRE(!c.Idle() && c.InFailedTx());  // nested rejection must preserve caller's failed tx too
        REQUIRE(c.Run("ROLLBACK"));
    }
    REQUIRE(c.Idle() && c.Healthy());
}

// Reproduce the policy/row-lock boundary using trusted Registry APIs for setup. The held transaction below
// deliberately uses targeted SQL for revocation; this tests Acquire enforcement, not SetPolicy's transaction.
void PolicyRevocationAfterLockWait(const std::string& conninfo)
{
    Fixture f(conninfo,7);
    REQUIRE(Ok(f.store->Release(f.fence)));
    std::string error;
    auto registry = PgRegistryStore::Open(conninfo,error);
    REQUIRE(registry != nullptr);
    const NodeIdentity map{70,700};
    REQUIRE(registry->SetPolicy(map.node,services::ControlRole::Map,true) == WErr::Ok);
    REQUIRE(registry->IssueAdmission(map.node,map.boot,700,services::ControlRole::Map,0,30000) == WErr::Ok);
    services::RegisterNode registration;
    registration.role = services::ControlRole::Map;
    registration.endpoint.family = 4;
    registration.endpoint.port = 19070;
    registration.endpoint.address[0] = 127;
    registration.endpoint.address[3] = 1;
    registration.capacity = 100;
    const auto registered = registry->Register({map.node,map.boot,services::ControlRole::Map},{7,100},registration);
    REQUIRE(registered.status == services::WireStatus::Ok && registered.registrationEpoch && *registered.registrationEpoch == 1);
    f.store->SetRequireRegistration(true);
    auto admitted = f.store->Acquire(f.region,map,30000);
    REQUIRE(Ok(admitted) && Value(admitted).epoch == 2 && Value(admitted).committedSeq == 1);
    REQUIRE(registry->PublishReadyProof({f.region,map,2},1,1,30000) == WErr::Ok);
    auto& c = f.store->Connection();
    Gate gate;
    int64_t workerPid = 0;
    WResult<Lease> result = WErr::Io;
    std::exception_ptr workerError;
    std::thread worker([&] {
        bool arrived = false;
        try {
            auto own = Open(conninfo);
            own->SetRequireRegistration(true);
            auto pid = own->Connection().Exec("SELECT pg_backend_pid()");
            if (!pid.Ok() || pid.Rows() != 1) throw std::runtime_error("policy worker PID unavailable");
            workerPid = pid.I(0,0);
            arrived = true;
            if (!gate.Arrive()) throw std::runtime_error("policy lock gate timed out");
            result = own->Acquire(f.region,map,30000);
        } catch (...) { workerError = std::current_exception(); if (!arrived) gate.FailedArrival(); }
    });
    Join joined{worker};
    {
        std::unique_lock<std::mutex> lock(gate.mutex);
        REQUIRE(gate.cv.wait_for(lock,std::chrono::seconds(10),[&]{return gate.ready == 1;}));
    }
    REQUIRE(workerPid > 0);
    {
        // Keep the registry_nodes tuple unchanged: an EvalPlanQual refresh of an updated node must not mask
        // a policy value read from the statement snapshot before its node-row lock wait.
        pg::Tx held(c);
        REQUIRE(held.begun());
        auto node = c.Exec("SELECT active_boot FROM registry_nodes WHERE node_id=$1 FOR UPDATE",{Param::I(int64_t(map.node))});
        REQUIRE(node.Ok() && node.Rows() == 1 && node.I(0,0) == int64_t(map.boot));
        REQUIRE(gate.Start(1));
        bool observed = false;
        const auto deadline = Clock::now()+std::chrono::seconds(3);
        while (Clock::now() < deadline) {
            REQUIRE(c.Run("SELECT pg_stat_clear_snapshot()"));
            auto waiting = c.Exec("SELECT wait_event_type FROM pg_stat_activity WHERE pid=$1",{Param::I(workerPid)});
            REQUIRE(waiting.Ok() && waiting.Rows() == 1);
            if (!waiting.IsNull(0,0) && waiting.Text(0,0) == "Lock") { observed = true; break; }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        REQUIRE(observed);
        auto disabled = c.Exec("UPDATE registry_node_policy SET enabled=FALSE WHERE node_id=$1",{Param::I(int64_t(map.node))});
        REQUIRE(disabled.Ok() && disabled.Affected() == 1);
        auto revoked = c.Exec("UPDATE world_regions SET lease_expires_ms=0 WHERE world_id=100 AND map_id=1 AND region_id=7"
            " AND owner_node=$1 AND owner_boot=$2",{Param::I(int64_t(map.node)),Param::I(int64_t(map.boot))});
        REQUIRE(revoked.Ok() && revoked.Affected() == 1);
        auto proof = c.Exec("DELETE FROM region_ready_proof WHERE world_id=100 AND map_id=1 AND region_id=7"
            " AND owner_node=$1 AND owner_boot=$2",{Param::I(int64_t(map.node)),Param::I(int64_t(map.boot))});
        REQUIRE(proof.Ok() && proof.Affected() == 1);
        REQUIRE(held.Commit());
    }
    worker.join();
    if (workerError) std::rethrow_exception(workerError);
    REQUIRE(Error(result) == WErr::NotOwner);
    auto lease = f.store->LoadRegion(f.region);
    REQUIRE(Ok(lease) && Value(lease).lease.epoch == 2 && Value(lease).lease.expiresAtMs == 0);
    REQUIRE(Value(lease).lease.owner.node == map.node && Value(lease).lease.owner.boot == map.boot);
    REQUIRE(Scalar(c,"SELECT count(*) FROM region_ready_proof WHERE world_id=100 AND map_id=1 AND region_id=7") == 0);
    auto policy = c.Exec("SELECT enabled FROM registry_node_policy WHERE node_id=$1",{Param::I(int64_t(map.node))});
    REQUIRE(policy.Ok() && policy.Rows() == 1 && policy.Text(0,0) == "f");
    REQUIRE(Error(f.store->Acquire(f.region,map,30000)) == WErr::NotOwner);
    f.World(1,true,0);
}

void ActorFenceRequiredByDefault(const std::string& conninfo)
{
    Fixture f(conninfo,8);
    std::string error;
    auto strict = PgWorldStore::Open(conninfo,error); // Deliberately no fixture actor bypass.
    REQUIRE(strict != nullptr);
    REQUIRE(Error(strict->CommitKill(f.fence,1,f.Kill())) == WErr::InvalidInput);
    REQUIRE((Load(f.store->Connection(),f.hero) == Balances{0,0,0,0}));
    f.World(1,true,0);
    f.Killed();
    auto pickup = f.Pickup(f.hero,3);
    REQUIRE(Error(strict->CommitPickup(f.fence,2,pickup)) == WErr::InvalidInput);
    REQUIRE(f.TakenBy() == 0 && f.Requests() == 2);
    pickup.actor = {f.hero,10,1,1,1};
    REQUIRE(Error(strict->CommitPickup(f.fence,2,pickup)) == WErr::ActorNotOwner);
    auto game = PgGameStore::Open(conninfo,1000,error);
    REQUIRE(game != nullptr);
    auto lease = game->AcquireCharacterLease(f.hero,{10,1},30000);
    REQUIRE(lease.ok());
    pickup.actor.epoch = lease.value().epoch;
    auto committed = strict->CommitPickup(f.fence,2,pickup);
    REQUIRE(Ok(committed) && !Value(committed).replayed && Value(committed).characterDataVersion == 2);
    REQUIRE((Load(f.store->Connection(),f.hero) == Balances{50,30,2,2}));
    f.World(3,false,0);
    // A historical receipt does not constitute a new authorized grant.
    pickup.actor.epoch += 100;
    auto replay = strict->CommitPickup(f.fence,2,pickup);
    REQUIRE(Ok(replay) && Value(replay).replayed && Value(replay).characterDataVersion == 0);
    REQUIRE((Load(f.store->Connection(),f.hero) == Balances{50,30,2,2}));
    REQUIRE(f.Requests() == 3);
}

std::string Configuration()
{
#ifdef _WIN32
    char* value = nullptr;
    size_t length = 0;
    if (_dupenv_s(&value,&length,"MMO_PG_CONNINFO") != 0) throw std::runtime_error("cannot read test configuration");
    const std::string out = value ? value : "";
    std::free(value);
    return out;
#else
    const char* value = std::getenv("MMO_PG_CONNINFO");
    return value ? value : "";
#endif
}
} // namespace

int main()
{
    std::setvbuf(stdout,nullptr,_IONBF,0);
    int failures = 0;
    std::unique_ptr<pg::Conn> admin;
    std::string schema;
    bool created = false;
    try {
        const std::string base = Configuration();
        if (base.empty()) { std::puts("SKIP: MMO_PG_CONNINFO not set; PostgreSQL adversarial tests not run"); return 77; }
        const auto stamp = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
#ifdef _WIN32
        const int pid = _getpid();
#else
        const int pid = int(getpid());
#endif
        schema = "codex_pg_adv_"+std::to_string(pid)+"_"+std::to_string(stamp)+"_"+std::to_string(std::random_device{}());
        std::string error;
        admin = pg::Conn::Open(base+" connect_timeout=5 options='-cstatement_timeout=6000 -clock_timeout=4000'",error);
        REQUIRE(admin != nullptr);
        REQUIRE(admin->Run("CREATE SCHEMA "+schema)); created = true;
        const std::string conninfo = base+" connect_timeout=5 options='-csearch_path="+schema+
            " -cstatement_timeout=6000 -clock_timeout=4000'";
        const std::array<std::pair<const char*,void(*)(const std::string&)>,9> cases{{
            {"concurrent pickup / durable replay",Race}, {"late kill / pickup rollback",LateRollback},
            {"slow transaction lease expiry",SlowExpiry}, {"own connection loss / retry",OwnConnectionLoss},
            {"row-lock wait / fresh database clock",LockWaitClock},
            {"nested transaction ownership",NestedTransactionOwnership},
            {"policy revocation after node-lock wait",PolicyRevocationAfterLockWait},
            {"default actor enforcement and historical receipt",ActorFenceRequiredByDefault},
            {"final region sequence update crosses lease expiry",FinalSequenceUpdateExpiry}}};
        for (const auto& test : cases) {
            try { test.second(conninfo); std::printf("PASS: %s\n",test.first); }
            catch (const std::exception& e) { ++failures; std::printf("FAIL: %s: %s\n",test.first,e.what()); }
            catch (...) { ++failures; std::printf("FAIL: %s: unexpected exception\n",test.first); }
        }
    } catch (const std::exception& e) { ++failures; std::printf("FAIL: setup: %s\n",e.what()); }
    catch (...) { ++failures; std::puts("FAIL: setup: unexpected exception"); }
    // All per-case connections/threads are gone before cleanup. Cleanup failure is a test failure.
    if (created) {
        if (!admin || !admin->Run("DROP SCHEMA "+schema+" CASCADE")) { ++failures; std::puts("FAIL: own schema cleanup"); }
        else std::puts("PASS: own schema cleanup");
    }
    std::printf("pg_world_adversarial_tests: %d checks, %d failed cases\n",checks,failures);
    return failures == 0 ? 0 : 1;
}
