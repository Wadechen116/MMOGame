// Character lease integration (owner: Claude): two PersistenceService workers (two "game servers", different
// node/boot) on one SQLite file, SaveCoordinator lease-loss handling and the GameServer decision helpers.
// Usage: character_lease_tests <scratch dir>
#include "CharacterLease.h"
#include "service_factory_opener.h"
#include "PersistenceService.h"
#include "SaveCoordinator.h"

#include "SqliteGameStore.h"
#include "sqlite3.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>

using namespace mmo;
using namespace mmo::persist;

static int g_pass = 0, g_fail = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static void SleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

static void Exec(const std::string& path, const std::string& sql)
{
    sqlite3* db = nullptr;
    CHECK(sqlite3_open(path.c_str(), &db) == SQLITE_OK);
    sqlite3_busy_timeout(db, 5000);
    CHECK(sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
    sqlite3_close(db);
}

static PersistenceService::Config Cfg(const std::string& path, uint64_t node, uint64_t boot)
{
    PersistenceService::Config c;
    c.dbPath = path;
    c.kdfIterations = 1000;
    c.maxInflight = 64;
    c.saveReserve = 32;
    c.node = store::NodeIdentity{node, boot};
    c.characterLeaseTtlMs = 1000;
    c.leaseRenewMs = 100;
    return WithFactoryOpener(c);
}

// Waits for the next reply of `kind` (other kinds are returned in `others`).
static Reply Next(PersistenceService& s, Reply::Kind kind, std::vector<Reply>* others = nullptr)
{
    for (int i = 0; i < 200; i++) {
        s.Flush();
        for (auto& r : s.DrainReplies()) {
            if (r.kind == kind) return r;
            if (others) others->push_back(r);
        }
        SleepMs(10);
    }
    Reply none;
    none.error = Error::Io;
    none.ticket = ~0ull;
    return none;
}

static void TestHelpers()
{
    CHECK(core::IsLeaseLoss(Error::NotOwner) && core::IsLeaseLoss(Error::LeaseExpired));
    CHECK(!core::IsLeaseLoss(Error::LeaseHeld) && !core::IsLeaseLoss(Error::Io) && !core::IsLeaseLoss(Error::StaleSnapshot));
    CHECK(std::string(core::SelectErrorMessage(Error::LeaseHeld)) == "character is online on another server");
    CHECK(std::string(core::SelectErrorMessage(Error::NameTaken)) == "Character name already taken");
    CHECK(std::string(core::SelectErrorMessage(Error::Io)) == "Server error");
    CHECK(core::PlanLeaseLost(true) == core::LeaseLostAction::Disconnect);
    CHECK(core::PlanLeaseLost(false) == core::LeaseLostAction::None);
    const uint64_t b1 = core::RandomBootId(), b2 = core::RandomBootId();
    CHECK(b1 != 0 && b2 != 0 && b1 != b2);
    CHECK(ToString(Error::NotOwner) == std::string("NotOwner") && ToString(Error::LeaseExpired) == std::string("LeaseExpired") &&
          ToString(Error::LeaseHeld) == std::string("LeaseHeld"));
    CHECK(int(Error::Io) == 11 && int(Error::NotOwner) == 12);  // existing numbering kept
}

static void TestStartValidation(const std::string& path)
{
    auto c = Cfg(path, 0, 5);
    CHECK(PersistenceService::Start(c).error() == Error::InvalidInput);  // node 0
    c = Cfg(path, 1, 0);
    CHECK(PersistenceService::Start(c).error() == Error::InvalidInput);  // boot 0
    c = Cfg(path, 1, 5);
    c.characterLeaseTtlMs = kMaxCharacterLeaseTtlMs + 1;
    CHECK(PersistenceService::Start(c).error() == Error::InvalidInput);
    c = Cfg(path, 1, 5);
    c.leaseRenewMs = c.characterLeaseTtlMs;
    CHECK(PersistenceService::Start(c).error() == Error::InvalidInput);  // renew must be shorter than the TTL
    c = Cfg(path, 1, 5);
    c.leaseSafetyMarginMs = 900;  // renew 100 + margin 900 >= TTL 1000
    CHECK(PersistenceService::Start(c).error() == Error::InvalidInput);
}

static void TestLocalDeadlineHelpers()
{
    using Clock = std::chrono::steady_clock;
    using ms = std::chrono::milliseconds;
    const auto t0 = Clock::now();
    CHECK(PersistenceService::LocalDeadline(t0, 30000, 5000) == t0 + ms(25000));
    CHECK(PersistenceService::LocalDeadline(t0, 3000, 5000) == t0);  // already unusable
    core::LeaseDeadline d{7, t0 + ms(100)};
    CHECK(core::LocalLeaseUsable(true, d, 7, t0));
    CHECK(!core::LocalLeaseUsable(true, d, 7, t0 + ms(100)));  // at the deadline: lost
    CHECK(!core::LocalLeaseUsable(true, d, 8, t0));            // other epoch
    CHECK(!core::LocalLeaseUsable(false, d, 7, t0));           // not published (dropped / abandoned)
    CHECK(!core::LocalLeaseUsable(true, d, 0, t0));
    // Tracker: lost is reported once and is sticky; a later extended deadline (late renew Ok) never revives it.
    core::LocalLeaseTracker tr;
    tr.OnAcquired(5, 7);
    core::LeaseDeadline pub = d;
    auto lookup = [&pub](int64_t, core::LeaseDeadline& out) { out = pub; return true; };
    CHECK(tr.Poll({5}, lookup, t0).empty() && !tr.IsLost(5));
    auto lost = tr.Poll({5}, lookup, t0 + ms(150));
    CHECK(lost.size() == 1 && lost[0] == 5 && tr.IsLost(5));
    pub.usableUntil = t0 + ms(60000);  // late renew
    CHECK(tr.Poll({5}, lookup, t0 + ms(200)).empty() && tr.IsLost(5));
    tr.OnAcquired(5, 8);  // a new session
    pub.epoch = 8;
    CHECK(tr.Poll({5}, lookup, t0 + ms(200)).empty() && !tr.IsLost(5));
    CHECK(tr.Poll({}, lookup, t0).empty() && !tr.Tracks(5));  // offline: forgotten
}

// Delegating store whose RenewCharacterLease blocks while g_block is set (a stalled worker).
static std::atomic<bool> g_block{false};
static std::atomic<bool> g_blockedInRenew{false};
class StallingStore final : public IGameStore {
public:
    explicit StallingStore(std::unique_ptr<IGameStore> in) : s_(std::move(in)) {}
    int SchemaVersion() const override { return s_->SchemaVersion(); }
    Result<AccountId> CreateAccount(const std::string& u, const std::string& p) override { return s_->CreateAccount(u, p); }
    Result<AccountId> VerifyLogin(const std::string& u, const std::string& p) override { return s_->VerifyLogin(u, p); }
    Result<CharacterId> CreateCharacter(AccountId a, const std::string& n, int32_t c) override { return s_->CreateCharacter(a, n, c); }
    Result<std::vector<CharacterRecord>> ListCharacters(AccountId a) override { return s_->ListCharacters(a); }
    Result<CharacterRecord> LoadCharacter(CharacterId id) override { return s_->LoadCharacter(id); }
    Result<Unit> SaveCharacter(const CharacterRecord& r) override { return s_->SaveCharacter(r); }
    Result<Unit> AddGold(CharacterId id, int64_t d) override { return s_->AddGold(id, d); }
    Result<GuildId> CreateGuild(CharacterId l, const std::string& n) override { return s_->CreateGuild(l, n); }
    Result<GuildId> SaveCharacterAndCreateGuild(const CharacterRecord& r, const std::string& n) override { return s_->SaveCharacterAndCreateGuild(r, n); }
    Result<Unit> AddGuildMember(GuildId g, CharacterId m, size_t x) override { return s_->AddGuildMember(g, m, x); }
    Result<Unit> RemoveGuildMember(GuildId g, CharacterId m) override { return s_->RemoveGuildMember(g, m); }
    Result<Unit> SetGuildRank(GuildId g, CharacterId m, GuildRank r) override { return s_->SetGuildRank(g, m, r); }
    Result<Unit> TransferGuildLeader(GuildId g, CharacterId m) override { return s_->TransferGuildLeader(g, m); }
    Result<GuildRecord> LoadGuild(GuildId g) override { return s_->LoadGuild(g); }
    Result<GuildId> FindGuildByCharacter(CharacterId c) override { return s_->FindGuildByCharacter(c); }
    Result<CharacterLease> AcquireCharacterLease(CharacterId id, const store::NodeIdentity& o, uint32_t ttl) override { return s_->AcquireCharacterLease(id, o, ttl); }
    Result<CharacterLease> RenewCharacterLease(const CharacterFence& f, uint32_t ttl) override
    {
        while (g_block.load()) { g_blockedInRenew = true; SleepMs(2); }
        g_blockedInRenew = false;
        return s_->RenewCharacterLease(f, ttl);
    }
    Result<Unit> ReleaseCharacterLease(const CharacterFence& f) override { return s_->ReleaseCharacterLease(f); }
    Result<Unit> SaveCharacter(const CharacterRecord& r, const CharacterFence& f) override { return s_->SaveCharacter(r, f); }
    Result<GuildId> SaveCharacterAndCreateGuild(const CharacterRecord& r, const std::string& n, const CharacterFence& f) override { return s_->SaveCharacterAndCreateGuild(r, n, f); }
    Result<Unit> AddGuildMember(GuildId g, CharacterId m, size_t x, const CharacterFence& f) override { return s_->AddGuildMember(g, m, x, f); }
    Result<Unit> RemoveGuildMember(GuildId g, CharacterId m, const CharacterFence& f) override { return s_->RemoveGuildMember(g, m, f); }
    Result<Unit> SetGuildRank(GuildId g, CharacterId m, GuildRank r, const CharacterFence& f) override { return s_->SetGuildRank(g, m, r, f); }
    Result<Unit> TransferGuildLeader(GuildId g, CharacterId m, const CharacterFence& f) override { return s_->TransferGuildLeader(g, m, f); }
    Result<Unit> KickGuildMember(GuildId g, CharacterId m, const CharacterFence& f) override { return s_->KickGuildMember(g, m, f); }
private:
    std::unique_ptr<IGameStore> s_;
};

// A stalled worker (renew blocked) cannot keep a character usable: the game-side tracker freezes it by the local
// deadline while the worker is still blocked; the late renew Ok afterwards does not revive it.
static void TestStalledWorker(const std::string& dir)
{
    using Clock = std::chrono::steady_clock;
    const std::string path = dir + "/character_lease_stall.db";
    for (const char* s : {"", "-wal", "-shm"}) std::remove((path + s).c_str());
    auto c = Cfg(path, 3, 0xC3);  // TTL 1000, renew 100, margin 1000/6 = 166
    c.opener = [path](std::string& error) -> std::unique_ptr<IGameStore> {
        auto st = SqliteGameStore::OpenUncappedForTest(path, 1000);
        if (!st) { error = ToString(st.error()); return nullptr; }
        return std::unique_ptr<IGameStore>(new StallingStore(std::move(st.value())));
    };
    auto sv = PersistenceService::Start(c);
    CHECK(sv.ok());
    if (!sv) return;
    PersistenceService& S = *sv.value();
    CHECK(S.LeaseSafetyMarginMs() == 166);
    CHECK(S.PostRegister(1, "StallUser", "secret1"));
    const Reply reg = Next(S, Reply::Kind::Register);
    CHECK(S.PostSelectOrCreate(2, reg.account, "Staller", 1));
    const Reply sel = Next(S, Reply::Kind::SelectOrCreate);
    CHECK(sel.error == Error::Ok && sel.leaseEpoch == 1);
    const CharacterId id = sel.character.id;
    core::LocalLeaseTracker tr;
    tr.OnAcquired(id, sel.leaseEpoch);
    auto lookup = [&S](int64_t cid, core::LeaseDeadline& d) { return S.LeaseDeadlineOf(cid, d); };
    PersistenceService::LeaseDeadline d0;
    CHECK(S.LeaseDeadlineOf(id, d0) && d0.epoch == 1 && d0.usableUntil > Clock::now());

    g_block = true;
    for (int i = 0; i < 500 && !g_blockedInRenew.load(); i++) SleepMs(2);
    CHECK(g_blockedInRenew.load());  // the worker is stuck inside a renew
    PersistenceService::LeaseDeadline d;
    CHECK(S.LeaseDeadlineOf(id, d));  // last published deadline (not extended while stalled)
    std::vector<int64_t> lost;
    Clock::time_point lostAt{};
    for (int i = 0; i < 3000 && lost.empty(); i++) {
        lost = tr.Poll({id}, lookup, Clock::now());
        if (lost.empty()) SleepMs(1); else lostAt = Clock::now();
    }
    CHECK(lost.size() == 1 && lost[0] == id && tr.IsLost(id));
    CHECK(lostAt >= d.usableUntil && lostAt < d.usableUntil + std::chrono::milliseconds(100));
    CHECK(g_blockedInRenew.load());  // frozen while the worker was still stalled
    // The game also freezes saves (SaveCoordinator) for a locally lost character.
    {
        core::SaveCoordinator saves(S);
        saves.OnLeaseLost(id, reg.account);
        CharacterRecord rec = sel.character;
        rec.level = 42;
        saves.Save(rec);
        CHECK(saves.PendingCount() == 0);
    }
    g_block = false;  // the late renew now completes (DB lease likely still valid): it must not revive anything
    const Reply ll = Next(S, Reply::Kind::LeaseLost);
    CHECK(ll.error == Error::LeaseExpired && ll.character.id == id);
    CHECK(!S.LeaseDeadlineOf(id, d));
    CHECK(tr.Poll({id}, lookup, Clock::now()).empty() && tr.IsLost(id));
    // A direct save through the worker is refused locally too; the DB row is unchanged.
    CharacterRecord rec = sel.character;
    rec.level = 43;
    CHECK(S.PostSave(3, rec));
    const Reply sr = Next(S, Reply::Kind::Save);
    CHECK(sr.error == Error::NotOwner);
    CHECK(S.PostReload(4, id));
    const Reply rl = Next(S, Reply::Kind::Reload);
    CHECK(rl.error == Error::Ok && rl.character.level == sel.character.level);

    // Abandon path: a new select (epoch 2 after expiry, or 1 if still valid) then AbandonLease stops the worker
    // from using it even though the DB lease is still valid.
    SleepMs(1100);
    CHECK(S.PostSelectOrCreate(5, reg.account, "Staller", 1));
    const Reply sel2 = Next(S, Reply::Kind::SelectOrCreate);
    CHECK(sel2.error == Error::Ok && sel2.leaseEpoch == 2);
    tr.OnAcquired(id, sel2.leaseEpoch);
    CHECK(!tr.IsLost(id));
    S.AbandonLease(id, sel2.leaseEpoch);
    CHECK(!S.LeaseDeadlineOf(id, d));
    CHECK((tr.Poll({id}, lookup, Clock::now()) == std::vector<int64_t>{id}));
    CHECK(S.PostSave(6, rec));
    CHECK(Next(S, Reply::Kind::Save).error == Error::NotOwner);
}

static void TestTwoServers(const std::string& dir)
{
    const std::string path = dir + "/character_lease_test.db";
    for (const char* s : {"", "-wal", "-shm"}) std::remove((path + s).c_str());
    TestStartValidation(path);
    auto sa = PersistenceService::Start(Cfg(path, 1, 0xA1));
    auto sb = PersistenceService::Start(Cfg(path, 2, 0xB2));
    CHECK(sa.ok() && sb.ok());
    if (!sa || !sb) return;
    PersistenceService& A = *sa.value();
    PersistenceService& B = *sb.value();
    CHECK(A.SchemaVersion() == 15);

    CHECK(A.PostRegister(1, "LeaseUser", "secret1"));
    const Reply reg = Next(A, Reply::Kind::Register);
    CHECK(reg.error == Error::Ok);
    const AccountId acct = reg.account;

    // Server A selects (creates) the character: lease acquired before loading.
    CHECK(A.PostSelectOrCreate(2, acct, "LeaseHero", 1));
    const Reply selA = Next(A, Reply::Kind::SelectOrCreate);
    CHECK(selA.error == Error::Ok && selA.created && selA.leaseEpoch == 1);
    const CharacterId id = selA.character.id;

    // Server B: login refused while A holds it, also after several TTLs (A's worker renews without help).
    CHECK(B.PostSelectOrCreate(3, acct, "LeaseHero", 1));
    Reply selB = Next(B, Reply::Kind::SelectOrCreate);
    CHECK(selB.error == Error::LeaseHeld);
    CHECK(std::string(core::SelectErrorMessage(selB.error)) == "character is online on another server");
    SleepMs(2500);
    CHECK(B.PostSelectOrCreate(4, acct, "LeaseHero", 1));
    selB = Next(B, Reply::Kind::SelectOrCreate);
    CHECK(selB.error == Error::LeaseHeld);

    // A saves through SaveCoordinator (fenced), then logs out: release only after the save is ACKed.
    {
        core::SaveCoordinator saves(A);
        CharacterRecord rec = selA.character;
        rec.level = 6;
        saves.Save(rec);
        saves.ReleaseWhenSaved(id, acct);
        CHECK(saves.ReleasingCount() == 1 && saves.AccountHasUnsafeSave(acct));  // re-login deferred meanwhile
        const Reply saved = Next(A, Reply::Kind::Save);
        CHECK(saved.error == Error::Ok);
        saves.OnSaveReply(saved, 0);
        CHECK(saves.ReleasingCount() == 0 && saves.PendingCount() == 0 && !saves.AccountHasUnsafeSave(acct));
        const Reply rel = Next(A, Reply::Kind::Release);
        CHECK(rel.error == Error::Ok && rel.character.id == id);
        CHECK(saves.Idle());
    }

    // B takes over with epoch 2 and sees A's last save.
    CHECK(B.PostSelectOrCreate(5, acct, "LeaseHero", 1));
    selB = Next(B, Reply::Kind::SelectOrCreate);
    CHECK(selB.error == Error::Ok && !selB.created && selB.leaseEpoch == 2 && selB.character.level == 6);

    // A no longer holds a lease: a stray save is refused locally (NotOwner), nothing written.
    {
        core::SaveCoordinator saves(A);
        CharacterRecord stray = selB.character;
        stray.level = 50;
        saves.Save(stray);
        const Reply r = Next(A, Reply::Kind::Save);
        CHECK(r.error == Error::NotOwner);
        saves.OnSaveReply(r, 0);
        CHECK(saves.IsLeaseLost(id) && saves.PendingCount() == 0 && saves.Idle());
    }

    // Takeover while B still believes it owns the character: Registry-style revocation expires B's lease, A acquires
    // epoch 3. B's zombie save is refused BY THE DB (B's worker still has its fence), DB unchanged; then lost.
    Exec(path, "UPDATE character_leases SET expires_db_ms=0 WHERE character_id=" + std::to_string(id));
    CHECK(A.PostSelectOrCreate(6, acct, "LeaseHero", 1));
    const Reply selA2 = Next(A, Reply::Kind::SelectOrCreate);
    CHECK(selA2.error == Error::Ok && selA2.leaseEpoch == 3);
    {
        core::SaveCoordinator saves(B);
        CharacterRecord zombie = selB.character;
        zombie.level = 77;
        saves.Save(zombie);
        std::vector<Reply> others;
        const Reply r = Next(B, Reply::Kind::Save, &others);
        // Either the save hit the DB fence (NotOwner) or renewal noticed first and the worker dropped the fence.
        CHECK(r.error == Error::NotOwner);
        saves.OnSaveReply(r, 0);
        CHECK(saves.IsLeaseLost(id));
        auto lost = saves.TakeLeaseLost();
        CHECK(lost.size() == 1 && lost[0] == id);
        CHECK(saves.TakeLeaseLost().empty());
        // Further snapshots are never posted; no retry.
        saves.Save(zombie);
        saves.Retry(1u << 30, true);
        CHECK(saves.PendingCount() == 0);
        saves.ReleaseWhenSaved(id, acct);  // a lost lease is never released by the old owner
        CHECK(saves.ReleasingCount() == 0);
        const std::string q = path + ".quarantine.txt";
        CHECK(saves.WriteQuarantine(q));
        std::ifstream f(q);
        std::stringstream ss;
        ss << f.rdbuf();
        CHECK(ss.str().find("# lease-lost character=" + std::to_string(id)) != std::string::npos);
        CHECK(ss.str().find(" 77 ") == std::string::npos);  // the zombie snapshot is not quarantined as data
        // New select (lease re-acquired) clears the lost mark.
        saves.OnLeaseAcquired(id);
        CHECK(!saves.IsLeaseLost(id));
    }
    {
        // DB unchanged by the zombie.
        CHECK(A.PostReload(7, id));
        const Reply rl = Next(A, Reply::Kind::Reload);
        CHECK(rl.error == Error::Ok && rl.character.level == 6);
    }

    // Renewal loss is reported unsolicited (Reply::Kind::LeaseLost, ticket 0) on the worker thread.
    // The revocation moves the row to a foreign owner in the same statement that expires it. Expiring A's own row
    // alone left a window (until B's takeover commits) in which A's 100 ms renew legitimately saw its OWN row expired
    // and reported LeaseExpired instead of NotOwner (load-dependent; seen under ctest -j8 + CPU burners on Windows).
    // CheckFence tests the owner before the expiry, so A's renew reports NotOwner whether it runs before or after
    // B's takeover. (Same change as claude/leasefix 2efdec2.)
    Exec(path, "UPDATE character_leases SET owner_node=99, owner_boot=99, expires_db_ms=0 WHERE character_id=" +
                   std::to_string(id));
    CHECK(B.PostSelectOrCreate(8, acct, "LeaseHero", 1));
    const Reply selB2 = Next(B, Reply::Kind::SelectOrCreate);
    CHECK(selB2.error == Error::Ok && selB2.leaseEpoch == 4);
    const Reply lostA = Next(A, Reply::Kind::LeaseLost);
    CHECK(lostA.error == Error::NotOwner && lostA.character.id == id && lostA.ticket == 0);
    if (!(lostA.error == Error::NotOwner && lostA.character.id == id && lostA.ticket == 0))
        std::printf("DIAG lostA: error=%d character=%lld ticket=%llu\n", int(lostA.error), (long long)lostA.character.id,
                    (unsigned long long)lostA.ticket);
    CHECK(A.Inflight() == 0);  // unsolicited replies are accounted and drained
    {
        core::SaveCoordinator saves(A);
        saves.OnLeaseLost(id, acct);
        CHECK(saves.IsLeaseLost(id) && saves.TakeLeaseLost().size() == 1);
    }
}

// Deterministic fence order (no worker, no timing): a row that is BOTH expired and owned by someone else must be
// reported as NotOwner (taken over), never LeaseExpired. This is the exact state TestTwoServers can only hit by a
// race (revocation before B's takeover commits); here it is frozen with SQL on a store this thread alone drives.
// Control: A's OWN expired row is LeaseExpired, so both outcomes are distinguished.
static void TestFenceOrderDeterministic(const std::string& dir)
{
    const std::string path = dir + "/character_lease_fence_order.db";
    for (const char* sfx : {"", "-wal", "-shm"}) std::remove((path + sfx).c_str());
    {
        auto st = SqliteGameStore::OpenUncappedForTest(path, 1000);
        CHECK(st.ok());
        if (!st) return;
        SqliteGameStore& S = *st.value();
        auto acct = S.CreateAccount("FenceUser", "secret1");
        CHECK(acct.ok());
        if (!acct) return;
        auto cid = S.CreateCharacter(acct.value(), "FenceHero", 1);
        CHECK(cid.ok());
        if (!cid) return;
        const CharacterId id = cid.value();
        const store::NodeIdentity a{7, 0xA7};
        auto l = S.AcquireCharacterLease(id, a, 60000);
        CHECK(l.ok());
        if (!l) return;
        const CharacterFence fa{id, a, l.value().epoch};
        CHECK(S.RenewCharacterLease(fa, 60000).ok());  // valid own lease
        // Control: own row expired -> LeaseExpired.
        Exec(path, "UPDATE character_leases SET expires_db_ms=0 WHERE character_id=" + std::to_string(id));
        CHECK(S.RenewCharacterLease(fa, 60000).error() == Error::LeaseExpired);
        // Foreign owner AND expired -> NotOwner (renew and fenced save alike).
        Exec(path, "UPDATE character_leases SET owner_node=99, owner_boot=99, expires_db_ms=0 WHERE character_id=" +
                       std::to_string(id));
        CHECK(S.RenewCharacterLease(fa, 60000).error() == Error::NotOwner);
        auto rec = S.LoadCharacter(id);
        CHECK(rec.ok());
        if (rec) CHECK(S.SaveCharacter(rec.value(), fa).error() == Error::NotOwner);
        // Same owner node/boot but a newer epoch (re-acquired elsewhere), expired -> NotOwner.
        Exec(path, "UPDATE character_leases SET owner_node=7, owner_boot=" + std::to_string(0xA7) +
                       ", epoch=epoch+1, expires_db_ms=0 WHERE character_id=" + std::to_string(id));
        CHECK(S.RenewCharacterLease(fa, 60000).error() == Error::NotOwner);
    }
    for (const char* sfx : {"", "-wal", "-shm"}) std::remove((path + sfx).c_str());
}

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string dir = argc > 1 ? argv[1] : ".";
    TestHelpers();
    TestLocalDeadlineHelpers();
    TestTwoServers(dir);
    TestStalledWorker(dir);
    TestFenceOrderDeterministic(dir);
    std::printf("character_lease_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
