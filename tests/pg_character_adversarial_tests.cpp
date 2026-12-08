// Real PostgreSQL character fencing boundaries. No daemon or unrelated schema is touched.
// MMO_PG_CONNINFO unset -> 77; configured failures / unsuccessful injection -> failure.
#include "PgGameStore.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace {
using namespace mmo;
using namespace mmo::persist;
using store::NodeIdentity;
using store::PgGameStore;
using pg::Param;

int checks = 0;
bool cleanupFailed = false;

void Check(bool value, const char* expression, int line)
{
    if (!value) throw std::runtime_error("line " + std::to_string(line) + ": " + expression);
    ++checks;
}
#define REQUIRE(c) Check(bool(c), #c, __LINE__)

std::string ConnectionEnvironment()
{
#ifdef _WIN32
    char* value = nullptr;
    size_t length = 0;
    if (_dupenv_s(&value, &length, "MMO_PG_CONNINFO") != 0)
        throw std::runtime_error("could not inspect PostgreSQL configuration");
    const std::string out = value ? value : "";
    std::free(value);
    return out;
#else
    const char* value = std::getenv("MMO_PG_CONNINFO");
    return value ? value : "";
#endif
}

int64_t Scalar(pg::Conn& c, const std::string& sql, const std::vector<Param>& params = {})
{
    auto r = c.Exec(sql, params);
    REQUIRE(r.Ok() && r.Rows() == 1 && !r.IsNull(0, 0));
    return r.I(0, 0);
}

std::string Text(pg::Conn& c, const std::string& sql, CharacterId id)
{
    auto r = c.Exec(sql, {Param::I(id)});
    REQUIRE(r.Ok() && r.Rows() == 1 && !r.IsNull(0, 0));
    return r.Text(0, 0);
}

std::unique_ptr<PgGameStore> Open(const std::string& connection)
{
    std::string error;
    auto result = PgGameStore::Open(connection, 1000, error);
    if (!result) throw std::runtime_error("could not open isolated PostgreSQL game store");
    return result;
}

class Schema {
public:
    explicit Schema(const std::string& base)
    {
#ifdef _WIN32
        const int pid = _getpid();
#else
        const int pid = int(getpid());
#endif
        std::random_device random;
        name_ = "mmo_char_adv_" + std::to_string(pid) + "_" + std::to_string(random()) + "_" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        std::string error;
        admin_ = pg::Conn::Open(base + " connect_timeout=5 options='-cstatement_timeout=5000 -clock_timeout=3000'", error);
        if (!admin_) throw std::runtime_error("could not connect to configured PostgreSQL");
        // Treat a lost CREATE response as possibly committed. Only this unique
        // schema is eligible for cleanup, including a partially failed setup.
        if (!admin_->Run("CREATE SCHEMA " + name_)) {
            if (!admin_->Run("DROP SCHEMA IF EXISTS " + name_ + " CASCADE")) cleanupFailed = true;
            throw std::runtime_error("could not create isolated PostgreSQL schema");
        }
        created_ = true;
        connection = base + " connect_timeout=5 options='-csearch_path=" + name_ +
            " -cstatement_timeout=5000 -clock_timeout=3000'";
    }
    ~Schema()
    {
        if (created_ && !Cleanup()) cleanupFailed = true;
    }
    bool Cleanup()
    {
        if (!created_) return true;
        const bool ok = admin_->Run("DROP SCHEMA IF EXISTS " + name_ + " CASCADE");
        if (ok) created_ = false;
        return ok;
    }
    Schema(const Schema&) = delete;
    Schema& operator=(const Schema&) = delete;
    std::string connection;
private:
    std::string name_;
    std::unique_ptr<pg::Conn> admin_;
    bool created_ = false;
};

struct State {
    std::string character, inventory, equipment, membership;
    bool operator==(const State& other) const
    {
        return character == other.character && inventory == other.inventory && equipment == other.equipment &&
            membership == other.membership;
    }
};

State Snapshot(pg::Conn& c, CharacterId id)
{
    return {
        Text(c, "SELECT row_to_json(c)::text FROM characters c WHERE id=$1", id),
        Text(c, "SELECT COALESCE(json_agg(i ORDER BY i.slot)::text,'[]') FROM inventory i WHERE character_id=$1", id),
        Text(c, "SELECT COALESCE(json_agg(e ORDER BY e.equip_slot)::text,'[]') FROM equipment e WHERE character_id=$1", id),
        Text(c, "SELECT COALESCE(json_agg(g ORDER BY g.guild_id)::text,'[]') FROM guild_members g WHERE character_id=$1", id)
    };
}

CharacterRecord Seed(PgGameStore& s, const std::string& name)
{
    pg::Conn& c = s.Connection();
    const int64_t account = Scalar(c, "INSERT INTO accounts(username,password_hash) VALUES($1,'test-only') RETURNING id",
                                   {Param::T("acc_" + name)});
    auto created = s.CreateCharacter(account, name, 2);
    REQUIRE(created.ok());
    auto loaded = s.LoadCharacter(created.value());
    REQUIRE(loaded.ok());
    auto r = loaded.value();
    r.level = 7; r.exp = 90; r.gold = 700; r.hp = 75; r.mp = 25;
    r.mapId = 1; r.x = 12.5f; r.y = 13.5f; r.str = 3; r.dex = 4; r.intel = 5; r.vit = 6;
    r.inventory = {{0, 7, 3}, {4, 8, 1}};
    r.equipment = {{0, 101}, {2, 102}};
    REQUIRE(s.SaveCharacter(r).ok());  // isolated fixture setup; deliberately the legacy overload
    REQUIRE(c.Exec("UPDATE characters SET data_version=7 WHERE id=$1", {Param::I(r.id)}).Ok());
    loaded = s.LoadCharacter(r.id);
    REQUIRE(loaded.ok() && loaded.value().dataVersion == 7);
    return loaded.value();
}

CharacterRecord Mutated(CharacterRecord r)
{
    r.level = 8; r.exp = 11; r.gold = 400; r.hp = 55; r.mp = 15;
    r.x = 20.25f; r.y = 21.5f;
    r.inventory = {{1, 99, 9}};
    r.equipment = {{1, 103}};
    return r;
}

CharacterFence Fence(const CharacterLease& lease)
{
    return {lease.characterId, lease.owner, lease.epoch};
}

struct LeaseRow {
    int64_t node, boot, epoch, expires, now;
};

LeaseRow ReadLease(pg::Conn& c, CharacterId id)
{
    auto r = c.Exec("SELECT owner_node,owner_boot,epoch,expires_db_ms,"
                   "(extract(epoch FROM clock_timestamp())*1000)::bigint FROM character_leases WHERE character_id=$1",
                   {Param::I(id)});
    REQUIRE(r.Ok() && r.Rows() == 1);
    return {r.I(0,0), r.I(0,1), r.I(0,2), r.I(0,3), r.I(0,4)};
}

void SameLease(const LeaseRow& row, const CharacterLease& expected)
{
    REQUIRE(row.node == int64_t(expected.owner.node) && row.boot == int64_t(expected.owner.boot));
    REQUIRE(row.epoch == int64_t(expected.epoch) && row.expires == expected.expiresAtMs);
}

// Each trigger increments a nontransactional sequence BEFORE sleeping. Seeing
// the sequence proves a rejected operation really entered the slow mutation.
class SlowMutation {
public:
    SlowMutation(pg::Conn& c, const std::string& tag, const std::string& table,
                 const std::string& event, const std::string& target, CharacterId id)
        : c_(c), sequence_("pc_attempt_" + tag), function_("pc_slow_" + tag),
          trigger_("pc_trigger_" + tag), table_(table)
    {
        REQUIRE(c_.Run("CREATE SEQUENCE " + sequence_));
        REQUIRE(c_.Run("CREATE FUNCTION " + function_ + "() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN "
                       "IF " + target + "=" + std::to_string(id) + " THEN PERFORM nextval('" + sequence_ +
                       "'); PERFORM pg_sleep(0.30); END IF; RETURN " + (event == "DELETE" ? "OLD" : "NEW") + "; END; $$"));
        REQUIRE(c_.Run("CREATE TRIGGER " + trigger_ + " BEFORE " + event + " ON " + table_ +
                       " FOR EACH ROW EXECUTE FUNCTION " + function_ + "()"));
        REQUIRE(Attempts() == 0);
        active_ = true;
    }
    ~SlowMutation()
    {
        if (active_ && !Remove()) cleanupFailed = true;
    }
    int64_t Attempts()
    {
        return Scalar(c_, "SELECT CASE WHEN is_called THEN last_value ELSE 0 END FROM " + sequence_);
    }
    bool Remove()
    {
        const bool ok = c_.Run("DROP TRIGGER IF EXISTS " + trigger_ + " ON " + table_) &&
            c_.Run("DROP FUNCTION IF EXISTS " + function_ + "()");
        if (ok) active_ = false;
        return ok;
    }
private:
    pg::Conn& c_;
    std::string sequence_, function_, trigger_, table_;
    bool active_ = false;
};

void SlowSaveAndGuild(const std::string& connection, bool guild)
{
    auto a = Open(connection), b = Open(connection);
    const std::string tag = guild ? "guild" : "save";
    const CharacterRecord baseline = Seed(*a, guild ? "SlowGuildHero" : "SlowSaveHero");
    const State before = Snapshot(a->Connection(), baseline.id);
    const auto changed = Mutated(baseline);
    const NodeIdentity owner{110, 1}, successor{120, 2};
    // Guild creation sleeps at its member insert: the character/inventory save
    // AND the guild-row insert have happened already, so all must roll back.
    SlowMutation slow(a->Connection(), tag, guild ? "guild_members" : "characters",
                      guild ? "INSERT" : "UPDATE", guild ? "NEW.character_id" : "NEW.id", baseline.id);
    auto acquired = a->AcquireCharacterLease(baseline.id, owner, 150);
    REQUIRE(acquired.ok());
    const CharacterLease lease = acquired.value();
    const CharacterFence old = Fence(lease);
    const Error error = guild ? a->SaveCharacterAndCreateGuild(changed, "SlowAtomicGuild", old).error()
                             : a->SaveCharacter(changed, old).error();
    REQUIRE(error == Error::LeaseExpired);
    REQUIRE(a->Connection().Idle());
    REQUIRE(slow.Attempts() == 1);
    REQUIRE(Snapshot(a->Connection(), baseline.id) == before);
    REQUIRE(Scalar(a->Connection(), "SELECT count(*) FROM guilds WHERE name='SlowAtomicGuild'") == 0);
    const LeaseRow expired = ReadLease(a->Connection(), baseline.id);
    SameLease(expired, lease);
    REQUIRE(expired.now >= expired.expires);
    REQUIRE(slow.Remove());

    auto takeover = b->AcquireCharacterLease(baseline.id, successor, 30000);
    REQUIRE(takeover.ok() && takeover.value().epoch == lease.epoch + 1);
    const CharacterFence current = Fence(takeover.value());
    REQUIRE(a->SaveCharacter(changed, old).error() == Error::NotOwner);
    REQUIRE(a->SaveCharacterAndCreateGuild(changed, "ZombieGuild", old).error() == Error::NotOwner);
    REQUIRE(a->RenewCharacterLease(old, 30000).error() == Error::NotOwner);
    REQUIRE(a->ReleaseCharacterLease(old).error() == Error::NotOwner);
    REQUIRE(Snapshot(b->Connection(), baseline.id) == before);
    REQUIRE(b->SaveCharacter(changed, current).ok());
    auto saved = b->LoadCharacter(baseline.id);
    REQUIRE(saved.ok() && saved.value().level == changed.level && saved.value().gold == changed.gold &&
            saved.value().dataVersion == baseline.dataVersion && saved.value().inventory == changed.inventory &&
            saved.value().equipment == changed.equipment);
    const LeaseRow final = ReadLease(b->Connection(), baseline.id);
    SameLease(final, takeover.value());
    REQUIRE(final.now < final.expires);
    REQUIRE(b->ReleaseCharacterLease(current).ok());
    std::printf("PASS PostgreSQL slow %s crosses TTL with full rollback; successor fences old writer\n", tag.c_str());
}

void SlowRenew(const std::string& connection)
{
    auto s = Open(connection);
    const auto character = Seed(*s, "SlowRenewHero");
    const State before = Snapshot(s->Connection(), character.id);
    SlowMutation slow(s->Connection(), "renew", "character_leases", "UPDATE", "NEW.character_id", character.id);
    auto acquired = s->AcquireCharacterLease(character.id, {130, 3}, 150);
    REQUIRE(acquired.ok());
    const auto original = acquired.value();
    REQUIRE(s->RenewCharacterLease(Fence(original), 30000).error() == Error::LeaseExpired);
    REQUIRE(slow.Attempts() == 1);
    SameLease(ReadLease(s->Connection(), character.id), original);
    REQUIRE(Snapshot(s->Connection(), character.id) == before);
    REQUIRE(slow.Remove());
    auto replacement = s->AcquireCharacterLease(character.id, {130, 3}, 30000);
    REQUIRE(replacement.ok() && replacement.value().epoch == original.epoch + 1);
    REQUIRE(s->ReleaseCharacterLease(Fence(replacement.value())).ok());
    std::puts("PASS PostgreSQL slow renewal cannot revive a lease that expires during its transaction");
}

void Membership(const std::string& connection)
{
    auto a = Open(connection), b = Open(connection);
    const auto actor = Seed(*a, "GuildActor");
    const auto leader = Seed(*a, "GuildLeader");
    auto created = a->CreateGuild(leader.id, "FenceMembers");
    REQUIRE(created.ok());
    const GuildId guild = created.value();
    auto first = a->AcquireCharacterLease(actor.id, {140, 1}, 150);
    REQUIRE(first.ok());
    REQUIRE(b->Connection().Run("SELECT pg_sleep(0.20)"));
    auto second = b->AcquireCharacterLease(actor.id, {150, 2}, 30000);
    REQUIRE(second.ok() && second.value().epoch == first.value().epoch + 1);
    REQUIRE(a->AddGuildMember(guild, actor.id, 50, Fence(first.value())).error() == Error::NotOwner);
    REQUIRE(a->FindGuildByCharacter(actor.id).error() == Error::NotInGuild);
    REQUIRE(b->AddGuildMember(guild, actor.id, 50, Fence(second.value())).ok());
    REQUIRE(a->RemoveGuildMember(guild, actor.id, Fence(first.value())).error() == Error::NotOwner);
    auto member = b->FindGuildByCharacter(actor.id);
    REQUIRE(member.ok() && member.value() == guild);
    REQUIRE(b->RemoveGuildMember(guild, actor.id, Fence(second.value())).ok());

    // A slow join must not commit a membership under an expired lease.
    REQUIRE(b->ReleaseCharacterLease(Fence(second.value())).ok());
    {
        SlowMutation slow(a->Connection(), "join", "guild_members", "INSERT", "NEW.character_id", actor.id);
        const State before = Snapshot(b->Connection(), actor.id);
        auto lease = a->AcquireCharacterLease(actor.id, {140, 1}, 150);
        REQUIRE(lease.ok());
        REQUIRE(a->AddGuildMember(guild, actor.id, 50, Fence(lease.value())).error() == Error::LeaseExpired);
        REQUIRE(slow.Attempts() == 1);
        REQUIRE(Snapshot(b->Connection(), actor.id) == before);
        REQUIRE(a->FindGuildByCharacter(actor.id).error() == Error::NotInGuild);
        SameLease(ReadLease(a->Connection(), actor.id), lease.value());
        REQUIRE(slow.Remove());
    }
    auto owned = b->AcquireCharacterLease(actor.id, {150, 2}, 30000);
    REQUIRE(owned.ok() && b->AddGuildMember(guild, actor.id, 50, Fence(owned.value())).ok());
    REQUIRE(b->ReleaseCharacterLease(Fence(owned.value())).ok());
    {
        SlowMutation slow(a->Connection(), "leave", "guild_members", "DELETE", "OLD.character_id", actor.id);
        const State before = Snapshot(b->Connection(), actor.id);
        auto lease = a->AcquireCharacterLease(actor.id, {140, 1}, 150);
        REQUIRE(lease.ok());
        REQUIRE(a->RemoveGuildMember(guild, actor.id, Fence(lease.value())).error() == Error::LeaseExpired);
        REQUIRE(slow.Attempts() == 1);
        REQUIRE(Snapshot(b->Connection(), actor.id) == before);
        member = b->FindGuildByCharacter(actor.id);
        REQUIRE(member.ok() && member.value() == guild);
        SameLease(ReadLease(a->Connection(), actor.id), lease.value());
        REQUIRE(slow.Remove());
    }
    std::puts("PASS PostgreSQL fenced joins/leaves reject old owners and roll back transactions crossing TTL");
}

void NestedOwnership(const std::string& connection)
{
    auto a = Open(connection), observer = Open(connection);
    const auto actor = Seed(*a, "NestedHero");
    const auto leader = Seed(*a, "NestedLeader");
    auto guild = a->CreateGuild(leader.id, "NestedMembers");
    REQUIRE(guild.ok());
    auto lease = a->AcquireCharacterLease(actor.id, {160, 1}, 30000);
    REQUIRE(lease.ok());
    const auto fence = Fence(lease.value());
    pg::Conn& c = a->Connection();
    const State before = Snapshot(c, actor.id);
    REQUIRE(c.Run("BEGIN"));
    REQUIRE(c.Exec("UPDATE characters SET gold=gold+1 WHERE id=$1", {Param::I(actor.id)}).Ok());
    auto intact = [&] {
        REQUIRE(!c.Idle() && !c.InFailedTx());
        REQUIRE(Scalar(c, "SELECT gold FROM characters WHERE id=$1", {Param::I(actor.id)}) == actor.gold + 1);
        REQUIRE(Snapshot(observer->Connection(), actor.id) == before);
    };
    REQUIRE(a->AcquireCharacterLease(actor.id, {160, 1}, 30000).error() == Error::Io); intact();
    REQUIRE(a->RenewCharacterLease(fence, 30000).error() == Error::Io); intact();
    REQUIRE(a->ReleaseCharacterLease(fence).error() == Error::Io); intact();
    REQUIRE(a->SaveCharacter(Mutated(actor), fence).error() == Error::Io); intact();
    REQUIRE(a->SaveCharacterAndCreateGuild(Mutated(actor), "NestedNewGuild", fence).error() == Error::Io); intact();
    REQUIRE(a->AddGuildMember(guild.value(), actor.id, 50, fence).error() == Error::Io); intact();
    REQUIRE(a->RemoveGuildMember(guild.value(), actor.id, fence).error() == Error::Io); intact();
    REQUIRE(c.Run("ROLLBACK"));
    REQUIRE(c.Idle() && Snapshot(c, actor.id) == before);
    SameLease(ReadLease(c, actor.id), lease.value());
    REQUIRE(Scalar(c, "SELECT count(*) FROM guilds WHERE name='NestedNewGuild'") == 0);
    REQUIRE(a->ReleaseCharacterLease(fence).ok());
    std::puts("PASS PostgreSQL character lease methods preserve caller-owned transactions");
}

} // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    int result = 1;
    try {
        const std::string base = ConnectionEnvironment();
        if (base.empty()) {
            std::puts("SKIP: MMO_PG_CONNINFO unset; PostgreSQL character adversarial tests not run");
            return 77;
        }
        Schema schema(base);
        try {
            SlowSaveAndGuild(schema.connection, false);
            SlowSaveAndGuild(schema.connection, true);
            SlowRenew(schema.connection);
            Membership(schema.connection);
            NestedOwnership(schema.connection);
            result = 0;
        } catch (const std::exception& error) {
            // Only controlled test diagnostics are thrown; raw libpq errors and
            // connection strings are deliberately never included.
            std::printf("FAIL PostgreSQL character adversarial: %s\n", error.what());
        }
        if (!schema.Cleanup()) {
            std::puts("FAIL: own PostgreSQL character test schema cleanup failed");
            result = 1;
        }
    } catch (const std::exception&) {
        std::puts("FAIL: PostgreSQL character adversarial test setup could not complete");
    }
    if (cleanupFailed) {
        std::puts("FAIL: PostgreSQL character test resource cleanup failed");
        result = 1;
    }
    std::printf("pg_character_adversarial_tests: %d checks, %s\n", checks, result == 0 ? "PASS" : "FAIL");
    return result;
}
