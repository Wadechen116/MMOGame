#include "RenderProfileStats.h"
#include <algorithm>
#include <cmath>
#include <iostream>
#include <limits>
#include <vector>

using mmo::client::RenderProfileSamples;
namespace {
unsigned checks = 0,failures = 0;
void Check(bool condition,const char* label)
{ ++checks; if (!condition) { ++failures; std::cerr << label << '\n'; } }
}
int main()
{
    RenderProfileSamples empty;
    const auto zero = empty.Summary();
    Check(zero.count == 0 && zero.totalNs == 0 && zero.p50Ns == 0 && zero.p99Ns == 0,"empty collector has no invented samples");
    Check(empty.Value(0) == 0,"out-of-range sample inspection is bounded");
    for (unsigned size = 1; size <= RenderProfileSamples::Capacity; ++size) {
        RenderProfileSamples sample;
        std::vector<uint64_t> oracle;
        uint64_t sum = 0;
        for (unsigned i = 0; i < size; ++i) {
            // Deliberately unsorted with zero, ties and long-tail durations.
            const uint64_t duration = i%31 == 0 ? uint64_t(i)*1000000 : ((i*7919u+size*17u)%101u);
            Check(sample.Add(duration),"bounded sample accepted"); oracle.push_back(duration);sum += duration;
        }
        const auto result = sample.Summary();
        std::sort(oracle.begin(),oracle.end());
        const auto rank = [&](unsigned percent) {
            return oracle[std::size_t(std::ceil(static_cast<long double>(size)*percent/100.0L))-1];
        };
        Check(result.count == size && sample.Count() == size,"warmup-free sample accounting");
        Check(result.totalNs == sum,"exact duration sum");
        Check(result.minNs == oracle.front() && result.maxNs == oracle.back(),"min/max order statistics");
        Check(result.p50Ns == rank(50),"nearest-rank p50 oracle");
        Check(result.p95Ns == rank(95),"nearest-rank p95 oracle");
        Check(result.p99Ns == rank(99),"nearest-rank p99 oracle");
        Check(result.minNs <= result.p50Ns && result.p50Ns <= result.p95Ns &&
              result.p95Ns <= result.p99Ns && result.p99Ns <= result.maxNs,"ordered quantiles");
        const auto again = sample.Summary();
        Check(again.totalNs == sum && again.p99Ns == result.p99Ns,"summary does not consume/reorder accepted data");
        Check(sample.Value(0) == 0,"original first value is retained outside sorted copy");
        if (size == RenderProfileSamples::Capacity) {
            Check(!sample.Add(1),"sample cap refuses extra render");
            const auto after = sample.Summary();
            Check(after.count == result.count && after.totalNs == sum && after.p99Ns == result.p99Ns,"cap refusal is atomic");
        }
    }
    RenderProfileSamples overflow;
    const auto max = std::numeric_limits<uint64_t>::max();
    Check(overflow.Add(max),"exact maximal total accepted");
    Check(!overflow.Add(1),"sum overflow refused");
    Check(overflow.Count() == 1 && overflow.Summary().totalNs == max,"sum overflow refusal is atomic");
    Check(overflow.Add(0),"zero-duration sample is valid even at maximal sum");
    const auto two = overflow.Summary();
    Check(two.count == 2 && two.minNs == 0 && two.p50Ns == 0 && two.p95Ns == max && two.p99Ns == max,"two-sample nearest rank boundary");
    std::cout << checks << " checks, " << failures << " failures\n";
    return failures ? 1 : 0;
}
