// PostgreSQL backend of the party authority store (owner: Claude lane). See PgPartyAuthorityStore.h.
#include "PgPartyAuthorityStore.h"
#include "PgWorldStore.h"  // ApplyPgSchema

#include <cstring>

namespace mmo::store {

using namespace mmo::core::partyauth;
using detail::PaCounters;
using detail::PaDedupeRow;
using detail::S64;
using detail::U64;
using pg::Param;
namespace v15 = partyauth::v15;

namespace {

bool ValidOp(int64_t v) { return v >= int64_t(Op::Create) && v <= int64_t(Op::Delegate); }
bool ValidResult(int64_t v) { return (v >= int64_t(Result::Ok) && v <= int64_t(Result::SessionMismatch)) || v == 34 || v == 35; }

constexpr const char* kInviteCols = "target_id, invite_id, inviter_id, party_id, expires_ms";
PendingInvite ReadInvite(const pg::Result& r, int i)
{
    return PendingInvite{ U64(r.I(i, 1)), r.I(i, 2), r.I(i, 0), r.I(i, 3), r.I(i, 4) };
}
Param I(int64_t v) { return Param::I(v); }
Param U(uint64_t v) { return Param::I(S64(v)); }

class PgTx final : public detail::PartyTx {
public:
    // v15 (R5.1 s8.2): the constructor takes NO row lock. Writers take party_auth_counters (L6) explicitly through
    // LockCounters, after their L1-L4 rows. Readers run REPEATABLE READ READ ONLY (the RR fence protocol when capped).
    PgTx(pg::Conn& c, bool write) : c_(c), t_(c, write ? pg::Iso::Default : pg::Iso::RepeatableReadReadOnly)
    {
        ok_ = t_.begun();
    }
    bool begun() const { return ok_; }
    bool Commit() override { return t_.Commit(); }
    bool NowMs(int64_t& out) override
    {
        auto r = c_.Exec("SELECT (extract(epoch from clock_timestamp()) * 1000)::bigint");
        if (!r.Ok() || r.Rows() != 1) return false;
        out = r.I(0, 0);
        return true;
    }
    bool LoadCounters(PaCounters& c) override
    {
        auto r = c_.Exec("SELECT next_party_id, next_invite_id, next_epoch FROM party_auth_counters WHERE id = 1");
        if (!r.Ok() || r.Rows() != 1) return false;
        c.nextParty = r.I(0, 0); c.nextInvite = U64(r.I(0, 1)); c.nextEpoch = U64(r.I(0, 2));
        return true;
    }
    // A mandatory write: the statement succeeded AND its command-tuples count is exactly n (a BEFORE ROW trigger
    // returning NULL silently skips the row and must surface as Io, never as success).
    static bool Exact(const pg::Result& r, int64_t n = 1) { return r.Ok() && int64_t(r.Affected()) == n; }
    bool SaveCounters(const PaCounters& c) override
    {
        auto r = c_.Exec("UPDATE party_auth_counters SET next_party_id = $1, next_invite_id = $2, next_epoch = $3 WHERE id = 1",
                         {I(c.nextParty), U(c.nextInvite), U(c.nextEpoch)});
        return r.Ok() && r.Affected() == 1;
    }
    bool PartyOf(CharId id, PartyId& out) override
    {
        auto r = c_.Exec("SELECT party_id FROM party_auth_members WHERE character_id = $1", {I(id)});
        if (!r.Ok()) return false;
        out = r.Rows() == 1 ? r.I(0, 0) : 0;
        return true;
    }
    bool LoadParty(PartyId p, bool& found, Party& out) override
    {
        found = false;
        out = Party{};
        auto r = c_.Exec("SELECT generation FROM party_auth_parties WHERE party_id = $1", {I(p)});
        if (!r.Ok()) return false;
        if (r.Rows() == 0) return true;
        out.generation = U64(r.I(0, 0));
        auto m = c_.Exec("SELECT character_id, epoch FROM party_auth_members WHERE party_id = $1 ORDER BY pos", {I(p)});
        if (!m.Ok() || m.Rows() == 0) return false;  // a party row without members is corrupt
        for (int i = 0; i < m.Rows(); i++) out.members.push_back(Member{ m.I(i, 0), U64(m.I(i, 1)) });
        found = true;
        return true;
    }
    bool InsertMembers(PartyId p, const Party& x)
    {
        for (std::size_t i = 0; i < x.members.size(); i++) {
            auto r = c_.Exec("INSERT INTO party_auth_members(character_id, party_id, pos, epoch) VALUES($1, $2, $3, $4)",
                             {I(x.members[i].id), I(p), I(int64_t(i)), U(x.members[i].epoch)});
            if (!Exact(r)) return false;
        }
        return true;
    }
    bool InsertParty(PartyId p, const Party& x) override
    {
        auto r = c_.Exec("INSERT INTO party_auth_parties(party_id, generation) VALUES($1, $2)", {I(p), U(x.generation)});
        return Exact(r) && InsertMembers(p, x);
    }
    // Deletes every member row of p: exactly the counted rows (>= 1, a party always has members) must go.
    bool DeleteMembers(PartyId p)
    {
        uint64_t n = 0;
        if (!Count("SELECT COUNT(*) FROM party_auth_members WHERE party_id = $1", n, {I(p)}) || n == 0) return false;
        return Exact(c_.Exec("DELETE FROM party_auth_members WHERE party_id = $1", {I(p)}), int64_t(n));
    }
    bool UpdateParty(PartyId p, uint64_t expectedGen, const Party& x) override
    {
        auto r = c_.Exec("UPDATE party_auth_parties SET generation = $3 WHERE party_id = $1 AND generation = $2",
                         {I(p), U(expectedGen), U(x.generation)});
        if (!r.Ok() || r.Affected() != 1) return false;
        return DeleteMembers(p) && InsertMembers(p, x);
    }
    bool DeleteParty(PartyId p, uint64_t expectedGen) override
    {
        if (!DeleteMembers(p)) return false;
        auto r = c_.Exec("DELETE FROM party_auth_parties WHERE party_id = $1 AND generation = $2", {I(p), U(expectedGen)});
        return r.Ok() && r.Affected() == 1;
    }
    bool Count(const std::string& sql, uint64_t& out, const std::vector<Param>& params = {})
    {
        auto r = c_.Exec(sql, params);
        if (!r.Ok() || r.Rows() != 1) return false;
        out = U64(r.I(0, 0));
        return true;
    }
    bool CountParties(uint64_t& out) override { return Count("SELECT COUNT(*) FROM party_auth_parties", out); }
    bool InviteFor(CharId target, bool& found, PendingInvite& out) override
    {
        found = false;
        auto r = c_.Exec(std::string("SELECT ") + kInviteCols + " FROM party_auth_invites WHERE target_id = $1", {I(target)});
        if (!r.Ok()) return false;
        if (r.Rows() == 1) { out = ReadInvite(r, 0); found = true; }
        return true;
    }
    bool InsertInvite(const PendingInvite& v) override
    {
        return Exact(c_.Exec("INSERT INTO party_auth_invites(target_id, invite_id, inviter_id, party_id, expires_ms)"
                             " VALUES($1, $2, $3, $4, $5)",
                             {I(v.target), U(v.inviteId), I(v.inviter), I(v.party), I(v.expiresAtMs)}));
    }
    bool DeleteInvite(CharId target) override
    {
        auto r = c_.Exec("DELETE FROM party_auth_invites WHERE target_id = $1", {I(target)});
        return r.Ok() && r.Affected() == 1;
    }
    bool CountInvites(uint64_t& out) override { return Count("SELECT COUNT(*) FROM party_auth_invites", out); }
    bool CountLiveInvites(int64_t now, uint64_t& out) override
    {
        return Count("SELECT COUNT(*) FROM party_auth_invites WHERE expires_ms > $1", out, {I(now)});
    }
    static bool Invites(const pg::Result& r, std::vector<PendingInvite>& out)
    {
        out.clear();
        if (!r.Ok()) return false;
        for (int i = 0; i < r.Rows(); i++) out.push_back(ReadInvite(r, i));
        return true;
    }
    bool ExpiredInvites(int64_t now, std::vector<PendingInvite>& out) override
    {
        return Invites(c_.Exec(std::string("SELECT ") + kInviteCols +
                               " FROM party_auth_invites WHERE expires_ms <= $1 ORDER BY target_id", {I(now)}), out);
    }
    bool BrokenInvites(PartyId p, CharId joined, std::vector<PendingInvite>& out) override
    {
        return Invites(c_.Exec("SELECT i.target_id, i.invite_id, i.inviter_id, i.party_id, i.expires_ms FROM party_auth_invites i"
                               " WHERE (i.party_id = $1 OR i.target_id = $2) AND (i.target_id = i.inviter_id"
                               "  OR NOT EXISTS (SELECT 1 FROM party_auth_members l WHERE l.party_id = i.party_id AND l.pos = 0"
                               "                 AND l.character_id = i.inviter_id)"
                               "  OR EXISTS (SELECT 1 FROM party_auth_members t WHERE t.character_id = i.target_id))"
                               " ORDER BY i.target_id", {I(p), I(joined)}), out);
    }
    bool LoadPresence(CharId id, bool& found, Presence& out) override
    {
        found = false;
        auto r = c_.Exec("SELECT node, boot, session_gen FROM party_auth_presence WHERE character_id = $1", {I(id)});
        if (!r.Ok()) return false;
        if (r.Rows() == 1) { out = Presence{ uint32_t(r.I(0, 0)), U64(r.I(0, 1)), U64(r.I(0, 2)) }; found = true; }
        return true;
    }
    bool SavePresence(CharId id, const Presence& p) override
    {
        // An upsert affects exactly 1 row (insert or update).
        // v14 fixture row on the v15 schema: online, presence_seq = session_gen, placeholder lease_epoch 1.
        return Exact(c_.Exec("INSERT INTO party_auth_presence(character_id, state, node, boot, lease_epoch, session_gen,"
                             " presence_seq) VALUES($1, 1, $2, $3, 1, $4, $4)"
                             " ON CONFLICT (character_id) DO UPDATE SET state = 1, node = EXCLUDED.node, boot = EXCLUDED.boot,"
                             " lease_epoch = 1, session_gen = EXCLUDED.session_gen, presence_seq = EXCLUDED.presence_seq,"
                             " offline_since_db_ms = 0, logout_intent = 0",
                             {I(id), I(int64_t(p.node)), U(p.boot), U(p.sessionGeneration)}));
    }
    bool FindRequest(const RequestIdentity& rq, bool& found, PaDedupeRow& out) override
    {
        found = false;
        auto r = c_.Exec("SELECT op, target, invite_id, expected_gen, result, party_id, generation, out_invite_id, epoch, dropped"
                         " FROM party_auth_requests WHERE actor_id = $1 AND presence_seq = $2 AND request_id = $3",
                         {I(rq.actor), U(rq.sessionGeneration), U(rq.requestId)});
        if (!r.Ok()) return false;
        if (r.Rows() == 0) return true;
        if (!ValidOp(r.I(0, 0)) || !ValidResult(r.I(0, 4))) return false;
        out = PaDedupeRow{};
        out.body = RequestBody{ Op(r.I(0, 0)), r.I(0, 1), U64(r.I(0, 2)), U64(r.I(0, 3)) };
        out.outcome.result = Result(r.I(0, 4));
        out.outcome.party = r.I(0, 5);
        out.outcome.generation = U64(r.I(0, 6));
        out.outcome.inviteId = U64(r.I(0, 7));
        out.outcome.epoch = U64(r.I(0, 8));
        if (!detail::DecodeDropped(r.Text(0, 9), out.outcome.droppedInvites)) return false;
        found = true;
        return true;
    }
    bool HighWater(CharId actor, uint64_t session, uint64_t& out) override
    {
        out = 0;
        auto r = c_.Exec("SELECT high_water FROM party_auth_sessions WHERE actor_id = $1 AND presence_seq = $2",
                         {I(actor), U(session)});
        if (!r.Ok()) return false;
        if (r.Rows() == 1) out = U64(r.I(0, 0));
        return true;
    }
    bool SaveRequest(const RequestIdentity& rq, const PaDedupeRow& row) override
    {
        if (!Exact(c_.Exec("INSERT INTO party_auth_sessions(actor_id, presence_seq, high_water) VALUES($1, $2, $3)"
                           " ON CONFLICT (actor_id, presence_seq) DO UPDATE SET high_water = EXCLUDED.high_water",
                           {I(rq.actor), U(rq.sessionGeneration), U(rq.requestId)})))
            return false;  // upsert: exactly 1 row
        const Outcome& o = row.outcome;
        return Exact(c_.Exec("INSERT INTO party_auth_requests(actor_id, presence_seq, request_id, op, target, invite_id, expected_gen,"
                       " result, party_id, generation, out_invite_id, epoch, dropped)"
                       " VALUES($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13)",
                       {I(rq.actor), U(rq.sessionGeneration), U(rq.requestId), I(int64_t(row.body.op)), I(row.body.target),
                        U(row.body.inviteId), U(row.body.expectedGeneration), I(int64_t(o.result)), I(o.party),
                        U(o.generation), U(o.inviteId), U(o.epoch), Param::T(detail::EncodeDropped(o.droppedInvites))}));
    }
    bool RequestIds(CharId actor, uint64_t session, std::vector<uint64_t>& out) override
    {
        out.clear();
        auto r = c_.Exec("SELECT request_id FROM party_auth_requests WHERE actor_id = $1 AND presence_seq = $2",
                         {I(actor), U(session)});
        if (!r.Ok()) return false;
        for (int i = 0; i < r.Rows(); i++) out.push_back(U64(r.I(i, 0)));
        return true;
    }
    bool DeleteRequest(CharId actor, uint64_t session, uint64_t requestId) override
    {
        auto r = c_.Exec("DELETE FROM party_auth_requests WHERE actor_id = $1 AND presence_seq = $2 AND request_id = $3",
                         {I(actor), U(session), U(requestId)});
        return r.Ok() && r.Affected() == 1;
    }
    // Deletes the obsolete sessions' request and session rows of actor: each DELETE must remove exactly the rows
    // counted before it (a silently skipped row is a failure), and afterwards no row of actor may remain outside
    // {keepA, keepB}. Any failure rolls the whole transaction back.
    bool RetainSessions(CharId actor, uint64_t keepA, uint64_t keepB) override
    {
        static const char* const kTables[] = { "party_auth_requests", "party_auth_sessions" };
        const std::vector<Param> args{ I(actor), U(keepA), U(keepB) };
        for (const char* t : kTables) {
            const std::string where = std::string(" FROM ") + t + " WHERE actor_id = $1 AND presence_seq NOT IN ($2, $3)";
            uint64_t n = 0, left = 1;
            if (!Count("SELECT COUNT(*)" + where, n, args)) return false;
            if (!Exact(c_.Exec("DELETE" + where, args), int64_t(n))) return false;
            if (!Count("SELECT COUNT(*)" + where, left, args) || left != 0) return false;
        }
        return true;
    }
    bool DedupeCounts(CharId actor, DedupeStats& out) override
    {
        uint64_t a = 0, b = 0;
        if (!Count("SELECT COUNT(*) FROM party_auth_requests WHERE actor_id = $1", a, {I(actor)}) ||
            !Count("SELECT COUNT(*) FROM party_auth_sessions WHERE actor_id = $1", b, {I(actor)}))
            return false;
        out.entries = std::size_t(a);
        out.sessions = std::size_t(b);
        return true;
    }
    bool AllParties(std::map<PartyId, Party>& out) override
    {
        out.clear();
        auto p = c_.Exec("SELECT party_id, generation FROM party_auth_parties");
        auto m = c_.Exec("SELECT party_id, character_id, epoch FROM party_auth_members ORDER BY party_id, pos");
        if (!p.Ok() || !m.Ok()) return false;
        for (int i = 0; i < p.Rows(); i++) out[p.I(i, 0)].generation = U64(p.I(i, 1));
        for (int i = 0; i < m.Rows(); i++) {
            auto it = out.find(m.I(i, 0));
            if (it == out.end()) return false;
            it->second.members.push_back(Member{ m.I(i, 1), U64(m.I(i, 2)) });
        }
        for (auto& kv : out) if (kv.second.members.empty()) return false;
        return true;
    }
    bool AllInvites(std::map<CharId, PendingInvite>& out) override
    {
        out.clear();
        std::vector<PendingInvite> v;
        if (!Invites(c_.Exec(std::string("SELECT ") + kInviteCols + " FROM party_auth_invites"), v)) return false;
        for (const PendingInvite& i : v) out[i.target] = i;
        return true;
    }
    bool AllPresences(std::map<CharId, Presence>& out) override
    {
        out.clear();
        auto r = c_.Exec("SELECT character_id, node, boot, session_gen FROM party_auth_presence");
        if (!r.Ok()) return false;
        for (int i = 0; i < r.Rows(); i++) out[r.I(i, 0)] = Presence{ uint32_t(r.I(i, 1)), U64(r.I(i, 2)), U64(r.I(i, 3)) };
        return true;
    }
    bool SetGeneration(PartyId p, uint64_t g) override
    {
        auto r = c_.Exec("UPDATE party_auth_parties SET generation = $2 WHERE party_id = $1", {I(p), U(g)});
        return r.Ok() && r.Affected() == 1;
    }

    // ---------------- v15 primitives (schema 15): row locks in the R5.1 s8 global order.
    void Trace(int level, int64_t key, const std::string& sql) { if (trace) trace(level, key, sql); }
    bool LockCounters(bool exclusive, PaCounters& c) override
    {
        const std::string sql = std::string("SELECT next_party_id, next_invite_id, next_epoch FROM party_auth_counters"
                                            " WHERE id = 1 FOR ") + (exclusive ? "UPDATE" : "SHARE");
        Trace(6, 1, sql);
        auto r = c_.Exec(sql);
        if (!r.Ok() || r.Rows() != 1) return false;
        c.nextParty = r.I(0, 0); c.nextInvite = U64(r.I(0, 1)); c.nextEpoch = U64(r.I(0, 2));
        return true;
    }
    bool LockNode(uint64_t node, detail::PaNodeRow& out) override
    {
        out = detail::PaNodeRow{};
        static const std::string kSql =
            "SELECT active_boot, role, registration_epoch FROM registry_nodes WHERE node_id = $1 FOR SHARE";
        Trace(1, S64(node), kSql);
        auto r = c_.Exec(kSql, {U(node)});
        if (!r.Ok()) return false;
        if (r.Rows() == 1) { out.reg = true; out.r = v15::RegistryRow{ U64(r.I(0, 0)), uint8_t(r.I(0, 1)), U64(r.I(0, 2)) }; }
        auto p = c_.Exec("SELECT authorized_role, enabled FROM registry_node_policy WHERE node_id = $1", {U(node)});
        if (!p.Ok()) return false;
        if (p.Rows() == 1) { out.pol = true; out.p = v15::PolicyRow{ p.Text(0, 1) == "t", uint8_t(p.I(0, 0)) }; }
        return true;
    }
    bool LockCharacter(CharId c, bool& exists) override
    {
        const std::string kSql = charLockExclusiveForTests ? "SELECT 1 FROM characters WHERE id = $1 FOR UPDATE"
                                                           : "SELECT 1 FROM characters WHERE id = $1 FOR SHARE";  // N-X
        Trace(2, c, kSql);
        auto r = c_.Exec(kSql, {I(c)});
        if (!r.Ok()) return false;
        exists = r.Rows() == 1;
        return true;
    }
    static constexpr const char* kLeaseCols = "owner_node, owner_boot, epoch, expires_db_ms, party_epoch, party_end_db_ms";
    bool LeaseQ(const std::string& sql, CharId c, bool& found, v15::LeaseRow& out)
    {
        found = false;
        auto r = c_.Exec(sql, {I(c)});
        if (!r.Ok()) return false;
        if (r.Rows() == 1) {
            out = v15::LeaseRow{ U64(r.I(0, 0)), U64(r.I(0, 1)), U64(r.I(0, 2)), r.I(0, 3), U64(r.I(0, 4)), r.I(0, 5) };
            found = true;
        }
        return true;
    }
    bool LockLease(CharId c, bool exclusive, bool& found, v15::LeaseRow& out) override
    {
        const std::string sql = std::string("SELECT ") + kLeaseCols + " FROM character_leases WHERE character_id = $1 FOR " +
                                (exclusive ? "UPDATE" : "SHARE");
        Trace(3, c, sql);
        return LeaseQ(sql, c, found, out);
    }
    bool ReadLease(CharId c, bool& found, v15::LeaseRow& out) override
    {
        return LeaseQ(std::string("SELECT ") + kLeaseCols + " FROM character_leases WHERE character_id = $1", c, found, out);
    }
    static constexpr const char* kTicketCols =
        "transfer_id, character_id, state, source_node, source_boot, source_epoch, issued_db_ms, expires_db_ms,"
        " claimed_db_ms, finalize_by_db_ms, ended_db_ms, claim_attempt, claim_node, claim_boot, claim_epoch";
    static bool Bytes16(const pg::Result& r, int row, int col, TransferId16& out)
    {
        if (r.IsNull(row, col)) return false;
        const std::string b = r.Bytea(row, col);
        if (b.size() != 16) return false;
        std::memcpy(out.data(), b.data(), 16);
        return true;
    }
    static Param B16(const TransferId16& v) { return Param::B(std::string(reinterpret_cast<const char*>(v.data()), 16)); }
    static bool ReadTicketRow(const pg::Result& r, int i, detail::PaTicket& t)
    {
        t = detail::PaTicket{};
        if (!Bytes16(r, i, 0, t.id)) return false;
        v15::TicketRow& x = t.row;
        x.character = r.I(i, 1);
        x.state = v15::TicketState(r.I(i, 2));
        x.sourceNode = U64(r.I(i, 3)); x.sourceBoot = U64(r.I(i, 4)); x.sourceEpoch = U64(r.I(i, 5));
        x.issuedDbMs = r.I(i, 6); x.expiresDbMs = r.I(i, 7); x.claimedDbMs = r.I(i, 8); x.finalizeByDbMs = r.I(i, 9);
        x.endedDbMs = r.I(i, 10);
        t.hasAttempt = Bytes16(r, i, 11, t.attempt);
        x.claimNode = U64(r.I(i, 12)); x.claimBoot = U64(r.I(i, 13)); x.claimEpoch = U64(r.I(i, 14));
        return true;
    }
    bool TicketsQ(const std::string& sql, const std::vector<Param>& p, std::vector<detail::PaTicket>& out)
    {
        auto r = c_.Exec(sql, p);
        if (!r.Ok()) return false;
        for (int i = 0; i < r.Rows(); i++) {
            detail::PaTicket t;
            if (!ReadTicketRow(r, i, t)) return false;
            out.push_back(t);
        }
        return true;
    }
    // L4: (character_id, transfer_id) order; each row once in its final mode (the finalize ticket FOR UPDATE).
    bool LockTickets(CharId c, const TransferId16* x, std::vector<detail::PaTicket>& out) override
    {
        out.clear();
        const std::string base = std::string("SELECT ") + kTicketCols + " FROM transfer_tickets WHERE character_id = $1";
        if (!x) {
            const std::string sql = base + " ORDER BY transfer_id FOR SHARE";
            Trace(4, c, sql);
            return TicketsQ(sql, {I(c)}, out);
        }
        const std::string a = base + " AND transfer_id < $2 ORDER BY transfer_id FOR SHARE";
        const std::string b = base + " AND transfer_id = $2 FOR UPDATE";
        const std::string d = base + " AND transfer_id > $2 ORDER BY transfer_id FOR SHARE";
        Trace(4, c, a);
        if (!TicketsQ(a, {I(c), B16(*x)}, out)) return false;
        Trace(4, c, b);
        if (!TicketsQ(b, {I(c), B16(*x)}, out)) return false;
        Trace(4, c, d);
        return TicketsQ(d, {I(c), B16(*x)}, out);
    }
    bool ReadTicket(const TransferId16& id, bool& found, detail::PaTicket& out) override
    {
        std::vector<detail::PaTicket> v;
        if (!TicketsQ(std::string("SELECT ") + kTicketCols + " FROM transfer_tickets WHERE transfer_id = $1", {B16(id)}, v))
            return false;
        found = v.size() == 1;
        if (found) out = v[0];
        return true;
    }
    static constexpr const char* kPresCols =
        "state, node, boot, lease_epoch, session_gen, presence_seq, offline_since_db_ms, logout_intent";
    static bool ReadPres(const pg::Result& r, int i, int o, v15::PresenceRow& p)
    {
        const int64_t st = r.I(i, o);
        if (st < 0 || st > 3) return false;
        p.state = v15::PresenceState(st);
        p.node = U64(r.I(i, o + 1)); p.boot = U64(r.I(i, o + 2)); p.leaseEpoch = U64(r.I(i, o + 3));
        p.sessionGen = U64(r.I(i, o + 4)); p.presenceSeq = U64(r.I(i, o + 5)); p.offlineSinceDbMs = r.I(i, o + 6);
        p.logoutIntent = r.I(i, o + 7) != 0;
        return true;
    }
    bool LoadPresenceV15(CharId c, bool& found, v15::PresenceRow& out) override
    {
        found = false;
        auto r = c_.Exec(std::string("SELECT ") + kPresCols + " FROM party_auth_presence WHERE character_id = $1", {I(c)});
        if (!r.Ok()) return false;
        if (r.Rows() == 1) { if (!ReadPres(r, 0, 0, out)) return false; found = true; }
        return true;
    }
    bool SavePresenceV15(CharId c, const v15::PresenceRow& p) override
    {
        return Exact(c_.Exec("INSERT INTO party_auth_presence(character_id, state, node, boot, lease_epoch, session_gen,"
                             " presence_seq, offline_since_db_ms, logout_intent) VALUES($1, $2, $3, $4, $5, $6, $7, $8, $9)"
                             " ON CONFLICT (character_id) DO UPDATE SET state = EXCLUDED.state, node = EXCLUDED.node,"
                             " boot = EXCLUDED.boot, lease_epoch = EXCLUDED.lease_epoch, session_gen = EXCLUDED.session_gen,"
                             " presence_seq = EXCLUDED.presence_seq, offline_since_db_ms = EXCLUDED.offline_since_db_ms,"
                             " logout_intent = EXCLUDED.logout_intent",
                             {I(c), I(int64_t(p.state)), U(p.node), U(p.boot), U(p.leaseEpoch), U(p.sessionGen),
                              U(p.presenceSeq), I(p.offlineSinceDbMs), I(p.logoutIntent ? 1 : 0)}));
    }
    bool LoadPending(PartyId p, bool& pending) override
    {
        auto r = c_.Exec("SELECT pending_election FROM party_auth_parties WHERE party_id = $1", {I(p)});
        if (!r.Ok()) return false;
        pending = r.Rows() == 1 && r.I(0, 0) != 0;
        return true;
    }
    bool UpdatePartyV15(PartyId p, uint64_t expectedGen, const Party& x, bool pending) override
    {
        if (!Exact(c_.Exec("UPDATE party_auth_parties SET generation = $3, pending_election = $4"
                           " WHERE party_id = $1 AND generation = $2", {I(p), U(expectedGen), U(x.generation), I(pending ? 1 : 0)})))
            return false;
        return DeleteMembers(p) && InsertMembers(p, x);
    }
    bool DeletePartyInvites(PartyId p, std::vector<PendingInvite>& out) override
    {
        if (!Invites(c_.Exec(std::string("SELECT ") + kInviteCols +
                             " FROM party_auth_invites WHERE party_id = $1 ORDER BY target_id", {I(p)}), out))
            return false;
        for (const PendingInvite& i : out) if (!DeleteInvite(i.target)) return false;
        return true;
    }
    bool WriteLeaseMarker(CharId c, const v15::LeaseRow& e, uint64_t partyEpoch) override
    {
        return Exact(c_.Exec("UPDATE character_leases SET party_epoch = $7, party_end_db_ms = 0 WHERE character_id = $1"
                             " AND owner_node = $2 AND owner_boot = $3 AND epoch = $4 AND expires_db_ms = $5"
                             " AND party_epoch = $6 AND party_end_db_ms = $8",
                             {I(c), U(e.ownerNode), U(e.ownerBoot), U(e.epoch), I(e.expiresDbMs), U(e.partyEpoch),
                              U(partyEpoch), I(e.partyEndDbMs)}));
    }
    bool RevokeLeaseW1(CharId c, uint64_t node, uint64_t boot, uint64_t epoch, int64_t now) override
    {
        return Exact(c_.Exec("UPDATE character_leases SET party_end_db_ms = CASE WHEN party_epoch <> 0 AND epoch = party_epoch"
                             " AND party_end_db_ms = 0 AND expires_db_ms > 0 THEN LEAST(expires_db_ms, $5) ELSE party_end_db_ms END,"
                             " expires_db_ms = 0 WHERE character_id = $1 AND owner_node = $2 AND owner_boot = $3 AND epoch = $4",
                             {I(c), U(node), U(boot), U(epoch), I(now)}));
    }
    bool FinalizeTicket(const TransferId16& id, int64_t ended) override
    {
        return Exact(c_.Exec("UPDATE transfer_tickets SET state = 2, ended_db_ms = $2 WHERE transfer_id = $1 AND state = 1",
                             {B16(id), I(ended)}));
    }
    bool SweepCandidates(int64_t now, int64_t dueOrigin, CharId after, CharId upTo, uint32_t limit,
                         std::vector<std::pair<CharId, v15::PresenceRow>>& out) override
    {
        out.clear();
        auto r = c_.Exec("SELECT p.character_id, p.state, p.node, p.boot, p.lease_epoch, p.session_gen, p.presence_seq,"
                         " p.offline_since_db_ms, p.logout_intent FROM party_auth_presence p"
                         " LEFT JOIN character_leases l ON l.character_id = p.character_id"
                         " WHERE p.character_id > $3 AND p.character_id <= $4 AND ("
                         "  (p.state IN (2, 3) AND (p.offline_since_db_ms <= $5"
                         "   OR NOT EXISTS (SELECT 1 FROM party_auth_members m WHERE m.character_id = p.character_id)))"
                         "  OR (p.state = 1 AND (p.logout_intent = 1 OR ((l.character_id IS NULL"
                         "  OR l.owner_node <> p.node OR l.owner_boot <> p.boot OR l.epoch <> p.lease_epoch"
                         "  OR l.expires_db_ms <= $1)"
                 "   AND NOT ((SELECT COUNT(*) FROM transfer_tickets t WHERE t.character_id = p.character_id AND t.source_node = p.node AND t.source_boot = p.boot AND t.source_epoch = p.lease_epoch) = 1"
                 "    AND EXISTS (SELECT 1 FROM transfer_tickets t WHERE t.character_id = p.character_id AND t.source_node = p.node AND t.source_boot = p.boot AND t.source_epoch = p.lease_epoch"
                 "     AND t.state IN (0, 1) AND $1 < CASE WHEN t.state = 1 THEN t.finalize_by_db_ms ELSE t.expires_db_ms END))))))"
                         " ORDER BY p.character_id LIMIT $2", {I(now), I(int64_t(limit)), I(int64_t(after)), I(int64_t(upTo)), I(dueOrigin)});
        if (!r.Ok()) return false;
        for (int i = 0; i < r.Rows(); i++) {
            v15::PresenceRow p;
            if (!ReadPres(r, i, 1, p)) return false;
            out.emplace_back(r.I(i, 0), p);
        }
        return true;
    }
    bool SnapshotV15(v15::State& s) override
    {
        s = v15::State{};
        auto a = c_.Exec("SELECT node_id, active_boot, role, registration_epoch FROM registry_nodes");
        if (!a.Ok()) return false;
        for (int i = 0; i < a.Rows(); i++) s.registry[U64(a.I(i, 0))] = v15::RegistryRow{ U64(a.I(i, 1)), uint8_t(a.I(i, 2)), U64(a.I(i, 3)) };
        auto b = c_.Exec("SELECT node_id, authorized_role, enabled FROM registry_node_policy");
        if (!b.Ok()) return false;
        for (int i = 0; i < b.Rows(); i++) s.policy[U64(b.I(i, 0))] = v15::PolicyRow{ b.Text(i, 2) == "t", uint8_t(b.I(i, 1)) };
        auto ch = c_.Exec("SELECT id FROM characters");
        if (!ch.Ok()) return false;
        for (int i = 0; i < ch.Rows(); i++) s.characters.insert(ch.I(i, 0));
        auto l = c_.Exec(std::string("SELECT character_id, ") + kLeaseCols + " FROM character_leases");
        if (!l.Ok()) return false;
        for (int i = 0; i < l.Rows(); i++)
            s.leases[l.I(i, 0)] = v15::LeaseRow{ U64(l.I(i, 1)), U64(l.I(i, 2)), U64(l.I(i, 3)), l.I(i, 4), U64(l.I(i, 5)), l.I(i, 6) };
        auto p = c_.Exec(std::string("SELECT character_id, ") + kPresCols + " FROM party_auth_presence");
        if (!p.Ok()) return false;
        for (int i = 0; i < p.Rows(); i++) { v15::PresenceRow x; if (!ReadPres(p, i, 1, x)) return false; s.presence[p.I(i, 0)] = x; }
        std::vector<detail::PaTicket> tv;
        if (!TicketsQ(std::string("SELECT ") + kTicketCols + " FROM transfer_tickets", {}, tv)) return false;
        for (detail::PaTicket& t : tv) {
            uint64_t key = 0, att = 0;
            if (!detail::FixtureKey(t.id, key)) return false;
            if (t.hasAttempt && !detail::FixtureKey(t.attempt, att)) return false;
            t.row.claimAttempt = att;
            s.tickets[key] = t.row;
        }
        std::map<PartyId, Party> parties;
        if (!AllParties(parties)) return false;
        for (auto& kv : parties) {
            bool pend = false;
            if (!LoadPending(kv.first, pend)) return false;
            s.parties[kv.first] = v15::PartyRow{ kv.second, pend };
            for (const Member& m : kv.second.members) s.memberOf[m.id] = kv.first;
        }
        if (!AllInvites(s.invites)) return false;
        auto ss = c_.Exec("SELECT actor_id, presence_seq, high_water FROM party_auth_sessions");
        if (!ss.Ok()) return false;
        for (int i = 0; i < ss.Rows(); i++) s.dedupe[ss.I(i, 0)][U64(ss.I(i, 1))].highWater = U64(ss.I(i, 2));
        auto rq = c_.Exec("SELECT actor_id, presence_seq, request_id FROM party_auth_requests");
        if (!rq.Ok()) return false;
        for (int i = 0; i < rq.Rows(); i++) {
            const RequestIdentity id{ rq.I(i, 0), U64(rq.I(i, 1)), U64(rq.I(i, 2)) };
            bool f = false;
            PaDedupeRow row;
            if (!FindRequest(id, f, row) || !f) return false;
            s.dedupe[id.actor][id.sessionGeneration].entries[id.requestId] = v15::DedupeEntry{ row.body, row.outcome };
        }
        PaCounters c;
        if (!LoadCounters(c)) return false;
        s.nextPartyId = c.nextParty;
        s.nextInviteId = c.nextInvite;
        s.nextEpoch = c.nextEpoch;
        return true;
    }

private:
    pg::Conn& c_;
    pg::Tx t_;
    bool ok_ = false;
};

}  // namespace

std::unique_ptr<PgPartyAuthorityStore> PgPartyAuthorityStore::Open(const std::string& conninfo, std::string& error,
                                                                   Config cfg)
{
    // R-07 L4 (S15a): no production caller; tests only (production adopts an OpenCappedPg connection).
    if (!pg::testing::UncappedProfileOpenAllowed()) { error = pg::kUncappedProfileOpenRefused; return nullptr; }
    auto c = pg::Conn::Open(conninfo, error);
    if (!c) return nullptr;
    if (!ApplyPgSchema(*c, error)) return nullptr;
    return std::unique_ptr<PgPartyAuthorityStore>(new PgPartyAuthorityStore(std::move(c), cfg));
}

std::unique_ptr<PgPartyAuthorityStore> PgPartyAuthorityStore::AdoptCapped(std::unique_ptr<pg::Conn> c, Config cfg,
                                                                          const pg::CapExpect* expected)
{
    // R-07 L3 (S15b): the party authority tables exist from schema 14; this store is Legacy-only (<= 15).
    constexpr int kPartyAuthorityFirstSchema = 14;
    std::string why;
    if (!c || !pg::FenceAdmits(c->Fence(), expected, kPartyAuthorityFirstSchema, kPgProductionSchemaVersion, why)) return nullptr;
    return std::unique_ptr<PgPartyAuthorityStore>(new PgPartyAuthorityStore(std::move(c), cfg));
}

bool PgPartyAuthorityStore::TxOwnershipLost() const { return conn_->OwnershipLost(); }

std::unique_ptr<detail::PartyTx> PgPartyAuthorityStore::BeginTx(bool write)
{
    auto t = std::make_unique<PgTx>(*conn_, write);
    if (!t->begun()) return nullptr;
    return t;
}

}  // namespace mmo::store
