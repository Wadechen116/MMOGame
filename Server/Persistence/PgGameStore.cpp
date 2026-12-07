#include "PgGameStore.h"

#include "Crypto.h"
#include "PgWorldStore.h"  // ApplyPgSchema
#include "RepoRules.h"

#include <cstdio>
#include <cstdlib>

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

// Starts a consistent read snapshot inside an open transaction (must be its first statement).
bool ReadSnapshot(pg::Conn& c) { return c.Run("SET TRANSACTION ISOLATION LEVEL REPEATABLE READ, READ ONLY"); }

Error LoadCharacterIn(pg::Conn& c, CharacterId id, CharacterRecord& out)
{
    auto s = c.Exec(std::string("SELECT ") + kCharCols + " FROM characters WHERE id=$1", {Param::I(id)});
    if (!s.Ok()) return Error::Io;
    if (s.Rows() == 0) return Error::NotFound;
    out = ReadCharRow(s, 0);
    auto inv = c.Exec("SELECT slot, item_id, count FROM inventory WHERE character_id=$1 ORDER BY slot", {Param::I(id)});
    if (!inv.Ok()) return Error::Io;
    for (int k = 0; k < inv.Rows(); k++) out.inventory.push_back({int32_t(inv.I(k, 0)), int32_t(inv.I(k, 1)), int32_t(inv.I(k, 2))});
    auto eq = c.Exec("SELECT equip_slot, item_id FROM equipment WHERE character_id=$1 ORDER BY equip_slot", {Param::I(id)});
    if (!eq.Ok()) return Error::Io;
    for (int k = 0; k < eq.Rows(); k++) out.equipment.push_back({int32_t(eq.I(k, 0)), int32_t(eq.I(k, 1))});
    return Error::Ok;
}

// Inside an open transaction; rec already validated.
Error SaveCharacterIn(pg::Conn& c, const CharacterRecord& r)
{
    // Fencing against DB-side grants: lock the row, then refuse a snapshot older than the stored data_version.
    auto v = c.Exec("SELECT data_version FROM characters WHERE id=$1 FOR UPDATE", {Param::I(r.id)});
    if (!v.Ok()) return Error::Io;
    if (v.Rows() == 0) return Error::NotFound;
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

// ---------------- accounts ----------------

PResult<AccountId> PgGameStore::CreateAccount(const std::string& username, const std::string& password)
{
    if (!persist::rules::ValidIdent(username, 3, 31) || password.size() < 6 || password.size() > 63) return Error::InvalidInput;
    std::string hash;
    try { hash = persist::crypto::HashPassword(password, iterations_); } catch (const persist::crypto::CryptoError&) { return Error::Io; }
    if (!conn_->Healthy()) conn_->Reset();
    auto r = conn_->Exec("INSERT INTO accounts(username, password_hash) VALUES($1,$2) RETURNING id", {Param::T(username), Param::T(hash)});
    if (!r.Ok()) return MapFail(r);
    if (r.Rows() != 1) return Error::Io;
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
        auto s = conn_->Exec("SELECT id, password_hash FROM accounts WHERE lower(username) = lower($1)", {Param::T(username)});
        if (!s.Ok()) return Error::Io;
        if (s.Rows() == 0) {
            persist::crypto::VerifyPassword(password, dummy());
            return Error::InvalidCredentials;
        }
        const AccountId id = s.I(0, 0);
        const std::string stored = s.Text(0, 1);
        if (!persist::crypto::VerifyPassword(password, stored)) return Error::InvalidCredentials;
        if (persist::crypto::NeedsRehash(stored, iterations_)) {
            // Best effort: login still succeeds if the upgrade write fails.
            conn_->Exec("UPDATE accounts SET password_hash=$2 WHERE id=$1",
                        {Param::I(id), Param::T(persist::crypto::HashPassword(password, iterations_))});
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
    auto r = conn_->Exec("INSERT INTO characters(account_id, name, class_id) VALUES($1,$2,$3) RETURNING id",
                         {Param::I(account), Param::T(name), Param::I(classId)});
    if (!r.Ok()) return MapFail(r);
    if (r.Rows() != 1) return Error::Io;
    return CharacterId(r.I(0, 0));
}

PResult<std::vector<CharacterRecord>> PgGameStore::ListCharacters(AccountId account)
{
    if (!conn_->Healthy()) conn_->Reset();
    auto s = conn_->Exec(std::string("SELECT ") + kCharCols + " FROM characters WHERE account_id=$1 ORDER BY id", {Param::I(account)});
    if (!s.Ok()) return Error::Io;
    std::vector<CharacterRecord> out;
    for (int k = 0; k < s.Rows(); k++) out.push_back(ReadCharRow(s, k));
    return out;
}

PResult<CharacterRecord> PgGameStore::LoadCharacter(CharacterId id)
{
    pg::Tx t(*conn_);
    if (!t.begun() || !ReadSnapshot(*conn_)) return Error::Io;
    CharacterRecord r;
    if (Error e = LoadCharacterIn(*conn_, id, r); e != Error::Ok) return e;
    if (!t.Commit()) return Error::Io;
    return r;
}

PResult<Unit> PgGameStore::SaveCharacter(const CharacterRecord& rec)
{
    if (!persist::rules::ValidRecord(rec)) return Error::InvalidInput;
    pg::Tx t(*conn_);
    if (!t.begun()) return Error::Io;
    if (Error e = SaveCharacterIn(*conn_, rec); e != Error::Ok) return e;
    if (!t.Commit()) return Error::Io;
    return Unit{};
}

PResult<Unit> PgGameStore::AddGold(CharacterId id, int64_t delta)
{
    // DB-side grant/charge: bumps data_version (older snapshots become stale); bounded to the uint32 gold range.
    constexpr int64_t kMaxGold = 0xffffffffLL;
    if (delta < -kMaxGold || delta > kMaxGold) return Error::InvalidInput;
    if (!conn_->Healthy()) conn_->Reset();
    auto r = conn_->Exec("UPDATE characters SET gold = gold + $2, data_version = data_version + 1"
                         " WHERE id=$1 AND gold + $2 BETWEEN 0 AND $3",
                         {Param::I(id), Param::I(delta), Param::I(kMaxGold)});
    if (!r.Ok()) return MapFail(r);
    if (r.Affected() == 1) return Unit{};
    auto e = conn_->Exec("SELECT 1 FROM characters WHERE id=$1", {Param::I(id)});
    if (!e.Ok()) return Error::Io;
    return e.Rows() == 1 ? Error::InvalidInput : Error::NotFound;
}

// ---------------- guilds ----------------

PResult<GuildId> PgGameStore::CreateGuild(CharacterId leader, const std::string& name)
{
    if (!persist::rules::ValidIdent(name, 2, 15)) return Error::InvalidInput;
    pg::Tx t(*conn_);
    if (!t.begun()) return Error::Io;
    GuildId g = 0;
    if (Error e = CreateGuildIn(*conn_, leader, name, g); e != Error::Ok) return e;
    if (!t.Commit()) return Error::Io;
    return g;
}

PResult<GuildId> PgGameStore::SaveCharacterAndCreateGuild(const CharacterRecord& rec, const std::string& guildName)
{
    // Same check order as the SQLite path: the save (and its validation) first, then the guild.
    if (!persist::rules::ValidRecord(rec)) return Error::InvalidInput;
    pg::Tx t(*conn_);
    if (!t.begun()) return Error::Io;
    if (Error e = SaveCharacterIn(*conn_, rec); e != Error::Ok) return e;
    if (!persist::rules::ValidIdent(guildName, 2, 15)) return Error::InvalidInput;
    GuildId g = 0;
    if (Error e = CreateGuildIn(*conn_, rec.id, guildName, g); e != Error::Ok) return e;
    if (!t.Commit()) return Error::Io;
    return g;
}

PResult<Unit> PgGameStore::AddGuildMember(GuildId g, CharacterId member, size_t maxMembers)
{
    pg::Tx t(*conn_);
    if (!t.begun()) return Error::Io;
    // Guild row lock first: concurrent joins of the same guild serialize here, so the count below is exact.
    int locked = LockGuild(*conn_, g);
    if (locked < 0) return Error::Io;
    if (locked == 0) return Error::NotFound;
    int exists = CharacterExists(*conn_, member);
    if (exists < 0) return Error::Io;
    if (exists == 0) return Error::ForeignKey;
    int64_t cur = GuildOf(*conn_, member);
    if (cur < 0) return Error::Io;
    if (cur > 0) return Error::AlreadyInGuild;
    auto n = conn_->Exec("SELECT COUNT(*) FROM guild_members WHERE guild_id=$1", {Param::I(g)});
    if (!n.Ok() || n.Rows() != 1) return Error::Io;
    if (uint64_t(n.I(0, 0)) >= uint64_t(maxMembers)) return Error::GuildFull;
    auto ins = conn_->Exec("INSERT INTO guild_members(guild_id, character_id, rank) VALUES($1,$2,$3)",
                           {Param::I(g), Param::I(member), Param::I(int64_t(GuildRank::Member))});
    if (!ins.Ok()) return MapFail(ins);
    if (!t.Commit()) return Error::Io;
    return Unit{};
}

PResult<Unit> PgGameStore::RemoveGuildMember(GuildId g, CharacterId member)
{
    pg::Tx t(*conn_);
    if (!t.begun()) return Error::Io;
    if (LockGuild(*conn_, g) < 0) return Error::Io;
    int rank = RankIn(*conn_, g, member);
    if (rank == -2) return Error::Io;
    if (rank == -1) return Error::NotInGuild;
    bool ok = rank == int(GuildRank::Leader)
        ? conn_->Exec("DELETE FROM guilds WHERE id=$1", {Param::I(g)}).Ok()  // cascades to members
        : conn_->Exec("DELETE FROM guild_members WHERE guild_id=$1 AND character_id=$2", {Param::I(g), Param::I(member)}).Ok();
    if (!ok || !t.Commit()) return Error::Io;
    return Unit{};
}

PResult<Unit> PgGameStore::SetGuildRank(GuildId g, CharacterId member, GuildRank rank)
{
    if (rank != GuildRank::Member && rank != GuildRank::Officer) return Error::InvalidInput;
    pg::Tx t(*conn_);
    if (!t.begun()) return Error::Io;
    if (LockGuild(*conn_, g) < 0) return Error::Io;
    int cur = RankIn(*conn_, g, member);
    if (cur == -2) return Error::Io;
    if (cur == -1) return Error::NotInGuild;
    if (cur == int(GuildRank::Leader)) return Error::InvalidInput;  // use TransferGuildLeader
    if (!conn_->Exec("UPDATE guild_members SET rank=$3 WHERE guild_id=$1 AND character_id=$2",
                     {Param::I(g), Param::I(member), Param::I(int64_t(rank))}).Ok() ||
        !t.Commit())
        return Error::Io;
    return Unit{};
}

PResult<Unit> PgGameStore::TransferGuildLeader(GuildId g, CharacterId newLeader)
{
    pg::Tx t(*conn_);
    if (!t.begun()) return Error::Io;
    if (LockGuild(*conn_, g) < 0) return Error::Io;
    int cur = RankIn(*conn_, g, newLeader);
    if (cur == -2) return Error::Io;
    if (cur == -1) return Error::NotInGuild;
    if (cur == int(GuildRank::Leader)) return Unit{};
    if (!conn_->Exec("UPDATE guild_members SET rank=$2 WHERE guild_id=$1 AND rank=$3",
                     {Param::I(g), Param::I(int64_t(GuildRank::Officer)), Param::I(int64_t(GuildRank::Leader))}).Ok() ||
        !conn_->Exec("UPDATE guild_members SET rank=$3 WHERE guild_id=$1 AND character_id=$2",
                     {Param::I(g), Param::I(newLeader), Param::I(int64_t(GuildRank::Leader))}).Ok() ||
        !conn_->Exec("UPDATE guilds SET leader_id=$2 WHERE id=$1", {Param::I(g), Param::I(newLeader)}).Ok() ||
        !t.Commit())
        return Error::Io;
    return Unit{};
}

PResult<GuildRecord> PgGameStore::LoadGuild(GuildId g)
{
    pg::Tx t(*conn_);
    if (!t.begun() || !ReadSnapshot(*conn_)) return Error::Io;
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
    int64_t g = GuildOf(*conn_, c);
    if (g < 0) return Error::Io;
    if (g == 0) return Error::NotInGuild;
    return GuildId(g);
}

} // namespace mmo::store
