// SQLite backend of the party authority store (owner: Claude lane). See PartyAuthorityStore.h.
#include "PartyAuthorityStore.h"

#include "sqlite3.h"

namespace mmo::store {

using namespace mmo::core::partyauth;
using detail::PaCounters;
using detail::PaDedupeRow;
using detail::S64;
using detail::U64;

namespace {

class Q {
public:
    Q(sqlite3* db, const char* sql) { if (sqlite3_prepare_v2(db, sql, -1, &s_, nullptr) != SQLITE_OK) s_ = nullptr; }
    ~Q() { sqlite3_finalize(s_); }
    Q(const Q&) = delete;
    Q& operator=(const Q&) = delete;
    bool ok() const { return s_ != nullptr; }
    Q& B(int i, int64_t v) { if (s_) sqlite3_bind_int64(s_, i, v); return *this; }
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
bool ValidResult(int64_t v) { return v >= int64_t(Result::Ok) && v <= int64_t(Result::SessionMismatch); }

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
        Q q(db_, "INSERT INTO party_auth_presence(character_id, node, boot, session_gen) VALUES(?1, ?2, ?3, ?4)"
                 " ON CONFLICT(character_id) DO UPDATE SET node = excluded.node, boot = excluded.boot,"
                 " session_gen = excluded.session_gen");
        q.B(1, id).B(2, int64_t(p.node)).B(3, S64(p.boot)).B(4, S64(p.sessionGeneration));
        return One(q);  // an upsert affects exactly 1 row (insert or update)
    }
    bool FindRequest(const RequestIdentity& rq, bool& found, PaDedupeRow& out) override
    {
        found = false;
        Q q(db_, "SELECT op, target, invite_id, expected_gen, result, party_id, generation, out_invite_id, epoch, dropped"
                 " FROM party_auth_requests WHERE actor_id = ?1 AND session_gen = ?2 AND request_id = ?3");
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
        Q q(db_, "SELECT high_water FROM party_auth_sessions WHERE actor_id = ?1 AND session_gen = ?2");
        q.B(1, actor).B(2, S64(session));
        const int rc = q.Step();
        if (rc == SQLITE_ROW) out = U64(q.I(0));
        return rc == SQLITE_ROW || rc == SQLITE_DONE;
    }
    bool SaveRequest(const RequestIdentity& rq, const PaDedupeRow& row) override
    {
        Q s(db_, "INSERT INTO party_auth_sessions(actor_id, session_gen, high_water) VALUES(?1, ?2, ?3)"
                 " ON CONFLICT(actor_id, session_gen) DO UPDATE SET high_water = excluded.high_water");
        s.B(1, rq.actor).B(2, S64(rq.sessionGeneration)).B(3, S64(rq.requestId));
        if (!One(s)) return false;  // upsert: exactly 1 row
        Q q(db_, "INSERT INTO party_auth_requests(actor_id, session_gen, request_id, op, target, invite_id, expected_gen,"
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
        Q q(db_, "SELECT request_id FROM party_auth_requests WHERE actor_id = ?1 AND session_gen = ?2");
        q.B(1, actor).B(2, S64(session));
        int rc;
        while ((rc = q.Step()) == SQLITE_ROW) out.push_back(U64(q.I(0)));
        return rc == SQLITE_DONE;
    }
    bool DeleteRequest(CharId actor, uint64_t session, uint64_t requestId) override
    {
        Q q(db_, "DELETE FROM party_auth_requests WHERE actor_id = ?1 AND session_gen = ?2 AND request_id = ?3");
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
            const std::string where = std::string(" FROM ") + t + " WHERE actor_id = ?1 AND session_gen NOT IN (?2, ?3)";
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

private:
    sqlite3* db_;
    bool active_ = false;
};

}  // namespace

std::unique_ptr<detail::PartyTx> PartyAuthorityStore::BeginTx(bool write)
{
    auto t = std::make_unique<SqlTx>(db_.Handle(), write);
    if (!t->begun()) return nullptr;
    return t;
}

}  // namespace mmo::store
