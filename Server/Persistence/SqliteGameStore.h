#pragma once
// SQLite backend of IGameStore: owns a Database and delegates to the repos in Persistence.h.
#include "DeployLock.h"
#include "ExperienceProfile.h"
#include "GameStore.h"

#include <memory>
#include <string>

namespace mmo::persist {

class SqliteGameStore final : public IGameStore {
public:
    // TESTS ONLY (R-07 L2): raw Database::Open of the file (uncapped: no deployment lock, no per-transaction guard).
    // Production opens through store::OpenGameStore (OpenCappedAcquire(Legacy15 / V16 / V17) + FromCapped/OpenProfile).
    static Result<std::unique_ptr<SqliteGameStore>> OpenUncappedForTest(const std::string& path, uint32_t kdfIterations = 600000);
    // v15 phase 3 C3a: wraps a handle from OpenCapped/OpenCappedAcquire (every transaction runs the cap guard).
    // nullptr in -> nullptr out.
    // Schema16 E3: refuses (nullptr) a handle above kProductionSchemaVersion (a v16 capped handle needs OpenProfile).
    // R-07 L2: `lock` (optional) is the handle's deployment lock; the store releases it after closing the handle (on
    // refusal too).
    static std::unique_ptr<SqliteGameStore> FromCapped(std::unique_ptr<Database> db, uint32_t kdfIterations = 600000,
                                                       std::unique_ptr<deploy::FileDeployLock> lock = nullptr);
    // Schema16 E3: explicit experience profile, chosen once (mirrors store::WorldStore::Open).
    //   Legacy: the handle's schema must be 0..kProductionSchemaVersion (a v16 file is refused); same store as before.
    //           R-07 L1: and the handle must be capped and not ownership-lost (uncapped only via OpenUncappedForTest).
    //   Exp16 : the handle must come from OpenCapped(DbMode::V16) and pass store::ValidateExp16Handle (the SAME
    //           read-only validation as WorldStore::Open(Exp16)); characters are then read with exp_curve_version.
    // `lock` (optional) is the deployment lock of the handle; the store keeps it until after the handle is closed.
    // Refusal: nullptr + error; nothing is written (the handle and lock are released).
    static std::unique_ptr<SqliteGameStore> OpenProfile(std::unique_ptr<Database> db, store::ExperienceProfile profile,
                                                        uint32_t kdfIterations, std::string& error,
                                                        std::unique_ptr<deploy::FileDeployLock> lock = nullptr);
    // Schema17 party award (lane D2, --party-awards): Exp16 profile on a handle from OpenCapped(DbMode::V17) that
    // passes store::ValidateParty17Handle. The character tables are the unchanged v16 contract. Refusal as OpenProfile.
    static std::unique_ptr<SqliteGameStore> OpenParty17(std::unique_ptr<Database> db, uint32_t kdfIterations, std::string& error,
                                                        std::unique_ptr<deploy::FileDeployLock> lock = nullptr);
    store::ExperienceProfile ExpProfile() const override { return profile_; }

    int SchemaVersion() const override { return db_->SchemaVersion(); }
    Result<AccountId> CreateAccount(const std::string& u, const std::string& p) override { return accounts_.Create(u, p); }
    Result<AccountId> VerifyLogin(const std::string& u, const std::string& p) override { return accounts_.VerifyLogin(u, p); }
    bool SupportsSplitAuth() const override { return true; }
    uint32_t KdfIterations() const override { return accounts_.Iterations(); }
    Result<LoginLookup> LookupLogin(const std::string& u) override
    {
        auto r = accounts_.LookupLogin(u);
        if (!r) return r.error();
        LoginLookup out;
        out.found = r.value().found;
        out.id = r.value().id;
        out.hash = std::move(r.value().hash);
        return out;
    }
    Result<Unit> ReplacePasswordHash(AccountId id, const std::string& e, const std::string& f) override { return accounts_.ReplaceHash(id, e, f); }
    Result<AccountId> CreateAccountWithHash(const std::string& u, const std::string& h) override { return accounts_.CreateWithHash(u, h); }
    Result<CharacterId> CreateCharacter(AccountId a, const std::string& n, int32_t c) override { return chars_.Create(a, n, c); }
    Result<CharacterId> CreateCharacterAs(AccountId a, const std::string& n, int32_t c, const store::NodeIdentity& creator) override;
    Result<std::vector<CharacterRecord>> ListCharacters(AccountId a) override { return chars_.ListByAccount(a); }
    Result<CharacterRecord> LoadCharacter(CharacterId id) override { return chars_.Load(id); }
    Result<Unit> SaveCharacter(const CharacterRecord& r) override { return chars_.Save(r); }
    Result<Unit> AddGold(CharacterId id, int64_t d) override { return chars_.AddGold(id, d); }
    Result<GuildId> CreateGuild(CharacterId l, const std::string& n) override { return guilds_.Create(l, n); }
    Result<GuildId> SaveCharacterAndCreateGuild(const CharacterRecord& rec, const std::string& guildName) override;
    Result<Unit> AddGuildMember(GuildId g, CharacterId m, size_t max) override { return guilds_.AddMember(g, m, max); }
    Result<Unit> RemoveGuildMember(GuildId g, CharacterId m) override { return guilds_.RemoveMember(g, m); }
    Result<Unit> SetGuildRank(GuildId g, CharacterId m, GuildRank r) override { return guilds_.SetRank(g, m, r); }
    Result<Unit> TransferGuildLeader(GuildId g, CharacterId m) override { return guilds_.TransferLeader(g, m); }
    Result<GuildRecord> LoadGuild(GuildId g) override { return guilds_.Load(g); }
    Result<GuildId> FindGuildByCharacter(CharacterId c) override { return guilds_.FindByCharacter(c); }
    // Read-only directory: plain SELECTs (name uses the characters.name UNIQUE COLLATE NOCASE index).
    Result<CharacterIdLookup> LookupCharacterIdByName(const std::string& name) override;
    Result<std::vector<CharacterNameEntry>> LookupCharacterNames(const std::vector<CharacterId>& ids) override;
    Result<AppliedOpLookup> LookupAppliedOp(CharacterId characterId, uint64_t opId) override;

    // Character leases: every lease operation and fenced save is one top-level BEGIN IMMEDIATE transaction (one
    // writer per file), so the lease row, the DB clock and the write are judged together. Refuses to nest (Io).
    Result<CharacterLease> AcquireCharacterLease(CharacterId id, const store::NodeIdentity& owner, uint32_t ttlMs) override;
    Result<CharacterLease> RenewCharacterLease(const CharacterFence& f, uint32_t ttlMs) override;
    Result<Unit> ReleaseCharacterLease(const CharacterFence& f) override;
    Result<Unit> SaveCharacter(const CharacterRecord& rec, const CharacterFence& f) override;
    Result<GuildId> SaveCharacterAndCreateGuild(const CharacterRecord& rec, const std::string& guildName,
                                                const CharacterFence& f) override;
    Result<Unit> AddGuildMember(GuildId g, CharacterId m, size_t max, const CharacterFence& f) override;
    Result<Unit> JoinGuildViaInvite(GuildId g, CharacterId m, CharacterId inviter, size_t max) override
    {
        return guilds_.AddMemberByInvite(g, m, inviter, max);
    }
    Result<Unit> JoinGuildViaInvite(GuildId g, CharacterId m, CharacterId inviter, size_t max, const CharacterFence& f) override;
    Result<Unit> RemoveGuildMember(GuildId g, CharacterId m, const CharacterFence& f) override;
    Result<Unit> SetGuildRank(GuildId g, CharacterId m, GuildRank r, const CharacterFence& f) override;
    Result<Unit> TransferGuildLeader(GuildId g, CharacterId m, const CharacterFence& f) override;
    Result<Unit> KickGuildMember(GuildId g, CharacterId target, const CharacterFence& f) override;

    // Registration enforcement (RegistrationRules.h; default OFF = standalone). When ON, Acquire/RenewCharacterLease
    // first require the owner boot to be the active registration of an enabled Map node; otherwise Unregistered.
    void SetRequireRegistration(bool on) { requireRegistration_ = on; }

    Result<Unit> TransferCharacterMap(const CharacterRecord& rec, const CharacterFence& f, uint32_t targetMap, float x,
                                      float y) override;
    // Map-transfer handoff tickets (schema v12): one BEGIN IMMEDIATE transaction each (GameStore.h).
    Result<Unit> IssueTransferTicket(const CharacterRecord& rec, const CharacterFence& f, const TransferTicketIssue& t) override;
    Result<TransferReceipt> LookupTransferReceipt(const TransferId& transferId) override;
    Result<TransferClaimResult> ClaimTransferTicket(const TransferClaim& c, const store::NodeIdentity& owner,
                                                    uint32_t leaseTtlMs) override;
    Result<Unit> FinalizeTransferClaim(const TransferId& transferId, const TransferAttempt& clientAttempt,
                                       const CharacterFence& f) override;
    Result<size_t> PurgeTransferTickets(size_t limit) override;
    OpApplied LastOpApplied() const override { return lastOp_; }
    // GM extension (GameStore.h): explicit provisioning only, BEGIN IMMEDIATE transactions.
    Result<int> LoadGmLevel(AccountId account) override;
    Result<Unit> ProvisionGmExtension() override;
    Result<Unit> SetGmLevel(AccountId account, int level) override;
    bool ArmNextOp(const CharacterOp& op) override { armed_ = op; return true; }

    Database& Db() { return *db_; }  // tests only
    // Tests only: the next n fenced writes that COMMIT successfully report Io anyway (a lost COMMIT reply).
    void DropCommitRepliesForTest(int n) { dropReplies_ = n; }

private:
    SqliteGameStore(std::unique_ptr<Database> db, uint32_t kdf)
        : db_(std::move(db)), accounts_(*db_, kdf), chars_(*db_), guilds_(*db_) {}
    // Declared before db_: destroyed AFTER the handle (the deployment lock outlives every use of the file).
    std::unique_ptr<deploy::FileDeployLock> lock_;
    store::ExperienceProfile profile_ = store::ExperienceProfile::Legacy;
    std::unique_ptr<Database> db_;
    AccountRepo accounts_;  // caches the dummy hash for login timing
    CharacterRepo chars_;
    GuildRepo guilds_;
    bool requireRegistration_ = false;
    OpApplied lastOp_;
    int dropReplies_ = 0;
    CharacterOp armed_, curOp_;  // armed_: ArmNextOp; curOp_: op of the fenced write in progress
    Result<Unit> TransferIn(const CharacterRecord& rec, const CharacterFence& f, uint32_t targetMap, float x, float y,
                            const TransferTicketIssue* ticket);
    void TakeOp() { lastOp_ = {}; curOp_ = armed_; armed_ = {}; }
    bool DropReplyForTest() { return dropReplies_ > 0 && dropReplies_-- > 0; }
};

} // namespace mmo::persist
