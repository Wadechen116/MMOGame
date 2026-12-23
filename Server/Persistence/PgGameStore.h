#pragma once
// PostgreSQL backend of IGameStore (owner: Claude lane). Same semantics and error codes as SqliteGameStore.
// - Unique violations are mapped by constraint/index name (ux_accounts_username, ux_characters_name,
//   ux_guilds_name, guild_members_character_id_key); 23503 -> ForeignKey, 23514 -> InvalidInput, else Io.
// - Case-insensitive names via lower(); reads of a character/guild run in REPEATABLE READ READ ONLY.
// - SaveCharacter locks the character row (FOR UPDATE) before the data_version check; AddGuildMember locks the
//   guild row before counting members, so concurrent joins cannot exceed maxMembers.
// - Character leases: Acquire and the fenced saves lock the characters row FOR UPDATE, then the character_leases
//   row FOR UPDATE, and only then read the DB clock in a SEPARATE statement (clock_timestamp after the locks).
//   Renew/Release lock only the lease row (never a characters row after it), so the global lock order
//   characters -> character_leases is kept.
// One instance = one connection = one thread.
#include "ExperienceProfile.h"
#include "GameStore.h"
#include "PgConn.h"

#include <memory>
#include <string>

namespace mmo::store {

class PgGameStore final : public persist::IGameStore {
public:
    // conninfo without password (libpq takes it from PGPASSWORD / PGPASSFILE). Applies the PG schema if needed.
    static std::unique_ptr<PgGameStore> Open(const std::string& conninfo, uint32_t kdfIterations, std::string& error);
    // v15 phase 3 C2: wraps a store::OpenCappedPg connection (must carry the cap fence and `version` must be inside
    // its range; else nullptr). No schema work. Not wired into any server yet.
    static std::unique_ptr<PgGameStore> AdoptCapped(std::unique_ptr<pg::Conn> c, uint32_t kdfIterations, int version, const pg::CapExpect* expected);
    // Schema16 E3: explicit experience profile, chosen once (mirrors PgWorldStore::Open/AdoptCapped(profile)).
    //   Legacy: exactly the overloads above (ApplyPgSchema refuses a schema-16 database).
    //   Exp16 : NO schema work; ValidatePgExp16Schema (the SAME read-only validation as PgWorldStore) must pass;
    //           AdoptCapped additionally needs a cap fence that admits schema 16. Characters are then read with
    //           exp_curve_version and refused unless curve 16, level 1..1000, exp >= 0. Refusal: nullptr + error.
    static std::unique_ptr<PgGameStore> Open(const std::string& conninfo, uint32_t kdfIterations, ExperienceProfile profile,
                                             std::string& error);
    static std::unique_ptr<PgGameStore> AdoptCapped(std::unique_ptr<pg::Conn> c, uint32_t kdfIterations, int version,
                                                    ExperienceProfile profile, std::string& error, const pg::CapExpect* expected);
    // Schema17 runtime (party-PG lane): Exp16 character mode on an OpenCappedPg(DbMode::V17) connection: the fence
    // must be exactly 17..17 and ValidatePgParty17Schema must pass now and on every reconnect. SchemaVersion() == 17.
    static std::unique_ptr<PgGameStore> AdoptCappedParty17(std::unique_ptr<pg::Conn> c, uint32_t kdfIterations, std::string& error, const pg::CapExpect* expected);
    ExperienceProfile ExpProfile() const override { return profile_; }

    int SchemaVersion() const override { return schemaVersion_; }
    persist::Result<persist::AccountId> CreateAccount(const std::string& username, const std::string& password) override;
    persist::Result<persist::AccountId> VerifyLogin(const std::string& username, const std::string& password) override;
    persist::Result<persist::CharacterId> CreateCharacter(persist::AccountId account, const std::string& name, int32_t classId) override;
    persist::Result<persist::CharacterId> CreateCharacterAs(persist::AccountId account, const std::string& name, int32_t classId,
                                                            const NodeIdentity& creator) override;
    persist::Result<std::vector<persist::CharacterRecord>> ListCharacters(persist::AccountId account) override;
    persist::Result<persist::CharacterRecord> LoadCharacter(persist::CharacterId id) override;
    persist::Result<persist::Unit> SaveCharacter(const persist::CharacterRecord& rec) override;
    persist::Result<persist::Unit> AddGold(persist::CharacterId id, int64_t delta) override;
    persist::Result<persist::GuildId> CreateGuild(persist::CharacterId leader, const std::string& name) override;
    persist::Result<persist::GuildId> SaveCharacterAndCreateGuild(const persist::CharacterRecord& rec, const std::string& guildName) override;
    persist::Result<persist::Unit> AddGuildMember(persist::GuildId guild, persist::CharacterId member, size_t maxMembers) override;
    persist::Result<persist::Unit> JoinGuildViaInvite(persist::GuildId guild, persist::CharacterId member,
                                                      persist::CharacterId inviter, size_t maxMembers) override;
    persist::Result<persist::Unit> JoinGuildViaInvite(persist::GuildId guild, persist::CharacterId member,
                                                      persist::CharacterId inviter, size_t maxMembers,
                                                      const persist::CharacterFence& f) override;
    persist::Result<persist::Unit> RemoveGuildMember(persist::GuildId guild, persist::CharacterId member) override;
    persist::Result<persist::Unit> SetGuildRank(persist::GuildId guild, persist::CharacterId member, persist::GuildRank rank) override;
    persist::Result<persist::Unit> TransferGuildLeader(persist::GuildId guild, persist::CharacterId newLeader) override;
    persist::Result<persist::GuildRecord> LoadGuild(persist::GuildId guild) override;
    persist::Result<persist::GuildId> FindGuildByCharacter(persist::CharacterId c) override;
    // Read-only directory: one autocommit SELECT each (no locks); name via ux_characters_name (lower(name)).
    persist::Result<persist::CharacterIdLookup> LookupCharacterIdByName(const std::string& name) override;
    persist::Result<std::vector<persist::CharacterNameEntry>> LookupCharacterNames(
        const std::vector<persist::CharacterId>& ids) override;
    persist::Result<persist::AppliedOpLookup> LookupAppliedOp(persist::CharacterId characterId, uint64_t opId) override;
    persist::Result<persist::CharacterLease> AcquireCharacterLease(persist::CharacterId id, const NodeIdentity& owner, uint32_t ttlMs) override;
    persist::Result<persist::CharacterLease> RenewCharacterLease(const persist::CharacterFence& f, uint32_t ttlMs) override;
    persist::Result<persist::Unit> ReleaseCharacterLease(const persist::CharacterFence& f) override;
    persist::Result<persist::Unit> SaveCharacter(const persist::CharacterRecord& rec, const persist::CharacterFence& f) override;
    persist::Result<persist::GuildId> SaveCharacterAndCreateGuild(const persist::CharacterRecord& rec, const std::string& guildName,
                                                                  const persist::CharacterFence& f) override;
    persist::Result<persist::Unit> AddGuildMember(persist::GuildId guild, persist::CharacterId member, size_t maxMembers,
                                                  const persist::CharacterFence& f) override;
    persist::Result<persist::Unit> RemoveGuildMember(persist::GuildId guild, persist::CharacterId member,
                                                     const persist::CharacterFence& f) override;
    persist::Result<persist::Unit> SetGuildRank(persist::GuildId guild, persist::CharacterId member, persist::GuildRank rank,
                                                const persist::CharacterFence& f) override;
    persist::Result<persist::Unit> TransferGuildLeader(persist::GuildId guild, persist::CharacterId newLeader,
                                                       const persist::CharacterFence& f) override;
    persist::Result<persist::Unit> KickGuildMember(persist::GuildId guild, persist::CharacterId target,
                                                   const persist::CharacterFence& f) override;

    persist::Result<persist::Unit> TransferCharacterMap(const persist::CharacterRecord& rec, const persist::CharacterFence& f,
                                                        uint32_t targetMap, float x, float y) override;
    // Map-transfer handoff tickets (schema v12; GameStore.h). Lock order characters -> character_leases ->
    // transfer_tickets (registry_nodes FOR SHARE first when registration is enforced).
    persist::Result<persist::Unit> IssueTransferTicket(const persist::CharacterRecord& rec, const persist::CharacterFence& f,
                                                       const persist::TransferTicketIssue& t) override;
    persist::Result<persist::TransferReceipt> LookupTransferReceipt(const persist::TransferId& transferId) override;
    persist::Result<persist::TransferClaimResult> ClaimTransferTicket(const persist::TransferClaim& c, const NodeIdentity& owner,
                                                                      uint32_t leaseTtlMs) override;
    persist::Result<persist::Unit> FinalizeTransferClaim(const persist::TransferId& transferId,
                                                         const persist::TransferAttempt& clientAttempt,
                                                         const persist::CharacterFence& f) override;
    persist::Result<size_t> PurgeTransferTickets(size_t limit) override;
    // GM extension (GameStore.h): explicit provisioning only (never ApplyPgSchema).
    persist::Result<int> LoadGmLevel(persist::AccountId account) override;
    persist::Result<persist::Unit> ProvisionGmExtension() override;
    persist::Result<persist::Unit> SetGmLevel(persist::AccountId account, int level) override;
    persist::OpApplied LastOpApplied() const override { return lastOp_; }
    bool ArmNextOp(const persist::CharacterOp& op) override { armed_ = op; return true; }

    pg::Conn& Connection() { return *conn_; }  // tests only
    // Tests only: the next n fenced writes that COMMIT successfully report Io anyway (the COMMIT reply was lost).
    void DropCommitRepliesForTest(int n) { dropReplies_ = n; }
    // Registration enforcement (RegistrationRules.h; default OFF). When ON, Acquire/RenewCharacterLease first lock
    // the owner's registry_nodes row FOR SHARE (lock order registry_nodes first) and require active boot == owner
    // boot, policy enabled, role Map; otherwise Unregistered.
    void SetRequireRegistration(bool on) { requireRegistration_ = on; }

private:
    persist::Result<persist::GuildId> SaveAndCreateGuild(const persist::CharacterRecord& rec, const std::string& guildName,
                                                         const persist::CharacterFence* fence);
    persist::Result<persist::Unit> AddMember(persist::GuildId g, persist::CharacterId member, size_t maxMembers,
                                             const persist::CharacterFence* fence, persist::CharacterId inviter = 0);
    persist::Result<persist::Unit> RemoveMember(persist::GuildId g, persist::CharacterId member, const persist::CharacterFence* fence);
    persist::Result<persist::Unit> SetRank(persist::GuildId g, persist::CharacterId member, persist::GuildRank rank,
                                           const persist::CharacterFence* fence);
    persist::Result<persist::Unit> TransferLeader(persist::GuildId g, persist::CharacterId newLeader, const persist::CharacterFence* fence);
    persist::Result<persist::Unit> TransferIn(const persist::CharacterRecord& rec, const persist::CharacterFence& f,
                                              uint32_t targetMap, float x, float y, const persist::TransferTicketIssue* ticket);
    PgGameStore(std::unique_ptr<pg::Conn> c, uint32_t kdf, int version) : conn_(std::move(c)), iterations_(kdf), schemaVersion_(version) {}
    std::unique_ptr<pg::Conn> conn_;
    uint32_t iterations_;
    int schemaVersion_;
    ExperienceProfile profile_ = ExperienceProfile::Legacy;  // schema16 E3: set once by Open/AdoptCapped(profile)
    std::string dummyHash_;
    bool requireRegistration_ = false;
    persist::OpApplied lastOp_;
    int dropReplies_ = 0;
    persist::CharacterOp armed_, curOp_;  // armed_: ArmNextOp; curOp_: op of the fenced write in progress
    void TakeOp() { lastOp_ = {}; curOp_ = armed_; armed_ = {}; }
    bool DropReplyForTest() { return dropReplies_ > 0 && dropReplies_-- > 0; }
};

} // namespace mmo::store
