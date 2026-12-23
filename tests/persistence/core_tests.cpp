// Core module tests (owner: Claude). Usage: core_tests <scratch dir>
#include "Aoi.h"
#include "service_factory_opener.h"
#include "SaveCoordinator.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <random>

#include "sqlite3.h"

#include <cstdio>
#include <fstream>
#include <stdexcept>
#include <string>

using namespace mmo;
using namespace mmo::persist;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static void Exec(const std::string& path, const char* sql)
{
    sqlite3* db = nullptr;
    sqlite3_open(path.c_str(), &db);
    sqlite3_busy_timeout(db, 5000);
    char* err = nullptr;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &err) != SQLITE_OK) {
        std::printf("sql error: %s\n", err ? err : "?");
        sqlite3_free(err);
    }
    sqlite3_close(db);
}

// Processes replies like the game loop does; returns how many save replies were seen.
static int Pump(PersistenceService& s, core::SaveCoordinator& c, uint64_t now)
{
    s.Flush();
    int n = 0;
    for (auto& r : s.DrainReplies())
        if (r.kind == Reply::Kind::Save) { c.OnSaveReply(r, now); ++n; }
    return n;
}

static void TestSaveCoordinator(const std::string& dir)
{
    const std::string path = dir + "/core_test.db";
    for (const char* sfx : {"", "-wal", "-shm"}) std::remove((path + sfx).c_str());
    auto sr = PersistenceService::Start(WithFactoryOpener({path, 1000, 64, 32}));
    CHECK(sr.ok());
    if (!sr) return;
    auto& svc = *sr.value();
    core::SaveCoordinator c(svc);

    CHECK(svc.PostRegister(1, "coreuser", "password1"));
    svc.Flush();
    AccountId acc = svc.DrainReplies()[0].account;
    CHECK(svc.PostSelectOrCreate(2, acc, "CoreHero", 0));
    svc.Flush();
    CharacterRecord rec = svc.DrainReplies()[0].character;
    auto load = [&]() {
        CHECK(svc.PostSelectOrCreate(99, acc, "CoreHero", 0));
        svc.Flush();
        for (auto& r : svc.DrainReplies())
            if (r.kind == Reply::Kind::SelectOrCreate) return r.character;
        return CharacterRecord{};
    };

    // Happy path: ACK clears the snapshot.
    rec.level = 5;
    c.Save(rec);
    CHECK(c.PendingCount() == 1 && !c.AccountHasUnsafeSave(acc));
    CHECK(Pump(svc, c, 0) == 1);
    CHECK(c.PendingCount() == 0 && c.Idle());
    CHECK(load().level == 5);

    // Real DB failure: snapshot retained, account unsafe, backoff respected, retried after the fault clears.
    Exec(path, "CREATE TRIGGER fail99 BEFORE UPDATE ON characters WHEN NEW.level = 99 BEGIN SELECT RAISE(ABORT, 'injected'); END;");
    rec.level = 99;
    c.Save(rec);
    CHECK(Pump(svc, c, 1000) == 1);
    CHECK(c.PendingCount() == 1 && c.AccountHasUnsafeSave(acc));
    c.Retry(1500, false);                  // before backoff (2 s): nothing posted
    CHECK(svc.Inflight() == 0);
    c.Retry(3001, false);                  // after backoff: posted, still failing
    CHECK(Pump(svc, c, 3001) == 1 && c.PendingCount() == 1);
    Exec(path, "DROP TRIGGER fail99;");
    c.Retry(0, true);
    CHECK(Pump(svc, c, 4000) == 1);
    CHECK(c.PendingCount() == 0 && !c.AccountHasUnsafeSave(acc));
    CHECK(load().level == 99);

    // An older ACK never clears a newer snapshot.
    rec.level = 10;
    c.Save(rec);           // version A
    rec.level = 11;
    c.Save(rec);           // version B (the worker may coalesce A into B or answer both)
    {
        Reply stale;       // an ACK for a version that is not the latest must not clear the snapshot
        stale.kind = Reply::Kind::Save;
        stale.ticket = 0;
        stale.character.id = rec.id;
        c.OnSaveReply(stale, 0);
        CHECK(c.PendingCount() == 1);
    }
    CHECK(Pump(svc, c, 0) >= 1);
    CHECK(c.PendingCount() == 0);
    CHECK(load().level == 11);

    // Fence, committed: held snapshots older than the fence are dropped, newer ones are written.
    rec.level = 20;
    c.Save(rec);
    CHECK(Pump(svc, c, 0) == 1);
    c.BeginFence(rec.id);
    CHECK(c.IsFenced(rec.id));
    rec.level = 21; rec.gold = 0;          // taken after paying
    c.Save(rec);
    CHECK(svc.Inflight() == 0);            // held, not posted
    CHECK(c.AccountHasUnsafeSave(acc));    // relogin must wait
    c.Retry(0, true);
    CHECK(svc.Inflight() == 0);            // still held while fenced
    c.EndFence(rec.id, true, 1000);
    CHECK(!c.IsFenced(rec.id) && svc.Inflight() == 1);
    CHECK(Pump(svc, c, 0) == 1 && c.Idle());
    CHECK(load().level == 21);

    // Fence, failed: a snapshot taken after paying gets the cost added back.
    rec.gold = 5000;
    c.Save(rec);
    CHECK(Pump(svc, c, 0) == 1);
    c.BeginFence(rec.id);
    rec.gold = 4000; rec.level = 22;
    c.Save(rec);
    c.EndFence(rec.id, false, 1000);
    CHECK(Pump(svc, c, 0) == 1 && c.Idle());
    CharacterRecord after = load();
    CHECK(after.gold == 5000 && after.level == 22);

    // Fence, committed with only an OLDER held snapshot (failed before paying): it is dropped, not replayed.
    Exec(path, "CREATE TRIGGER fail77 BEFORE UPDATE ON characters WHEN NEW.level = 77 BEGIN SELECT RAISE(ABORT, 'injected'); END;");
    rec.level = 77; rec.gold = 5000;
    c.Save(rec);
    CHECK(Pump(svc, c, 0) == 1 && c.PendingCount() == 1);
    Exec(path, "DROP TRIGGER fail77;");
    c.BeginFence(rec.id);
    c.EndFence(rec.id, true, 1000);
    CHECK(c.Idle() && svc.Inflight() == 0);

    // Fence, failed with only an older held snapshot: it is written unchanged.
    rec.level = 77;
    Exec(path, "CREATE TRIGGER fail77b BEFORE UPDATE ON characters WHEN NEW.level = 77 BEGIN SELECT RAISE(ABORT, 'injected'); END;");
    c.Save(rec);
    CHECK(Pump(svc, c, 0) == 1);
    Exec(path, "DROP TRIGGER fail77b;");
    c.BeginFence(rec.id);
    c.EndFence(rec.id, false, 1000);
    CHECK(Pump(svc, c, 0) == 1 && c.Idle());
    CHECK(load().level == 77 && load().gold == 5000);

    // EndFence without a fence is a no-op.
    c.EndFence(rec.id, true, 1000);
    CHECK(c.Idle());

    // Stale snapshot (DB grant committed after it was taken): dropped, reported for reload, never retried.
    {
        Exec(path, "UPDATE characters SET data_version = data_version + 1 WHERE name = 'CoreHero';");
        CharacterRecord old = rec;
        old.level = 40;
        c.Save(old);
        CHECK(Pump(svc, c, 0) == 1);
        CHECK(c.PendingCount() == 0);
        auto st = c.TakeStale();
        CHECK(st.size() == 1 && st[0] == rec.id);
        CHECK(c.TakeStale().empty());
        CHECK(load().level == 77);  // unchanged
        rec = load();               // reload carries the new data_version
        CHECK(rec.dataVersion == 1);
        CHECK(c.IsHeld(rec.id));
        c.EndReload(rec.id);  // owner applied the reloaded row
        CHECK(!c.IsHeld(rec.id) && c.Idle());
    }

    // Quarantine file.
    Exec(path, "CREATE TRIGGER failq BEFORE UPDATE ON characters BEGIN SELECT RAISE(ABORT, 'injected'); END;");
    rec.level = 30;
    rec.inventory = {{1, 7, 2}};
    rec.equipment = {{0, 9}};
    c.Save(rec);
    CHECK(Pump(svc, c, 0) == 1 && c.PendingCount() == 1);
    const std::string q = dir + "/core_test.unsaved.txt";
    CHECK(c.WriteQuarantine(q));
    std::ifstream in(q);
    std::string header, line;
    std::getline(in, header);
    std::getline(in, line);
    CHECK(header.rfind("# MMOGame unsaved", 0) == 0);
    CHECK(line.find("CoreHero 0 30 ") != std::string::npos && line.find("| 1:7:2 | 0:9") != std::string::npos);
    CHECK(!c.WriteQuarantine(dir + "/no_such_dir/x.txt"));
    Exec(path, "DROP TRIGGER failq;");
}

using core::AoiGrid;
using core::EntityKind;
using core::InterestManager;
using core::MakeKey;

static bool Has(const std::vector<core::EntityKey>& v, core::EntityKey k) { return std::find(v.begin(), v.end(), k) != v.end(); }

static void TestAoi()
{
    AoiGrid g(100, 100, 16);  // 7 x 7 cells
    const auto a = MakeKey(EntityKind::Player, 1), b = MakeKey(EntityKind::Player, 2), m = MakeKey(EntityKind::Monster, 1);
    CHECK(core::KindOf(m) == EntityKind::Monster && core::IdOf(m) == 1 && a != m);
    g.Upsert(a, 50, 50);
    g.Upsert(b, 60, 50);   // same/adjacent cell: visible
    g.Upsert(m, 5, 5);     // far corner: not visible
    CHECK(g.Size() == 3 && g.Contains(m));

    InterestManager im(1);
    im.AddObserver(a);
    im.AddObserver(b);
    std::unordered_map<core::EntityKey, InterestManager::Delta> out;
    auto tick = [&]() { out.clear(); im.Tick(g, [&](core::EntityKey o, const InterestManager::Delta& d) { out[o] = d; }); };

    tick();
    CHECK(out.count(a) && Has(out[a].enter, b) && !Has(out[a].enter, a) && !Has(out[a].enter, m));
    CHECK(out.count(b) && Has(out[b].enter, a));

    tick();  // nothing changed: no deltas at all
    CHECK(out.empty());

    g.Upsert(b, 62, 50);
    im.MarkDirty(b);
    tick();  // b moved within view: update to a only (b does not see itself)
    CHECK(out.count(a) && out[a].update == std::vector<core::EntityKey>{b} && out[a].enter.empty());
    CHECK(!out.count(b));

    im.MarkDirty(m);  // dirty but out of view: nobody gets it
    tick();
    CHECK(out.empty());

    g.Upsert(m, 52, 52);  // monster walks into view: enter (not update) even without dirty
    tick();
    CHECK(Has(out[a].enter, m) && Has(out[b].enter, m));

    g.Upsert(b, 95, 5);   // b leaves a's 3x3 neighbourhood
    im.MarkDirty(b);
    tick();
    CHECK(Has(out[a].leave, b) && !Has(out[a].update, b));
    CHECK(Has(out[b].leave, a) && Has(out[b].leave, m));

    g.Remove(m);           // despawn: explicit leave
    tick();
    CHECK(Has(out[a].leave, m));
    CHECK(im.ViewOf(a) && im.ViewOf(a)->empty());

    im.RemoveObserver(b);
    g.Remove(b);
    CHECK(im.ViewOf(b) == nullptr && im.ObserverCount() == 1);

    // Hostile coordinates are clamped, never out of range.
    g.Upsert(b, std::numeric_limits<float>::quiet_NaN(), -1e30f);
    g.Upsert(m, 1e30f, std::numeric_limits<float>::infinity());
    CHECK(g.Contains(b) && g.Contains(m));
    g.Remove(b);
    g.Remove(m);
    g.Remove(m);  // double remove is a no-op
    CHECK(g.Size() == 1);

    // Load shape: 1000 players packed on the 100x100 map, all moving each tick.
    AoiGrid big(100, 100, 16);
    InterestManager bim(1);
    std::mt19937 rng(42);
    std::uniform_real_distribution<float> pos(0.5f, 99.5f), step(-0.5f, 0.5f);
    std::vector<std::pair<float, float>> p(1000);
    for (uint32_t i = 0; i < 1000; ++i) {
        p[i] = {pos(rng), pos(rng)};
        big.Upsert(MakeKey(EntityKind::Player, i + 1), p[i].first, p[i].second);
        bim.AddObserver(MakeKey(EntityKind::Player, i + 1));
    }
    size_t events = 0;
    bim.Tick(big, [&](core::EntityKey, const InterestManager::Delta& d) { events += d.enter.size(); });
    double worst = 0;
    for (int t = 0; t < 30; ++t) {
        for (uint32_t i = 0; i < 1000; ++i) {
            p[i].first = std::min(99.5f, std::max(0.5f, p[i].first + step(rng)));
            p[i].second = std::min(99.5f, std::max(0.5f, p[i].second + step(rng)));
            big.Upsert(MakeKey(EntityKind::Player, i + 1), p[i].first, p[i].second);
            bim.MarkDirty(MakeKey(EntityKind::Player, i + 1));
        }
        auto t0 = std::chrono::steady_clock::now();
        bim.Tick(big, [&](core::EntityKey, const InterestManager::Delta& d) { events += d.update.size(); });
        worst = std::max(worst, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    }
    std::printf("aoi load: 1000 packed players, 30 ticks, %zu events, worst tick %.2f ms (informational, build-dependent)\n", events, worst);
    // Symmetry: every observer's view equals a brute-force recomputation from the grid.
    bool consistent = true;
    for (uint32_t i = 0; i < 1000 && consistent; ++i) {
        auto self = MakeKey(EntityKind::Player, i + 1);
        std::vector<core::EntityKey> expect;
        big.ForEachNear(self, 1, [&](core::EntityKey k) { if (k != self) expect.push_back(k); });
        std::sort(expect.begin(), expect.end());
        consistent = *bim.ViewOf(self) == expect;
    }
    CHECK(consistent);
}

// Stale snapshot hold: StaleSnapshot -> held (nothing posted, account unsafe) -> reload -> EndReload -> next save
// carries the DB dataVersion. Reload failure keeps holding; offline discard drops the stale snapshot.
static void TestStaleHold(const std::string& dir)
{
    const std::string path = dir + "/core_stale_test.db";
    for (const char* sfx : {"", "-wal", "-shm"}) std::remove((path + sfx).c_str());
    auto sr = PersistenceService::Start(WithFactoryOpener({path, 1000, 64, 32}));
    CHECK(sr.ok());
    if (!sr) return;
    auto& svc = *sr.value();
    core::SaveCoordinator c(svc);
    CHECK(svc.PostRegister(1, "staleuser", "password1"));
    svc.Flush();
    AccountId acc = svc.DrainReplies()[0].account;
    CHECK(svc.PostSelectOrCreate(2, acc, "StaleHero", 0));
    svc.Flush();
    CharacterRecord rec = svc.DrainReplies()[0].character;
    CHECK(rec.dataVersion == 0);

    // A DB-side grant bumps data_version after the in-memory copy was taken.
    Exec(path, ("UPDATE characters SET gold = gold + 500, data_version = 3 WHERE id = " + std::to_string(rec.id)).c_str());
    rec.level = 9;  // stale in-memory progress
    c.Save(rec);
    CHECK(Pump(svc, c, 0) == 1);
    CHECK(c.IsHeld(rec.id) && c.HoldCount() == 1 && c.PendingCount() == 0);
    CHECK(c.AccountHasUnsafeSave(acc));
    auto stale = c.TakeStale();
    CHECK(stale.size() == 1 && stale[0] == rec.id);
    CHECK(c.TakeStale().empty());

    // Held: new snapshots are recorded but never posted, even by Retry ignoring backoff.
    rec.level = 10;
    c.Save(rec);
    CHECK(svc.Inflight() == 0 && c.PendingCount() == 1);
    c.Retry(1000000, true);
    CHECK(svc.Inflight() == 0);

    // Reload failure (simulated: the owner does not call EndReload): still held after time passes.
    c.Retry(5000000, false);
    CHECK(svc.Inflight() == 0 && c.IsHeld(rec.id) && c.AccountHasUnsafeSave(acc) && !c.Idle());

    // Shutdown while held: reported as unresolved, but the stale snapshot is not quarantined as data.
    {
        const std::string q = dir + "/core_stale.unsaved.txt";
        CHECK(c.WriteQuarantine(q));
        std::ifstream in(q);
        std::string line, all;
        int dataRows = 0;
        while (std::getline(in, line)) {
            all += line + "\n";
            if (!line.empty() && line[0] != '#') ++dataRows;
        }
        CHECK(dataRows == 0);
        CHECK(all.find("# unresolved-stale character=" + std::to_string(rec.id) + " ") != std::string::npos);
    }
    // Held with nothing pending is still not idle (shutdown must not report success).
    {
        core::SaveCoordinator c2(svc);
        Exec(path, ("UPDATE characters SET data_version = data_version + 1 WHERE id = " + std::to_string(rec.id)).c_str());
        c2.Save(rec);
        CHECK(Pump(svc, c2, 0) == 1);
        CHECK(c2.PendingCount() == 0 && c2.HoldCount() == 1 && !c2.Idle());
        c2.EndReload(rec.id);
        CHECK(c2.Idle());
        Exec(path, ("UPDATE characters SET data_version = 3 WHERE id = " + std::to_string(rec.id)).c_str());
    }

    // Reload reply: DB row is authoritative.
    CHECK(svc.PostReload(0, rec.id));
    svc.Flush();
    auto reps = svc.DrainReplies();
    CHECK(reps.size() == 1 && reps[0].kind == Reply::Kind::Reload && reps[0].error == Error::Ok);
    CharacterRecord db = reps.empty() ? CharacterRecord{} : reps[0].character;
    CHECK(db.id == rec.id && db.dataVersion == 3 && db.gold == rec.gold + 500 && db.level == 1);
    c.EndReload(rec.id);
    CHECK(!c.IsHeld(rec.id) && c.PendingCount() == 0 && !c.AccountHasUnsafeSave(acc) && c.Idle());
    db.x = rec.x;  // live position kept by the owner
    c.Save(db);    // next save carries dataVersion 3
    CHECK(Pump(svc, c, 0) == 1);
    CHECK(c.PendingCount() == 0 && !c.IsHeld(rec.id) && c.TakeStale().empty());

    // Reload of a missing character reports an error (owner keeps holding and retries).
    CHECK(svc.PostReload(0, 987654));
    svc.Flush();
    reps = svc.DrainReplies();
    CHECK(reps.size() == 1 && reps[0].error == Error::NotFound && reps[0].character.id == 987654);

    // Offline discard: stale again, the logout snapshot is held, EndReload drops it without saving.
    Exec(path, ("UPDATE characters SET data_version = 4 WHERE id = " + std::to_string(rec.id)).c_str());
    db.level = 42;
    c.Save(db);
    CHECK(Pump(svc, c, 0) == 1 && c.IsHeld(rec.id));
    db.level = 43;
    c.Save(db);  // logout snapshot
    c.EndReload(rec.id);
    CHECK(c.PendingCount() == 0 && c.Idle() && svc.Inflight() == 0);
    CHECK(svc.PostReload(0, rec.id));
    svc.Flush();
    reps = svc.DrainReplies();
    CHECK(reps.size() == 1 && reps[0].character.level == 1 && reps[0].character.dataVersion == 4 &&
          reps[0].character.gold == rec.gold + 500);
}

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::string dir = argc > 1 ? argv[1] : ".";
    try {
        std::printf("[save_coordinator]\n");
        TestSaveCoordinator(dir);
        std::printf("[stale_hold]\n");
        TestStaleHold(dir);
        std::printf("[aoi]\n");
        TestAoi();
    } catch (const std::exception& e) {
        std::printf("FAIL uncaught exception after %d checks: %s\n", g_pass + g_fail, e.what());
        return 1;
    }
    std::printf("core_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
