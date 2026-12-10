// PG part of the v15 DAL tests (included by pg_world_store_tests.cpp). Own schema <base>_pa15.
// Concurrency: two stores on two connections, lock_timeout 5 s, a barrier inside the first transaction (the pre-final
// check hook, i.e. after every lock of the first op is held) while the second op runs into those locks. Pass = both
// ops return a non-Io status (a deadlock 40P01 or lock timeout surfaces as Io), and the stored state keeps I-LEAD.
#include "party_authority_v15_cases.h"

#include <atomic>
#include <thread>

namespace pa15pg {
using namespace pa15;

struct Conc {
    int iterations = 0, ioA = 0, ioB = 0, invariantFails = 0;
};

inline bool ILeadAll(IPartyAuthorityV15& s)
{
    State st;
    if (!s.SnapshotV15ForTest(st)) return false;
    for (auto& kv : st.parties) {
        if (kv.second.party.members.empty()) return false;
        if (kv.second.pendingElection) continue;
        auto p = st.presence.find(kv.second.party.members.front().id);
        if (p == st.presence.end() || p->second.state != PresenceState::Online) return false;
    }
    for (auto& kv : st.presence)
        if (kv.second.state == PresenceState::Offline && kv.second.offlineSinceDbMs <= 0) return false;
    return true;
}

// Runs `first` on store A; while A is inside its transaction (all locks held), runs `second` on store B.
template <class F1, class F2>
void Race(mmo::store::detail::PartyAuthorityStoreBase& A, F1&& first, F2&& second, Conc& c)
{
    std::atomic<bool> inA{ false }, bDone{ false };
    A.SetPreFinalCheckHookForTests([&] {
        inA = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(30));  // B now blocks on A's row locks (or runs free)
    });
    bool okB = true;
    std::thread tb([&] {
        while (!inA) std::this_thread::yield();
        okB = second();
        bDone = true;
    });
    const bool okA = first();
    if (!inA) inA = true;  // A never reached its final check (refused early): release B
    tb.join();
    A.SetPreFinalCheckHookForTests({});
    ++c.iterations;
    if (!okA) ++c.ioA;
    if (!okB) ++c.ioB;
}
}  // namespace pa15pg
