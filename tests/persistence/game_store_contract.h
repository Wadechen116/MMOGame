#pragma once
// IGameStore contract shared by every backend test (owner: Claude). Same calls, same expected errors.
#include <cstdint>
#include "GameStore.h"

#include <atomic>
#include <cctype>
#include <cstdio>
#include <functional>
#include <string>
#include <thread>

namespace gs_contract {

using namespace mmo::persist;

inline int g_pass = 0, g_fail = 0;
#define GS_CHECK(c) do { if (c) ++gs_contract::g_pass; else { ++gs_contract::g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

struct Hooks {
    // Bumps characters.data_version of a character directly in the DB (simulates a WorldStore grant).
    std::function<void(CharacterId)> bumpDataVersion;
    // Optional second store on the same database, separate connection (concurrency checks). May be null.
    IGameStore* second = nullptr;
};

inline CharacterRecord Snapshot(IGameStore& s, CharacterId id)
{
    auto r = s.LoadCharacter(id);
    return r ? r.value() : CharacterRecord{};
}

// Two threads start `a` and `b` as simultaneously as possible.
inline void Race(const std::function<void()>& a, const std::function<void()>& b)
{
    std::atomic<int> ready{0};
    auto wrap = [&ready](const std::function<void()>& f) {
        return std::thread([&ready, &f] {
            ready.fetch_add(1);
            while (ready.load() < 2) std::this_thread::yield();
            f();
        });
    };
    std::thread ta = wrap(a), tb = wrap(b);
    ta.join();
    tb.join();
}

inline void Run(IGameStore& s, const Hooks& h)
{
    GS_CHECK(s.SchemaVersion() >= 3);

    // ---- accounts ----
    auto acc = s.CreateAccount("Alice_1", "secret1");
    GS_CHECK(acc.ok());
    const AccountId a = acc ? acc.value() : 0;
    GS_CHECK(s.CreateAccount("alice_1", "other12").error() == Error::UsernameTaken);
    GS_CHECK(s.CreateAccount("ab", "secret1").error() == Error::InvalidInput);
    GS_CHECK(s.CreateAccount("bad name", "secret1").error() == Error::InvalidInput);
    GS_CHECK(s.CreateAccount("Bobby", "short").error() == Error::InvalidInput);
    GS_CHECK(s.CreateAccount("Bobby", std::string(64, 'x')).error() == Error::InvalidInput);
    auto login = s.VerifyLogin("Alice_1", "secret1");
    GS_CHECK(login.ok() && login.value() == a);
    auto loginCase = s.VerifyLogin("ALICE_1", "secret1");
    GS_CHECK(loginCase.ok() && loginCase.value() == a);
    GS_CHECK(s.VerifyLogin("Alice_1", "wrong!!").error() == Error::InvalidCredentials);
    GS_CHECK(s.VerifyLogin("Nobody", "secret1").error() == Error::InvalidCredentials);
    GS_CHECK(s.VerifyLogin("x", "secret1").error() == Error::InvalidCredentials);
    GS_CHECK(s.VerifyLogin("Alice_1", std::string(64, 'x')).error() == Error::InvalidCredentials);

    // ---- characters ----
    auto c1r = s.CreateCharacter(a, "Hero", 3);
    GS_CHECK(c1r.ok());
    const CharacterId c1 = c1r ? c1r.value() : 0;
    GS_CHECK(s.CreateCharacter(a, "hERO", 1).error() == Error::NameTaken);
    GS_CHECK(s.CreateCharacter(a, "H", 1).error() == Error::InvalidInput);
    GS_CHECK(s.CreateCharacter(a, "Okname", 16).error() == Error::InvalidInput);
    GS_CHECK(s.CreateCharacter(a, "Okname", -1).error() == Error::InvalidInput);
    GS_CHECK(s.CreateCharacter(a + 9999, "Orphan", 1).error() == Error::ForeignKey);
    auto c2r = s.CreateCharacter(a, "Sidekick", 0);
    GS_CHECK(c2r.ok());
    const CharacterId c2 = c2r ? c2r.value() : 0;
    auto list = s.ListCharacters(a);
    GS_CHECK(list.ok() && list.value().size() == 2 && list.value()[0].id == c1 && list.value()[1].id == c2 &&
             list.value()[0].name == "Hero" && list.value()[0].classId == 3);
    auto none = s.ListCharacters(a + 9999);
    GS_CHECK(none.ok() && none.value().empty());

    auto loaded = s.LoadCharacter(c1);
    GS_CHECK(loaded.ok() && loaded.value().level == 1 && loaded.value().gold == 0 && loaded.value().dataVersion == 0 &&
             loaded.value().accountId == a && loaded.value().inventory.empty());
    GS_CHECK(s.LoadCharacter(c1 + 9999).error() == Error::NotFound);

    CharacterRecord rec = Snapshot(s, c1);
    rec.level = 7; rec.exp = 1234567890123LL; rec.hp = 50; rec.mp = 20; rec.gold = 500; rec.mapId = 2;
    rec.x = 12.345678f; rec.y = -0.1f; rec.str = 5; rec.dex = 6; rec.intel = 7; rec.vit = 8;
    rec.inventory = {{0, 1001, 3}, {5, 1002, 1}};
    rec.equipment = {{1, 2001}};
    GS_CHECK(s.SaveCharacter(rec).ok());
    auto back = s.LoadCharacter(c1);
    GS_CHECK(back.ok());
    if (back) {
        const CharacterRecord& b = back.value();
        GS_CHECK(b.level == 7 && b.exp == 1234567890123LL && b.hp == 50 && b.mp == 20 && b.gold == 500 && b.mapId == 2);
        GS_CHECK(b.x == rec.x && b.y == rec.y);
        GS_CHECK(b.str == 5 && b.dex == 6 && b.intel == 7 && b.vit == 8);
        GS_CHECK(b.inventory == rec.inventory && b.equipment == rec.equipment);
    }
    rec.inventory = {{2, 1003, 9}};
    rec.equipment.clear();
    GS_CHECK(s.SaveCharacter(rec).ok());
    back = s.LoadCharacter(c1);
    GS_CHECK(back.ok() && back.value().inventory == rec.inventory && back.value().equipment.empty());

    CharacterRecord bad = rec;
    bad.inventory = {{1, 5, 1}, {1, 6, 1}};  // duplicate slot
    GS_CHECK(s.SaveCharacter(bad).error() == Error::InvalidInput);
    bad = rec; bad.gold = -1;
    GS_CHECK(s.SaveCharacter(bad).error() == Error::InvalidInput);
    back = s.LoadCharacter(c1);
    GS_CHECK(back.ok() && back.value().inventory == rec.inventory);  // failed saves changed nothing
    CharacterRecord ghost = rec; ghost.id = c1 + 9999;
    GS_CHECK(s.SaveCharacter(ghost).error() == Error::NotFound);

    // stale snapshot (DB-side grant bumped data_version)
    h.bumpDataVersion(c1);
    CharacterRecord stale = rec; stale.gold = 1;
    GS_CHECK(s.SaveCharacter(stale).error() == Error::StaleSnapshot);
    GS_CHECK(Snapshot(s, c1).gold == 500);
    CharacterRecord fresh = Snapshot(s, c1);
    GS_CHECK(fresh.dataVersion == 1);
    GS_CHECK(s.SaveCharacter(fresh).ok());

    // gold
    GS_CHECK(s.AddGold(c1, 25).ok());
    GS_CHECK(Snapshot(s, c1).gold == 525);
    GS_CHECK(s.AddGold(c1, -526).error() == Error::InvalidInput);
    GS_CHECK(Snapshot(s, c1).gold == 525);
    GS_CHECK(s.AddGold(c1, -525).ok());
    GS_CHECK(s.AddGold(c1 + 9999, 1).error() == Error::NotFound);
    // AddGold is a DB-side grant: it must bump data_version so an older snapshot cannot overwrite it.
    {
        CharacterRecord before = Snapshot(s, c1);
        const int64_t gold0 = before.gold;
        GS_CHECK(s.AddGold(c1, 40).ok());
        before.gold = 0;  // a stale in-memory copy that would erase the grant
        GS_CHECK(s.SaveCharacter(before).error() == Error::StaleSnapshot);
        CharacterRecord after = Snapshot(s, c1);
        GS_CHECK(after.gold == gold0 + 40);
        GS_CHECK(after.dataVersion == before.dataVersion + 1);
        GS_CHECK(s.SaveCharacter(after).ok());  // reloaded copy saves fine
        GS_CHECK(s.AddGold(c1, -40).ok());
        const int64_t g = Snapshot(s, c1).gold;
        GS_CHECK(s.AddGold(c1, -(g + 1)).error() == Error::InvalidInput);          // below zero
        GS_CHECK(s.AddGold(c1, 0xffffffffLL - g + 1).error() == Error::InvalidInput); // above uint32
        GS_CHECK(s.AddGold(c1, INT64_MAX).error() == Error::InvalidInput);           // overflow input
        GS_CHECK(s.AddGold(c1, INT64_MIN).error() == Error::InvalidInput);
        GS_CHECK(Snapshot(s, c1).gold == g);
    }

    // ---- guilds ----
    auto acc2 = s.CreateAccount("Bob_22", "secret2");
    GS_CHECK(acc2.ok());
    const AccountId b2 = acc2 ? acc2.value() : 0;
    CharacterId m[4] = {};
    const char* names[4] = {"Mem0", "Mem1", "Mem2", "Mem3"};
    for (int i = 0; i < 4; i++) {
        auto r = s.CreateCharacter(b2, names[i], 1);
        GS_CHECK(r.ok());
        m[i] = r ? r.value() : 0;
    }
    auto gr = s.CreateGuild(c1, "Knights");
    GS_CHECK(gr.ok());
    const GuildId g = gr ? gr.value() : 0;
    GS_CHECK(s.CreateGuild(m[0], "kNIGHTS").error() == Error::NameTaken);
    GS_CHECK(s.CreateGuild(c1, "Other").error() == Error::AlreadyInGuild);
    GS_CHECK(s.CreateGuild(c1 + 9999, "Ghosts").error() == Error::ForeignKey);
    GS_CHECK(s.CreateGuild(m[0], "x").error() == Error::InvalidInput);
    GS_CHECK(s.CreateGuild(m[0], "bad-name").error() == Error::InvalidInput);
    auto fg = s.FindGuildByCharacter(c1);
    GS_CHECK(fg.ok() && fg.value() == g);
    GS_CHECK(s.FindGuildByCharacter(m[0]).error() == Error::NotInGuild);

    GS_CHECK(s.AddGuildMember(g, m[0], 3).ok());
    GS_CHECK(s.AddGuildMember(g, m[0], 3).error() == Error::AlreadyInGuild);
    GS_CHECK(s.AddGuildMember(g, m[1], 3).ok());
    GS_CHECK(s.AddGuildMember(g, m[2], 3).error() == Error::GuildFull);
    GS_CHECK(s.AddGuildMember(g + 9999, m[2], 3).error() == Error::NotFound);
    GS_CHECK(s.AddGuildMember(g, c1 + 9999, 10).error() == Error::ForeignKey);

    GS_CHECK(s.SetGuildRank(g, m[1], GuildRank::Officer).ok());
    GS_CHECK(s.SetGuildRank(g, c1, GuildRank::Member).error() == Error::InvalidInput);
    GS_CHECK(s.SetGuildRank(g, m[0], GuildRank::Leader).error() == Error::InvalidInput);
    GS_CHECK(s.SetGuildRank(g, m[2], GuildRank::Officer).error() == Error::NotInGuild);

    auto gl = s.LoadGuild(g);
    GS_CHECK(gl.ok() && gl.value().name == "Knights" && gl.value().leaderId == c1 && gl.value().members.size() == 3);
    if (gl && gl.value().members.size() == 3) {
        const auto& mm = gl.value().members;  // rank desc, then id
        GS_CHECK(mm[0].characterId == c1 && mm[0].rank == GuildRank::Leader && mm[0].name == "Hero");
        GS_CHECK(mm[1].characterId == m[1] && mm[1].rank == GuildRank::Officer);
        GS_CHECK(mm[2].characterId == m[0] && mm[2].rank == GuildRank::Member);
    }
    GS_CHECK(s.LoadGuild(g + 9999).error() == Error::NotFound);

    GS_CHECK(s.TransferGuildLeader(g, m[2]).error() == Error::NotInGuild);
    GS_CHECK(s.TransferGuildLeader(g, m[0]).ok());
    GS_CHECK(s.TransferGuildLeader(g, m[0]).ok());  // already leader: no-op
    gl = s.LoadGuild(g);
    GS_CHECK(gl.ok() && gl.value().leaderId == m[0]);
    if (gl && gl.value().members.size() == 3) {
        GS_CHECK(gl.value().members[0].characterId == m[0] && gl.value().members[0].rank == GuildRank::Leader);
        GS_CHECK(gl.value().members[1].rank == GuildRank::Officer && gl.value().members[2].rank == GuildRank::Officer);
    }

    GS_CHECK(s.RemoveGuildMember(g, m[1]).ok());
    GS_CHECK(s.RemoveGuildMember(g, m[1]).error() == Error::NotInGuild);
    GS_CHECK(s.RemoveGuildMember(g + 9999, c1).error() == Error::NotInGuild);
    GS_CHECK(s.RemoveGuildMember(g, m[0]).ok());  // leader leaves: disband
    GS_CHECK(s.LoadGuild(g).error() == Error::NotFound);
    GS_CHECK(s.FindGuildByCharacter(c1).error() == Error::NotInGuild);
    GS_CHECK(s.CreateGuild(m[3], "Knights").ok());  // name free again

    // ---- save + create guild atomically ----
    CharacterRecord paid = Snapshot(s, c1);
    GS_CHECK(s.AddGold(c1, 1000).ok());
    paid = Snapshot(s, c1);
    paid.gold -= 300;
    GS_CHECK(s.SaveCharacterAndCreateGuild(paid, "KNIGHTS").error() == Error::NameTaken);
    GS_CHECK(Snapshot(s, c1).gold == 1000);  // save rolled back too
    GS_CHECK(s.SaveCharacterAndCreateGuild(paid, "?").error() == Error::InvalidInput);
    GS_CHECK(Snapshot(s, c1).gold == 1000);
    CharacterRecord badPaid = paid; badPaid.level = 0;
    GS_CHECK(s.SaveCharacterAndCreateGuild(badPaid, "Paladins").error() == Error::InvalidInput);
    h.bumpDataVersion(c1);
    GS_CHECK(s.SaveCharacterAndCreateGuild(paid, "Paladins").error() == Error::StaleSnapshot);
    GS_CHECK(s.FindGuildByCharacter(c1).error() == Error::NotInGuild);
    paid = Snapshot(s, c1);
    paid.gold -= 300;
    auto pg = s.SaveCharacterAndCreateGuild(paid, "Paladins");
    GS_CHECK(pg.ok());
    GS_CHECK(Snapshot(s, c1).gold == 700);
    auto pgl = pg ? s.LoadGuild(pg.value()) : Result<GuildRecord>(Error::NotFound);
    GS_CHECK(pgl.ok() && pgl.value().leaderId == c1 && pgl.value().members.size() == 1);
    paid = Snapshot(s, c1);
    paid.gold -= 300;
    GS_CHECK(s.SaveCharacterAndCreateGuild(paid, "Templars").error() == Error::AlreadyInGuild);
    GS_CHECK(Snapshot(s, c1).gold == 700);
    CharacterRecord ghost2 = paid; ghost2.id = c1 + 9999;
    GS_CHECK(s.SaveCharacterAndCreateGuild(ghost2, "Templars").error() == Error::NotFound);

    // ---- concurrency (two connections) ----
    if (h.second) {
        IGameStore& t = *h.second;
        auto acc3 = s.CreateAccount("Racer", "secret3");
        GS_CHECK(acc3.ok());
        const AccountId r3 = acc3 ? acc3.value() : 0;
        for (int round = 0; round < 10; round++) {
            const std::string p = "R" + std::to_string(round) + "_";
            auto lead = s.CreateCharacter(r3, p + "L", 0);
            auto x = s.CreateCharacter(r3, p + "X", 0);
            auto y = s.CreateCharacter(r3, p + "Y", 0);
            GS_CHECK(lead.ok() && x.ok() && y.ok());
            if (!lead || !x || !y) break;
            auto rg = s.CreateGuild(lead.value(), "G" + p);
            GS_CHECK(rg.ok());
            if (!rg) break;
            Error ex = Error::Io, ey = Error::Io;
            Race([&] { ex = s.AddGuildMember(rg.value(), x.value(), 2).error(); },
                 [&] { ey = t.AddGuildMember(rg.value(), y.value(), 2).error(); });
            const bool oneWins = (ex == Error::Ok && ey == Error::GuildFull) || (ex == Error::GuildFull && ey == Error::Ok);
            GS_CHECK(oneWins);
            if (!oneWins) std::printf("  round %d: %s / %s\n", round, ToString(ex), ToString(ey));
            auto rl = s.LoadGuild(rg.value());
            GS_CHECK(rl.ok() && rl.value().members.size() == 2);

            Error na = Error::Io, nb = Error::Io;
            const std::string nm = "Dup" + std::to_string(round);
            std::string upper = nm;
            for (auto& ch : upper) ch = char(std::toupper(static_cast<unsigned char>(ch)));
            Race([&] { na = s.CreateCharacter(r3, nm, 0).error(); }, [&] { nb = t.CreateCharacter(r3, upper, 0).error(); });
            GS_CHECK((na == Error::Ok && nb == Error::NameTaken) || (na == Error::NameTaken && nb == Error::Ok));

            auto ca = s.CreateCharacter(r3, p + "A", 0);
            auto cb = s.CreateCharacter(r3, p + "B", 0);
            GS_CHECK(ca.ok() && cb.ok());
            if (!ca || !cb) break;
            Error ga = Error::Io, gb = Error::Io;
            const std::string gn = "Gd" + std::to_string(round);
            std::string glow = gn;
            for (auto& ch : glow) ch = char(std::tolower(static_cast<unsigned char>(ch)));
            Race([&] { ga = s.CreateGuild(ca.value(), gn).error(); }, [&] { gb = t.CreateGuild(cb.value(), glow).error(); });
            GS_CHECK((ga == Error::Ok && gb == Error::NameTaken) || (ga == Error::NameTaken && gb == Error::Ok));
        }
    }
}

} // namespace gs_contract
