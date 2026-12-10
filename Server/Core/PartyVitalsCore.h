// PartyVitalsCore: decides when to push a party member's HP/Shield to the rest of its party, so the party panel shows
// every member's bars whatever the AOI distance (classic Dekaron party panel). Pure and deterministic: no I/O, no
// clock, no globals, no throw. The caller passes `now` (ms) to every call that cares about time.
//
// Rules (per subject = party member; "sent" = the value last broadcast to its party)
//   State       Kept ONLY for characters in a party: OnJoined creates it, OnLeft frees it (and every pending full
//               sync to or about it). Observe for a character not in a party is ignored.
//   First push  A newly joined member has never been sent: its value is broadcast at the next Collect.
//   Full sync   OnJoined(X) queues a full sync for recipient X: at the next Collect, every OTHER member of X's party
//               is sent to X alone (Kind::FullSync, current value). A full sync does not change "sent" or the timer.
//   Clock       Collect's nowMs is made monotonic internally (max of all values seen), so a clock that steps back
//               can never make `now - lastPush` negative or bypass the min interval.
//   Broadcast   Otherwise a subject is broadcast at Collect(now) iff cur != sent AND now - lastPush >= minIntervalMs
//               AND one of:
//                 urgent     hp went to 0 or from 0 (death / revive), hpMax changed, shieldAvailable changed, or
//                            (both values have a shield) shield went to/from 0 or shieldMax changed;
//                 threshold  |hp - sent.hp| * 1000 >= hpDeltaPermille * hpMax, or the same for shield/shieldMax
//                            when both values have a shield (a max of 0 makes any change pass);
//                 keepalive  now - lastPush >= maxIntervalMs (only because cur != sent: nothing changed -> nothing).
//   Rate bound  Within one membership, a subject is broadcast at most once per minIntervalMs. FullSync items to a
//               new joiner are the only exception.
//   Order       Collect output is sorted by (party, subject, recipient); a broadcast has recipient 0, so it comes
//               before full syncs about the same subject.
//   Shield      Optional (see Vitals): an unavailable shield never triggers a push and is never reported.
//   Rejoin      OnJoined for a character already in a party = OnLeft + OnJoined (fresh state).
#pragma once

#include <climits>
#include <cstdint>
#include <map>
#include <set>
#include <utility>
#include <vector>

namespace mmo::core::partyvitals {

using CharId = int64_t;
using PartyId = uint32_t;

struct Vitals {
    uint32_t hp = 0;
    uint32_t hpMax = 0;
    // No authoritative Shield resource exists yet: shield is optional. When !shieldAvailable the core zeroes shield and
    // shieldMax on input, ignores them for change detection, and every Update carries shieldAvailable = false (never
    // a fake 0, never MP in its place).
    bool shieldAvailable = false;
    uint32_t shield = 0;
    uint32_t shieldMax = 0;
    bool operator==(const Vitals& o) const
    {
        return hp == o.hp && hpMax == o.hpMax && shieldAvailable == o.shieldAvailable && shield == o.shield && shieldMax == o.shieldMax;
    }
    bool operator!=(const Vitals& o) const { return !(*this == o); }
};

struct Config {
    int64_t minIntervalMs = 250;
    int64_t maxIntervalMs = 2000;
    uint32_t hpDeltaPermille = 10;
};

enum class Kind : uint8_t { Broadcast, FullSync };

struct Update {
    PartyId party = 0;
    CharId subject = 0;
    CharId recipient = 0;  // 0 = every member of `party` (Broadcast); else the single joiner (FullSync)
    Kind kind = Kind::Broadcast;
    Vitals vitals;
};

class PartyVitalsCore {
public:
    struct Member {
        PartyId party = 0;
        Vitals cur;
        Vitals sent;
        bool everSent = false;
        int64_t lastPushMs = 0;
    };

    // Config is sanitized: minIntervalMs >= 1, maxIntervalMs >= minIntervalMs, hpDeltaPermille in 1..1000.
    explicit PartyVitalsCore(Config cfg = {}) : cfg_(Sanitize(cfg)) {}
    static Config Sanitize(Config c)
    {
        if (c.minIntervalMs < 1) c.minIntervalMs = 1;
        if (c.maxIntervalMs < c.minIntervalMs) c.maxIntervalMs = c.minIntervalMs;
        if (c.hpDeltaPermille < 1) c.hpDeltaPermille = 1;
        if (c.hpDeltaPermille > 1000) c.hpDeltaPermille = 1000;
        return c;
    }

    // Joins `id` to `party` with its current vitals; queues a full sync for `id`. id <= 0 or party == 0: ignored.
    void OnJoined(CharId id, PartyId party, Vitals v, int64_t nowMs);
    void OnLeft(CharId id);
    void Observe(CharId id, Vitals v, int64_t nowMs);
    std::vector<Update> Collect(int64_t nowMs);

    // Inspection (tests / metrics).
    std::size_t TrackedCount() const { return members_.size(); }
    std::size_t PendingSyncCount() const { return pendingSync_.size(); }
    const Member* Find(CharId id) const;
    const Config& Cfg() const { return cfg_; }

    // Exposed for the reference model: true iff the change sent -> cur passes the urgent/threshold rule.
    static bool Significant(const Vitals& sent, const Vitals& cur, uint32_t permille);

private:
    Config cfg_;
    int64_t clockMs_ = INT64_MIN;  // monotonic guard: a backward `now` is clamped to the latest seen
    std::map<CharId, Member> members_;
    std::set<std::pair<PartyId, CharId>> byParty_;      // (party, member)
    std::set<std::pair<PartyId, CharId>> pendingSync_;  // (party, recipient)
};

}  // namespace mmo::core::partyvitals
