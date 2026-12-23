#pragma once
// R-31: IGameStore::JoinGuildViaInvite contract, shared by the SQLite (game_store_tests) and PostgreSQL
// (pg_game_store_tests) runs. Each in-transaction refusal has its own case and a distinct error; nothing is written.
#include "game_store_contract.h"

namespace gs_contract {

inline void RunGuildInviteJoin(IGameStore& s)
{
    using mmo::store::NodeIdentity;
    auto acc = s.CreateAccount("GijAcct", "secret7");
    GS_CHECK(acc.ok());
    if (!acc) return;
    auto mk = [&](const char* n) { auto r = s.CreateCharacter(acc.value(), n, 1); GS_CHECK(r.ok()); return r ? r.value() : 0; };
    const CharacterId lead = mk("GijLead"), off = mk("GijOff"), mem = mk("GijMem"), t1 = mk("GijTgtA"),
                      t2 = mk("GijTgtB"), t3 = mk("GijTgtC"), other = mk("GijOther"), lead2 = mk("GijLeadB");
    if (!lead || !off || !mem || !t1 || !t2 || !t3 || !other || !lead2) return;
    auto g = s.CreateGuild(lead, "GijGuild");
    auto g2 = s.CreateGuild(lead2, "GijGuildB");
    GS_CHECK(g.ok() && g2.ok());
    if (!g || !g2) return;
    const GuildId G = g.value(), G2 = g2.value();
    GS_CHECK(s.AddGuildMember(G, off).ok());
    GS_CHECK(s.AddGuildMember(G, mem).ok());
    GS_CHECK(s.SetGuildRank(G, off, GuildRank::Officer).ok());
    auto members = [&](GuildId x) { auto r = s.LoadGuild(x); return r ? r.value().members.size() : size_t(999); };
    auto guildOf = [&](CharacterId c) { auto r = s.FindGuildByCharacter(c); return r ? r.value() : GuildId(0); };

    // input
    GS_CHECK(s.JoinGuildViaInvite(G, t1, 0, 50).error() == Error::InvalidInput);
    GS_CHECK(s.JoinGuildViaInvite(G, t1, t1, 50).error() == Error::InvalidInput);
    // guild missing
    GS_CHECK(s.JoinGuildViaInvite(G2 + 9999, t1, off, 50).error() == Error::NotFound);
    // inviter is a plain Member (never authorized)
    GS_CHECK(s.JoinGuildViaInvite(G, t1, mem, 50).error() == Error::NotAuthorized);
    GS_CHECK(guildOf(t1) == 0 && members(G) == 3);
    // inviter is in ANOTHER guild (left this one / never a member)
    GS_CHECK(s.JoinGuildViaInvite(G, t1, lead2, 50).error() == Error::NotInGuild);
    GS_CHECK(guildOf(t1) == 0);
    // success via an officer, then via the leader
    GS_CHECK(s.JoinGuildViaInvite(G, t1, off, 50).ok());
    GS_CHECK(guildOf(t1) == G && members(G) == 4);
    {
        auto lg = s.LoadGuild(G);
        bool memberRank = false;
        if (lg) for (const auto& m : lg.value().members) if (m.characterId == t1) memberRank = m.rank == GuildRank::Member;
        GS_CHECK(memberRank);
    }
    // target already in a guild (this one, and another one)
    GS_CHECK(s.JoinGuildViaInvite(G, t1, lead, 50).error() == Error::AlreadyInGuild);
    GS_CHECK(s.JoinGuildViaInvite(G2, t1, lead2, 50).error() == Error::AlreadyInGuild);
    GS_CHECK(guildOf(t1) == G && members(G2) == 1);
    // guild full (4 members, max 4)
    GS_CHECK(s.JoinGuildViaInvite(G, t2, lead, 4).error() == Error::GuildFull);
    GS_CHECK(guildOf(t2) == 0 && members(G) == 4);
    // demoted inviter: officer -> member, the next accept on its invite is refused in the join transaction
    GS_CHECK(s.SetGuildRank(G, off, GuildRank::Member).ok());
    GS_CHECK(s.JoinGuildViaInvite(G, t2, off, 50).error() == Error::NotAuthorized);
    GS_CHECK(guildOf(t2) == 0 && members(G) == 4);
    // inviter left the guild
    GS_CHECK(s.SetGuildRank(G, off, GuildRank::Officer).ok());
    GS_CHECK(s.RemoveGuildMember(G, off).ok());
    GS_CHECK(s.JoinGuildViaInvite(G, t2, off, 50).error() == Error::NotInGuild);
    GS_CHECK(guildOf(t2) == 0 && members(G) == 3);
    // leader invite succeeds
    GS_CHECK(s.JoinGuildViaInvite(G, t2, lead, 50).ok());
    GS_CHECK(guildOf(t2) == G);

    // ---- fenced variant (the joiner is the fenced actor)
    const NodeIdentity A{7, 0x7777};
    auto la = s.AcquireCharacterLease(t3, A, 30000);
    GS_CHECK(la.ok());
    if (!la) return;
    CharacterFence f; f.characterId = t3; f.owner = A; f.epoch = la.value().epoch;
    CharacterFence wrong = f; wrong.characterId = other;
    GS_CHECK(s.JoinGuildViaInvite(G, t3, lead, 50, wrong).error() == Error::InvalidInput);
    GS_CHECK(s.JoinGuildViaInvite(G, t3, mem, 50, f).error() == Error::NotAuthorized);
    GS_CHECK(s.JoinGuildViaInvite(G, t3, off, 50, f).error() == Error::NotInGuild);
    GS_CHECK(s.JoinGuildViaInvite(G, t3, lead, 4, f).error() == Error::GuildFull);
    GS_CHECK(s.JoinGuildViaInvite(G2 + 9999, t3, lead, 50, f).error() == Error::NotFound);
    GS_CHECK(guildOf(t3) == 0);
    GS_CHECK(s.JoinGuildViaInvite(G, t3, lead, 50, f).ok());
    GS_CHECK(guildOf(t3) == G);
    GS_CHECK(s.JoinGuildViaInvite(G2, t3, lead2, 50, f).error() == Error::AlreadyInGuild);
    CharacterFence stale = f; stale.epoch = f.epoch + 5;
    auto lo = s.AcquireCharacterLease(other, A, 30000);
    GS_CHECK(lo.ok());
    if (lo) {
        CharacterFence fo; fo.characterId = other; fo.owner = A; fo.epoch = lo.value().epoch + 5;  // wrong epoch
        GS_CHECK(s.JoinGuildViaInvite(G, other, lead, 50, fo).error() == Error::NotOwner);
        GS_CHECK(guildOf(other) == 0);
    }
    (void)stale;
}

} // namespace gs_contract
