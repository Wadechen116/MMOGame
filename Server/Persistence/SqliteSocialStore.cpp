// SQLite primitives of the durable SocialStore. uint64 values are bit-cast into INTEGER (detail::S / detail::U).
#include "SqliteSocialStore.h"
#include "WorldStoreCommon.h"
#include "WorldStore.h"

#include "sqlite3.h"

#include <string>

namespace mmo::store {

namespace {
using namespace detail;
using namespace social;

constexpr const char* kDbNowMs = "SELECT CAST(unixepoch('subsec') * 1000 AS INTEGER)";

class Q {
public:
    Q(sqlite3* db, const char* sql) { if (sqlite3_prepare_v2(db, sql, -1, &s_, nullptr) != SQLITE_OK) s_ = nullptr; }
    ~Q() { sqlite3_finalize(s_); }
    Q(const Q&) = delete;
    Q& operator=(const Q&) = delete;
    bool ok() const { return s_ != nullptr; }
    Q& B(int i, int64_t v) { if (s_) sqlite3_bind_int64(s_, i, v); return *this; }
    Q& U64(int i, uint64_t v) { return B(i, S(v)); }
    Q& Blob(int i, const std::string& v)
    {
        if (s_) sqlite3_bind_blob(s_, i, v.data(), int(v.size()), SQLITE_TRANSIENT);
        return *this;
    }
    int Step() { return s_ ? sqlite3_step(s_) : SQLITE_ERROR; }
    int64_t I(int c) const { return sqlite3_column_int64(s_, c); }
    std::string Bytes(int c) const
    {
        auto* p = static_cast<const char*>(sqlite3_column_blob(s_, c));
        return p ? std::string(p, size_t(sqlite3_column_bytes(s_, c))) : std::string();
    }
    bool Done() { return Step() == SQLITE_DONE; }
private:
    sqlite3_stmt* s_ = nullptr;
};

constexpr const char* kOutboxCols =
    "SELECT o.message_id, o.seq, o.bytes, o.expires_db_ms, o.member_generation, m.server_hi, o.guild_id, o.state,"
    " m.sender_id, m.target_id, m.client_hi, m.client_lo, m.scope, m.body"
    " FROM social_outbox o JOIN social_messages m ON m.id = o.message_id ";

OutboxRow ReadOutbox(const Q& q)
{
    OutboxRow r;
    r.exists = true;
    r.messageId = q.I(0); r.seq = q.I(1); r.bytes = q.I(2); r.expiresMs = q.I(3); r.memberGen = q.I(4);
    r.serverHi = U(q.I(5)); r.guild = U(q.I(6)); r.state = EntryState(int(q.I(7)));
    r.sender = U(q.I(8)); r.target = U(q.I(9)); r.client = {U(q.I(10)), U(q.I(11))}; r.scope = int(q.I(12));
    r.text = q.Bytes(13);
    return r;
}

bool ReadRows(Q& q, std::vector<OutboxRow>& out)
{
    int rc;
    while ((rc = q.Step()) == SQLITE_ROW) out.push_back(ReadOutbox(q));
    return rc == SQLITE_DONE;
}

class SqliteSocialTx final : public SocialTx {
public:
    explicit SqliteSocialTx(sqlite3* db) : db_(db) {}
    ~SqliteSocialTx() override { Rollback(); }
    bool OwnershipLost() const override { return persist::detail::CapOwnershipLost(db_); }  // v15 phase 3 C3c (sticky)

    bool Begin() override
    {
        active_ = sqlite3_get_autocommit(db_) && sqlite3_exec(db_, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK;
        // v15 phase 3 cap guard: refuse (sticky persist::Database::OwnershipLost()) when version/identity changed.
        if (active_ && !persist::detail::CapGuardCheck(db_)) Rollback();
        return active_;
    }
    bool Commit() override
    {
        if (!active_) return false;
        if (sqlite3_exec(db_, "COMMIT", nullptr, nullptr, nullptr) != SQLITE_OK) { Rollback(); return false; }
        active_ = false;
        return true;
    }
    void Rollback() override
    {
        if (active_ && !sqlite3_get_autocommit(db_)) sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
        active_ = false;
    }
    bool Now(int64_t& ms) override
    {
        Q q(db_, kDbNowMs);
        if (q.Step() != SQLITE_ROW) return false;
        ms = q.I(0);
        return true;
    }
    bool ReadNode(uint64_t node, NodeSnapshot& out) override
    {
        out = NodeSnapshot{};
        Q n(db_, "SELECT active_boot, role, registration_epoch FROM registry_nodes WHERE node_id=?1");
        n.U64(1, node);
        int rc = n.Step();
        if (rc == SQLITE_ROW) {
            out.exists = true;
            out.activeBoot = U(n.I(0)); out.role = n.I(1); out.registrationEpoch = n.I(2);
        } else if (rc != SQLITE_DONE) {
            return false;
        }
        Q p(db_, "SELECT enabled, authorized_role FROM registry_node_policy WHERE node_id=?1");
        p.U64(1, node);
        rc = p.Step();
        if (rc == SQLITE_ROW) {
            out.policy = true;
            out.enabled = p.I(0) != 0; out.authorizedRole = p.I(1);
        } else if (rc != SQLITE_DONE) {
            return false;
        }
        return true;
    }
    int LockCharacter(uint64_t id) override
    {
        Q q(db_, "SELECT 1 FROM characters WHERE id=?1");
        q.U64(1, id);
        const int rc = q.Step();
        return rc == SQLITE_ROW ? 1 : rc == SQLITE_DONE ? 0 : -1;
    }
    bool LockLease(uint64_t character, persist::lease::Row& out) override
    {
        out = persist::lease::Row{};
        Q q(db_, "SELECT owner_node, owner_boot, epoch, expires_db_ms FROM character_leases WHERE character_id=?1");
        q.U64(1, character);
        const int rc = q.Step();
        if (rc == SQLITE_ROW) {
            out.exists = true;
            out.node = U(q.I(0)); out.boot = U(q.I(1)); out.epoch = U(q.I(2)); out.expiresDbMs = q.I(3);
        }
        return rc == SQLITE_ROW || rc == SQLITE_DONE;
    }
    int LockGuild(uint64_t guild) override
    {
        Q q(db_, "SELECT 1 FROM guilds WHERE id=?1");
        q.U64(1, guild);
        const int rc = q.Step();
        return rc == SQLITE_ROW ? 1 : rc == SQLITE_DONE ? 0 : -1;
    }
    bool GuildMembers(uint64_t guild, size_t maxRows, std::vector<std::pair<uint64_t, int64_t>>& out) override
    {
        out.clear();
        Q q(db_, "SELECT character_id, generation FROM guild_members WHERE guild_id=?1 ORDER BY character_id LIMIT ?2");
        q.U64(1, guild).B(2, int64_t(maxRows));
        int rc;
        while ((rc = q.Step()) == SQLITE_ROW) out.push_back({U(q.I(0)), q.I(1)});
        return rc == SQLITE_DONE;
    }
    int MemberGeneration(uint64_t guild, uint64_t character, bool, int64_t& gen) override
    {
        Q q(db_, "SELECT generation FROM guild_members WHERE guild_id=?1 AND character_id=?2");
        q.U64(1, guild).U64(2, character);
        const int rc = q.Step();
        if (rc == SQLITE_ROW) { gen = q.I(0); return 1; }
        return rc == SQLITE_DONE ? 0 : -1;
    }
    bool FindMessage(uint64_t world, uint64_t sender, const ChatId& client, MessageRow& out) override
    {
        out = MessageRow{};
        Q q(db_, "SELECT id, server_hi, fingerprint, recipient_count, dedup_until_db_ms FROM social_messages"
                 " WHERE world_id=?1 AND sender_id=?2 AND client_hi=?3 AND client_lo=?4");
        q.U64(1, world).U64(2, sender).U64(3, client.hi).U64(4, client.lo);
        const int rc = q.Step();
        if (rc == SQLITE_ROW) {
            out.exists = true;
            out.id = q.I(0); out.serverHi = U(q.I(1)); out.fingerprint = q.Bytes(2);
            out.recipientCount = uint32_t(q.I(3)); out.dedupUntilMs = q.I(4);
        }
        return rc == SQLITE_ROW || rc == SQLITE_DONE;
    }
    bool LockSenderLimit(uint64_t world, uint64_t sender, int64_t windowStart, int64_t& publishes, int64_t& bytes) override
    {
        Q d(db_, "DELETE FROM social_sender_limits WHERE world_id=?1 AND sender_id=?2 AND window_start_ms<>?3");
        d.U64(1, world).U64(2, sender).B(3, windowStart);
        if (!d.Done()) return false;
        Q i(db_, "INSERT INTO social_sender_limits(world_id, sender_id, window_start_ms) VALUES(?1,?2,?3) ON CONFLICT DO NOTHING");
        i.U64(1, world).U64(2, sender).B(3, windowStart);
        if (!i.Done()) return false;
        Q q(db_, "SELECT publishes, bytes FROM social_sender_limits WHERE world_id=?1 AND sender_id=?2 AND window_start_ms=?3");
        q.U64(1, world).U64(2, sender).B(3, windowStart);
        if (q.Step() != SQLITE_ROW) return false;
        publishes = q.I(0); bytes = q.I(1);
        return true;
    }
    bool SetSenderLimit(uint64_t world, uint64_t sender, int64_t windowStart, int64_t publishes, int64_t bytes) override
    {
        Q q(db_, "UPDATE social_sender_limits SET publishes=?4, bytes=?5 WHERE world_id=?1 AND sender_id=?2 AND window_start_ms=?3");
        q.U64(1, world).U64(2, sender).B(3, windowStart).B(4, publishes).B(5, bytes);
        return q.Done() && sqlite3_changes(db_) == 1;
    }
    int LockMailbox(uint64_t world, uint64_t recipient, bool create, MailboxRow& out) override
    {
        out = MailboxRow{};
        if (create) {
            Q i(db_, "INSERT INTO social_mailboxes(world_id, recipient_id) VALUES(?1,?2) ON CONFLICT DO NOTHING");
            i.U64(1, world).U64(2, recipient);
            if (!i.Done()) return -1;
        }
        Q q(db_, "SELECT last_seq, pending_count, pending_bytes, reclaimed_count FROM social_mailboxes"
                 " WHERE world_id=?1 AND recipient_id=?2");
        q.U64(1, world).U64(2, recipient);
        const int rc = q.Step();
        if (rc == SQLITE_ROW) {
            out.lastSeq = q.I(0); out.pendingCount = q.I(1); out.pendingBytes = q.I(2); out.reclaimed = q.I(3);
            return 1;
        }
        return rc == SQLITE_DONE ? 0 : -1;
    }
    bool SetMailbox(uint64_t world, uint64_t recipient, const MailboxRow& m) override
    {
        Q q(db_, "UPDATE social_mailboxes SET last_seq=?3, pending_count=?4, pending_bytes=?5, reclaimed_count=?6"
                 " WHERE world_id=?1 AND recipient_id=?2");
        q.U64(1, world).U64(2, recipient).B(3, m.lastSeq).B(4, m.pendingCount).B(5, m.pendingBytes).B(6, m.reclaimed);
        return q.Done() && sqlite3_changes(db_) == 1;
    }
    int InsertMessage(const NewMessage& m, int64_t& id) override
    {
        Q q(db_, "INSERT INTO social_messages(world_id, sender_id, client_hi, client_lo, server_hi, scope, target_id, body,"
                 " fingerprint, recipient_count, created_db_ms, expires_db_ms, dedup_until_db_ms)"
                 " VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13) ON CONFLICT DO NOTHING");
        q.U64(1, m.world).U64(2, m.sender).U64(3, m.client.hi).U64(4, m.client.lo).U64(5, m.serverHi).B(6, m.scope)
            .U64(7, m.target).Blob(8, m.text).Blob(9, m.fingerprint).B(10, m.recipientCount).B(11, m.createdMs)
            .B(12, m.expiresMs).B(13, m.dedupUntilMs);
        if (!q.Done()) return -1;
        if (sqlite3_changes(db_) != 1) return 0;
        id = sqlite3_last_insert_rowid(db_);
        return 1;
    }
    bool InsertOutbox(const NewOutbox& o) override
    {
        Q q(db_, "INSERT INTO social_outbox(world_id, recipient_id, message_id, seq, state, guild_id, member_generation,"
                 " bytes, expires_db_ms) VALUES(?1,?2,?3,?4,0,?5,?6,?7,?8)");
        q.U64(1, o.world).U64(2, o.recipient).B(3, o.messageId).B(4, o.seq).U64(5, o.guild).B(6, o.memberGen)
            .B(7, o.bytes).B(8, o.expiresMs);
        return q.Done();
    }
    bool PendingBatch(uint64_t world, uint64_t recipient, size_t limit, std::vector<OutboxRow>& out) override
    {
        out.clear();
        Q q(db_, (std::string(kOutboxCols) +
                  "WHERE o.world_id=?1 AND o.recipient_id=?2 AND o.state=0 ORDER BY o.seq LIMIT ?3").c_str());
        q.U64(1, world).U64(2, recipient).B(3, int64_t(limit));
        return ReadRows(q, out);
    }
    bool FindOutbox(uint64_t world, uint64_t recipient, int64_t messageId, OutboxRow& out) override
    {
        out = OutboxRow{};
        Q q(db_, (std::string(kOutboxCols) + "WHERE o.world_id=?1 AND o.recipient_id=?2 AND o.message_id=?3").c_str());
        q.U64(1, world).U64(2, recipient).B(3, messageId);
        const int rc = q.Step();
        if (rc == SQLITE_ROW) out = ReadOutbox(q);
        return rc == SQLITE_ROW || rc == SQLITE_DONE;
    }
    bool SetOutboxState(uint64_t world, uint64_t recipient, int64_t messageId, EntryState state) override
    {
        Q q(db_, "UPDATE social_outbox SET state=?4 WHERE world_id=?1 AND recipient_id=?2 AND message_id=?3 AND state=0");
        q.U64(1, world).U64(2, recipient).B(3, messageId).B(4, int64_t(state));
        return q.Done() && sqlite3_changes(db_) == 1;
    }
    int FindInbox(uint64_t world, uint64_t recipient, const ChatId& server, std::string& fingerprint) override
    {
        Q q(db_, "SELECT fingerprint FROM social_inbox WHERE world_id=?1 AND recipient_id=?2 AND server_hi=?3 AND server_lo=?4");
        q.U64(1, world).U64(2, recipient).U64(3, server.hi).U64(4, server.lo);
        const int rc = q.Step();
        if (rc == SQLITE_ROW) { fingerprint = q.Bytes(0); return 1; }
        return rc == SQLITE_DONE ? 0 : -1;
    }
    bool InsertInbox(uint64_t world, uint64_t recipient, const ChatId& server, int64_t seq, const std::string& fp,
                     int64_t nowMs) override
    {
        Q q(db_, "INSERT INTO social_inbox(world_id, recipient_id, server_hi, server_lo, seq, fingerprint, accepted_db_ms)"
                 " VALUES(?1,?2,?3,?4,?5,?6,?7)");
        q.U64(1, world).U64(2, recipient).U64(3, server.hi).U64(4, server.lo).B(5, seq).Blob(6, fp).B(7, nowMs);
        return q.Done();
    }
    bool ExpiredMailboxes(int64_t nowMs, size_t limit, std::vector<std::pair<uint64_t, uint64_t>>& out) override
    {
        out.clear();
        // Bounded index walk (idx_social_outbox_expiry), same shape as PgSocialStore.
        Q q(db_, "SELECT DISTINCT world_id, recipient_id FROM (SELECT world_id, recipient_id FROM social_outbox"
                 " WHERE state=0 AND expires_db_ms<=?1 ORDER BY state, expires_db_ms LIMIT ?2)"
                 " ORDER BY world_id, recipient_id");
        q.B(1, nowMs).B(2, int64_t(limit));
        int rc;
        while ((rc = q.Step()) == SQLITE_ROW) out.push_back({U(q.I(0)), U(q.I(1))});
        return rc == SQLITE_DONE;
    }
    bool ExpiredIn(uint64_t world, uint64_t recipient, int64_t nowMs, size_t limit, std::vector<OutboxRow>& out) override
    {
        out.clear();
        Q q(db_, (std::string(kOutboxCols) + "WHERE o.world_id=?1 AND o.recipient_id=?2 AND o.state=0 AND o.expires_db_ms<=?3"
                                             " ORDER BY o.seq LIMIT ?4").c_str());
        q.U64(1, world).U64(2, recipient).B(3, nowMs).B(4, int64_t(limit));
        return ReadRows(q, out);
    }
    bool SenderFloor(uint64_t world, uint64_t sender, FloorLock lock, ChatId& floor) override
    {
        floor = ChatId{};
        if (lock != FloorLock::None) {  // BEGIN IMMEDIATE already serializes writers: no row lock needed
            Q i(db_, "INSERT INTO social_sender_dedup_floor(world_id, sender_id) VALUES(?1,?2) ON CONFLICT DO NOTHING");
            i.U64(1, world).U64(2, sender);
            if (!i.Done()) return false;
        }
        Q q(db_, "SELECT floor_hi, floor_lo FROM social_sender_dedup_floor WHERE world_id=?1 AND sender_id=?2");
        q.U64(1, world).U64(2, sender);
        const int rc = q.Step();
        if (rc == SQLITE_ROW) floor = {U(q.I(0)), U(q.I(1))};
        return rc == SQLITE_ROW || (rc == SQLITE_DONE && lock == FloorLock::None);
    }
    bool SetSenderFloor(uint64_t world, uint64_t sender, const ChatId& floor) override
    {
        Q q(db_, "UPDATE social_sender_dedup_floor SET floor_hi=?3, floor_lo=?4 WHERE world_id=?1 AND sender_id=?2");
        q.U64(1, world).U64(2, sender).U64(3, floor.hi).U64(4, floor.lo);
        return q.Done() && sqlite3_changes(db_) == 1;
    }
    bool PurgeCandidates(int64_t nowMs, size_t limit, std::vector<Tombstone>& out) override
    {
        out.clear();
        // Bounded index walk (idx_social_messages_dedup), same shape as PgSocialStore.
        Q q(db_, "SELECT m.id, m.world_id, m.sender_id, m.client_hi, m.client_lo FROM (SELECT id, world_id, sender_id,"
                 " client_hi, client_lo, dedup_until_db_ms FROM social_messages WHERE dedup_until_db_ms < ?1"
                 " ORDER BY dedup_until_db_ms, id LIMIT ?3) m WHERE NOT EXISTS"
                 " (SELECT 1 FROM social_outbox o WHERE o.message_id = m.id AND o.state = 0)"
                 " ORDER BY m.dedup_until_db_ms, m.id LIMIT ?2");
        q.B(1, nowMs).B(2, int64_t(limit)).B(3, int64_t(limit) * kPurgeScanFactor);
        int rc;
        while ((rc = q.Step()) == SQLITE_ROW) {
            Tombstone t;
            t.id = q.I(0); t.world = U(q.I(1)); t.sender = U(q.I(2)); t.client = {U(q.I(3)), U(q.I(4))};
            out.push_back(t);
        }
        return rc == SQLITE_DONE;
    }
    int PurgeTombstone(int64_t id, int64_t nowMs) override
    {
        {
            Q c(db_, "SELECT 1 FROM social_messages m WHERE m.id=?1 AND m.dedup_until_db_ms < ?2 AND NOT EXISTS"
                     " (SELECT 1 FROM social_outbox o WHERE o.message_id = m.id AND o.state = 0)");
            c.B(1, id).B(2, nowMs);
            const int rc = c.Step();
            if (rc == SQLITE_DONE) return 0;
            if (rc != SQLITE_ROW) return -1;
        }
        // Savepoint: a final DELETE that removes nothing skips this candidate (0) without keeping partial deletes.
        if (sqlite3_exec(db_, "SAVEPOINT purge_one", nullptr, nullptr, nullptr) != SQLITE_OK) return -1;
        auto undo = [this] {
            return sqlite3_exec(db_, "ROLLBACK TO purge_one; RELEASE purge_one", nullptr, nullptr, nullptr) == SQLITE_OK ? 0 : -1;
        };
        // Inbox rows of this message's entries (PK lookups via the outbox rows), then the outbox rows, then the message.
        Q i(db_, "DELETE FROM social_inbox WHERE (world_id, recipient_id, server_hi, server_lo) IN"
                 " (SELECT o.world_id, o.recipient_id, m.server_hi, m.id FROM social_outbox o"
                 "  JOIN social_messages m ON m.id = o.message_id WHERE o.message_id=?1)");
        i.B(1, id);
        if (!i.Done()) return -1;
        Q o(db_, "DELETE FROM social_outbox WHERE message_id=?1 AND state<>0");
        o.B(1, id);
        if (!o.Done()) return -1;
        Q m(db_, "DELETE FROM social_messages WHERE id=?1 AND NOT EXISTS"
                 " (SELECT 1 FROM social_outbox o WHERE o.message_id=?1)");
        m.B(1, id);
        if (!m.Done()) return -1;
        if (sqlite3_changes(db_) != 1) return undo();
        return sqlite3_exec(db_, "RELEASE purge_one", nullptr, nullptr, nullptr) == SQLITE_OK ? 1 : -1;
    }

private:
    sqlite3* db_;
    bool active_ = false;
};

} // namespace

SqliteSocialStore::SqliteSocialStore(std::unique_ptr<persist::Database> db, const SocialConfig& config,
    ExperienceProfile profile, std::unique_ptr<deploy::FileDeployLock> lock)
    : SocialEngine(config), profile_(profile), lock_(std::move(lock)), db_(std::move(db)),
      tx_(std::make_unique<SqliteSocialTx>(db_->Handle()))
{
}

SqliteSocialStore::~SqliteSocialStore() = default;

SocialTx& SqliteSocialStore::Tx() { return *tx_; }

std::unique_ptr<SqliteSocialStore> SqliteSocialStore::OpenUncappedForTest(const std::string& path, const SocialConfig& config,
                                                           std::string& error)
{
    if (!Validate(config)) { error = "invalid social store configuration"; return nullptr; }
    auto db = persist::Database::Open(path);
    if (!db) { error = std::string("cannot open SQLite database: ") + persist::ToString(db.error()); return nullptr; }
    return OpenChecked(std::move(db.value()), ExperienceProfile::Legacy, config, error, {}, /*allowUncappedLegacy=*/true);
}

std::unique_ptr<SqliteSocialStore> SqliteSocialStore::FromCapped(std::unique_ptr<persist::Database> db,
                                                                 const SocialConfig& config, std::string& error,
                                                                 std::unique_ptr<deploy::FileDeployLock> lock)
{
    auto ownedLock = std::move(lock);
    // R-07: fail closed unless the handle carries a live CapToken (never adopt an uncapped / poisoned handle).
    if (db && (!db->IsCapped() || db->OwnershipLost())) { error = "FromCapped: handle is not capped"; db.reset(); return nullptr; }
    return OpenProfile(std::move(db), ExperienceProfile::Legacy, config, error, std::move(ownedLock));
}

std::unique_ptr<SqliteSocialStore> SqliteSocialStore::OpenProfile(std::unique_ptr<persist::Database> db,
    ExperienceProfile profile, const SocialConfig& config, std::string& error,
    std::unique_ptr<deploy::FileDeployLock> lock)
{
    // R-07 L1 (S4b): the public adoption never takes an uncapped handle; only Open(path) may (private flag).
    return OpenChecked(std::move(db), profile, config, error, std::move(lock), /*allowUncappedLegacy=*/false);
}

std::unique_ptr<SqliteSocialStore> SqliteSocialStore::OpenChecked(std::unique_ptr<persist::Database> db,
    ExperienceProfile profile, const SocialConfig& config, std::string& error,
    std::unique_ptr<deploy::FileDeployLock> lock, bool allowUncappedLegacy)
{
    // Locals guarantee database-before-lock destruction on every refusal, independent of parameter destruction order.
    auto ownedLock = std::move(lock);
    auto ownedDb = std::move(db);
    error.clear();
    if (!Validate(config)) { error = "invalid social store configuration"; return nullptr; }
    if (profile != ExperienceProfile::Legacy && profile != ExperienceProfile::Exp16) {
        error = "unknown social store experience profile"; return nullptr;
    }
    if (!ownedDb || ownedDb->OwnershipLost()) { error = "null or lost database handle"; return nullptr; }
    if (!allowUncappedLegacy && !ownedDb->IsCapped()) { error = "OpenProfile: handle is not capped"; return nullptr; }
    if (ownedLock) {
        const char* filename = sqlite3_db_filename(ownedDb->Handle(), "main");
        std::string expected;
        if (!filename || !*filename || deploy::CanonicalLockPath(filename, expected, error) != deploy::LockStatus::Acquired ||
            expected != ownedLock->LockPath()) {
            error = "social store deployment lock does not match its database handle";
            return nullptr;
        }
    }
    if (profile == ExperienceProfile::Exp16) {
        if (!ValidateExp16Handle(*ownedDb, error)) return nullptr;
    } else {
        const int version = ownedDb->SchemaVersion();
        if (version < 0 || version > persist::kProductionSchemaVersion) {
            error = "Legacy social store refuses schema16"; return nullptr;
        }
    }
    return std::unique_ptr<SqliteSocialStore>(new SqliteSocialStore(std::move(ownedDb), config, profile, std::move(ownedLock)));
}

} // namespace mmo::store
