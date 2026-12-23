// PostgreSQL primitives of the durable SocialStore. uint64 values are bit-cast into BIGINT (detail::S / detail::U).
// Every write to social_outbox of one (world, recipient) happens while that social_mailboxes row is locked
// FOR UPDATE, so outbox reads under the mailbox lock need no row lock of their own.
#include "PgSocialStore.h"

#include "PgWorldStore.h"  // ApplyPgSchema
#include "WorldStoreCommon.h"

#include <optional>

namespace mmo::store {

namespace {
using namespace detail;
using namespace social;
using pg::Param;

constexpr const char* kNow = "SELECT (extract(epoch from clock_timestamp()) * 1000)::bigint";

Param P(uint64_t v) { return Param::I(S(v)); }

constexpr const char* kOutboxCols =
    "SELECT o.message_id, o.seq, o.bytes, o.expires_db_ms, o.member_generation, m.server_hi, o.guild_id, o.state,"
    " m.sender_id, m.target_id, m.client_hi, m.client_lo, m.scope, m.body"
    " FROM social_outbox o JOIN social_messages m ON m.id = o.message_id ";

OutboxRow ReadOutbox(const pg::Result& r, int i)
{
    OutboxRow o;
    o.exists = true;
    o.messageId = r.I(i, 0); o.seq = r.I(i, 1); o.bytes = r.I(i, 2); o.expiresMs = r.I(i, 3); o.memberGen = r.I(i, 4);
    o.serverHi = U(r.I(i, 5)); o.guild = U(r.I(i, 6)); o.state = EntryState(int(r.I(i, 7)));
    o.sender = U(r.I(i, 8)); o.target = U(r.I(i, 9)); o.client = {U(r.I(i, 10)), U(r.I(i, 11))}; o.scope = int(r.I(i, 12));
    o.text = r.Bytea(i, 13);
    return o;
}

class PgSocialTx final : public SocialTx {
public:
    explicit PgSocialTx(pg::Conn& c) : c_(c) {}
    ~PgSocialTx() override { Rollback(); }
    bool OwnershipLost() const override { return c_.OwnershipLost(); }  // v15 phase 3 C3c (sticky)

    bool Begin() override
    {
        tx_.reset();
        if (!c_.Healthy()) c_.Reset();
        tx_.emplace(c_);
        if (!tx_->begun()) { tx_.reset(); return false; }
        return true;
    }
    bool Commit() override
    {
        if (!tx_) return false;
        const bool ok = tx_->Commit();
        tx_.reset();  // rolls back / resets the connection if COMMIT did not complete
        return ok;
    }
    void Rollback() override { tx_.reset(); }

    bool Now(int64_t& ms) override
    {
        auto r = c_.Exec(kNow);
        if (!r.Ok() || r.Rows() != 1) return false;
        ms = r.I(0, 0);
        return true;
    }
    bool ReadNode(uint64_t node, NodeSnapshot& out) override
    {
        out = NodeSnapshot{};
        auto n = c_.Exec("SELECT active_boot, role, registration_epoch FROM registry_nodes WHERE node_id=$1 FOR SHARE", {P(node)});
        if (!n.Ok()) return false;
        if (n.Rows() == 1) {
            out.exists = true;
            out.activeBoot = U(n.I(0, 0)); out.role = n.I(0, 1); out.registrationEpoch = n.I(0, 2);
        }
        // Policy in a NEW statement, after the lock wait (a change committed meanwhile is visible).
        auto p = c_.Exec("SELECT enabled, authorized_role FROM registry_node_policy WHERE node_id=$1", {P(node)});
        if (!p.Ok()) return false;
        if (p.Rows() == 1) {
            out.policy = true;
            out.enabled = p.Text(0, 0) == "t"; out.authorizedRole = p.I(0, 1);
        }
        return true;
    }
    int LockCharacter(uint64_t id) override
    {
        auto r = c_.Exec("SELECT 1 FROM characters WHERE id=$1 FOR SHARE", {P(id)});
        if (!r.Ok()) return -1;
        return r.Rows() == 1 ? 1 : 0;
    }
    bool LockLease(uint64_t character, persist::lease::Row& out) override
    {
        out = persist::lease::Row{};
        auto r = c_.Exec("SELECT owner_node, owner_boot, epoch, expires_db_ms FROM character_leases WHERE character_id=$1 FOR SHARE",
                         {P(character)});
        if (!r.Ok()) return false;
        if (r.Rows() == 1) {
            out.exists = true;
            out.node = U(r.I(0, 0)); out.boot = U(r.I(0, 1)); out.epoch = U(r.I(0, 2)); out.expiresDbMs = r.I(0, 3);
        }
        return true;
    }
    int LockGuild(uint64_t guild) override
    {
        auto r = c_.Exec("SELECT 1 FROM guilds WHERE id=$1 FOR SHARE", {P(guild)});
        if (!r.Ok()) return -1;
        return r.Rows() == 1 ? 1 : 0;
    }
    bool GuildMembers(uint64_t guild, size_t maxRows, std::vector<std::pair<uint64_t, int64_t>>& out) override
    {
        out.clear();
        auto r = c_.Exec("SELECT character_id, generation FROM guild_members WHERE guild_id=$1 ORDER BY character_id"
                         " LIMIT $2 FOR SHARE", {P(guild), Param::I(int64_t(maxRows))});
        if (!r.Ok()) return false;
        for (int i = 0; i < r.Rows(); ++i) out.push_back({U(r.I(i, 0)), r.I(i, 1)});
        return true;
    }
    int MemberGeneration(uint64_t guild, uint64_t character, bool lock, int64_t& gen) override
    {
        auto r = c_.Exec(std::string("SELECT generation FROM guild_members WHERE guild_id=$1 AND character_id=$2") +
                         (lock ? " FOR SHARE" : ""), {P(guild), P(character)});
        if (!r.Ok()) return -1;
        if (r.Rows() != 1) return 0;
        gen = r.I(0, 0);
        return 1;
    }
    bool FindMessage(uint64_t world, uint64_t sender, const ChatId& client, MessageRow& out) override
    {
        out = MessageRow{};
        auto r = c_.Exec("SELECT id, server_hi, fingerprint, recipient_count, dedup_until_db_ms FROM social_messages"
                         " WHERE world_id=$1 AND sender_id=$2 AND client_hi=$3 AND client_lo=$4",
                         {P(world), P(sender), P(client.hi), P(client.lo)});
        if (!r.Ok()) return false;
        if (r.Rows() == 1) {
            out.exists = true;
            out.id = r.I(0, 0); out.serverHi = U(r.I(0, 1)); out.fingerprint = r.Bytea(0, 2);
            out.recipientCount = uint32_t(r.I(0, 3)); out.dedupUntilMs = r.I(0, 4);
        }
        return true;
    }
    bool LockSenderLimit(uint64_t world, uint64_t sender, int64_t windowStart, int64_t& publishes, int64_t& bytes) override
    {
        if (!c_.Exec("INSERT INTO social_sender_limits(world_id, sender_id, window_start_ms) VALUES($1,$2,$3)"
                     " ON CONFLICT DO NOTHING", {P(world), P(sender), Param::I(windowStart)}).Ok())
            return false;
        auto r = c_.Exec("SELECT publishes, bytes FROM social_sender_limits WHERE world_id=$1 AND sender_id=$2"
                         " AND window_start_ms=$3 FOR UPDATE", {P(world), P(sender), Param::I(windowStart)});
        if (!r.Ok() || r.Rows() != 1) return false;
        publishes = r.I(0, 0); bytes = r.I(0, 1);
        // Older windows of this sender (bounded growth); only this sender's rows, after its current row lock.
        return c_.Exec("DELETE FROM social_sender_limits WHERE world_id=$1 AND sender_id=$2 AND window_start_ms<>$3",
                       {P(world), P(sender), Param::I(windowStart)}).Ok();
    }
    bool SetSenderLimit(uint64_t world, uint64_t sender, int64_t windowStart, int64_t publishes, int64_t bytes) override
    {
        auto r = c_.Exec("UPDATE social_sender_limits SET publishes=$4, bytes=$5 WHERE world_id=$1 AND sender_id=$2"
                         " AND window_start_ms=$3", {P(world), P(sender), Param::I(windowStart), Param::I(publishes), Param::I(bytes)});
        return r.Ok() && r.Affected() == 1;
    }
    int LockMailbox(uint64_t world, uint64_t recipient, bool create, MailboxRow& out) override
    {
        out = MailboxRow{};
        if (create && !c_.Exec("INSERT INTO social_mailboxes(world_id, recipient_id) VALUES($1,$2) ON CONFLICT DO NOTHING",
                               {P(world), P(recipient)}).Ok())
            return -1;
        auto r = c_.Exec("SELECT last_seq, pending_count, pending_bytes, reclaimed_count FROM social_mailboxes"
                         " WHERE world_id=$1 AND recipient_id=$2 FOR UPDATE", {P(world), P(recipient)});
        if (!r.Ok()) return -1;
        if (r.Rows() != 1) return 0;
        out.lastSeq = r.I(0, 0); out.pendingCount = r.I(0, 1); out.pendingBytes = r.I(0, 2); out.reclaimed = r.I(0, 3);
        return 1;
    }
    bool SetMailbox(uint64_t world, uint64_t recipient, const MailboxRow& m) override
    {
        auto r = c_.Exec("UPDATE social_mailboxes SET last_seq=$3, pending_count=$4, pending_bytes=$5, reclaimed_count=$6"
                         " WHERE world_id=$1 AND recipient_id=$2",
                         {P(world), P(recipient), Param::I(m.lastSeq), Param::I(m.pendingCount), Param::I(m.pendingBytes),
                          Param::I(m.reclaimed)});
        return r.Ok() && r.Affected() == 1;
    }
    int InsertMessage(const NewMessage& m, int64_t& id) override
    {
        auto r = c_.Exec("INSERT INTO social_messages(world_id, sender_id, client_hi, client_lo, server_hi, scope, target_id,"
                         " body, fingerprint, recipient_count, created_db_ms, expires_db_ms, dedup_until_db_ms)"
                         " VALUES($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13)"
                         " ON CONFLICT (world_id, sender_id, client_hi, client_lo) DO NOTHING RETURNING id",
                         {P(m.world), P(m.sender), P(m.client.hi), P(m.client.lo), P(m.serverHi), Param::I(m.scope),
                          P(m.target), Param::B(m.text), Param::B(m.fingerprint), Param::I(m.recipientCount),
                          Param::I(m.createdMs), Param::I(m.expiresMs), Param::I(m.dedupUntilMs)});
        if (!r.Ok()) return -1;
        if (r.Rows() != 1) return 0;
        id = r.I(0, 0);
        return 1;
    }
    bool InsertOutbox(const NewOutbox& o) override
    {
        return c_.Exec("INSERT INTO social_outbox(world_id, recipient_id, message_id, seq, state, guild_id, member_generation,"
                       " bytes, expires_db_ms) VALUES($1,$2,$3,$4,0,$5,$6,$7,$8)",
                       {P(o.world), P(o.recipient), Param::I(o.messageId), Param::I(o.seq), P(o.guild), Param::I(o.memberGen),
                        Param::I(o.bytes), Param::I(o.expiresMs)}).Ok();
    }
    bool PendingBatch(uint64_t world, uint64_t recipient, size_t limit, std::vector<OutboxRow>& out) override
    {
        out.clear();
        auto r = c_.Exec(std::string(kOutboxCols) + "WHERE o.world_id=$1 AND o.recipient_id=$2 AND o.state=0 ORDER BY o.seq LIMIT $3",
                         {P(world), P(recipient), Param::I(int64_t(limit))});
        if (!r.Ok()) return false;
        for (int i = 0; i < r.Rows(); ++i) out.push_back(ReadOutbox(r, i));
        return true;
    }
    bool FindOutbox(uint64_t world, uint64_t recipient, int64_t messageId, OutboxRow& out) override
    {
        out = OutboxRow{};
        auto r = c_.Exec(std::string(kOutboxCols) + "WHERE o.world_id=$1 AND o.recipient_id=$2 AND o.message_id=$3",
                         {P(world), P(recipient), Param::I(messageId)});
        if (!r.Ok()) return false;
        if (r.Rows() == 1) out = ReadOutbox(r, 0);
        return true;
    }
    bool SetOutboxState(uint64_t world, uint64_t recipient, int64_t messageId, EntryState state) override
    {
        auto r = c_.Exec("UPDATE social_outbox SET state=$4 WHERE world_id=$1 AND recipient_id=$2 AND message_id=$3 AND state=0",
                         {P(world), P(recipient), Param::I(messageId), Param::I(int64_t(state))});
        return r.Ok() && r.Affected() == 1;
    }
    int FindInbox(uint64_t world, uint64_t recipient, const ChatId& server, std::string& fingerprint) override
    {
        auto r = c_.Exec("SELECT fingerprint FROM social_inbox WHERE world_id=$1 AND recipient_id=$2 AND server_hi=$3"
                         " AND server_lo=$4", {P(world), P(recipient), P(server.hi), P(server.lo)});
        if (!r.Ok()) return -1;
        if (r.Rows() != 1) return 0;
        fingerprint = r.Bytea(0, 0);
        return 1;
    }
    bool InsertInbox(uint64_t world, uint64_t recipient, const ChatId& server, int64_t seq, const std::string& fp,
                     int64_t nowMs) override
    {
        return c_.Exec("INSERT INTO social_inbox(world_id, recipient_id, server_hi, server_lo, seq, fingerprint, accepted_db_ms)"
                       " VALUES($1,$2,$3,$4,$5,$6,$7)",
                       {P(world), P(recipient), P(server.hi), P(server.lo), Param::I(seq), Param::B(fp), Param::I(nowMs)}).Ok();
    }
    bool ExpiredMailboxes(int64_t nowMs, size_t limit, std::vector<std::pair<uint64_t, uint64_t>>& out) override
    {
        out.clear();
        // Bounded index walk: the `limit` oldest expired pending entries (idx_social_outbox_expiry), then their distinct
        // mailboxes. A call cancels at most `limit` entries, so this never starves; cost is O(limit), not O(backlog).
        auto r = c_.Exec("SELECT DISTINCT world_id, recipient_id FROM (SELECT world_id, recipient_id FROM social_outbox"
                         " WHERE state=0 AND expires_db_ms<=$1 ORDER BY state, expires_db_ms LIMIT $2) e"
                         " ORDER BY world_id, recipient_id", {Param::I(nowMs), Param::I(int64_t(limit))});
        if (!r.Ok()) return false;
        for (int i = 0; i < r.Rows(); ++i) out.push_back({U(r.I(i, 0)), U(r.I(i, 1))});
        return true;
    }
    bool ExpiredIn(uint64_t world, uint64_t recipient, int64_t nowMs, size_t limit, std::vector<OutboxRow>& out) override
    {
        out.clear();
        auto r = c_.Exec(std::string(kOutboxCols) + "WHERE o.world_id=$1 AND o.recipient_id=$2 AND o.state=0"
                         " AND o.expires_db_ms<=$3 ORDER BY o.seq LIMIT $4",
                         {P(world), P(recipient), Param::I(nowMs), Param::I(int64_t(limit))});
        if (!r.Ok()) return false;
        for (int i = 0; i < r.Rows(); ++i) out.push_back(ReadOutbox(r, i));
        return true;
    }
    bool SenderFloor(uint64_t world, uint64_t sender, FloorLock lock, ChatId& floor) override
    {
        floor = ChatId{};
        if (lock != FloorLock::None &&
            !c_.Exec("INSERT INTO social_sender_dedup_floor(world_id, sender_id) VALUES($1,$2) ON CONFLICT DO NOTHING",
                     {P(world), P(sender)}).Ok())
            return false;
        const char* suffix = lock == FloorLock::Update ? " FOR UPDATE" : lock == FloorLock::Share ? " FOR SHARE" : "";
        auto r = c_.Exec(std::string("SELECT floor_hi, floor_lo FROM social_sender_dedup_floor WHERE world_id=$1"
                                     " AND sender_id=$2") + suffix, {P(world), P(sender)});
        if (!r.Ok()) return false;
        if (r.Rows() == 1) floor = {U(r.I(0, 0)), U(r.I(0, 1))};
        return r.Rows() == 1 || lock == FloorLock::None;
    }
    bool SetSenderFloor(uint64_t world, uint64_t sender, const ChatId& floor) override
    {
        auto r = c_.Exec("UPDATE social_sender_dedup_floor SET floor_hi=$3, floor_lo=$4 WHERE world_id=$1 AND sender_id=$2",
                         {P(world), P(sender), P(floor.hi), P(floor.lo)});
        return r.Ok() && r.Affected() == 1;
    }
    bool PurgeCandidates(int64_t nowMs, size_t limit, std::vector<Tombstone>& out) override
    {
        out.clear();
        // Bounded index walk: at most kPurgeScanFactor * limit oldest horizons (idx_social_messages_dedup), then drop
        // those still holding a Pending entry (idx_social_outbox_message). Pending entries expire before the horizon
        // and are cancelled first, so a blocked prefix drains over later calls.
        auto r = c_.Exec("SELECT m.id, m.world_id, m.sender_id, m.client_hi, m.client_lo FROM (SELECT id, world_id, sender_id,"
                         " client_hi, client_lo, dedup_until_db_ms FROM social_messages WHERE dedup_until_db_ms < $1"
                         " ORDER BY dedup_until_db_ms, id LIMIT $3) m WHERE NOT EXISTS"
                         " (SELECT 1 FROM social_outbox o WHERE o.message_id = m.id AND o.state = 0)"
                         " ORDER BY m.dedup_until_db_ms, m.id LIMIT $2",
                         {Param::I(nowMs), Param::I(int64_t(limit)), Param::I(int64_t(limit) * kPurgeScanFactor)});
        if (!r.Ok()) return false;
        for (int i = 0; i < r.Rows(); ++i) {
            Tombstone t;
            t.id = r.I(i, 0); t.world = U(r.I(i, 1)); t.sender = U(r.I(i, 2)); t.client = {U(r.I(i, 3)), U(r.I(i, 4))};
            out.push_back(t);
        }
        return true;
    }
    int PurgeTombstone(int64_t id, int64_t nowMs) override
    {
        // Called with the sender's floor row locked FOR UPDATE. Lock order: social_messages -> social_outbox /
        // social_inbox. A row locked by a concurrent transaction is skipped (next call). No Pending entry can appear
        // for a message after its publish committed, so the re-checked NOT EXISTS stays true.
        auto r = c_.Exec("SELECT m.id FROM social_messages m WHERE m.id=$1 AND m.dedup_until_db_ms < $2 AND NOT EXISTS"
                         " (SELECT 1 FROM social_outbox o WHERE o.message_id = m.id AND o.state = 0)"
                         " FOR UPDATE OF m SKIP LOCKED", {Param::I(id), Param::I(nowMs)});
        if (!r.Ok()) return -1;
        if (r.Rows() == 0) return 0;
        // Savepoint: a final DELETE that finds the message no longer deletable (0 rows) skips this candidate without
        // keeping the inbox / outbox deletes and without failing the whole CancelExpired batch.
        if (!c_.Exec("SAVEPOINT purge_one").Ok()) return -1;
        if (!c_.Exec("DELETE FROM social_inbox i USING social_outbox o, social_messages m WHERE o.message_id=$1 AND"
                     " m.id=$1 AND i.world_id=o.world_id AND i.recipient_id=o.recipient_id AND i.server_hi=m.server_hi"
                     " AND i.server_lo=m.id", {Param::I(id)}).Ok())
            return -1;
        if (!c_.Exec("DELETE FROM social_outbox WHERE message_id=$1 AND state<>0", {Param::I(id)}).Ok()) return -1;
        auto d = c_.Exec("DELETE FROM social_messages WHERE id=$1 AND NOT EXISTS"
                         " (SELECT 1 FROM social_outbox o WHERE o.message_id=$1)", {Param::I(id)});
        if (!d.Ok()) return -1;
        if (d.Affected() != 1) return c_.Exec("ROLLBACK TO SAVEPOINT purge_one").Ok() ? 0 : -1;
        return c_.Exec("RELEASE SAVEPOINT purge_one").Ok() ? 1 : -1;
    }

private:
    pg::Conn& c_;
    std::optional<pg::Tx> tx_;
};

} // namespace

PgSocialStore::PgSocialStore(std::unique_ptr<pg::Conn> c, const SocialConfig& config, ExperienceProfile profile)
    : SocialEngine(config), profile_(profile), conn_(std::move(c)), tx_(std::make_unique<PgSocialTx>(*conn_))
{
}

PgSocialStore::~PgSocialStore() { tx_.reset(); }

std::unique_ptr<PgSocialStore> PgSocialStore::AdoptCapped(std::unique_ptr<pg::Conn> c, const SocialConfig& config,
                                                         const pg::CapExpect* expected)
{
    std::string error;
    return AdoptCapped(std::move(c), ExperienceProfile::Legacy, config, error, expected);
}

std::unique_ptr<PgSocialStore> PgSocialStore::AdoptCapped(std::unique_ptr<pg::Conn> c, ExperienceProfile profile,
    const SocialConfig& config, std::string& error, const pg::CapExpect* expected)
{
    error.clear();
    if (!Validate(config)) { error = "invalid social store configuration"; return nullptr; }
    if (profile != ExperienceProfile::Legacy && profile != ExperienceProfile::Exp16) {
        error = "unknown social store experience profile"; return nullptr;
    }
    std::string why;
    if (!c || !pg::FenceAdmits(c->Fence(), expected, 1, kPgParty17SchemaVersion, why) || !c->Healthy() || !c->Idle()) {
        error = "social store adoption requires an idle capped connection" + (why.empty() ? std::string() : ": " + why); return nullptr;
    }
    if (profile == ExperienceProfile::Exp16) {
        if (c->Fence()->minVersion != kPgExp16SchemaVersion || c->Fence()->maxVersion != kPgExp16SchemaVersion) {
            error = "Exp16 social store requires an exact schema16 fence"; return nullptr;
        }
        if (!ValidatePgExp16Schema(*c, error)) return nullptr;
        c->ChainOnConnect([](pg::Conn& connection, std::string& why) { return ValidatePgExp16Schema(connection, why); });
    } else {
        auto version = c->Exec("SELECT version FROM mmo_schema_version");
        if (!version.Ok() || version.Rows() != 1 || version.IsNull(0, 0) || version.I(0, 0) > kPgProductionSchemaVersion) {
            error = "Legacy social store refuses schema16 or unreadable version"; return nullptr;
        }
    }
    return std::unique_ptr<PgSocialStore>(new PgSocialStore(std::move(c), config, profile));
}

SocialTx& PgSocialStore::Tx() { return *tx_; }

std::unique_ptr<PgSocialStore> PgSocialStore::Open(const std::string& conninfo, const SocialConfig& config, std::string& error)
{
    return Open(conninfo, ExperienceProfile::Legacy, config, error);
}

std::unique_ptr<PgSocialStore> PgSocialStore::Open(const std::string& conninfo, ExperienceProfile profile,
    const SocialConfig& config, std::string& error)
{
    error.clear();
    if (!Validate(config)) { error = "invalid social store configuration"; return nullptr; }
    if (profile != ExperienceProfile::Legacy && profile != ExperienceProfile::Exp16) {
        error = "unknown social store experience profile"; return nullptr;
    }
    if (profile == ExperienceProfile::Exp16 && !pg::testing::UncappedProfileOpenAllowed()) {
        error = pg::kUncappedProfileOpenRefused; return nullptr;
    }
    auto c = pg::Conn::Open(conninfo, error);
    if (!c) return nullptr;
    if (profile == ExperienceProfile::Exp16) {
        if (!ValidatePgExp16Schema(*c, error)) return nullptr;
        c->ChainOnConnect([](pg::Conn& connection, std::string& why) { return ValidatePgExp16Schema(connection, why); });
    } else if (!ApplyPgSchema(*c, error)) return nullptr;
    return std::unique_ptr<PgSocialStore>(new PgSocialStore(std::move(c), config, profile));
}

} // namespace mmo::store
