// GuildInviteBook unit tests (owner: Claude). Pure: no I/O, no GameServer.
#include "GuildInviteBook.h"

#include <cstdio>

using namespace mmo::core::guildinv;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

// target, targetGen, targetSid, inviter, inviterGen, inviterSid, guild
static OfferResult Offer(GuildInviteBook& b, int64_t target, int64_t inviter, uint32_t guild, int64_t now, Invite& out,
    uint64_t targetGen = 1, std::vector<Invite>* replaced = nullptr)
{
    return b.Offer(target, targetGen, (uint32_t)target, inviter, 7, (uint32_t)inviter, guild, now, out, replaced);
}

static void TestCreateAndIds()
{
    GuildInviteBook b;
    Invite v1, v2;
    CHECK(Offer(b, 10, 1, 100, 0, v1) == OfferResult::Created);
    CHECK(v1.id == 1 && v1.target == 10 && v1.inviter == 1 && v1.guild == 100 && v1.expiresAtMs == (int64_t)kTtlMs);
    CHECK(v1.targetGen == 1 && v1.inviterGen == 7 && v1.targetSid == 10 && v1.inviterSid == 1);
    CHECK(Offer(b, 11, 1, 100, 0, v2) == OfferResult::Created);
    CHECK(v2.id == 2);  // monotonic
    // invalid
    Invite x;
    CHECK(Offer(b, 1, 1, 100, 0, x) == OfferResult::Invalid);   // self
    CHECK(Offer(b, 0, 1, 100, 0, x) == OfferResult::Invalid);
    CHECK(Offer(b, 12, 0, 100, 0, x) == OfferResult::Invalid);
    CHECK(Offer(b, 12, 1, 0, 0, x) == OfferResult::Invalid);
    CHECK(b.Size() == 2);
}

static void TestDuplicateRefresh()
{
    GuildInviteBook b;
    Invite v1, v2;
    CHECK(Offer(b, 10, 1, 100, 0, v1) == OfferResult::Created);
    CHECK(Offer(b, 10, 1, 100, 5000, v2, 2) == OfferResult::Refreshed);
    CHECK(v2.id == v1.id && v2.expiresAtMs == 5000 + (int64_t)kTtlMs && v2.targetGen == 2);
    CHECK(b.Size() == 1 && b.IncomingFor(10)->targetGen == 2);
    // a refresh never consumes a counter value
    Invite v3;
    CHECK(Offer(b, 11, 1, 100, 0, v3) == OfferResult::Created && v3.id == v1.id + 1);
}

static void TestConflicts()
{
    GuildInviteBook b;
    Invite v, x;
    CHECK(Offer(b, 10, 1, 100, 0, v) == OfferResult::Created);
    CHECK(Offer(b, 10, 2, 200, 0, x) == OfferResult::TargetBusy);   // another guild
    CHECK(Offer(b, 10, 3, 100, 0, x) == OfferResult::TargetBusy);   // same guild, other inviter: 1 incoming
    CHECK(b.IncomingFor(10)->id == v.id && b.Size() == 1);
    // an expired pending invite is replaced (reported) instead of blocking
    std::vector<Invite> replaced;
    CHECK(Offer(b, 10, 2, 200, (int64_t)kTtlMs, x, 1, &replaced) == OfferResult::Created);
    CHECK(replaced.size() == 1 && replaced[0].id == v.id);
    CHECK(x.id != v.id && b.IncomingFor(10)->guild == 200);
}

static void TestInviterLimit()
{
    GuildInviteBook b;
    Invite v;
    for (int i = 0; i < (int)kMaxOutgoing; ++i) CHECK(Offer(b, 10 + i, 1, 100, 0, v) == OfferResult::Created);
    CHECK(Offer(b, 50, 1, 100, 0, v) == OfferResult::InviterLimit);
    CHECK(b.OutgoingCount(1, 0) == kMaxOutgoing);
    // refresh still allowed at the limit
    CHECK(Offer(b, 10, 1, 100, 1, v) == OfferResult::Refreshed);
    // another inviter is unaffected
    CHECK(Offer(b, 51, 2, 100, 0, v) == OfferResult::Created);
    // expired outgoing invites do not count
    CHECK(b.OutgoingCount(1, (int64_t)kTtlMs) == 1);  // only the refreshed one (expires at 1 + ttl) is live
}

static void TestExhaustion()
{
    GuildInviteBook b(UINT32_MAX - 1, UINT32_MAX);
    Invite v1, v2, x;
    CHECK(Offer(b, 10, 1, 100, 0, v1) == OfferResult::Created && v1.id == UINT32_MAX - 1);
    CHECK(Offer(b, 11, 1, 100, 0, v2) == OfferResult::Created && v2.id == UINT32_MAX);
    CHECK(b.Exhausted());
    CHECK(Offer(b, 12, 1, 100, 0, x) == OfferResult::Exhausted);
    // freeing slots never makes a used value available again (no wrap to 0 / 1)
    CHECK(b.Take(v1.id, 10, 1, 0, x) == TakeResult::Ok);
    CHECK(Offer(b, 12, 1, 100, 0, x) == OfferResult::Exhausted && x.id == 0);
    // a refresh needs no new id and still works
    CHECK(Offer(b, 11, 1, 100, 5, x) == OfferResult::Refreshed && x.id == UINT32_MAX);
    GuildInviteBook small(1, 1);
    CHECK(Offer(small, 10, 1, 100, 0, x) == OfferResult::Created && x.id == 1);
    CHECK(Offer(small, 11, 1, 100, 0, x) == OfferResult::Exhausted);
}

static void TestTake()
{
    GuildInviteBook b;
    Invite a, c, out;
    CHECK(Offer(b, 10, 1, 100, 0, a) == OfferResult::Created);
    CHECK(Offer(b, 11, 1, 100, 0, c) == OfferResult::Created);
    CHECK(b.Take(0, 10, 1, 0, out) == TakeResult::Unknown);
    CHECK(b.Take(999, 10, 1, 0, out) == TakeResult::Unknown);         // late / never issued
    CHECK(b.Take(c.id, 10, 1, 0, out) == TakeResult::NotYours);      // foreign id: nothing consumed
    CHECK(b.Take(a.id, 10, 2, 0, out) == TakeResult::NotYours);      // wrong generation
    CHECK(b.Size() == 2);
    CHECK(b.Take(a.id, 10, 1, 10, out) == TakeResult::Ok && out.id == a.id && out.guild == 100);
    CHECK(b.Take(a.id, 10, 1, 10, out) == TakeResult::Unknown);      // once
    CHECK(b.Take(c.id, 11, 1, (int64_t)kTtlMs, out) == TakeResult::Expired && out.id == c.id);
    CHECK(b.Size() == 0);
}

static void TestTakeForGuild()
{
    GuildInviteBook b;
    Invite a, out;
    CHECK(Offer(b, 10, 1, 100, 0, a) == OfferResult::Created);
    CHECK(b.TakeForGuild(10, 1, 200, 0, out) == TakeResult::NotYours && b.Size() == 1);
    CHECK(b.TakeForGuild(10, 9, 100, 0, out) == TakeResult::NotYours && b.Size() == 1);
    CHECK(b.TakeForGuild(11, 1, 100, 0, out) == TakeResult::Unknown);
    CHECK(b.TakeForGuild(10, 1, 100, 0, out) == TakeResult::Ok && out.id == a.id && b.Size() == 0);
}

static void TestRemove()
{
    GuildInviteBook b;
    Invite v;
    Offer(b, 10, 1, 100, 0, v);
    Offer(b, 11, 1, 100, 100, v);
    Offer(b, 12, 2, 200, 0, v);
    Offer(b, 1, 3, 300, 0, v);   // character 1 as a target
    auto exp = b.RemoveExpired((int64_t)kTtlMs);
    CHECK(exp.size() == 3 && b.Size() == 1 && b.IncomingFor(11));
    Offer(b, 10, 1, 100, 0, v);
    Offer(b, 1, 3, 300, 0, v);
    auto gone = b.RemoveCharacter(1);
    CHECK(gone.size() == 3 && b.Size() == 0);
    Offer(b, 10, 1, 100, 0, v);
    Offer(b, 12, 2, 200, 0, v);
    auto g = b.RemoveIf([](const Invite& x) { return x.guild == 200; });
    CHECK(g.size() == 1 && g[0].target == 12 && b.Size() == 1);
}

int main()
{
    TestCreateAndIds();
    TestDuplicateRefresh();
    TestConflicts();
    TestInviterLimit();
    TestExhaustion();
    TestTake();
    TestTakeForGuild();
    TestRemove();
    std::printf("guild_invite_book_tests: %d checks passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
