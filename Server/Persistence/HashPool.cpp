#include "HashPool.h"

#include <algorithm>

namespace mmo::persist {

size_t HashPool::DefaultThreads()
{
    const unsigned hw = std::thread::hardware_concurrency();
    const size_t spare = hw > 1 ? size_t(hw - 1) : size_t(1);
    return std::min<size_t>(4, spare);
}

HashPool::HashPool(size_t threads, size_t maxQueued) : maxQueued_(maxQueued ? maxQueued : 1)
{
    const size_t n = threads ? threads : DefaultThreads();
    threads_.reserve(n);
    for (size_t i = 0; i < n; ++i) threads_.emplace_back([this] { Loop(); });
}

HashPool::~HashPool() { Shutdown(); }

bool HashPool::Submit(Job job)
{
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (stop_ || queue_.size() >= maxQueued_) return false;
        queue_.push_back(std::move(job));
    }
    cv_.notify_one();
    return true;
}

size_t HashPool::Queued() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return queue_.size();
}

void HashPool::Shutdown()
{
    std::lock_guard<std::mutex> j(joinMu_);
    {
        std::lock_guard<std::mutex> lk(mu_);
        stop_ = true;
    }
    cv_.notify_all();
    for (auto& t : threads_)
        if (t.joinable()) t.join();
}

void HashPool::Loop()
{
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait(lk, [&] { return stop_ || !queue_.empty(); });
            if (queue_.empty()) return;  // stop requested and fully drained
            job = std::move(queue_.front());
            queue_.pop_front();
        }
        try { job(); } catch (...) {}  // a job reports its own failure; the pool thread never dies
    }
}

} // namespace mmo::persist
