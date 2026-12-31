// Lane loginpool (R-66): HashPool (ordering, bound, concurrency, shutdown drain) and PersistenceService split auth on
// the pool (same results and security properties as the worker path; shutdown completes every queued login/register).
// Usage: hash_pool_tests <scratch dir>
#include "HashPool.h"
#include "Crypto.h"
#include "PersistenceService.h"
#include "service_factory_opener.h"

#include "sqlite3.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace mmo::persist;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); std::fflush(stdout); } } while (0)

struct Gate {
    std::mutex mu;
    std::condition_variable cv;
    bool open = false;
    void Wait() { std::unique_lock<std::mutex> lk(mu); cv.wait(lk, [&] { return open; }); }
    void Open() { { std::lock_guard<std::mutex> lk(mu); open = true; } cv.notify_all(); }
};

static void TestPool()
{
    CHECK(HashPool::DefaultThreads() >= 1 && HashPool::DefaultThreads() <= 4);
    // FIFO: one thread runs jobs in submission order.
    {
        HashPool pool(1, 100);
        std::mutex mu;
        std::vector<int> order;
        for (int i = 0; i < 50; i++) CHECK(pool.Submit([&, i] { std::lock_guard<std::mutex> lk(mu); order.push_back(i); }));
        pool.Shutdown();
        bool inOrder = order.size() == 50;
        for (size_t i = 0; inOrder && i < order.size(); i++) inOrder = order[i] == int(i);
        CHECK(inOrder);
    }
    // Bounded queue: with the only thread blocked, exactly maxQueued jobs are accepted; the rest are refused.
    {
        HashPool pool(1, 3);
        Gate g;
        std::atomic<bool> started{false};
        CHECK(pool.Submit([&] { started = true; g.Wait(); }));
        for (int i = 0; i < 500 && !started; i++) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        CHECK(started);
        std::atomic<int> ran{0};
        int accepted = 0;
        for (int i = 0; i < 6; i++) accepted += pool.Submit([&] { ++ran; }) ? 1 : 0;
        CHECK(accepted == 3);
        CHECK(pool.Queued() == 3);
        g.Open();
        pool.Shutdown();
        CHECK(ran == 3);
    }
    // Concurrency is bounded by the thread count and really parallel.
    {
        HashPool pool(4, 64);
        CHECK(pool.Threads() == 4);
        std::atomic<int> now{0}, peak{0}, done{0};
        for (int i = 0; i < 32; i++)
            CHECK(pool.Submit([&] {
                const int n = ++now;
                int p = peak.load();
                while (n > p && !peak.compare_exchange_weak(p, n)) {}
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
                --now;
                ++done;
            }));
        pool.Shutdown();
        CHECK(done == 32);
        CHECK(peak.load() <= 4);
        CHECK(peak.load() >= 2);
    }
    // Shutdown drains: every queued job runs before Shutdown returns; later submissions are refused; idempotent.
    {
        HashPool pool(2, 1000);
        std::atomic<int> ran{0};
        for (int i = 0; i < 200; i++) CHECK(pool.Submit([&] { std::this_thread::sleep_for(std::chrono::microseconds(200)); ++ran; }));
        pool.Shutdown();
        CHECK(ran == 200);
        CHECK(!pool.Submit([&] { ++ran; }));
        pool.Shutdown();
        CHECK(ran == 200);
    }
    // A throwing job does not kill its thread.
    {
        HashPool pool(1, 10);
        std::atomic<int> ran{0};
        CHECK(pool.Submit([] { throw 1; }));
        CHECK(pool.Submit([&] { ++ran; }));
        pool.Shutdown();
        CHECK(ran == 1);
    }
}

static std::string StoredHash(const std::string& path, const char* user)
{
    sqlite3* db = nullptr;
    std::string out;
    if (sqlite3_open(path.c_str(), &db) == SQLITE_OK) {
        sqlite3_stmt* s = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT password_hash FROM accounts WHERE username = ?1", -1, &s, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(s, 1, user, -1, SQLITE_TRANSIENT);
            if (sqlite3_step(s) == SQLITE_ROW) out = (const char*)sqlite3_column_text(s, 0);
        }
        sqlite3_finalize(s);
    }
    sqlite3_close(db);
    return out;
}

static std::vector<Reply> Settle(PersistenceService& s)
{
    s.Flush();
    return s.DrainReplies();
}

static void TestService(const std::string& dir)
{
    const std::string path = dir + "/hash_pool_service.db";
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((path + sfx).c_str());
    PersistenceService::Config c{path, 1000, 64, 32};
    c.hashThreads = 3;
    c.ticketPurgeIntervalMs = 0;
    {
        auto sr = PersistenceService::Start(WithFactoryOpener(c));
        CHECK(sr.ok());
        if (!sr.ok()) return;
        auto& s = *sr.value();
        CHECK(s.HashThreads() == 3);
        CHECK(s.PostRegister(1, "alice", "password1"));
        CHECK(s.PostRegister(2, "Alice", "password2"));   // case-insensitive duplicate
        CHECK(s.PostRegister(3, "x", "password1"));       // invalid name: no KDF
        CHECK(s.PostRegister(4, "bob", "short"));         // invalid password: no KDF
        CHECK(s.PostRegister(5, "bob", "password1"));
        auto reps = Settle(s);
        CHECK(reps.size() == 5);
        int okCount = 0, taken = 0, invalid = 0;
        for (auto& r : reps) {
            CHECK(r.kind == Reply::Kind::Register);
            if (r.error == Error::Ok) ++okCount;
            if (r.error == Error::UsernameTaken) ++taken;
            if (r.error == Error::InvalidInput) ++invalid;
        }
        CHECK(okCount == 2 && taken == 1 && invalid == 2);
        CHECK(s.HashJobsRun() == 3);  // alice, Alice, bob: invalid input never reaches the pool
        CHECK(s.PostLogin(10, "alice", "password1"));
        CHECK(s.PostLogin(11, "alice", "wrongpass"));
        CHECK(s.PostLogin(12, "nobody", "password1"));
        CHECK(s.PostLogin(13, "bad name", "password1"));
        CHECK(s.PostLogin(14, "alice", std::string(64, 'p')));  // over-long: dummy verify, InvalidCredentials
        CHECK(s.PostLogin(15, "ALICE", "password1"));          // lookup is case-insensitive as before
        reps = Settle(s);
        CHECK(reps.size() == 6);
        for (auto& r : reps) {
            CHECK(r.kind == Reply::Kind::Login);
            if (r.ticket == 10 || r.ticket == 15) CHECK(r.error == Error::Ok && r.account > 0);
            else CHECK(r.error == Error::InvalidCredentials && r.account == 0);
        }
        CHECK(s.HashFallbacks() == 0);
        CHECK(s.HashJobsRun() == 9);
        // Per-name causality (old FIFO contract): Register then Login of the same new name, pipelined, logs in; the
        // replies of one name come back in posting order. Another name in between runs in parallel.
        CHECK(s.PostRegister(20, "carol", "password1"));
        CHECK(s.PostRegister(21, "dave", "password1"));
        CHECK(s.PostRegister(22, "CAROL", "password1"));
        CHECK(s.PostLogin(23, "carol", "password1"));
        CHECK(s.PostLogin(24, "Carol", "nope12"));
        CHECK(s.PostLogin(25, "dave", "password1"));
        reps = Settle(s);
        CHECK(reps.size() == 6);
        std::vector<Ticket> carol;
        AccountId carolId = 0, loginId = -1;
        for (auto& r : reps) {
            if (r.ticket == 20 || r.ticket == 22 || r.ticket == 23 || r.ticket == 24) carol.push_back(r.ticket);
            if (r.ticket == 20) { CHECK(r.error == Error::Ok); carolId = r.account; }
            if (r.ticket == 22) CHECK(r.error == Error::UsernameTaken);
            if (r.ticket == 23) { CHECK(r.error == Error::Ok); loginId = r.account; }
            if (r.ticket == 24) CHECK(r.error == Error::InvalidCredentials);
            if (r.ticket == 21 || r.ticket == 25) CHECK(r.error == Error::Ok);
        }
        CHECK(carolId > 0 && loginId == carolId);
        CHECK(carol == (std::vector<Ticket>{20, 22, 23, 24}));
    }
    // Rehash on the pool: a 1000-iteration hash is upgraded to the new work factor after a good login only.
    CHECK(StoredHash(path, "alice").find("$1000$") != std::string::npos);
    c.kdfIterations = 2000;
    {
        auto sr = PersistenceService::Start(WithFactoryOpener(c));
        CHECK(sr.ok());
        if (!sr.ok()) return;
        auto& s = *sr.value();
        CHECK(s.PostLogin(1, "bob", "wrongpass"));
        auto reps = Settle(s);
        CHECK(reps.size() == 1 && reps[0].error == Error::InvalidCredentials);
        CHECK(StoredHash(path, "bob").find("$1000$") != std::string::npos);  // wrong password: no rehash
        CHECK(s.PostLogin(2, "alice", "password1"));
        reps = Settle(s);
        CHECK(reps.size() == 1 && reps[0].error == Error::Ok);
        const std::string h = StoredHash(path, "alice");
        CHECK(h.find("$2000$") != std::string::npos);
        CHECK(crypto::VerifyPassword("password1", h));
        CHECK(!crypto::VerifyPassword("password2", h));
    }
    // Shutdown drain: registrations queued at destruction all complete (accounts exist afterwards).
    {
        auto sr = PersistenceService::Start(WithFactoryOpener(c));
        CHECK(sr.ok());
        if (!sr.ok()) return;
        auto svc = std::move(sr.value());
        for (int i = 0; i < 20; i++) CHECK(svc->PostRegister(Ticket(100 + i), "drain" + std::to_string(i), "password1"));
        svc.reset();  // destructor: worker waits for outstanding KDF jobs, then the pool joins
    }
    int present = 0;
    for (int i = 0; i < 20; i++) present += StoredHash(path, ("drain" + std::to_string(i)).c_str()).empty() ? 0 : 1;
    CHECK(present == 20);
    // Pool full: the KDF falls back to the worker, nothing is refused.
    c.hashThreads = 1;
    c.hashQueueMax = 1;
    {
        auto sr = PersistenceService::Start(WithFactoryOpener(c));
        CHECK(sr.ok());
        if (!sr.ok()) return;
        auto& s = *sr.value();
        for (int i = 0; i < 12; i++) CHECK(s.PostLogin(Ticket(200 + i), "drain" + std::to_string(i), "password1"));
        auto reps = Settle(s);
        CHECK(reps.size() == 12);
        int ok = 0;
        for (auto& r : reps) ok += r.error == Error::Ok ? 1 : 0;
        CHECK(ok == 12);
        CHECK(s.HashJobsRun() + s.HashFallbacks() == 12);
        std::printf("pool-full run: %llu on pool, %llu on worker\n", (unsigned long long)s.HashJobsRun(),
                    (unsigned long long)s.HashFallbacks());
    }
    for (const char* sfx : { "", "-wal", "-shm" }) std::remove((path + sfx).c_str());
}

int main(int argc, char** argv)
{
    if (argc < 2) { std::printf("usage: hash_pool_tests <scratch dir>\n"); return 2; }
    TestPool();
    TestService(argv[1]);
    std::printf("hash_pool_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
