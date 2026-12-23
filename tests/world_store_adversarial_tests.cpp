// Real SQLite transaction/concurrency tests against WorldStore's public API.
// Owns unique files beneath argv[1]; never deletes or reuses another test's DB.
#include "WorldStore.h"
#include "sqlite3.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <memory>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
using namespace mmo;
using namespace mmo::store;

// These tests isolate region transaction faults; actor enforcement has separate strict tests.
WorldStore FixtureWorld(persist::Database& database) {
    WorldStore store(database, mmo::persist::kRawHandleForTest);
    store.AllowUnfencedActorsForTests(true);
    return store;
}
PickupRequest FixturePickup(RequestId request, uint64_t entity, uint64_t generation,
                            int64_t character, int maxSlots, const std::string& payload) {
    PickupRequest result;
    result.request = request; result.entityId = entity; result.generation = generation;
    result.characterId = character; result.maxSlots = maxSlots; result.eventPayload = payload;
    return result;
}
int checks = 0;

void Require(bool condition, const std::string& reason) {
    ++checks;
    if (!condition) throw std::runtime_error(reason);
}

template <class T> bool Ok(const WResult<T>& result) { return std::holds_alternative<T>(result); }
template <class T> WErr Error(const WResult<T>& result) { return Ok(result) ? WErr::Ok : std::get<WErr>(result); }
template <class T> T Value(const WResult<T>& result, const char* label) {
    Require(Ok(result), std::string(label) + ": " + ToString(Error(result)));
    return std::get<T>(result);
}

void Sql(sqlite3* db, const std::string& command) {
    char* message = nullptr;
    const int rc = sqlite3_exec(db, command.c_str(), nullptr, nullptr, &message);
    const std::string explanation = message ? message : "";
    sqlite3_free(message);
    if (rc != SQLITE_OK) throw std::runtime_error("fixture SQL: " + explanation);
}

int64_t Scalar(sqlite3* db, const char* sql, const std::vector<int64_t>& parameters = {}) {
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK)
        throw std::runtime_error("fixture SELECT prepare failed");
    const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(raw, sqlite3_finalize);
    for (std::size_t i = 0; i < parameters.size(); ++i)
        if (sqlite3_bind_int64(raw, static_cast<int>(i + 1), parameters[i]) != SQLITE_OK)
            throw std::runtime_error("fixture SELECT bind failed");
    if (sqlite3_step(raw) != SQLITE_ROW) throw std::runtime_error("fixture SELECT returned no row");
    return sqlite3_column_int64(raw, 0);
}

struct OwnedFile {
    std::filesystem::path path;
    explicit OwnedFile(const std::filesystem::path& root) {
        std::filesystem::create_directories(root);
        static std::atomic<uint64_t> counter{0};
        std::random_device random;
        for (int attempt = 0; attempt < 10; ++attempt) {
            const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
            path = root / ("world_adversarial_" + std::to_string(tick) + "_" +
                           std::to_string(random()) + "_" + std::to_string(++counter) + ".db");
            if (!std::filesystem::exists(path)) return;
        }
        throw std::runtime_error("could not choose unique scratch database name");
    }
    ~OwnedFile() {
        for (const char* suffix : {"", "-wal", "-shm"}) {
            std::error_code ignored;
            std::filesystem::remove(path.string() + suffix, ignored);
        }
    }
};

struct Fixture {
    OwnedFile file; // Destroyed after db, so Windows has no live file handles at cleanup.
    std::unique_ptr<persist::Database> db;
    RegionKey region{1, 1, 7};
    NodeIdentity node{100, 1};
    Fence fence;
    uint64_t sequence = 0;
    uint64_t request = 0;
    int64_t first = 0, second = 0;

    explicit Fixture(const std::filesystem::path& root) : file(root) {
        Reopen();
        persist::AccountRepo accounts(*db, 1000);
        auto account = accounts.Create("adversarial", "test-password");
        Require(account.ok(), "fixture account creation failed");
        persist::CharacterRepo characters(*db);
        auto a = characters.Create(account.value(), "First", 0);
        auto b = characters.Create(account.value(), "Second", 0);
        Require(a.ok() && b.ok(), "fixture character creation failed");
        first = a.value(); second = b.value();
        auto lease = Value(FixtureWorld(*db).Acquire(region, node, 600000), "acquire fixture lease");
        fence = {region, node, lease.epoch};
    }
    void Reopen() {
        db.reset();
        auto opened = persist::Database::Open(file.path.string());
        Require(opened.ok(), "open/reopen scratch database failed");
        db = std::move(opened.value());
    }
    RequestId NextRequest() { return {0xA11CE, ++request}; }
    void Spawn(uint64_t identifier, uint32_t kind = 2) {
        EntityState state{identifier, kind, 1, 1, true, "hp=100"};
        sequence = Value(FixtureWorld(*db).Append(fence, NextRequest(), sequence,
                                               {{0, 0, 10, "spawn"}}, {state}), "spawn fixture entity");
    }
    KillRequest Kill(uint64_t monster, uint64_t item, int32_t itemType = 7) {
        KillRequest kill;
        kill.request = NextRequest(); kill.entityId = monster; kill.generation = 1;
        kill.killerCharacterId = first; kill.expReward = 7; kill.goldReward = 5;
        if (item != 0) kill.drops.push_back({item, 1, itemType, 1});
        kill.finalState = "hp=0";
        kill.eventPayload = "committed kill/drop";
        return kill;
    }
    void SeedDrop(uint64_t monster = 5001, uint64_t item = 9001) {
        Spawn(monster);
        auto kill = Kill(monster, item);
        sequence = Value(FixtureWorld(*db).CommitKill(fence, sequence, kill), "seed ground item").seq;
    }
    RegionSnapshot Snapshot() { return Value(FixtureWorld(*db).LoadRegion(region), "load world snapshot"); }
    persist::CharacterRecord Character(int64_t identifier) {
        auto loaded = persist::CharacterRepo(*db).Load(identifier);
        Require(loaded.ok(), "load actual character state failed");
        return loaded.value();
    }
    int64_t RequestRows(const RequestId& id) {
        return Scalar(db->Handle(), "SELECT count(*) FROM world_requests WHERE request_hi=?1 AND request_lo=?2",
                      {static_cast<int64_t>(id.hi), static_cast<int64_t>(id.lo)});
    }
    int64_t Events() {
        return Scalar(db->Handle(), "SELECT count(*) FROM world_events WHERE world_id=1 AND map_id=1 AND region_id=7");
    }
};

const EntityState& Entity(const RegionSnapshot& snapshot, uint64_t identifier) {
    for (const auto& entity : snapshot.entities) if (entity.entityId == identifier) return entity;
    throw std::runtime_error("expected snapshot entity not found");
}

class StartGate {
public:
    void ArriveAndWait() {
        std::unique_lock<std::mutex> lock(mutex_);
        ++arrived_;
        condition_.notify_all();
        if (!condition_.wait_for(lock, std::chrono::seconds(10), [&] { return arrived_ == 2; }))
            throw std::runtime_error("concurrent test participant did not reach start gate");
    }
private:
    std::mutex mutex_;
    std::condition_variable condition_;
    int arrived_ = 0;
};

struct JoinedThreads {
    std::vector<std::thread> threads;
    ~JoinedThreads() { Join(); }
    void Join() { for (auto& thread : threads) if (thread.joinable()) thread.join(); }
};

void ConcurrentPickupAndReopen(const std::filesystem::path& root) {
    Fixture fixture(root);
    fixture.SeedDrop();
    const uint64_t beforeSequence = fixture.sequence;
    const auto beforeFirst = fixture.Character(fixture.first);
    const auto beforeSecond = fixture.Character(fixture.second);
    const auto eventCount = fixture.Events();
    const std::array<PickupRequest, 2> requests{{
        FixturePickup(fixture.NextRequest(), 9001, 1, fixture.first, 50, "first races pickup"),
        FixturePickup(fixture.NextRequest(), 9001, 1, fixture.second, 50, "second races pickup")
    }};
    std::array<WResult<PickupOutcome>, 2> outcomes{{WErr::Io, WErr::Io}};
    std::array<std::exception_ptr, 2> errors{};
    StartGate gate;
    JoinedThreads participants;
    for (std::size_t index = 0; index < requests.size(); ++index) {
        participants.threads.emplace_back([&, index] {
            bool arrived = false;
            try {
                // Each connection is constructed, used and destroyed by its own
                // worker thread. Neither thread touches the main DB connection.
                auto opened = persist::Database::Open(fixture.file.path.string());
                if (!opened.ok()) throw std::runtime_error("race connection open failed");
                WorldStore store(*opened.value(), mmo::persist::kRawHandleForTest);
                store.AllowUnfencedActorsForTests(true);
                arrived = true;
                gate.ArriveAndWait();
                outcomes[index] = store.CommitPickup(fixture.fence, beforeSequence, requests[index]);
            } catch (...) {
                errors[index] = std::current_exception();
                if (!arrived) {
                    try { gate.ArriveAndWait(); } catch (...) { }
                }
            }
        });
    }
    participants.Join(); // No assertion or rethrow may leave a joinable worker.
    for (const auto& error : errors) if (error) std::rethrow_exception(error);
    const bool firstWon = Ok(outcomes[0]), secondWon = Ok(outcomes[1]);
    Require(firstWon != secondWon, "concurrent pickup must have exactly one committed winner");
    const std::size_t winner = firstWon ? 0 : 1, loser = 1 - winner;
    Require(Error(outcomes[loser]) == WErr::Conflict || Error(outcomes[loser]) == WErr::AlreadyTaken,
            "concurrent loser must get a sequence conflict or already-taken result");
    const auto winning = std::get<PickupOutcome>(outcomes[winner]);
    auto after = fixture.Snapshot();
    Require(after.lease.committedSeq == beforeSequence + 1 && fixture.Events() == eventCount + 1,
            "racing pickup must append exactly one committed world event");
    Require(after.items.empty(), "won pickup must disappear from available ground items");
    const auto first = fixture.Character(fixture.first), second = fixture.Character(fixture.second);
    Require(first.inventory.size() + second.inventory.size() == 1, "both racers must not receive an item");
    const auto& inventory = firstWon ? first.inventory : second.inventory;
    Require(inventory.size() == 1 && inventory[0].itemId == 7 && inventory[0].count == 1,
            "winning inventory must contain exactly one actual item");
    Require(first.gold == beforeFirst.gold && second.gold == beforeSecond.gold &&
            first.exp == beforeFirst.exp && second.exp == beforeSecond.exp,
            "pickup race must not mutate either character's exp or gold");
    Require(fixture.RequestRows(requests[winner].request) == 1 && fixture.RequestRows(requests[loser].request) == 0,
            "only the winning pickup request can be committed");
    auto retriedLoser = FixtureWorld(*fixture.db).CommitPickup(fixture.fence, after.lease.committedSeq, requests[loser]);
    Require(!Ok(retriedLoser) && (Error(retriedLoser) == WErr::AlreadyTaken || Error(retriedLoser) == WErr::Conflict),
            "refreshing sequence must not allow the losing character to collect again");

    fixture.Reopen();
    auto replay = Value(FixtureWorld(*fixture.db).CommitPickup(fixture.fence, beforeSequence, requests[winner]),
                        "replay winner after connection close/reopen");
    Require(replay.replayed && replay.seq == winning.seq && replay.slot == winning.slot,
            "reopened DB must replay the original durable pickup outcome");
    Require(fixture.Character(fixture.first).inventory == first.inventory &&
            fixture.Character(fixture.second).inventory == second.inventory,
            "durable replay cannot grant any extra inventory");
    Value(FixtureWorld(*fixture.db).Release(fixture.fence), "release old owner");
    const NodeIdentity replacement{200, 99};
    auto lease = Value(FixtureWorld(*fixture.db).Acquire(fixture.region, replacement, 5000), "replacement owner acquire");
    Require(lease.epoch > fixture.fence.epoch && lease.committedSeq == beforeSequence + 1,
            "ownership change must fence the old epoch without resetting sequence");
    auto staleWrite = FixtureWorld(*fixture.db).Append(fixture.fence, fixture.NextRequest(), lease.committedSeq,
                                                    {{0, 0, 99, "stale owner write"}}, {});
    Require(!Ok(staleWrite) && (Error(staleWrite) == WErr::NotOwner || Error(staleWrite) == WErr::StaleEpoch),
            "old owner must not commit after replacement acquired region");
    auto oldReplay = Value(FixtureWorld(*fixture.db).CommitPickup(fixture.fence, beforeSequence, requests[winner]),
                           "original request replay after fencing");
    Require(oldReplay.replayed && oldReplay.seq == winning.seq && fixture.Events() == eventCount + 1,
            "old fenced owner may read a committed replay but cannot append or award again");
    std::puts("PASS two-thread pickup race, refresh rejection, durable replay and owner fencing");
}

void KillRollback(const std::filesystem::path& root) {
    Fixture fixture(root);
    fixture.Spawn(5001);
    auto kill = fixture.Kill(5001, 9001);
    const auto before = fixture.Character(fixture.first);
    const auto beforeEvents = fixture.Events();
    Sql(fixture.db->Handle(), "CREATE TEMP TRIGGER abort_kill_request BEFORE INSERT ON world_requests "
        "WHEN NEW.request_hi=" + std::to_string(kill.request.hi) + " AND NEW.request_lo=" + std::to_string(kill.request.lo) +
        " BEGIN SELECT RAISE(ABORT,'injected kill rollback'); END");
    auto failed = FixtureWorld(*fixture.db).CommitKill(fixture.fence, fixture.sequence, kill);
    Require(!Ok(failed), "injected kill transaction failure must reject commit");
    auto snapshot = fixture.Snapshot();
    const auto current = fixture.Character(fixture.first);
    Require(snapshot.lease.committedSeq == fixture.sequence && fixture.Events() == beforeEvents,
            "aborted kill cannot advance sequence or leave an event");
    Require(Entity(snapshot, 5001).alive && Entity(snapshot, 5001).version == 1 &&
            Entity(snapshot, 5001).state == "hp=100" && snapshot.items.empty(),
            "aborted kill must roll back death, version and every drop");
    Require(current.exp == before.exp && current.gold == before.gold && current.inventory == before.inventory,
            "aborted kill must roll back all character rewards");
    Require(fixture.RequestRows(kill.request) == 0 &&
            Scalar(fixture.db->Handle(), "SELECT count(*) FROM world_kills") == 0,
            "aborted kill cannot reserve a request or life-generation reward latch");
    Sql(fixture.db->Handle(), "DROP TRIGGER abort_kill_request");
    auto committed = Value(FixtureWorld(*fixture.db).CommitKill(fixture.fence, fixture.sequence, kill), "retry same kill after trigger removal");
    Require(!committed.replayed && committed.seq == fixture.sequence + 1,
            "same aborted RequestId must remain retryable");
    const auto rewarded = fixture.Character(fixture.first);
    Require(rewarded.exp == before.exp + 7 && rewarded.gold == before.gold + 5 &&
            !Entity(fixture.Snapshot(), 5001).alive && fixture.Snapshot().items.size() == 1,
            "successful kill retry must award once and publish death plus drop");
    Require(Entity(fixture.Snapshot(), 5001).state == "hp=0", "kill must store its complete post-death state blob");
    fixture.Reopen();
    const auto reopened = fixture.Snapshot();
    Require(!Entity(reopened, 5001).alive && Entity(reopened, 5001).state == "hp=0",
            "post-death snapshot blob must survive database close/reopen");
    std::puts("PASS injected kill rollback and same-request retry");
}

void PickupRollback(const std::filesystem::path& root) {
    Fixture fixture(root);
    fixture.SeedDrop();
    const auto before = fixture.Character(fixture.second);
    const auto beforeEvents = fixture.Events();
    auto pickup = FixturePickup(fixture.NextRequest(), 9001, 1, fixture.second, 50, "rollback pickup");
    // Abort the final region-sequence write, after inventory, taken_by, event
    // and request log have all been staged. Every one must roll back together.
    Sql(fixture.db->Handle(), "CREATE TEMP TRIGGER abort_pickup_sequence BEFORE UPDATE OF committed_seq ON world_regions "
        "WHEN OLD.world_id=1 AND OLD.map_id=1 AND OLD.region_id=7 "
        "BEGIN SELECT RAISE(ABORT,'injected pickup rollback'); END");
    auto failed = FixtureWorld(*fixture.db).CommitPickup(fixture.fence, fixture.sequence, pickup);
    Require(!Ok(failed), "injected pickup transaction failure must reject commit");
    const auto snapshot = fixture.Snapshot();
    const auto after = fixture.Character(fixture.second);
    Require(snapshot.lease.committedSeq == fixture.sequence && fixture.Events() == beforeEvents,
            "aborted pickup must not publish sequence or event");
    Require(snapshot.items.size() == 1 && snapshot.items[0].entityId == 9001 && fixture.RequestRows(pickup.request) == 0,
            "aborted pickup must roll back tombstone and durable request log");
    Require(after.inventory == before.inventory && after.exp == before.exp && after.gold == before.gold,
            "aborted pickup cannot grant inventory or alter character economy");
    Sql(fixture.db->Handle(), "DROP TRIGGER abort_pickup_sequence");
    auto committed = Value(FixtureWorld(*fixture.db).CommitPickup(fixture.fence, fixture.sequence, pickup), "retry identical pickup after rollback");
    Require(!committed.replayed && committed.seq == fixture.sequence + 1,
            "same pickup RequestId must retry successfully once transaction failure is removed");
    Require(fixture.Character(fixture.second).inventory.size() == 1 && fixture.Snapshot().items.empty(),
            "successful pickup retry must transfer exactly one ground item");
    std::puts("PASS injected pickup rollback including request log and same-request retry");
}

void NonMonsterAndSlotBounds(const std::filesystem::path& root) {
    Fixture fixture(root);
    fixture.Spawn(6001, 1); // A valid alive player entity, never a rewardable monster.
    const auto before = fixture.Character(fixture.first);
    auto invalidKill = fixture.Kill(6001, 0);
    const auto beforeEvents = fixture.Events();
    auto rejected = FixtureWorld(*fixture.db).CommitKill(fixture.fence, fixture.sequence, invalidKill);
    Require(!Ok(rejected) && (Error(rejected) == WErr::InvalidInput || Error(rejected) == WErr::Conflict),
            "CommitKill must reject non-monster target");
    const auto after = fixture.Character(fixture.first);
    Require(Entity(fixture.Snapshot(), 6001).alive && after.gold == before.gold && after.exp == before.exp &&
            fixture.Snapshot().lease.committedSeq == fixture.sequence && fixture.Events() == beforeEvents &&
            fixture.RequestRows(invalidKill.request) == 0,
            "rejected non-monster kill must preserve target, rewards and journal");

    fixture.SeedDrop();
    Sql(fixture.db->Handle(), "INSERT INTO inventory(character_id,slot,item_id,count) VALUES(" +
        std::to_string(fixture.second) + ",0,8,1),(" + std::to_string(fixture.second) + ",5,7,2)");
    const auto bag = fixture.Character(fixture.second);
    auto pickup = FixturePickup(fixture.NextRequest(), 9001, 1, fixture.second, 1, "out of capacity stack");
    auto full = FixtureWorld(*fixture.db).CommitPickup(fixture.fence, fixture.sequence, pickup);
    Require(!Ok(full) && (Error(full) == WErr::InventoryFull || Error(full) == WErr::Conflict || Error(full) == WErr::InvalidInput),
            "out-of-capacity existing stack cannot bypass maxSlots");
    const auto unchanged = fixture.Character(fixture.second);
    Require(unchanged.inventory == bag.inventory && unchanged.gold == bag.gold &&
            fixture.Snapshot().items.size() == 1 && fixture.Snapshot().lease.committedSeq == fixture.sequence &&
            fixture.RequestRows(pickup.request) == 0,
            "capacity rejection must preserve inventory, item availability and request sequence");
    std::puts("PASS non-monster reward rejection and existing-stack capacity bounds");
}

struct SlowCall { int calls = 0; uint32_t delayMs = 200; };
void SleepInTrigger(sqlite3_context* context, int, sqlite3_value**) {
    auto* state = static_cast<SlowCall*>(sqlite3_user_data(context));
    ++state->calls;
    std::this_thread::sleep_for(std::chrono::milliseconds(state->delayMs));
    sqlite3_result_int(context, 0);
}

void LeaseExpiresDuringTransaction(const std::filesystem::path& root) {
    Fixture fixture(root);
    fixture.Spawn(5001);
    auto kill = fixture.Kill(5001, 9001);
    SlowCall slow;
    Require(sqlite3_create_function_v2(fixture.db->Handle(), "adversarial_sleep", 0, SQLITE_UTF8,
                                     &slow, SleepInTrigger, nullptr, nullptr, nullptr) == SQLITE_OK,
            "register slow trigger function failed");
    Sql(fixture.db->Handle(), "CREATE TEMP TRIGGER slow_reward BEFORE UPDATE ON characters WHEN OLD.id=" +
        std::to_string(fixture.first) + " BEGIN SELECT adversarial_sleep(); END");
    Value(FixtureWorld(*fixture.db).Release(fixture.fence), "release setup lease");
    const auto shortLease = Value(FixtureWorld(*fixture.db).Acquire(fixture.region, fixture.node, 150), "acquire 150ms lease");
    fixture.fence.epoch = shortLease.epoch;
    const auto before = fixture.Character(fixture.first);
    const auto beforeEvents = fixture.Events();
    auto rejected = FixtureWorld(*fixture.db).CommitKill(fixture.fence, fixture.sequence, kill);
    Require(slow.calls == 1, "kill did not reach the injected slow mutation while its initial lease was valid");
    const auto dbNow = Scalar(fixture.db->Handle(), "SELECT CAST(unixepoch('subsec')*1000 AS INTEGER)");
    Require(dbNow >= shortLease.expiresAtMs, "test did not actually cross the database-clock lease deadline");
    Require(!Ok(rejected) && Error(rejected) == WErr::ExpiredLease,
            "lease expiring inside a transaction must reject the final commit as ExpiredLease");
    const auto snapshot = fixture.Snapshot();
    const auto current = fixture.Character(fixture.first);
    Require(snapshot.lease.committedSeq == fixture.sequence && Entity(snapshot, 5001).alive && snapshot.items.empty() &&
            current.gold == before.gold && current.exp == before.exp && fixture.Events() == beforeEvents &&
            fixture.RequestRows(kill.request) == 0,
            "expired in-flight write must roll back death, drops, economy, event and request atomically");
    Sql(fixture.db->Handle(), "DROP TRIGGER slow_reward");
    const NodeIdentity replacement{200, 2};
    auto lease = Value(FixtureWorld(*fixture.db).Acquire(fixture.region, replacement, 5000), "new owner after in-transaction expiry");
    Require(lease.epoch > shortLease.epoch && lease.committedSeq == fixture.sequence,
            "new owner must recover the last pre-expiry committed position");
    auto committed = Value(FixtureWorld(*fixture.db).CommitKill({fixture.region, replacement, lease.epoch}, fixture.sequence, kill),
                           "retry original uncommitted kill under replacement owner");
    Require(!committed.replayed && committed.seq == fixture.sequence + 1 && fixture.Character(fixture.first).gold == before.gold + 5,
            "replacement owner must be able to commit the original request exactly once");
    std::puts("PASS database-clock expiry inside transaction rolls back and replacement resumes safely");
}
// Region-fence regression only: FixtureWorld explicitly opts out of actor fences.
// The AFTER trigger runs inside the final committed_seq sqlite3_step, after its
// WHERE predicate has passed. A pre-UPDATE fence check alone misses this expiry.
void LeaseExpiresAfterSequenceUpdate(const std::filesystem::path& root) {
    for (bool pickupCase : {false, true}) {
        Fixture fixture(root);
        if (pickupCase) fixture.SeedDrop();
        else fixture.Spawn(5001);
        const auto before = fixture.Character(pickupCase ? fixture.second : fixture.first);
        const auto beforeEvents = fixture.Events();
        const auto beforeKills = Scalar(fixture.db->Handle(), "SELECT count(*) FROM world_kills");
        const auto beforeRequests = Scalar(fixture.db->Handle(), "SELECT count(*) FROM world_requests");
        auto kill = fixture.Kill(5001, 9001);
        auto pickup = FixturePickup(fixture.NextRequest(), 9001, 1, fixture.second, 50, "late region expiry");
        const auto request = pickupCase ? pickup.request : kill.request;
        SlowCall slow;
        slow.delayMs = 350;
        Require(sqlite3_create_function_v2(fixture.db->Handle(), "late_sequence_sleep", 0, SQLITE_UTF8,
                                         &slow, SleepInTrigger, nullptr, nullptr, nullptr) == SQLITE_OK,
                "register final-sequence delay UDF failed");
        Sql(fixture.db->Handle(), "CREATE TEMP TRIGGER slow_final_sequence AFTER UPDATE OF committed_seq ON world_regions "
            "WHEN OLD.world_id=1 AND OLD.map_id=1 AND OLD.region_id=7 "
            "AND NEW.committed_seq=OLD.committed_seq+1 BEGIN SELECT late_sequence_sleep(); END");
        Value(FixtureWorld(*fixture.db).Release(fixture.fence), "release long setup lease before final-sequence delay");
        const auto shortLease = Value(FixtureWorld(*fixture.db).Acquire(fixture.region, fixture.node, 150),
                                      "acquire 150ms final-sequence lease");
        fixture.fence.epoch = shortLease.epoch;
        const WErr error = pickupCase
            ? Error(FixtureWorld(*fixture.db).CommitPickup(fixture.fence, fixture.sequence, pickup))
            : Error(FixtureWorld(*fixture.db).CommitKill(fixture.fence, fixture.sequence, kill));
        Require(slow.calls == 1, "nontransactional UDF counter must prove AFTER committed_seq UPDATE was reached");
        Require(Scalar(fixture.db->Handle(), "SELECT CAST(unixepoch('subsec')*1000 AS INTEGER)") >= shortLease.expiresAtMs,
                "AFTER UPDATE delay did not actually cross the region lease expiry");
        Require(error == WErr::ExpiredLease, "region expired inside final UPDATE must refuse COMMIT as ExpiredLease");
        const auto snapshot = fixture.Snapshot();
        const auto current = fixture.Character(pickupCase ? fixture.second : fixture.first);
        Require(snapshot.lease.committedSeq == fixture.sequence && fixture.Events() == beforeEvents,
                "final-UPDATE expiry must roll back committed_seq and staged world events");
        Require(fixture.RequestRows(request) == 0 &&
                Scalar(fixture.db->Handle(), "SELECT count(*) FROM world_requests") == beforeRequests &&
                Scalar(fixture.db->Handle(), "SELECT count(*) FROM world_kills") == beforeKills,
                "final-UPDATE expiry must roll back request log and kill-generation latch");
        Require(current.gold == before.gold && current.exp == before.exp && current.inventory == before.inventory &&
                current.dataVersion == before.dataVersion,
                "final-UPDATE expiry must roll back reward/inventory/data-version mutations");
        if (pickupCase) {
            Require(snapshot.items.size() == 1 && snapshot.items[0].entityId == 9001 &&
                    Scalar(fixture.db->Handle(), "SELECT count(*) FROM world_ground_items WHERE taken_by<>0") == 0,
                    "final-UPDATE expiry must restore available ground item and remove pickup tombstone");
        } else {
            Require(Entity(snapshot, 5001).alive && Entity(snapshot, 5001).version == 1 &&
                    Entity(snapshot, 5001).state == "hp=100" && snapshot.items.empty(),
                    "final-UPDATE expiry must roll back death, entity version/state and every drop");
        }
        Sql(fixture.db->Handle(), "DROP TRIGGER slow_final_sequence");
        Require(sqlite3_create_function_v2(fixture.db->Handle(), "late_sequence_sleep", 0, SQLITE_UTF8,
                                         nullptr, nullptr, nullptr, nullptr, nullptr) == SQLITE_OK,
                "remove own final-sequence UDF failed");
        const NodeIdentity replacement{201, 3};
        const auto lease = Value(FixtureWorld(*fixture.db).Acquire(fixture.region, replacement, 5000),
                                 "replacement after final-sequence expiry");
        const Fence replacementFence{fixture.region, replacement, lease.epoch};
        Require(lease.epoch > shortLease.epoch && lease.committedSeq == fixture.sequence,
                "replacement must observe original pre-expiry sequence");
        const uint64_t committed = pickupCase
            ? Value(FixtureWorld(*fixture.db).CommitPickup(replacementFence, fixture.sequence, pickup), "replacement pickup retry").seq
            : Value(FixtureWorld(*fixture.db).CommitKill(replacementFence, fixture.sequence, kill), "replacement kill retry").seq;
        Require(committed == fixture.sequence + 1 && fixture.RequestRows(request) == 1,
                "original uncommitted request must remain retryable under replacement owner");
    }
    std::puts("PASS region-only fence: AFTER final sequence UPDATE expiry rolls back kill/pickup atomically");
}

void ActorFenceRequiredByDefault(const std::filesystem::path& root) {
    Fixture fixture(root);
    fixture.Spawn(7001);
    auto kill = fixture.Kill(7001, 9001);
    WorldStore strict(*fixture.db, mmo::persist::kRawHandleForTest); // No fixture opt-out on the production-default instance.
    auto rejected = strict.CommitKill(fixture.fence, fixture.sequence, kill);
    Require(Error(rejected) == WErr::InvalidInput, "default kill must refuse missing actor fence");
    Require(fixture.Snapshot().entities[0].alive, "missing actor fence must not kill the monster");
    fixture.sequence = Value(FixtureWorld(*fixture.db).CommitKill(fixture.fence, fixture.sequence, kill), "fixture kill").seq;
    auto pickup = FixturePickup(fixture.NextRequest(), 9001, 1, fixture.second, 50, "missing actor");
    Require(Error(strict.CommitPickup(fixture.fence, fixture.sequence, pickup)) == WErr::InvalidInput,
            "default pickup must refuse missing actor fence");
    Require(fixture.Snapshot().items.size() == 1 && fixture.Character(fixture.second).inventory.empty(),
            "missing actor fence must not consume or grant the item");
}
} // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        const std::filesystem::path root = argc > 1 ? argv[1] : ".";
        ConcurrentPickupAndReopen(root);
        KillRollback(root);
        PickupRollback(root);
        NonMonsterAndSlotBounds(root);
        LeaseExpiresDuringTransaction(root);
        LeaseExpiresAfterSequenceUpdate(root);
        ActorFenceRequiredByDefault(root);
        std::printf("world_store_adversarial_tests: %d checks passed\n", checks);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAIL after %d checks: %s\n", checks, error.what());
        return 1;
    }
}
