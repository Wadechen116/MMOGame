#pragma once
// Owner-side PostgreSQL OFFLINE canonical15 identity session (2026-12-22).
// Contract: build-reports/resume-followup-20261222/offline-api-review.md (authoritative) and the
// pg-identity-tool lane request. OpenCappedPg (Exact identity) is NOT changed; this is the only restricted entry
// point that may give an existing canonical schema-15 database its db_instance_id.
//
// Decision (laneB Finding 1): official PG migration 15 does NOT create mmo_db_identity, so populated production
// canonical-15 databases normally have NO identity table. This session therefore accepts BOTH shapes:
//   (A) exact official migration-15 catalog without mmo_db_identity, and
//   (B) exactly (A) + the canonical identity table kCanonicalIdentityDefinition15 (empty, or holding the same id).
// For (A) the table is created by CommitIdentity INSIDE the single write transaction (same backend, same deploy EX
// keys + serializer, after the verified backup), the resulting catalog is compared with reference (B) before the
// INSERT and again before COMMIT. Any other catalog (including a tampered identity table) refuses with 50. This
// is the ONLY DDL the session ever sends to the target; no migration or version change.
//
// Both references are generated from the official migrations (ApplyPgSchemaUpTo 15) in a caller-owned, private,
// EMPTY reference database whose name starts with "mmo_identity_reference_" on the same cluster; never copied from
// the target.
//
// Protections (all on ONE backend, never reconnected/Reset; loss closes the backend and poisons the session):
//   session-level pg_try_advisory_lock on PgDeployLockKey("legacy") and PgDeployLockKey(trustedId), sorted, then the
//   schema serializer kSchemaSerializerKey; all three re-verified via pg_locks before every step and before COMMIT.
//
// Outcomes: Committed=0, Already=10 (same id, fully validated, no backup), Refused=50 (nothing written),
// Unknown=51 (COMMIT sent, acknowledgement lost: reconcile by reopening a session and probing; NEVER retry with a
// new id), Io=52 (nothing committed). Proceed=1 is internal: probe passed and a backup is required.
//
// Backup custody (Windows): the session creates the artifact CREATE_NEW with FILE_SHARE_READ only (no write /
// delete / rename sharing) and FILE_FLAG_WRITE_THROUGH and keeps that handle until the session is destroyed. Seal()
// flushes the file and its parent directory, then hashes it back THROUGH THE HELD HANDLE. Before the restore
// verification, before mutation and before COMMIT the session re-checks: flush, same volume serial + file index,
// one link, same length, same SHA-256, and that the path still resolves to the same file. POSIX fails closed (Io).
// The caller streams a CUSTOM-format dump (pg_dump -Fc --snapshot=<token>.Snapshot() stdout) via Append() and Seals.
//
// H1 (artifact-to-restore provenance, 2026-12-23): the ONLY evidence-minting path is RestoreAndVerify. The session
// itself creates a fresh private scratch database (random session-derived mmo_identity_restore_* name, TEMPLATE
// template0, CONNECT revoked from PUBLIC, verified empty, OID recorded), launches the caller-named installed
// pg_restore.exe (absolute path, no shell, scrubbed PG* environment, inherited handles restricted to its stdio pipes)
// and feeds it the artifact bytes READ THROUGH THE HELD CUSTODY HANDLE over stdin while hashing them; the streamed
// SHA-256/length must equal the sealed values. Only after pg_restore exits 0, the scratch OID is unchanged, no other
// backend is connected to it, the restored catalog equals the source canonical shape and the per-table row digests /
// sequence states equal the exported snapshot does it mint VerifiedBackup. The scratch database is then dropped.
// The old caller-restore comparison is DiagnoseCallerRestore: diagnostic only, it never mints evidence and never
// changes the session state.
//
// Parent-directory custody (Windows): CreateArtifact applies a trusted-directory policy to the artifact's parent:
// drive-absolute path on a fixed local volume, no '..', no reparse point (junction / symlink / mount point) in ANY
// component, the normalized final path of the opened parent equals the requested parent, the parent's owner is the
// current user, BUILTIN\Administrators or SYSTEM and its DACL grants no write/add/delete right to a broad principal
// (Everyone, Authenticated Users, Users, Interactive, Anonymous, Guests). The parent handle is opened WITHOUT
// FILE_SHARE_DELETE (the directory cannot be renamed or removed) and RETAINED until the session is destroyed (also
// after Seal). The file's final path must equal parent-final-path + name at creation and at every Recheck, and the
// parent's final path must be unchanged (detects an ancestor rename).
#include "PgCappedOpen.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace mmo::persist::offline_identity {

enum class Outcome : int { Committed = 0, Proceed = 1, Already = 10, Refused = 50, Unknown = 51, Io = 52 };
const char* ToString(Outcome o);

// The canonical identity table body (matches every existing PG fixture/test shape).
inline constexpr const char* kCanonicalIdentityDefinition15 =
    "(k INTEGER PRIMARY KEY CHECK (k = 1), db_instance_id TEXT NOT NULL, created_by TEXT NOT NULL)";
inline constexpr const char* kIdentityCreatedBy = "mmo_pg_offline_identity";
inline constexpr const char* kReferenceDbPrefix = "mmo_identity_reference_";
inline constexpr const char* kRestoreDbPrefix = "mmo_identity_restore_";

class OfflineCanonical15IdentitySession;

// Opaque, session-bound evidence. Only the session constructs these.
class ExportToken {
public:
    const std::string& Snapshot() const { return snapshot_; }  // for pg_dump --snapshot
    ExportToken(const ExportToken&) = delete;
    ExportToken& operator=(const ExportToken&) = delete;
private:
    friend class OfflineCanonical15IdentitySession;
    ExportToken(const OfflineCanonical15IdentitySession* o, std::string tag, uint64_t gen, std::string snap)
        : owner_(o), tag_(std::move(tag)), gen_(gen), snapshot_(std::move(snap)) {}
    const OfflineCanonical15IdentitySession* owner_;
    std::string tag_;
    uint64_t gen_;
    std::string snapshot_;
};

// Minted ONLY by RestoreAndVerify (the session's own restore from the held artifact).
class VerifiedBackup {
public:
    const std::string& Sha256Hex() const { return sha_; }
    uint64_t Length() const { return len_; }
    VerifiedBackup(const VerifiedBackup&) = delete;
    VerifiedBackup& operator=(const VerifiedBackup&) = delete;
private:
    friend class OfflineCanonical15IdentitySession;
    VerifiedBackup(const OfflineCanonical15IdentitySession* o, std::string tag, uint64_t gen, std::string sha, uint64_t len)
        : owner_(o), tag_(std::move(tag)), gen_(gen), sha_(std::move(sha)), len_(len) {}
    const OfflineCanonical15IdentitySession* owner_;
    std::string tag_;
    uint64_t gen_;
    std::string sha_;
    uint64_t len_;
};

// Custody of the create-new backup artifact. Owned by the session (lifetime == session).
class BackupArtifact {
public:
    ~BackupArtifact();
    BackupArtifact(const BackupArtifact&) = delete;
    BackupArtifact& operator=(const BackupArtifact&) = delete;
    bool Append(const void* data, std::size_t n);  // refused after Seal()
    bool Seal(std::string& error);                 // flush file + parent dir, hash back through the held handle
    bool Sealed() const { return sealed_; }
    const std::string& Sha256Hex() const { return sha_; }
    uint64_t Length() const { return len_; }
    // Re-verify custody: flush, identity, links, length, digest, path -> same file.
    bool Recheck(std::string& error);
private:
    friend class OfflineCanonical15IdentitySession;
    BackupArtifact() = default;
    static std::unique_ptr<BackupArtifact> CreateNew(const std::string& absPath, std::string& error);
    // Read the whole file through the held handle, hash it, and (if sink != nullptr) write every byte to sink.
    bool Hash(std::string& hex, uint64_t& len, std::string& error, void* sink = nullptr);
    void* h_ = nullptr;    // HANDLE of the artifact (no write/delete sharing)
    void* dir_ = nullptr;  // HANDLE of the parent directory (no delete sharing), retained for the session lifetime
    std::wstring path_;
    std::wstring parent_;
    std::wstring finalParent_;  // normalized final path of the parent at creation
    std::wstring finalPath_;    // normalized final path of the file at creation
    unsigned long volume_ = 0;
    uint64_t index_ = 0;
    bool sealed_ = false;
    bool failed_ = false;
    std::string sha_;
    uint64_t len_ = 0;
};

class OfflineCanonical15IdentitySession {
public:
    // targetSpec / referenceSpec: strict ParsePgTarget specs (host, port, dbname, user?, schema). The target spec must
    // not carry identity= (the trusted id is the separate argument). referenceSpec: same host/port/schema, a private
    // EMPTY database named mmo_identity_reference_*. Returns nullptr with `outcome` Refused (lock held by another
    // holder, invalid config, reference rejected) or Io.
    static std::unique_ptr<OfflineCanonical15IdentitySession> Open(const std::string& targetSpec,
                                                                   const std::string& trustedId,
                                                                   const std::string& referenceSpec, Outcome& outcome,
                                                                   std::string& detail);
    ~OfflineCanonical15IdentitySession();
    OfflineCanonical15IdentitySession(const OfflineCanonical15IdentitySession&) = delete;
    OfflineCanonical15IdentitySession& operator=(const OfflineCanonical15IdentitySession&) = delete;

    // Proceed -> `token` set; the exported REPEATABLE READ READ ONLY snapshot stays open until CommitIdentity / dtor.
    // Already -> fully validated same id, transaction ended, no backup needed. Refused / Io -> nothing written.
    Outcome ProbeAndExport(std::unique_ptr<ExportToken>& token, std::string& detail);
    // Create-new custody artifact (absolute path; must not exist). nullptr on failure. One per session.
    BackupArtifact* CreateArtifact(const ExportToken& token, const std::string& absPath, std::string& detail);
    // THE evidence path. pgRestoreExe: absolute path of the installed pg_restore.exe. The session restores the sealed
    // artifact (bytes read through the held handle, fed on stdin) into a fresh session-created scratch database and
    // compares it with the exported snapshot. Proceed -> `out` set. Refused: the artifact does not restore to exactly
    // the source (bad bytes, pg_restore failure, catalog/data mismatch, custody change). Io: infrastructure failure.
    Outcome RestoreAndVerify(const ExportToken& token, const std::string& pgRestoreExe, std::unique_ptr<VerifiedBackup>& out,
                             std::string& detail, unsigned long timeoutMs = 30u * 60u * 1000u);
    // DIAGNOSTIC ONLY (was VerifyBackup): compares a caller-restored mmo_identity_restore_* database with the snapshot.
    // Proceed means "matches". It never mints evidence and never changes the session state; it is NOT write
    // authorization.
    Outcome DiagnoseCallerRestore(const ExportToken& token, const std::string& restoreSpec, std::string& detail);
    // Accepts only evidence minted by RestoreAndVerify of this session, once. 0 / 50 / 51 / 52.
    Outcome CommitIdentity(const VerifiedBackup& evidence, std::string& detail);

    int BackendPid() const { return pid_; }
    bool Poisoned() const { return poisoned_; }
    bool TableWasAbsent() const { return tableAbsent_; }

private:
    enum class State { Opened, Exported, Verified, Done, Failed };
    OfflineCanonical15IdentitySession() = default;
    bool Check(std::string& why);            // backend, pid, binding, three advisory locks
    void Lose();                             // close the backend (releases every lock), poison
    bool Owns(const std::string& tag, uint64_t gen, const void* owner) const;
    bool Fingerprint(pg::Conn& c, std::vector<std::string>& rows, std::string& why);
    // Restored database `rc` (idle) vs source shape + exported fingerprint. Proceed / Refused / Io.
    Outcome CompareRestored(pg::Conn& rc, std::string& detail);

    std::unique_ptr<pg::Conn> c_;
    PgTarget target_;
    PgBinding binding_;
    std::string trustedId_;
    int64_t keys_[2] = {0, 0};
    int pid_ = 0;
    bool poisoned_ = false;
    std::string tag_;  // 128-bit random hex
    uint64_t gen_ = 0;
    State state_ = State::Opened;
    bool tableAbsent_ = false;
    std::vector<std::string> refA_;  // official 15 without identity table
    std::vector<std::string> refB_;  // official 15 + canonical identity table
    std::vector<std::string> fingerprint_;
    std::unique_ptr<BackupArtifact> artifact_;
    bool evidenceUsed_ = false;
};

namespace testing {
// TEST SEAM: the sorted catalog inventory of `schema` inside the caller's transaction.
bool ReadCatalogInTx(pg::Conn& c, const std::string& schema, std::vector<std::string>& rows, std::string& error);
#ifdef MMO_PGID_TEST_HOOKS
// TEST-ONLY (compiled only into mmo_pg_offline_identity_testhooks): make the next CommitIdentity lose the COMMIT
// acknowledgement. AfterCommit: COMMIT is sent and executed by the server, the reply is discarded and the backend is
// dropped. BeforeCommit: the backend is dropped instead of sending COMMIT (the request is lost in transit). Both are
// one-shot and classify as Unknown(51).
enum class AckLoss { None, AfterCommit, BeforeCommit };
void SetCommitAckLoss(AckLoss mode);
// TEST-ONLY: the next RestoreAndVerify feeds pg_restore the bytes of `path` instead of the held artifact (models an
// implementation that restores "by path" after a swap). Empty = off. One-shot.
void SetRestoreStreamSubstitute(const std::string& path);
#endif
}  // namespace testing

}  // namespace mmo::persist::offline_identity
