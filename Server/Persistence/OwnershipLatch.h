#pragma once
// v15 phase 3 C3c: the process-wide ownership-loss latch.
//
// Every place that sets a backend's STICKY OwnershipLost flag also trips this latch:
//   - SQLite: detail::CapGuardCheck (CappedOpen.cpp) when the per-transaction cap guard refuses;
//   - PostgreSQL: pg::Conn::MarkOwnershipLost (PgConn.h) and pg::Conn::Poison (PgConn.cpp).
// Every surface (persist::Error::OwnershipLost, WErr::OwnershipLost, StoreStatus::OwnershipLost, a Registry/Social
// RetryLater with the sticky flag set) therefore converges on ONE observable bit that no caller can lose by mapping
// it to Io.
//
// Nothing reads it yet: C4 wires the fail-stop (GameServer tick check, DAL Begin short-circuit, exit 8).
// Monotonic: once tripped it stays tripped for the life of the process (ResetForTests excepted).
// Thread-safe and lock-free; Tripped() is a relaxed load (hot-path cheap).

#include <atomic>

namespace mmo::persist::ownership {

namespace detail {
inline std::atomic<bool> g_tripped{ false };
inline std::atomic<const char*> g_reason{ nullptr };  // first trip site; static string literals only
}  // namespace detail

// where: a string literal naming the trip site (kept by pointer, never copied or freed).
inline void Trip(const char* where) noexcept
{
    const char* expected = nullptr;
    detail::g_reason.compare_exchange_strong(expected, where, std::memory_order_acq_rel);  // first site wins
    detail::g_tripped.store(true, std::memory_order_release);
}

inline bool Tripped() noexcept { return detail::g_tripped.load(std::memory_order_relaxed); }

// The first trip site, or nullptr when not tripped.
inline const char* Reason() noexcept { return detail::g_reason.load(std::memory_order_acquire); }

// Tests only: clear the latch between cases in one process.
inline void ResetForTests() noexcept
{
    detail::g_tripped.store(false, std::memory_order_release);
    detail::g_reason.store(nullptr, std::memory_order_release);
}

}  // namespace mmo::persist::ownership
