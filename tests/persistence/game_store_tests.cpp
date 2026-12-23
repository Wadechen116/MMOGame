// IGameStore contract on SQLite (owner: Claude). Usage: game_store_tests <scratch dir>
#include "game_store_contract.h"
#include "guild_invite_join_contract.h"
#include "service_factory_opener.h"

#include "SqliteGameStore.h"
#include "StoreFactory.h"
#include "Crypto.h"
#include "PersistenceService.h"

#include "sqlite3.h"

#include <atomic>
#include <chrono>
#include <mutex>
#include <vector>
#include <functional>
#include <cstdio>
#include <string>
#include <thread>

using namespace mmo::persist;

// mmo_test_sleep(ms): registered on one connection only; used by a TEMP trigger to make a statement slow.
static void SqlSleep(sqlite3_context* ctx, int, sqlite3_value** argv)
{
    std::this_thread::sleep_for(std::chrono::milliseconds(sqlite3_value_int(argv[0])));
    sqlite3_result_null(ctx);
}

// Delegating store whose guild reads can be forced to fail with Io.
class FlakyGuildReads : public IGameStore {
public:
    FlakyGuildReads(std::unique_ptr<IGameStore> in, bool* fail) : s_(std::move(in)), fail_(fail) {}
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
    Result<GuildRecord> LoadGuild(GuildId g) override { if (*fail_) return Error::Io; return s_->LoadGuild(g); }
    Result<GuildId> FindGuildByCharacter(CharacterId c) override { if (*fail_) return Error::Io; return s_->FindGuildByCharacter(c); }
    Result<CharacterLease> AcquireCharacterLease(CharacterId id, const mmo::store::NodeIdentity& o, uint32_t ttl) override { return s_->AcquireCharacterLease(id, o, ttl); }
    Result<CharacterLease> RenewCharacterLease(const CharacterFence& f, uint32_t ttl) override { return s_->RenewCharacterLease(f, ttl); }
    Result<Unit> ReleaseCharacterLease(const CharacterFence& f) override { return s_->ReleaseCharacterLease(f); }
    Result<Unit> SaveCharacter(const CharacterRecord& r, const CharacterFence& f) override { return s_->SaveCharacter(r, f); }
    Result<GuildId> SaveCharacterAndCreateGuild(const CharacterRecord& r, const std::string& n, const CharacterFence& f) override { return s_->SaveCharacterAndCreateGuild(r, n, f); }
    Result<Unit> AddGuildMember(GuildId g, CharacterId m, size_t x, const CharacterFence& f) override { return s_->AddGuildMember(g, m, x, f); }
    Result<Unit> RemoveGuildMember(GuildId g, CharacterId m, const CharacterFence& f) override { return s_->RemoveGuildMember(g, m, f); }
    Result<Unit> SetGuildRank(GuildId g, CharacterId m, GuildRank r, const CharacterFence& f) override { return s_->SetGuildRank(g, m, r, f); }
    Result<Unit> TransferGuildLeader(GuildId g, CharacterId m, const CharacterFence& f) override { return s_->TransferGuildLeader(g, m, f); }
    Result<Unit> KickGuildMember(GuildId g, CharacterId m, const CharacterFence& f) override { return s_->KickGuildMember(g, m, f); }
    Result<CharacterIdLookup> LookupCharacterIdByName(const std::string& n) override { return s_->LookupCharacterIdByName(n); }
    Result<std::vector<CharacterNameEntry>> LookupCharacterNames(const std::vector<CharacterId>& ids) override { return s_->LookupCharacterNames(ids); }
    Result<AppliedOpLookup> LookupAppliedOp(CharacterId c, uint64_t op) override { return s_->LookupAppliedOp(c, op); }
private:
    std::unique_ptr<IGameStore> s_;
    bool* fail_;
};

// PersistenceService with a custom opener: guild read failures are reported as guildError, never as "no guild".
static void TestServiceGuildReadErrors(const std::string& dir)
{
    const std::string path = dir + "/game_store_service.db";
    std::remove(path.c_str());
    std::remove((path + "-wal").c_str());
    std::remove((path + "-shm").c_str());
    static bool fail = false;
    PersistenceService::Config cfg;
    cfg.kdfIterations = 1000;
    cfg.maxInflight = 64;
    cfg.saveReserve = 32;
    cfg.opener = [path](std::string& error) -> std::unique_ptr<IGameStore> {
        auto st = SqliteGameStore::OpenUncappedForTest(path, 1000);
        if (!st) { error = ToString(st.error()); return nullptr; }
        return std::make_unique<FlakyGuildReads>(std::move(st.value()), &fail);
    };
    auto sr = PersistenceService::Start(cfg);
    GS_CHECK(sr.ok());
    if (!sr) return;
    PersistenceService& svc = *sr.value();
    auto one = [&svc]() { svc.Flush(); auto r = svc.DrainReplies(); return r.empty() ? Reply{} : r.back(); };
    GS_CHECK(svc.PostRegister(1, "SvcUser", "secret1"));
    Reply reg = one();
    GS_CHECK(reg.error == Error::Ok);
    GS_CHECK(svc.PostSelectOrCreate(2, reg.account, "SvcHero", 1));
    Reply sel = one();
    GS_CHECK(sel.error == Error::Ok && sel.guildError == Error::Ok && !sel.guildExists);  // definitive: no guild
    fail = true;
    GS_CHECK(svc.PostSelectOrCreate(3, reg.account, "SvcHero", 1));
    Reply sel2 = one();
    GS_CHECK(sel2.error == Error::Ok && sel2.guildError == Error::Io);  // unknown, not "no guild"
    GS_CHECK(svc.PostGuildJoin(4, 12345, sel.character.id, 10));
    Reply join = one();
    GS_CHECK(join.error == Error::NotFound && join.guildError == Error::Io && !join.guildExists);
    fail = false;
    GS_CHECK(svc.PostGuildJoin(5, 12345, sel.character.id, 10));
    Reply join2 = one();
    GS_CHECK(join2.error == Error::NotFound && join2.guildError == Error::Ok && !join2.guildExists);

    PersistenceService::Config bad;
    bad.opener = [](std::string& error) -> std::unique_ptr<IGameStore> { error = "x"; return nullptr; };
    GS_CHECK(PersistenceService::Start(bad).error() == Error::Io);
}

// PersistenceService read-only character directory: reply kinds, ticket echo, results and InvalidInput.
static void TestServiceLookups(const std::string& dir)
{
    const std::string path = dir + "/game_store_lookup.db";
    std::remove(path.c_str());
    std::remove((path + "-wal").c_str());
    std::remove((path + "-shm").c_str());
    PersistenceService::Config cfg;
    cfg.dbPath = path;
    cfg.kdfIterations = 1000;
    cfg.maxInflight = 64;
    cfg.saveReserve = 32;
    cfg = WithFactoryOpener(cfg);
    auto sr = PersistenceService::Start(cfg);
    GS_CHECK(sr.ok());
    if (!sr) return;
    PersistenceService& svc = *sr.value();
    auto one = [&svc]() { svc.Flush(); auto r = svc.DrainReplies(); return r.size() == 1 ? r.back() : Reply{}; };
    GS_CHECK(svc.PostRegister(1, "LookUser", "secret1"));
    Reply reg = one();
    GS_CHECK(reg.error == Error::Ok);
    GS_CHECK(svc.PostSelectOrCreate(2, reg.account, "Whisper_1", 1));
    Reply sel = one();
    GS_CHECK(sel.error == Error::Ok && sel.character.id > 0);
    const CharacterId id = sel.character.id;

    GS_CHECK(svc.PostLookupCharacterByName(0xABCDEF0123456789ull, "wHISPER_1"));
    Reply byName = one();
    GS_CHECK(byName.kind == Reply::Kind::LookupCharacterByName && byName.ticket == 0xABCDEF0123456789ull);
    GS_CHECK(byName.error == Error::Ok && byName.lookup.found && byName.lookup.characterId == id);
    GS_CHECK(byName.lookupName == "wHISPER_1");
    GS_CHECK(svc.PostLookupCharacterByName(11, "Nobody_here"));
    Reply miss = one();
    GS_CHECK(miss.kind == Reply::Kind::LookupCharacterByName && miss.ticket == 11 && miss.error == Error::Ok &&
             !miss.lookup.found && miss.lookup.characterId == 0);
    GS_CHECK(svc.PostLookupCharacterByName(12, "bad name"));
    Reply bad = one();
    GS_CHECK(bad.kind == Reply::Kind::LookupCharacterByName && bad.ticket == 12 && bad.error == Error::InvalidInput);

    GS_CHECK(svc.PostLookupCharacterNames(13, {id + 1000, id}));
    Reply names = one();
    GS_CHECK(names.kind == Reply::Kind::LookupCharacterNames && names.ticket == 13 && names.error == Error::Ok);
    GS_CHECK(names.names.size() == 1 && names.names[0].id == id && names.names[0].name == "Whisper_1");
    GS_CHECK(names.lookupIds == (std::vector<CharacterId>{id + 1000, id}));
    GS_CHECK(svc.PostLookupCharacterNames(14, std::vector<CharacterId>(kMaxCharacterNameLookup + 1, id)));
    Reply over = one();
    GS_CHECK(over.kind == Reply::Kind::LookupCharacterNames && over.ticket == 14 && over.error == Error::InvalidInput);
    GS_CHECK(svc.Inflight() == 0);
}

// PersistenceService Io retry policy with durable op ids (leases on): a lost COMMIT reply is retried with the SAME
// op and answered as AlreadyApplied -> Ok (no hold); retries 0 -> Io (old behaviour); lease abandoned during the
// backoff -> no retry, Io (unknown outcome: the caller holds + reloads).
static void TestServiceOpRetry(const std::string& dir)
{
    const std::string path = dir + "/game_store_opretry.db";
    std::remove(path.c_str());
    std::remove((path + "-wal").c_str());
    std::remove((path + "-shm").c_str());
    auto run = [&](uint32_t retries, uint32_t delayMs, const std::function<void(PersistenceService&, SqliteGameStore*&)>& body) {
        static SqliteGameStore* raw = nullptr;
        raw = nullptr;
        PersistenceService::Config cfg;
        cfg.kdfIterations = 1000;
        cfg.maxInflight = 64;
        cfg.saveReserve = 32;
        cfg.node = {11, 0xabc};
        cfg.characterLeaseTtlMs = 30000;
        cfg.opRetries = retries;
        cfg.opRetryDelayMs = delayMs;
        cfg.opener = [path](std::string& error) -> std::unique_ptr<IGameStore> {
            auto st = SqliteGameStore::OpenUncappedForTest(path, 1000);
            if (!st) { error = ToString(st.error()); return nullptr; }
            raw = st.value().get();
            return std::move(st.value());
        };
        auto sr = PersistenceService::Start(cfg);
        GS_CHECK(sr.ok() && raw);
        if (!sr || !raw) return;
        body(*sr.value(), raw);
    };
    auto one = [](PersistenceService& svc) { svc.Flush(); auto r = svc.DrainReplies(); return r.empty() ? Reply{} : r.back(); };
    AccountId account = 0;
    run(2, 5, [&](PersistenceService& svc, SqliteGameStore*& st) {
        GS_CHECK(svc.PostRegister(1, "OpSvc", "secret1"));
        account = one(svc).account;
        GS_CHECK(svc.PostSelectOrCreate(2, account, "OpHero", 1));
        Reply sel = one(svc);
        GS_CHECK(sel.error == Error::Ok);
        CharacterRecord rec = sel.character;
        rec.gold = 500;
        st->DropCommitRepliesForTest(1);  // worker-thread store; no request in flight now
        GS_CHECK(svc.PostSave(3, rec));
        Reply sv = one(svc);
        GS_CHECK(sv.error == Error::Ok);  // committed once, lost reply recovered by the identical retry
        GS_CHECK(svc.OpRetries() == 1 && svc.OpReplays() == 1);
        // Guild create: gold paid inside the same tx; the retry returns the guild id instead of NameTaken/AlreadyInGuild.
        rec.gold = 400;
        st->DropCommitRepliesForTest(1);
        GS_CHECK(svc.PostGuildCreate(4, rec, 100, "OpSvcGuild"));
        Reply gc = one(svc);
        GS_CHECK(gc.error == Error::Ok && gc.guildId != 0 && gc.guildExists);
        GS_CHECK(svc.OpRetries() == 2 && svc.OpReplays() == 2);
        GS_CHECK(svc.PostReload(5, rec.id));
        Reply rl = one(svc);
        GS_CHECK(rl.error == Error::Ok && rl.character.gold == 400 && rl.guildId == gc.guildId);
        // Leave (leader -> disband) with a lost reply: Ok, not NotInGuild.
        st->DropCommitRepliesForTest(1);
        GS_CHECK(svc.PostGuildLeave(6, gc.guildId, rec.id));
        Reply lv = one(svc);
        GS_CHECK(lv.error == Error::Ok && !lv.guildExists);
        GS_CHECK(svc.OpRetries() == 3 && svc.OpReplays() == 3);
        // Release at the end so the next service (same node, other boot below) can acquire.
        GS_CHECK(svc.PostRelease(7, rec.id));
        GS_CHECK(one(svc).error == Error::Ok);
    });
    run(0, 5, [&](PersistenceService& svc, SqliteGameStore*& st) {
        GS_CHECK(svc.PostSelectOrCreate(1, account, "OpHero", 1));
        Reply sel = one(svc);
        GS_CHECK(sel.error == Error::Ok);
        CharacterRecord rec = sel.character;
        rec.gold = 300;
        st->DropCommitRepliesForTest(1);
        GS_CHECK(svc.PostSave(2, rec));
        GS_CHECK(one(svc).error == Error::Io);  // retries disabled: unknown outcome reported as before
        GS_CHECK(svc.OpRetries() == 0);
        GS_CHECK(svc.PostRelease(3, rec.id));
        one(svc);
    });
    run(2, 400, [&](PersistenceService& svc, SqliteGameStore*& st) {
        GS_CHECK(svc.PostSelectOrCreate(1, account, "OpHero", 1));
        Reply sel = one(svc);
        GS_CHECK(sel.error == Error::Ok);
        CharacterRecord rec = sel.character;
        rec.gold = 200;
        st->DropCommitRepliesForTest(1);
        GS_CHECK(svc.PostSave(2, rec));
        std::this_thread::sleep_for(std::chrono::milliseconds(100));  // first attempt done, worker in the backoff
        svc.AbandonLease(rec.id, sel.leaseEpoch);
        Reply sv = one(svc);
        GS_CHECK(sv.error == Error::Io);  // lease loss stops retries; outcome stays unknown (hold + reload)
        GS_CHECK(svc.OpRetries() == 0);
    });
    // Op id counter boundary: the last id (seq 2^32-1) is used once, then every fenced write is refused with
    // OpIdsExhausted and nothing is written (no wrap to seq 0/1, never a write without an op).
    run(2, 5, [&](PersistenceService& svc, SqliteGameStore*&) {
        GS_CHECK(svc.PostSelectOrCreate(1, account, "OpHero", 1));
        Reply sel = one(svc);
        GS_CHECK(sel.error == Error::Ok);
        CharacterRecord rec = sel.character;
        svc.SetOpSeqForTest(UINT32_MAX - 1);  // no request in flight
        rec.gold = 111;
        GS_CHECK(svc.PostSave(2, rec));
        GS_CHECK(one(svc).error == Error::Ok);  // seq 2^32-1: the last valid op
        GS_CHECK(!svc.OpIdsExhausted());
        GS_CHECK(svc.PostReload(3, rec.id));
        Reply r1 = one(svc);
        GS_CHECK(r1.error == Error::Ok && r1.character.gold == 111);
        rec = r1.character;
        rec.gold = 222;
        GS_CHECK(svc.PostSave(4, rec));
        GS_CHECK(one(svc).error == Error::OpIdsExhausted);
        GS_CHECK(svc.OpIdsExhausted());
        rec.gold = 333;
        GS_CHECK(svc.PostSave(5, rec));
        GS_CHECK(one(svc).error == Error::OpIdsExhausted);  // still refused: the counter did not wrap
        GS_CHECK(svc.PostReload(6, rec.id));
        Reply r2 = one(svc);
        GS_CHECK(r2.error == Error::Ok && r2.character.gold == 111 && r2.character.dataVersion == r1.character.dataVersion);
        GS_CHECK(svc.OpRetries() == 0 && svc.OpReplays() == 0);
        GS_CHECK(svc.PostRelease(7, rec.id));
        one(svc);
    });
}

// Delegating store with op support whose next TransferCharacterMap fails with Io WITHOUT committing, after expiring
// the lease (the same-op retry then gets a fence error and the service must consult the op ring: not committed).
// onFail (optional) runs after the release, on the worker thread, with the op the failed call carried: it plays
// another node's later writes (same map/position, a conflicting receipt, a full ring).
class TransferLostLease final : public FlakyGuildReads {
public:
    using Hook = std::function<void(const CharacterFence&, const CharacterOp&)>;
    TransferLostLease(std::unique_ptr<IGameStore> in, IGameStore* raw, int* failNext, Hook* onFail)
        : FlakyGuildReads(std::move(in), &noFail_), raw_(raw), failNext_(failNext), onFail_(onFail) {}
    bool ArmNextOp(const CharacterOp& op) override { armed_ = op; return raw_->ArmNextOp(op); }
    OpApplied LastOpApplied() const override { return raw_->LastOpApplied(); }
    Result<Unit> TransferCharacterMap(const CharacterRecord& r, const CharacterFence& f, uint32_t m, float x, float y) override
    {
        if (*failNext_ > 0) {
            --*failNext_;
            raw_->ArmNextOp(CharacterOp{});  // consume the armed op like a real failed call
            raw_->ReleaseCharacterLease(f);
            if (onFail_ && *onFail_) (*onFail_)(f, armed_);
            return Error::Io;
        }
        return raw_->TransferCharacterMap(r, f, m, x, y);
    }
private:
    bool noFail_ = false;
    IGameStore* raw_;
    int* failNext_;
    Hook* onFail_;
    CharacterOp armed_;
};

static int64_t AppliedOps(const std::string& path, CharacterId id)
{
    sqlite3* db = nullptr;
    int64_t n = -1;
    if (sqlite3_open(path.c_str(), &db) == SQLITE_OK) {
        sqlite3_stmt* q = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM character_applied_ops WHERE character_id=?1", -1, &q, nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(q, 1, id);
            if (sqlite3_step(q) == SQLITE_ROW) n = sqlite3_column_int64(q, 0);
        }
        sqlite3_finalize(q);
    }
    sqlite3_close(db);
    return n;
}

// PersistenceService::PostTransferCharacterMap: reply, lease dropped after the transfer (later save refused without a
// write, release a no-op), lost COMMIT reply -> same-op retry refused by the released fence -> exact op receipt -> Ok
// once; Io without commit + lost lease -> no receipt -> the fence error (also when another op ended at the same
// map/position); receipt with another fingerprint -> OpConflict; no receipt but a full ring -> Io.
static void TestServiceTransfer(const std::string& dir)
{
    const std::string path = dir + "/game_store_transfer.db";
    std::remove(path.c_str());
    std::remove((path + "-wal").c_str());
    std::remove((path + "-shm").c_str());
    static SqliteGameStore* raw = nullptr;
    static int failNext = 0;
    static TransferLostLease::Hook onFail;
    onFail = nullptr;
    auto start = [&](bool lostLease) {
        raw = nullptr;
        PersistenceService::Config cfg;
        cfg.kdfIterations = 1000;
        cfg.maxInflight = 64;
        cfg.saveReserve = 32;
        cfg.node = {31, 0x3131};
        cfg.characterLeaseTtlMs = 30000;
        cfg.opRetries = 2;
        cfg.opRetryDelayMs = 5;
        cfg.opener = [path, lostLease](std::string& error) -> std::unique_ptr<IGameStore> {
            auto st = SqliteGameStore::OpenUncappedForTest(path, 1000);
            if (!st) { error = ToString(st.error()); return nullptr; }
            raw = st.value().get();
            if (!lostLease) return std::move(st.value());
            return std::make_unique<TransferLostLease>(std::move(st.value()), raw, &failNext, &onFail);
        };
        return PersistenceService::Start(cfg);
    };
    auto one = [](PersistenceService& svc) { svc.Flush(); auto r = svc.DrainReplies(); return r.empty() ? Reply{} : r.back(); };
    auto other = SqliteGameStore::OpenUncappedForTest(path, 1000);  // test-thread connection (another node)
    GS_CHECK(other.ok());
    if (!other) return;
    IGameStore& o = *other.value();
    const mmo::store::NodeIdentity nodeB{32, 0x3232};
    AccountId account = 0;
    CharacterId cid = 0;
    {
        auto sr = start(false);
        GS_CHECK(sr.ok() && raw);
        if (!sr || !raw) return;
        PersistenceService& svc = *sr.value();
        GS_CHECK(svc.PostRegister(1, "XferSvc", "secret1"));
        account = one(svc).account;
        GS_CHECK(svc.PostSelectOrCreate(2, account, "XferHero", 1));
        Reply sel = one(svc);
        GS_CHECK(sel.error == Error::Ok);
        CharacterRecord rec = sel.character;
        cid = rec.id;
        rec.gold = 77;
        rec.inventory = {{3, 42, 9}};
        // Plain transfer: reply, durable move, lease released + dropped locally.
        GS_CHECK(svc.PostTransferCharacterMap(3, rec, 5, 12.5f, 13.5f));
        Reply tr = one(svc);
        GS_CHECK(tr.kind == Reply::Kind::TransferCharacterMap && tr.ticket == 3 && tr.error == Error::Ok);
        GS_CHECK(!tr.transferAlreadyApplied && tr.transferMap == 5 && tr.transferX == 12.5f && tr.character.id == cid);
        PersistenceService::LeaseDeadline d;
        GS_CHECK(!svc.LeaseDeadlineOf(cid, d));
        auto now = o.LoadCharacter(cid);
        GS_CHECK(now.ok() && now.value().mapId == 5 && now.value().x == 12.5f && now.value().y == 13.5f &&
                 now.value().gold == 77 && now.value().inventory.size() == 1 && now.value().inventory[0].count == 9);
        // A later save / release of the same character: skipped (no DB write), release harmless.
        CharacterRecord late = rec;
        late.gold = 1;
        GS_CHECK(svc.PostSave(4, late));
        GS_CHECK(one(svc).error == Error::NotOwner);
        GS_CHECK(svc.PostRelease(5, cid));
        GS_CHECK(one(svc).error == Error::Ok);
        GS_CHECK(o.LoadCharacter(cid).value().gold == 77);
        // Another node takes the character at once (no TTL wait), then hands it back.
        auto lb = o.AcquireCharacterLease(cid, nodeB, 30000);
        GS_CHECK(lb.ok() && lb.value().epoch == sel.leaseEpoch + 2);
        if (lb) {
            CharacterFence fb; fb.characterId = cid; fb.owner = nodeB; fb.epoch = lb.value().epoch;
            GS_CHECK(o.ReleaseCharacterLease(fb).ok());
        }
        // Lost COMMIT reply: Io, the same-op retry gets NotOwner (released), the re-read proves the commit.
        GS_CHECK(svc.PostSelectOrCreate(6, account, "XferHero", 1));
        sel = one(svc);
        GS_CHECK(sel.error == Error::Ok && sel.character.mapId == 5);
        const int64_t opsBefore = AppliedOps(path, cid);
        raw->DropCommitRepliesForTest(1);
        GS_CHECK(svc.PostTransferCharacterMap(7, sel.character, 6, -1.25f, 2.75f));
        tr = one(svc);
        GS_CHECK(tr.error == Error::Ok && tr.transferAlreadyApplied);
        GS_CHECK(svc.OpRetries() == 1 && svc.OpReplays() == 1);
        GS_CHECK(AppliedOps(path, cid) == opsBefore + 1);  // exactly one commit
        now = o.LoadCharacter(cid);
        GS_CHECK(now.ok() && now.value().mapId == 6 && now.value().x == -1.25f && now.value().y == 2.75f);
        GS_CHECK(!svc.LeaseDeadlineOf(cid, d));
        // InvalidInput (same map): nothing written, the lease is kept.
        GS_CHECK(svc.PostSelectOrCreate(8, account, "XferHero", 1));
        sel = one(svc);
        GS_CHECK(sel.error == Error::Ok);
        GS_CHECK(svc.PostTransferCharacterMap(9, sel.character, 6, 0, 0));
        GS_CHECK(one(svc).error == Error::InvalidInput);
        GS_CHECK(svc.LeaseDeadlineOf(cid, d));
        GS_CHECK(svc.PostRelease(10, cid));
        GS_CHECK(one(svc).error == Error::Ok);
    }
    {
        // Io WITHOUT a commit, and the lease lost meanwhile: the retry gets LeaseExpired, the re-read shows the
        // character still on map 6 -> the fence error is reported (no false success, nothing compensated).
        auto sr = start(true);
        GS_CHECK(sr.ok() && raw);
        if (!sr || !raw) return;
        PersistenceService& svc = *sr.value();
        GS_CHECK(svc.PostSelectOrCreate(1, account, "XferHero", 1));
        Reply sel = one(svc);
        GS_CHECK(sel.error == Error::Ok && sel.character.mapId == 6);
        const int64_t opsBefore = AppliedOps(path, cid);
        failNext = 1;
        GS_CHECK(svc.PostTransferCharacterMap(2, sel.character, 7, 1, 1));
        Reply tr = one(svc);
        GS_CHECK(tr.error == Error::LeaseExpired && !tr.transferAlreadyApplied);
        GS_CHECK(svc.OpRetries() == 1 && svc.OpReplays() == 0);
        GS_CHECK(AppliedOps(path, cid) == opsBefore);
        auto now = o.LoadCharacter(cid);
        GS_CHECK(now.ok() && now.value().mapId == 6);
        PersistenceService::LeaseDeadline d;
        GS_CHECK(!svc.LeaseDeadlineOf(cid, d));

        // Io WITHOUT a commit; meanwhile node B takes the character and its OWN transfer ends on exactly the target
        // map and position (bit-identical). The row now looks like ours, but the op ring has no entry for this op:
        // the fence error is reported, never Ok (the old map+position inference reported Ok here).
        const mmo::store::NodeIdentity nodeC{33, 0x3333};
        onFail = [&](const CharacterFence& f, const CharacterOp&) {
            auto lc = raw->AcquireCharacterLease(f.characterId, nodeC, 30000);
            GS_CHECK(lc.ok());
            if (!lc) return;
            CharacterFence fc; fc.characterId = f.characterId; fc.owner = nodeC; fc.epoch = lc.value().epoch;
            auto cur = raw->LoadCharacter(f.characterId);
            GS_CHECK(cur.ok());
            if (!cur) return;
            GS_CHECK(raw->ArmNextOp(CharacterOp{0x7333000000000001ull, 0x51515151ull}));
            GS_CHECK(raw->TransferCharacterMap(cur.value(), fc, 7, 1, 1).ok());  // releases nodeC's lease
        };
        GS_CHECK(svc.PostSelectOrCreate(3, account, "XferHero", 1));
        sel = one(svc);
        GS_CHECK(sel.error == Error::Ok && sel.character.mapId == 6);
        const int64_t opsBefore2 = AppliedOps(path, cid);
        failNext = 1;
        GS_CHECK(svc.PostTransferCharacterMap(4, sel.character, 7, 1, 1));
        tr = one(svc);
        GS_CHECK((tr.error == Error::NotOwner || tr.error == Error::LeaseExpired) && !tr.transferAlreadyApplied);
        GS_CHECK(svc.OpReplays() == 0);
        GS_CHECK(AppliedOps(path, cid) == opsBefore2 + 1);  // only nodeC's op
        now = o.LoadCharacter(cid);
        GS_CHECK(now.ok() && now.value().mapId == 7 && now.value().x == 1.0f && now.value().y == 1.0f);
        GS_CHECK(!svc.LeaseDeadlineOf(cid, d));

        // The ring holds THIS op id with a different fingerprint -> OpConflict (never Ok, never the fence error).
        onFail = [&](const CharacterFence& f, const CharacterOp& op) {
            const std::string sql =
                "INSERT INTO character_applied_ops(character_id, op_id, fingerprint, result_data_version, result_value,"
                " applied_seq, applied_at_ms) VALUES(" + std::to_string(f.characterId) + ", " +
                std::to_string(int64_t(op.opId)) + ", " + std::to_string(int64_t(op.fingerprint ^ 1)) + ", 0, 0,"
                " (SELECT COALESCE(MAX(applied_seq), 0) + 1 FROM character_applied_ops WHERE character_id=" +
                std::to_string(f.characterId) + "), 0)";
            GS_CHECK(!op.Empty());
            GS_CHECK(sqlite3_exec(raw->Db().Handle(), sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
        };
        GS_CHECK(svc.PostSelectOrCreate(5, account, "XferHero", 1));
        sel = one(svc);
        GS_CHECK(sel.error == Error::Ok && sel.character.mapId == 7);
        failNext = 1;
        GS_CHECK(svc.PostTransferCharacterMap(6, sel.character, 8, 2, 2));
        tr = one(svc);
        GS_CHECK(tr.error == Error::OpConflict && !tr.transferAlreadyApplied);
        GS_CHECK(o.LoadCharacter(cid).value().mapId == 7);
        GS_CHECK(!svc.LeaseDeadlineOf(cid, d));

        // Not found but the ring is full (another owner committed kAppliedOpsPerCharacter ops in the window): the
        // receipt may have been evicted -> Io (unknown), never guessed either way.
        onFail = [&](const CharacterFence& f, const CharacterOp&) {
            auto lc = raw->AcquireCharacterLease(f.characterId, nodeC, 30000);
            GS_CHECK(lc.ok());
            if (!lc) return;
            CharacterFence fc; fc.characterId = f.characterId; fc.owner = nodeC; fc.epoch = lc.value().epoch;
            for (int i = 0; i < kAppliedOpsPerCharacter; i++) {
                auto cur = raw->LoadCharacter(f.characterId);
                if (!cur) { GS_CHECK(cur.ok()); return; }
                GS_CHECK(raw->ArmNextOp(CharacterOp{0x7444000000000000ull + uint64_t(i), 7}));
                GS_CHECK(raw->SaveCharacter(cur.value(), fc).ok());
            }
            GS_CHECK(raw->ReleaseCharacterLease(fc).ok());
        };
        GS_CHECK(svc.PostSelectOrCreate(7, account, "XferHero", 1));
        sel = one(svc);
        GS_CHECK(sel.error == Error::Ok && sel.character.mapId == 7);
        failNext = 1;
        GS_CHECK(svc.PostTransferCharacterMap(8, sel.character, 9, 3, 3));
        tr = one(svc);
        GS_CHECK(tr.error == Error::Io && !tr.transferAlreadyApplied);
        GS_CHECK(AppliedOps(path, cid) == kAppliedOpsPerCharacter);
        GS_CHECK(o.LoadCharacter(cid).value().mapId == 7);
        GS_CHECK(!svc.LeaseDeadlineOf(cid, d));
        onFail = nullptr;
    }
}

// Every transfer_tickets row as one string: blobs as lowercase hex, other values as text, '|' separated.
static std::vector<std::string> TicketRows(sqlite3* h)
{
    std::vector<std::string> out;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(h, "SELECT * FROM transfer_tickets", -1, &st, nullptr) != SQLITE_OK) return out;
    while (sqlite3_step(st) == SQLITE_ROW) {
        std::string row;
        for (int i = 0; i < sqlite3_column_count(st); i++) {
            if (sqlite3_column_type(st, i) == SQLITE_BLOB) {
                const auto* p = static_cast<const uint8_t*>(sqlite3_column_blob(st, i));
                const int n = sqlite3_column_bytes(st, i);
                row += crypto::ToHex(p, size_t(n));
                row.append(reinterpret_cast<const char*>(p), size_t(n));  // raw bytes too: a raw secret would show
            } else if (const unsigned char* t = sqlite3_column_text(st, i)) {
                row += reinterpret_cast<const char*>(t);
            }
            row += '|';
        }
        out.push_back(row);
    }
    sqlite3_finalize(st);
    return out;
}

// Schema v11 -> v12 upgrade of an existing database: data kept, transfer_tickets usable.
static void TestUpgradeV11(const std::string& dir)
{
    const std::string path = dir + "/game_store_v11.db";
    std::remove(path.c_str());
    std::remove((path + "-wal").c_str());
    std::remove((path + "-shm").c_str());
    CharacterId cid = 0;
    {
        auto old = Database::OpenAtVersionForTest(path, 11);
        GS_CHECK(old.ok() && old.value()->SchemaVersion() == 11);
        if (!old) return;
        AccountRepo accounts(*old.value(), 1000);
        CharacterRepo chars(*old.value());
        auto a = accounts.Create("UpgradeV11", "secret1");
        GS_CHECK(a.ok());
        if (!a) return;
        auto c = chars.Create(a.value(), "OldHero", 1);
        GS_CHECK(c.ok());
        if (!c) return;
        cid = c.value();
        sqlite3_stmt* st = nullptr;
        GS_CHECK(sqlite3_prepare_v2(old.value()->Handle(), "SELECT 1 FROM sqlite_master WHERE name='transfer_tickets'", -1, &st,
                                    nullptr) == SQLITE_OK && sqlite3_step(st) == SQLITE_DONE);
        sqlite3_finalize(st);
    }
    { auto explicitUpgrade = Database::OpenAtVersionForTest(path, 15); }  // C3f: default open no longer upgrades
    auto up = SqliteGameStore::OpenUncappedForTest(path, 1000);
    GS_CHECK(up.ok());
    if (!up) return;
    SqliteGameStore& s = *up.value();
    GS_CHECK(s.SchemaVersion() == 15);
    GS_CHECK(s.VerifyLogin("UpgradeV11", "secret1").ok());
    auto l = s.AcquireCharacterLease(cid, mmo::store::NodeIdentity{51, 0x5151}, 30000);
    GS_CHECK(l.ok());
    if (!l) return;
    CharacterFence f; f.characterId = cid; f.owner = l.value().owner; f.epoch = l.value().epoch;
    auto cur = s.LoadCharacter(cid);
    GS_CHECK(cur.ok());
    if (!cur) return;
    TransferTicketIssue t;
    t.transferId.fill(0x12); t.ticketHash.fill(0x34); t.destination = {1, cur.value().mapId == 2 ? 3u : 2u, 1};
    GS_CHECK(s.IssueTransferTicket(cur.value(), f, t).ok());
    auto r = s.LookupTransferReceipt(t.transferId);
    GS_CHECK(r.ok() && r.value().found && r.value().characterId == cid);
    GS_CHECK(TicketRows(s.Db().Handle()).size() == 1);
}

// PersistenceService::PostIssueTransferTicket: the secret leaves the worker exactly once (in the Ok reply), only its
// hash is stored; a lost COMMIT reply is retried with the SAME op / id / secret and resolved by the exact receipt
// (one row); then the target claims (PostClaimTransferTicket) and finalizes (PostFinalizeTransferClaim).
static void TestServiceTickets(const std::string& dir)
{
    const std::string path = dir + "/game_store_tickets.db";
    std::remove(path.c_str());
    std::remove((path + "-wal").c_str());
    std::remove((path + "-shm").c_str());
    SqliteGameStore* raw = nullptr;
    auto start = [&](mmo::store::NodeIdentity node) {
        PersistenceService::Config cfg;
        cfg.kdfIterations = 1000;
        cfg.maxInflight = 64;
        cfg.saveReserve = 32;
        cfg.node = node;
        cfg.characterLeaseTtlMs = 30000;
        cfg.opRetries = 2;
        cfg.opRetryDelayMs = 5;
        cfg.opener = [path, &raw](std::string& error) -> std::unique_ptr<IGameStore> {
            auto st = SqliteGameStore::OpenUncappedForTest(path, 1000);
            if (!st) { error = ToString(st.error()); return nullptr; }
            raw = st.value().get();
            return std::move(st.value());
        };
        return PersistenceService::Start(cfg);
    };
    auto drain = [](PersistenceService& svc) { svc.Flush(); return svc.DrainReplies(); };
    auto one = [&](PersistenceService& svc) { auto r = drain(svc); return r.empty() ? Reply{} : r.back(); };
    using Secret = std::array<uint8_t, kTransferSecretBytes>;
    auto hashOf = [](const Secret& sec) { return crypto::Sha256(sec.data(), sec.size()); };
    auto contains = [](const std::vector<Reply>& reps, const Secret& sec) {
        int n = 0;
        for (const auto& r : reps)
            if (r.transferSecret == sec) n++;
        return n;
    };
    auto other = SqliteGameStore::OpenUncappedForTest(path, 1000);
    GS_CHECK(other.ok());
    if (!other) return;
    IGameStore& o = *other.value();

    auto src = start({61, 0x6161});
    GS_CHECK(src.ok() && raw);
    if (!src || !raw) return;
    PersistenceService& svc = *src.value();
    SqliteGameStore* srcRaw = raw;
    GS_CHECK(svc.PostRegister(1, "TicketSvc", "secret1"));
    const AccountId account = one(svc).account;
    GS_CHECK(svc.PostSelectOrCreate(2, account, "TicketHero", 1));
    Reply sel = one(svc);
    GS_CHECK(sel.error == Error::Ok);
    const CharacterId cid = sel.character.id;
    const TransferDestination dest{9, sel.character.mapId == 2 ? 3u : 2u, 90};

    // Plain issue: the Ok reply carries the secret (non-zero), exactly once; the DB holds only its hash.
    GS_CHECK(svc.PostIssueTransferTicket(3, sel.character, dest, 4.5f, 5.5f));
    std::vector<Reply> reps = drain(svc);
    GS_CHECK(reps.size() == 1);
    if (reps.size() != 1) return;
    const Reply is = reps[0];
    GS_CHECK(is.kind == Reply::Kind::IssueTransferTicket && is.ticket == 3 && is.error == Error::Ok && !is.transferAlreadyApplied);
    GS_CHECK(is.transferSecret != Secret{} && is.transferId != TransferId{} && is.transferDest == dest);
    GS_CHECK(contains(reps, is.transferSecret) == 1);
    PersistenceService::LeaseDeadline d;
    GS_CHECK(!svc.LeaseDeadlineOf(cid, d));  // lease handed off
    {
        auto r = o.LookupTransferReceipt(is.transferId);
        GS_CHECK(r.ok() && r.value().found && r.value().characterId == cid && r.value().destination == dest &&
                 r.value().resultDataVersion == is.transferResultVersion);
        const crypto::Bytes h = hashOf(is.transferSecret);
        const std::string sh = crypto::ToHex(is.transferSecret.data(), is.transferSecret.size());
        const std::string raws(reinterpret_cast<const char*>(is.transferSecret.data()), is.transferSecret.size());
        const auto rows = TicketRows(srcRaw->Db().Handle());
        GS_CHECK(rows.size() == 1);
        for (const auto& row : rows) {
            GS_CHECK(row.find(sh) == std::string::npos && row.find(raws) == std::string::npos);
            GS_CHECK(row.find(crypto::ToHex(h.data(), h.size())) != std::string::npos);
        }
    }
    // Later replies never carry it again.
    GS_CHECK(svc.PostSave(4, sel.character));
    reps = drain(svc);
    GS_CHECK(reps.size() == 1 && reps[0].error == Error::NotOwner && reps[0].transferSecret == Secret{});

    // Lost COMMIT reply: Io, the same-op retry gets NotOwner, the exact receipt resolves it -> Ok with the ORIGINAL
    // secret (reused, not regenerated) and exactly one new row.
    auto l = o.AcquireCharacterLease(cid, mmo::store::NodeIdentity{62, 0x6262}, 30000);  // normal login elsewhere
    GS_CHECK(l.ok());
    if (l) {
        CharacterFence f; f.characterId = cid; f.owner = l.value().owner; f.epoch = l.value().epoch;
        GS_CHECK(o.ReleaseCharacterLease(f).ok());
    }
    GS_CHECK(o.LookupTransferReceipt(is.transferId).value().state == TransferState::Invalidated);
    GS_CHECK(svc.PostSelectOrCreate(5, account, "TicketHero", 1));
    sel = one(svc);
    GS_CHECK(sel.error == Error::Ok);
    const TransferDestination dest2{9, sel.character.mapId == 2 ? 3u : 2u, 90};
    const uint64_t retriesBefore = svc.OpRetries(), replaysBefore = svc.OpReplays();
    srcRaw->DropCommitRepliesForTest(1);
    GS_CHECK(svc.PostIssueTransferTicket(6, sel.character, dest2, 1.5f, 2.5f));
    reps = drain(svc);
    GS_CHECK(reps.size() == 1);
    if (reps.size() != 1) return;
    const Reply is2 = reps[0];
    GS_CHECK(is2.error == Error::Ok && is2.transferAlreadyApplied);
    GS_CHECK(svc.OpRetries() == retriesBefore + 1 && svc.OpReplays() == replaysBefore + 1);
    GS_CHECK(is2.transferSecret != Secret{} && is2.transferSecret != is.transferSecret && is2.transferId != is.transferId);
    GS_CHECK(contains(reps, is2.transferSecret) == 1);
    GS_CHECK(TicketRows(srcRaw->Db().Handle()).size() == 2);  // exactly one row for the retried issue
    {
        auto r = o.LookupTransferReceipt(is2.transferId);
        GS_CHECK(r.ok() && r.value().found && r.value().state == TransferState::Issued &&
                 r.value().resultDataVersion == is2.transferResultVersion);
        const crypto::Bytes h = hashOf(is2.transferSecret);  // the reply's secret is the one whose hash was stored
        bool stored = false;
        for (const auto& row : TicketRows(srcRaw->Db().Handle()))
            if (row.find(crypto::ToHex(h.data(), h.size())) != std::string::npos) stored = true;
        GS_CHECK(stored);
    }

    // Target node: claim with the secret (exclusive lease held by its worker), retry of the same attempt, finalize.
    raw = nullptr;
    auto tgt = start({63, 0x6363});
    GS_CHECK(tgt.ok() && raw);
    if (!tgt || !raw) return;
    PersistenceService& ts = *tgt.value();
    TransferAttempt at{}; at.fill(0x3c);
    TransferAttempt at2{}; at2.fill(0x3d);
    Secret wrong = is2.transferSecret; wrong[0] ^= 1;
    GS_CHECK(ts.PostClaimTransferTicket(10, wrong, at, dest2));
    GS_CHECK(one(ts).error == Error::TicketInvalid);
    GS_CHECK(ts.PostClaimTransferTicket(11, is2.transferSecret, at, dest));  // wrong destination
    GS_CHECK(one(ts).error == Error::TicketInvalid);
    GS_CHECK(ts.PostClaimTransferTicket(12, is2.transferSecret, at, dest2));
    Reply cl = one(ts);
    GS_CHECK(cl.kind == Reply::Kind::ClaimTransferTicket && cl.error == Error::Ok && cl.account == account &&
             cl.character.id == cid && cl.character.mapId == int32_t(dest2.map) && cl.transferId == is2.transferId &&
             !cl.transferAlreadyClaimed && cl.leaseEpoch > 0 && cl.transferSecret == Secret{});
    GS_CHECK(ts.LeaseDeadlineOf(cid, d) && d.epoch == cl.leaseEpoch);
    GS_CHECK(ts.PostClaimTransferTicket(13, is2.transferSecret, at, dest2));
    Reply cl2 = one(ts);
    GS_CHECK(cl2.error == Error::Ok && cl2.transferAlreadyClaimed && cl2.leaseEpoch == cl.leaseEpoch);
    GS_CHECK(ts.PostClaimTransferTicket(14, is2.transferSecret, at2, dest2));
    GS_CHECK(one(ts).error == Error::TicketConsumed);
    GS_CHECK(ts.PostFinalizeTransferClaim(15, cid, is2.transferId, at2));
    GS_CHECK(one(ts).error == Error::TicketConsumed);
    GS_CHECK(ts.PostFinalizeTransferClaim(16, cid, is2.transferId, at));
    Reply fin = one(ts);
    GS_CHECK(fin.kind == Reply::Kind::FinalizeTransferClaim && fin.error == Error::Ok && fin.transferId == is2.transferId);
    GS_CHECK(o.LookupTransferReceipt(is2.transferId).value().state == TransferState::Finalized);
    GS_CHECK(ts.PostFinalizeTransferClaim(17, cid + 1000, is2.transferId, at));  // no lease held for it
    GS_CHECK(one(ts).error == Error::NotOwner);
    GS_CHECK(ts.PostRelease(18, cid));
    GS_CHECK(one(ts).error == Error::Ok);
}

static std::string StoredHash(Database& db, const char* user)
{
    sqlite3_stmt* s = nullptr;
    std::string out;
    if (sqlite3_prepare_v2(db.Handle(), "SELECT password_hash FROM accounts WHERE username = ?1", -1, &s, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(s, 1, user, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(s) == SQLITE_ROW) out = reinterpret_cast<const char*>(sqlite3_column_text(s, 0));
    }
    sqlite3_finalize(s);
    return out;
}

// Delegating store that records every PurgeTransferTickets call (limit, deleted count) and can fail it with Io.
class PurgeProbe : public FlakyGuildReads {
public:
    PurgeProbe(std::unique_ptr<IGameStore> in, bool* noFail, std::atomic<bool>* failPurge)
        : FlakyGuildReads(std::move(in), noFail), raw_(nullptr), fail_(failPurge) {}
    void SetRaw(IGameStore* r) { raw_ = r; }
    Result<size_t> PurgeTransferTickets(size_t limit) override
    {
        std::lock_guard<std::mutex> lk(mu);
        limits.push_back(limit);
        if (fail_->load()) { counts.push_back(0); return Error::Io; }
        auto r = raw_->PurgeTransferTickets(limit);
        counts.push_back(r ? r.value() : 0);
        return r;
    }
    std::mutex mu;
    std::vector<size_t> limits, counts;
private:
    IGameStore* raw_;
    std::atomic<bool>* fail_;
};

// Periodic ticket purge inside PersistenceService (short interval): only rows past expiry + retention go, live and
// recently expired tickets stay, every pass is bounded by ticketPurgeLimit, a failing pass is retried later and
// never blocks or fails saves.
static void TestServiceTicketPurge(const std::string& dir)
{
    const std::string path = dir + "/game_store_purge.db";
    std::remove(path.c_str());
    std::remove((path + "-wal").c_str());
    std::remove((path + "-shm").c_str());
    auto direct = SqliteGameStore::OpenUncappedForTest(path, 1000);
    GS_CHECK(direct.ok());
    if (!direct) return;
    SqliteGameStore& d = *direct.value();
    auto acct = d.CreateAccount("PurgeUser", "secret1");
    GS_CHECK(acct.ok());
    if (!acct) return;
    // 7 tickets on 7 characters: 0..4 expired past retention, 5 expired 1 h ago (inside retention), 6 live.
    std::vector<TransferId> ids;
    std::vector<CharacterId> chars;
    for (int i = 0; i < 7; i++) {
        auto c = d.CreateCharacter(acct.value(), "PurgeHero" + std::to_string(i), 1);
        GS_CHECK(c.ok());
        if (!c) return;
        auto l = d.AcquireCharacterLease(c.value(), mmo::store::NodeIdentity{71, 0x7171}, 30000);
        auto cur = d.LoadCharacter(c.value());
        GS_CHECK(l.ok() && cur.ok());
        if (!l || !cur) return;
        CharacterFence f; f.characterId = c.value(); f.owner = l.value().owner; f.epoch = l.value().epoch;
        TransferTicketIssue t;
        t.transferId.fill(uint8_t(0xA0 + i)); t.ticketHash.fill(uint8_t(0x10 + i));
        t.destination = {1, cur.value().mapId == 2 ? 3u : 2u, uint32_t(i + 1)};
        GS_CHECK(d.IssueTransferTicket(cur.value(), f, t).ok());
        ids.push_back(t.transferId);
        chars.push_back(c.value());
    }
    auto shift = [&](int i, int64_t ms) {
        const std::string sql = "UPDATE transfer_tickets SET expires_db_ms = expires_db_ms - " + std::to_string(ms) +
                                " WHERE character_id=" + std::to_string(chars[size_t(i)]);
        GS_CHECK(sqlite3_exec(d.Db().Handle(), sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
    };
    for (int i = 0; i < 5; i++) shift(i, kTransferTicketRetentionMs + 3600000 + i);
    shift(5, 3600000 + kTransferTicketTtlMs);
    GS_CHECK(TicketRows(d.Db().Handle()).size() == 7);

    // Start validation: limit 0 / above the batch cap refused (only when the purge is enabled).
    {
        PersistenceService::Config bad;
        bad.dbPath = path; bad.kdfIterations = 1000;
        bad = WithFactoryOpener(bad);
        bad.ticketPurgeLimit = 0;
        GS_CHECK(PersistenceService::Start(bad).error() == Error::InvalidInput);
        bad.ticketPurgeLimit = kMaxTransferPurgeBatch + 1;
        GS_CHECK(PersistenceService::Start(bad).error() == Error::InvalidInput);
        bad.ticketPurgeIntervalMs = 0;
        GS_CHECK(PersistenceService::Start(bad).ok());
    }

    static bool noGuildFail = false;
    std::atomic<bool> failPurge{true};
    PurgeProbe* probe = nullptr;
    PersistenceService::Config cfg;
    cfg.kdfIterations = 1000;
    cfg.maxInflight = 64;
    cfg.saveReserve = 32;
    cfg.ticketPurgeIntervalMs = 20;
    cfg.ticketPurgeLimit = 2;
    cfg.opener = [path, &probe, &failPurge](std::string& error) -> std::unique_ptr<IGameStore> {
        auto st = SqliteGameStore::OpenUncappedForTest(path, 1000);
        if (!st) { error = ToString(st.error()); return nullptr; }
        IGameStore* raw = st.value().get();
        auto p = std::make_unique<PurgeProbe>(std::move(st.value()), &noGuildFail, &failPurge);
        p->SetRaw(raw);
        probe = p.get();
        return p;
    };
    auto sr = PersistenceService::Start(cfg);
    GS_CHECK(sr.ok() && probe);
    if (!sr || !probe) return;
    PersistenceService& svc = *sr.value();
    auto waitFor = [](const std::function<bool()>& pred) {
        for (int i = 0; i < 500 && !pred(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        return pred();
    };
    GS_CHECK(svc.PostRegister(1, "PurgeSvc", "secret1"));
    svc.Flush();
    auto reg = svc.DrainReplies();
    GS_CHECK(reg.size() == 1 && reg[0].error == Error::Ok);
    if (reg.size() != 1) return;
    GS_CHECK(svc.PostSelectOrCreate(2, reg[0].account, "PurgeSvcHero", 1));
    svc.Flush();
    auto sel = svc.DrainReplies();
    GS_CHECK(sel.size() == 1 && sel[0].error == Error::Ok);
    if (sel.size() != 1) return;
    CharacterRecord rec = sel[0].character;

    // Failing passes: counted, retried, nothing deleted, saves keep succeeding meanwhile.
    GS_CHECK(waitFor([&] { return svc.TicketPurgeFailures() >= 3; }));
    GS_CHECK(svc.TicketPurgeLastError() == Error::Io && svc.TicketPurgedRows() == 0);
    for (int i = 0; i < 20; i++) {
        rec.gold = 100 + i;
        GS_CHECK(svc.PostSave(Ticket(10 + i), rec));
        svc.Flush();
        auto reps = svc.DrainReplies();
        GS_CHECK(reps.size() == 1 && reps[0].kind == Reply::Kind::Save && reps[0].error == Error::Ok);
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }
    GS_CHECK(TicketRows(d.Db().Handle()).size() == 7);
    const uint64_t failuresSeen = svc.TicketPurgeFailures();

    // Recovery: a later pass purges; the 5 old rows go in bounded passes (limit 2), the 2 newer rows stay.
    failPurge = false;
    GS_CHECK(waitFor([&] { return svc.TicketPurgedRows() == 5; }));
    GS_CHECK(waitFor([&] { return svc.TicketPurgeLastError() == Error::Ok; }));
    const uint64_t passesNow = svc.TicketPurgePasses();
    GS_CHECK(waitFor([&] { return svc.TicketPurgePasses() >= passesNow + 3; }));  // further passes: no-ops
    GS_CHECK(svc.TicketPurgedRows() == 5 && svc.TicketPurgeFailures() >= failuresSeen);
    {
        std::lock_guard<std::mutex> lk(probe->mu);
        size_t sum = 0, okPasses = 0, maxCount = 0;
        for (size_t i = 0; i < probe->limits.size(); i++) {
            GS_CHECK(probe->limits[i] == 2);
            sum += probe->counts[i];
            if (probe->counts[i] > maxCount) maxCount = probe->counts[i];
            if (probe->counts[i]) okPasses++;
        }
        GS_CHECK(sum == 5 && maxCount == 2 && okPasses == 3);  // 2 + 2 + 1
        GS_CHECK(probe->limits.size() == svc.TicketPurgePasses());
    }
    const auto rows = TicketRows(d.Db().Handle());
    GS_CHECK(rows.size() == 2);
    for (int i = 0; i < 7; i++) {
        auto r = d.LookupTransferReceipt(ids[size_t(i)]);
        GS_CHECK(r.ok() && r.value().found == (i >= 5));
    }
    auto saved = d.LoadCharacter(rec.id);
    GS_CHECK(saved.ok() && saved.value().gold == 119);
}

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string dir = argc > 1 ? argv[1] : ".";
    const std::string path = dir + "/game_store_test.db";
    std::remove(path.c_str());
    std::remove((path + "-wal").c_str());
    std::remove((path + "-shm").c_str());
    {
        auto st = SqliteGameStore::OpenUncappedForTest(path, 1000);
        GS_CHECK(st.ok());
        if (st) {
            SqliteGameStore& s = *st.value();
            gs_contract::Hooks h;
            h.bumpDataVersion = [&s](CharacterId id) {
                const std::string sql = "UPDATE characters SET data_version = data_version + 1 WHERE id = " + std::to_string(id);
                GS_CHECK(sqlite3_exec(s.Db().Handle(), sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
            };
            GS_CHECK(sqlite3_create_function(s.Db().Handle(), "mmo_test_sleep", 1, SQLITE_UTF8, nullptr, SqlSleep,
                                             nullptr, nullptr) == SQLITE_OK);
            h.slowCharacterUpdates = [&s](bool on) {
                const std::string sql = on
                    ? "CREATE TEMP TRIGGER mmo_slow_chars BEFORE UPDATE ON main.characters BEGIN SELECT mmo_test_sleep(" +
                          std::to_string(gs_contract::kSlowTriggerMs) + "); END"
                    : std::string("DROP TRIGGER IF EXISTS temp.mmo_slow_chars");
                GS_CHECK(sqlite3_exec(s.Db().Handle(), sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
            };
            h.dropCommitReplies = [&s](int n) { s.DropCommitRepliesForTest(n); };
            auto second = SqliteGameStore::OpenUncappedForTest(path, 1000);  // second connection: lease race
            GS_CHECK(second.ok());
            if (second) h.leaseSecond = second.value().get();
            h.execSql = [&s](const std::string& sql) {
                return sqlite3_exec(s.Db().Handle(), sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK;
            };
            h.ticketRows = [&s] { return TicketRows(s.Db().Handle()); };
            gs_contract::Run(s, h);
            gs_contract::RunGuildInviteJoin(s);  // R-31

            // Best-effort rehash on login with a stronger work factor.
            const std::string before = StoredHash(s.Db(), "Alice_1");
            GS_CHECK(crypto::NeedsRehash(before, 2000));
            auto strong = SqliteGameStore::OpenUncappedForTest(path, 2000);
            GS_CHECK(strong.ok());
            if (strong) {
                GS_CHECK(strong.value()->VerifyLogin("alice_1", "secret1").ok());
                const std::string after = StoredHash(s.Db(), "Alice_1");
                GS_CHECK(after != before && !crypto::NeedsRehash(after, 2000));
                GS_CHECK(strong.value()->VerifyLogin("Alice_1", "secret1").ok());
            }
        }
    }
    // Factory: same url rules as OpenWorldStore; password in conninfo always refused.
    {
        std::string err;
        auto f = mmo::store::OpenGameStore("sqlite:" + path, 1000, err);
        GS_CHECK(f != nullptr);
        if (f) GS_CHECK(f->VerifyLogin("Alice_1", "secret1").ok());
        err.clear();
        GS_CHECK(mmo::store::OpenGameStore("postgres:host=127.0.0.1 password=x", 1000, err) == nullptr && !err.empty());
        GS_CHECK(err.find("password=x") == std::string::npos);
        err.clear();
        GS_CHECK(mmo::store::OpenGameStore("mysql:x", 1000, err) == nullptr && !err.empty());
        GS_CHECK(mmo::store::OpenGameStore(dir + "/no_such_dir/x.db", 1000, err) == nullptr);
    }
    TestServiceGuildReadErrors(dir);
    TestServiceOpRetry(dir);
    TestServiceLookups(dir);
    TestServiceTransfer(dir);
    TestUpgradeV11(dir);
    TestServiceTickets(dir);
    TestServiceTicketPurge(dir);
    std::printf("game_store_tests: %d passed, %d failed\n", gs_contract::g_pass, gs_contract::g_fail);
    return gs_contract::g_fail == 0 ? 0 : 1;
}
