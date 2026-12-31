#pragma once
// HashPool (lane loginpool, R-66): a small bounded FIFO thread pool for password KDF work (PBKDF2 verify / hash), so
// the slow KDF never runs on the single persistence worker that owns the store. It knows nothing about passwords or
// the store: callers submit closures.
// - Bounded: at most maxQueued jobs wait (running jobs not counted); Submit past that returns false (caller falls back).
// - FIFO: jobs START in submission order (with one thread they also finish in order).
// - Shutdown: refuses new jobs, RUNS every job already queued (nothing is dropped), then joins the threads. Idempotent;
//   the destructor calls it.
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace mmo::persist {

class HashPool {
public:
    using Job = std::function<void()>;
    // threads: 0 = DefaultThreads(). maxQueued: 0 is raised to 1.
    HashPool(size_t threads, size_t maxQueued);
    ~HashPool();
    HashPool(const HashPool&) = delete;
    HashPool& operator=(const HashPool&) = delete;

    bool Submit(Job job);  // false: stopped or queue full (job not taken)
    void Shutdown();       // drain queued jobs, join; idempotent
    size_t Queued() const;
    size_t Threads() const { return threads_.size(); }
    size_t MaxQueued() const { return maxQueued_; }
    // min(4, hardware_concurrency - 1), at least 1.
    static size_t DefaultThreads();

private:
    void Loop();
    const size_t maxQueued_;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::deque<Job> queue_;
    bool stop_ = false;
    std::vector<std::thread> threads_;
    std::mutex joinMu_;  // serializes concurrent Shutdown calls
};

} // namespace mmo::persist
