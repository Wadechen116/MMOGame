// Persistence lane tests. Usage: persistence_tests <scratch dir>
#include "Crypto.h"
#include "service_factory_opener.h"
#include "Persistence.h"
#include "PersistenceService.h"

#include "sqlite3.h"

#include <cstdio>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>

using namespace mmo::persist;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static std::string Hex(const crypto::Bytes& b) { return crypto::ToHex(b.data(), b.size()); }
// Bytes of a C string. (Never build a range from two separate literals: MSVC Debug does not pool them.)
static crypto::Bytes B(const char* s) { return crypto::Bytes(s, s + std::strlen(s)); }

static void TestCrypto()
{
    // PBKDF2-HMAC-SHA256 vectors (RFC 7914 section 11)
    crypto::Bytes salt1 = B("salt");
    CHECK(Hex(crypto::Pbkdf2HmacSha256("passwd", salt1, 1, 64)) ==
          "55ac046e56e3089fec1691c22544b605f94185216dde0465e68b9d57c20dacbc49ca9cccf179b645991664b39d77ef317c71b845b1e30bd509112041d3a19783");
    crypto::Bytes salt2 = B("NaCl");
    CHECK(Hex(crypto::Pbkdf2HmacSha256("Password", salt2, 80000, 64)) ==
          "4ddcd8f60b98be21830cee5ef22701f9641a4418d04c0414aeff08876b34ab56a1d425a1225833549adb841b51c9b3176a272bdebba1d078478f62b397f33c8d");
    // Widely published PBKDF2-HMAC-SHA256 vectors (RFC 6070 inputs)
    crypto::Bytes salt3 = B("salt");
    CHECK(Hex(crypto::Pbkdf2HmacSha256("password", salt3, 1, 32)) == "120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b");
    CHECK(Hex(crypto::Pbkdf2HmacSha256("password", salt3, 4096, 32)) == "c5e478d59288c841aa530db6845c4c8d962893a001ce4e11a4963873aa98134a");
    const char* s4 = "saltSALTsaltSALTsaltSALTsaltSALTsalt";
    crypto::Bytes salt4 = B(s4);
    CHECK(Hex(crypto::Pbkdf2HmacSha256("passwordPASSWORDpassword", salt4, 4096, 40)) ==
          "348c89dbcbd32b2f32d814b8116e84cf2b17347ebc1800181c4e2a1fb8dd53e1c635518c7dac47e9");
    // RNG produces distinct output
    CHECK(crypto::RandomBytes(16) != crypto::RandomBytes(16));
    CHECK(crypto::RandomBytes(0).empty());

    // Encoded hash round trip + tamper + bounds
    std::string enc = crypto::HashPassword("hunter22", 1000);
    CHECK(enc.rfind("$pbkdf2-sha256$1000$", 0) == 0);
    CHECK(crypto::VerifyPassword("hunter22", enc));
    CHECK(!crypto::VerifyPassword("hunter23", enc));
    CHECK(crypto::HashPassword("hunter22", 1000) != enc);  // random salt
    std::string bad = enc; bad.back() = bad.back() == '0' ? '1' : '0';
    CHECK(!crypto::VerifyPassword("hunter22", bad));
    CHECK(!crypto::VerifyPassword("x", "garbage"));
    const std::string salt16(32, 'a'), hash32(64, 'b');
    CHECK(!crypto::VerifyPassword("x", "$pbkdf2-sha256$0$" + salt16 + "$" + hash32));          // iterations too low
    CHECK(!crypto::VerifyPassword("x", "$pbkdf2-sha256$999999999$" + salt16 + "$" + hash32));  // too high: rejected before KDF
    CHECK(!crypto::VerifyPassword("x", "$pbkdf2-sha256$2000001$" + salt16 + "$" + hash32));
    CHECK(!crypto::VerifyPassword("x", "$pbkdf2-sha256$01000$" + salt16 + "$" + hash32));      // leading zero
    CHECK(!crypto::VerifyPassword("x", "$pbkdf2-sha256$1000$" + std::string(34, 'a') + "$" + hash32));  // salt not 16 bytes
    CHECK(!crypto::VerifyPassword("x", "$pbkdf2-sha256$1000$" + salt16 + "$" + std::string(62, 'b'))); // truncated digest
    CHECK(!crypto::VerifyPassword("x", "$pbkdf2-sha256$1000$aa$" + hash32));                   // short salt
    CHECK(!crypto::VerifyPassword("x", "$pbkdf2-sha256$1000$" + salt16 + "$bb"));              // short hash
    CHECK(!crypto::VerifyPassword("x", "$pbkdf2-sha256$1000$" + std::string(32, 'z') + "$" + hash32));  // non-hex
    CHECK(!crypto::VerifyPassword("x", "$pbkdf2-sha256$1000$" + salt16 + "$" + std::string(1000, 'b')));
    CHECK(crypto::NeedsRehash(enc, 2000) && !crypto::NeedsRehash(enc, 1000) && crypto::NeedsRehash("garbage", 1000));
    bool threw = false;
    try { crypto::HashPassword("x", 10); } catch (const crypto::CryptoError&) { threw = true; }
    CHECK(threw);
}

static void TestDatabase(const std::string& dir)
{
    const std::string path = dir + "/persist_test.db";
    std::remove(path.c_str());
    std::remove((path + "-wal").c_str());
    std::remove((path + "-shm").c_str());

    AccountId acc = 0, acc2 = 0;
    CharacterId cid = 0;
    CharacterRecord saved;
    {
        auto dbr = Database::Open(path);
        CHECK(dbr.ok());
        if (!dbr) return;
        Database& db = *dbr.value();
        CHECK(db.SchemaVersion() == 15);

        AccountRepo accounts(db, 1000);
        auto a = accounts.Create("Alice_01", "secret123");
        CHECK(a.ok());
        acc = a.ok() ? a.value() : 0;
        CHECK(accounts.Create("alice_01", "other999").error() == Error::UsernameTaken);  // case-insensitive
        CHECK(accounts.Create("ab", "secret123").error() == Error::InvalidInput);
        CHECK(accounts.Create("bad name", "secret123").error() == Error::InvalidInput);
        CHECK(accounts.Create("x'); DROP TABLE accounts;--", "secret123").error() == Error::InvalidInput);
        CHECK(accounts.Create("bob_77", "12345").error() == Error::InvalidInput);
        auto b = accounts.Create("bob_77", "password1");
        CHECK(b.ok());
        acc2 = b.ok() ? b.value() : 0;

        auto l = accounts.VerifyLogin("ALICE_01", "secret123");
        CHECK(l.ok() && l.value() == acc);
        CHECK(accounts.VerifyLogin("Alice_01", "wrong").error() == Error::InvalidCredentials);
        CHECK(accounts.VerifyLogin("nobody", "secret123").error() == Error::InvalidCredentials);
        CHECK(accounts.VerifyLogin("", "").error() == Error::InvalidCredentials);

        // Stored hash is not the plaintext
        {
            sqlite3_stmt* s = nullptr;
            sqlite3_prepare_v2(db.Handle(), "SELECT password_hash FROM accounts WHERE id = ?1", -1, &s, nullptr);
            sqlite3_bind_int64(s, 1, acc);
            CHECK(sqlite3_step(s) == SQLITE_ROW);
            std::string h = reinterpret_cast<const char*>(sqlite3_column_text(s, 0));
            CHECK(h.find("secret123") == std::string::npos && h.rfind("$pbkdf2-sha256$", 0) == 0);
            sqlite3_finalize(s);
        }

        CharacterRepo chars(db);
        auto c = chars.Create(acc, "Hero", 2);
        CHECK(c.ok());
        cid = c.ok() ? c.value() : 0;
        CHECK(chars.Create(acc2, "hero", 1).error() == Error::NameTaken);
        CHECK(chars.Create(999999, "Ghost", 1).error() == Error::ForeignKey);
        CHECK(chars.Create(acc, "Bad", 16).error() == Error::InvalidInput);
        CHECK(chars.Create(acc, "H", 1).error() == Error::InvalidInput);
        CHECK(chars.Create(acc, "Second", 0).ok());
        auto list = chars.ListByAccount(acc);
        CHECK(list.ok() && list.value().size() == 2);
        CHECK(chars.ListByAccount(acc2).ok() && chars.ListByAccount(acc2).value().empty());

        auto ld = chars.Load(cid);
        CHECK(ld.ok());
        if (!ld) return;
        saved = ld.value();
        CHECK(saved.name == "Hero" && saved.classId == 2 && saved.level == 1 && saved.accountId == acc);
        saved.level = 42; saved.exp = 1234567890123LL; saved.hp = 900; saved.mp = 300; saved.gold = 5000;
        saved.mapId = 3; saved.x = 12.5f; saved.y = -7.25f;
        saved.str = 10; saved.dex = 20; saved.intel = 30; saved.vit = 40;
        saved.inventory = {{0, 101, 1}, {1, 202, 5}, {7, 303, 99}};
        saved.equipment = {{0, 500}, {3, 501}};
        CHECK(chars.Save(saved).ok());

        // Mid-save failure must roll back everything: a test-only trigger aborts the 2nd inventory insert.
        CHECK(sqlite3_exec(db.Handle(), "CREATE TEMP TRIGGER fail_777 BEFORE INSERT ON inventory WHEN NEW.item_id = 777 "
                                        "BEGIN SELECT RAISE(ABORT, 'injected'); END;", nullptr, nullptr, nullptr) == SQLITE_OK);
        CharacterRecord broken = saved;
        broken.level = 99; broken.gold = 1;
        broken.inventory = {{0, 111, 1}, {1, 777, 1}};
        CHECK(!chars.Save(broken).ok());
        CHECK(sqlite3_exec(db.Handle(), "DROP TRIGGER temp.fail_777", nullptr, nullptr, nullptr) == SQLITE_OK);
        auto after = chars.Load(cid);
        CHECK(after.ok() && after.value().level == 42 && after.value().gold == 5000 && after.value().inventory == saved.inventory);

        // CHECK constraint violations
        CharacterRecord neg = saved; neg.gold = -1;
        CHECK(chars.Save(neg).error() == Error::InvalidInput);
        CharacterRecord zero = saved; zero.inventory = {{0, 101, 0}};
        CHECK(chars.Save(zero).error() == Error::InvalidInput);
        auto rejects = [&](auto mutate) { CharacterRecord x = saved; mutate(x); return chars.Save(x).error() == Error::InvalidInput; };
        CHECK(rejects([](CharacterRecord& x) { x.x = std::numeric_limits<float>::infinity(); }));
        CHECK(rejects([](CharacterRecord& x) { x.y = std::numeric_limits<float>::quiet_NaN(); }));
        CHECK(rejects([](CharacterRecord& x) { x.level = 0; }));
        CHECK(rejects([](CharacterRecord& x) { x.level = 1001; }));
        CHECK(rejects([](CharacterRecord& x) { x.hp = -1; }));
        CHECK(rejects([](CharacterRecord& x) { x.exp = -5; }));
        CHECK(rejects([](CharacterRecord& x) { x.inventory = {{0, 1, 1}, {0, 2, 1}}; }));   // duplicate slot
        CHECK(rejects([](CharacterRecord& x) { x.inventory = {{256, 1, 1}}; }));
        CHECK(rejects([](CharacterRecord& x) { x.inventory = {{0, 0, 1}}; }));
        CHECK(rejects([](CharacterRecord& x) { x.inventory = {{0, 1, 1000001}}; }));
        CHECK(rejects([](CharacterRecord& x) { x.inventory.assign(257, {0, 1, 1}); }));
        CHECK(rejects([](CharacterRecord& x) { x.equipment = {{3, 1}, {3, 2}}; }));
        CHECK(rejects([](CharacterRecord& x) { x.equipment = {{32, 1}}; }));
        CHECK(chars.Load(cid).value().level == 42);  // nothing written by rejected saves

        // Load inside a caller's open transaction must not commit the caller's pending writes.
        CHECK(sqlite3_exec(db.Handle(), "BEGIN", nullptr, nullptr, nullptr) == SQLITE_OK);
        CHECK(sqlite3_exec(db.Handle(), ("UPDATE characters SET gold = 777 WHERE id=" + std::to_string(cid)).c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
        CHECK(chars.Load(cid).ok() && chars.Load(cid).value().gold == 777);
        CHECK(GuildRepo(db).Load(1).error() == Error::NotFound);
        CHECK(sqlite3_get_autocommit(db.Handle()) == 0);  // caller's txn still open
        CHECK(sqlite3_exec(db.Handle(), "ROLLBACK", nullptr, nullptr, nullptr) == SQLITE_OK);
        CHECK(chars.Load(cid).value().gold == 5000);
        // Save nested in a caller's txn rolls back with the caller.
        CHECK(sqlite3_exec(db.Handle(), "BEGIN", nullptr, nullptr, nullptr) == SQLITE_OK);
        CharacterRecord nested = saved; nested.gold = 1;
        CHECK(chars.Save(nested).ok());
        CHECK(sqlite3_exec(db.Handle(), "ROLLBACK", nullptr, nullptr, nullptr) == SQLITE_OK);
        CHECK(chars.Load(cid).value().gold == 5000);

        CharacterRecord missing = saved; missing.id = 999999;
        CHECK(chars.Save(missing).error() == Error::NotFound);
        CHECK(chars.Load(999999).error() == Error::NotFound);
    }

    // Reopen: data survived, migration idempotent.
    {
        auto dbr = Database::Open(path);
        CHECK(dbr.ok());
        if (!dbr) return;
        Database& db = *dbr.value();
        CHECK(db.SchemaVersion() == 15);
        CHECK(AccountRepo(db, 1000).VerifyLogin("alice_01", "secret123").ok());
        {
            auto stored = [&]() {
                sqlite3_stmt* s = nullptr;
                sqlite3_prepare_v2(db.Handle(), "SELECT password_hash FROM accounts WHERE username='bob_77'", -1, &s, nullptr);
                sqlite3_step(s);
                std::string v = reinterpret_cast<const char*>(sqlite3_column_text(s, 0));
                sqlite3_finalize(s);
                return v;
            };
            CHECK(stored().rfind("$pbkdf2-sha256$1000$", 0) == 0);
            CHECK(AccountRepo(db, 2000).VerifyLogin("bob_77", "wrongpw").error() == Error::InvalidCredentials);
            CHECK(stored().rfind("$pbkdf2-sha256$1000$", 0) == 0);   // no upgrade on failed login
            CHECK(AccountRepo(db, 2000).VerifyLogin("bob_77", "password1").ok());
            CHECK(stored().rfind("$pbkdf2-sha256$2000$", 0) == 0);   // upgraded on success
            CHECK(AccountRepo(db, 1000).VerifyLogin("bob_77", "password1").ok());
        }
        auto ld = CharacterRepo(db).Load(cid);
        CHECK(ld.ok());
        if (ld) {
            const auto& r = ld.value();
            CHECK(r.level == 42 && r.exp == 1234567890123LL && r.hp == 900 && r.mp == 300 && r.gold == 5000);
            CHECK(r.mapId == 3 && r.x == 12.5f && r.y == -7.25f);
            CHECK(r.str == 10 && r.dex == 20 && r.intel == 30 && r.vit == 40);
            CHECK(r.inventory == saved.inventory && r.equipment == saved.equipment);
        }
        // Clearing inventory persists as empty
        CharacterRecord cleared = ld.value();
        cleared.inventory.clear();
        CHECK(CharacterRepo(db).Save(cleared).ok());
        CHECK(CharacterRepo(db).Load(cid).value().inventory.empty());
        CHECK(CharacterRepo(db).Load(cid).value().equipment == saved.equipment);

        // Cascade: deleting the account removes characters and items.
        CHECK(sqlite3_exec(db.Handle(), ("DELETE FROM accounts WHERE id=" + std::to_string(acc)).c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
        CHECK(CharacterRepo(db).Load(cid).error() == Error::NotFound);

        // Simulate a DB written by a newer server build.
        CHECK(sqlite3_exec(db.Handle(), "PRAGMA user_version = 99", nullptr, nullptr, nullptr) == SQLITE_OK);
    }
    {
        auto dbr = Database::Open(path);
        CHECK(!dbr.ok() && dbr.error() == Error::Io);  // refuse unknown newer schema
    }
}

static void TestGuilds(const std::string& dir)
{
    const std::string path = dir + "/guild_test.db";
    for (const char* sfx : {"", "-wal", "-shm"}) std::remove((path + sfx).c_str());
    auto dbr = Database::Open(path);
    CHECK(dbr.ok());
    if (!dbr) return;
    Database& db = *dbr.value();
    AccountRepo accounts(db, 1000);
    CharacterRepo chars(db);
    GuildRepo guilds(db);
    AccountId a = accounts.Create("guildacc", "password1").value();
    CharacterId lead = chars.Create(a, "Lead", 0).value();
    CharacterId m1 = chars.Create(a, "MemberOne", 1).value();
    CharacterId m2 = chars.Create(a, "MemberTwo", 2).value();
    CharacterId loner = chars.Create(a, "Loner", 3).value();

    auto g = guilds.Create(lead, "Knights");
    CHECK(g.ok());
    GuildId gid = g.value();
    CHECK(guilds.Create(loner, "knights").error() == Error::NameTaken);
    CHECK(guilds.Create(lead, "Other").error() == Error::AlreadyInGuild);
    CHECK(guilds.Create(999999, "Ghosts").error() == Error::ForeignKey);
    CHECK(guilds.Create(loner, "x").error() == Error::InvalidInput);
    CHECK(guilds.AddMember(gid, m1).ok());
    CHECK(guilds.AddMember(gid, m2).ok());
    CHECK(guilds.AddMember(gid, m1).error() == Error::AlreadyInGuild);
    CHECK(guilds.AddMember(999999, loner).error() == Error::NotFound);
    CHECK(guilds.AddMember(gid, 999999).error() == Error::ForeignKey);
    CHECK(guilds.FindByCharacter(m1).ok() && guilds.FindByCharacter(m1).value() == gid);
    CHECK(guilds.FindByCharacter(loner).error() == Error::NotInGuild);

    CHECK(guilds.SetRank(gid, m1, GuildRank::Officer).ok());
    CHECK(guilds.SetRank(gid, lead, GuildRank::Member).error() == Error::InvalidInput);
    CHECK(guilds.SetRank(gid, m1, GuildRank::Leader).error() == Error::InvalidInput);
    CHECK(guilds.SetRank(gid, loner, GuildRank::Officer).error() == Error::NotInGuild);
    auto r = guilds.Load(gid);
    CHECK(r.ok() && r.value().members.size() == 3 && r.value().leaderId == lead);
    CHECK(r.ok() && r.value().members[0].characterId == lead && r.value().members[0].rank == GuildRank::Leader);
    CHECK(r.ok() && r.value().members[1].characterId == m1 && r.value().members[1].name == "MemberOne");

    CHECK(guilds.TransferLeader(gid, m2).ok());
    r = guilds.Load(gid);
    CHECK(r.ok() && r.value().leaderId == m2 && r.value().members[0].characterId == m2);
    int leaders = 0;
    for (auto& m : r.value().members) leaders += m.rank == GuildRank::Leader;
    CHECK(leaders == 1);
    CHECK(guilds.TransferLeader(gid, loner).error() == Error::NotInGuild);

    CHECK(guilds.RemoveMember(gid, lead).ok());  // old leader now officer: plain leave
    CHECK(guilds.RemoveMember(gid, lead).error() == Error::NotInGuild);
    CHECK(guilds.Load(gid).value().members.size() == 2);
    CHECK(guilds.RemoveMember(gid, m2).ok());    // leader leaves -> disband
    CHECK(guilds.Load(gid).error() == Error::NotFound);
    CHECK(guilds.FindByCharacter(m1).error() == Error::NotInGuild);

    // Deleting the leader character disbands via trigger; deleting a member removes membership.
    GuildId g2 = guilds.Create(m1, "Second").value();
    CHECK(guilds.AddMember(g2, loner).ok());
    CHECK(sqlite3_exec(db.Handle(), ("DELETE FROM characters WHERE id=" + std::to_string(loner)).c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
    CHECK(guilds.Load(g2).value().members.size() == 1);
    CHECK(sqlite3_exec(db.Handle(), ("DELETE FROM characters WHERE id=" + std::to_string(m1)).c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
    CHECK(guilds.Load(g2).error() == Error::NotFound);
}

static void TestService(const std::string& dir)
{
    const std::string path = dir + "/service_test.db";
    for (const char* sfx : {"", "-wal", "-shm"}) std::remove((path + sfx).c_str());
    auto wait = [](PersistenceService& s, size_t n) {
        s.Flush();
        auto r = s.DrainReplies();
        CHECK(r.size() == n);
        return r;
    };
    CharacterRecord rec;
    {
        auto sr = PersistenceService::Start(WithFactoryOpener({path, 1000, 64, 32}));
        CHECK(sr.ok());
        if (!sr) return;
        auto& s = *sr.value();
        CHECK(s.SchemaVersion() == 15);
        CHECK(s.PostRegister(1, "svcuser", "password1"));
        CHECK(s.PostRegister(2, "SVCUSER", "password1"));
        CHECK(s.PostLogin(3, "svcuser", "password1"));
        CHECK(s.PostLogin(4, "svcuser", "nope"));
        auto r = wait(s, 4);
        CHECK(r[0].ticket == 1 && r[0].kind == Reply::Kind::Register && r[0].error == Error::Ok);
        CHECK(r[1].ticket == 2 && r[1].error == Error::UsernameTaken);
        CHECK(r[2].ticket == 3 && r[2].error == Error::Ok && r[2].account == r[0].account);
        CHECK(r[3].ticket == 4 && r[3].error == Error::InvalidCredentials);
        AccountId acc = r[0].account;

        CHECK(s.PostSelectOrCreate(5, acc, "SvcHero", 1));
        r = wait(s, 1);
        CHECK(r[0].error == Error::Ok && r[0].created && r[0].character.name == "SvcHero" && r[0].character.classId == 1);
        rec = r[0].character;
        rec.level = 7; rec.x = 33.5f; rec.inventory = {{2, 9, 3}};
        s.PostSave(6, rec);
        // FIFO: save then select-existing sees saved state; class arg ignored, never reset.
        CHECK(s.PostSelectOrCreate(7, acc, "svchero", 3));
        r = wait(s, 2);
        CHECK(r[0].kind == Reply::Kind::Save && r[0].error == Error::Ok);
        CHECK(r[1].error == Error::Ok && !r[1].created && r[1].character.id == rec.id);
        CHECK(r[1].character.level == 7 && r[1].character.x == 33.5f && r[1].character.classId == 1);
        CHECK(r[1].character.inventory == rec.inventory);

        CHECK(s.PostRegister(8, "other1", "password1"));
        r = wait(s, 1);
        CHECK(s.PostSelectOrCreate(9, r[0].account, "SVCHERO", 0));  // another account's name
        r = wait(s, 1);
        CHECK(r[0].error == Error::NameTaken);
        CharacterRecord bad = rec; bad.level = 0;
        s.PostSave(10, bad);
        r = wait(s, 1);
        CHECK(r[0].error == Error::InvalidInput);
        CHECK(s.DrainReplies().empty());
    }
    // Guild operations through the service.
    {
        auto sr = PersistenceService::Start(WithFactoryOpener({path, 1000, 64, 32}));
        CHECK(sr.ok());
        if (!sr) return;
        auto& s = *sr.value();
        CHECK(s.PostRegister(20, "gsvc1", "password1"));
        CHECK(s.PostRegister(21, "gsvc2", "password1"));
        auto r = wait(s, 2);
        AccountId a1 = r[0].account, a2 = r[1].account;
        CHECK(s.PostSelectOrCreate(22, a1, "GLeader", 0));
        CHECK(s.PostSelectOrCreate(23, a2, "GMember", 1));
        r = wait(s, 2);
        CharacterRecord leader = r[0].character, member = r[1].character;
        CHECK(!r[0].guildExists && r[0].guildId == 0);

        // Create: cost-paid record + guild in one transaction.
        CharacterRecord paid = leader; paid.gold = 0;  // 1000 "paid" from a notional 1000
        CHECK(s.PostGuildCreate(24, paid, 1000, "SvcGuild"));
        r = wait(s, 1);
        CHECK(r[0].kind == Reply::Kind::GuildCreate && r[0].error == Error::Ok && r[0].guildExists);
        CHECK(r[0].guild.name == "SvcGuild" && r[0].guild.members.size() == 1 && r[0].goldDelta == 1000);
        GuildId gid = r[0].guildId;

        // Failed create (name taken) rolls back the paid save too.
        CharacterRecord memberPaid = member; memberPaid.gold = 0; memberPaid.level = 33;
        CHECK(s.PostGuildCreate(25, memberPaid, 1000, "svcguild"));
        r = wait(s, 1);
        CHECK(r[0].error == Error::NameTaken && r[0].goldDelta == 1000 && r[0].character.id == member.id);
        CHECK(s.PostSelectOrCreate(26, a2, "GMember", 1));
        r = wait(s, 1);
        CHECK(r[0].character.level == 1);  // the save inside the failed transaction was rolled back

        CHECK(s.PostGuildJoin(27, gid, member.id, 1));  // capacity 1: full
        r = wait(s, 1);
        CHECK(r[0].error == Error::GuildFull && r[0].guildExists && r[0].guild.members.size() == 1);
        CHECK(s.PostGuildJoin(28, gid, member.id, 50));
        CHECK(s.PostGuildJoin(29, gid, member.id, 50));
        CHECK(s.PostGuildJoin(30, 999999, member.id, 50));
        r = wait(s, 3);
        CHECK(r[0].error == Error::Ok && r[0].guild.members.size() == 2);
        CHECK(r[1].error == Error::AlreadyInGuild);
        CHECK(r[2].error == Error::NotFound && !r[2].guildExists);

        // Login/select restores the guild.
        CHECK(s.PostSelectOrCreate(31, a2, "GMember", 1));
        r = wait(s, 1);
        CHECK(r[0].guildExists && r[0].guildId == gid && r[0].guild.members.size() == 2);

        CHECK(s.PostGuildLeave(32, gid, member.id));
        CHECK(s.PostGuildLeave(33, gid, member.id));
        r = wait(s, 2);
        CHECK(r[0].error == Error::Ok && r[0].guildExists && r[0].guild.members.size() == 1);
        CHECK(r[1].error == Error::NotInGuild);
        CHECK(s.PostGuildLeave(34, gid, leader.id));  // leader leaves -> disband
        r = wait(s, 1);
        CHECK(r[0].error == Error::Ok && !r[0].guildExists);

        // AddGold: atomic increment, never below zero, NotFound for unknown ids.
        CHECK(s.PostAddGold(35, member.id, 250));
        CHECK(s.PostAddGold(36, member.id, -100000));
        CHECK(s.PostAddGold(37, 999999, 5));
        r = wait(s, 3);
        CHECK(r[0].error == Error::Ok && r[1].error == Error::InvalidInput && r[2].error == Error::NotFound);
        CHECK(s.PostSelectOrCreate(38, a2, "GMember", 1));
        r = wait(s, 1);
        CHECK(r[0].character.gold == member.gold + 250);
    }
    // In-flight budget: clients get maxInflight - saveReserve; saves coalesce per character; destructor drains.
    {
        auto sr = PersistenceService::Start(WithFactoryOpener({path, 200000, 6, 4}));  // slow KDF keeps the worker busy; client budget 2
        CHECK(sr.ok());
        if (!sr) return;
        auto& s = *sr.value();
        int accepted = 0;
        for (int i = 0; i < 10; ++i) accepted += s.PostLogin(100 + i, "svcuser", "password1") ? 1 : 0;
        CHECK(accepted == 2);  // undrained replies still count, so the budget is exact
        rec.level = 9;
        for (int i = 0; i < 50; ++i) CHECK(s.PostSave(200 + i, rec));  // coalesced into one queued save
        CHECK(s.Inflight() <= 3);
        int savesAccepted = 0;
        for (int i = 0; i < 10; ++i) {
            CharacterRecord other = rec;
            other.id = 100000 + i;  // distinct characters cannot coalesce
            savesAccepted += s.PostSave(300 + i, other) ? 1 : 0;
        }
        CHECK(savesAccepted >= 3 && savesAccepted <= 4);
        CHECK(s.Inflight() == 6);
        s.Flush();  // must not deadlock with a full budget
        auto r = s.DrainReplies();
        CHECK(r.size() == 6);
        CHECK(s.Inflight() == 0);
        CHECK(s.PostLogin(400, "svcuser", "password1"));  // budget free again
        rec.level = 10;
        CHECK(s.PostSave(401, rec));
    }  // destructor completes everything
    {
        auto dbr = Database::Open(path);
        CHECK(dbr.ok() && CharacterRepo(*dbr.value()).Load(rec.id).value().level == 10);
    }
    // Open failure is reported, not thrown or hung.
    auto bad = PersistenceService::Start(WithFactoryOpener({dir + "/no_such_dir/x.db", 1000, 64, 32}));
    CHECK(!bad.ok() && bad.error() == Error::Io);
}

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);  // keep output even if the process dies
    std::string dir = argc > 1 ? argv[1] : ".";
    std::printf("persistence_tests: start dir=%s\n", dir.c_str());
    try {
        std::printf("[crypto]\n");   TestCrypto();
        std::printf("[database]\n"); TestDatabase(dir);
        std::printf("[guilds]\n");   TestGuilds(dir);
        std::printf("[service]\n");  TestService(dir);
    } catch (const std::exception& e) {
        std::printf("FAIL uncaught exception after %d checks: %s\n", g_pass + g_fail, e.what());
        return 1;
    }
    std::printf("persistence_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
