#include "PartyVitalsCore.h"

#include <algorithm>

namespace mmo::core::partyvitals {

namespace {
bool PassDelta(uint32_t a, uint32_t b, uint32_t max, uint32_t permille)
{
    if (a == b) return false;
    if (max == 0) return true;
    const uint64_t d = a > b ? uint64_t(a) - b : uint64_t(b) - a;
    return d * 1000u >= uint64_t(permille) * max;
}
Vitals Norm(Vitals v)
{
    if (!v.shieldAvailable) { v.shield = 0; v.shieldMax = 0; }
    return v;
}
}  // namespace

bool PartyVitalsCore::Significant(const Vitals& s, const Vitals& c, uint32_t permille)
{
    if (s.hpMax != c.hpMax || (s.hp == 0) != (c.hp == 0) || s.shieldAvailable != c.shieldAvailable) return true;
    if (PassDelta(s.hp, c.hp, c.hpMax, permille)) return true;
    if (!s.shieldAvailable || !c.shieldAvailable) return false;
    if (s.shieldMax != c.shieldMax || (s.shield == 0) != (c.shield == 0)) return true;
    return PassDelta(s.shield, c.shield, c.shieldMax, permille);
}

const PartyVitalsCore::Member* PartyVitalsCore::Find(CharId id) const
{
    auto it = members_.find(id);
    return it == members_.end() ? nullptr : &it->second;
}

void PartyVitalsCore::OnJoined(CharId id, PartyId party, Vitals v, int64_t nowMs)
{
    (void)nowMs;
    if (id <= 0 || party == 0) return;
    OnLeft(id);
    Member m;
    m.party = party;
    m.cur = Norm(v);
    members_.emplace(id, m);
    byParty_.emplace(party, id);
    pendingSync_.emplace(party, id);
}

void PartyVitalsCore::OnLeft(CharId id)
{
    auto it = members_.find(id);
    if (it == members_.end()) return;
    byParty_.erase({ it->second.party, id });
    pendingSync_.erase({ it->second.party, id });
    members_.erase(it);
}

void PartyVitalsCore::Observe(CharId id, Vitals v, int64_t nowMs)
{
    (void)nowMs;
    auto it = members_.find(id);
    if (it != members_.end()) it->second.cur = Norm(v);
}

std::vector<Update> PartyVitalsCore::Collect(int64_t nowMs)
{
    if (nowMs < clockMs_) nowMs = clockMs_;  // clock stepped back: never shrink time
    clockMs_ = nowMs;
    std::vector<Update> out;
    for (auto& [pid, id] : byParty_) {
        Member& m = members_.at(id);
        bool due = false;
        if (!m.everSent) {
            due = true;
        } else if (m.cur != m.sent) {
            const int64_t since = nowMs - m.lastPushMs;
            due = since >= cfg_.minIntervalMs &&
                  (since >= cfg_.maxIntervalMs || Significant(m.sent, m.cur, cfg_.hpDeltaPermille));
        }
        if (due) {
            out.push_back({ pid, id, 0, Kind::Broadcast, m.cur });
            m.sent = m.cur;
            m.everSent = true;
            m.lastPushMs = nowMs;
        }
    }
    for (auto& [pid, rcpt] : pendingSync_) {
        for (auto it = byParty_.lower_bound({ pid, INT64_MIN }); it != byParty_.end() && it->first == pid; ++it)
            if (it->second != rcpt) out.push_back({ pid, it->second, rcpt, Kind::FullSync, members_.at(it->second).cur });
    }
    pendingSync_.clear();
    std::sort(out.begin(), out.end(), [](const Update& a, const Update& b) {
        if (a.party != b.party) return a.party < b.party;
        if (a.subject != b.subject) return a.subject < b.subject;
        return a.recipient < b.recipient;
    });
    return out;
}

}  // namespace mmo::core::partyvitals
