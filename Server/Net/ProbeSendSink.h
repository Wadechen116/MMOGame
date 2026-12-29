#pragma once
// Synchronous enqueue-success detection for S2C 1060 ServerProbePing frames.
// The RTT probe may only be armed when the frame was synchronously published to the
// session outbox. Accepted transports, in order of preference:
//  1. bool TryQueueSend(std::vector<char>&&)  -- explicit result;
//  2. void QueueSend(std::vector<char>&&)     -- existing contract: an accepted non-empty
//     buffer is moved out (empty afterwards); a refused one is left unchanged.
// A transport with only a void copying send gives no success signal: always refused.
#include <utility>
#include <vector>

namespace ProbeSendSink {
namespace detail {
template <typename S>
auto TryQueue(S& s, std::vector<char>& bytes, int) -> decltype(bool(s.TryQueueSend(std::move(bytes))))
{
    return s.TryQueueSend(std::move(bytes));
}
template <typename S>
auto TryQueue(S& s, std::vector<char>& bytes, long) -> decltype(s.QueueSend(std::move(bytes)), bool())
{
    if (bytes.empty()) return false;
    s.QueueSend(std::move(bytes));
#ifndef PROBE_SINK_MUTANT_IGNORE_MOVED_RESULT
    return bytes.empty();
#else
    return true;
#endif
}
template <typename S>
bool TryQueue(S& s, std::vector<char>& bytes, ...)
{
#ifndef PROBE_SINK_MUTANT_VOID_IS_SUCCESS
    (void)s; (void)bytes;
    return false;
#else
    s.QueueSend(bytes.data(), bytes.size());
    return true;
#endif
}
} // namespace detail

// True only when `bytes` (a complete non-empty frame) was synchronously enqueued.
template <typename S>
bool TryQueueOwned(S& s, std::vector<char>& bytes) { return detail::TryQueue(s, bytes, 0); }
} // namespace ProbeSendSink
