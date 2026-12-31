#pragma once
// IGameStore: backend-neutral game data (accounts, characters, guilds). Owner: Claude lane.
// Implementations: SqliteGameStore (single PC / tests) and PgGameStore (PostgreSQL, multi-PC).
// Every implementation has the SAME semantics and error codes as the SQLite repos in Persistence.h:
// - CreateAccount: InvalidInput (username 3..31 [A-Za-z0-9_], password 6..63 bytes), UsernameTaken (case-insensitive).
// - VerifyLogin: InvalidCredentials for unknown user AND wrong password (dummy-hash timing); weaker hashes are
//   upgraded best-effort on success; crypto failure -> Io.
// - CreateCharacter: InvalidInput, NameTaken (case-insensitive), ForeignKey (unknown account).
// - LoadCharacter / SaveCharacter / AddGold: NotFound; Save refuses snapshots older than the stored data_version
//   (StaleSnapshot); AddGold below zero -> InvalidInput.
// - Guilds: NameTaken, AlreadyInGuild, GuildFull, NotFound (guild), ForeignKey (character), NotInGuild.
// - OUTCOME UNKNOWN: Error::Io from any mutation (CreateAccount, CreateCharacter, SaveCharacter,
//   SaveCharacterAndCreateGuild, AddGold, CreateGuild, AddGuildMember, RemoveGuildMember, SetGuildRank,
//   TransferGuildLeader) means the write may or may not have committed (e.g. the COMMIT reply was lost).
//   Stores never retry internally. Callers must NOT compensate (e.g. refund gold); hold the character and
//   reload it from the DB instead.
// - Character leases (schema v5): exactly one writer process (node, boot) per character, fenced by an epoch.
//   AcquireCharacterLease: unowned or expired (DB clock) -> new lease with epoch+1; same node+boot with a valid
//   lease -> the same lease (epoch unchanged, expiry extended); valid lease of another owner -> LeaseHeld;
//   unknown character -> NotFound. Renew never revives an expired lease (LeaseExpired) and refuses another
//   owner/epoch (NotOwner). Release expires the lease immediately (NotOwner if it is no longer ours).
//   The fenced SaveCharacter / SaveCharacterAndCreateGuild check the fence INSIDE the write transaction, after
//   locking the character row and then the lease row and reading the DB clock: lease row missing / owner or epoch
//   mismatch -> NotOwner, expired -> LeaseExpired; nothing is written then. After all mutations, immediately before
//   COMMIT, the fence is checked AGAIN (same held lease row lock, fresh DB clock): a slow statement that outlived
//   the lease rolls everything back with LeaseExpired. Renew does the same final check (never commits a renewal of
//   a lease that expired meanwhile). This narrows the window to the COMMIT itself; it is not an exact bound. ttlMs: 1..600000 else InvalidInput.
//   The unfenced SaveCharacter stays for single-process / legacy use; the live server uses the fenced one.
//   Registry Register revocation of a retired boot expires that boot's character leases in the same transaction.
//   Transfer tickets (schema v12): a successful AcquireCharacterLease is a normal login. In the same transaction it
//   invalidates every issued / claimed (unfinalized) transfer ticket of the character (state invalidated), so a
//   ticket can never be redeemed after a normal login. A live lease that is the lease of a claimed but unfinalized
//   ticket whose claim is older than kTransferFinalizeWindowMs is taken over (epoch + 1) instead of LeaseHeld.
//   Registration enforcement (StoreOptions::requireRegistration, default OFF): Acquire/RenewCharacterLease first
//   require the owner boot to be the active registration of an enabled Map node (RegistrationRules.h), else
//   Unregistered and nothing changes. Fenced saves rely on the lease (Register's revocation expires it).
// - Durable operation ids (schema v9): ArmNextOp(op) attaches op (opId != 0) to the NEXT fenced character write
//   (SaveCharacter / SaveCharacterAndCreateGuild / Add/RemoveGuildMember / SetGuildRank / TransferGuildLeader /
//   TransferCharacterMap with a
//   fence); that call consumes it whatever its outcome (any other call leaves it armed). Inside the
//   same transaction, AFTER the fence check (lock order characters -> character_leases -> guild rows), the store
//   looks up character_applied_ops(character_id, op_id): same op_id + same fingerprint -> Ok with
//   LastOpApplied().alreadyApplied and the recorded data_version / value (guild id of a guild create), nothing is
//   written; same op_id + different fingerprint -> OpConflict, nothing is written; otherwise the write is applied and
//   the op row is inserted (the oldest rows beyond kAppliedOpsPerCharacter are deleted in the same transaction)
//   before the final fence recheck + COMMIT. The fence check comes FIRST: replaying an applied op after the lease
//   was lost returns NotOwner / LeaseExpired, never Ok (the caller must not treat a refused writer as current).
//   A retry after Io with the SAME op (same id + fingerprint) is therefore safe: it either applies once or reports
//   the earlier commit. Never retry with a new op id. Calls without an op behave exactly as before.
// One instance = one connection = one thread.
#include "ExperienceProfile.h"
#include "IWorldStore.h"  // store::NodeIdentity
#include "Persistence.h"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace mmo::persist {

constexpr uint32_t kMaxCharacterLeaseTtlMs = 600000;

struct CharacterLease {
    CharacterId characterId = 0;
    store::NodeIdentity owner;
    uint64_t epoch = 0;
    int64_t expiresAtMs = 0;  // DB clock
    int64_t dbNowMs = 0;      // DB clock at grant/renew
};
constexpr int kAppliedOpsPerCharacter = 64;
constexpr float kMaxTransferCoord = 1e7f;  // TransferCharacterMap: |x|, |y| must be below this
constexpr uint32_t kMaxMapId = 65535;       // TransferCharacterMap: targetMap in 1..kMaxMapId

// Read-only character directory lookups (cross-Map whisper delivery).
constexpr size_t kMaxCharacterNameLookup = 64;  // max ids per LookupCharacterNames call
struct CharacterIdLookup {
    bool found = false;
    CharacterId characterId = 0;
};
// LookupAppliedOp result: whether op_id is in the character's durable op ring, its fingerprint, and the ring size
// (rows of the character). ringSize < kAppliedOpsPerCharacter proves no row of this character was ever evicted.
struct AppliedOpLookup {
    bool found = false;
    uint64_t fingerprint = 0;  // valid when found
    int ringSize = 0;
};
struct CharacterNameEntry {
    CharacterId id = 0;
    std::string name;  // stored spelling (as created)
};

// Durable operation id of one logical fenced write (see the header comment). opId 0 = none.
// opId is unique only within one process lifetime (PersistenceService: random per-process high 32 bits | sequence
// 1..2^32-1, no wrap). Same-op retries are immediate and in-process; there is no guarantee for an external or
// delayed replay across processes.
struct CharacterOp {
    uint64_t opId = 0;
    uint64_t fingerprint = 0;  // 64-bit hash of the canonical request bytes
    bool Empty() const { return opId == 0; }
};
// Outcome of the last fenced write that carried an op (IGameStore::LastOpApplied).
struct OpApplied {
    bool alreadyApplied = false;  // true: replay of an earlier commit, nothing written now
    int64_t dataVersion = 0;      // characters.data_version right after the (original) commit
    int64_t value = 0;            // operation result (guild id of SaveCharacterAndCreateGuild), else 0
};

// TransferCharacterMap input bounds that need no DB read (the durable map_id check is done in the transaction).
inline bool ValidTransferTarget(uint32_t targetMap, float x, float y)
{
    auto ok = [](float v) { return std::isfinite(v) && v > -kMaxTransferCoord && v < kMaxTransferCoord; };
    return targetMap >= 1 && targetMap <= kMaxMapId && ok(x) && ok(y);
}

// Proof of character write authority passed with every fenced save.
struct CharacterFence {
    CharacterId characterId = 0;
    store::NodeIdentity owner;
    uint64_t epoch = 0;
};

// ---- map-transfer handoff tickets (schema v12; docs/design/map-transfer.md "Durable handoff requirements") ----
// Lifecycle of one row of transfer_tickets (keyed by a random, immutable 16-byte transfer id):
//   issued (source commit) -> claimed (target, bound to one client attempt, exclusive lease) -> finalized (target,
//   before AOI/gameplay). A normal login (AcquireCharacterLease) invalidates issued / claimed rows of the character.
// The DB stores only SHA-256(secret) of the 32-byte ticket secret; the secret itself is never written, logged or
// printed by any store. All times are the DB clock.
constexpr size_t kTransferIdBytes = 16;
constexpr size_t kTransferSecretBytes = 32;
constexpr size_t kTransferHashBytes = 32;        // SHA-256 of the secret
constexpr size_t kTransferAttemptBytes = 16;     // client attempt id
constexpr uint32_t kTransferTicketTtlMs = 60000;      // proposed default lifetime (issue ttlMs)
constexpr uint32_t kMaxTransferTicketTtlMs = 600000;  // issue ttlMs must be 1..this
// A claimed but unfinalized ticket whose claim is older than this may be overridden by a normal login (see
// AcquireCharacterLease below): the claimed target never finalized (client vanished), the lease is taken over.
constexpr int64_t kTransferFinalizeWindowMs = 30000;
// Terminal receipts/tombstones are kept until expires_db_ms + this (well beyond the in-process retry horizon of
// seconds), then removed by PurgeTransferTickets in bounded batches.
constexpr int64_t kTransferTicketRetentionMs = 24LL * 3600 * 1000;
constexpr size_t kMaxTransferPurgeBatch = 10000;

using TransferId = std::array<uint8_t, kTransferIdBytes>;
using TransferHash = std::array<uint8_t, kTransferHashBytes>;
using TransferAttempt = std::array<uint8_t, kTransferAttemptBytes>;

// Logical destination: world / map / region, NOT a target boot (a standby that takes the region over may serve it).
struct TransferDestination {
    uint64_t world = 0;
    uint32_t map = 0;
    uint64_t region = 0;
    bool operator==(const TransferDestination& o) const { return world == o.world && map == o.map && region == o.region; }
};

enum class TransferState : int { Issued = 0, Claimed = 1, Finalized = 2, Invalidated = 3 };

// Source side input. transferId and ticketHash are generated ONCE per logical transfer by the caller and reused
// unchanged on every same-op retry (never regenerated).
struct TransferTicketIssue {
    TransferId transferId{};
    TransferHash ticketHash{};      // SHA-256 of the 32-byte secret
    TransferDestination destination;  // destination.map is the character's new map_id
    float x = 0, y = 0;             // position on the destination map
    uint32_t ttlMs = kTransferTicketTtlMs;
};

// Read-only exact receipt (LookupTransferReceipt).
struct TransferReceipt {
    bool found = false;
    CharacterId characterId = 0;
    AccountId account = 0;
    uint64_t opId = 0, fingerprint = 0;  // durable op of the issuing transaction (0 = none)
    TransferDestination destination;
    int64_t resultDataVersion = 0;
    int64_t expiresDbMs = 0;
    TransferState state = TransferState::Issued;
};

struct TransferClaim {
    TransferHash ticketHash{};        // SHA-256 of the secret presented by the client
    TransferAttempt clientAttempt{};  // stable per client attempt (retry of the same attempt: same id)
    TransferDestination destination;  // the caller's own map / region
};
struct TransferClaimResult {
    TransferId transferId{};
    AccountId account = 0;
    CharacterId characterId = 0;
    CharacterLease lease;            // fence of the claimed session: (characterId, owner, epoch)
    bool alreadyClaimed = false;     // true: an earlier call of the SAME attempt claimed it (nothing changed now)
};

class IGameStore {
public:
    virtual ~IGameStore() = default;

    virtual int SchemaVersion() const = 0;
    // Schema16 E3: experience profile the store was opened with (chosen once at open; default Legacy). Exp16 stores
    // (SqliteGameStore::OpenProfile / PgGameStore::Open/AdoptCapped with Exp16) run only on a validated schema 16.
    virtual store::ExperienceProfile ExpProfile() const { return store::ExperienceProfile::Legacy; }

    virtual Result<AccountId> CreateAccount(const std::string& username, const std::string& password) = 0;
    virtual Result<AccountId> VerifyLogin(const std::string& username, const std::string& password) = 0;

    // ---- Split password auth (lane loginpool, R-66). DB-only halves of CreateAccount / VerifyLogin so the PBKDF2 KDF
    // runs on PersistenceService's hash pool instead of the store worker. Same rules and errors as the one-call forms
    // (the caller does the KDF with crypto::HashPassword / VerifyPassword / NeedsRehash at KdfIterations()).
    // Stores that do not override report SupportsSplitAuth() == false and PersistenceService keeps calling
    // CreateAccount / VerifyLogin on the worker (old behaviour, unchanged).
    struct LoginLookup {
        bool found = false;
        AccountId id = 0;
        std::string hash;  // stored encoded hash (found only)
    };
    virtual bool SupportsSplitAuth() const { return false; }
    virtual uint32_t KdfIterations() const { return 0; }
    // Ok with found=false for an unknown username (the caller still runs the dummy verify). Io on read failure.
    virtual Result<LoginLookup> LookupLogin(const std::string& username) { (void)username; return Error::Io; }
    // Rehash compare-and-set: replaces the hash only if it is still `expected`. Ok also when 0 rows changed (a concurrent
    // password change won). OwnershipLost must be reported as such (the login then fails, as VerifyLogin does).
    virtual Result<Unit> ReplacePasswordHash(AccountId id, const std::string& expected, const std::string& fresh)
    { (void)id; (void)expected; (void)fresh; return Error::Io; }
    // CreateAccount with a hash computed by the caller from an already validated password (InvalidInput, UsernameTaken).
    virtual Result<AccountId> CreateAccountWithHash(const std::string& username, const std::string& hash)
    { (void)username; (void)hash; return Error::Io; }

    virtual Result<CharacterId> CreateCharacter(AccountId account, const std::string& name, int32_t classId) = 0;
    // CreateCharacter on behalf of node `creator`. With requireRegistration the store checks the registration of
    // `creator` INSIDE the insert transaction (registry_nodes FOR SHARE, then policy) and refuses with Unregistered
    // before writing anything. Without enforcement it is CreateCharacter. Stores without enforcement need not override.
    virtual Result<CharacterId> CreateCharacterAs(AccountId account, const std::string& name, int32_t classId,
                                                  const store::NodeIdentity& creator)
    {
        (void)creator;
        return CreateCharacter(account, name, classId);
    }
    virtual Result<std::vector<CharacterRecord>> ListCharacters(AccountId account) = 0;  // without inventory/equipment
    virtual Result<CharacterRecord> LoadCharacter(CharacterId id) = 0;
    virtual Result<Unit> SaveCharacter(const CharacterRecord& rec) = 0;
    virtual Result<Unit> AddGold(CharacterId id, int64_t delta) = 0;

    virtual Result<GuildId> CreateGuild(CharacterId leader, const std::string& name) = 0;
    // Saves `rec` and creates the guild led by rec.id in ONE transaction: both happen or neither.
    virtual Result<GuildId> SaveCharacterAndCreateGuild(const CharacterRecord& rec, const std::string& guildName) = 0;
    virtual Result<Unit> AddGuildMember(GuildId guild, CharacterId member, size_t maxMembers = SIZE_MAX) = 0;
    virtual Result<Unit> RemoveGuildMember(GuildId guild, CharacterId member) = 0;  // leader -> disband
    virtual Result<Unit> SetGuildRank(GuildId guild, CharacterId member, GuildRank rank) = 0;
    virtual Result<Unit> TransferGuildLeader(GuildId guild, CharacterId newLeader) = 0;
    virtual Result<GuildRecord> LoadGuild(GuildId guild) = 0;
    virtual Result<GuildId> FindGuildByCharacter(CharacterId c) = 0;  // NotInGuild

    // ---- character leases (see the header comment) ----
    virtual Result<CharacterLease> AcquireCharacterLease(CharacterId id, const store::NodeIdentity& owner, uint32_t ttlMs) = 0;
    virtual Result<CharacterLease> RenewCharacterLease(const CharacterFence& f, uint32_t ttlMs) = 0;
    virtual Result<Unit> ReleaseCharacterLease(const CharacterFence& f) = 0;
    // Fenced variants: rec.id must equal f.characterId (else InvalidInput).
    virtual Result<Unit> SaveCharacter(const CharacterRecord& rec, const CharacterFence& f) = 0;
    virtual Result<GuildId> SaveCharacterAndCreateGuild(const CharacterRecord& rec, const std::string& guildName,
                                                        const CharacterFence& f) = 0;
    // Fenced guild membership of an online actor: member must equal f.characterId (else InvalidInput). Lock order
    // characters -> character_leases -> guild rows; NotOwner / LeaseExpired -> no membership change.
    virtual Result<Unit> AddGuildMember(GuildId guild, CharacterId member, size_t maxMembers, const CharacterFence& f) = 0;
    virtual Result<Unit> RemoveGuildMember(GuildId guild, CharacterId member, const CharacterFence& f) = 0;
    // R-31 guild invite accept: join `member` to `guild` on an invite issued by `inviter`. ONE write transaction
    // (SQLite BEGIN IMMEDIATE / PG guild row lock) checks, in this order, and refuses with nothing written:
    //   guild missing -> NotFound; inviter no longer a member of that guild -> NotInGuild; inviter's durable rank
    //   below Officer (demoted) -> NotAuthorized; unknown member -> ForeignKey; member already in a guild ->
    //   AlreadyInGuild; guild at maxMembers -> GuildFull; then inserts the membership (rank Member).
    // Fenced variant: member must equal f.characterId (the joiner is the actor), same fence/op-id rules as the fenced
    // AddGuildMember. The defaults fail closed (Io) for stores that do not implement it.
    virtual Result<Unit> JoinGuildViaInvite(GuildId guild, CharacterId member, CharacterId inviter, size_t maxMembers)
    {
        (void)guild; (void)member; (void)inviter; (void)maxMembers;
        return Error::Io;
    }
    virtual Result<Unit> JoinGuildViaInvite(GuildId guild, CharacterId member, CharacterId inviter, size_t maxMembers,
                                            const CharacterFence& f)
    {
        (void)guild; (void)member; (void)inviter; (void)maxMembers; (void)f;
        return Error::Io;
    }
    // Fenced rank change / leadership transfer by an online actor (f.characterId, e.g. the guild leader); the target
    // member is not fenced (it may be offline). Authorization is enforced in the SAME transaction, after locking the
    // guild row (so a delayed command from a former leader cannot mutate the guild): the actor must currently be the
    // durable leader (guilds.leader_id == actor AND its guild_members rank is Leader); otherwise NotAuthorized and nothing
    // changes (non-member, officer, member, former leader after a transfer). SetGuildRank: leader only (officers may not
    // change ranks); the actor may not change its own rank (NotAuthorized); new rank must be Member/Officer
    // (InvalidInput); target must be a member (NotInGuild). Unknown guild -> NotFound.
    // Lock order characters (actor) -> character_leases (actor) -> guild rows; final fresh-clock fence check right
    // before COMMIT. Unknown actor character -> ForeignKey; NotOwner / LeaseExpired -> no rank change.
    virtual Result<Unit> SetGuildRank(GuildId guild, CharacterId member, GuildRank rank, const CharacterFence& f) = 0;
    virtual Result<Unit> TransferGuildLeader(GuildId guild, CharacterId newLeader, const CharacterFence& f) = 0;
    // Fenced kick by an online actor (f.characterId); the target is not fenced and may be offline. Authorized in the
    // SAME transaction after locking the guild row, by GuildKickRules.h GuildKickDecision on the durable ranks:
    // actor Leader or Officer; officers kick Members only; the leader kicks Officers/Members; never the leader, never
    // self (NotAuthorized); target not a member -> NotInGuild; unknown guild -> NotFound; unknown actor -> ForeignKey.
    // Deletes the target's guild_members row (the generation trigger makes any later re-join a new generation).
    // Durable op id like the other fenced writes; fresh-clock fence recheck right before COMMIT.
    virtual Result<Unit> KickGuildMember(GuildId guild, CharacterId target, const CharacterFence& f) = 0;

    // ---- fenced map transfer through a portal (one transaction, durable op like the other fenced writes) ----
    // Saves rec in full (inventory, equipment, gold, stats; data_version StaleSnapshot rule of the fenced save) with
    // map_id = targetMap and position (x, y), and RELEASES the lease in the same transaction: expires_db_ms = 0,
    // epoch + 1, owner cleared (node = boot = 0). The source fence is then stale (NotOwner) at once and the next
    // Acquire by any node takes over immediately with a higher epoch (no TTL wait).
    // Order (lock order characters -> character_leases): fence check (NotOwner / LeaseExpired / NotFound, as the
    // fenced save) -> op lookup (replay -> Ok + alreadyApplied, nothing written; other fingerprint -> OpConflict)
    // -> durable map check -> save -> op record -> final fresh-clock fence recheck -> lease release -> COMMIT.
    // The recheck must precede the release (the release clears the owner, so the fence no longer matches after it);
    // both run under the same held lease row lock, so no other writer can slip in between.
    // InvalidInput (nothing written): rec invalid, rec.id != f.characterId, invalid fence, targetMap outside
    // 1..65535 or equal to the durable map_id, x / y not finite or |x|, |y| >= kMaxTransferCoord.
    // Io: outcome unknown (see above); a retry with the same op after a commit gets NotOwner (lease released):
    // the exact receipt is the op ring (LookupAppliedOp of the SAME op id), never the row contents.
    virtual Result<Unit> TransferCharacterMap(const CharacterRecord& rec, const CharacterFence& f, uint32_t targetMap,
                                              float x, float y)
    {
        (void)rec; (void)f; (void)targetMap; (void)x; (void)y;
        return Error::Io;  // stores (test fakes) that do not implement it
    }

    // ---- read-only character directory (no locks, no lease/fence; autocommit read) ----
    // Case-insensitive exact name match, the same rule as CreateCharacter's NameTaken (ValidIdent 2..15; an invalid
    // name -> InvalidInput without touching the DB). Unknown name -> Ok with found=false. One indexed query.
    virtual Result<CharacterIdLookup> LookupCharacterIdByName(const std::string& name)
    {
        (void)name;
        return Error::Io;  // stores that do not implement the directory
    }
    // Names of the given ids (missing ids omitted; duplicates collapse; result in ascending id order).
    // More than kMaxCharacterNameLookup ids, or an id <= 0 (CharacterId is int64, so every id is <= INT64_MAX;
    // ids are positive) -> InvalidInput without touching the DB. Empty input -> Ok, empty. One indexed query.
    virtual Result<std::vector<CharacterNameEntry>> LookupCharacterNames(const std::vector<CharacterId>& ids)
    {
        (void)ids;
        return Error::Io;
    }

    // Read-only durable op receipt (no fence, no lock; one autocommit SELECT on the (character_id, op_id) primary
    // key prefix). characterId <= 0 or opId == 0 -> InvalidInput without touching the DB. Unknown op -> found=false.
    // Not found is only proof of "never applied" when ringSize < kAppliedOpsPerCharacter (else it may be evicted).
    virtual Result<AppliedOpLookup> LookupAppliedOp(CharacterId characterId, uint64_t opId)
    {
        (void)characterId; (void)opId;
        return Error::Io;  // stores without an op ring
    }

    // ---- map-transfer handoff tickets (schema v12; see the TransferTicketIssue block above) ----
    // IssueTransferTicket: in ONE transaction exactly TransferCharacterMap(rec, f, t.destination.map, t.x, t.y)
    // (fence, durable op, full save, release with epoch + 1) plus one transfer_tickets row: account, character,
    // source owner/epoch, op id + fingerprint, logical destination, the resulting characters.data_version,
    // SHA-256 ticket hash, DB-clock expiry (now + ttlMs), state issued. Op replay (alreadyApplied) writes nothing.
    // Errors as TransferCharacterMap; additionally InvalidInput for ttlMs outside 1..kMaxTransferTicketTtlMs, a zero
    // world / region, an all-zero transfer id or hash; OpConflict if the transfer id already exists (another op).
    // Io = unknown outcome: retry ONLY with the same op, transfer id and hash; after a commit the retry gets
    // NotOwner and the exact receipt is LookupTransferReceipt(transferId) (never the row contents).
    virtual Result<Unit> IssueTransferTicket(const CharacterRecord& rec, const CharacterFence& f, const TransferTicketIssue& t)
    {
        (void)rec; (void)f; (void)t;
        return Error::Io;
    }
    // Read-only exact receipt by transfer id (one autocommit SELECT, no locks). Unknown or purged -> found=false.
    virtual Result<TransferReceipt> LookupTransferReceipt(const TransferId& transferId)
    {
        (void)transferId;
        return Error::Io;
    }
    // Target claim: atomic ticket claim + EXCLUSIVE lease for `owner` (never the same-node Keep of
    // AcquireCharacterLease: any live lease, even owner's own, -> LeaseHeld). Lock order characters ->
    // character_leases -> transfer_tickets. Checks: hash known (else TicketInvalid), destination == the row's logical
    // destination (TicketInvalid), state (invalidated -> TicketInvalid; finalized or claimed by another attempt ->
    // TicketConsumed; claimed by THIS attempt -> the same result again with alreadyClaimed while that lease is still
    // the claim's live lease, else TicketConsumed), DB now < expiry (TicketExpired), characters.map_id == destination.map
    // and data_version == the issued result version (TicketInvalid), registration (Unregistered when enforced).
    // Success: state claimed with the attempt, lease epoch + 1 (or 1 if no row) for owner with leaseTtlMs.
    // InvalidInput: invalid owner / ttl, zero destination fields. Io: unknown outcome, retry with the same attempt.
    virtual Result<TransferClaimResult> ClaimTransferTicket(const TransferClaim& c, const store::NodeIdentity& owner,
                                                            uint32_t leaseTtlMs)
    {
        (void)c; (void)owner; (void)leaseTtlMs;
        return Error::Io;
    }
    // Run by the target before AOI / gameplay entry: fence check first (NotOwner / LeaseExpired), then the row must
    // be claimed by `clientAttempt` under exactly this fence (owner + epoch); it becomes finalized. Already finalized
    // by the same attempt + fence -> Ok (idempotent). Unknown transfer, invalidated, or claimed under another fence
    // -> TicketInvalid; claimed by another attempt -> TicketConsumed. f.characterId must be the ticket's character.
    // An unfinalized claim older than kTransferFinalizeWindowMs can be overridden by a normal login (Acquire).
    virtual Result<Unit> FinalizeTransferClaim(const TransferId& transferId, const TransferAttempt& clientAttempt,
                                               const CharacterFence& f)
    {
        (void)transferId; (void)clientAttempt; (void)f;
        return Error::Io;
    }
    // Deletes at most `limit` (1..kMaxTransferPurgeBatch, else InvalidInput) rows with
    // expires_db_ms + kTransferTicketRetentionMs <= DB now, oldest expiry first (index on expires_db_ms). Returns the
    // number deleted. A purged id is never re-created: a late retry of the issuing op is refused by the fence.
    virtual Result<size_t> PurgeTransferTickets(size_t limit)
    {
        (void)limit;
        return Error::Io;
    }

    // Durable op of the next fenced write (see the header comment). false: this store does not support ops (the op
    // is then NOT armed and the caller must not retry an Io).
    virtual bool ArmNextOp(const CharacterOp& op) { (void)op; return false; }
    // Outcome of the most recent fenced write (reset by every fenced write; default when it carried no op or failed).
    virtual OpApplied LastOpApplied() const { return {}; }

    // ---- GM extension (gm_accounts + gm_extension, extension version kGmExtensionVersion) ----
    // NOT part of the core schema and never created by Open / migrations: only ProvisionGmExtension (tools/gmctl,
    // run offline) creates it. The server only calls LoadGmLevel. Fail-closed: extension absent, other version, no
    // row, or a stored level out of range -> 0 (not a GM); a read error -> Io (callers treat it as 0).
    // Keyed by the permanent accounts.id returned by VerifyLogin only (never a session id / name / client input).
    // ProvisionGmExtension: one transaction; already provisioned at this version -> Ok (no change); partial or
    // another version -> InvalidInput. SetGmLevel: level 1..kMaxGmLevel upserts, 0 deletes (revoke); extension
    // absent -> NotFound; unknown account -> ForeignKey; level out of range -> InvalidInput.
    virtual Result<int> LoadGmLevel(AccountId account) { (void)account; return 0; }
    virtual Result<Unit> ProvisionGmExtension() { return Error::Io; }
    virtual Result<Unit> SetGmLevel(AccountId account, int level) { (void)account; (void)level; return Error::Io; }
};
constexpr int kGmExtensionVersion = 1;
constexpr int kMaxGmLevel = 2;

} // namespace mmo::persist
