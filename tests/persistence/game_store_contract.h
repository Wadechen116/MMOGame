#pragma once
// IGameStore contract shared by every backend test (owner: Claude). Same calls, same expected errors.
#include <cstdint>
#include "Crypto.h"
#include "GameStore.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <functional>
#include <limits>
#include <string>
#include <vector>
#include <chrono>
#include <thread>

namespace gs_contract {

using namespace mmo::persist;

inline int g_pass = 0, g_fail = 0;
#define GS_CHECK(c) do { if (c) ++gs_contract::g_pass; else { ++gs_contract::g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

// Slow-statement fence case: lease TTL vs trigger sleep (the trigger sleeps 3x the TTL).
constexpr uint32_t kSlowLeaseTtlMs = 400;
constexpr int kSlowTriggerMs = 1200;

struct Hooks {
    // Bumps characters.data_version of a character directly in the DB (simulates a WorldStore grant).
    std::function<void(CharacterId)> bumpDataVersion;
    // Optional second store on the same database, separate connection (concurrency checks). May be null.
    IGameStore* second = nullptr;
    // Optional second store used only by the character lease race (may be set where `second` is not).
    IGameStore* leaseSecond = nullptr;
    // Installs (true) / removes (false) a characters BEFORE UPDATE trigger that sleeps kSlowTriggerMs on `s`'s
    // connection (fence re-check before COMMIT). Optional.
    std::function<void(bool)> slowCharacterUpdates;
    // Optional: the next n fenced writes of `s` that COMMIT report Io anyway (lost COMMIT reply fault injection).
    std::function<void(int)> dropCommitReplies;
    // Optional (handoff tickets): runs one raw SQL statement on the same database (separate or same connection);
    // returns false on error. The statements used are portable between SQLite and PostgreSQL.
    std::function<bool(const std::string&)> execSql;
    // Optional: every transfer_tickets row rendered as one string (blobs / bytea as lowercase hex), for the
    // "secret never stored" scan and row counts.
    std::function<std::vector<std::string>()> ticketRows;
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

inline void RunLeases(IGameStore& s, const Hooks& h);
inline void RunOps(IGameStore& s, const Hooks& h);
inline void RunLookups(IGameStore& s);
inline void RunTransfer(IGameStore& s, const Hooks& h);
inline void RunTickets(IGameStore& s, const Hooks& h);
inline void RunClaimedReacquire(IGameStore& s);

inline void Run(IGameStore& s, const Hooks& h)
{
    GS_CHECK(s.SchemaVersion() == 15);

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
    RunLeases(s, h);
    RunOps(s, h);
    RunLookups(s);
    RunTransfer(s, h);
    RunTickets(s, h);
    RunClaimedReacquire(s);
}

// Read-only character directory: same validation + case-insensitive rule as CreateCharacter.
inline void RunLookups(IGameStore& s)
{
    auto acc = s.CreateAccount("lookup_acct", "secret1");
    GS_CHECK(acc.ok());
    if (!acc) return;
    auto c1 = s.CreateCharacter(acc.value(), "LkMixed_Case", 1);
    auto c2 = s.CreateCharacter(acc.value(), "lk2", 2);
    GS_CHECK(c1.ok() && c2.ok());
    if (!c1 || !c2) return;
    for (const char* n : {"LkMixed_Case", "lkmixed_case", "LKMIXED_CASE"}) {
        auto r = s.LookupCharacterIdByName(n);
        GS_CHECK(r.ok() && r.value().found && r.value().characterId == c1.value());
        GS_CHECK(s.CreateCharacter(acc.value(), n, 1).error() == Error::NameTaken);  // same rule as create
    }
    auto r2 = s.LookupCharacterIdByName("LK2");
    GS_CHECK(r2.ok() && r2.value().found && r2.value().characterId == c2.value());
    auto miss = s.LookupCharacterIdByName("NoSuchHero");
    GS_CHECK(miss.ok() && !miss.value().found && miss.value().characterId == 0);
    auto prefix = s.LookupCharacterIdByName("LkMixed");  // exact match only
    GS_CHECK(prefix.ok() && !prefix.value().found);
    // Invalid names: exactly the names CreateCharacter refuses with InvalidInput.
    for (const std::string& n : {std::string(""), std::string("H"), std::string(16, 'a'), std::string("bad name"),
                                 std::string("x'; --"), std::string("Lk%"), std::string("Lk_\xc3\xa9"),
                                 std::string("lk2\0", 4), std::string(" lk2")}) {
        GS_CHECK(s.LookupCharacterIdByName(n).error() == Error::InvalidInput);
        GS_CHECK(s.CreateCharacter(acc.value(), n, 1).error() == Error::InvalidInput);
    }
    auto max15 = s.LookupCharacterIdByName(std::string(15, 'z'));
    GS_CHECK(max15.ok() && !max15.value().found);

    // Batch: missing ids omitted, duplicates collapse, ascending id order, stored spelling.
    const CharacterId a = c1.value(), b = c2.value();
    auto names = s.LookupCharacterNames({b, a + b + 100000, a, b});
    GS_CHECK(names.ok() && names.value().size() == 2);
    if (names.ok() && names.value().size() == 2) {
        const auto& v = names.value();
        const bool aFirst = a < b;
        GS_CHECK(v[aFirst ? 0 : 1].id == a && v[aFirst ? 0 : 1].name == "LkMixed_Case");
        GS_CHECK(v[aFirst ? 1 : 0].id == b && v[aFirst ? 1 : 0].name == "lk2");
    }
    auto empty = s.LookupCharacterNames({});
    GS_CHECK(empty.ok() && empty.value().empty());
    auto none = s.LookupCharacterNames({a + b + 100000});
    GS_CHECK(none.ok() && none.value().empty());
    std::vector<CharacterId> max(kMaxCharacterNameLookup, a);
    max.back() = b;
    auto full = s.LookupCharacterNames(max);
    GS_CHECK(full.ok() && full.value().size() == 2);
    max.push_back(a);
    GS_CHECK(s.LookupCharacterNames(max).error() == Error::InvalidInput);  // > 64
    GS_CHECK(s.LookupCharacterNames({a, 0}).error() == Error::InvalidInput);
    GS_CHECK(s.LookupCharacterNames({-1}).error() == Error::InvalidInput);
    GS_CHECK(s.LookupCharacterNames({INT64_MIN}).error() == Error::InvalidInput);
    auto big = s.LookupCharacterNames({INT64_MAX});  // largest representable id: valid, just absent
    GS_CHECK(big.ok() && big.value().empty());
}

// Character leases (schema v5): one writer (node, boot, epoch) per character, judged by the DB clock.
inline void RunLeases(IGameStore& s, const Hooks& h)
{
    using mmo::store::NodeIdentity;
    auto sleepMs = [](int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); };
    const NodeIdentity A{1, 0x1111}, A2{1, 0x2222}, B{2, 0x3333};
    auto acc = s.CreateAccount("LeaseAcct", "secret9");
    GS_CHECK(acc.ok());
    if (!acc) return;
    auto cr = s.CreateCharacter(acc.value(), "Leasy", 1);
    GS_CHECK(cr.ok());
    if (!cr) return;
    const CharacterId c = cr.value();
    auto fenceOf = [c](const NodeIdentity& o, uint64_t e) { CharacterFence f; f.characterId = c; f.owner = o; f.epoch = e; return f; };

    // ---- input validation
    GS_CHECK(s.AcquireCharacterLease(c, A, 0).error() == Error::InvalidInput);
    GS_CHECK(s.AcquireCharacterLease(c, A, kMaxCharacterLeaseTtlMs + 1).error() == Error::InvalidInput);
    GS_CHECK(s.AcquireCharacterLease(c, NodeIdentity{0, 1}, 1000).error() == Error::InvalidInput);
    GS_CHECK(s.AcquireCharacterLease(c, NodeIdentity{1, 0}, 1000).error() == Error::InvalidInput);
    GS_CHECK(s.AcquireCharacterLease(c + 99999, A, 1000).error() == Error::NotFound);
    GS_CHECK(s.RenewCharacterLease(fenceOf(A, 0), 1000).error() == Error::InvalidInput);
    // No lease yet: fenced writes refused, nothing written.
    CharacterRecord base = Snapshot(s, c);
    CharacterRecord w = base;
    w.level = 7;
    GS_CHECK(s.SaveCharacter(w, fenceOf(A, 1)).error() == Error::NotOwner);
    GS_CHECK(Snapshot(s, c).level == base.level);

    // ---- acquire: new lease epoch 1; same node+boot keeps it; another owner is refused while valid
    auto la = s.AcquireCharacterLease(c, A, 30000);
    GS_CHECK(la.ok() && la.value().epoch == 1 && la.value().expiresAtMs > la.value().dbNowMs);
    auto la2 = s.AcquireCharacterLease(c, A, 30000);
    GS_CHECK(la2.ok() && la2.value().epoch == 1);
    GS_CHECK(s.AcquireCharacterLease(c, B, 30000).error() == Error::LeaseHeld);
    GS_CHECK(s.AcquireCharacterLease(c, A2, 30000).error() == Error::LeaseHeld);  // same node, other boot
    const CharacterFence fA = fenceOf(A, 1);

    // ---- fenced save: owner ok; wrong epoch / other owner refused; record id must match the fence
    GS_CHECK(s.SaveCharacter(w, fA).ok());
    GS_CHECK(Snapshot(s, c).level == 7);
    CharacterRecord w2 = Snapshot(s, c);
    w2.level = 8;
    GS_CHECK(s.SaveCharacter(w2, fenceOf(A, 2)).error() == Error::NotOwner);
    GS_CHECK(s.SaveCharacter(w2, fenceOf(B, 1)).error() == Error::NotOwner);
    CharacterFence other = fA;
    other.characterId = c + 1;
    GS_CHECK(s.SaveCharacter(w2, other).error() == Error::InvalidInput);
    GS_CHECK(Snapshot(s, c).level == 7);
    // data_version fencing still applies under a valid lease.
    if (h.bumpDataVersion) {
        h.bumpDataVersion(c);
        GS_CHECK(s.SaveCharacter(w2, fA).error() == Error::StaleSnapshot);
        GS_CHECK(Snapshot(s, c).level == 7);
        w2 = Snapshot(s, c);
        w2.level = 8;
    }
    GS_CHECK(s.SaveCharacter(w2, fA).ok());
    auto renewed = s.RenewCharacterLease(fA, 30000);
    GS_CHECK(renewed.ok() && renewed.value().epoch == 1);
    GS_CHECK(s.RenewCharacterLease(fenceOf(B, 1), 30000).error() == Error::NotOwner);

    // ---- fenced guild create: refused without the lease (nothing written), ok with it
    CharacterRecord g = Snapshot(s, c);
    g.gold = 0;
    GS_CHECK(s.SaveCharacterAndCreateGuild(g, "LeaseGuild", fenceOf(B, 1)).error() == Error::NotOwner);
    GS_CHECK(s.FindGuildByCharacter(c).error() == Error::NotInGuild);
    auto gc = s.SaveCharacterAndCreateGuild(g, "LeaseGuild", fA);
    GS_CHECK(gc.ok());
    if (gc) GS_CHECK(s.RemoveGuildMember(gc.value(), c).ok());

    // ---- release, then another node takes over with epoch+1; the zombie (old epoch) is refused everywhere
    GS_CHECK(s.ReleaseCharacterLease(fenceOf(B, 1)).error() == Error::NotOwner);
    GS_CHECK(s.ReleaseCharacterLease(fA).ok());
    GS_CHECK(s.SaveCharacter(Snapshot(s, c), fA).error() == Error::LeaseExpired);  // released = expired now
    auto lb = s.AcquireCharacterLease(c, B, 30000);
    GS_CHECK(lb.ok() && lb.value().epoch == 2);
    const CharacterFence fB = fenceOf(B, 2);
    const CharacterRecord beforeZombie = Snapshot(s, c);
    CharacterRecord zombie = beforeZombie;
    zombie.level = 99;
    zombie.gold = 12345;
    GS_CHECK(s.SaveCharacter(zombie, fA).error() == Error::NotOwner);
    GS_CHECK(s.SaveCharacterAndCreateGuild(zombie, "ZombieG", fA).error() == Error::NotOwner);
    GS_CHECK(s.RenewCharacterLease(fA, 30000).error() == Error::NotOwner);
    GS_CHECK(s.ReleaseCharacterLease(fA).error() == Error::NotOwner);
    {
        const CharacterRecord after = Snapshot(s, c);
        GS_CHECK(after.level == beforeZombie.level && after.gold == beforeZombie.gold &&
                 after.dataVersion == beforeZombie.dataVersion);
        GS_CHECK(s.FindGuildByCharacter(c).error() == Error::NotInGuild);
    }
    GS_CHECK(s.AcquireCharacterLease(c, A, 30000).error() == Error::LeaseHeld);

    // ---- expiry by the DB clock: save refused, renew never revives, the next acquire is a takeover (epoch+1)
    // TTL and wait keep a wide margin (a 1 ms TTL could already expire inside the renew transaction under parallel
    // ASan load and be refused by the renew's own final check): renew for 300 ms, then wait 900 ms.
    GS_CHECK(s.RenewCharacterLease(fB, 300).ok());
    sleepMs(900);
    CharacterRecord late = Snapshot(s, c);
    late.level = 55;
    GS_CHECK(s.SaveCharacter(late, fB).error() == Error::LeaseExpired);
    GS_CHECK(Snapshot(s, c).level == beforeZombie.level);
    GS_CHECK(s.RenewCharacterLease(fB, 30000).error() == Error::LeaseExpired);
    GS_CHECK(s.SaveCharacter(late, fB).error() == Error::LeaseExpired);  // still expired: renew did not revive it
    auto lb2 = s.AcquireCharacterLease(c, B, 30000);                    // same owner after expiry: new epoch
    GS_CHECK(lb2.ok() && lb2.value().epoch == 3);
    GS_CHECK(s.SaveCharacter(late, fB).error() == Error::NotOwner);     // old epoch
    GS_CHECK(s.SaveCharacter(late, fenceOf(B, 3)).ok());
    GS_CHECK(s.ReleaseCharacterLease(fenceOf(B, 3)).ok());
    GS_CHECK(s.ReleaseCharacterLease(fenceOf(B, 3)).ok());  // idempotent for the owner
    auto la3 = s.AcquireCharacterLease(c, A, 30000);
    GS_CHECK(la3.ok() && la3.value().epoch == 4);
    // The legacy unfenced save is unchanged (single-process use).
    CharacterRecord legacy = Snapshot(s, c);
    legacy.level = 9;
    GS_CHECK(s.SaveCharacter(legacy).ok());

    // ---- final fence check before COMMIT: a slow statement outlives the lease -> LeaseExpired, nothing written
    if (h.slowCharacterUpdates) {
        auto sc = s.CreateCharacter(acc.value(), "Slowpoke", 1);
        GS_CHECK(sc.ok());
        if (sc) {
            const CharacterId id = sc.value();
            // Lease TTL kSlowLeaseTtlMs < trigger sleep kSlowTriggerMs with a wide margin: the lease is valid at
            // the first check (acquire + snapshot take far less than the TTL even under parallel ASan load) and
            // certainly expired after the trigger, at the final check right before COMMIT.
            auto l = s.AcquireCharacterLease(id, A, kSlowLeaseTtlMs);
            GS_CHECK(l.ok());
            CharacterFence f;
            f.characterId = id; f.owner = A; f.epoch = l ? l.value().epoch : 1;
            const CharacterRecord before = Snapshot(s, id);
            CharacterRecord w3 = before;
            w3.level = before.level + 5; w3.exp = before.exp + 77; w3.gold = before.gold + 500; w3.hp = before.hp + 1;
            w3.inventory.push_back({3, 7, 2});
            h.slowCharacterUpdates(true);
            const Error es = s.SaveCharacter(w3, f).error();
            h.slowCharacterUpdates(false);
            GS_CHECK(es == Error::LeaseExpired);
            if (es != Error::LeaseExpired) std::printf("  slow save: %s\n", ToString(es));
            auto unchanged = [&] {
                const CharacterRecord a2 = Snapshot(s, id);
                return a2.level == before.level && a2.exp == before.exp && a2.gold == before.gold && a2.hp == before.hp &&
                       a2.inventory.size() == before.inventory.size() && a2.dataVersion == before.dataVersion;
            };
            GS_CHECK(unchanged());
            // Save + guild create: fresh lease, the trigger again outlives it.
            auto l2 = s.AcquireCharacterLease(id, A, kSlowLeaseTtlMs);
            GS_CHECK(l2.ok());
            if (l2) f.epoch = l2.value().epoch;
            h.slowCharacterUpdates(true);
            const Error eg = s.SaveCharacterAndCreateGuild(w3, "SlowGuild", f).error();
            h.slowCharacterUpdates(false);
            GS_CHECK(eg == Error::LeaseExpired);
            if (eg != Error::LeaseExpired) std::printf("  slow guild create: %s\n", ToString(eg));
            GS_CHECK(unchanged());
            GS_CHECK(s.FindGuildByCharacter(id).error() == Error::NotInGuild);
            // Without the trigger the same fenced save succeeds under a fresh lease (trigger cleaned up).
            auto l3 = s.AcquireCharacterLease(id, A, 30000);
            GS_CHECK(l3.ok());
            if (l3) f.epoch = l3.value().epoch;
            GS_CHECK(s.SaveCharacter(w3, f).ok());
            GS_CHECK(s.ReleaseCharacterLease(f).ok());
        }
    }

    // ---- fenced guild join / leave: a zombie (expired epoch 1, taken over with epoch 2) changes no membership
    {
        auto leader = s.CreateCharacter(acc.value(), "GLeader", 1);
        auto joiner = s.CreateCharacter(acc.value(), "GJoiner", 1);
        GS_CHECK(leader.ok() && joiner.ok());
        if (leader && joiner) {
            auto gid = s.CreateGuild(leader.value(), "FenceGuild");
            GS_CHECK(gid.ok());
            const CharacterId j = joiner.value();
            // 1 ms is shorter than a PG round trip: the grant's final fresh-clock check would refuse it (Io).
            auto la1 = s.AcquireCharacterLease(j, A, 100);
            GS_CHECK(la1.ok() && la1.value().epoch == 1);
            CharacterFence fa;
            fa.characterId = j; fa.owner = A; fa.epoch = 1;
            sleepMs(150);
            if (gid) {
                const GuildId g = gid.value();
                GS_CHECK(s.AddGuildMember(g, j, 50, fa).error() == Error::LeaseExpired);  // expired, not taken over yet
                GS_CHECK(s.FindGuildByCharacter(j).error() == Error::NotInGuild);
                auto lb3 = s.AcquireCharacterLease(j, B, 30000);
                GS_CHECK(lb3.ok() && lb3.value().epoch == 2);
                CharacterFence fb;
                fb.characterId = j; fb.owner = B; fb.epoch = 2;
                GS_CHECK(s.AddGuildMember(g, j, 50, fa).error() == Error::NotOwner);
                GS_CHECK(s.FindGuildByCharacter(j).error() == Error::NotInGuild);
                CharacterFence wrongId = fb;
                wrongId.characterId = leader.value();
                GS_CHECK(s.AddGuildMember(g, j, 50, wrongId).error() == Error::InvalidInput);
                GS_CHECK(s.AddGuildMember(g, j, 50, fb).ok());  // the real owner joins
                GS_CHECK(s.RemoveGuildMember(g, j, fa).error() == Error::NotOwner);
                auto fg = s.FindGuildByCharacter(j);
                GS_CHECK(fg.ok() && fg.value() == g);
                GS_CHECK(s.RemoveGuildMember(g, j, fb).ok());
                GS_CHECK(s.FindGuildByCharacter(j).error() == Error::NotInGuild);
            }
        }
    }

    // ---- fenced SetGuildRank / TransferGuildLeader: the actor's lease must be ours and valid; refusals change nothing
    {
        auto boss = s.CreateCharacter(acc.value(), "RkBoss", 1);
        auto mate = s.CreateCharacter(acc.value(), "RkMate", 1);
        GS_CHECK(boss.ok() && mate.ok());
        auto gid = boss ? s.CreateGuild(boss.value(), "RankFence") : Result<GuildId>(Error::Io);
        GS_CHECK(gid.ok());
        if (boss && mate && gid) {
            const GuildId g = gid.value();
            const CharacterId bo = boss.value(), mt = mate.value();
            GS_CHECK(s.AddGuildMember(g, mt, 50).ok());
            auto rankOf = [&](CharacterId id) {
                auto gr = s.LoadGuild(g);
                if (gr) for (const auto& m : gr.value().members) if (m.characterId == id) return int(m.rank);
                return -1;
            };
            auto leaderOf = [&] { auto gr = s.LoadGuild(g); return gr ? gr.value().leaderId : CharacterId(0); };
            auto lA = s.AcquireCharacterLease(bo, A, 30000);
            GS_CHECK(lA.ok());
            CharacterFence fo;
            fo.characterId = bo; fo.owner = A; fo.epoch = lA ? lA.value().epoch : 1;
            // Foreign owner / wrong epoch: NotOwner, no change.
            CharacterFence foreign = fo;
            foreign.owner = B;
            CharacterFence wrongEpoch = fo;
            wrongEpoch.epoch = fo.epoch + 1;
            GS_CHECK(s.SetGuildRank(g, mt, GuildRank::Officer, foreign).error() == Error::NotOwner);
            GS_CHECK(s.SetGuildRank(g, mt, GuildRank::Officer, wrongEpoch).error() == Error::NotOwner);
            GS_CHECK(s.TransferGuildLeader(g, mt, foreign).error() == Error::NotOwner);
            GS_CHECK(rankOf(mt) == int(GuildRank::Member) && rankOf(bo) == int(GuildRank::Leader) && leaderOf() == bo);
            // Unknown actor / invalid fence.
            CharacterFence ghost = fo;
            ghost.characterId = bo + 99999;
            GS_CHECK(s.SetGuildRank(g, mt, GuildRank::Officer, ghost).error() == Error::ForeignKey);
            CharacterFence zero = fo;
            zero.epoch = 0;
            GS_CHECK(s.TransferGuildLeader(g, mt, zero).error() == Error::InvalidInput);
            // Valid lease: success; guild rules still apply under the fence.
            GS_CHECK(s.SetGuildRank(g, mt, GuildRank::Officer, fo).ok());
            GS_CHECK(rankOf(mt) == int(GuildRank::Officer));
            GS_CHECK(s.SetGuildRank(g, bo, GuildRank::Member, fo).error() == Error::NotAuthorized);  // own rank
            GS_CHECK(s.SetGuildRank(g, bo + 99999, GuildRank::Member, fo).error() == Error::NotInGuild);
            GS_CHECK(s.SetGuildRank(g, mt, GuildRank::Member, fo).ok());
            GS_CHECK(rankOf(mt) == int(GuildRank::Member));
            // Expired lease (TTL 300 ms, wait 900 ms): LeaseExpired, no change.
            GS_CHECK(s.RenewCharacterLease(fo, 300).ok());
            sleepMs(900);
            GS_CHECK(s.SetGuildRank(g, mt, GuildRank::Officer, fo).error() == Error::LeaseExpired);
            GS_CHECK(s.TransferGuildLeader(g, mt, fo).error() == Error::LeaseExpired);
            GS_CHECK(rankOf(mt) == int(GuildRank::Member) && rankOf(bo) == int(GuildRank::Leader) && leaderOf() == bo);
            // Taken over by B (epoch+1): the zombie A is NotOwner; B transfers leadership.
            auto lB = s.AcquireCharacterLease(bo, B, 30000);
            GS_CHECK(lB.ok() && lA && lB.value().epoch == lA.value().epoch + 1);
            GS_CHECK(s.TransferGuildLeader(g, mt, fo).error() == Error::NotOwner);
            GS_CHECK(leaderOf() == bo);
            CharacterFence fb;
            fb.characterId = bo; fb.owner = B; fb.epoch = lB ? lB.value().epoch : 2;
            GS_CHECK(s.TransferGuildLeader(g, mt, fb).ok());
            GS_CHECK(leaderOf() == mt && rankOf(mt) == int(GuildRank::Leader) && rankOf(bo) == int(GuildRank::Officer));
            GS_CHECK(s.ReleaseCharacterLease(fb).ok());
        }
    }

    // ---- fenced guild actor authorization: only the CURRENT durable leader may set ranks / transfer; stale or
    //      unprivileged actors (former leader, officer, member, non-member) are refused with no partial mutation
    {
        const char* names[] = {"AzLead", "AzB", "AzC", "AzOff", "AzOut"};
        CharacterId c[5] = {};
        bool made = true;
        for (int i = 0; i < 5; i++) {
            auto r = s.CreateCharacter(acc.value(), names[i], 1);
            GS_CHECK(r.ok());
            if (r) c[i] = r.value(); else made = false;
        }
        auto gid = made ? s.CreateGuild(c[0], "AuthzGuild") : Result<GuildId>(Error::Io);
        GS_CHECK(gid.ok());
        if (made && gid) {
            const GuildId g = gid.value();
            const CharacterId L = c[0], Bm = c[1], Cm = c[2], Of = c[3], Out = c[4];
            GS_CHECK(s.AddGuildMember(g, Bm, 50).ok() && s.AddGuildMember(g, Cm, 50).ok() && s.AddGuildMember(g, Of, 50).ok());
            GS_CHECK(s.SetGuildRank(g, Of, GuildRank::Officer).ok());
            CharacterFence fx[5];
            for (int i = 0; i < 5; i++) {
                auto l = s.AcquireCharacterLease(c[i], A, 30000);
                GS_CHECK(l.ok());
                fx[i].characterId = c[i]; fx[i].owner = A; fx[i].epoch = l ? l.value().epoch : 1;
            }
            auto snap = [&] {
                std::string out;
                auto gr = s.LoadGuild(g);
                if (!gr) return std::string("ERR");
                out = std::to_string(gr.value().leaderId);
                for (const auto& m : gr.value().members) out += "," + std::to_string(m.characterId) + ":" + std::to_string(int(m.rank));
                return out;
            };
            auto leaderOf = [&] { auto gr = s.LoadGuild(g); return gr ? gr.value().leaderId : CharacterId(0); };
            // Officer cannot set ranks or transfer; member cannot either; non-member refused. Nothing changes.
            std::string before = snap();
            GS_CHECK(s.SetGuildRank(g, Bm, GuildRank::Officer, fx[3]).error() == Error::NotAuthorized);
            GS_CHECK(s.SetGuildRank(g, Of, GuildRank::Member, fx[3]).error() == Error::NotAuthorized);  // own rank
            GS_CHECK(s.TransferGuildLeader(g, Of, fx[3]).error() == Error::NotAuthorized);
            GS_CHECK(s.SetGuildRank(g, Cm, GuildRank::Officer, fx[1]).error() == Error::NotAuthorized);
            GS_CHECK(s.TransferGuildLeader(g, Bm, fx[1]).error() == Error::NotAuthorized);
            GS_CHECK(s.SetGuildRank(g, Bm, GuildRank::Officer, fx[4]).error() == Error::NotAuthorized);
            GS_CHECK(s.TransferGuildLeader(g, Bm, fx[4]).error() == Error::NotAuthorized);
            GS_CHECK(s.TransferGuildLeader(g, Out, fx[4]).error() == Error::NotAuthorized);
            GS_CHECK(s.TransferGuildLeader(g + 99999, Bm, fx[0]).error() == Error::NotFound);
            GS_CHECK(snap() == before);
            // Leader rules: invalid rank, non-member target, own rank.
            GS_CHECK(s.SetGuildRank(g, Bm, GuildRank::Leader, fx[0]).error() == Error::InvalidInput);
            GS_CHECK(s.SetGuildRank(g, Out, GuildRank::Officer, fx[0]).error() == Error::NotInGuild);
            GS_CHECK(s.SetGuildRank(g, L, GuildRank::Officer, fx[0]).error() == Error::NotAuthorized);
            GS_CHECK(s.TransferGuildLeader(g, Out, fx[0]).error() == Error::NotInGuild);
            GS_CHECK(snap() == before);
            // Normal leader success.
            GS_CHECK(s.SetGuildRank(g, Cm, GuildRank::Officer, fx[0]).ok());
            GS_CHECK(s.SetGuildRank(g, Cm, GuildRank::Member, fx[0]).ok());
            GS_CHECK(snap() == before);
            // Reordered transfers: A->B commits, then a stale A->C (and A->A back) is refused.
            GS_CHECK(s.TransferGuildLeader(g, Bm, fx[0]).ok());
            GS_CHECK(leaderOf() == Bm);
            std::string afterAB = snap();
            GS_CHECK(s.TransferGuildLeader(g, Cm, fx[0]).error() == Error::NotAuthorized);
            GS_CHECK(s.TransferGuildLeader(g, L, fx[0]).error() == Error::NotAuthorized);  // transfer back
            GS_CHECK(s.SetGuildRank(g, Cm, GuildRank::Officer, fx[0]).error() == Error::NotAuthorized);
            GS_CHECK(s.SetGuildRank(g, Of, GuildRank::Member, fx[0]).error() == Error::NotAuthorized);
            GS_CHECK(snap() == afterAB);
            // Former leader is now an officer (demoted by the transfer): still refused even though a member.
            // The new leader works normally, including transferring back.
            GS_CHECK(s.SetGuildRank(g, Cm, GuildRank::Officer, fx[1]).ok());
            GS_CHECK(s.TransferGuildLeader(g, L, fx[1]).ok());
            GS_CHECK(leaderOf() == L);
            for (int i = 0; i < 5; i++) GS_CHECK(s.ReleaseCharacterLease(fx[i]).ok());
        }
    }

    // ---- fenced KickGuildMember (GAPS #3a): full actor x target matrix on durable ranks, in-tx; refusals change nothing
    {
        const char* names[] = {"KkLead", "KkOffA", "KkOffB", "KkMemA", "KkMemB", "KkOut"};
        CharacterId c[6] = {};
        bool made = true;
        for (int i = 0; i < 6; i++) {
            auto r = s.CreateCharacter(acc.value(), names[i], 1);
            GS_CHECK(r.ok());
            if (r) c[i] = r.value(); else made = false;
        }
        auto gid = made ? s.CreateGuild(c[0], "KickGuild") : Result<GuildId>(Error::Io);
        GS_CHECK(gid.ok());
        if (made && gid) {
            const GuildId g = gid.value();
            const CharacterId L = c[0], O1 = c[1], O2 = c[2], M1 = c[3], M2 = c[4], Out = c[5];
            for (CharacterId x : {O1, O2, M1, M2}) GS_CHECK(s.AddGuildMember(g, x, 50).ok());
            GS_CHECK(s.SetGuildRank(g, O1, GuildRank::Officer).ok() && s.SetGuildRank(g, O2, GuildRank::Officer).ok());
            CharacterFence fx[6];
            for (int i = 0; i < 6; i++) {
                auto l = s.AcquireCharacterLease(c[i], A, 30000);
                GS_CHECK(l.ok());
                fx[i].characterId = c[i]; fx[i].owner = A; fx[i].epoch = l ? l.value().epoch : 1;
            }
            auto snap = [&] {
                auto gr = s.LoadGuild(g);
                if (!gr) return std::string("ERR");
                std::string out = std::to_string(gr.value().leaderId);
                for (const auto& m : gr.value().members) out += "," + std::to_string(m.characterId) + ":" + std::to_string(int(m.rank));
                return out;
            };
            const std::string before = snap();
            // Members and non-members may not kick anyone.
            GS_CHECK(s.KickGuildMember(g, M2, fx[3]).error() == Error::NotAuthorized);
            GS_CHECK(s.KickGuildMember(g, O1, fx[3]).error() == Error::NotAuthorized);
            GS_CHECK(s.KickGuildMember(g, L, fx[3]).error() == Error::NotAuthorized);
            GS_CHECK(s.KickGuildMember(g, M1, fx[5]).error() == Error::NotAuthorized);
            GS_CHECK(s.KickGuildMember(g, Out, fx[5]).error() == Error::NotAuthorized);
            // Officers: not the leader, not another officer, not themselves.
            GS_CHECK(s.KickGuildMember(g, L, fx[1]).error() == Error::NotAuthorized);
            GS_CHECK(s.KickGuildMember(g, O2, fx[1]).error() == Error::NotAuthorized);
            GS_CHECK(s.KickGuildMember(g, O1, fx[1]).error() == Error::NotAuthorized);
            GS_CHECK(s.KickGuildMember(g, Out, fx[1]).error() == Error::NotInGuild);
            // Leader: not itself; non-member target; unknown guild; foreign fence; unknown actor; invalid fence.
            GS_CHECK(s.KickGuildMember(g, L, fx[0]).error() == Error::NotAuthorized);
            GS_CHECK(s.KickGuildMember(g, Out, fx[0]).error() == Error::NotInGuild);
            GS_CHECK(s.KickGuildMember(g + 99999, M1, fx[0]).error() == Error::NotFound);
            CharacterFence foreign = fx[0];
            foreign.owner = B;
            GS_CHECK(s.KickGuildMember(g, M1, foreign).error() == Error::NotOwner);
            CharacterFence ghost = fx[0];
            ghost.characterId = Out + 99999;
            GS_CHECK(s.KickGuildMember(g, M1, ghost).error() == Error::ForeignKey);
            CharacterFence zero = fx[0];
            zero.epoch = 0;
            GS_CHECK(s.KickGuildMember(g, M1, zero).error() == Error::InvalidInput);
            GS_CHECK(snap() == before);
            // Officer kicks a member; the kicked member is out, can no longer kick, and may re-join.
            GS_CHECK(s.KickGuildMember(g, M1, fx[1]).ok());
            GS_CHECK(s.FindGuildByCharacter(M1).error() == Error::NotInGuild);
            GS_CHECK(s.KickGuildMember(g, M1, fx[1]).error() == Error::NotInGuild);  // already gone
            GS_CHECK(s.AddGuildMember(g, M1, 50, fx[3]).ok());
            GS_CHECK(s.FindGuildByCharacter(M1).ok() && s.FindGuildByCharacter(M1).value() == g);
            // Leader kicks an officer and a member.
            GS_CHECK(s.KickGuildMember(g, O2, fx[0]).ok());
            GS_CHECK(s.KickGuildMember(g, M2, fx[0]).ok());
            GS_CHECK(s.FindGuildByCharacter(O2).error() == Error::NotInGuild && s.FindGuildByCharacter(M2).error() == Error::NotInGuild);
            // A demoted officer is refused against the durable rank (stale cache cannot help).
            GS_CHECK(s.SetGuildRank(g, O1, GuildRank::Member, fx[0]).ok());
            GS_CHECK(s.KickGuildMember(g, M1, fx[1]).error() == Error::NotAuthorized);
            // A former leader (after a transfer, now officer) may kick members only, the new leader may kick it.
            GS_CHECK(s.TransferGuildLeader(g, M1, fx[0]).ok());
            GS_CHECK(s.KickGuildMember(g, M1, fx[0]).error() == Error::NotAuthorized);
            GS_CHECK(s.KickGuildMember(g, O1, fx[0]).ok());
            GS_CHECK(s.KickGuildMember(g, L, fx[3]).ok());
            auto gr = s.LoadGuild(g);
            GS_CHECK(gr.ok() && gr.value().leaderId == M1 && gr.value().members.size() == 1);
            // Expired actor lease: LeaseExpired, no change.
            GS_CHECK(s.AddGuildMember(g, M2, 50, fx[4]).ok());
            GS_CHECK(s.RenewCharacterLease(fx[3], 300).ok());
            sleepMs(900);
            GS_CHECK(s.KickGuildMember(g, M2, fx[3]).error() == Error::LeaseExpired);
            GS_CHECK(s.FindGuildByCharacter(M2).ok());
            for (int i = 0; i < 6; i++) (void)s.ReleaseCharacterLease(fx[i]);
        }
    }

    // ---- two connections race Acquire: exactly one owner, the other sees LeaseHeld
    if (IGameStore* second = h.leaseSecond ? h.leaseSecond : h.second) {
        IGameStore& t = *second;
        for (int round = 0; round < 10; round++) {
            auto rc = s.CreateCharacter(acc.value(), "LRace" + std::to_string(round), 0);
            GS_CHECK(rc.ok());
            if (!rc) break;
            Error ea = Error::Io, eb = Error::Io;
            uint64_t epa = 0, epb = 0;
            Race([&] { auto r = s.AcquireCharacterLease(rc.value(), A, 30000); ea = r.error(); if (r) epa = r.value().epoch; },
                 [&] { auto r = t.AcquireCharacterLease(rc.value(), B, 30000); eb = r.error(); if (r) epb = r.value().epoch; });
            const bool one = (ea == Error::Ok && eb == Error::LeaseHeld && epa == 1) ||
                             (ea == Error::LeaseHeld && eb == Error::Ok && epb == 1);
            GS_CHECK(one);
            if (!one) std::printf("  lease round %d: %s / %s\n", round, ToString(ea), ToString(eb));
            // Concurrent zombie save vs takeover after release: the save either commits under its valid fence
            // before the takeover or is refused; never after it.
            const NodeIdentity& winner = ea == Error::Ok ? A : B;
            IGameStore& ws = ea == Error::Ok ? s : t;
            IGameStore& ls = ea == Error::Ok ? t : s;
            const NodeIdentity& loser = ea == Error::Ok ? B : A;
            CharacterFence fw;
            fw.characterId = rc.value(); fw.owner = winner; fw.epoch = 1;
            GS_CHECK(ws.ReleaseCharacterLease(fw).ok());
            auto take = ls.AcquireCharacterLease(rc.value(), loser, 30000);
            GS_CHECK(take.ok() && take.value().epoch == 2);
            CharacterRecord zr = Snapshot(s, rc.value());
            zr.level = 42;
            GS_CHECK(ws.SaveCharacter(zr, fw).error() == Error::NotOwner);
            GS_CHECK(Snapshot(s, rc.value()).level != 42);
        }
    }
}

// Durable operation ids (schema v9): replay, conflict, ring bound, lost COMMIT reply, fence refusal wins over replay.
inline void RunOps(IGameStore& s, const Hooks& h)
{
    using mmo::store::NodeIdentity;
    const NodeIdentity A{7, 0x7777}, B{8, 0x8888};
    auto acc = s.CreateAccount("OpAcct", "secret9");
    GS_CHECK(acc.ok());
    if (!acc) return;
    auto cr = s.CreateCharacter(acc.value(), "Opsy", 1);
    auto cr2 = s.CreateCharacter(acc.value(), "OpsyTwo", 1);
    GS_CHECK(cr.ok() && cr2.ok());
    if (!cr || !cr2) return;
    const CharacterId c = cr.value(), c2 = cr2.value();
    auto la = s.AcquireCharacterLease(c, A, 30000);
    auto la2 = s.AcquireCharacterLease(c2, A, 30000);
    GS_CHECK(la.ok() && la2.ok());
    if (!la || !la2) return;
    CharacterFence f; f.characterId = c; f.owner = A; f.epoch = la.value().epoch;
    CharacterFence f2; f2.characterId = c2; f2.owner = A; f2.epoch = la2.value().epoch;
    auto op = [](uint64_t id, uint64_t fp) { CharacterOp o; o.opId = id; o.fingerprint = fp; return o; };

    // ---- save: first apply, then replay (AlreadyApplied, same data_version, nothing written), conflict
    CharacterRecord r = Snapshot(s, c);
    r.gold = 100;
    if (!s.ArmNextOp(op(0x10001, 111))) { GS_CHECK(!"store supports ArmNextOp"); return; }
    GS_CHECK(s.SaveCharacter(r, f).ok());
    const OpApplied first = s.LastOpApplied();
    GS_CHECK(!first.alreadyApplied && first.dataVersion == r.dataVersion);
    h.bumpDataVersion(c);  // a later grant: a plain re-save of r would now be StaleSnapshot
    CharacterRecord r2 = r;
    r2.gold = 999;         // replay content differs from the DB now; the fingerprint is what counts
    GS_CHECK(s.ArmNextOp(op(0x10001, 111)));
    GS_CHECK(s.SaveCharacter(r2, f).ok());
    GS_CHECK(s.LastOpApplied().alreadyApplied && s.LastOpApplied().dataVersion == first.dataVersion);
    GS_CHECK(Snapshot(s, c).gold == 100);  // nothing written by the replay
    // ---- LookupAppliedOp: exact read-only receipt of one op id (no fence; does not consume an armed op)
    {
        auto lk = s.LookupAppliedOp(c, 0x10001);
        GS_CHECK(lk.ok() && lk.value().found && lk.value().fingerprint == 111 && lk.value().ringSize == 1);
        lk = s.LookupAppliedOp(c, 0x10002);  // never applied
        GS_CHECK(lk.ok() && !lk.value().found && lk.value().ringSize == 1);
        lk = s.LookupAppliedOp(c2, 0x10001);  // op ids are per character
        GS_CHECK(lk.ok() && !lk.value().found && lk.value().ringSize == 0);
        lk = s.LookupAppliedOp(987654321, 0x10001);  // unknown character
        GS_CHECK(lk.ok() && !lk.value().found && lk.value().ringSize == 0);
        GS_CHECK(s.LookupAppliedOp(0, 0x10001).error() == Error::InvalidInput);
        GS_CHECK(s.LookupAppliedOp(-1, 0x10001).error() == Error::InvalidInput);
        GS_CHECK(s.LookupAppliedOp(c, 0).error() == Error::InvalidInput);
        // Full 64-bit ids and fingerprints round-trip (bit-cast into the signed column).
        CharacterRecord hi = Snapshot(s, c);
        GS_CHECK(s.ArmNextOp(op(0xFFFFFFFFFFFFFFF0ull, 0x8000000000000001ull)));
        GS_CHECK(s.LookupAppliedOp(c, 0x10001).ok());  // a lookup between arm and write leaves the op armed
        GS_CHECK(s.SaveCharacter(hi, f).ok() && !s.LastOpApplied().alreadyApplied);
        GS_CHECK(s.ArmNextOp(op(0xFFFFFFFFFFFFFFF0ull, 0x8000000000000001ull)));
        GS_CHECK(s.SaveCharacter(hi, f).ok() && s.LastOpApplied().alreadyApplied);  // the armed op was recorded
        lk = s.LookupAppliedOp(c, 0xFFFFFFFFFFFFFFF0ull);
        GS_CHECK(lk.ok() && lk.value().found && lk.value().fingerprint == 0x8000000000000001ull &&
                 lk.value().ringSize == 2);
    }
    GS_CHECK(s.ArmNextOp(op(0x10001, 112)));
    GS_CHECK(s.SaveCharacter(r2, f).error() == Error::OpConflict);
    GS_CHECK(!s.LastOpApplied().alreadyApplied);
    GS_CHECK(Snapshot(s, c).gold == 100);
    // An unarmed call after a consumed op: plain fenced save, no replay.
    r = Snapshot(s, c);
    GS_CHECK(s.SaveCharacter(r, f).ok() && !s.LastOpApplied().alreadyApplied);
    // An op is consumed by a refused call (InvalidInput), never carried to the next call.
    GS_CHECK(s.ArmNextOp(op(0x10001, 111)));
    CharacterFence bad = f; bad.epoch = 0;
    GS_CHECK(s.SaveCharacter(r, bad).error() == Error::InvalidInput);
    GS_CHECK(s.SaveCharacter(r, f).ok() && !s.LastOpApplied().alreadyApplied);

    // ---- guild create (gold paid in the same tx): the replay returns the same guild id, no second deduction
    r = Snapshot(s, c);
    r.gold -= 40;  // 60
    GS_CHECK(s.ArmNextOp(op(0x10002, 222)));
    auto g1 = s.SaveCharacterAndCreateGuild(r, "OpGuild", f);
    GS_CHECK(g1.ok());
    if (!g1) return;
    GS_CHECK(s.LastOpApplied().value == g1.value());
    CharacterRecord again = r;
    again.gold -= 40;  // a buggy double-charge would show up as 20
    GS_CHECK(s.ArmNextOp(op(0x10002, 222)));
    auto g2 = s.SaveCharacterAndCreateGuild(again, "OpGuild", f);
    GS_CHECK(g2.ok() && g2.value() == g1.value() && s.LastOpApplied().alreadyApplied);
    GS_CHECK(Snapshot(s, c).gold == 60);
    auto fg = s.FindGuildByCharacter(c);
    GS_CHECK(fg.ok() && fg.value() == g1.value());

    // ---- join / rank / transfer / leave replays (without an op these retries would fail: AlreadyInGuild, ...)
    GS_CHECK(s.ArmNextOp(op(0x10003, 333)));
    GS_CHECK(s.AddGuildMember(g1.value(), c2, 10, f2).ok());
    GS_CHECK(s.ArmNextOp(op(0x10003, 333)));
    GS_CHECK(s.AddGuildMember(g1.value(), c2, 10, f2).ok() && s.LastOpApplied().alreadyApplied);
    GS_CHECK(s.ArmNextOp(op(0x10004, 444)));
    GS_CHECK(s.SetGuildRank(g1.value(), c2, GuildRank::Officer, f).ok());
    GS_CHECK(s.ArmNextOp(op(0x10004, 444)));
    GS_CHECK(s.SetGuildRank(g1.value(), c2, GuildRank::Officer, f).ok() && s.LastOpApplied().alreadyApplied);
    GS_CHECK(s.ArmNextOp(op(0x10005, 555)));
    GS_CHECK(s.TransferGuildLeader(g1.value(), c2, f).ok());
    GS_CHECK(s.ArmNextOp(op(0x10005, 555)));  // c is no longer leader: a re-execution would be NotAuthorized
    GS_CHECK(s.TransferGuildLeader(g1.value(), c2, f).ok() && s.LastOpApplied().alreadyApplied);
    // Fenced no-op transfer to the current leader (actor == newLeader): both engines record the op and COMMIT,
    // so the identical retry reports AlreadyApplied; leadership is unchanged.
    GS_CHECK(s.ArmNextOp(op(0x10009, 999)));
    GS_CHECK(s.TransferGuildLeader(g1.value(), c2, f2).ok() && !s.LastOpApplied().alreadyApplied);
    GS_CHECK(s.ArmNextOp(op(0x10009, 999)));
    GS_CHECK(s.TransferGuildLeader(g1.value(), c2, f2).ok() && s.LastOpApplied().alreadyApplied);
    GS_CHECK(s.ArmNextOp(op(0x10009, 998)));  // same op id, other content: conflict proves it was recorded
    GS_CHECK(s.TransferGuildLeader(g1.value(), c2, f2).error() == Error::OpConflict);
    {
        auto gl = s.LoadGuild(g1.value());
        GS_CHECK(gl.ok() && gl.value().leaderId == c2);
    }
    GS_CHECK(s.ArmNextOp(op(0x10006, 666)));
    GS_CHECK(s.RemoveGuildMember(g1.value(), c, f).ok());
    GS_CHECK(s.ArmNextOp(op(0x10006, 666)));  // a re-execution would be NotInGuild
    GS_CHECK(s.RemoveGuildMember(g1.value(), c, f).ok() && s.LastOpApplied().alreadyApplied);
    GS_CHECK(s.FindGuildByCharacter(c).error() == Error::NotInGuild);
    GS_CHECK(s.FindGuildByCharacter(c2).ok());

    // ---- lost COMMIT reply: Io although committed; the identical retry reports AlreadyApplied, applied once
    if (h.dropCommitReplies) {
        r = Snapshot(s, c);
        r.gold = 70;
        h.dropCommitReplies(1);
        GS_CHECK(s.ArmNextOp(op(0x10007, 777)));
        GS_CHECK(s.SaveCharacter(r, f).error() == Error::Io);
        GS_CHECK(Snapshot(s, c).gold == 70);  // it did commit
        GS_CHECK(s.ArmNextOp(op(0x10007, 777)));
        GS_CHECK(s.SaveCharacter(r, f).ok() && s.LastOpApplied().alreadyApplied);
        // Guild leave of the (new) leader c2 disbands; lost reply then retry -> AlreadyApplied, not NotInGuild.
        h.dropCommitReplies(1);
        GS_CHECK(s.ArmNextOp(op(0x10008, 888)));
        GS_CHECK(s.RemoveGuildMember(g1.value(), c2, f2).error() == Error::Io);
        GS_CHECK(s.ArmNextOp(op(0x10008, 888)));
        GS_CHECK(s.RemoveGuildMember(g1.value(), c2, f2).ok() && s.LastOpApplied().alreadyApplied);
        GS_CHECK(s.LoadGuild(g1.value()).error() == Error::NotFound);
        h.dropCommitReplies(0);
    }

    // ---- ring bound: only the newest kAppliedOpsPerCharacter ops of a character are remembered
    r = Snapshot(s, c);
    const uint64_t base = 0x20000;
    const int n = kAppliedOpsPerCharacter + 6;
    for (int i = 0; i < n; i++) {
        // Ring retention is independent of wall-clock speed; keep the existing actor leases alive.
        if (i % 8 == 0) {
            const auto renewA = s.RenewCharacterLease(f, 30000);
            const auto renewB = s.RenewCharacterLease(f2, 30000);
            GS_CHECK(renewA.ok() && renewB.ok());
            if (!renewA || !renewB) return;
        }
        GS_CHECK(s.ArmNextOp(op(base + uint64_t(i), 1000 + uint64_t(i))));
        const auto ringSaved = s.SaveCharacter(r, f);
        if (!ringSaved) std::printf("RING DIAG i=%d error=%s\n", i, ToString(ringSaved.error()));
        GS_CHECK(ringSaved.ok() && !s.LastOpApplied().alreadyApplied);
    }
    const uint64_t oldestKept = base + uint64_t(n - kAppliedOpsPerCharacter);
    GS_CHECK(s.ArmNextOp(op(oldestKept, 1000 + (oldestKept - base))));
    GS_CHECK(s.SaveCharacter(r, f).ok() && s.LastOpApplied().alreadyApplied);
    GS_CHECK(s.ArmNextOp(op(oldestKept - 1, 1000 + (oldestKept - 1 - base))));  // trimmed: applied again
    GS_CHECK(s.SaveCharacter(r, f).ok() && !s.LastOpApplied().alreadyApplied);
    {
        // Full ring: an evicted op is not found and ringSize == kAppliedOpsPerCharacter says it may have been evicted.
        auto lk = s.LookupAppliedOp(c, base);
        GS_CHECK(lk.ok() && !lk.value().found && lk.value().ringSize == kAppliedOpsPerCharacter);
        lk = s.LookupAppliedOp(c, oldestKept - 1);
        GS_CHECK(lk.ok() && lk.value().found && lk.value().fingerprint == 1000 + (oldestKept - 1 - base));
        lk = s.LookupAppliedOp(c2, 0x10003);
        GS_CHECK(lk.ok() && lk.value().found && lk.value().fingerprint == 333 && lk.value().ringSize < kAppliedOpsPerCharacter);
    }
    // The other character's ops are untouched by c's trimming.
    GS_CHECK(s.ArmNextOp(op(0x10003, 334)));
    GS_CHECK(s.SaveCharacter(Snapshot(s, c2), f2).error() == Error::OpConflict);  // c2's op kept; other content

    // ---- fence refusal wins over replay: a lost/expired lease never answers Ok for an applied op
    const uint64_t lastId = oldestKept - 1;
    const uint64_t lastFp = 1000 + (lastId - base);
    GS_CHECK(s.ReleaseCharacterLease(f).ok());
    {
        auto lk = s.LookupAppliedOp(c, lastId);  // no lease held: the receipt is still readable
        GS_CHECK(lk.ok() && lk.value().found && lk.value().fingerprint == lastFp);
    }
    GS_CHECK(s.ArmNextOp(op(lastId, lastFp)));
    GS_CHECK(s.SaveCharacter(r, f).error() == Error::LeaseExpired && !s.LastOpApplied().alreadyApplied);
    auto lb = s.AcquireCharacterLease(c, B, 30000);
    GS_CHECK(lb.ok());
    GS_CHECK(s.ArmNextOp(op(lastId, lastFp)));
    GS_CHECK(s.SaveCharacter(r, f).error() == Error::NotOwner && !s.LastOpApplied().alreadyApplied);
    if (lb) {
        CharacterFence fb; fb.characterId = c; fb.owner = B; fb.epoch = lb.value().epoch;
        GS_CHECK(s.ArmNextOp(op(lastId, lastFp)));  // the new owner sees the durable record (same character)
        GS_CHECK(s.SaveCharacter(r, fb).ok() && s.LastOpApplied().alreadyApplied);
        GS_CHECK(s.ReleaseCharacterLease(fb).ok());
    }
    GS_CHECK(s.ReleaseCharacterLease(f2).ok());
}

// Fenced portal map transfer: full save with the new map/position + lease release in ONE transaction.
inline void RunTransfer(IGameStore& s, const Hooks& h)
{
    using mmo::store::NodeIdentity;
    const NodeIdentity A{21, 0x2121}, B{22, 0x2222};
    auto acc = s.CreateAccount("PortalAcct", "secret9");
    GS_CHECK(acc.ok());
    if (!acc) return;
    auto cr = s.CreateCharacter(acc.value(), "Porty", 1);
    GS_CHECK(cr.ok());
    if (!cr) return;
    const CharacterId c = cr.value();
    auto fenceOf = [c](const NodeIdentity& o, uint64_t e) { CharacterFence f; f.characterId = c; f.owner = o; f.epoch = e; return f; };
    auto op = [](uint64_t id, uint64_t fp) { CharacterOp o; o.opId = id; o.fingerprint = fp; return o; };
    auto la = s.AcquireCharacterLease(c, A, 30000);
    GS_CHECK(la.ok());
    if (!la) return;
    const CharacterFence fA = fenceOf(A, la.value().epoch);

    // Durable start state: map 1 at (10, 20), gold, inventory and equipment.
    CharacterRecord r = Snapshot(s, c);
    r.mapId = 1; r.x = 10.0f; r.y = 20.0f; r.gold = 1234;
    r.inventory = {{0, 501, 3}, {5, 777, 1000000}};
    r.equipment = {{2, 900}};
    GS_CHECK(s.SaveCharacter(r, fA).ok());
    const CharacterRecord before = Snapshot(s, c);
    auto same = [](const CharacterRecord& a, const CharacterRecord& b) {  // everything but map / position / version
        if (a.gold != b.gold || a.level != b.level || a.exp != b.exp || a.hp != b.hp || a.mp != b.mp) return false;
        if (a.inventory.size() != b.inventory.size() || a.equipment.size() != b.equipment.size()) return false;
        for (size_t i = 0; i < a.inventory.size(); i++)
            if (a.inventory[i].slot != b.inventory[i].slot || a.inventory[i].itemId != b.inventory[i].itemId ||
                a.inventory[i].count != b.inventory[i].count) return false;
        for (size_t i = 0; i < a.equipment.size(); i++)
            if (a.equipment[i].equipSlot != b.equipment[i].equipSlot || a.equipment[i].itemId != b.equipment[i].itemId)
                return false;
        return true;
    };
    auto unchanged = [&] {
        CharacterRecord now = Snapshot(s, c);
        return now.mapId == before.mapId && now.x == before.x && now.y == before.y && same(now, before) &&
               now.dataVersion == before.dataVersion;
    };

    // ---- InvalidInput: nothing written, the op is consumed
    const float inf = std::numeric_limits<float>::infinity(), nan = std::numeric_limits<float>::quiet_NaN();
    GS_CHECK(s.TransferCharacterMap(before, fA, 0, 1, 1).error() == Error::InvalidInput);
    GS_CHECK(s.TransferCharacterMap(before, fA, 65536, 1, 1).error() == Error::InvalidInput);
    GS_CHECK(s.TransferCharacterMap(before, fA, 1, 1, 1).error() == Error::InvalidInput);  // durable map already 1
    GS_CHECK(s.TransferCharacterMap(before, fA, 2, nan, 1).error() == Error::InvalidInput);
    GS_CHECK(s.TransferCharacterMap(before, fA, 2, 1, inf).error() == Error::InvalidInput);
    GS_CHECK(s.TransferCharacterMap(before, fA, 2, 1e7f, 1).error() == Error::InvalidInput);
    GS_CHECK(s.TransferCharacterMap(before, fA, 2, 1, -1e7f).error() == Error::InvalidInput);
    CharacterRecord wrongId = before; wrongId.id = c + 1;
    GS_CHECK(s.TransferCharacterMap(wrongId, fA, 2, 1, 1).error() == Error::InvalidInput);
    GS_CHECK(s.TransferCharacterMap(before, fenceOf(A, 0), 2, 1, 1).error() == Error::InvalidInput);
    CharacterRecord badRec = before; badRec.gold = -1;
    GS_CHECK(s.TransferCharacterMap(badRec, fA, 2, 1, 1).error() == Error::InvalidInput);
    GS_CHECK(s.ArmNextOp(op(0x30000, 1)));
    GS_CHECK(s.TransferCharacterMap(before, fA, 1, 1, 1).error() == Error::InvalidInput);  // consumes the op
    GS_CHECK(unchanged());

    // ---- fence errors: stale epoch, other owner -> NotOwner; nothing written (lease still A's)
    GS_CHECK(s.TransferCharacterMap(before, fenceOf(A, fA.epoch + 1), 2, 5, 6).error() == Error::NotOwner);
    GS_CHECK(s.TransferCharacterMap(before, fenceOf(B, fA.epoch), 2, 5, 6).error() == Error::NotOwner);
    GS_CHECK(s.TransferCharacterMap(before, fenceOf(NodeIdentity{21, 0x9999}, fA.epoch), 2, 5, 6).error() == Error::NotOwner);
    GS_CHECK(unchanged());

    // ---- success: map/position change, everything else byte-identical, lease free, next Acquire at once
    GS_CHECK(s.ArmNextOp(op(0x30001, 0xabc)));
    GS_CHECK(s.TransferCharacterMap(before, fA, 2, 33.25f, -44.5f).ok());
    GS_CHECK(!s.LastOpApplied().alreadyApplied);
    CharacterRecord moved = Snapshot(s, c);
    GS_CHECK(moved.mapId == 2 && moved.x == 33.25f && moved.y == -44.5f);
    GS_CHECK(same(moved, before));
    // Replay (same op + fingerprint) after the release: the fence check comes first -> NotOwner, never Ok.
    GS_CHECK(s.ArmNextOp(op(0x30001, 0xabc)));
    GS_CHECK(s.TransferCharacterMap(before, fA, 2, 33.25f, -44.5f).error() == Error::NotOwner);
    // The old fence: save / renew refused, nothing written.
    CharacterRecord late = moved; late.gold = 1;
    GS_CHECK(s.SaveCharacter(late, fA).error() == Error::NotOwner);
    GS_CHECK(s.RenewCharacterLease(fA, 30000).error() == Error::NotOwner);
    GS_CHECK(s.ReleaseCharacterLease(fA).error() == Error::NotOwner);
    GS_CHECK(Snapshot(s, c).gold == before.gold && Snapshot(s, c).mapId == 2);
    // Another node acquires immediately (no TTL wait): released epoch = fA.epoch + 1, takeover = fA.epoch + 2.
    auto lb = s.AcquireCharacterLease(c, B, 30000);
    GS_CHECK(lb.ok() && lb.value().epoch == fA.epoch + 2);
    if (!lb) return;
    const CharacterFence fB = fenceOf(B, lb.value().epoch);

    // ---- replay on the new owner: same op + fingerprint -> alreadyApplied, nothing written; other content -> OpConflict
    const CharacterRecord onB = Snapshot(s, c);
    GS_CHECK(s.ArmNextOp(op(0x30001, 0xabc)));
    GS_CHECK(s.TransferCharacterMap(onB, fB, 3, 1, 1).ok() && s.LastOpApplied().alreadyApplied);
    GS_CHECK(s.ArmNextOp(op(0x30001, 0xabd)));
    GS_CHECK(s.TransferCharacterMap(onB, fB, 3, 1, 1).error() == Error::OpConflict);
    {
        CharacterRecord now = Snapshot(s, c);
        GS_CHECK(now.mapId == 2 && now.x == 33.25f && now.dataVersion == onB.dataVersion);
    }
    auto lb2 = s.AcquireCharacterLease(c, B, 30000);  // B still holds its lease (replay released nothing)
    GS_CHECK(lb2.ok() && lb2.value().epoch == fB.epoch);

    // ---- expired lease -> LeaseExpired, nothing written
    auto shortL = s.RenewCharacterLease(fB, 1);
    GS_CHECK(shortL.ok());
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    GS_CHECK(s.TransferCharacterMap(onB, fB, 3, 1, 1).error() == Error::LeaseExpired);
    GS_CHECK(Snapshot(s, c).mapId == 2 && Snapshot(s, c).dataVersion == onB.dataVersion);

    // ---- StaleSnapshot: a later DB grant makes the posted record stale, nothing written, lease kept
    auto lc = s.AcquireCharacterLease(c, B, 30000);
    GS_CHECK(lc.ok());
    if (!lc) return;
    const CharacterFence fC = fenceOf(B, lc.value().epoch);
    h.bumpDataVersion(c);
    GS_CHECK(s.TransferCharacterMap(onB, fC, 3, 1, 1).error() == Error::StaleSnapshot);
    GS_CHECK(Snapshot(s, c).mapId == 2);
    GS_CHECK(s.RenewCharacterLease(fC, 30000).ok());

    // ---- lost COMMIT reply: Io although committed; the same-op retry gets NotOwner (released), the row shows it
    if (h.dropCommitReplies) {
        h.dropCommitReplies(1);
        GS_CHECK(s.ArmNextOp(op(0x30002, 0xdef)));
        GS_CHECK(s.TransferCharacterMap(Snapshot(s, c), fC, 4, 7, 8).error() == Error::Io);
        GS_CHECK(s.ArmNextOp(op(0x30002, 0xdef)));
        GS_CHECK(s.TransferCharacterMap(Snapshot(s, c), fC, 4, 7, 8).error() == Error::NotOwner);
        CharacterRecord now = Snapshot(s, c);
        GS_CHECK(now.mapId == 4 && now.x == 7.0f && now.y == 8.0f);
        h.dropCommitReplies(0);
    } else {
        GS_CHECK(s.ReleaseCharacterLease(fC).ok());
    }
}

// ---- map-transfer handoff tickets (schema v12) ----
inline void RunTickets(IGameStore& s, const Hooks& h)
{
    using mmo::store::NodeIdentity;
    namespace crypto = mmo::persist::crypto;
    const NodeIdentity A{41, 0x4141}, T{42, 0x4242}, T2{43, 0x4343};
    auto acc = s.CreateAccount("TicketAcct", "secret9");
    GS_CHECK(acc.ok());
    if (!acc) return;
    auto cr = s.CreateCharacter(acc.value(), "Ticky", 1);
    GS_CHECK(cr.ok());
    if (!cr) return;
    const CharacterId c = cr.value();
    auto fenceOf = [c](const NodeIdentity& o, uint64_t e) { CharacterFence f; f.characterId = c; f.owner = o; f.epoch = e; return f; };
    using Secret = std::array<uint8_t, kTransferSecretBytes>;
    auto secretOf = [](uint32_t k) {
        Secret sec{};
        uint32_t x = 0x9e3779b9u * (k + 1);
        for (auto& b : sec) { x = x * 1664525u + 1013904223u; b = uint8_t(x >> 24); }
        return sec;
    };
    auto hashOf = [](const Secret& sec) {
        TransferHash out{};
        const crypto::Bytes d = crypto::Sha256(sec.data(), sec.size());
        std::copy(d.begin(), d.end(), out.begin());
        return out;
    };
    auto hex = [](const uint8_t* p, size_t n) { return crypto::ToHex(p, n); };
    auto attemptOf = [](uint8_t k) { TransferAttempt a{}; a.fill(k); a[0] = 0xA7; return a; };
    struct Issued {
        TransferId id{};
        Secret secret{};
        TransferHash hash{};
        TransferDestination dest;
        CharacterOp op;
        uint64_t sourceEpoch = 0;
        Error err = Error::Io;
    };
    // Normal login by the source A (invalidates outstanding tickets), then issue ticket k (fresh id, secret, op).
    auto issue = [&](uint8_t k, uint32_t ttl) {
        Issued out;
        auto l = s.AcquireCharacterLease(c, A, 30000);
        GS_CHECK(l.ok());
        if (!l) return out;
        out.sourceEpoch = l.value().epoch;
        const CharacterRecord cur = Snapshot(s, c);
        out.id.fill(k);
        out.id[15] = 0x5a;
        out.secret = secretOf(k);
        out.hash = hashOf(out.secret);
        out.dest = {7, cur.mapId == 2 ? 3u : 2u, 70};
        out.op.opId = 0x50000 + k;
        out.op.fingerprint = 0x9000 + k;
        TransferTicketIssue t;
        t.transferId = out.id; t.ticketHash = out.hash; t.destination = out.dest; t.x = 5.5f; t.y = 6.5f; t.ttlMs = ttl;
        GS_CHECK(s.ArmNextOp(out.op));
        out.err = s.IssueTransferTicket(cur, fenceOf(A, out.sourceEpoch), t).error();
        return out;
    };
    auto claim = [&](const NodeIdentity& who, const TransferHash& hash, const TransferAttempt& at, const TransferDestination& d) {
        TransferClaim cl;
        cl.ticketHash = hash; cl.clientAttempt = at; cl.destination = d;
        return s.ClaimTransferTicket(cl, who, 30000);
    };
    auto stateOf = [&](const TransferId& id) {
        auto r = s.LookupTransferReceipt(id);
        return r && r.value().found ? int(r.value().state) : -1;
    };

    // ---- input validation: nothing written, lease kept
    {
        auto l = s.AcquireCharacterLease(c, A, 30000);
        GS_CHECK(l.ok());
        if (!l) return;
        const CharacterFence f = fenceOf(A, l.value().epoch);
        const CharacterRecord cur = Snapshot(s, c);
        TransferTicketIssue t;
        t.transferId.fill(1); t.ticketHash.fill(2); t.destination = {7, 2, 70};
        t.ttlMs = 0;
        GS_CHECK(s.IssueTransferTicket(cur, f, t).error() == Error::InvalidInput);
        t.ttlMs = kMaxTransferTicketTtlMs + 1;
        GS_CHECK(s.IssueTransferTicket(cur, f, t).error() == Error::InvalidInput);
        t.ttlMs = 1000; t.destination.world = 0;
        GS_CHECK(s.IssueTransferTicket(cur, f, t).error() == Error::InvalidInput);
        t.destination = {7, 2, 0};
        GS_CHECK(s.IssueTransferTicket(cur, f, t).error() == Error::InvalidInput);
        t.destination = {7, 2, 70}; t.transferId.fill(0);
        GS_CHECK(s.IssueTransferTicket(cur, f, t).error() == Error::InvalidInput);
        t.transferId.fill(1); t.ticketHash.fill(0);
        GS_CHECK(s.IssueTransferTicket(cur, f, t).error() == Error::InvalidInput);
        GS_CHECK(s.RenewCharacterLease(f, 30000).ok());
        TransferClaim bad;
        bad.ticketHash.fill(2); bad.destination = {7, 2, 70};
        GS_CHECK(s.ClaimTransferTicket(bad, T, 30000).error() == Error::InvalidInput);  // zero attempt
        bad.clientAttempt = attemptOf(1);
        GS_CHECK(s.ClaimTransferTicket(bad, NodeIdentity{0, 1}, 30000).error() == Error::InvalidInput);
        GS_CHECK(s.ClaimTransferTicket(bad, T, 0).error() == Error::InvalidInput);
        GS_CHECK(s.PurgeTransferTickets(0).error() == Error::InvalidInput);
        GS_CHECK(s.PurgeTransferTickets(kMaxTransferPurgeBatch + 1).error() == Error::InvalidInput);
        GS_CHECK(s.LookupTransferReceipt(TransferId{}).error() == Error::InvalidInput);
        GS_CHECK(s.ReleaseCharacterLease(f).ok());
    }

    // ---- issue: transfer + ticket row + release in one transaction; exact receipt; hash-only storage
    const Issued i1 = issue(1, 60000);
    GS_CHECK(i1.err == Error::Ok && !s.LastOpApplied().alreadyApplied);
    {
        const CharacterRecord now = Snapshot(s, c);
        GS_CHECK(now.mapId == int32_t(i1.dest.map) && now.x == 5.5f && now.y == 6.5f);
        auto r = s.LookupTransferReceipt(i1.id);
        GS_CHECK(r.ok() && r.value().found);
        if (r && r.value().found) {
            const TransferReceipt& q = r.value();
            GS_CHECK(q.characterId == c && q.account == acc.value() && q.opId == i1.op.opId && q.fingerprint == i1.op.fingerprint);
            GS_CHECK(q.destination == i1.dest && q.resultDataVersion == now.dataVersion && q.state == TransferState::Issued);
            GS_CHECK(q.resultDataVersion == s.LastOpApplied().dataVersion);
        }
        GS_CHECK(s.RenewCharacterLease(fenceOf(A, i1.sourceEpoch), 30000).error() == Error::NotOwner);  // released
        TransferId unknown{}; unknown.fill(0xEE);
        auto u = s.LookupTransferReceipt(unknown);
        GS_CHECK(u.ok() && !u.value().found);
    }
    if (h.ticketRows) {
        const auto rows = h.ticketRows();
        GS_CHECK(rows.size() == 1);
        const std::string raw(reinterpret_cast<const char*>(i1.secret.data()), i1.secret.size());
        const std::string sh = hex(i1.secret.data(), i1.secret.size()), hh = hex(i1.hash.data(), i1.hash.size());
        bool secretSeen = false, hashSeen = false;
        for (const auto& row : rows) {
            std::string low = row;
            for (auto& ch : low) ch = char(std::tolower(static_cast<unsigned char>(ch)));
            if (row.find(raw) != std::string::npos || low.find(sh) != std::string::npos) secretSeen = true;
            if (low.find(hh) != std::string::npos) hashSeen = true;
        }
        GS_CHECK(!secretSeen);
        GS_CHECK(hashSeen);  // positive control: the scan does see the stored hash
    }

    // ---- claim refusals: wrong hash, wrong destination (map / region / world); ticket stays issued
    GS_CHECK(claim(T, hashOf(secretOf(99)), attemptOf(1), i1.dest).error() == Error::TicketInvalid);
    GS_CHECK(claim(T, i1.hash, attemptOf(1), TransferDestination{7, i1.dest.map == 2 ? 3u : 2u, 70}).error() == Error::TicketInvalid);
    GS_CHECK(claim(T, i1.hash, attemptOf(1), TransferDestination{7, i1.dest.map, 71}).error() == Error::TicketInvalid);
    GS_CHECK(claim(T, i1.hash, attemptOf(1), TransferDestination{8, i1.dest.map, 70}).error() == Error::TicketInvalid);
    GS_CHECK(stateOf(i1.id) == int(TransferState::Issued));

    // ---- live lease present (even the claimer's own node/boot: no Keep) -> LeaseHeld, nothing changes
    if (h.execSql) {
        GS_CHECK(h.execSql("UPDATE character_leases SET owner_node=42, owner_boot=16962, expires_db_ms=4000000000000"
                           " WHERE character_id=" + std::to_string(c)));
        GS_CHECK(claim(T, i1.hash, attemptOf(1), i1.dest).error() == Error::LeaseHeld);
        GS_CHECK(claim(T2, i1.hash, attemptOf(1), i1.dest).error() == Error::LeaseHeld);
        GS_CHECK(stateOf(i1.id) == int(TransferState::Issued));
        GS_CHECK(h.execSql("UPDATE character_leases SET owner_node=0, owner_boot=0, expires_db_ms=0 WHERE character_id=" +
                           std::to_string(c)));
    }

    // ---- claim success: exclusive lease epoch + 1, account / character returned
    auto c1 = claim(T, i1.hash, attemptOf(1), i1.dest);
    GS_CHECK(c1.ok());
    if (!c1) return;
    const TransferClaimResult cl1 = c1.value();
    GS_CHECK(cl1.transferId == i1.id && cl1.account == acc.value() && cl1.characterId == c && !cl1.alreadyClaimed);
    GS_CHECK(cl1.lease.owner.node == T.node && cl1.lease.owner.boot == T.boot && cl1.lease.epoch >= i1.sourceEpoch + 2);
    GS_CHECK(stateOf(i1.id) == int(TransferState::Claimed));
    const CharacterFence fT = fenceOf(T, cl1.lease.epoch);
    // Idempotent per attempt: same result, nothing changed; another attempt / node -> TicketConsumed.
    auto again = claim(T, i1.hash, attemptOf(1), i1.dest);
    GS_CHECK(again.ok() && again.value().alreadyClaimed && again.value().lease.epoch == cl1.lease.epoch &&
             again.value().transferId == i1.id && again.value().account == acc.value());
    GS_CHECK(claim(T, i1.hash, attemptOf(2), i1.dest).error() == Error::TicketConsumed);
    GS_CHECK(claim(T2, i1.hash, attemptOf(1), i1.dest).error() == Error::TicketConsumed);
    GS_CHECK(claim(T2, i1.hash, attemptOf(2), i1.dest).error() == Error::TicketConsumed);
    GS_CHECK(s.RenewCharacterLease(fT, 30000).ok());  // the claim's lease is a normal fence
    GS_CHECK(s.AcquireCharacterLease(c, A, 30000).error() == Error::LeaseHeld);  // fresh claim blocks a normal login

    // ---- finalize: fence first, attempt bound, idempotent
    GS_CHECK(s.FinalizeTransferClaim(i1.id, attemptOf(1), fenceOf(T, fT.epoch + 1)).error() == Error::NotOwner);
    GS_CHECK(s.FinalizeTransferClaim(i1.id, attemptOf(2), fT).error() == Error::TicketConsumed);
    TransferId other = i1.id; other[0] ^= 0xff;
    GS_CHECK(s.FinalizeTransferClaim(other, attemptOf(1), fT).error() == Error::TicketInvalid);
    GS_CHECK(s.FinalizeTransferClaim(i1.id, attemptOf(1), fT).ok());
    GS_CHECK(s.FinalizeTransferClaim(i1.id, attemptOf(1), fT).ok());  // idempotent
    GS_CHECK(stateOf(i1.id) == int(TransferState::Finalized));
    GS_CHECK(claim(T, i1.hash, attemptOf(1), i1.dest).error() == Error::TicketConsumed);  // after finalize: consumed
    GS_CHECK(s.ReleaseCharacterLease(fT).ok());

    // ---- expired (DB clock) -> TicketExpired, no lease taken
    const Issued i2 = issue(2, 1);
    GS_CHECK(i2.err == Error::Ok);
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    GS_CHECK(claim(T, i2.hash, attemptOf(3), i2.dest).error() == Error::TicketExpired);
    GS_CHECK(stateOf(i2.id) == int(TransferState::Issued));

    // ---- version mismatch (a DB grant after the issue) -> TicketInvalid
    const Issued i3 = issue(3, 60000);
    GS_CHECK(i3.err == Error::Ok);
    h.bumpDataVersion(c);
    GS_CHECK(claim(T, i3.hash, attemptOf(4), i3.dest).error() == Error::TicketInvalid);
    if (h.execSql) {  // character map no longer the destination -> TicketInvalid
        const Issued i3b = issue(13, 60000);
        GS_CHECK(i3b.err == Error::Ok);
        GS_CHECK(h.execSql("UPDATE characters SET map_id=" + std::to_string(i3b.dest.map == 2 ? 3 : 2) + " WHERE id=" +
                           std::to_string(c)));
        GS_CHECK(claim(T, i3b.hash, attemptOf(4), i3b.dest).error() == Error::TicketInvalid);
        GS_CHECK(h.execSql("UPDATE characters SET map_id=" + std::to_string(i3b.dest.map) + " WHERE id=" + std::to_string(c)));
    }

    // ---- normal login invalidates an issued ticket (and the previous ones)
    const Issued i4 = issue(4, 60000);
    GS_CHECK(i4.err == Error::Ok);
    {
        auto l = s.AcquireCharacterLease(c, A, 30000);
        GS_CHECK(l.ok());
        GS_CHECK(stateOf(i4.id) == int(TransferState::Invalidated));
        GS_CHECK(stateOf(i3.id) == int(TransferState::Invalidated));
        GS_CHECK(stateOf(i1.id) == int(TransferState::Finalized));  // terminal states are kept
        if (l) GS_CHECK(s.ReleaseCharacterLease(fenceOf(A, l.value().epoch)).ok());
        GS_CHECK(claim(T, i4.hash, attemptOf(5), i4.dest).error() == Error::TicketInvalid);
    }

    // ---- claimed but never finalized: a fresh claim blocks a normal login; after kTransferFinalizeWindowMs it is
    //      taken over (epoch + 1) and the claim is invalidated (its finalize then fails)
    const Issued i5 = issue(5, 60000);
    GS_CHECK(i5.err == Error::Ok);
    auto c5 = claim(T, i5.hash, attemptOf(6), i5.dest);
    GS_CHECK(c5.ok());
    if (c5 && h.execSql) {
        const CharacterFence f5 = fenceOf(T, c5.value().lease.epoch);
        GS_CHECK(s.AcquireCharacterLease(c, A, 30000).error() == Error::LeaseHeld);
        GS_CHECK(h.execSql("UPDATE transfer_tickets SET claimed_db_ms = claimed_db_ms - " +
                           std::to_string(kTransferFinalizeWindowMs + 1000) + " WHERE character_id=" + std::to_string(c) +
                           " AND state=1"));
        auto l = s.AcquireCharacterLease(c, A, 30000);
        GS_CHECK(l.ok() && l.value().epoch == f5.epoch + 1);
        GS_CHECK(stateOf(i5.id) == int(TransferState::Invalidated));
        GS_CHECK(s.FinalizeTransferClaim(i5.id, attemptOf(6), f5).error() == Error::NotOwner);
        GS_CHECK(claim(T, i5.hash, attemptOf(6), i5.dest).error() == Error::TicketInvalid);
        if (l) GS_CHECK(s.ReleaseCharacterLease(fenceOf(A, l.value().epoch)).ok());
    } else if (c5) {
        GS_CHECK(s.ReleaseCharacterLease(fenceOf(T, c5.value().lease.epoch)).ok());
    }

    // ---- an existing transfer id with another op -> OpConflict, nothing written (lease kept)
    {
        auto l = s.AcquireCharacterLease(c, A, 30000);
        GS_CHECK(l.ok());
        if (!l) return;
        const CharacterFence f = fenceOf(A, l.value().epoch);
        const CharacterRecord cur = Snapshot(s, c);
        TransferTicketIssue t;
        t.transferId = i1.id; t.ticketHash = hashOf(secretOf(77)); t.destination = {7, cur.mapId == 2 ? 3u : 2u, 70};
        CharacterOp o; o.opId = 0x5FFFF; o.fingerprint = 1;
        GS_CHECK(s.ArmNextOp(o));
        GS_CHECK(s.IssueTransferTicket(cur, f, t).error() == Error::OpConflict);
        GS_CHECK(Snapshot(s, c).mapId == cur.mapId && Snapshot(s, c).dataVersion == cur.dataVersion);
        GS_CHECK(s.RenewCharacterLease(f, 30000).ok());
        GS_CHECK(s.ReleaseCharacterLease(f).ok());
    }

    // ---- Io (lost COMMIT reply) + retry with the same op / id / hash: same transfer id, exactly one row
    if (h.dropCommitReplies) {
        const size_t rowsBefore = h.ticketRows ? h.ticketRows().size() : 0;
        auto l = s.AcquireCharacterLease(c, A, 30000);
        GS_CHECK(l.ok());
        if (!l) return;
        const CharacterFence f = fenceOf(A, l.value().epoch);
        const CharacterRecord cur = Snapshot(s, c);
        TransferTicketIssue t;
        t.transferId.fill(0x66); t.ticketHash = hashOf(secretOf(6)); t.destination = {7, cur.mapId == 2 ? 3u : 2u, 70};
        CharacterOp o; o.opId = 0x50066; o.fingerprint = 0x6666;
        h.dropCommitReplies(1);
        GS_CHECK(s.ArmNextOp(o));
        GS_CHECK(s.IssueTransferTicket(cur, f, t).error() == Error::Io);
        GS_CHECK(s.ArmNextOp(o));
        GS_CHECK(s.IssueTransferTicket(cur, f, t).error() == Error::NotOwner);  // released by the lost commit
        h.dropCommitReplies(0);
        auto r = s.LookupTransferReceipt(t.transferId);
        GS_CHECK(r.ok() && r.value().found && r.value().opId == o.opId && r.value().fingerprint == o.fingerprint &&
                 r.value().characterId == c && r.value().destination == t.destination);
        if (h.ticketRows) GS_CHECK(h.ticketRows().size() == rowsBefore + 1);
        auto ok = claim(T, t.ticketHash, attemptOf(7), t.destination);  // the original ticket works
        GS_CHECK(ok.ok() && ok.value().transferId == t.transferId);
        if (ok) GS_CHECK(s.ReleaseCharacterLease(fenceOf(T, ok.value().lease.epoch)).ok());
    }

    // ---- purge: only rows past expiry + retention, bounded batches, oldest first
    {
        auto p0 = s.PurgeTransferTickets(1000);
        GS_CHECK(p0.ok() && p0.value() == 0);  // nothing is old enough yet
        if (h.execSql && h.ticketRows) {
            const size_t n = h.ticketRows().size();
            GS_CHECK(n >= 4);
            GS_CHECK(h.execSql("UPDATE transfer_tickets SET expires_db_ms = expires_db_ms - " +
                               std::to_string(kTransferTicketRetentionMs + 3600000) + " WHERE character_id=" + std::to_string(c)));
            auto p1 = s.PurgeTransferTickets(2);
            GS_CHECK(p1.ok() && p1.value() == 2);
            GS_CHECK(h.ticketRows().size() == n - 2);
            auto p2 = s.PurgeTransferTickets(1000);
            GS_CHECK(p2.ok() && p2.value() == n - 2);
            GS_CHECK(h.ticketRows().empty());
            auto gone = s.LookupTransferReceipt(i1.id);
            GS_CHECK(gone.ok() && !gone.value().found);
        }
    }
}


// Regression (claimed-slot ABA, reviewer repro): the target node claims a ticket (exclusive lease epoch E), then a
// NORMAL acquire by the SAME node/boot must not Keep (reuse E): it is LeaseHeld inside the finalize window. So a later
// release of the claim fence can never drop a normal player's lease, and the claim still finalizes.
inline void RunClaimedReacquire(IGameStore& s)
{
    using mmo::store::NodeIdentity;
    auto acc = s.CreateAccount("ReacqAcct", "secret8");
    GS_CHECK(acc.ok());
    if (!acc) return;
    auto cr = s.CreateCharacter(acc.value(), "Reacq", 0);
    GS_CHECK(cr.ok());
    if (!cr) return;
    const CharacterId c = cr.value();
    const NodeIdentity source{61, 0x6161}, target{62, 0x6262};
    auto sl = s.AcquireCharacterLease(c, source, 30000);
    GS_CHECK(sl.ok());
    if (!sl) return;
    auto rec = s.LoadCharacter(c);
    GS_CHECK(rec.ok());
    if (!rec) return;
    TransferTicketIssue issue;
    issue.transferId.fill(0x61);
    issue.ticketHash.fill(0x62);
    issue.destination = {1, rec.value().mapId == 2 ? 3u : 2u, 1};
    issue.x = 5.5f;
    issue.y = 6.5f;
    GS_CHECK(s.ArmNextOp(CharacterOp{0x61000, 0x61}));
    GS_CHECK(s.IssueTransferTicket(rec.value(), CharacterFence{c, source, sl.value().epoch}, issue).ok());
    TransferClaim claim;
    claim.ticketHash = issue.ticketHash;
    claim.clientAttempt.fill(0x63);
    claim.destination = issue.destination;
    auto claimed = s.ClaimTransferTicket(claim, target, 30000);
    GS_CHECK(claimed.ok());
    if (!claimed) return;
    const CharacterFence cf{c, target, claimed.value().lease.epoch};
    // Same owner, normal acquire, inside the window: refused, nothing changed (no Keep, ticket still claimed).
    GS_CHECK(s.AcquireCharacterLease(c, target, 30000).error() == Error::LeaseHeld);
    auto rcpt = s.LookupTransferReceipt(issue.transferId);
    GS_CHECK(rcpt.ok() && rcpt.value().found && rcpt.value().state == TransferState::Claimed);
    GS_CHECK(s.RenewCharacterLease(cf, 30000).ok());  // the claim fence is intact
    // The claim finalizes; then a same-owner normal acquire is the ordinary Keep of a finalized session lease.
    GS_CHECK(s.FinalizeTransferClaim(issue.transferId, claim.clientAttempt, cf).ok());
    auto normal = s.AcquireCharacterLease(c, target, 30000);
    GS_CHECK(normal.ok() && normal.value().epoch == cf.epoch);
    GS_CHECK(s.ReleaseCharacterLease(cf).ok());
}

} // namespace gs_contract
