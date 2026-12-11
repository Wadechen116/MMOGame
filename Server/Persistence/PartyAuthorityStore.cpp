// SQLite backend of the party authority store (owner: Claude lane). See PartyAuthorityStore.h.
#include "PartyAuthorityStore.h"

#include "sqlite3.h"

#include <cstring>

namespace mmo::store {

using namespace mmo::core::partyauth;
using detail::PaCounters;
using detail::PaDedupeRow;
using detail::S64;
using detail::U64;
namespace v15 = partyauth::v15;

namespace {

class Q {
public:
    Q(sqlite3* db, const char* sql) { if (sqlite3_prepare_v2(db, sql, -1, &s_, nullptr) != SQLITE_OK) s_ = nullptr; }
    ~Q() { sqlite3_finalize(s_); }
    Q(const Q&) = delete;
    Q& operator=(const Q&) = delete;
    bool ok() const { return s_ != nullptr; }
    Q& B(int i, int64_t v) { if (s_) sqlite3_bind_int64(s_, i, v); return *this; }
    Q& Bl(int i, const void* p, int n) { if (s_) sqlite3_bind_blob(s_, i, p, n, SQLITE_TRANSIENT); return *this; }
    sqlite3_stmt* Stmt() const { return s_; }
    Q& T(int i, const std::string& v) { if (s_) sqlite3_bind_text(s_, i, v.data(), int(v.size()), SQLITE_TRANSIENT); return *this; }
    int Step() { return s_ ? sqlite3_step(s_) : SQLITE_ERROR; }
    int64_t I(int c) const { return sqlite3_column_int64(s_, c); }
    std::string Text(int c) const
    {
        auto* p = reinterpret_cast<const char*>(sqlite3_column_text(s_, c));
        return p ? std::string(p, size_t(sqlite3_column_bytes(s_, c))) : std::string();
    }
    // Statement that must complete without rows.
    bool Done() { return Step() == SQLITE_DONE; }
private:
    sqlite3_stmt* s_ = nullptr;
};

bool ValidOp(int64_t v) { return v >= int64_t(Op::Create) && v <= int64_t(Op::Delegate); }
bool ValidResult(int64_t v) { return (v >= int64_t(Result::Ok) && v <= int64_t(Result::SessionMismatch)) || v == 34 || v == 35; }

constexpr const char* kInviteCols = "target_id, invite_id, inviter_id, party_id, expires_ms";
PendingInvite ReadInvite(const Q& q)
{
    return PendingInvite{ U64(q.I(1)), q.I(2), q.I(0), q.I(3), q.I(4) };
}

class SqlTx final : public detail::PartyTx {
public:
    SqlTx(sqlite3* db, bool write) : db_(db)
    {
        active_ = sqlite3_get_autocommit(db) &&
                  sqlite3_exec(db, write ? "BEGIN IMMEDIATE" : "BEGIN", nullptr, nullptr, nullptr) == SQLITE_OK;
        // v15 phase 3 cap guard: version/identity of a capped handle re-read inside this transaction.
        if (active_ && !persist::detail::CapGuardCheck(db)) {
            sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
            active_ = false;
        }
    }
    ~SqlTx() override { if (active_) sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr); }
    bool begun() const { return active_; }
    bool Commit() override
    {
        if (!active_) return false;
        if (sqlite3_exec(db_, "COMMIT", nullptr, nullptr, nullptr) != SQLITE_OK) return false;  // dtor rolls back
        active_ = false;
        return true;
    }
    bool NowMs(int64_t& out) override
    {
        Q q(db_, "SELECT CAST(unixepoch('subsec') * 1000 AS INTEGER)");
        if (q.Step() != SQLITE_ROW) return false;
        out = q.I(0);
        return true;
    }
    bool LoadCounters(PaCounters& c) override
    {
        Q q(db_, "SELECT next_party_id, next_invite_id, next_epoch FROM party_auth_counters WHERE id = 1");
        if (q.Step() != SQLITE_ROW) return false;
        c.nextParty = q.I(0); c.nextInvite = U64(q.I(1)); c.nextEpoch = U64(q.I(2));
        return true;
    }
    // A mandatory write: the statement completed AND affected exactly one row (a RAISE(IGNORE) trigger or any
    // other silent skip yields 0 changes and must surface as Io, never as success).
    bool One(Q& q) { return q.Done() && sqlite3_changes(db_) == 1; }
    bool SaveCounters(const PaCounters& c) override
    {
        Q q(db_, "UPDATE party_auth_counters SET next_party_id = ?1, next_invite_id = ?2, next_epoch = ?3 WHERE id = 1");
        q.B(1, c.nextParty).B(2, S64(c.nextInvite)).B(3, S64(c.nextEpoch));
        return q.Done() && sqlite3_changes(db_) == 1;
    }
    bool PartyOf(CharId id, PartyId& out) override
    {
        Q q(db_, "SELECT party_id FROM party_auth_members WHERE character_id = ?1");
        q.B(1, id);
        const int rc = q.Step();
        if (rc == SQLITE_ROW) { out = q.I(0); return true; }
        out = 0;
        return rc == SQLITE_DONE;
    }
    bool LoadParty(PartyId p, bool& found, Party& out) override
    {
        found = false;
        out = Party{};
        Q q(db_, "SELECT generation FROM party_auth_parties WHERE party_id = ?1");
        q.B(1, p);
        const int rc = q.Step();
        if (rc == SQLITE_DONE) return true;
        if (rc != SQLITE_ROW) return false;
        out.generation = U64(q.I(0));
        Q m(db_, "SELECT character_id, epoch FROM party_auth_members WHERE party_id = ?1 ORDER BY pos");
        m.B(1, p);
        int r;
        while ((r = m.Step()) == SQLITE_ROW) out.members.push_back(Member{ m.I(0), U64(m.I(1)) });
        if (r != SQLITE_DONE || out.members.empty()) return false;  // a party row without members is corrupt
        found = true;
        return true;
    }
    bool InsertMembers(PartyId p, const Party& x)
    {
        for (std::size_t i = 0; i < x.members.size(); i++) {
            Q q(db_, "INSERT INTO party_auth_members(character_id, party_id, pos, epoch) VALUES(?1, ?2, ?3, ?4)");
            q.B(1, x.members[i].id).B(2, p).B(3, int64_t(i)).B(4, S64(x.members[i].epoch));
            if (!One(q)) return false;
        }
        return true;
    }
    bool InsertParty(PartyId p, const Party& x) override
    {
        Q q(db_, "INSERT INTO party_auth_parties(party_id, generation) VALUES(?1, ?2)");
        q.B(1, p).B(2, S64(x.generation));
        return One(q) && InsertMembers(p, x);
    }
    // Deletes every member row of p: exactly the counted rows (>= 1, a party always has members) must go.
    bool DeleteMembers(PartyId p)
    {
        uint64_t n = 0;
        if (!Count("SELECT COUNT(*) FROM party_auth_members WHERE party_id = ?1", n, p, true) || n == 0) return false;
        Q q(db_, "DELETE FROM party_auth_members WHERE party_id = ?1");
        q.B(1, p);
        return q.Done() && uint64_t(sqlite3_changes(db_)) == n;
    }
    bool UpdateParty(PartyId p, uint64_t expectedGen, const Party& x) override
    {
        Q q(db_, "UPDATE party_auth_parties SET generation = ?3 WHERE party_id = ?1 AND generation = ?2");
        q.B(1, p).B(2, S64(expectedGen)).B(3, S64(x.generation));
        if (!q.Done() || sqlite3_changes(db_) != 1) return false;
        return DeleteMembers(p) && InsertMembers(p, x);
    }
    bool DeleteParty(PartyId p, uint64_t expectedGen) override
    {
        if (!DeleteMembers(p)) return false;
        Q q(db_, "DELETE FROM party_auth_parties WHERE party_id = ?1 AND generation = ?2");
        q.B(1, p).B(2, S64(expectedGen));
        return q.Done() && sqlite3_changes(db_) == 1;
    }
    bool Count(const char* sql, uint64_t& out, int64_t arg = 0, bool bind = false)
    {
        Q q(db_, sql);
        if (bind) q.B(1, arg);
        if (q.Step() != SQLITE_ROW) return false;
        out = U64(q.I(0));
        return true;
    }
    bool CountParties(uint64_t& out) override { return Count("SELECT COUNT(*) FROM party_auth_parties", out); }
    bool InviteFor(CharId target, bool& found, PendingInvite& out) override
    {
        found = false;
        Q q(db_, (std::string("SELECT ") + kInviteCols + " FROM party_auth_invites WHERE target_id = ?1").c_str());
        q.B(1, target);
        const int rc = q.Step();
        if (rc == SQLITE_DONE) return true;
        if (rc != SQLITE_ROW) return false;
        out = ReadInvite(q);
        found = true;
        return true;
    }
    bool InsertInvite(const PendingInvite& v) override
    {
        Q q(db_, "INSERT INTO party_auth_invites(target_id, invite_id, inviter_id, party_id, expires_ms) VALUES(?1, ?2, ?3, ?4, ?5)");
        q.B(1, v.target).B(2, S64(v.inviteId)).B(3, v.inviter).B(4, v.party).B(5, v.expiresAtMs);
        return One(q);
    }
    bool DeleteInvite(CharId target) override
    {
        Q q(db_, "DELETE FROM party_auth_invites WHERE target_id = ?1");
        q.B(1, target);
        return q.Done() && sqlite3_changes(db_) == 1;
    }
    bool CountInvites(uint64_t& out) override { return Count("SELECT COUNT(*) FROM party_auth_invites", out); }
    bool CountLiveInvites(int64_t now, uint64_t& out) override
    {
        return Count("SELECT COUNT(*) FROM party_auth_invites WHERE expires_ms > ?1", out, now, true);
    }
    bool Invites(Q& q, std::vector<PendingInvite>& out)
    {
        out.clear();
        int rc;
        while ((rc = q.Step()) == SQLITE_ROW) out.push_back(ReadInvite(q));
        return rc == SQLITE_DONE;
    }
    bool ExpiredInvites(int64_t now, std::vector<PendingInvite>& out) override
    {
        Q q(db_, (std::string("SELECT ") + kInviteCols +
                  " FROM party_auth_invites WHERE expires_ms <= ?1 ORDER BY target_id").c_str());
        q.B(1, now);
        return Invites(q, out);
    }
    bool BrokenInvites(PartyId p, CharId joined, std::vector<PendingInvite>& out) override
    {
        Q q(db_, "SELECT i.target_id, i.invite_id, i.inviter_id, i.party_id, i.expires_ms FROM party_auth_invites i"
                 " WHERE (i.party_id = ?1 OR i.target_id = ?2) AND (i.target_id = i.inviter_id"
                 "  OR NOT EXISTS (SELECT 1 FROM party_auth_members l WHERE l.party_id = i.party_id AND l.pos = 0"
                 "                 AND l.character_id = i.inviter_id)"
                 "  OR EXISTS (SELECT 1 FROM party_auth_members t WHERE t.character_id = i.target_id))"
                 " ORDER BY i.target_id");
        q.B(1, p).B(2, joined);
        return Invites(q, out);
    }
    bool LoadPresence(CharId id, bool& found, Presence& out) override
    {
        found = false;
        Q q(db_, "SELECT node, boot, session_gen FROM party_auth_presence WHERE character_id = ?1");
        q.B(1, id);
        const int rc = q.Step();
        if (rc == SQLITE_DONE) return true;
        if (rc != SQLITE_ROW) return false;
        out = Presence{ uint32_t(q.I(0)), U64(q.I(1)), U64(q.I(2)) };
        found = true;
        return true;
    }
    bool SavePresence(CharId id, const Presence& p) override
    {
        // v14 fixture row on the v15 schema: online, presence_seq = session_gen, placeholder lease_epoch 1.
        Q q(db_, "INSERT INTO party_auth_presence(character_id, state, node, boot, lease_epoch, session_gen, presence_seq)"
                 " VALUES(?1, 1, ?2, ?3, 1, ?4, ?4)"
                 " ON CONFLICT(character_id) DO UPDATE SET state = 1, node = excluded.node, boot = excluded.boot,"
                 " lease_epoch = 1, session_gen = excluded.session_gen, presence_seq = excluded.presence_seq,"
                 " offline_since_db_ms = 0, logout_intent = 0");
        q.B(1, id).B(2, int64_t(p.node)).B(3, S64(p.boot)).B(4, S64(p.sessionGeneration));
        return One(q);  // an upsert affects exactly 1 row (insert or update)
    }
    bool FindRequest(const RequestIdentity& rq, bool& found, PaDedupeRow& out) override
    {
        found = false;
        Q q(db_, "SELECT op, target, invite_id, expected_gen, result, party_id, generation, out_invite_id, epoch, dropped"
                 " FROM party_auth_requests WHERE actor_id = ?1 AND presence_seq = ?2 AND request_id = ?3");
        q.B(1, rq.actor).B(2, S64(rq.sessionGeneration)).B(3, S64(rq.requestId));
        const int rc = q.Step();
        if (rc == SQLITE_DONE) return true;
        if (rc != SQLITE_ROW || !ValidOp(q.I(0)) || !ValidResult(q.I(4))) return false;
        out = PaDedupeRow{};
        out.body = RequestBody{ Op(q.I(0)), q.I(1), U64(q.I(2)), U64(q.I(3)) };
        out.outcome.result = Result(q.I(4));
        out.outcome.party = q.I(5);
        out.outcome.generation = U64(q.I(6));
        out.outcome.inviteId = U64(q.I(7));
        out.outcome.epoch = U64(q.I(8));
        if (!detail::DecodeDropped(q.Text(9), out.outcome.droppedInvites)) return false;
        found = true;
        return true;
    }
    bool HighWater(CharId actor, uint64_t session, uint64_t& out) override
    {
        out = 0;
        Q q(db_, "SELECT high_water FROM party_auth_sessions WHERE actor_id = ?1 AND presence_seq = ?2");
        q.B(1, actor).B(2, S64(session));
        const int rc = q.Step();
        if (rc == SQLITE_ROW) out = U64(q.I(0));
        return rc == SQLITE_ROW || rc == SQLITE_DONE;
    }
    bool SaveRequest(const RequestIdentity& rq, const PaDedupeRow& row) override
    {
        Q s(db_, "INSERT INTO party_auth_sessions(actor_id, presence_seq, high_water) VALUES(?1, ?2, ?3)"
                 " ON CONFLICT(actor_id, presence_seq) DO UPDATE SET high_water = excluded.high_water");
        s.B(1, rq.actor).B(2, S64(rq.sessionGeneration)).B(3, S64(rq.requestId));
        if (!One(s)) return false;  // upsert: exactly 1 row
        Q q(db_, "INSERT INTO party_auth_requests(actor_id, presence_seq, request_id, op, target, invite_id, expected_gen,"
                 " result, party_id, generation, out_invite_id, epoch, dropped)"
                 " VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13)");
        const Outcome& o = row.outcome;
        q.B(1, rq.actor).B(2, S64(rq.sessionGeneration)).B(3, S64(rq.requestId)).B(4, int64_t(row.body.op))
            .B(5, row.body.target).B(6, S64(row.body.inviteId)).B(7, S64(row.body.expectedGeneration))
            .B(8, int64_t(o.result)).B(9, o.party).B(10, S64(o.generation)).B(11, S64(o.inviteId)).B(12, S64(o.epoch))
            .T(13, detail::EncodeDropped(o.droppedInvites));
        return One(q);
    }
    bool RequestIds(CharId actor, uint64_t session, std::vector<uint64_t>& out) override
    {
        out.clear();
        Q q(db_, "SELECT request_id FROM party_auth_requests WHERE actor_id = ?1 AND presence_seq = ?2");
        q.B(1, actor).B(2, S64(session));
        int rc;
        while ((rc = q.Step()) == SQLITE_ROW) out.push_back(U64(q.I(0)));
        return rc == SQLITE_DONE;
    }
    bool DeleteRequest(CharId actor, uint64_t session, uint64_t requestId) override
    {
        Q q(db_, "DELETE FROM party_auth_requests WHERE actor_id = ?1 AND presence_seq = ?2 AND request_id = ?3");
        q.B(1, actor).B(2, S64(session)).B(3, S64(requestId));
        return q.Done() && sqlite3_changes(db_) == 1;
    }
    // Deletes the obsolete sessions' request and session rows of actor: each DELETE must remove exactly the rows
    // counted before it (a silently skipped row is a failure), and afterwards no row of actor may remain outside
    // {keepA, keepB}. Any failure rolls the whole transaction back.
    bool RetainSessions(CharId actor, uint64_t keepA, uint64_t keepB) override
    {
        static const char* const kTables[] = { "party_auth_requests", "party_auth_sessions" };
        for (const char* t : kTables) {
            const std::string where = std::string(" FROM ") + t + " WHERE actor_id = ?1 AND presence_seq NOT IN (?2, ?3)";
            uint64_t n = 0;
            if (!CountObsolete(("SELECT COUNT(*)" + where).c_str(), actor, keepA, keepB, n)) return false;
            Q d(db_, ("DELETE" + where).c_str());
            d.B(1, actor).B(2, S64(keepA)).B(3, S64(keepB));
            if (!d.Done() || uint64_t(sqlite3_changes(db_)) != n) return false;
            uint64_t left = 1;
            if (!CountObsolete(("SELECT COUNT(*)" + where).c_str(), actor, keepA, keepB, left) || left != 0) return false;
        }
        return true;
    }
    bool CountObsolete(const char* sql, CharId actor, uint64_t keepA, uint64_t keepB, uint64_t& out)
    {
        Q q(db_, sql);
        q.B(1, actor).B(2, S64(keepA)).B(3, S64(keepB));
        if (q.Step() != SQLITE_ROW) return false;
        out = U64(q.I(0));
        return true;
    }
    bool DedupeCounts(CharId actor, DedupeStats& out) override
    {
        uint64_t a = 0, b = 0;
        if (!Count("SELECT COUNT(*) FROM party_auth_requests WHERE actor_id = ?1", a, actor, true) ||
            !Count("SELECT COUNT(*) FROM party_auth_sessions WHERE actor_id = ?1", b, actor, true))
            return false;
        out.entries = std::size_t(a);
        out.sessions = std::size_t(b);
        return true;
    }
    bool AllParties(std::map<PartyId, Party>& out) override
    {
        out.clear();
        Q q(db_, "SELECT party_id FROM party_auth_parties ORDER BY party_id");
        std::vector<PartyId> ids;
        int rc;
        while ((rc = q.Step()) == SQLITE_ROW) ids.push_back(q.I(0));
        if (rc != SQLITE_DONE) return false;
        for (PartyId p : ids) {
            bool f = false;
            Party x;
            if (!LoadParty(p, f, x) || !f) return false;
            out[p] = x;
        }
        return true;
    }
    bool AllInvites(std::map<CharId, PendingInvite>& out) override
    {
        out.clear();
        Q q(db_, (std::string("SELECT ") + kInviteCols + " FROM party_auth_invites").c_str());
        std::vector<PendingInvite> v;
        if (!Invites(q, v)) return false;
        for (const PendingInvite& i : v) out[i.target] = i;
        return true;
    }
    bool AllPresences(std::map<CharId, Presence>& out) override
    {
        out.clear();
        Q q(db_, "SELECT character_id, node, boot, session_gen FROM party_auth_presence");
        int rc;
        while ((rc = q.Step()) == SQLITE_ROW) out[q.I(0)] = Presence{ uint32_t(q.I(1)), U64(q.I(2)), U64(q.I(3)) };
        return rc == SQLITE_DONE;
    }
    bool SetGeneration(PartyId p, uint64_t g) override
    {
        Q q(db_, "UPDATE party_auth_parties SET generation = ?2 WHERE party_id = ?1");
        q.B(1, p).B(2, S64(g));
        return q.Done() && sqlite3_changes(db_) == 1;
    }

    // ---------------- v15 primitives (schema 15). SQLite holds the file write lock since BEGIN IMMEDIATE, so the
    // "lock" statements are plain reads in the same global order (traced for the lock-order checks).
    void Trace(int level, int64_t key, const char* sql) { if (trace) trace(level, key, sql); }
    bool LockCounters(bool exclusive, PaCounters& c) override
    {
        (void)exclusive;
        Trace(6, 1, "SELECT ... FROM party_auth_counters WHERE id = 1");
        return LoadCounters(c);
    }
    bool LockNode(uint64_t node, detail::PaNodeRow& out) override
    {
        out = detail::PaNodeRow{};
        static const char* kSql = "SELECT active_boot, role, registration_epoch FROM registry_nodes WHERE node_id = ?1";
        Trace(1, S64(node), kSql);
        Q q(db_, kSql);
        q.B(1, S64(node));
        int rc = q.Step();
        if (rc == SQLITE_ROW) {
            out.reg = true;
            out.r = v15::RegistryRow{ U64(q.I(0)), uint8_t(q.I(1)), U64(q.I(2)) };
        } else if (rc != SQLITE_DONE) {
            return false;
        }
        Q p(db_, "SELECT authorized_role, enabled FROM registry_node_policy WHERE node_id = ?1");
        p.B(1, S64(node));
        rc = p.Step();
        if (rc == SQLITE_ROW) {
            out.pol = true;
            out.p = v15::PolicyRow{ p.I(1) != 0, uint8_t(p.I(0)) };
        } else if (rc != SQLITE_DONE) {
            return false;
        }
        return true;
    }
    bool LockCharacter(CharId c, bool& exists) override
    {
        static const char* kSql = "SELECT 1 FROM characters WHERE id = ?1";
        Trace(2, c, kSql);
        Q q(db_, kSql);
        q.B(1, c);
        const int rc = q.Step();
        exists = rc == SQLITE_ROW;
        return rc == SQLITE_ROW || rc == SQLITE_DONE;
    }
    static constexpr const char* kLeaseCols = "owner_node, owner_boot, epoch, expires_db_ms, party_epoch, party_end_db_ms";
    bool LeaseQ(const char* sql, CharId c, bool& found, v15::LeaseRow& out)
    {
        found = false;
        Q q(db_, sql);
        q.B(1, c);
        const int rc = q.Step();
        if (rc == SQLITE_DONE) return true;
        if (rc != SQLITE_ROW) return false;
        out = v15::LeaseRow{ U64(q.I(0)), U64(q.I(1)), U64(q.I(2)), q.I(3), U64(q.I(4)), q.I(5) };
        found = true;
        return true;
    }
    bool LockLease(CharId c, bool exclusive, bool& found, v15::LeaseRow& out) override
    {
        static const std::string kSql = std::string("SELECT ") + kLeaseCols + " FROM character_leases WHERE character_id = ?1";
        Trace(3, c, exclusive ? "SELECT ... FROM character_leases (X)" : "SELECT ... FROM character_leases (S)");
        return LeaseQ(kSql.c_str(), c, found, out);
    }
    bool ReadLease(CharId c, bool& found, v15::LeaseRow& out) override
    {
        static const std::string kSql = std::string("SELECT ") + kLeaseCols + " FROM character_leases WHERE character_id = ?1";
        return LeaseQ(kSql.c_str(), c, found, out);
    }
    static constexpr const char* kTicketCols =
        "transfer_id, character_id, state, source_node, source_boot, source_epoch, issued_db_ms, expires_db_ms,"
        " claimed_db_ms, finalize_by_db_ms, ended_db_ms, claim_attempt, claim_node, claim_boot, claim_epoch";
    static bool Blob16(sqlite3_stmt* st, int col, TransferId16& out)
    {
        if (sqlite3_column_type(st, col) == SQLITE_NULL || sqlite3_column_bytes(st, col) != 16) return false;
        std::memcpy(out.data(), sqlite3_column_blob(st, col), 16);
        return true;
    }
    bool ReadTicketRow(Q& q, detail::PaTicket& t)
    {
        t = detail::PaTicket{};
        if (!Blob16(q.Stmt(), 0, t.id)) return false;
        v15::TicketRow& r = t.row;
        r.character = q.I(1);
        r.state = v15::TicketState(q.I(2));
        r.sourceNode = U64(q.I(3)); r.sourceBoot = U64(q.I(4)); r.sourceEpoch = U64(q.I(5));
        r.issuedDbMs = q.I(6); r.expiresDbMs = q.I(7); r.claimedDbMs = q.I(8); r.finalizeByDbMs = q.I(9);
        r.endedDbMs = q.I(10);
        t.hasAttempt = Blob16(q.Stmt(), 11, t.attempt);
        r.claimNode = U64(q.I(12)); r.claimBoot = U64(q.I(13)); r.claimEpoch = U64(q.I(14));
        return true;
    }
    bool LockTickets(CharId c, const TransferId16* exclusive, std::vector<detail::PaTicket>& out) override
    {
        out.clear();
        Trace(4, c, exclusive ? "SELECT ... FROM transfer_tickets (S, one X)" : "SELECT ... FROM transfer_tickets (S)");
        Q q(db_, (std::string("SELECT ") + kTicketCols + " FROM transfer_tickets WHERE character_id = ?1 ORDER BY transfer_id").c_str());
        q.B(1, c);
        int rc;
        while ((rc = q.Step()) == SQLITE_ROW) {
            detail::PaTicket t;
            if (!ReadTicketRow(q, t)) return false;
            out.push_back(t);
        }
        return rc == SQLITE_DONE;
    }
    bool ReadTicket(const TransferId16& id, bool& found, detail::PaTicket& out) override
    {
        found = false;
        Q q(db_, (std::string("SELECT ") + kTicketCols + " FROM transfer_tickets WHERE transfer_id = ?1").c_str());
        q.Bl(1, id.data(), 16);
        const int rc = q.Step();
        if (rc == SQLITE_DONE) return true;
        if (rc != SQLITE_ROW || !ReadTicketRow(q, out)) return false;
        found = true;
        return true;
    }
    static constexpr const char* kPresCols =
        "state, node, boot, lease_epoch, session_gen, presence_seq, offline_since_db_ms, logout_intent";
    static bool ReadPres(Q& q, int o, v15::PresenceRow& p)
    {
        const int64_t st = q.I(o);
        if (st < 0 || st > 3) return false;
        p.state = v15::PresenceState(st);
        p.node = U64(q.I(o + 1)); p.boot = U64(q.I(o + 2)); p.leaseEpoch = U64(q.I(o + 3));
        p.sessionGen = U64(q.I(o + 4)); p.presenceSeq = U64(q.I(o + 5)); p.offlineSinceDbMs = q.I(o + 6);
        p.logoutIntent = q.I(o + 7) != 0;
        return true;
    }
    bool LoadPresenceV15(CharId c, bool& found, v15::PresenceRow& out) override
    {
        found = false;
        Q q(db_, (std::string("SELECT ") + kPresCols + " FROM party_auth_presence WHERE character_id = ?1").c_str());
        q.B(1, c);
        const int rc = q.Step();
        if (rc == SQLITE_DONE) return true;
        if (rc != SQLITE_ROW || !ReadPres(q, 0, out)) return false;
        found = true;
        return true;
    }
    bool SavePresenceV15(CharId c, const v15::PresenceRow& p) override
    {
        Q q(db_, "INSERT INTO party_auth_presence(character_id, state, node, boot, lease_epoch, session_gen, presence_seq,"
                 " offline_since_db_ms, logout_intent) VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9)"
                 " ON CONFLICT(character_id) DO UPDATE SET state = excluded.state, node = excluded.node,"
                 " boot = excluded.boot, lease_epoch = excluded.lease_epoch, session_gen = excluded.session_gen,"
                 " presence_seq = excluded.presence_seq, offline_since_db_ms = excluded.offline_since_db_ms,"
                 " logout_intent = excluded.logout_intent");
        q.B(1, c).B(2, int64_t(p.state)).B(3, S64(p.node)).B(4, S64(p.boot)).B(5, S64(p.leaseEpoch))
            .B(6, S64(p.sessionGen)).B(7, S64(p.presenceSeq)).B(8, p.offlineSinceDbMs).B(9, p.logoutIntent ? 1 : 0);
        return One(q);
    }
    bool LoadPending(PartyId p, bool& pending) override
    {
        Q q(db_, "SELECT pending_election FROM party_auth_parties WHERE party_id = ?1");
        q.B(1, p);
        const int rc = q.Step();
        pending = rc == SQLITE_ROW && q.I(0) != 0;
        return rc == SQLITE_ROW || rc == SQLITE_DONE;
    }
    bool UpdatePartyV15(PartyId p, uint64_t expectedGen, const Party& x, bool pending) override
    {
        Q q(db_, "UPDATE party_auth_parties SET generation = ?3, pending_election = ?4 WHERE party_id = ?1 AND generation = ?2");
        q.B(1, p).B(2, S64(expectedGen)).B(3, S64(x.generation)).B(4, pending ? 1 : 0);
        if (!One(q)) return false;
        return DeleteMembers(p) && InsertMembers(p, x);
    }
    bool DeletePartyInvites(PartyId p, std::vector<PendingInvite>& out) override
    {
        Q q(db_, (std::string("SELECT ") + kInviteCols + " FROM party_auth_invites WHERE party_id = ?1 ORDER BY target_id").c_str());
        q.B(1, p);
        if (!Invites(q, out)) return false;
        for (const PendingInvite& i : out) if (!DeleteInvite(i.target)) return false;
        return true;
    }
    bool WriteLeaseMarker(CharId c, const v15::LeaseRow& e, uint64_t partyEpoch) override
    {
        Q q(db_, "UPDATE character_leases SET party_epoch = ?7, party_end_db_ms = 0 WHERE character_id = ?1"
                 " AND owner_node = ?2 AND owner_boot = ?3 AND epoch = ?4 AND expires_db_ms = ?5 AND party_epoch = ?6"
                 " AND party_end_db_ms = ?8");
        q.B(1, c).B(2, S64(e.ownerNode)).B(3, S64(e.ownerBoot)).B(4, S64(e.epoch)).B(5, e.expiresDbMs)
            .B(6, S64(e.partyEpoch)).B(7, S64(partyEpoch)).B(8, e.partyEndDbMs);
        return One(q);
    }
    bool RevokeLeaseW1(CharId c, uint64_t node, uint64_t boot, uint64_t epoch, int64_t now) override
    {
        Q q(db_, "UPDATE character_leases SET party_end_db_ms = CASE WHEN party_epoch <> 0 AND epoch = party_epoch"
                 " AND party_end_db_ms = 0 AND expires_db_ms > 0 THEN MIN(expires_db_ms, ?5) ELSE party_end_db_ms END,"
                 " expires_db_ms = 0 WHERE character_id = ?1 AND owner_node = ?2 AND owner_boot = ?3 AND epoch = ?4");
        q.B(1, c).B(2, S64(node)).B(3, S64(boot)).B(4, S64(epoch)).B(5, now);
        return One(q);
    }
    bool FinalizeTicket(const TransferId16& id, int64_t ended) override
    {
        Q q(db_, "UPDATE transfer_tickets SET state = 2, ended_db_ms = ?2 WHERE transfer_id = ?1 AND state = 1");
        q.Bl(1, id.data(), 16).B(2, ended);
        return One(q);
    }
    bool SweepCandidates(int64_t now, int64_t dueOrigin, CharId after, CharId upTo, uint32_t limit,
                         std::vector<std::pair<CharId, v15::PresenceRow>>& out) override
    {
        out.clear();
        Q q(db_, "SELECT p.character_id, p.state, p.node, p.boot, p.lease_epoch, p.session_gen, p.presence_seq,"
                 " p.offline_since_db_ms, p.logout_intent FROM party_auth_presence p"
                 " LEFT JOIN character_leases l ON l.character_id = p.character_id"
                 " WHERE p.character_id > ?3 AND p.character_id <= ?4 AND ("
                 "  (p.state IN (2, 3) AND (p.offline_since_db_ms <= ?5"
                 "   OR NOT EXISTS (SELECT 1 FROM party_auth_members m WHERE m.character_id = p.character_id)))"
                 "  OR (p.state = 1 AND (p.logout_intent = 1 OR ((l.character_id IS NULL"
                 "  OR l.owner_node <> p.node OR l.owner_boot <> p.boot OR l.epoch <> p.lease_epoch"
                 "  OR l.expires_db_ms <= ?1)"
                 "   AND NOT ((SELECT COUNT(*) FROM transfer_tickets t WHERE t.character_id = p.character_id AND t.source_node = p.node AND t.source_boot = p.boot AND t.source_epoch = p.lease_epoch) = 1"
                 "    AND EXISTS (SELECT 1 FROM transfer_tickets t WHERE t.character_id = p.character_id AND t.source_node = p.node AND t.source_boot = p.boot AND t.source_epoch = p.lease_epoch"
                 "     AND t.state IN (0, 1) AND ?1 < CASE WHEN t.state = 1 THEN t.finalize_by_db_ms ELSE t.expires_db_ms END))))))"
                 " ORDER BY p.character_id LIMIT ?2");
        q.B(1, now).B(2, int64_t(limit)).B(3, int64_t(after)).B(4, int64_t(upTo)).B(5, dueOrigin);
        int rc;
        while ((rc = q.Step()) == SQLITE_ROW) {
            v15::PresenceRow p;
            if (!ReadPres(q, 1, p)) return false;
            out.emplace_back(q.I(0), p);
        }
        return rc == SQLITE_DONE;
    }
    bool SnapshotV15(v15::State& s) override
    {
        s = v15::State{};
        int rc;
        { Q q(db_, "SELECT node_id, active_boot, role, registration_epoch FROM registry_nodes");
          while ((rc = q.Step()) == SQLITE_ROW) s.registry[U64(q.I(0))] = v15::RegistryRow{ U64(q.I(1)), uint8_t(q.I(2)), U64(q.I(3)) };
          if (rc != SQLITE_DONE) return false; }
        { Q q(db_, "SELECT node_id, authorized_role, enabled FROM registry_node_policy");
          while ((rc = q.Step()) == SQLITE_ROW) s.policy[U64(q.I(0))] = v15::PolicyRow{ q.I(2) != 0, uint8_t(q.I(1)) };
          if (rc != SQLITE_DONE) return false; }
        { Q q(db_, "SELECT id FROM characters");
          while ((rc = q.Step()) == SQLITE_ROW) s.characters.insert(q.I(0));
          if (rc != SQLITE_DONE) return false; }
        { Q q(db_, (std::string("SELECT character_id, ") + kLeaseCols + " FROM character_leases").c_str());
          while ((rc = q.Step()) == SQLITE_ROW)
              s.leases[q.I(0)] = v15::LeaseRow{ U64(q.I(1)), U64(q.I(2)), U64(q.I(3)), q.I(4), U64(q.I(5)), q.I(6) };
          if (rc != SQLITE_DONE) return false; }
        { Q q(db_, (std::string("SELECT character_id, ") + kPresCols + " FROM party_auth_presence").c_str());
          while ((rc = q.Step()) == SQLITE_ROW) { v15::PresenceRow p; if (!ReadPres(q, 1, p)) return false; s.presence[q.I(0)] = p; }
          if (rc != SQLITE_DONE) return false; }
        { Q q(db_, (std::string("SELECT ") + kTicketCols + " FROM transfer_tickets").c_str());
          while ((rc = q.Step()) == SQLITE_ROW) {
              detail::PaTicket t;
              if (!ReadTicketRow(q, t)) return false;
              uint64_t key = 0, att = 0;
              if (!detail::FixtureKey(t.id, key)) return false;
              if (t.hasAttempt && !detail::FixtureKey(t.attempt, att)) return false;
              t.row.claimAttempt = att;
              s.tickets[key] = t.row;
          }
          if (rc != SQLITE_DONE) return false; }
        std::map<PartyId, Party> parties;
        if (!AllParties(parties)) return false;
        for (auto& kv : parties) {
            bool pend = false;
            if (!LoadPending(kv.first, pend)) return false;
            s.parties[kv.first] = v15::PartyRow{ kv.second, pend };
            for (const Member& m : kv.second.members) s.memberOf[m.id] = kv.first;
        }
        if (!AllInvites(s.invites)) return false;
        { Q q(db_, "SELECT actor_id, presence_seq, high_water FROM party_auth_sessions");
          while ((rc = q.Step()) == SQLITE_ROW) s.dedupe[q.I(0)][U64(q.I(1))].highWater = U64(q.I(2));
          if (rc != SQLITE_DONE) return false; }
        { Q q(db_, "SELECT actor_id, presence_seq, request_id FROM party_auth_requests");
          std::vector<RequestIdentity> rqs;
          while ((rc = q.Step()) == SQLITE_ROW) rqs.push_back(RequestIdentity{ q.I(0), U64(q.I(1)), U64(q.I(2)) });
          if (rc != SQLITE_DONE) return false;
          for (const RequestIdentity& rq : rqs) {
              bool f = false;
              PaDedupeRow row;
              if (!FindRequest(rq, f, row) || !f) return false;
              s.dedupe[rq.actor][rq.sessionGeneration].entries[rq.requestId] = v15::DedupeEntry{ row.body, row.outcome };
          } }
        PaCounters c;
        if (!LoadCounters(c)) return false;
        s.nextPartyId = c.nextParty;
        s.nextInviteId = c.nextInvite;
        s.nextEpoch = c.nextEpoch;
        return true;
    }

private:
    sqlite3* db_;
    bool active_ = false;
};

}  // namespace

std::unique_ptr<detail::PartyTx> PartyAuthorityStore::BeginTx(bool write)
{
    auto t = std::make_unique<SqlTx>(db_.Handle(), write);
    if (!t->begun()) return nullptr;  // TxOwnershipLost() tells the engine whether this is OwnershipLost
    return t;
}

bool PartyAuthorityStore::TxOwnershipLost() const { return db_.OwnershipLost(); }

}  // namespace mmo::store
