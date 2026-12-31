#include "ExpiryClock.h"
#include "PgGameStore.h"
#include "GuildKickRules.h"

#include "CharacterLeaseRules.h"
#include "Crypto.h"
#include "PgWorldStore.h"  // ApplyPgSchema
#include "RegistrationRules.h"
#include "RepoRules.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace mmo::store {

using pg::Param;
using persist::AccountId;
using persist::CharacterId;
using persist::CharacterRecord;
using persist::Error;
using persist::GuildId;
using persist::GuildRank;
using persist::GuildRecord;
using persist::Unit;
template <typename T> using PResult = persist::Result<T>;

namespace {

// Failed statement -> persist::Error. Unique violations are identified by constraint/index name.
Error MapFail(const pg::Result& r)
{
    const std::string state = r.SqlState();
    if (state == "23505") {
        const std::string c = r.Constraint();
        if (c == "ux_accounts_username") return Error::UsernameTaken;
        if (c == "ux_characters_name" || c == "ux_guilds_name") return Error::NameTaken;
        if (c == "guild_members_character_id_key" || c == "guild_members_pkey") return Error::AlreadyInGuild;
        return Error::Io;
    }
    if (state == "23503") return Error::ForeignKey;
    if (state == "23514") return Error::InvalidInput;   // CHECK (e.g. gold >= 0)
    if (state == "22003") return Error::InvalidInput;   // numeric out of range (e.g. gold overflow)
    return Error::Io;
}

Param D(double v)
{
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%.17g", v);  // round-trips every float/double exactly
    return Param::T(buf);
}

constexpr const char* kCharCols =
    "id, account_id, name, class_id, level, exp, hp, mp, gold, map_id, x, y, str, dex, intel, vit, data_version";

CharacterRecord ReadCharRow(const pg::Result& s, int row)
{
    CharacterRecord r;
    auto i32 = [&](int c) { return int32_t(s.I(row, c)); };
    auto f = [&](int c) { return float(std::strtod(s.Text(row, c).c_str(), nullptr)); };
    r.id = s.I(row, 0); r.accountId = s.I(row, 1); r.name = s.Text(row, 2); r.classId = i32(3);
    r.level = i32(4); r.exp = s.I(row, 5); r.hp = i32(6); r.mp = i32(7);
    r.gold = s.I(row, 8); r.mapId = i32(9); r.x = f(10); r.y = f(11);
    r.str = i32(12); r.dex = i32(13); r.intel = i32(14); r.vit = i32(15);
    r.dataVersion = s.I(row, 16);
    return r;
}

// Schema16 E3 (Exp16 only): kCharCols + exp_curve_version (column 17), and the checked row domain of curve 16.
constexpr const char* kCharColsExp16 =
    "id, account_id, name, class_id, level, exp, hp, mp, gold, map_id, x, y, str, dex, intel, vit, data_version, exp_curve_version";
bool Exp16RowInDomain(const pg::Result& s, int row)
{
    if (s.IsNull(row, 4) || s.IsNull(row, 5) || s.IsNull(row, 17)) return false;
    const int64_t level = s.I(row, 4), exp = s.I(row, 5);
    return s.I(row, 17) == 16 && level >= 1 && level <= 1000 && exp >= 0;  // bigint exp: <= INT64_MAX by type
}

// Failure of a transaction start: the capped fence/guard refusal is OwnershipLost, anything else Io.
Error TxFail(const pg::Conn& c) { return c.OwnershipLost() ? Error::OwnershipLost : Error::Io; }

Error LoadCharacterIn(pg::Conn& c, CharacterId id, CharacterRecord& out, bool exp16 = false)
{
    auto s = c.Exec(std::string("SELECT ") + (exp16 ? kCharColsExp16 : kCharCols) + " FROM characters WHERE id=$1", {Param::I(id)});
    if (!s.Ok()) return Error::Io;
    if (s.Rows() == 0) return Error::NotFound;
    if (exp16 && !Exp16RowInDomain(s, 0)) return Error::Io;  // schema16 E3
    out = ReadCharRow(s, 0);
    auto inv = c.Exec("SELECT slot, item_id, count FROM inventory WHERE character_id=$1 ORDER BY slot", {Param::I(id)});
    if (!inv.Ok()) return Error::Io;
    for (int k = 0; k < inv.Rows(); k++) out.inventory.push_back({int32_t(inv.I(k, 0)), int32_t(inv.I(k, 1)), int32_t(inv.I(k, 2))});
    auto eq = c.Exec("SELECT equip_slot, item_id FROM equipment WHERE character_id=$1 ORDER BY equip_slot", {Param::I(id)});
    if (!eq.Ok()) return Error::Io;
    for (int k = 0; k < eq.Rows(); k++) out.equipment.push_back({int32_t(eq.I(k, 0)), int32_t(eq.I(k, 1))});
    return Error::Ok;
}

constexpr const char* kNowSql = "SELECT (extract(epoch from clock_timestamp()) * 1000)::bigint";

Param PU(uint64_t v) { int64_t r; std::memcpy(&r, &v, sizeof r); return Param::I(r); }
uint64_t U(int64_t v) { uint64_t r; std::memcpy(&r, &v, sizeof r); return r; }

bool DbNow(pg::Conn& c, int64_t& out)
{
    auto n = c.Exec(kNowSql);
    if (!n.Ok() || n.Rows() != 1) return false;
    out = persist::expiry::ObserveDbClock(n.I(0, 0));
    return true;
}

// Registration enforcement (RegistrationRules.h): registry_nodes FOR SHARE first (global lock order), then policy.
Error CheckRegistered(pg::Conn& c, const NodeIdentity& owner)
{
    switch (registration::CheckPg(c, owner)) {
    case registration::Check::Ok: return Error::Ok;
    case registration::Check::Refused: return Error::Unregistered;
    case registration::Check::Io: break;
    }
    return Error::Io;
}

// Locks the lease row of a character (FOR UPDATE). Callers that also lock the characters row lock it FIRST.
bool LockLease(pg::Conn& c, CharacterId id, persist::lease::Row& out)
{
    auto r = c.Exec("SELECT owner_node, owner_boot, epoch, expires_db_ms FROM character_leases WHERE character_id=$1 FOR UPDATE",
                    {Param::I(id)});
    if (!r.Ok()) return false;
    out = persist::lease::Row{};
    if (r.Rows() == 1) {
        out.exists = true;
        out.node = U(r.I(0, 0)); out.boot = U(r.I(0, 1)); out.epoch = U(r.I(0, 2)); out.expiresDbMs = r.I(0, 3);
    }
    return true;
}

// Fence check under the already-held lease row lock (re-read in the same transaction, which already holds FOR UPDATE)
// with a FRESH DB clock reading. Called after all mutations, immediately before COMMIT: a slow statement (trigger,
// lock wait) between the first check and COMMIT must not let an expired lease commit. This narrows the window to
// the COMMIT round trip itself; it is not an exact bound on when the commit becomes durable.
Error RecheckFenceIn(pg::Conn& c, const persist::CharacterFence& f)
{
    persist::lease::Row row;
    int64_t now = 0;
    if (!LockLease(c, f.characterId, row) || !DbNow(c, now)) return Error::Io;
    return persist::lease::CheckFence(row, f, now);
}

// Inside an open transaction: lock order characters row (FOR UPDATE) -> character_leases row -> DB clock -> check.
Error FenceIn(pg::Conn& c, const persist::CharacterFence& f)
{
    auto ch = c.Exec("SELECT 1 FROM characters WHERE id=$1 FOR UPDATE", {Param::I(f.characterId)});
    if (!ch.Ok()) return Error::Io;
    if (ch.Rows() == 0) return Error::NotFound;
    return RecheckFenceIn(c, f);
}

// Durable op lookup (GameStore.h), after the fence check (characters + character_leases rows locked). replay=true:
// already applied with the same fingerprint (out = recorded outcome). OpConflict: same id, different content.
Error OpLookupIn(pg::Conn& c, const persist::CharacterFence& f, const persist::CharacterOp& op, persist::OpApplied& out, bool& replay)
{
    replay = false;
    if (op.Empty()) return Error::Ok;
    auto r = c.Exec("SELECT fingerprint, result_data_version, result_value FROM character_applied_ops"
                    " WHERE character_id=$1 AND op_id=$2", {Param::I(f.characterId), PU(op.opId)});
    if (!r.Ok()) return Error::Io;
    if (r.Rows() == 0) return Error::Ok;
    if (U(r.I(0, 0)) != op.fingerprint) return Error::OpConflict;
    out.alreadyApplied = true;
    out.dataVersion = r.I(0, 1);
    out.value = r.I(0, 2);
    replay = true;
    return Error::Ok;
}

// Records an applied op after the mutations (before the final fence recheck); trims the ring to the newest
// kAppliedOpsPerCharacter rows. The characters row lock serializes applied_seq per character.
Error OpRecordIn(pg::Conn& c, const persist::CharacterFence& f, const persist::CharacterOp& op, int64_t value, persist::OpApplied& out)
{
    out = persist::OpApplied{};
    if (op.Empty()) return Error::Ok;
    auto v = c.Exec("SELECT data_version FROM characters WHERE id=$1", {Param::I(f.characterId)});
    if (!v.Ok() || v.Rows() != 1) return Error::Io;
    out.dataVersion = v.I(0, 0);
    out.value = value;
    auto ins = c.Exec("INSERT INTO character_applied_ops(character_id, op_id, fingerprint, result_data_version, result_value,"
                      " applied_seq, applied_at_ms) VALUES($1, $2, $3, $4, $5,"
                      " (SELECT COALESCE(MAX(applied_seq), 0) + 1 FROM character_applied_ops WHERE character_id=$1),"
                      " (extract(epoch from clock_timestamp()) * 1000)::bigint)",
                      {Param::I(f.characterId), PU(op.opId), PU(op.fingerprint), Param::I(out.dataVersion), Param::I(value)});
    if (!ins.Ok()) return Error::Io;
    auto del = c.Exec("DELETE FROM character_applied_ops WHERE character_id=$1 AND applied_seq <="
                      " (SELECT MAX(applied_seq) FROM character_applied_ops WHERE character_id=$1) - $2",
                      {Param::I(f.characterId), Param::I(persist::kAppliedOpsPerCharacter)});
    if (!del.Ok()) return Error::Io;
    return Error::Ok;
}

template <size_t N>
bool AllZero(const std::array<uint8_t, N>& a)
{
    for (uint8_t b : a) if (b) return false;
    return true;
}
template <size_t N>
Param Bytes(const std::array<uint8_t, N>& a) { return Param::B(std::string(reinterpret_cast<const char*>(a.data()), N)); }
template <size_t N>
bool ReadBytes(const pg::Result& r, int row, int col, std::array<uint8_t, N>& out)
{
    if (r.IsNull(row, col)) return false;
    const std::string b = r.Bytea(row, col);
    if (b.size() != N) return false;
    std::memcpy(out.data(), b.data(), N);
    return true;
}
bool ValidDestination(const persist::TransferDestination& d)
{
    return d.world != 0 && d.region != 0 && d.map >= 1 && d.map <= persist::kMaxMapId;
}

// Normal login: issued / claimed (unfinalized) tickets of the character become invalidated (same transaction; the
// characters and character_leases rows are already locked, so the ticket rows come last in the lock order).
bool InvalidateTicketsIn(pg::Conn& c, CharacterId id, int64_t now)
{
    return c.Exec("UPDATE transfer_tickets SET state=3, ended_db_ms=$2 WHERE character_id=$1 AND state IN (0, 1)",
                  {Param::I(id), Param::I(now)}).Ok();
}

// 1: the live lease `row` belongs to a claimed, unfinalized ticket claimed >= kTransferFinalizeWindowMs ago; 0 no; -1 error.
int StaleClaimIn(pg::Conn& c, CharacterId id, const persist::lease::Row& row, int64_t now)
{
    auto r = c.Exec("SELECT 1 FROM transfer_tickets WHERE character_id=$1 AND state=1 AND claim_node=$2 AND claim_boot=$3"
                    " AND claim_epoch=$4 AND claimed_db_ms + $5 <= $6 LIMIT 1",
                    {Param::I(id), PU(row.node), PU(row.boot), PU(row.epoch), Param::I(persist::kTransferFinalizeWindowMs),
                     Param::I(now)});
    if (!r.Ok()) return -1;
    return r.Rows() > 0 ? 1 : 0;
}

// 1: the live lease `row` belongs to a claimed, unfinalized ticket claimed less than the window ago (exclusive to that
// claim, even against a normal acquire by the same owner); 0: no; -1: error.
int LiveClaimIn(pg::Conn& c, CharacterId id, const persist::lease::Row& row, int64_t now)
{
    auto r = c.Exec("SELECT 1 FROM transfer_tickets WHERE character_id=$1 AND state=1 AND claim_node=$2 AND claim_boot=$3"
                    " AND claim_epoch=$4 AND claimed_db_ms + $5 > $6 LIMIT 1",
                    {Param::I(id), PU(row.node), PU(row.boot), PU(row.epoch), Param::I(persist::kTransferFinalizeWindowMs),
                     Param::I(now)});
    if (!r.Ok()) return -1;
    return r.Rows() > 0 ? 1 : 0;
}

// Inside an open transaction; rec already validated. fence: optional character lease fence. Lock order:
// characters row (FOR UPDATE) -> character_leases row (FOR UPDATE) -> DB clock (separate statement) -> checks.
Error SaveCharacterIn(pg::Conn& c, const CharacterRecord& r, const persist::CharacterFence* fence = nullptr)
{
    // Lane outbox (R-64): town (and its outbox) is SQLite-only; a snapshot carrying town marks is refused, unwritten.
    if (!r.townDeliveredOps.empty()) return Error::InvalidInput;
    // Fencing against DB-side grants: lock the row, then refuse a snapshot older than the stored data_version.
    auto v = c.Exec("SELECT data_version FROM characters WHERE id=$1 FOR UPDATE", {Param::I(r.id)});
    if (!v.Ok()) return Error::Io;
    if (v.Rows() == 0) return Error::NotFound;
    if (fence) {
        persist::lease::Row row;
        int64_t now = 0;
        if (!LockLease(c, r.id, row) || !DbNow(c, now)) return Error::Io;
        if (Error e = persist::lease::CheckFence(row, *fence, now); e != Error::Ok) return e;
    }
    if (v.I(0, 0) > r.dataVersion) return Error::StaleSnapshot;
    auto u = c.Exec("UPDATE characters SET level=$2, exp=$3, hp=$4, mp=$5, gold=$6, map_id=$7, x=$8, y=$9,"
                    " str=$10, dex=$11, intel=$12, vit=$13 WHERE id=$1",
                    {Param::I(r.id), Param::I(r.level), Param::I(r.exp), Param::I(r.hp), Param::I(r.mp), Param::I(r.gold),
                     Param::I(r.mapId), D(double(r.x)), D(double(r.y)), Param::I(r.str), Param::I(r.dex), Param::I(r.intel),
                     Param::I(r.vit)});
    if (!u.Ok()) return MapFail(u);
    if (u.Affected() != 1) return Error::NotFound;
    if (!c.Exec("DELETE FROM inventory WHERE character_id=$1", {Param::I(r.id)}).Ok() ||
        !c.Exec("DELETE FROM equipment WHERE character_id=$1", {Param::I(r.id)}).Ok())
        return Error::Io;
    for (const auto& it : r.inventory) {
        auto ii = c.Exec("INSERT INTO inventory(character_id, slot, item_id, count) VALUES($1,$2,$3,$4)",
                         {Param::I(r.id), Param::I(it.slot), Param::I(it.itemId), Param::I(it.count)});
        if (!ii.Ok()) return MapFail(ii);
    }
    for (const auto& it : r.equipment) {
        auto ie = c.Exec("INSERT INTO equipment(character_id, equip_slot, item_id) VALUES($1,$2,$3)",
                         {Param::I(r.id), Param::I(it.equipSlot), Param::I(it.itemId)});
        if (!ie.Ok()) return MapFail(ie);
    }
    return Error::Ok;
}

// Guild id of character: 0 none, -1 error.
int64_t GuildOf(pg::Conn& c, CharacterId ch)
{
    auto s = c.Exec("SELECT guild_id FROM guild_members WHERE character_id=$1", {Param::I(ch)});
    if (!s.Ok()) return -1;
    return s.Rows() == 0 ? 0 : s.I(0, 0);
}

// Character exists; the KEY SHARE lock keeps it from being deleted until the transaction ends. -1 on error.
int CharacterExists(pg::Conn& c, CharacterId ch)
{
    auto s = c.Exec("SELECT 1 FROM characters WHERE id=$1 FOR KEY SHARE", {Param::I(ch)});
    if (!s.Ok()) return -1;
    return s.Rows() > 0 ? 1 : 0;
}

// Locks the guild row: 1 locked, 0 no such guild, -1 error. Serializes membership changes of one guild.
int LockGuild(pg::Conn& c, GuildId g)
{
    auto s = c.Exec("SELECT 1 FROM guilds WHERE id=$1 FOR UPDATE", {Param::I(g)});
    if (!s.Ok()) return -1;
    return s.Rows() > 0 ? 1 : 0;
}

// Rank of member in guild: -1 not a member, -2 error.
int RankIn(pg::Conn& c, GuildId g, CharacterId ch)
{
    auto s = c.Exec("SELECT rank FROM guild_members WHERE guild_id=$1 AND character_id=$2", {Param::I(g), Param::I(ch)});
    if (!s.Ok()) return -2;
    return s.Rows() == 0 ? -1 : int(s.I(0, 0));
}

// Inside an open transaction; name already validated.
Error CreateGuildIn(pg::Conn& c, CharacterId leader, const std::string& name, GuildId& out)
{
    int exists = CharacterExists(c, leader);
    if (exists < 0) return Error::Io;
    if (exists == 0) return Error::ForeignKey;
    int64_t cur = GuildOf(c, leader);
    if (cur < 0) return Error::Io;
    if (cur > 0) return Error::AlreadyInGuild;
    auto g = c.Exec("INSERT INTO guilds(name, leader_id) VALUES($1,$2) RETURNING id", {Param::T(name), Param::I(leader)});
    if (!g.Ok()) return MapFail(g);
    if (g.Rows() != 1) return Error::Io;
    out = g.I(0, 0);
    auto m = c.Exec("INSERT INTO guild_members(guild_id, character_id, rank) VALUES($1,$2,$3)",
                    {Param::I(out), Param::I(leader), Param::I(int64_t(GuildRank::Leader))});
    if (!m.Ok()) return MapFail(m);
    return Error::Ok;
}

} // namespace

std::unique_ptr<PgGameStore> PgGameStore::AdoptCapped(std::unique_ptr<pg::Conn> c, uint32_t kdfIterations, int version,
                                                     const pg::CapExpect* expected)
{
    std::string why;
    if (!c || !pg::FenceAdmits(c->Fence(), expected, 1, kPgParty17SchemaVersion, why) || version < 0 || version > kPgProductionSchemaVersion ||
        version < c->Fence()->minVersion || version > c->Fence()->maxVersion) return nullptr;
    return std::unique_ptr<PgGameStore>(new PgGameStore(std::move(c), kdfIterations, version));
}

std::unique_ptr<PgGameStore> PgGameStore::Open(const std::string& conninfo, uint32_t kdfIterations, std::string& error)
{
    auto c = pg::Conn::Open(conninfo, error);
    if (!c) return nullptr;
    if (!ApplyPgSchema(*c, error)) return nullptr;
    auto v = c->Exec("SELECT version FROM mmo_schema_version");
    if (!v.Ok() || v.Rows() != 1) { error = "cannot read schema version"; return nullptr; }
    const int version = int(v.I(0, 0));
    return std::unique_ptr<PgGameStore>(new PgGameStore(std::move(c), kdfIterations, version));
}

std::unique_ptr<PgGameStore> PgGameStore::Open(const std::string& conninfo, uint32_t kdfIterations, ExperienceProfile profile,
                                              std::string& error)
{
    if (profile == ExperienceProfile::Legacy) return Open(conninfo, kdfIterations, error);
    if (profile != ExperienceProfile::Exp16) { error = "unknown profile"; return nullptr; }
    if (!pg::testing::UncappedProfileOpenAllowed()) { error = pg::kUncappedProfileOpenRefused; return nullptr; }
    auto c = pg::Conn::Open(conninfo, error);
    if (!c) return nullptr;
    if (!ValidatePgExp16Schema(*c, error)) return nullptr;  // read-only; no schema work in Exp16 mode
    c->ChainOnConnect([](pg::Conn& reopened, std::string& why) { return ValidatePgExp16Schema(reopened, why); });
    std::unique_ptr<PgGameStore> st(new PgGameStore(std::move(c), kdfIterations, kPgExp16SchemaVersion));
    st->profile_ = ExperienceProfile::Exp16;
    return st;
}

std::unique_ptr<PgGameStore> PgGameStore::AdoptCapped(std::unique_ptr<pg::Conn> c, uint32_t kdfIterations, int version,
                                                     ExperienceProfile profile, std::string& error,
                                                     const pg::CapExpect* expected)
{
    if (profile == ExperienceProfile::Legacy) {
        auto s = AdoptCapped(std::move(c), kdfIterations, version, expected);
        if (!s) error = "AdoptCapped: connection without a matching cap fence or version outside it";
        return s;
    }
    if (profile != ExperienceProfile::Exp16) { error = "unknown profile"; return nullptr; }
    std::string why;
    if (!c || !pg::FenceAdmits(c->Fence(), expected, 1, kPgParty17SchemaVersion, why)) { error = "AdoptCapped: " + (c ? why : std::string("no connection")); return nullptr; }
    if (version != kPgExp16SchemaVersion || c->Fence()->minVersion != kPgExp16SchemaVersion || c->Fence()->maxVersion != kPgExp16SchemaVersion) {
        error = "Exp16 profile refused: the capped connection's fence does not admit schema 16";
        return nullptr;
    }
    if (!ValidatePgExp16Schema(*c, error)) return nullptr;
    c->ChainOnConnect([](pg::Conn& reopened, std::string& why) { return ValidatePgExp16Schema(reopened, why); });
    std::unique_ptr<PgGameStore> st(new PgGameStore(std::move(c), kdfIterations, kPgExp16SchemaVersion));
    st->profile_ = ExperienceProfile::Exp16;
    return st;
}

std::unique_ptr<PgGameStore> PgGameStore::AdoptCappedParty17(std::unique_ptr<pg::Conn> c, uint32_t kdfIterations, std::string& error,
                                                            const pg::CapExpect* expected)
{
    std::string why;
    if (!c || !pg::FenceAdmits(c->Fence(), expected, 1, kPgParty17SchemaVersion, why)) { error = "AdoptCappedParty17: " + (c ? why : std::string("no connection")); return nullptr; }
    if (c->Fence()->minVersion != kPgParty17SchemaVersion || c->Fence()->maxVersion != kPgParty17SchemaVersion) {
        error = "Party17 refused: the capped connection's fence does not admit exactly schema 17";
        return nullptr;
    }
    if (!ValidatePgParty17Schema(*c, error)) return nullptr;
    c->ChainOnConnect([](pg::Conn& reopened, std::string& why) { return ValidatePgParty17Schema(reopened, why); });
    std::unique_ptr<PgGameStore> st(new PgGameStore(std::move(c), kdfIterations, kPgParty17SchemaVersion));
    st->profile_ = ExperienceProfile::Exp16;
    return st;
}

// ---------------- accounts ----------------

PResult<AccountId> PgGameStore::CreateAccount(const std::string& username, const std::string& password)
{
    if (!persist::rules::ValidIdent(username, 3, 31) || password.size() < 6 || password.size() > 63) return Error::InvalidInput;
    std::string hash;
    try { hash = persist::crypto::HashPassword(password, iterations_); } catch (const persist::crypto::CryptoError&) { return Error::Io; }
    if (!conn_->Healthy()) conn_->Reset();
    pg::Tx t(*conn_);  // C3b P1: RC write; the fence/guard (xact K + S + identity) runs before the INSERT
    if (!t.begun()) return TxFail(*conn_);
    auto r = conn_->Exec("INSERT INTO accounts(username, password_hash) VALUES($1,$2) RETURNING id", {Param::T(username), Param::T(hash)});
    if (!r.Ok()) return MapFail(r);
    if (r.Rows() != 1 || !t.Commit()) return Error::Io;
    return AccountId(r.I(0, 0));
}

PResult<AccountId> PgGameStore::VerifyLogin(const std::string& username, const std::string& password)
{
    try {
        // Dummy verify keeps timing similar for unknown users (no username enumeration by timing).
        auto dummy = [this]() -> const std::string& {
            if (dummyHash_.empty()) dummyHash_ = persist::crypto::HashPassword("dummy-password-for-timing", iterations_);
            return dummyHash_;
        };
        if (!persist::rules::ValidIdent(username, 3, 31) || password.size() > 63) {
            persist::crypto::VerifyPassword(password, dummy());
            return Error::InvalidCredentials;
        }
        if (!conn_->Healthy()) conn_->Reset();
        // C3b P2: guarded RC read. The Tx ends before the KDF verify so the shared xact K is not held for the
        // (deliberately slow) password hash; the rehash write below runs in its own guarded Tx (P3).
        AccountId id = 0;
        std::string stored;
        bool found = false;
        {
            pg::Tx t(*conn_);
            if (!t.begun()) return TxFail(*conn_);
            auto s = conn_->Exec("SELECT id, password_hash FROM accounts WHERE lower(username) = lower($1)", {Param::T(username)});
            if (!s.Ok() || !t.Commit()) return Error::Io;
            if (s.Rows() > 0) { found = true; id = s.I(0, 0); stored = s.Text(0, 1); }
        }
        if (!found) {
            persist::crypto::VerifyPassword(password, dummy());
            return Error::InvalidCredentials;
        }
        if (!persist::crypto::VerifyPassword(password, stored)) return Error::InvalidCredentials;
        if (persist::crypto::NeedsRehash(stored, iterations_)) {
            // Best effort: login still succeeds if the upgrade write fails, EXCEPT on ownership loss (C3b P3).
            // Compare-and-set on the hash read in P2: the read and the write are separate guarded Txs.
            const std::string upgraded = persist::crypto::HashPassword(password, iterations_);
            pg::Tx t(*conn_);
            if (!t.begun()) {
                if (conn_->OwnershipLost()) return Error::OwnershipLost;
            } else if (conn_->Exec("UPDATE accounts SET password_hash=$2 WHERE id=$1 AND password_hash=$3",
                                   {Param::I(id), Param::T(upgraded), Param::T(stored)}).Ok()) {
                t.Commit();
            }
        }
        return id;
    } catch (const persist::crypto::CryptoError&) {
        return Error::Io;
    }
}

// ---------------- characters ----------------

PResult<CharacterId> PgGameStore::CreateCharacter(AccountId account, const std::string& name, int32_t classId)
{
    if (!persist::rules::ValidIdent(name, 2, 15) || classId < 0 || classId > 15) return Error::InvalidInput;
    if (!conn_->Healthy()) conn_->Reset();
    pg::Tx t(*conn_);  // C3b P4: RC write (also the !requireRegistration_ branch of CreateCharacterAs)
    if (!t.begun()) return TxFail(*conn_);
    auto r = conn_->Exec("INSERT INTO characters(account_id, name, class_id) VALUES($1,$2,$3) RETURNING id",
                         {Param::I(account), Param::T(name), Param::I(classId)});
    if (!r.Ok()) return MapFail(r);
    if (r.Rows() != 1 || !t.Commit()) return Error::Io;
    return CharacterId(r.I(0, 0));
}

PResult<CharacterId> PgGameStore::CreateCharacterAs(AccountId account, const std::string& name, int32_t classId,
                                                const NodeIdentity& creator)
{
    if (!requireRegistration_) return CreateCharacter(account, name, classId);
    if (!persist::rules::ValidIdent(name, 2, 15) || classId < 0 || classId > 15 || !persist::lease::ValidOwner(creator))
        return Error::InvalidInput;
    pg::Tx t(*conn_);  // registration check and insert in ONE transaction: an unregistered node writes nothing
    if (!t.begun()) return TxFail(*conn_);
    if (Error e = CheckRegistered(*conn_, creator); e != Error::Ok) return e;
    auto r = conn_->Exec("INSERT INTO characters(account_id, name, class_id) VALUES($1,$2,$3) RETURNING id",
                         {Param::I(account), Param::T(name), Param::I(classId)});
    if (!r.Ok()) return MapFail(r);
    if (r.Rows() != 1) return Error::Io;
    if (!t.Commit()) return Error::Io;
    return CharacterId(r.I(0, 0));
}

PResult<std::vector<CharacterRecord>> PgGameStore::ListCharacters(AccountId account)
{
    if (!conn_->Healthy()) conn_->Reset();
    pg::Tx t(*conn_);  // C3b P5: one statement -> RC (a single statement is its own snapshot; RR adds nothing)
    if (!t.begun()) return TxFail(*conn_);
    const bool exp16 = profile_ == ExperienceProfile::Exp16;
    auto s = conn_->Exec(std::string("SELECT ") + (exp16 ? kCharColsExp16 : kCharCols) + " FROM characters WHERE account_id=$1 ORDER BY id",
                         {Param::I(account)});
    if (!s.Ok() || !t.Commit()) return Error::Io;
    std::vector<CharacterRecord> out;
    for (int k = 0; k < s.Rows(); k++) {
        if (exp16 && !Exp16RowInDomain(s, k)) return Error::Io;  // schema16 E3
        out.push_back(ReadCharRow(s, k));
    }
    return out;
}

PResult<CharacterRecord> PgGameStore::LoadCharacter(CharacterId id)
{
    pg::Tx t(*conn_, pg::Iso::RepeatableReadReadOnly);  // consistent read snapshot (RR fence protocol when capped)
    if (!t.begun()) return TxFail(*conn_);
    CharacterRecord r;
    if (Error e = LoadCharacterIn(*conn_, id, r, profile_ == ExperienceProfile::Exp16); e != Error::Ok) return e;
    if (!t.Commit()) return Error::Io;
    return r;
}

PResult<Unit> PgGameStore::SaveCharacter(const CharacterRecord& rec)
{
    if (!persist::rules::ValidRecord(rec)) return Error::InvalidInput;
    pg::Tx t(*conn_);
    if (!t.begun()) return TxFail(*conn_);
    if (Error e = SaveCharacterIn(*conn_, rec); e != Error::Ok) return e;
    if (!t.Commit()) return Error::Io;
    return Unit{};
}

PResult<Unit> PgGameStore::SaveCharacter(const CharacterRecord& rec, const persist::CharacterFence& f)
{
    TakeOp();
    if (!persist::rules::ValidRecord(rec) || !persist::lease::ValidFence(f) || rec.id != f.characterId) return Error::InvalidInput;
    pg::Tx t(*conn_);
    if (!t.begun()) return TxFail(*conn_);
    if (!curOp_.Empty()) {
        // characters -> character_leases locked and fenced FIRST: a lost lease wins over a replay.
        if (Error e = FenceIn(*conn_, f); e != Error::Ok) return e;
        persist::OpApplied op;
        bool replay = false;
        if (Error e = OpLookupIn(*conn_, f, curOp_, op, replay); e != Error::Ok) return e;
        if (replay) { lastOp_ = op; return Unit{}; }  // already applied: nothing written (dtor rolls back)
    }
    if (Error e = SaveCharacterIn(*conn_, rec, &f); e != Error::Ok) return e;
    persist::OpApplied op;
    if (Error e = OpRecordIn(*conn_, f, curOp_, 0, op); e != Error::Ok) return e;
    if (Error e = RecheckFenceIn(*conn_, f); e != Error::Ok) return e;  // final check right before COMMIT
    if (!t.Commit()) return Error::Io;
    lastOp_ = op;
    if (DropReplyForTest()) return Error::Io;
    return Unit{};
}

PResult<Unit> PgGameStore::TransferCharacterMap(const CharacterRecord& rec, const persist::CharacterFence& f,
                                               uint32_t targetMap, float x, float y)
{
    return TransferIn(rec, f, targetMap, x, y, nullptr);
}

PResult<Unit> PgGameStore::IssueTransferTicket(const CharacterRecord& rec, const persist::CharacterFence& f,
                                              const persist::TransferTicketIssue& t)
{
    return TransferIn(rec, f, t.destination.map, t.x, t.y, &t);
}

PResult<Unit> PgGameStore::TransferIn(const CharacterRecord& rec, const persist::CharacterFence& f, uint32_t targetMap,
                                     float x, float y, const persist::TransferTicketIssue* ticket)
{
    namespace L = persist::lease;
    TakeOp();
    if (!persist::rules::ValidRecord(rec) || !L::ValidFence(f) || rec.id != f.characterId ||
        !persist::ValidTransferTarget(targetMap, x, y))
        return Error::InvalidInput;
    if (ticket && (!ValidDestination(ticket->destination) || ticket->ttlMs < 1 ||
                   ticket->ttlMs > persist::kMaxTransferTicketTtlMs || AllZero(ticket->transferId) ||
                   AllZero(ticket->ticketHash)))
        return Error::InvalidInput;
    pg::Tx t(*conn_);
    if (!t.begun()) return TxFail(*conn_);
    // characters -> character_leases locked and fenced FIRST: a lost lease wins over a replay.
    if (Error e = FenceIn(*conn_, f); e != Error::Ok) return e;
    persist::OpApplied op;
    bool replay = false;
    if (Error e = OpLookupIn(*conn_, f, curOp_, op, replay); e != Error::Ok) return e;
    if (replay) { lastOp_ = op; return Unit{}; }  // already applied: nothing written (dtor rolls back)
    if (ticket) {
        auto e = conn_->Exec("SELECT 1 FROM transfer_tickets WHERE transfer_id=$1", {Bytes(ticket->transferId)});
        if (!e.Ok()) return Error::Io;
        if (e.Rows() > 0) return Error::OpConflict;  // transfer ids are immutable: never reused by another op
    }
    auto m = conn_->Exec("SELECT map_id FROM characters WHERE id=$1", {Param::I(f.characterId)});  // row locked above
    if (!m.Ok() || m.Rows() != 1) return Error::Io;
    if (uint64_t(m.I(0, 0)) == targetMap) return Error::InvalidInput;  // not a transfer
    if (f.epoch >= L::kMaxEpoch) return Error::Io;                     // release could not bump the epoch
    CharacterRecord moved = rec;
    moved.mapId = int32_t(targetMap);
    moved.x = x;
    moved.y = y;
    if (Error e = SaveCharacterIn(*conn_, moved, &f); e != Error::Ok) return e;  // full record, StaleSnapshot rule
    if (Error e = OpRecordIn(*conn_, f, curOp_, 0, op); e != Error::Ok) return e;
    if (ticket) {
        // Ticket row in the same transaction: resulting data_version, DB-clock expiry, hash only (never the secret).
        int64_t now = 0;
        if (!DbNow(*conn_, now)) return Error::Io;
        int64_t tixExp = 0;  // merge: TTL CheckedExpiry (fail closed) AND v15 L::AddMs (NUM-02), refused before the insert
        if (!persist::expiry::CheckedExpiry(now, ticket->ttlMs, persist::kMaxTransferTicketTtlMs, tixExp)) return Error::Io;
        if (!L::AddMs(now, int64_t(ticket->ttlMs), tixExp)) return Error::Io;
        auto ins = conn_->Exec(
            "INSERT INTO transfer_tickets(transfer_id, character_id, account_id, op_id, fingerprint, source_node,"
            " source_boot, source_epoch, dest_world, dest_map, dest_region, result_data_version, ticket_hash,"
            " issued_db_ms, expires_db_ms, state) SELECT $1, id, account_id, $3, $4, $5, $6, $7, $8, $9, $10,"
            " data_version, $11, $12, $13, 0 FROM characters WHERE id=$2",
            {Bytes(ticket->transferId), Param::I(f.characterId), PU(curOp_.opId), PU(curOp_.fingerprint), PU(f.owner.node),
             PU(f.owner.boot), PU(f.epoch), PU(ticket->destination.world), Param::I(int64_t(ticket->destination.map)),
             PU(ticket->destination.region), Bytes(ticket->ticketHash), Param::I(now), Param::I(tixExp)});
        if (!ins.Ok() || ins.Affected() != 1) return Error::Io;
    }
    // Final fresh-clock recheck BEFORE the release: the release clears the owner, so the fence cannot match after
    // it. The lease row lock is held from FenceIn to COMMIT, so nothing changes between this check and the release.
    if (Error e = RecheckFenceIn(*conn_, f); e != Error::Ok) return e;
    auto rel = conn_->Exec("UPDATE character_leases SET party_end_db_ms=CASE WHEN party_epoch<>0 AND epoch=party_epoch AND party_end_db_ms=0 AND expires_db_ms>0 THEN LEAST(expires_db_ms, (extract(epoch from clock_timestamp()) * 1000)::bigint) ELSE party_end_db_ms END, owner_node=0, owner_boot=0,"
                           " epoch=epoch+1, expires_db_ms=0 WHERE character_id=$1 AND epoch=$2",  // v15 W1
                           {Param::I(f.characterId), PU(f.epoch)});
    if (!rel.Ok() || rel.Affected() != 1) return Error::Io;
    if (!t.Commit()) return Error::Io;
    lastOp_ = op;
    if (DropReplyForTest()) return Error::Io;
    return Unit{};
}

// ---------------- character leases ----------------

PResult<persist::CharacterLease> PgGameStore::AcquireCharacterLease(CharacterId id, const NodeIdentity& owner, uint32_t ttlMs)
{
    namespace L = persist::lease;
    if (id <= 0 || !L::ValidOwner(owner) || !L::ValidTtl(ttlMs)) return Error::InvalidInput;
    pg::Tx t(*conn_);
    if (!t.begun()) return TxFail(*conn_);
    if (requireRegistration_)
        if (Error e = CheckRegistered(*conn_, owner); e != Error::Ok) return e;
    // Lock order: (registry_nodes,) characters row first (also serializes two acquires of a character without a lease row yet).
    auto ch = conn_->Exec("SELECT 1 FROM characters WHERE id=$1 FOR UPDATE", {Param::I(id)});
    if (!ch.Ok()) return Error::Io;
    if (ch.Rows() == 0) return Error::NotFound;
    L::Row row;
    int64_t now = 0;
    if (!LockLease(*conn_, id, row) || !DbNow(*conn_, now)) return Error::Io;
    persist::CharacterLease l;
    l.characterId = id;
    l.owner = owner;
    l.dbNowMs = now;
    // merge: TTL CheckedExpiry (fail closed: clock > 0, ttl bounded, no overflow) AND v15 L::AddMs (NUM-02)
    if (!persist::expiry::CheckedExpiry(now, ttlMs, persist::kMaxCharacterLeaseTtlMs, l.expiresAtMs)) return Error::Io;
    if (!L::AddMs(now, int64_t(ttlMs), l.expiresAtMs)) return Error::Io;  // checked: no signed overflow
    L::Acquire d = L::DecideAcquire(row, owner, now);
    if (d == L::Acquire::Held) {
        // A claimed transfer that was never finalized within the window does not block a normal login.
        const int stale = StaleClaimIn(*conn_, id, row, now);
        if (stale < 0) return Error::Io;
        if (stale == 1) d = row.epoch >= L::kMaxEpoch ? L::Acquire::Overflow : L::Acquire::Takeover;
    } else if (d == L::Acquire::Keep) {
        // Same owner, but the live lease is a claimed transfer's: never Keep (it would reuse the claim's epoch).
        // Inside the window -> LeaseHeld; past it -> takeover with epoch + 1.
        const int live = LiveClaimIn(*conn_, id, row, now);
        if (live < 0) return Error::Io;
        if (live == 1) return Error::LeaseHeld;
        const int stale = StaleClaimIn(*conn_, id, row, now);
        if (stale < 0) return Error::Io;
        if (stale == 1) d = row.epoch >= L::kMaxEpoch ? L::Acquire::Overflow : L::Acquire::Takeover;
    }
    if (d == L::Acquire::Held) return Error::LeaseHeld;
    if (d == L::Acquire::Overflow) return Error::Io;
    l.epoch = d == L::Acquire::Insert ? 1 : d == L::Acquire::Keep ? row.epoch : row.epoch + 1;
    auto w = d == L::Acquire::Insert
        ? conn_->Exec("INSERT INTO character_leases(character_id, owner_node, owner_boot, epoch, expires_db_ms) VALUES($1,$2,$3,$4,$5)",
                      {Param::I(id), PU(owner.node), PU(owner.boot), PU(l.epoch), Param::I(l.expiresAtMs)})
        : d == L::Acquire::Keep
        ? conn_->Exec("UPDATE character_leases SET owner_node=$2, owner_boot=$3, epoch=$4, expires_db_ms=$5 WHERE character_id=$1",
                      {Param::I(id), PU(owner.node), PU(owner.boot), PU(l.epoch), Param::I(l.expiresAtMs)})
        // v15 W1: a Takeover ends the previous binding (Keep never writes the marker).
        : conn_->Exec("UPDATE character_leases SET owner_node=$2, owner_boot=$3, epoch=$4, expires_db_ms=$5, party_end_db_ms=CASE WHEN party_epoch<>0 AND epoch=party_epoch AND party_end_db_ms=0 AND expires_db_ms>0 THEN LEAST(expires_db_ms, $6) ELSE party_end_db_ms END WHERE character_id=$1",
                      {Param::I(id), PU(owner.node), PU(owner.boot), PU(l.epoch), Param::I(l.expiresAtMs), Param::I(now)});
    if (!w.Ok() || w.Affected() != 1) return Error::Io;
    // Normal login: outstanding handoff tickets of this character can no longer be redeemed (same transaction).
    if (!InvalidateTicketsIn(*conn_, id, now)) return Error::Io;
    {
        // Final fresh-clock check: a Keep must not extend a lease that expired during this transaction (no
        // revival; the caller retries and gets a takeover with epoch+1), and the reported time is the latest.
        int64_t fresh = 0;
        if (!DbNow(*conn_, fresh)) return Error::Io;
        if (d == L::Acquire::Keep && row.expiresDbMs <= fresh) return Error::Io;
        if (fresh >= l.expiresAtMs) return Error::Io;  // granted lease already expired: grant nothing
        l.dbNowMs = fresh;
    }
    if (!t.Commit()) return Error::Io;
    return l;
}

PResult<persist::CharacterLease> PgGameStore::RenewCharacterLease(const persist::CharacterFence& f, uint32_t ttlMs)
{
    namespace L = persist::lease;
    if (!L::ValidFence(f) || !L::ValidTtl(ttlMs)) return Error::InvalidInput;
    pg::Tx t(*conn_);
    if (!t.begun()) return TxFail(*conn_);
    if (requireRegistration_)
        if (Error e = CheckRegistered(*conn_, f.owner); e != Error::Ok) return e;
    L::Row row;
    int64_t now = 0;
    if (!LockLease(*conn_, f.characterId, row) || !DbNow(*conn_, now)) return Error::Io;
    if (Error e = L::CheckFence(row, f, now); e != Error::Ok) return e;  // never revives an expired lease
    persist::CharacterLease l;
    l.characterId = f.characterId;
    l.owner = f.owner;
    l.epoch = f.epoch;
    l.dbNowMs = now;
    // merge: TTL CheckedExpiry (fail closed: clock > 0, ttl bounded, no overflow) AND v15 L::AddMs (NUM-02)
    if (!persist::expiry::CheckedExpiry(now, ttlMs, persist::kMaxCharacterLeaseTtlMs, l.expiresAtMs)) return Error::Io;
    if (!L::AddMs(now, int64_t(ttlMs), l.expiresAtMs)) return Error::Io;  // checked: no signed overflow
    auto w = conn_->Exec("UPDATE character_leases SET expires_db_ms=$2 WHERE character_id=$1",
                         {Param::I(f.characterId), Param::I(l.expiresAtMs)});
    if (!w.Ok() || w.Affected() != 1) return Error::Io;
    // Final check with a fresh clock: the lease being renewed must still be unexpired now (never revive).
    int64_t fresh = 0;
    if (!DbNow(*conn_, fresh)) return Error::Io;
    if (Error e = L::CheckFence(row, f, fresh); e != Error::Ok) return e;  // rolls back
    l.dbNowMs = fresh;  // remaining = expiresAtMs - dbNowMs is then conservative
    if (!t.Commit()) return Error::Io;
    return l;
}

PResult<Unit> PgGameStore::ReleaseCharacterLease(const persist::CharacterFence& f)
{
    namespace L = persist::lease;
    if (!L::ValidFence(f)) return Error::InvalidInput;
    pg::Tx t(*conn_);
    if (!t.begun()) return TxFail(*conn_);
    L::Row row;
    if (!LockLease(*conn_, f.characterId, row)) return Error::Io;
    if (Error e = L::CheckRelease(row, f); e != Error::Ok) return e;
    auto w = conn_->Exec("UPDATE character_leases SET party_end_db_ms=CASE WHEN party_epoch<>0 AND epoch=party_epoch AND party_end_db_ms=0 AND expires_db_ms>0 THEN LEAST(expires_db_ms, (extract(epoch from clock_timestamp()) * 1000)::bigint) ELSE party_end_db_ms END, expires_db_ms=0 WHERE character_id=$1",
                         {Param::I(f.characterId)});  // v15 W1
    if (!w.Ok() || w.Affected() != 1 || !t.Commit()) return Error::Io;
    return Unit{};
}

PResult<Unit> PgGameStore::AddGold(CharacterId id, int64_t delta)
{
    // DB-side grant/charge: bumps data_version (older snapshots become stale); bounded to the uint32 gold range.
    constexpr int64_t kMaxGold = 0xffffffffLL;
    if (delta < -kMaxGold || delta > kMaxGold) return Error::InvalidInput;
    if (!conn_->Healthy()) conn_->Reset();
    pg::Tx t(*conn_);  // C3b P6: RC write; UPDATE and the NotFound/InvalidInput probe run under one guard
    if (!t.begun()) return TxFail(*conn_);
    auto r = conn_->Exec("UPDATE characters SET gold = gold + $2, data_version = data_version + 1"
                         " WHERE id=$1 AND gold + $2 BETWEEN 0 AND $3",
                         {Param::I(id), Param::I(delta), Param::I(kMaxGold)});
    if (!r.Ok()) return MapFail(r);
    if (r.Affected() == 1) return t.Commit() ? PResult<Unit>(Unit{}) : PResult<Unit>(Error::Io);
    auto e = conn_->Exec("SELECT 1 FROM characters WHERE id=$1", {Param::I(id)});
    if (!e.Ok() || !t.Commit()) return Error::Io;
    return e.Rows() == 1 ? Error::InvalidInput : Error::NotFound;
}

// ---------------- read-only character directory ----------------

PResult<persist::CharacterIdLookup> PgGameStore::LookupCharacterIdByName(const std::string& name)
{
    if (!persist::rules::ValidCharacterName(name)) return Error::InvalidInput;
    if (!conn_->Healthy()) conn_->Reset();
    pg::Tx t(*conn_);  // C3b P7: guarded RC, one statement, no row locks; matches ux_characters_name (lower(name))
    if (!t.begun()) return TxFail(*conn_);
    auto s = conn_->Exec("SELECT id FROM characters WHERE lower(name) = lower($1)", {Param::T(name)});
    if (!s.Ok() || s.Rows() > 1 || !t.Commit()) return Error::Io;
    persist::CharacterIdLookup out;
    if (s.Rows() == 1) {
        out.found = true;
        out.characterId = s.I(0, 0);
    }
    return out;
}

PResult<std::vector<persist::CharacterNameEntry>> PgGameStore::LookupCharacterNames(const std::vector<CharacterId>& ids)
{
    if (ids.size() > persist::kMaxCharacterNameLookup) return Error::InvalidInput;
    std::string arr = "{";
    for (size_t i = 0; i < ids.size(); i++) {
        if (ids[i] <= 0) return Error::InvalidInput;
        if (i) arr += ',';
        arr += std::to_string(ids[i]);
    }
    arr += '}';
    std::vector<persist::CharacterNameEntry> out;
    if (ids.empty()) return out;
    if (!conn_->Healthy()) conn_->Reset();
    pg::Tx t(*conn_);  // C3b P8: guarded RC, one statement
    if (!t.begun()) return TxFail(*conn_);
    auto s = conn_->Exec("SELECT id, name FROM characters WHERE id = ANY($1::bigint[]) ORDER BY id", {Param::T(arr)});
    if (!s.Ok() || !t.Commit()) return Error::Io;
    for (int k = 0; k < s.Rows(); k++) out.push_back({s.I(k, 0), s.Text(k, 1)});
    return out;
}

PResult<persist::AppliedOpLookup> PgGameStore::LookupAppliedOp(CharacterId characterId, uint64_t opId)
{
    if (characterId <= 0 || opId == 0) return Error::InvalidInput;
    if (!conn_->Healthy()) conn_->Reset();
    pg::Tx t(*conn_);  // C3b P9: guarded RC, one statement
    if (!t.begun()) return TxFail(*conn_);
    auto s = conn_->Exec("SELECT COUNT(*), COALESCE(SUM(CASE WHEN op_id=$2 THEN 1 ELSE 0 END), 0), COALESCE(MAX(CASE WHEN op_id=$2 THEN fingerprint END), 0) FROM character_applied_ops WHERE character_id=$1", {Param::I(characterId), PU(opId)});
    if (!s.Ok() || s.Rows() != 1 || !t.Commit()) return Error::Io;
    persist::AppliedOpLookup out;
    out.ringSize = int(s.I(0, 0));
    out.found = s.I(0, 1) != 0;
    if (out.found) out.fingerprint = U(s.I(0, 2));
    return out;
}

// ---------------- guilds ----------------

PResult<GuildId> PgGameStore::CreateGuild(CharacterId leader, const std::string& name)
{
    if (!persist::rules::ValidIdent(name, 2, 15)) return Error::InvalidInput;
    pg::Tx t(*conn_);
    if (!t.begun()) return TxFail(*conn_);
    GuildId g = 0;
    if (Error e = CreateGuildIn(*conn_, leader, name, g); e != Error::Ok) return e;
    if (!t.Commit()) return Error::Io;
    return g;
}

PResult<GuildId> PgGameStore::SaveCharacterAndCreateGuild(const CharacterRecord& rec, const std::string& guildName)
{
    return SaveAndCreateGuild(rec, guildName, nullptr);
}

PResult<GuildId> PgGameStore::SaveCharacterAndCreateGuild(const CharacterRecord& rec, const std::string& guildName,
                                                          const persist::CharacterFence& f)
{
    TakeOp();
    if (!persist::lease::ValidFence(f) || rec.id != f.characterId) return Error::InvalidInput;
    return SaveAndCreateGuild(rec, guildName, &f);
}

PResult<GuildId> PgGameStore::SaveAndCreateGuild(const CharacterRecord& rec, const std::string& guildName,
                                                 const persist::CharacterFence* fence)
{
    // Same check order as the SQLite path: the save (and its validation) first, then the guild.
    if (!persist::rules::ValidRecord(rec)) return Error::InvalidInput;
    pg::Tx t(*conn_);
    if (!t.begun()) return TxFail(*conn_);
    persist::OpApplied op;
    if (fence && !curOp_.Empty()) {
        // characters -> character_leases locked and fenced FIRST: a lost lease wins over a replay.
        if (Error e = FenceIn(*conn_, *fence); e != Error::Ok) return e;
        bool replay = false;
        if (Error e = OpLookupIn(*conn_, *fence, curOp_, op, replay); e != Error::Ok) return e;
        if (replay) { lastOp_ = op; return GuildId(op.value); }  // already applied: nothing written
    }
    if (Error e = SaveCharacterIn(*conn_, rec, fence); e != Error::Ok) return e;
    if (!persist::rules::ValidIdent(guildName, 2, 15)) return Error::InvalidInput;
    GuildId g = 0;
    if (Error e = CreateGuildIn(*conn_, rec.id, guildName, g); e != Error::Ok) return e;
    if (fence) if (Error e = OpRecordIn(*conn_, *fence, curOp_, g, op); e != Error::Ok) return e;
    if (fence) if (Error e = RecheckFenceIn(*conn_, *fence); e != Error::Ok) return e;  // final check before COMMIT
    if (!t.Commit()) return Error::Io;
    lastOp_ = op;
    if (fence && DropReplyForTest()) return Error::Io;
    return g;
}

PResult<Unit> PgGameStore::AddGuildMember(GuildId g, CharacterId member, size_t maxMembers)
{
    return AddMember(g, member, maxMembers, nullptr);
}

PResult<Unit> PgGameStore::AddGuildMember(GuildId g, CharacterId member, size_t maxMembers, const persist::CharacterFence& f)
{
    TakeOp();
    if (!persist::lease::ValidFence(f) || member != f.characterId) return Error::InvalidInput;
    return AddMember(g, member, maxMembers, &f);
}

PResult<Unit> PgGameStore::RemoveGuildMember(GuildId g, CharacterId member, const persist::CharacterFence& f)
{
    TakeOp();
    if (!persist::lease::ValidFence(f) || member != f.characterId) return Error::InvalidInput;
    return RemoveMember(g, member, &f);
}

PResult<Unit> PgGameStore::JoinGuildViaInvite(GuildId g, CharacterId member, CharacterId inviter, size_t maxMembers)
{
    if (inviter <= 0 || member <= 0 || inviter == member) return Error::InvalidInput;
    return AddMember(g, member, maxMembers, nullptr, inviter);
}

PResult<Unit> PgGameStore::JoinGuildViaInvite(GuildId g, CharacterId member, CharacterId inviter, size_t maxMembers,
                                              const persist::CharacterFence& f)
{
    TakeOp();
    if (!persist::lease::ValidFence(f) || member != f.characterId) return Error::InvalidInput;
    if (inviter <= 0 || inviter == member) return Error::InvalidInput;
    return AddMember(g, member, maxMembers, &f, inviter);
}

// inviter != 0 (R-31): after the guild row lock (which every rank change / kick / leave of this guild also takes),
// the inviter must still be a Leader/Officer member of g, in the same transaction.
PResult<Unit> PgGameStore::AddMember(GuildId g, CharacterId member, size_t maxMembers, const persist::CharacterFence* fence,
                                     CharacterId inviter)
{
    pg::Tx t(*conn_);
    if (!t.begun()) return TxFail(*conn_);
    // Fenced: characters -> character_leases -> guild row (same order as the fenced save / guild create).
    if (fence) if (Error e = FenceIn(*conn_, *fence); e != Error::Ok) return e == Error::NotFound ? Error::ForeignKey : e;
    persist::OpApplied op;
    bool replay = false;
    if (fence) if (Error e = OpLookupIn(*conn_, *fence, curOp_, op, replay); e != Error::Ok) return e;
    if (replay) { lastOp_ = op; return Unit{}; }  // already applied: nothing written (dtor rolls back)
    // Guild row lock first: concurrent joins of the same guild serialize here, so the count below is exact.
    int locked = LockGuild(*conn_, g);
    if (locked < 0) return Error::Io;
    if (locked == 0) return Error::NotFound;
    if (inviter != 0) {
        const int ir = RankIn(*conn_, g, inviter);
        if (ir == -2) return Error::Io;
#ifndef MMO_R31_MUTANT_NO_INVITER_MEMBER
        if (ir == -1) return Error::NotInGuild;  // the inviter left / was kicked
#endif
#ifndef MMO_R31_MUTANT_NO_INVITER_RANK
        if (ir != int(GuildRank::Leader) && ir != int(GuildRank::Officer)) return Error::NotAuthorized;  // demoted
#endif
    }
    int exists = CharacterExists(*conn_, member);
    if (exists < 0) return Error::Io;
    if (exists == 0) return Error::ForeignKey;
    int64_t cur = GuildOf(*conn_, member);
    if (cur < 0) return Error::Io;
#ifndef MMO_R31_MUTANT_NO_TARGET_GUILDLESS
    if (cur > 0) return Error::AlreadyInGuild;
#endif
    auto n = conn_->Exec("SELECT COUNT(*) FROM guild_members WHERE guild_id=$1", {Param::I(g)});
    if (!n.Ok() || n.Rows() != 1) return Error::Io;
#ifndef MMO_R31_MUTANT_NO_GUILD_FULL
    if (uint64_t(n.I(0, 0)) >= uint64_t(maxMembers)) return Error::GuildFull;
#endif
    auto ins = conn_->Exec("INSERT INTO guild_members(guild_id, character_id, rank) VALUES($1,$2,$3)",
                           {Param::I(g), Param::I(member), Param::I(int64_t(GuildRank::Member))});
    if (!ins.Ok()) return MapFail(ins);
    if (fence) if (Error e = OpRecordIn(*conn_, *fence, curOp_, 0, op); e != Error::Ok) return e;
    if (fence) if (Error e = RecheckFenceIn(*conn_, *fence); e != Error::Ok) return e;  // final check before COMMIT
    if (!t.Commit()) return Error::Io;
    lastOp_ = op;
    if (fence && DropReplyForTest()) return Error::Io;
    return Unit{};
}

PResult<Unit> PgGameStore::RemoveGuildMember(GuildId g, CharacterId member)
{
    return RemoveMember(g, member, nullptr);
}

PResult<Unit> PgGameStore::RemoveMember(GuildId g, CharacterId member, const persist::CharacterFence* fence)
{
    pg::Tx t(*conn_);
    if (!t.begun()) return TxFail(*conn_);
    if (fence) if (Error e = FenceIn(*conn_, *fence); e != Error::Ok) return e == Error::NotFound ? Error::NotInGuild : e;
    persist::OpApplied op;
    bool replay = false;
    if (fence) if (Error e = OpLookupIn(*conn_, *fence, curOp_, op, replay); e != Error::Ok) return e;
    if (replay) { lastOp_ = op; return Unit{}; }  // already applied: nothing written (dtor rolls back)
    if (LockGuild(*conn_, g) < 0) return Error::Io;
    int rank = RankIn(*conn_, g, member);
    if (rank == -2) return Error::Io;
    if (rank == -1) return Error::NotInGuild;
    bool ok = rank == int(GuildRank::Leader)
        ? conn_->Exec("DELETE FROM guilds WHERE id=$1", {Param::I(g)}).Ok()  // cascades to members
        : conn_->Exec("DELETE FROM guild_members WHERE guild_id=$1 AND character_id=$2", {Param::I(g), Param::I(member)}).Ok();
    if (!ok) return Error::Io;
    if (fence) if (Error e = OpRecordIn(*conn_, *fence, curOp_, 0, op); e != Error::Ok) return e;
    if (fence) if (Error e = RecheckFenceIn(*conn_, *fence); e != Error::Ok) return e;  // final check before COMMIT
    if (!t.Commit()) return Error::Io;
    lastOp_ = op;
    if (fence && DropReplyForTest()) return Error::Io;
    return Unit{};
}

namespace {

// Locks the guild row (FOR UPDATE: guilds before guild_members), then Ok iff `actor` is the CURRENT durable leader
// (guilds.leader_id == actor AND its guild_members rank is Leader). Unknown guild -> NotFound; otherwise NotAuthorized.
Error GuildLeaderActorIn(pg::Conn& c, GuildId g, CharacterId actor)
{
    auto s = c.Exec("SELECT leader_id FROM guilds WHERE id=$1 FOR UPDATE", {Param::I(g)});
    if (!s.Ok()) return Error::Io;
    if (s.Rows() == 0) return Error::NotFound;
    if (CharacterId(s.I(0, 0)) != actor) return Error::NotAuthorized;
    int rank = RankIn(c, g, actor);
    if (rank == -2) return Error::Io;
    if (rank != int(GuildRank::Leader)) return Error::NotAuthorized;
    return Error::Ok;
}

} // namespace

PResult<Unit> PgGameStore::SetGuildRank(GuildId g, CharacterId member, GuildRank rank)
{
    return SetRank(g, member, rank, nullptr);
}

PResult<Unit> PgGameStore::SetGuildRank(GuildId g, CharacterId member, GuildRank rank, const persist::CharacterFence& f)
{
    TakeOp();
    if (!persist::lease::ValidFence(f)) return Error::InvalidInput;
    return SetRank(g, member, rank, &f);
}

PResult<Unit> PgGameStore::SetRank(GuildId g, CharacterId member, GuildRank rank, const persist::CharacterFence* fence)
{
    if (rank != GuildRank::Member && rank != GuildRank::Officer) return Error::InvalidInput;
    pg::Tx t(*conn_);
    if (!t.begun()) return TxFail(*conn_);
    // Fenced: actor characters -> character_leases -> guild row.
    if (fence) if (Error e = FenceIn(*conn_, *fence); e != Error::Ok) return e == Error::NotFound ? Error::ForeignKey : e;
    persist::OpApplied op;
    bool replay = false;
    if (fence) if (Error e = OpLookupIn(*conn_, *fence, curOp_, op, replay); e != Error::Ok) return e;
    if (replay) { lastOp_ = op; return Unit{}; }  // already applied: nothing written (dtor rolls back)
    if (fence) {
        // Actor authorization under the guild row lock: current durable leader only; may not change its own rank.
        if (Error e = GuildLeaderActorIn(*conn_, g, fence->characterId); e != Error::Ok) return e;
        if (member == fence->characterId) return Error::NotAuthorized;
    } else if (LockGuild(*conn_, g) < 0) return Error::Io;
    int cur = RankIn(*conn_, g, member);
    if (cur == -2) return Error::Io;
    if (cur == -1) return Error::NotInGuild;
    if (cur == int(GuildRank::Leader)) return Error::InvalidInput;  // use TransferGuildLeader
    if (!conn_->Exec("UPDATE guild_members SET rank=$3 WHERE guild_id=$1 AND character_id=$2",
                     {Param::I(g), Param::I(member), Param::I(int64_t(rank))}).Ok())
        return Error::Io;
    if (fence) if (Error e = OpRecordIn(*conn_, *fence, curOp_, 0, op); e != Error::Ok) return e;
    if (fence) if (Error e = RecheckFenceIn(*conn_, *fence); e != Error::Ok) return e;  // final check before COMMIT
    if (!t.Commit()) return Error::Io;
    lastOp_ = op;
    if (fence && DropReplyForTest()) return Error::Io;
    return Unit{};
}

PResult<Unit> PgGameStore::TransferGuildLeader(GuildId g, CharacterId newLeader)
{
    return TransferLeader(g, newLeader, nullptr);
}

PResult<Unit> PgGameStore::TransferGuildLeader(GuildId g, CharacterId newLeader, const persist::CharacterFence& f)
{
    TakeOp();
    if (!persist::lease::ValidFence(f)) return Error::InvalidInput;
    return TransferLeader(g, newLeader, &f);
}

PResult<Unit> PgGameStore::TransferLeader(GuildId g, CharacterId newLeader, const persist::CharacterFence* fence)
{
    pg::Tx t(*conn_);
    if (!t.begun()) return TxFail(*conn_);
    if (fence) if (Error e = FenceIn(*conn_, *fence); e != Error::Ok) return e == Error::NotFound ? Error::ForeignKey : e;
    persist::OpApplied op;
    bool replay = false;
    if (fence) if (Error e = OpLookupIn(*conn_, *fence, curOp_, op, replay); e != Error::Ok) return e;
    if (replay) { lastOp_ = op; return Unit{}; }  // already applied: nothing written (dtor rolls back)
    if (fence) {
        // Actor authorization under the guild row lock: only the current durable leader may transfer.
        if (Error e = GuildLeaderActorIn(*conn_, g, fence->characterId); e != Error::Ok) return e;
    } else if (LockGuild(*conn_, g) < 0) return Error::Io;
    int cur = RankIn(*conn_, g, newLeader);
    if (cur == -2) return Error::Io;
    if (cur == -1) return Error::NotInGuild;
    // Already leader: a no-op, but (like SQLite) a fenced call still records the op, rechecks the fence and COMMITs
    // so an identical retry reports AlreadyApplied on both engines.
    if (cur != int(GuildRank::Leader) &&
        (!conn_->Exec("UPDATE guild_members SET rank=$2 WHERE guild_id=$1 AND rank=$3",
                      {Param::I(g), Param::I(int64_t(GuildRank::Officer)), Param::I(int64_t(GuildRank::Leader))}).Ok() ||
         !conn_->Exec("UPDATE guild_members SET rank=$3 WHERE guild_id=$1 AND character_id=$2",
                      {Param::I(g), Param::I(newLeader), Param::I(int64_t(GuildRank::Leader))}).Ok() ||
         !conn_->Exec("UPDATE guilds SET leader_id=$2 WHERE id=$1", {Param::I(g), Param::I(newLeader)}).Ok()))
        return Error::Io;
    if (fence) if (Error e = OpRecordIn(*conn_, *fence, curOp_, 0, op); e != Error::Ok) return e;
    if (fence) if (Error e = RecheckFenceIn(*conn_, *fence); e != Error::Ok) return e;  // final check before COMMIT
    if (!t.Commit()) return Error::Io;
    lastOp_ = op;
    if (fence && DropReplyForTest()) return Error::Io;
    return Unit{};
}

PResult<Unit> PgGameStore::KickGuildMember(GuildId g, CharacterId target, const persist::CharacterFence& f)
{
    TakeOp();
    if (!persist::lease::ValidFence(f)) return Error::InvalidInput;
    pg::Tx t(*conn_);
    if (!t.begun()) return TxFail(*conn_);
    // Lock order: actor characters -> character_leases -> guild row (FOR UPDATE) -> guild_members.
    if (Error e = FenceIn(*conn_, f); e != Error::Ok) return e == Error::NotFound ? Error::ForeignKey : e;
    persist::OpApplied op;
    bool replay = false;
    if (Error e = OpLookupIn(*conn_, f, curOp_, op, replay); e != Error::Ok) return e;
    if (replay) { lastOp_ = op; return Unit{}; }  // already applied: nothing written (dtor rolls back)
    int locked = LockGuild(*conn_, g);
    if (locked < 0) return Error::Io;
    if (locked == 0) return Error::NotFound;
    int actorRank = RankIn(*conn_, g, f.characterId);
    int targetRank = RankIn(*conn_, g, target);
    if (actorRank == -2 || targetRank == -2) return Error::Io;
    if (Error e = persist::GuildKickDecision(actorRank, targetRank, target == f.characterId); e != Error::Ok) return e;
    if (!conn_->Exec("DELETE FROM guild_members WHERE guild_id=$1 AND character_id=$2", {Param::I(g), Param::I(target)}).Ok())
        return Error::Io;
    if (Error e = OpRecordIn(*conn_, f, curOp_, 0, op); e != Error::Ok) return e;
    if (Error e = RecheckFenceIn(*conn_, f); e != Error::Ok) return e;  // final check before COMMIT
    if (!t.Commit()) return Error::Io;
    lastOp_ = op;
    if (DropReplyForTest()) return Error::Io;
    return Unit{};
}

PResult<GuildRecord> PgGameStore::LoadGuild(GuildId g)
{
    pg::Tx t(*conn_, pg::Iso::RepeatableReadReadOnly);  // consistent read snapshot (RR fence protocol when capped)
    if (!t.begun()) return TxFail(*conn_);
    auto s = conn_->Exec("SELECT id, name, leader_id FROM guilds WHERE id=$1", {Param::I(g)});
    if (!s.Ok()) return Error::Io;
    if (s.Rows() == 0) return Error::NotFound;
    GuildRecord r;
    r.id = s.I(0, 0); r.name = s.Text(0, 1); r.leaderId = s.I(0, 2);
    auto m = conn_->Exec("SELECT m.character_id, c.name, m.rank FROM guild_members m JOIN characters c ON c.id = m.character_id"
                         " WHERE m.guild_id=$1 ORDER BY m.rank DESC, m.character_id",
                         {Param::I(g)});
    if (!m.Ok()) return Error::Io;
    for (int k = 0; k < m.Rows(); k++) r.members.push_back({m.I(k, 0), m.Text(k, 1), GuildRank(m.I(k, 2))});
    if (!t.Commit()) return Error::Io;
    return r;
}

PResult<GuildId> PgGameStore::FindGuildByCharacter(CharacterId c)
{
    if (!conn_->Healthy()) conn_->Reset();
    pg::Tx t(*conn_);  // C3b P11: guarded RC, one statement (GuildOf)
    if (!t.begun()) return TxFail(*conn_);
    int64_t g = GuildOf(*conn_, c);
    if (g < 0 || !t.Commit()) return Error::Io;
    if (g == 0) return Error::NotInGuild;
    return GuildId(g);
}

// ---------------- map-transfer handoff tickets (schema v12) ----------------

PResult<persist::TransferReceipt> PgGameStore::LookupTransferReceipt(const persist::TransferId& transferId)
{
    if (AllZero(transferId)) return Error::InvalidInput;
    if (!conn_->Healthy()) conn_->Reset();
    pg::Tx t(*conn_);  // C3b P12: guarded RC, one statement
    if (!t.begun()) return TxFail(*conn_);
    auto q = conn_->Exec("SELECT character_id, account_id, op_id, fingerprint, dest_world, dest_map, dest_region,"
                         " result_data_version, expires_db_ms, state FROM transfer_tickets WHERE transfer_id=$1",
                         {Bytes(transferId)});
    if (!q.Ok() || q.Rows() > 1 || !t.Commit()) return Error::Io;
    persist::TransferReceipt out;
    if (q.Rows() == 0) return out;
    out.found = true;
    out.characterId = q.I(0, 0);
    out.account = q.I(0, 1);
    out.opId = U(q.I(0, 2));
    out.fingerprint = U(q.I(0, 3));
    out.destination = {U(q.I(0, 4)), uint32_t(q.I(0, 5)), U(q.I(0, 6))};
    out.resultDataVersion = q.I(0, 7);
    out.expiresDbMs = q.I(0, 8);
    out.state = persist::TransferState(q.I(0, 9));
    return out;
}

PResult<persist::TransferClaimResult> PgGameStore::ClaimTransferTicket(const persist::TransferClaim& c, const NodeIdentity& owner,
                                                                      uint32_t leaseTtlMs)
{
    namespace L = persist::lease;
    using persist::TransferState;
    if (!L::ValidOwner(owner) || !L::ValidTtl(leaseTtlMs) || !ValidDestination(c.destination) || AllZero(c.clientAttempt))
        return Error::InvalidInput;
    pg::Tx t(*conn_);
    if (!t.begun()) return TxFail(*conn_);
    if (requireRegistration_)
        if (Error e = CheckRegistered(*conn_, owner); e != Error::Ok) return e;
    // Find the character of the ticket without a lock, then lock in the global order characters -> character_leases
    // -> transfer_tickets and re-read the ticket row under its lock (the hash and character are immutable).
    auto probe = conn_->Exec("SELECT character_id FROM transfer_tickets WHERE ticket_hash=$1", {Bytes(c.ticketHash)});
    if (!probe.Ok() || probe.Rows() > 1) return Error::Io;
    if (probe.Rows() == 0) return Error::TicketInvalid;
    persist::TransferClaimResult out;
    out.characterId = probe.I(0, 0);
    auto ch = conn_->Exec("SELECT map_id, data_version, account_id FROM characters WHERE id=$1 FOR UPDATE",
                          {Param::I(out.characterId)});
    if (!ch.Ok()) return Error::Io;
    if (ch.Rows() == 0) return Error::TicketInvalid;
    const int64_t mapId = ch.I(0, 0), dataVersion = ch.I(0, 1);
    const AccountId charAccount = ch.I(0, 2);
    L::Row row;
    if (!LockLease(*conn_, out.characterId, row)) return Error::Io;
    auto q = conn_->Exec("SELECT transfer_id, character_id, account_id, dest_world, dest_map, dest_region, result_data_version,"
                         " expires_db_ms, state, claim_attempt, claim_node, claim_boot, claim_epoch FROM transfer_tickets"
                         " WHERE ticket_hash=$1 FOR UPDATE", {Bytes(c.ticketHash)});
    if (!q.Ok() || q.Rows() > 1) return Error::Io;
    if (q.Rows() == 0) return Error::TicketInvalid;  // purged meanwhile
    if (!ReadBytes(q, 0, 0, out.transferId) || q.I(0, 1) != out.characterId) return Error::Io;
    out.account = q.I(0, 2);
    const persist::TransferDestination dest{U(q.I(0, 3)), uint32_t(q.I(0, 4)), U(q.I(0, 5))};
    const int64_t resultVersion = q.I(0, 6), expires = q.I(0, 7), state = q.I(0, 8);
    persist::TransferAttempt claimAttempt{};
    const bool hasAttempt = ReadBytes(q, 0, 9, claimAttempt);
    const uint64_t claimNode = U(q.I(0, 10)), claimBoot = U(q.I(0, 11)), claimEpoch = U(q.I(0, 12));
    int64_t now = 0;
    if (!DbNow(*conn_, now)) return Error::Io;  // clock read after every lock
    if (!(dest == c.destination)) return Error::TicketInvalid;
    if (state == int64_t(TransferState::Invalidated)) return Error::TicketInvalid;
    if (state == int64_t(TransferState::Finalized)) return Error::TicketConsumed;
    if (state == int64_t(TransferState::Claimed)) {
        // Idempotent per client attempt: the same attempt gets its claim back while that lease is still live.
        if (!hasAttempt || claimAttempt != c.clientAttempt) return Error::TicketConsumed;
        if (!row.exists || row.node != claimNode || row.boot != claimBoot || row.epoch != claimEpoch ||
            row.expiresDbMs <= now || claimNode != owner.node || claimBoot != owner.boot)
            return Error::TicketConsumed;
        out.lease.characterId = out.characterId;
        out.lease.owner = owner;
        out.lease.epoch = row.epoch;
        out.lease.expiresAtMs = row.expiresDbMs;
        out.lease.dbNowMs = now;
        out.alreadyClaimed = true;
        return out;  // nothing written (dtor rolls back)
    }
    if (state != int64_t(TransferState::Issued)) return Error::Io;
    if (now >= expires) return Error::TicketExpired;
    if (uint64_t(mapId) != dest.map || dataVersion != resultVersion || charAccount != out.account) return Error::TicketInvalid;
    if (row.exists && row.expiresDbMs > now) return Error::LeaseHeld;  // exclusive: never Keep, even for owner itself
    if (row.exists && row.epoch >= L::kMaxEpoch) return Error::Io;
    out.lease.characterId = out.characterId;
    out.lease.owner = owner;
    out.lease.epoch = row.exists ? row.epoch + 1 : 1;
    // merge: TTL CheckedExpiry (fail closed) AND v15 L::AddMs (NUM-02) for the claim lease; finalize_by stays L::AddMs
    if (!persist::expiry::CheckedExpiry(now, leaseTtlMs, persist::kMaxCharacterLeaseTtlMs, out.lease.expiresAtMs))
        return Error::Io;
    if (!L::AddMs(now, int64_t(leaseTtlMs), out.lease.expiresAtMs)) return Error::Io;  // checked: no signed overflow
    int64_t finalizeBy = 0;
    if (!L::AddMs(now, int64_t(persist::kTransferFinalizeWindowMs), finalizeBy)) return Error::Io;
    auto w = row.exists
        ? conn_->Exec("UPDATE character_leases SET owner_node=$2, owner_boot=$3, epoch=$4, expires_db_ms=$5, party_end_db_ms=CASE WHEN party_epoch<>0 AND epoch=party_epoch AND party_end_db_ms=0 AND expires_db_ms>0 THEN LEAST(expires_db_ms, $6) ELSE party_end_db_ms END WHERE character_id=$1",
                      {Param::I(out.characterId), PU(owner.node), PU(owner.boot), PU(out.lease.epoch), Param::I(out.lease.expiresAtMs),
                       Param::I(now)})
        : conn_->Exec("INSERT INTO character_leases(character_id, owner_node, owner_boot, epoch, expires_db_ms) VALUES($1,$2,$3,$4,$5)",
                      {Param::I(out.characterId), PU(owner.node), PU(owner.boot), PU(out.lease.epoch), Param::I(out.lease.expiresAtMs)});
    if (!w.Ok() || w.Affected() != 1) return Error::Io;
    auto u = conn_->Exec("UPDATE transfer_tickets SET state=1, claim_attempt=$2, claim_node=$3, claim_boot=$4, claim_epoch=$5,"
                         " claimed_db_ms=$6, finalize_by_db_ms=$7 WHERE transfer_id=$1 AND state=0",  // v15 deadline
                         {Bytes(out.transferId), Bytes(c.clientAttempt), PU(owner.node), PU(owner.boot), PU(out.lease.epoch),
                          Param::I(now), Param::I(finalizeBy)});
    if (!u.Ok() || u.Affected() != 1) return Error::Io;
    int64_t fresh = 0;  // final check: the granted lease must still be unexpired
    if (!DbNow(*conn_, fresh) || fresh >= out.lease.expiresAtMs) return Error::Io;
    out.lease.dbNowMs = fresh;
    if (!t.Commit()) return Error::Io;
    return out;
}

PResult<Unit> PgGameStore::FinalizeTransferClaim(const persist::TransferId& transferId, const persist::TransferAttempt& clientAttempt,
                                                const persist::CharacterFence& f)
{
    using persist::TransferState;
    if (!persist::lease::ValidFence(f) || AllZero(transferId) || AllZero(clientAttempt)) return Error::InvalidInput;
    pg::Tx t(*conn_);
    if (!t.begun()) return TxFail(*conn_);
    if (Error e = FenceIn(*conn_, f); e != Error::Ok) return e == Error::NotFound ? Error::TicketInvalid : e;
    auto q = conn_->Exec("SELECT character_id, state, claim_attempt, claim_node, claim_boot, claim_epoch FROM transfer_tickets"
                         " WHERE transfer_id=$1 FOR UPDATE", {Bytes(transferId)});
    if (!q.Ok() || q.Rows() > 1) return Error::Io;
    if (q.Rows() == 0) return Error::TicketInvalid;
    persist::TransferAttempt attempt{};
    const bool hasAttempt = ReadBytes(q, 0, 2, attempt);
    const int64_t state = q.I(0, 1);
    if (q.I(0, 0) != f.characterId || state == int64_t(TransferState::Invalidated) || state == int64_t(TransferState::Issued))
        return Error::TicketInvalid;
    if (!hasAttempt || attempt != clientAttempt) return Error::TicketConsumed;
    if (U(q.I(0, 3)) != f.owner.node || U(q.I(0, 4)) != f.owner.boot || U(q.I(0, 5)) != f.epoch) return Error::TicketInvalid;
    if (state == int64_t(TransferState::Finalized)) return Unit{};  // idempotent (dtor rolls back)
    int64_t now = 0;
    if (!DbNow(*conn_, now)) return Error::Io;
    auto u = conn_->Exec("UPDATE transfer_tickets SET state=2, ended_db_ms=$2 WHERE transfer_id=$1 AND state=1",
                         {Bytes(transferId), Param::I(now)});
    if (!u.Ok() || u.Affected() != 1) return Error::Io;
    if (Error e = RecheckFenceIn(*conn_, f); e != Error::Ok) return e;
    if (!t.Commit()) return Error::Io;
    return Unit{};
}

PResult<size_t> PgGameStore::PurgeTransferTickets(size_t limit)
{
    if (limit < 1 || limit > persist::kMaxTransferPurgeBatch) return Error::InvalidInput;
    pg::Tx t(*conn_);
    if (!t.begun()) return TxFail(*conn_);
    int64_t now = 0;
    if (!DbNow(*conn_, now)) return Error::Io;
    // SKIP LOCKED: a row being claimed/finalized right now is left for a later batch (it is not expired anyway).
    auto d = conn_->Exec("DELETE FROM transfer_tickets WHERE transfer_id IN (SELECT transfer_id FROM transfer_tickets"
                         " WHERE expires_db_ms <= $1 ORDER BY expires_db_ms LIMIT $2 FOR UPDATE SKIP LOCKED)",
                         {Param::I(now - persist::kTransferTicketRetentionMs), Param::I(int64_t(limit))});
    if (!d.Ok()) return Error::Io;
    const size_t n = size_t(d.Affected());
    if (!t.Commit()) return Error::Io;
    return n;
}


// ---- GM extension (GameStore.h). Explicit provisioning only; Open / ApplyPgSchema never create these tables. ----
namespace {
// 1 = present at kGmExtensionVersion, 0 = absent, -1 = partial / other version, -2 = read error.
int PgGmExtensionState(pg::Conn& c)
{
    auto t = c.Exec("SELECT (to_regclass('gm_extension') IS NOT NULL)::int + (to_regclass('gm_accounts') IS NOT NULL)::int");
    if (!t.Ok() || t.Rows() != 1) return -2;
    const int64_t n = t.I(0, 0);
    if (n == 0) return 0;
    if (n != 2) return -1;
    auto v = c.Exec("SELECT version FROM gm_extension WHERE id = 1");
    if (!v.Ok()) return -2;
    if (v.Rows() != 1) return -1;
    return v.I(0, 0) == persist::kGmExtensionVersion ? 1 : -1;
}
}  // namespace

PResult<int> PgGameStore::LoadGmLevel(AccountId account)
{
    if (account <= 0) return 0;
    if (!conn_->Healthy()) conn_->Reset();
    pg::Tx t(*conn_, pg::Iso::RepeatableReadReadOnly);  // guarded read scope (C3b)
    if (!t.begun()) return TxFail(*conn_);
    const int st = PgGmExtensionState(*conn_);
    if (st == -2) return Error::Io;
    if (st != 1) return t.Commit() ? PResult<int>(0) : PResult<int>(Error::Io);
    auto s = conn_->Exec("SELECT gm_level FROM gm_accounts WHERE account_id = $1", {Param::I(account)});
    if (!s.Ok() || s.Rows() > 1 || !t.Commit()) return Error::Io;
    if (s.Rows() == 0) return 0;
    const int64_t level = s.I(0, 0);
    return (level >= 1 && level <= persist::kMaxGmLevel) ? int(level) : 0;
}

PResult<Unit> PgGameStore::ProvisionGmExtension()
{
    if (!conn_->Healthy()) conn_->Reset();
    pg::Tx tx(*conn_);
    if (!tx.begun()) return TxFail(*conn_);
    // Serializes concurrent provisioning runs (transaction-scoped advisory lock).
    if (!conn_->Exec("SELECT pg_advisory_xact_lock(7213001)").Ok()) return Error::Io;
    const int st = PgGmExtensionState(*conn_);
    if (st == 1) return Unit{};
    if (st != 0) return st == -1 ? Error::InvalidInput : Error::Io;
    const std::string ddl =
        "CREATE TABLE gm_extension (id INTEGER PRIMARY KEY CHECK (id = 1), version INTEGER NOT NULL);"
        "CREATE TABLE gm_accounts ("
        "  account_id BIGINT PRIMARY KEY REFERENCES accounts(id) ON DELETE CASCADE,"
        "  gm_level INTEGER NOT NULL CHECK (gm_level BETWEEN 1 AND " + std::to_string(persist::kMaxGmLevel) + "));"
        "INSERT INTO gm_extension (id, version) VALUES (1, " + std::to_string(persist::kGmExtensionVersion) + ");";
    if (!conn_->Run(ddl)) return Error::Io;
    if (!tx.Commit()) return Error::Io;
    return Unit{};
}

PResult<Unit> PgGameStore::SetGmLevel(AccountId account, int level)
{
    if (account <= 0 || level < 0 || level > persist::kMaxGmLevel) return Error::InvalidInput;
    if (!conn_->Healthy()) conn_->Reset();
    pg::Tx tx(*conn_);
    if (!tx.begun()) return TxFail(*conn_);
    const int st = PgGmExtensionState(*conn_);
    if (st != 1) return st == 0 ? Error::NotFound : st == -1 ? Error::InvalidInput : Error::Io;
    auto a = conn_->Exec("SELECT 1 FROM accounts WHERE id = $1", {Param::I(account)});
    if (!a.Ok()) return Error::Io;
    if (a.Rows() == 0) return Error::ForeignKey;
    auto w = level == 0
        ? conn_->Exec("DELETE FROM gm_accounts WHERE account_id = $1", {Param::I(account)})
        : conn_->Exec("INSERT INTO gm_accounts (account_id, gm_level) VALUES ($1, $2) "
                      "ON CONFLICT (account_id) DO UPDATE SET gm_level = EXCLUDED.gm_level",
                      {Param::I(account), Param::I(level)});
    if (!w.Ok()) return Error::Io;
    if (!tx.Commit()) return Error::Io;
    return Unit{};
}

} // namespace mmo::store
