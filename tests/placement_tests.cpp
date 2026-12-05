#include "PlacementPolicy.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

using namespace mmo::services;
#define CHECK(condition) do { if (!(condition)) throw std::runtime_error( \
    std::string("line ") + std::to_string(__LINE__) + ": " #condition); } while (false)

static constexpr uint64_t Now = 10000;
static NodeLoad Healthy(uint64_t id)
{
    return {id, 1, true, false, 10, 100, 3.3, 0.1, Now};
}

static void TestBottleneckScoreAndTies()
{
    auto cpuBound = Healthy(1);
    cpuBound.players = 10;
    cpuBound.tickP99Ms = 29.7; // score 0.9 despite low player count
    auto ingressBound = Healthy(2);
    ingressBound.players = 20;
    ingressBound.ingressUtilization = 0.8;
    auto playerBound = Healthy(3);
    playerBound.players = 70; // score 0.7 is best, despite the highest population
    auto chosen = ChooseNode({cpuBound, ingressBound, playerBound}, Now);
    CHECK(chosen && chosen->nodeId == playerBound.nodeId);
    chosen = ChooseNode({cpuBound, ingressBound}, Now);
    CHECK(chosen && chosen->nodeId == ingressBound.nodeId);

    auto fewerPlayers = Healthy(4);
    fewerPlayers.tickP99Ms = 16.5; // exactly 0.5 of the default tick budget
    auto morePlayers = Healthy(1);
    morePlayers.players = 20;
    morePlayers.ingressUtilization = 0.5;
    chosen = ChooseNode({morePlayers, fewerPlayers}, Now);
    CHECK(chosen && chosen->nodeId == 4); // population breaks equal scores before node ID
    auto lowerId = fewerPlayers;
    lowerId.nodeId = 2;
    lowerId.bootId = 1000;
    chosen = ChooseNode({fewerPlayers, lowerId, morePlayers}, Now);
    CHECK(chosen && chosen->nodeId == 2 && chosen->bootId == 1000);
    lowerId.nodeId = 1;
    morePlayers.nodeId = 3;
    chosen = ChooseNode({fewerPlayers, lowerId, morePlayers}, Now);
    CHECK(chosen && chosen->nodeId == 1); // boot ID must not override the node-ID tie breaker

    auto customTick = Healthy(10);
    customTick.players = 0;
    customTick.tickP99Ms = 5;
    customTick.ingressUtilization = 0;
    auto customIngress = customTick;
    customIngress.nodeId = 11;
    customIngress.tickP99Ms = 0;
    customIngress.ingressUtilization = 0.3;
    chosen = ChooseNode({customTick, customIngress}, Now, {3000, 10});
    CHECK(chosen && chosen->nodeId == 11); // tick normalization follows config, not a hard-coded 33 ms
    chosen = ChooseNode({customTick, customIngress}, Now, {3000, 20});
    CHECK(chosen && chosen->nodeId == 10);
}

static void TestHeartbeatBoundaries()
{
    auto node = Healthy(1);
    node.lastHeartbeatMs = Now - 2999;
    CHECK(ChooseNode({node}, Now));
    node.lastHeartbeatMs = Now - 3000;
    CHECK(!ChooseNode({node}, Now));
    node.lastHeartbeatMs = Now - 3001;
    CHECK(!ChooseNode({node}, Now));
    node.lastHeartbeatMs = Now + 1;
    CHECK(!ChooseNode({node}, Now));
    node.lastHeartbeatMs = Now;
    CHECK(ChooseNode({node}, Now));

    node.lastHeartbeatMs = 0;
    CHECK(ChooseNode({node}, 0, {1, 33}));
    CHECK(!ChooseNode({node}, 1, {1, 33}));
    const auto max = (std::numeric_limits<uint64_t>::max)();
    node.lastHeartbeatMs = max;
    CHECK(ChooseNode({node}, max));
    node.lastHeartbeatMs = max - 2999;
    CHECK(ChooseNode({node}, max));
    node.lastHeartbeatMs = max - 3000;
    CHECK(!ChooseNode({node}, max));
    node.lastHeartbeatMs = max;
    CHECK(!ChooseNode({node}, 0)); // no unsigned-underflow loophole for future receipts
}

static void TestReadinessCapacityAndSaturation()
{
    auto node = Healthy(1);
    node.ready = false;
    CHECK(!ChooseNode({node}, Now));
    node = Healthy(1); node.draining = true;
    CHECK(!ChooseNode({node}, Now));
    node = Healthy(0);
    CHECK(!ChooseNode({node}, Now));
    node = Healthy(1); node.bootId = 0;
    CHECK(!ChooseNode({node}, Now));
    node = Healthy(1); node.capacity = 0;
    CHECK(!ChooseNode({node}, Now));
    node = Healthy(1); node.players = node.capacity;
    CHECK(!ChooseNode({node}, Now));
    node.players++;
    CHECK(!ChooseNode({node}, Now));
    node = Healthy(1); node.players = node.capacity - 1;
    CHECK(ChooseNode({node}, Now));
    node.capacity = (std::numeric_limits<uint32_t>::max)();
    node.players = node.capacity - 1;
    CHECK(ChooseNode({node}, Now));

    node = Healthy(1); node.tickP99Ms = 33;
    CHECK(!ChooseNode({node}, Now));
    node.tickP99Ms = std::nextafter(33.0, 0.0);
    CHECK(ChooseNode({node}, Now));
    node.tickP99Ms = std::nextafter(33.0, 100.0);
    CHECK(!ChooseNode({node}, Now));
    node = Healthy(1); node.ingressUtilization = 1;
    CHECK(!ChooseNode({node}, Now));
    node.ingressUtilization = std::nextafter(1.0, 0.0);
    CHECK(ChooseNode({node}, Now));
    node.ingressUtilization = std::nextafter(1.0, 2.0);
    CHECK(!ChooseNode({node}, Now));
    node = Healthy(1); node.players = 0; node.tickP99Ms = 0; node.ingressUtilization = 0;
    CHECK(ChooseNode({node}, Now));
}

static void TestInvalidMetricsAndConfig()
{
    const double invalid[] = {-1, (std::numeric_limits<double>::infinity)(),
        -(std::numeric_limits<double>::infinity)(), (std::numeric_limits<double>::quiet_NaN)()};
    for (const auto value : invalid)
    {
        auto node = Healthy(1); node.tickP99Ms = value;
        CHECK(!ChooseNode({node}, Now));
        node = Healthy(1); node.ingressUtilization = value;
        CHECK(!ChooseNode({node}, Now));
        CHECK(!ChooseNode({Healthy(1)}, Now, {3000, value}));
    }
    CHECK(!ChooseNode({Healthy(1)}, Now, {0, 33}));
    CHECK(!ChooseNode({Healthy(1)}, Now, {3000, 0}));
    CHECK(!ChooseNode({}, Now));
}

static void TestAmbiguousIdentityFailsClosed()
{
    auto original = Healthy(1);
    auto fallback = Healthy(2);
    fallback.players = 50;
    auto chosen = ChooseNode({original, original, fallback}, Now);
    CHECK(chosen && chosen->nodeId == 2); // even identical duplicate observations are ambiguous
    CHECK(!ChooseNode({original, original}, Now));

    auto otherBoot = original;
    otherBoot.bootId = 2;
    chosen = ChooseNode({otherBoot, fallback, original}, Now);
    CHECK(chosen && chosen->nodeId == 2);
    CHECK(!ChooseNode({original, otherBoot}, Now));
    otherBoot.ready = false;
    otherBoot.draining = true;
    otherBoot.lastHeartbeatMs = 0;
    chosen = ChooseNode({original, otherBoot, fallback}, Now);
    CHECK(chosen && chosen->nodeId == 2); // filtering unhealthy duplicates first would wrongly revive node 1
    otherBoot.bootId = 0;
    chosen = ChooseNode({original, otherBoot, fallback}, Now);
    CHECK(chosen && chosen->nodeId == 2);
    auto invalidId = Healthy(0);
    chosen = ChooseNode({invalidId, invalidId, fallback}, Now);
    CHECK(chosen && chosen->nodeId == 2);
}

static void TestPermutationDeterminism()
{
    auto best = Healthy(7);
    best.players = 5;
    auto tied = best; tied.nodeId = 9;
    auto loaded = Healthy(3); loaded.players = 90;
    auto draining = Healthy(1); draining.draining = true;
    auto conflictA = Healthy(2); conflictA.players = 0;
    auto conflictB = conflictA; conflictB.bootId = 2;
    const std::vector<NodeLoad> nodes{best, tied, loaded, draining, conflictA, conflictB};
    std::vector<size_t> order{0, 1, 2, 3, 4, 5};
    size_t permutations = 0;
    do
    {
        std::vector<NodeLoad> reordered;
        for (const auto index : order) reordered.push_back(nodes[index]);
        const auto chosen = ChooseNode(reordered, Now);
        CHECK(chosen && chosen->nodeId == best.nodeId && chosen->bootId == best.bootId);
        ++permutations;
    } while (std::next_permutation(order.begin(), order.end()));
    CHECK(permutations == 720);
}

int main()
{
    try
    {
        TestBottleneckScoreAndTies();
        TestHeartbeatBoundaries();
        TestReadinessCapacityAndSaturation();
        TestInvalidMetricsAndConfig();
        TestAmbiguousIdentityFailsClosed();
        TestPermutationDeterminism();
    }
    catch (const std::exception& error)
    {
        std::printf("FAIL placement_tests: %s\n", error.what());
        return 1;
    }
    std::puts("placement_tests: bottleneck score, health boundaries, ambiguous identities and 720 permutations passed");
    return 0;
}
