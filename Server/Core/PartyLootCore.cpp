#include "PartyLootCore.h"

#include <limits>
#include <random>
#include <set>

namespace mmo::core::partyloot {

namespace {
uint64_t SatAdd(uint64_t a, uint64_t b)
{
    return a > std::numeric_limits<uint64_t>::max() - b ? std::numeric_limits<uint64_t>::max() : a + b;
}
uint64_t Mix(uint64_t x)  // SplitMix64 finalizer
{
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}
}  // namespace

PartyLootCore::PartyLootCore(Config cfg) : cfg_(cfg)
{
    if (cfg_.publicAfterMs < cfg_.ownerWindowMs) cfg_.publicAfterMs = cfg_.ownerWindowMs;
}

Result PartyLootCore::SetMode(PartyId party, CharId actor, CharId leaderId, Mode mode)
{
    if (party == 0 || actor <= 0 || leaderId <= 0) return Result::InvalidId;
    if (actor != leaderId) return Result::NotLeader;
    auto it = states_.find(party);
    if (it == states_.end()) {
        if (states_.size() >= cfg_.maxParties) return Result::CapReached;
        it = states_.emplace(party, PartyState{}).first;
    }
    it->second.mode = mode;
    return Result::Ok;
}

Mode PartyLootCore::ModeOf(PartyId party) const
{
    auto it = states_.find(party);
    return it == states_.end() ? Mode::Basic : it->second.mode;
}

void PartyLootCore::OnPartyDeleted(PartyId party) { states_.erase(party); }

std::vector<CharId> PartyLootCore::Sanitize(const std::vector<CharId>& eligible, CharId killer)
{
    std::vector<CharId> out;
    std::set<CharId> seen;
    for (CharId c : eligible)
        if (c > 0 && seen.insert(c).second) out.push_back(c);
    if (out.empty()) out.push_back(killer);
    return out;
}

Assignment PartyLootCore::AssignDrop(PartyId party, uint64_t dropId, CharId killer,
                                     const std::vector<CharId>& eligibleInOrder, uint64_t nowMs)
{
    Assignment a;
    a.party = party;
    a.owner = killer;
    a.ownerUntilMs = SatAdd(nowMs, cfg_.ownerWindowMs);
    a.partyUntilMs = SatAdd(nowMs, cfg_.publicAfterMs);
    auto it = party ? states_.find(party) : states_.end();
    if (it == states_.end() || it->second.mode == Mode::Basic) return a;
    const std::vector<CharId> el = Sanitize(eligibleInOrder, killer);
    if (it->second.mode == Mode::Sequential) {
        const CharId cur = it->second.cursor;
        CharId best = 0, lowest = 0;
        for (CharId c : el) {
            if (lowest == 0 || c < lowest) lowest = c;
            if (c > cur && (best == 0 || c < best)) best = c;
        }
        a.owner = best ? best : lowest;
        it->second.cursor = a.owner;
    } else {
        std::mt19937_64 rng(Mix(cfg_.seed ^ Mix(uint64_t(party) ^ Mix(dropId))));
        a.owner = el[static_cast<std::size_t>(rng() % el.size())];
    }
    return a;
}

bool PartyLootCore::CanPickUp(const Assignment& a, CharId picker, PartyId pickerParty, uint64_t nowMs)
{
    if (picker <= 0) return false;
    if (picker == a.owner || nowMs >= a.partyUntilMs) return true;
    return nowMs >= a.ownerUntilMs && a.party != 0 && pickerParty == a.party;
}

std::vector<std::pair<CharId, uint64_t>> PartyLootCore::SplitMoney(uint64_t amount, CharId killer,
                                                                   const std::vector<CharId>& eligibleInOrder)
{
    const std::vector<CharId> el = Sanitize(eligibleInOrder, killer);
    const uint64_t n = el.size(), share = amount / n, rem = amount % n;
    std::vector<std::pair<CharId, uint64_t>> out;
    out.reserve(el.size());
    for (uint64_t i = 0; i < n; ++i) out.emplace_back(el[i], share + (i < rem ? 1 : 0));
    return out;
}

}  // namespace mmo::core::partyloot
