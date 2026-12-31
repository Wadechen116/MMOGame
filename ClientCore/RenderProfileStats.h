#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace mmo::client {
struct RenderTimingSummary {
    std::size_t count = 0;
    uint64_t totalNs = 0,minNs = 0,p50Ns = 0,p95Ns = 0,p99Ns = 0,maxNs = 0;
};

// Explicit-render timings only. Warmup and coverage work stay outside this
// collector. Refused samples never alter its count, sum, or accepted values.
class RenderProfileSamples {
public:
    static constexpr std::size_t Capacity = 512;
    bool Add(uint64_t durationNs)
    {
        if (count_ == Capacity || durationNs > std::numeric_limits<uint64_t>::max()-total_) return false;
        values_[count_++] = durationNs; total_ += durationNs; return true;
    }
    std::size_t Count() const { return count_; }
    uint64_t Value(std::size_t index) const { return index < count_ ? values_[index] : 0; }
    RenderTimingSummary Summary() const
    {
        RenderTimingSummary out{};
        if (!count_) return out;
        auto sorted = values_;
        std::sort(sorted.begin(),sorted.begin()+count_);
        const auto rank = [&](std::size_t percent) { return sorted[(count_*percent+99)/100-1]; };
        out.count = count_; out.totalNs = total_; out.minNs = sorted[0]; out.maxNs = sorted[count_-1];
        out.p50Ns = rank(50); out.p95Ns = rank(95); out.p99Ns = rank(99);
        return out;
    }
private:
    std::array<uint64_t,Capacity> values_{};
    std::size_t count_ = 0;
    uint64_t total_ = 0;
};
} // namespace mmo::client
