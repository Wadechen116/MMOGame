// PostgreSQL backend of the party authority store (owner: Claude lane). See PgPartyAuthorityStore.h.
#include "PgPartyAuthorityStore.h"
#include "PgWorldStore.h"  // ApplyPgSchema

namespace mmo::store {

using namespace mmo::core::partyauth;
using detail::PaCounters;
using detail::PaDedupeRow;
using detail::S64;
using detail::U64;
using pg::Param;

namespace {

bool ValidOp(int64_t v) { return v >= int64_t(Op::Create) && v <= int64_t(Op::Delegate); }
bool ValidResult(int64_t v) { return v >= int64_t(Result::Ok) && v <= int64_t(Result::SessionMismatch); }

constexpr const char* kInviteCols = "target_id, invite_id, inviter_id, party_id, expires_ms";
PendingInvite ReadInvite(const pg::Result& r, int i)
{
    return PendingInvite{ U64(r.I(i, 1)), r.I(i, 2), r.I(i, 0), r.I(i, 3), r.I(i, 4) };
}
Param I(int64_t v) { return Param::I(v); }
Param U(uint64_t v) { return Param::I(S64(v)); }

class PgTx final : public detail::PartyTx {
public:
    PgTx(pg::Conn& c, bool write) : c_(c), t_(c)
    {
        if (!t_.begun()) return;
        if (write) {
            // The authority writer lock (see PgPartyAuthorityStore.h), always the first lock taken.
            auto r = c_.Exec("SELECT id FROM party_auth_counters WHERE id = 1 FOR UPDATE");
            ok_ = r.Ok() && r.Rows() == 1;
        } else {
            ok_ = c_.Run("SET TRANSACTION ISOLATION LEVEL REPEATABLE READ, READ ONLY");
        }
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
        return Exact(c_.Exec("INSERT INTO party_auth_presence(character_id, node, boot, session_gen) VALUES($1, $2, $3, $4)"
                             " ON CONFLICT (character_id) DO UPDATE SET node = EXCLUDED.node, boot = EXCLUDED.boot,"
                             " session_gen = EXCLUDED.session_gen",
                             {I(id), I(int64_t(p.node)), U(p.boot), U(p.sessionGeneration)}));
    }
    bool FindRequest(const RequestIdentity& rq, bool& found, PaDedupeRow& out) override
    {
        found = false;
        auto r = c_.Exec("SELECT op, target, invite_id, expected_gen, result, party_id, generation, out_invite_id, epoch, dropped"
                         " FROM party_auth_requests WHERE actor_id = $1 AND session_gen = $2 AND request_id = $3",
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
        auto r = c_.Exec("SELECT high_water FROM party_auth_sessions WHERE actor_id = $1 AND session_gen = $2",
                         {I(actor), U(session)});
        if (!r.Ok()) return false;
        if (r.Rows() == 1) out = U64(r.I(0, 0));
        return true;
    }
    bool SaveRequest(const RequestIdentity& rq, const PaDedupeRow& row) override
    {
        if (!Exact(c_.Exec("INSERT INTO party_auth_sessions(actor_id, session_gen, high_water) VALUES($1, $2, $3)"
                           " ON CONFLICT (actor_id, session_gen) DO UPDATE SET high_water = EXCLUDED.high_water",
                           {I(rq.actor), U(rq.sessionGeneration), U(rq.requestId)})))
            return false;  // upsert: exactly 1 row
        const Outcome& o = row.outcome;
        return Exact(c_.Exec("INSERT INTO party_auth_requests(actor_id, session_gen, request_id, op, target, invite_id, expected_gen,"
                       " result, party_id, generation, out_invite_id, epoch, dropped)"
                       " VALUES($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13)",
                       {I(rq.actor), U(rq.sessionGeneration), U(rq.requestId), I(int64_t(row.body.op)), I(row.body.target),
                        U(row.body.inviteId), U(row.body.expectedGeneration), I(int64_t(o.result)), I(o.party),
                        U(o.generation), U(o.inviteId), U(o.epoch), Param::T(detail::EncodeDropped(o.droppedInvites))}));
    }
    bool RequestIds(CharId actor, uint64_t session, std::vector<uint64_t>& out) override
    {
        out.clear();
        auto r = c_.Exec("SELECT request_id FROM party_auth_requests WHERE actor_id = $1 AND session_gen = $2",
                         {I(actor), U(session)});
        if (!r.Ok()) return false;
        for (int i = 0; i < r.Rows(); i++) out.push_back(U64(r.I(i, 0)));
        return true;
    }
    bool DeleteRequest(CharId actor, uint64_t session, uint64_t requestId) override
    {
        auto r = c_.Exec("DELETE FROM party_auth_requests WHERE actor_id = $1 AND session_gen = $2 AND request_id = $3",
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
            const std::string where = std::string(" FROM ") + t + " WHERE actor_id = $1 AND session_gen NOT IN ($2, $3)";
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

private:
    pg::Conn& c_;
    pg::Tx t_;
    bool ok_ = false;
};

}  // namespace

std::unique_ptr<PgPartyAuthorityStore> PgPartyAuthorityStore::Open(const std::string& conninfo, std::string& error,
                                                                   Config cfg)
{
    auto c = pg::Conn::Open(conninfo, error);
    if (!c) return nullptr;
    if (!ApplyPgSchema(*c, error)) return nullptr;
    return std::unique_ptr<PgPartyAuthorityStore>(new PgPartyAuthorityStore(std::move(c), cfg));
}

std::unique_ptr<detail::PartyTx> PgPartyAuthorityStore::BeginTx(bool write)
{
    auto t = std::make_unique<PgTx>(*conn_, write);
    if (!t->begun()) return nullptr;
    return t;
}

}  // namespace mmo::store
