#include "MonsterAggroRules.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <map>
#include <vector>

namespace {
using namespace MonsterAggroRules;
unsigned checks = 0;
void Check(bool condition,int line)
{
    ++checks;
    if (!condition) { std::fprintf(stderr,"FAIL monster aggro line %d\n",line); std::exit(1); }
}
#define CHECK(condition) Check(bool(condition),__LINE__)

void CountsMatch(const Tracker& tracker)
{
    std::map<CharacterId,std::size_t> counted;
    MonsterId previous = 0;
    for (const auto& assignment : tracker.Snapshot()) {
        CHECK(assignment.monster > previous && assignment.character != 0);
        previous = assignment.monster;
        CHECK(tracker.Target(assignment.monster) == assignment.character);
        ++counted[assignment.character];
    }
    for (const auto& entry : counted) CHECK(tracker.Count(entry.first) == entry.second);
    CHECK(tracker.Count(0) == 0);
}

void TimedEntitlement()
{
    CHECK(NormalCapacity == 5 && TimedCapacity == 8);
    CHECK(Capacity({},100) == 5);
    const Entitlement active{true,100,200};
    CHECK(Capacity(active,99) == 5);
    CHECK(Capacity(active,100) == 8);
    CHECK(Capacity(active,199) == 8);
    CHECK(Capacity(active,200) == 5);
    CHECK(Capacity(active,201) == 5);
    CHECK(Capacity(active,-1) == 5);
    CHECK(Capacity({false,100,200},150) == 5);
    CHECK(Capacity({true,200,200},200) == 5);
    CHECK(Capacity({true,201,200},200) == 5);
    CHECK(Capacity({true,-1,200},100) == 5);
    CHECK(Capacity({true,0,0},0) == 5);
    CHECK(Capacity({true,0,(std::numeric_limits<int64_t>::max)()},0) == 8);
    CHECK(Capacity({true,0,(std::numeric_limits<int64_t>::max)()},(std::numeric_limits<int64_t>::max)()) == 5);
}

void NormalFiveAndTimedEight()
{
    Tracker tracker;
    for (MonsterId monster = 1; monster <= 5; ++monster) {
        CHECK(tracker.TryAssign(monster,10,100).status == AssignStatus::Assigned);
        CHECK(tracker.Count(10) == monster);
    }
    const auto sixth = tracker.TryAssign(6,10,100);
    CHECK(sixth.status == AssignStatus::Full && sixth.previousTarget == 0 && sixth.released.empty());
    CHECK(tracker.Target(6) == 0 && tracker.Count(10) == 5);
    CHECK(tracker.UpdateEntitlement(10,{true,100,200},100).empty());
    for (MonsterId monster = 6; monster <= 8; ++monster)
        CHECK(tracker.TryAssign(monster,10,100).status == AssignStatus::Assigned);
    CHECK(tracker.Count(10) == 8);
    CHECK(tracker.TryAssign(9,10,100).status == AssignStatus::Full);
    CHECK(tracker.Count(10) == 8 && tracker.Target(9) == 0);
    for (MonsterId monster = 1; monster <= 8; ++monster) {
        const auto duplicate = tracker.TryAssign(monster,10,199);
        CHECK(duplicate.status == AssignStatus::Unchanged && duplicate.previousTarget == 10 && duplicate.released.empty());
    }
    CountsMatch(tracker);
}

void ExpiryAndDowngrade()
{
    Tracker tracker;
    CHECK(tracker.UpdateEntitlement(10,{true,100,200},100).empty());
    // Deliberately insert in reverse order: retention is lowest ID, not order
    // of acquisition or map insertion order.
    for (MonsterId monster = 8; monster > 0; --monster)
        CHECK(tracker.TryAssign(monster,10,100).status == AssignStatus::Assigned);
    CHECK(tracker.ReconcileAll(199).empty());
    const auto expired = tracker.ReconcileAll(200);
    CHECK(expired.size() == 3);
    for (std::size_t index = 0; index < expired.size(); ++index) {
        CHECK(expired[index].monster == index+6 && expired[index].character == 10);
        CHECK(tracker.Target(expired[index].monster) == 0);
    }
    CHECK(tracker.CapacityFor(10,200) == 5 && tracker.Count(10) == 5);
    CHECK(tracker.TryAssign(6,10,200).status == AssignStatus::Full);
    CHECK(tracker.ReconcileAll(201).empty());
    CHECK(tracker.UpdateEntitlement(10,{true,200,300},200).empty());
    for (MonsterId monster = 6; monster <= 8; ++monster)
        CHECK(tracker.TryAssign(monster,10,200).status == AssignStatus::Assigned);
    const auto revoked = tracker.UpdateEntitlement(10,{false,200,300},201);
    CHECK(revoked.size() == 3 && tracker.Count(10) == 5);
    for (std::size_t index = 0; index < revoked.size(); ++index) CHECK(revoked[index].monster == index+6);
    CHECK(tracker.UpdateEntitlement(10,{true,301,300},201).empty());
    CHECK(tracker.CapacityFor(10,201) == 5);
    CountsMatch(tracker);
}

void RetargetRollbackAndRelease()
{
    Tracker tracker;
    CHECK(tracker.TryAssign(1,10,100).status == AssignStatus::Assigned);
    for (MonsterId monster = 11; monster <= 15; ++monster)
        CHECK(tracker.TryAssign(monster,20,100).status == AssignStatus::Assigned);
    const auto refused = tracker.TryAssign(1,20,100);
    CHECK(refused.status == AssignStatus::Full && refused.previousTarget == 10 && refused.released.empty());
    CHECK(tracker.Target(1) == 10 && tracker.Count(10) == 1 && tracker.Count(20) == 5);
    CHECK(tracker.Release(11)); CHECK(!tracker.Release(11));
    const auto moved = tracker.TryAssign(1,20,100);
    CHECK(moved.status == AssignStatus::Assigned && moved.previousTarget == 10);
    CHECK(tracker.Count(10) == 0 && tracker.Count(20) == 5 && tracker.Target(1) == 20);
    CHECK(tracker.TryAssign(1,20,100).status == AssignStatus::Unchanged);
    CHECK(tracker.UpdateEntitlement(20,{true,100,200},100).empty());
    const auto all = tracker.ReleaseCharacter(20);
    CHECK(all.size() == 5 && tracker.Count(20) == 0 && tracker.Snapshot().empty());
    CHECK(tracker.ReleaseCharacter(20).empty());
    CHECK(tracker.CapacityFor(20,100) == 5); // Reused character ID inherits no entitlement.
    CHECK(!tracker.Release(0));
    CHECK(tracker.UpdateEntitlement(0,{true,100,200},100).empty());
    CHECK(tracker.TryAssign(0,20,100).status == AssignStatus::Invalid);
    CHECK(tracker.TryAssign(1,0,100).status == AssignStatus::Invalid);
    CHECK(tracker.Snapshot().empty());
    CountsMatch(tracker);
}

void ReconcileBeforeTargetAdmission()
{
    Tracker tracker;
    CHECK(tracker.TryAssign(99,10,100).status == AssignStatus::Assigned);
    CHECK(tracker.UpdateEntitlement(20,{true,100,200},100).empty());
    for (MonsterId monster = 1; monster <= 8; ++monster)
        CHECK(tracker.TryAssign(monster,20,100).status == AssignStatus::Assigned);
    // Target's expired excess is returned to the AI, but failed retarget does
    // not drop monster 99's existing primary target on character 10.
    const auto result = tracker.TryAssign(99,20,200);
    CHECK(result.status == AssignStatus::Full && result.previousTarget == 10);
    CHECK(result.released.size() == 3 && tracker.Count(20) == 5);
    CHECK(tracker.Target(99) == 10 && tracker.Count(10) == 1);
    for (const auto& release : result.released) CHECK(release.character == 20 && release.monster >= 6 && release.monster <= 8);
    CountsMatch(tracker);
}

void MultipleCharactersAndInvalidClock()
{
    Tracker tracker;
    CHECK(tracker.UpdateEntitlement(10,{true,100,200},100).empty());
    CHECK(tracker.UpdateEntitlement(20,{true,100,300},100).empty());
    for (MonsterId monster = 1; monster <= 8; ++monster) {
        CHECK(tracker.TryAssign(2*monster,10,100).status == AssignStatus::Assigned);
        CHECK(tracker.TryAssign(2*monster+1,20,100).status == AssignStatus::Assigned);
    }
    const auto first = tracker.ReconcileAll(200);
    CHECK(first.size() == 3 && tracker.Count(10) == 5 && tracker.Count(20) == 8);
    for (std::size_t index = 0; index < first.size(); ++index)
        CHECK(first[index].character == 10 && first[index].monster == 12+2*index);
    const auto invalidClock = tracker.ReconcileAll(-1);
    CHECK(invalidClock.size() == 3 && tracker.Count(10) == 5 && tracker.Count(20) == 5);
    for (std::size_t index = 0; index < invalidClock.size(); ++index)
        CHECK(invalidClock[index].character == 20 && invalidClock[index].monster == 13+2*index);
    CountsMatch(tracker);
}

bool SameSnapshot(const std::vector<Assignment>& a,const std::vector<Assignment>& b)
{
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (a[i].monster != b[i].monster || a[i].character != b[i].character) return false;
    return true;
}

void AttackReplacesAtNormalCapacity()
{
    Tracker tracker;
    CHECK(tracker.TryAssign(99,10,100).status == AssignStatus::Assigned);
    for (MonsterId monster = 11; monster <= 15; ++monster)
        CHECK(tracker.TryAssign(monster,20,100).status == AssignStatus::Assigned);
    const auto before = tracker.Snapshot();
    const auto natural = tracker.TryAssign(99,20,100);
    CHECK(natural.status == AssignStatus::Full && natural.previousTarget == 10 && natural.released.empty());
    CHECK(SameSnapshot(before,tracker.Snapshot())); // passive scans cannot churn a full chase set
    const auto hit = tracker.OnAttack(99,20,100);
    CHECK(hit.status == AssignStatus::Assigned && hit.previousTarget == 10 && hit.released.size() == 1);
    CHECK(hit.released[0].monster == 15 && hit.released[0].character == 20);
    CHECK(tracker.Target(99) == 20 && tracker.Target(15) == 0);
    CHECK(tracker.Count(10) == 0 && tracker.Count(20) == 5);
    const auto after = tracker.Snapshot();
    for (int retry = 0; retry < 3; ++retry) {
        const auto duplicate = tracker.OnAttack(99,20,100);
        CHECK(duplicate.status == AssignStatus::Unchanged && duplicate.previousTarget == 20 && duplicate.released.empty());
        CHECK(SameSnapshot(after,tracker.Snapshot()));
    }
    // A previously unowned monster still becomes the attacker's chase. The
    // highest currently owned ID (99), not the oldest insertion, is replaced.
    const auto unowned = tracker.OnAttack(1,20,100);
    CHECK(unowned.status == AssignStatus::Assigned && unowned.previousTarget == 0 && unowned.released.size() == 1);
    CHECK(unowned.released[0].monster == 99 && unowned.released[0].character == 20);
    CHECK(tracker.Target(1) == 20 && tracker.Target(99) == 0 && tracker.Count(20) == 5);
    CHECK(tracker.Release(11));
    const auto freeSlot = tracker.OnAttack(2,20,100);
    CHECK(freeSlot.status == AssignStatus::Assigned && freeSlot.released.empty());
    CHECK(tracker.Target(2) == 20 && tracker.Count(20) == 5);
    CountsMatch(tracker);
}

void AttackReplacesAtTimedCapacity()
{
    Tracker tracker;
    CHECK(tracker.UpdateEntitlement(20,{true,100,200},100).empty());
    CHECK(tracker.TryAssign(999,10,100).status == AssignStatus::Assigned);
    for (MonsterId monster = 107; monster >= 100; --monster)
        CHECK(tracker.TryAssign(monster,20,100).status == AssignStatus::Assigned);
    const auto before = tracker.Snapshot();
    CHECK(tracker.TryAssign(999,20,199).status == AssignStatus::Full);
    CHECK(SameSnapshot(before,tracker.Snapshot()));
    const auto hit = tracker.OnAttack(999,20,199);
    CHECK(hit.status == AssignStatus::Assigned && hit.previousTarget == 10 && hit.released.size() == 1);
    CHECK(hit.released[0].monster == 107 && hit.released[0].character == 20);
    CHECK(tracker.Target(107) == 0 && tracker.Target(999) == 20);
    CHECK(tracker.Count(10) == 0 && tracker.Count(20) == 8);
    const auto duplicate = tracker.OnAttack(999,20,199);
    CHECK(duplicate.status == AssignStatus::Unchanged && duplicate.released.empty() && tracker.Count(20) == 8);
    CountsMatch(tracker);
}

void AttackReconcilesExpiryBeforeReplacement()
{
    Tracker tracker;
    CHECK(tracker.TryAssign(99,10,100).status == AssignStatus::Assigned);
    CHECK(tracker.UpdateEntitlement(20,{true,100,200},100).empty());
    for (MonsterId monster = 1; monster <= 8; ++monster)
        CHECK(tracker.TryAssign(monster,20,100).status == AssignStatus::Assigned);
    const auto hit = tracker.OnAttack(99,20,200);
    CHECK(hit.status == AssignStatus::Assigned && hit.previousTarget == 10);
    // Three expirations first (6/7/8), then exactly one occupied normal slot (5)
    // is replaced. New target stays at 5 rather than inheriting an expired 8.
    CHECK(hit.released.size() == 4);
    for (std::size_t i = 0; i < 3; ++i)
        CHECK(hit.released[i].monster == 6+i && hit.released[i].character == 20);
    CHECK(hit.released[3].monster == 5 && hit.released[3].character == 20);
    CHECK(tracker.Count(10) == 0 && tracker.Count(20) == 5 && tracker.Target(99) == 20);
    CHECK(tracker.ReconcileAll(201).empty());
    const auto duplicate = tracker.OnAttack(99,20,201);
    CHECK(duplicate.status == AssignStatus::Unchanged && duplicate.released.empty());
    CountsMatch(tracker);

    Tracker sameTarget;
    CHECK(sameTarget.UpdateEntitlement(20,{true,100,200},100).empty());
    for (MonsterId monster = 1; monster <= 8; ++monster)
        CHECK(sameTarget.TryAssign(monster,20,100).status == AssignStatus::Assigned);
    const auto retained = sameTarget.OnAttack(1,20,200);
    CHECK(retained.status == AssignStatus::Unchanged && retained.released.size() == 3);
    CHECK(sameTarget.Target(1) == 20 && sameTarget.Target(5) == 20 && sameTarget.Count(20) == 5);
    CHECK(sameTarget.OnAttack(1,20,200).released.empty());
    CountsMatch(sameTarget);
}

void AttackRejectsInvalidAndReconcilesOtherCharacters()
{
    Tracker tracker;
    CHECK(tracker.TryAssign(1,10,100).status == AssignStatus::Assigned);
    const auto before = tracker.Snapshot();
    for (const auto& result : {tracker.OnAttack(0,20,100),tracker.OnAttack(1,0,100),tracker.OnAttack(1,20,-1)}) {
        CHECK(result.status == AssignStatus::Invalid && result.released.empty());
        CHECK(SameSnapshot(before,tracker.Snapshot()));
    }
    CHECK(tracker.UpdateEntitlement(30,{true,100,200},100).empty());
    for (MonsterId monster = 11; monster <= 18; ++monster)
        CHECK(tracker.TryAssign(monster,30,100).status == AssignStatus::Assigned);
    const auto hit = tracker.OnAttack(1,20,200);
    CHECK(hit.status == AssignStatus::Assigned && hit.previousTarget == 10 && hit.released.size() == 3);
    CHECK(tracker.Count(10) == 0 && tracker.Count(20) == 1 && tracker.Count(30) == 5);
    for (std::size_t i = 0; i < 3; ++i)
        CHECK(hit.released[i].monster == 16+i && hit.released[i].character == 30);
    CHECK(tracker.ReleaseCharacter(20).size() == 1 && tracker.Target(1) == 0);
    CHECK(tracker.OnAttack(2,20,201).status == AssignStatus::Assigned && tracker.Count(20) == 1);
    CountsMatch(tracker);
}
}

int main()
{
    TimedEntitlement(); NormalFiveAndTimedEight(); ExpiryAndDowngrade();
    RetargetRollbackAndRelease(); ReconcileBeforeTargetAdmission(); MultipleCharactersAndInvalidClock();
    AttackReplacesAtNormalCapacity(); AttackReplacesAtTimedCapacity();
    AttackReconcilesExpiryBeforeReplacement(); AttackRejectsInvalidAndReconcilesOtherCharacters();
    std::printf("PASS monster aggro rules %u checks\n",checks);
    return 0;
}
