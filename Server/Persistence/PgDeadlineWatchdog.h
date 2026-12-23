#pragma once
// Deadline watchdog of OfflineCanonical15IdentitySession::RestoreAndVerify (PgOfflineIdentity.cpp), header-only so the
// lock/lifetime contract is unit-testable with fake cancel handles (tests/persistence/pg_offline_identity_tests.cpp).
//
// At the deadline (and every `periodMs` after it, until stopped) it kills the registered job (the pg_restore process
// tree) and asks every registered connection to cancel its running statement.
//
// Lock contract (Codex pgid-bounded-review residual): the mutex protects ONLY the registration list, the job slot and
// the stop flag. Fire() copies a snapshot of the registered handles (shared ownership) under the mutex and calls the
// blocking Cancel() of each handle with the mutex RELEASED. Add/Remove/AttachJob/Stop therefore never wait for a cancel
// round trip. Lifetime: a handle is owned by shared_ptr; Remove() only drops the registration, and an in-flight cancel
// keeps its own reference, so a CancelHandle is never freed while a cancel on it is running. Stop() joins the thread,
// i.e. it waits for at most one in-flight Cancel() call per handle, each of which is bounded by `cancelBudgetMs`
// (pg::CancelHandle::Cancel uses the non-blocking libpq cancel API with that budget).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace mmo::persist::offline_identity::detail {

template <class Handle>
class BasicWatchdog {
public:
    using Clock = std::chrono::steady_clock;
    using KillJob = void (*)(void* job);
    BasicWatchdog(Clock::time_point deadline, KillJob kill, unsigned long cancelBudgetMs = 2000, unsigned long periodMs = 250)
        : dl_(deadline), kill_(kill), budget_(cancelBudgetMs), period_(periodMs)
    {
        t_ = std::thread([this]() { Run(); });
    }
    ~BasicWatchdog() { Stop(); }
    BasicWatchdog(const BasicWatchdog&) = delete;
    BasicWatchdog& operator=(const BasicWatchdog&) = delete;
    void AttachJob(void* j) noexcept
    {
        std::lock_guard<std::mutex> l(m_);
        job_ = j;
        if (j && expired_ && kill_) kill_(j);  // TerminateJobObject: non-blocking
    }
    void Add(std::shared_ptr<Handle> c)
    {
        std::lock_guard<std::mutex> l(m_);
        cs_.push_back(std::move(c));
    }
    void Remove(const Handle* c) noexcept
    {
        std::lock_guard<std::mutex> l(m_);
        cs_.erase(std::remove_if(cs_.begin(), cs_.end(), [c](const std::shared_ptr<Handle>& p) { return p.get() == c; }), cs_.end());
    }
    bool Expired() const noexcept { return expired_.load(); }
    // Stops the thread; returns whether the deadline fired.
    bool Stop() noexcept
    {
        try {
            {
                std::lock_guard<std::mutex> l(m_);
                stop_ = true;
                job_ = nullptr;
                cs_.clear();
            }
            cv_.notify_all();
            if (t_.joinable()) t_.join();
        } catch (...) {
            if (t_.joinable()) t_.detach();
        }
        return expired_.load();
    }

private:
    void Run() noexcept
    {
        try {
            std::unique_lock<std::mutex> l(m_);
            if (cv_.wait_until(l, dl_, [this] { return stop_; })) return;
            expired_ = true;
            do {
                Fire(l);
                if (stop_) return;
            } while (!cv_.wait_for(l, std::chrono::milliseconds(period_), [this] { return stop_; }));
        } catch (...) {
        }
    }
    // Called with `l` held; returns with `l` held. The cancels run with the mutex released.
    void Fire(std::unique_lock<std::mutex>& l)
    {
        if (job_ && kill_) kill_(job_);
        std::vector<std::shared_ptr<Handle>> snap(cs_);  // copy under the lock (shared ownership keeps handles alive)
        l.unlock();
        for (auto& c : snap) {
            try { c->Cancel(budget_); } catch (...) {}
        }
        snap.clear();  // last reference may free a handle that was removed meanwhile: outside the lock
        l.lock();
    }
    Clock::time_point dl_;
    KillJob kill_;
    unsigned long budget_;
    unsigned long period_;
    std::mutex m_;
    std::condition_variable cv_;
    bool stop_ = false;
    std::atomic<bool> expired_{false};
    void* job_ = nullptr;
    std::vector<std::shared_ptr<Handle>> cs_;
    std::thread t_;
};

}  // namespace mmo::persist::offline_identity::detail
