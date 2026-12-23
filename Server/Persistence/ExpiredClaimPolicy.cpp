// R-28 option (b): pure eligibility evaluation for --invalidate-expired-claims. See ExpiredClaimPolicy.h.
// MMO_R28_MUTANT (tests only, default 0) deletes one guard so the r28 suites can prove each guard is load-bearing:
//   1 ticket TTL, 2 finalize_by, 3 global live lease, 4 live issued ticket, 5 fence match, 6 claim metadata,
//   7 missing lease row tolerated, 8 matching claim lease liveness, 10 ticket-id line keeps only the count.
#include "ExpiredClaimPolicy.h"

#include <algorithm>

#ifndef MMO_R28_MUTANT
#define MMO_R28_MUTANT 0
#endif

namespace mmo::persist::claims {

const char* ToString(Verdict v)
{
    switch (v) {
    case Verdict::Clean: return "Clean";
    case Verdict::Eligible: return "Eligible";
    case Verdict::Blocked: return "Blocked";
    case Verdict::Integrity: return "Integrity";
    }
    return "?";
}

Plan Evaluate(const Input& in)
{
    Plan p;
    if (in.nowDbMs <= 0) {
        p.integrity.push_back("DB clock reading is not positive (" + std::to_string(in.nowDbMs) + ")");
        p.verdict = Verdict::Integrity;
        return p;
    }
#if MMO_R28_MUTANT != 3
    if (in.liveLeases != 0) p.blockers.push_back(std::to_string(in.liveLeases) + " live character lease(s) in the database");
#endif
#if MMO_R28_MUTANT != 4
    if (in.liveIssued != 0) p.blockers.push_back(std::to_string(in.liveIssued) + " live issued transfer ticket(s)");
#endif
    const int64_t now = in.nowDbMs;
    for (std::size_t i = 0; i < in.claimed.size(); ++i) {
        const ClaimedTicket& t = in.claimed[i];
        const std::string who = "ticket " + t.transferIdHex + " (character " + std::to_string(t.characterId) + ")";
        bool bad = false, blocked = false;
#if MMO_R28_MUTANT != 6
        if (!t.attemptOk || t.claimEpoch < 1 || t.claimedDbMs <= 0 || t.finalizeByDbMs <= 0 ||
            t.finalizeByDbMs < t.claimedDbMs || t.expiresDbMs <= 0) {
            p.integrity.push_back(who + ": illegal claim metadata (attempt/epoch/claimed/finalize_by/expires)");
            bad = true;
        }
#endif
#if MMO_R28_MUTANT != 7
        if (!t.leaseExists) {
            p.integrity.push_back(who + ": no lease row for the claimed character (fence cannot be matched)");
            bad = true;
        } else
#endif
#if MMO_R28_MUTANT != 5
        if (t.leaseExists && (t.leaseNode != t.claimNode || t.leaseBoot != t.claimBoot || t.leaseEpoch != t.claimEpoch)) {
            p.integrity.push_back(who + ": lease fence (" + std::to_string(t.leaseNode) + "/" + std::to_string(t.leaseBoot) + "/" +
                                  std::to_string(t.leaseEpoch) + ") differs from the claim fence (" + std::to_string(t.claimNode) +
                                  "/" + std::to_string(t.claimBoot) + "/" + std::to_string(t.claimEpoch) + ")");
            bad = true;
        }
#else
        {}
#endif
        if (bad) continue;
#if MMO_R28_MUTANT != 1
        if (t.expiresDbMs > now) { p.blockers.push_back(who + ": original ticket TTL not passed"); blocked = true; }
#endif
#if MMO_R28_MUTANT != 2
        if (t.finalizeByDbMs > now) { p.blockers.push_back(who + ": finalize_by not passed"); blocked = true; }
#endif
#if MMO_R28_MUTANT != 8
        if (t.leaseExists && t.leaseExpiresDbMs > now) { p.blockers.push_back(who + ": its claim lease is still live"); blocked = true; }
#endif
        if (!blocked) p.eligible.push_back(i);
    }
    if (!p.integrity.empty()) p.verdict = Verdict::Integrity;
    else if (!p.blockers.empty()) p.verdict = Verdict::Blocked;
    else if (in.claimed.empty()) p.verdict = Verdict::Clean;
    else p.verdict = Verdict::Eligible;
    if (p.verdict != Verdict::Eligible) p.eligible.clear();  // never a partial set
    return p;
}

std::string Plan::Summary(const Input& in) const
{
    std::string s = "claimed=" + std::to_string(in.claimed.size()) + " eligible=" + std::to_string(eligible.size()) +
                    " blockers=" + std::to_string(blockers.size()) + " integrity=" + std::to_string(integrity.size()) +
                    " verdict=" + ToString(verdict) + " db_now_ms=" + std::to_string(in.nowDbMs);
    for (std::size_t i : eligible) s += "\n    eligible: ticket " + in.claimed[i].transferIdHex + " (character " +
                                        std::to_string(in.claimed[i].characterId) + ")";
    for (const auto& b : blockers) s += "\n    blocker: " + b;
    for (const auto& b : integrity) s += "\n    integrity: " + b;
    return s;
}

std::vector<std::string> ClaimedIds(const Input& in)
{
    std::vector<std::string> ids;
    for (const auto& t : in.claimed) ids.push_back(t.transferIdHex);
    return ids;
}

std::string TicketIdLine(const char* label, std::vector<std::string> ids)
{
    std::sort(ids.begin(), ids.end());
    std::string s = std::string("  expired-claim ticket ids ") + label + ": " + std::to_string(ids.size()) + " [";
#if MMO_R28_MUTANT != 10  // mutant 10: the ids are dropped, only the count survives
    for (std::size_t i = 0; i < ids.size(); ++i) s += (i ? "," : "") + ids[i];
#endif
    return s + "]\n";
}

}  // namespace mmo::persist::claims
