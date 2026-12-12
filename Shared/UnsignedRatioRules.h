#pragma once

#include <cstdint>
#include <limits>

namespace UnsignedRatioRules {
enum class Status { Ok, ZeroDenominator, RatioAboveOne, ArithmeticOverflow };
struct Result {
    Status status = Status::ZeroDenominator;
    uint64_t quotient = 0;
    uint64_t remainder = 0; // Exact conceptual product remainder, always < denominator.
    explicit operator bool() const { return status == Status::Ok; }
};

// Exact floor(a*b/d) and (a*b)%d for 0<=a<=d, d>0. Every input may span
// uint64. The product need not fit uint64; the quotient does because a<=d.
// No floating arithmetic, __int128, compiler intrinsic or external library.
inline Result Scale(uint64_t a,uint64_t d,uint64_t b)
{
    const auto refused = [](Status status) { Result result; result.status = status; return result; };
    if (!d) return refused(Status::ZeroDenominator);
    if (a > d) return refused(Status::RatioAboveOne);
    constexpr uint64_t maximum = (std::numeric_limits<uint64_t>::max)();
    uint64_t quotient = 0,remainder = 0;
    for (unsigned bit = 64; bit > 0; --bit) {
        // Consume one bit of b: double the already-divided prefix, then
        // optionally add a. Compare against complements before adding so even
        // a denominator near UINT64_MAX cannot overflow a doubled remainder.
        if (quotient > maximum / 2) return refused(Status::ArithmeticOverflow);
        quotient *= 2;
        if (remainder >= d - remainder) {
            remainder -= d - remainder;
            if (quotient == maximum) return refused(Status::ArithmeticOverflow);
            ++quotient;
        } else remainder += remainder;
        if ((b >> (bit - 1)) & uint64_t(1)) {
            if (remainder >= d - a) {
                remainder -= d - a;
                if (quotient == maximum) return refused(Status::ArithmeticOverflow);
                ++quotient;
            } else remainder += a;
        }
    }
    return {Status::Ok,quotient,remainder};
}
} // namespace UnsignedRatioRules
