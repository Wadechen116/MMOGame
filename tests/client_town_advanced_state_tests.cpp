#include "TownAdvancedState.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <limits>

namespace {
using State = mmo::client::TownAdvancedState;
using Update = State::Update;
namespace w = TownAdvancedWire;
namespace ce = CompanionEffects;
int checks = 0, failures = 0;
void Check(bool condition, const char* label)
{
    ++checks;
    if (!condition) { ++failures; std::printf("FAIL %s\n", label); }
}
ce::OwnedCompanion Pet(std::uint64_t uid = 700, std::uint32_t id = 900)
{ return {uid, id, ce::CompanionKind::Pet, ce::Tenure::Permanent, 0}; }
w::PetRoster Roster(std::uint64_t revision = 2)
{ return {revision, 1000, 0, {Pet()}}; }
TownServicesWire::Wallet Wallet(std::uint64_t revision = 2)
{ return {revision, {900, 5}}; }
w::PetBuy Buy(std::uint64_t requestId = 10)
{ return {requestId, 1012, 81, 900, ce::Tenure::Permanent, TownItemRules::Currency::Gold}; }
w::PetResult BuyResult(std::uint64_t requestId = 10)
{ return {requestId, w::PetOperation::Buy, w::PetCode::Ok, 1012, 81, 900, 700, 2, 2, {900, 5}}; }
State Baseline()
{
    State state; state.Reset(true);
    Check(state.Apply(w::PetRoster{1, 900, 0, {}}) == Update::Accepted, "baseline empty full roster");
    Check(state.Apply(TownServicesWire::Wallet{1, {1000, 5}}) == Update::Accepted, "baseline wallet");
    return state;
}
void TestDisabledAndRetirement()
{
    State state;
    Check(!state.Enabled() && !state.Pending() && !state.HasRoster() && !state.HasWallet(), "default disabled unknown authority");
    Check(!state.Begin(Buy()) && state.Apply(Roster()) == Update::Rejected &&
          state.Apply(Wallet()) == Update::Rejected && state.Apply(BuyResult()) == Update::Rejected,
          "disabled state rejects all operations and authority");
    state = Baseline();
    Check(state.Begin(Buy()), "begin enabled buy");
    Check(state.Pending() && state.PendingKind() == State::Kind::Buy && state.PendingRequestId() == 10,
          "single pending request identity exposed");
    Check(!state.Begin(w::GoddessRestore{11, 1011, 82}), "single bounded in-flight operation");
    Check(state.RetirePending() && !state.RetirePending(), "retire pending idempotent");
    Check(state.HasRoster() && state.HasWallet() && state.Wallet().balance.gold == 1000, "retirement preserves authority");
    Check(!state.Begin(Buy(10)) && !state.Begin(Buy(9)), "retired and earlier ids cannot reuse");
    Check(state.Apply(BuyResult()) == Update::Rejected, "late result after retirement ignored");
    Check(state.Begin(Buy(11)), "new monotonic request permitted");
    state.Reset(true);
    Check(!state.Pending() && !state.HasRoster() && !state.HasWallet() && !state.LastPetResult(), "episode reset clears all authority");
    Check(state.Apply(BuyResult(11)) == Update::Rejected, "late prior episode result ignored");
    state.Reset();
    Check(!state.Enabled(), "default reset disables");
}
void TestAllArrivalOrders()
{
    std::array<int, 3> order{0, 1, 2};
    do {
        auto state = Baseline();
        Check(state.Begin(Buy()), "buy begins for order permutation");
        for (std::size_t i = 0; i < order.size(); ++i) {
            const auto update = order[i] == 0 ? state.Apply(BuyResult()) :
                order[i] == 1 ? state.Apply(Roster()) : state.Apply(Wallet());
            Check(i == 2 ? update == Update::Completed : update == Update::Accepted || update == Update::Pending,
                  "complete only after result plus both exact full authorities");
            Check(state.CompletionSerial() == (i == 2 ? 1u : 0u), "completion serial changes exactly once");
            Check(state.Pending() == (i != 2), "pending retained until all confirmations");
        }
        Check(state.LastCompletion() == Update::Completed && state.LastPetResult() &&
              !state.BufferedPetResult() && state.LastPetResult()->instanceUid == 700,
              "completed result retained with real authoritative UID");
        Check(state.Roster().pets.size() == 1 && state.Wallet().balance.gold == 900, "authorities preserved after completion");
        Check(state.Apply(BuyResult()) == Update::Unchanged && state.CompletionSerial() == 1,
              "duplicate result cannot complete or charge twice");
        Check(!state.Begin(Buy()), "completed request id cannot reuse");
        auto conflict = BuyResult(); conflict.balance.gold = 800;
        Check(state.Apply(conflict) == Update::Rejected && state.Wallet().balance.gold == 900,
              "divergent completed duplicate rejected");
    } while (std::next_permutation(order.begin(), order.end()));
}
void TestCorrelationAndRefusals()
{
    auto state = Baseline(); Check(state.Begin(Buy()), "begin correlation case");
    auto result = BuyResult();
    for (unsigned field = 0; field < 5; ++field) {
        auto bad = result;
        if (field == 0) ++bad.requestId;
        if (field == 1) ++bad.npcId;
        if (field == 2) ++bad.contextId;
        if (field == 3) ++bad.catalogId;
        if (field == 4) { bad.operation = w::PetOperation::Summon; bad.npcId = 0;
            bad.contextId = 0; bad.catalogId = 0; bad.walletRevision = 0; bad.balance = {}; }
        Check(w::Valid(bad), "misrouted fixture is valid wire syntax");
        Check(state.Apply(bad) == Update::Rejected && state.PendingRequestId() == 10 &&
              !state.BufferedPetResult() && state.Wallet().balance.gold == 1000, "misrouting never mutates authority or pending result");
    }
    for (unsigned code = 1; code <= 20; ++code) {
        auto refused = Baseline(); Check(refused.Begin(Buy()), "begin refusal case");
        auto refusal = BuyResult(); refusal.code = static_cast<w::PetCode>(code);
        refusal.instanceUid = refusal.rosterRevision = refusal.walletRevision = 0; refusal.balance = {};
        Check(w::Valid(refusal), "canonical zero refusal fixture valid");
        Check(refused.Apply(refusal) == Update::Refused && !refused.Pending() &&
              refused.LastCompletion() == Update::Refused, "all known refusal codes retire request");
        Check(refused.Wallet().revision == 1 && refused.Wallet().balance.gold == 1000 &&
              refused.Roster().revision == 1 && refused.Roster().pets.empty(), "refusal zero fields do not overwrite known authority");
        Check(!refused.Begin(Buy(10)), "refused id cannot reuse");
    }
    auto old = result; old.rosterRevision = 1;
    Check(state.Apply(old) == Update::Rejected && !state.BufferedPetResult(), "pre-operation roster revision cannot acknowledge buy");
    old = result; old.walletRevision = 1;
    Check(state.Apply(old) == Update::Rejected && !state.BufferedPetResult(), "pre-operation wallet revision cannot acknowledge charge");
}
void TestRevisionDiscipline()
{
    auto state = Baseline(); Check(state.Apply(Roster()) == Update::Accepted, "new roster accepted");
    Check(state.Apply(Roster()) == Update::Unchanged, "identical full roster duplicate");
    auto changed = Roster(); changed.pets[0].catalogId++;
    Check(state.Apply(changed) == Update::Rejected && state.Roster().pets[0].catalogId == 900,
          "same revision divergent ownership rejected");
    changed = Roster(); changed.activeUid = 700;
    Check(state.Apply(changed) == Update::Rejected && state.Roster().activeUid == 0,
          "same revision divergent active UID rejected");
    changed = Roster(); changed.serverEpochMs++;
    Check(state.Apply(changed) == Update::Accepted && state.Roster().serverEpochMs == 1001,
          "same ownership revision may carry newer server observation time");
    Check(state.Apply(Roster()) == Update::Rejected && state.Roster().serverEpochMs == 1001,
          "server epoch cannot regress");
    changed = Roster(1); changed.serverEpochMs = 2000;
    Check(state.Apply(changed) == Update::Rejected && state.Roster().revision == 2, "roster revision cannot regress");
    Check(state.Apply(Wallet()) == Update::Accepted && state.Apply(Wallet()) == Update::Unchanged,
          "wallet monotonic then identical duplicate");
    auto changedWallet = Wallet(); changedWallet.balance.gold--;
    Check(state.Apply(changedWallet) == Update::Rejected && state.Wallet().balance.gold == 900,
          "same revision divergent wallet rejected");
    changedWallet = Wallet(1);
    Check(state.Apply(changedWallet) == Update::Rejected && state.Wallet().revision == 2, "wallet revision cannot regress");
    for (unsigned superseded = 0; superseded < 2; ++superseded) {
        for (unsigned before = 0; before < 2; ++before) {
            auto pending = Baseline(); Check(pending.Begin(Buy()), "begin superseded operation");
            if (!before) Check(pending.Apply(BuyResult()) == Update::Pending, "buffer result before superseding snapshot");
            const auto update = superseded == 0 ? pending.Apply(Roster(3)) : pending.Apply(Wallet(3));
            if (before) {
                Check(update == Update::Accepted, "newer authoritative snapshot accepted before result");
                Check(pending.Apply(BuyResult()) == Update::Stale, "later obsolete result retires stale operation");
            } else Check(update == Update::Stale, "newer snapshot retires buffered obsolete success");
            Check(!pending.Pending() && pending.LastCompletion() == Update::Stale && pending.CompletionSerial() == 1,
                  "obsolete result never claims completion or waits indefinitely");
            Check(pending.Wallet().balance.gold != 0, "obsolete operation never zeros wallet");
        }
    }
    State reordered; reordered.Reset(true);
    auto two = Roster(); two.pets.push_back(Pet(701, 901));
    Check(reordered.Apply(two) == Update::Accepted, "two pets fixture");
    std::reverse(two.pets.begin(), two.pets.end());
    Check(reordered.Apply(two) == Update::Unchanged, "roster order is not an ownership mutation");
}
void TestFullSnapshotEvidence()
{
    for (unsigned mismatch = 0; mismatch < 4; ++mismatch) {
        auto state = Baseline(); Check(state.Begin(Buy()), "begin false-evidence case");
        Check(state.Apply(BuyResult()) == Update::Pending, "success alone does not allocate pet");
        auto roster = Roster(); auto wallet = Wallet();
        if (mismatch == 0) roster.pets[0].instanceUid++;
        if (mismatch == 1) roster.pets[0].catalogId++;
        if (mismatch == 2) { roster.pets[0].tenure = ce::Tenure::SevenDays; roster.pets[0].expiresAtMs = 2000; }
        if (mismatch == 3) wallet.balance.gold--;
        Check(w::Valid(roster) && TownServicesWire::Valid(wallet), "false evidence still syntactically valid");
        state.Apply(roster); const auto update = state.Apply(wallet);
        Check(update == Update::Rejected && state.Pending() && state.CompletionSerial() == 0,
              "wrong full UID/catalog/tenure/balance never completes");
        Check(state.RetirePending() && state.HasRoster() && state.HasWallet(), "host timeout can retire inconsistent confirmation");
    }
}
void TestSummonDismissAndExpiry()
{
    State state; state.Reset(true); Check(state.Apply(Roster()) == Update::Accepted, "known owned pet");
    Check(!state.Begin(w::PetSummon{10, 1, 700}) && !state.Begin(w::PetSummon{10, 2, 999}),
          "summon requires exact current revision and known UID");
    Check(state.Begin(w::PetSummon{10, 2, 700}), "begin summon");
    w::PetResult summon{10, w::PetOperation::Summon, w::PetCode::Ok, 0, 0, 0, 700, 3, 0, {}};
    Check(state.Apply(summon) == Update::Pending && !state.HasWallet(), "summon success awaits roster without inventing wallet");
    auto active = Roster(3); active.activeUid = 700;
    Check(state.Apply(active) == Update::Completed && state.Roster().activeUid == 700,
          "summon completes on exact active UID full roster");
    Check(!state.Begin(w::PetSummon{11, 3, 700}), "already-active pet cannot be re-summoned");
    Check(!state.Begin(w::PetDismiss{11, 2, 700}) && !state.Begin(w::PetDismiss{11, 3, 999}),
          "dismiss cannot target stale revision or different active UID");
    Check(state.Begin(w::PetDismiss{11, 3, 700}), "begin exact active pet dismiss");
    auto inactive = Roster(4);
    Check(state.Apply(inactive) == Update::Accepted, "dismiss roster can precede result");
    w::PetResult dismiss{11, w::PetOperation::Dismiss, w::PetCode::Ok, 0, 0, 0, 700, 4, 0, {}};
    auto wrong = dismiss; wrong.instanceUid = 701;
    Check(state.Apply(wrong) == Update::Rejected && state.Pending(), "wrong dismiss UID cannot acknowledge request");
    Check(state.Apply(dismiss) == Update::Completed && !state.HasWallet() && state.Roster().activeUid == 0,
          "dismiss completion never applies canonical zero wallet");
    State rental; rental.Reset(true); auto expired = Roster();
    expired.pets[0].tenure = ce::Tenure::SevenDays; expired.pets[0].expiresAtMs = 1000;
    Check(rental.Apply(expired) == Update::Accepted && !rental.ActiveAtSnapshot(700), "rental equality instant is expired");
    Check(rental.RentalRemainingAtSnapshot(700) == std::optional<std::uint64_t>{0}, "expired rental displays zero snapshot remaining");
    Check(!rental.Begin(w::PetSummon{1, 2, 700}), "expired pet cannot be summoned by client state");
    expired.revision = 3; expired.pets[0].expiresAtMs = 1500;
    Check(rental.Apply(expired) == Update::Accepted && rental.ActiveAtSnapshot(700) &&
          rental.RentalRemainingAtSnapshot(700) == std::optional<std::uint64_t>{500},
          "rental display uses server epoch only");
    Check(!rental.RentalRemainingAtSnapshot(999) && !state.RentalRemainingAtSnapshot(700),
          "unknown/permanent distinguished from expired rental zero");
    expired.revision = 4; expired.serverEpochMs = 1600; expired.activeUid = 700;
    Check(rental.Apply(expired) == Update::Rejected && rental.Roster().revision == 3,
          "expired active UID snapshot rejected without changing authority");
}
void TestGoddess()
{
    auto state = Baseline(); const w::GoddessRestore request{10, 1011, 91};
    Check(state.Begin(request), "begin goddess");
    w::GoddessResult result{10, 1011, 91, w::GoddessCode::Ok, 127, 30000};
    auto bad = result; bad.contextId++;
    Check(state.Apply(bad) == Update::Rejected && state.Pending(), "goddess exact NPC context correlation");
    Check(state.Apply(result) == Update::Completed && state.LastGoddessResult() &&
          state.LastGoddessResult()->clearedAilments == 127, "goddess retains server result only");
    Check(state.Wallet().balance.gold == 1000 && state.Roster().pets.empty(), "goddess does not mutate wallet or ownership");
    Check(state.Apply(result) == Update::Unchanged && state.CompletionSerial() == 1, "goddess duplicate idempotent");
    Check(!state.Begin(request), "goddess completed id cannot reuse");
    for (unsigned code = 1; code <= 14; ++code) {
        State refused; refused.Reset(true); Check(refused.Begin(request), "begin goddess refusal");
        result.code = static_cast<w::GoddessCode>(code); result.clearedAilments = result.retryAfterMs = 0;
        Check(refused.Apply(result) == Update::Refused && !refused.Pending() && !refused.HasWallet(),
              "goddess refusal retires without fabricated authority");
    }
    State maximum; maximum.Reset(true);
    auto maxRequest = request; maxRequest.requestId = (std::numeric_limits<std::uint64_t>::max)();
    Check(maximum.Begin(maxRequest) && maximum.RetirePending() && !maximum.Begin(request),
          "request high-water maximum fails closed without wrapping");
}
}
int main()
{
    TestDisabledAndRetirement(); TestAllArrivalOrders(); TestCorrelationAndRefusals();
    TestRevisionDiscipline(); TestFullSnapshotEvidence(); TestSummonDismissAndExpiry(); TestGoddess();
    std::printf("TownAdvancedState: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
