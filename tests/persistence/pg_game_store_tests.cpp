// IGameStore contract on PostgreSQL (owner: Claude).
// Env MMO_PG_CONNINFO = libpq conninfo WITHOUT password (password via PGPASSWORD / PGPASSFILE).
// Unset -> exit 77 (CTest SKIP_RETURN_CODE): a skip is never counted as a pass. Set but unreachable -> FAIL.
// Each run uses its own schema mmo_gs_<pid>_<ms> and drops only that schema.
#include "game_store_contract.h"
#include "guild_invite_join_contract.h"

#include "Crypto.h"
#include "PgGameStore.h"
#include "PgWorldStore.h"  // ApplyPgSchemaUpTo
#include "StoreFactory.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>

#ifdef _WIN32
#include <process.h>
#define MMO_GETPID _getpid
#else
#include <unistd.h>
#define MMO_GETPID getpid
#endif

using namespace mmo;
using namespace mmo::store;
using pg::Param;

static std::string StoredHash(pg::Conn& c, const char* user)
{
    auto r = c.Exec("SELECT password_hash FROM accounts WHERE username=$1", {Param::T(user)});
    return (r.Ok() && r.Rows() == 1) ? r.Text(0, 0) : std::string();
}

// C3f (R-09): the default open no longer upgrades an old schema; tests that build an old schema upgrade it through the
// explicit API first (same migration SQL, same advisory lock). Failure (e.g. an injected fault) leaves it unchanged.
static void C3fExplicitUpgrade(const std::string& info)
{
    std::string e;
    auto c = pg::Conn::Open(info, e);
    if (c) mmo::store::ApplyPgSchemaUpTo(*c, 15, e);
}

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const char* base = std::getenv("MMO_PG_CONNINFO");
    if (!base || !*base) {
        std::printf("SKIP: MMO_PG_CONNINFO not set (PostgreSQL game store tests not run)\n");
        return 77;
    }
    const std::string schema = "mmo_gs_" + std::to_string(MMO_GETPID()) + "_" +
        std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    std::string err;
    auto admin = pg::Conn::Open(base, err);
    if (!admin) { std::printf("FAIL: cannot connect: %s\n", err.c_str()); return 1; }
    if (!admin->Run("CREATE SCHEMA " + schema)) { std::printf("FAIL: create schema: %s\n", admin->LastError().c_str()); return 1; }
    const std::string conninfo = std::string(base) + " options='-csearch_path=" + schema + "'";
    {
        auto A = PgGameStore::Open(conninfo, 1000, err);
        auto B = A ? PgGameStore::Open(conninfo, 1000, err) : nullptr;
        if (!A || !B) {
            std::printf("FAIL: open store: %s\n", err.c_str());
            gs_contract::g_fail++;
        } else {
            gs_contract::Hooks h;
            pg::Conn& raw = B->Connection();
            h.bumpDataVersion = [&raw](persist::CharacterId id) {
                GS_CHECK(raw.Exec("UPDATE characters SET data_version = data_version + 1 WHERE id=$1", {Param::I(id)}).Ok());
            };
            h.second = B.get();
            // pg_sleep(kSlowTriggerMs) in a characters BEFORE UPDATE trigger (schema-local; dropped again after each use).
            h.slowCharacterUpdates = [&raw](bool on) {
                if (on) {
                    GS_CHECK(raw.Run("CREATE OR REPLACE FUNCTION mmo_slow_chars() RETURNS trigger LANGUAGE plpgsql AS "
                                     "$$BEGIN PERFORM pg_sleep(" + std::to_string(gs_contract::kSlowTriggerMs / 1000.0) +
                                     "); RETURN NEW; END$$"));
                    GS_CHECK(raw.Run("CREATE TRIGGER mmo_slow_chars BEFORE UPDATE ON characters FOR EACH ROW "
                                     "EXECUTE FUNCTION mmo_slow_chars()"));
                } else {
                    GS_CHECK(raw.Run("DROP TRIGGER IF EXISTS mmo_slow_chars ON characters"));
                    GS_CHECK(raw.Run("DROP FUNCTION IF EXISTS mmo_slow_chars()"));
                }
            };
            h.dropCommitReplies = [&A](int n) { A->DropCommitRepliesForTest(n); };
            h.execSql = [&raw](const std::string& sql) { return raw.Run(sql); };
            // row::text renders bytea as \x<lowercase hex>; raw bytea values are appended as well.
            h.ticketRows = [&raw] {
                std::vector<std::string> out;
                auto r = raw.Exec("SELECT t::text, transfer_id, ticket_hash, claim_attempt FROM transfer_tickets t");
                if (!r.Ok()) return out;
                for (int i = 0; i < r.Rows(); i++) {
                    std::string row = r.Text(i, 0);
                    for (int col = 1; col <= 3; col++)
                        if (!r.IsNull(i, col)) row += "|" + r.Bytea(i, col);
                    out.push_back(row);
                }
                return out;
            };
            gs_contract::Run(*A, h);
            gs_contract::RunGuildInviteJoin(*A);  // R-31

            // Best-effort rehash on login with a stronger work factor.
            const std::string before = StoredHash(raw, "Alice_1");
            GS_CHECK(persist::crypto::NeedsRehash(before, 2000));
            auto strong = PgGameStore::Open(conninfo, 2000, err);
            GS_CHECK(strong != nullptr);
            if (strong) {
                GS_CHECK(strong->VerifyLogin("alice_1", "secret1").ok());
                const std::string after = StoredHash(raw, "Alice_1");
                GS_CHECK(after != before && !persist::crypto::NeedsRehash(after, 2000));
            }
            // Factory path opens the same database.
            auto f = OpenGameStore("postgres:" + conninfo, 1000, err);
            GS_CHECK(f != nullptr);
            if (f) GS_CHECK(f->VerifyLogin("Alice_1", "secret1").ok() && f->SchemaVersion() == A->SchemaVersion());
            GS_CHECK(OpenGameStore("postgres:" + conninfo + " password=x", 1000, err) == nullptr);
        }
    }
    admin->Run("DROP SCHEMA " + schema + " CASCADE");

    // v11 -> v12 upgrade of an existing database (transfer_tickets added), in its own schema.
    const std::string upSchema = schema + "_up11";
    if (!admin->Run("CREATE SCHEMA " + upSchema)) {
        std::printf("FAIL: create v11 upgrade schema: %s\n", admin->LastError().c_str());
        gs_contract::g_fail++;
    } else {
        const std::string upInfo = std::string(base) + " options='-csearch_path=" + upSchema + "'";
        auto rawc = pg::Conn::Open(upInfo, err);
        if (!rawc || !ApplyPgSchemaUpTo(*rawc, 11, err)) {
            std::printf("FAIL: build v11 schema: %s\n", err.c_str());
            gs_contract::g_fail++;
        } else {
            auto v = rawc->Exec("SELECT version FROM mmo_schema_version");
            GS_CHECK(v.Ok() && v.Rows() == 1 && v.I(0, 0) == 11);
            GS_CHECK(rawc->Run("INSERT INTO accounts(username, password_hash) VALUES('OldAcct', 'x')"));
            GS_CHECK(rawc->Run("INSERT INTO characters(account_id, name, class_id) SELECT id, 'OldHero', 1 FROM accounts"));
            auto none = rawc->Exec("SELECT to_regclass('transfer_tickets') IS NULL");
            GS_CHECK(none.Ok() && none.Rows() == 1 && none.Text(0, 0) == "t");
            C3fExplicitUpgrade(upInfo);
            auto S = PgGameStore::Open(upInfo, 1000, err);
            GS_CHECK(S != nullptr);
            if (S) {
                GS_CHECK(S->SchemaVersion() == 15);
                auto ids = rawc->Exec("SELECT id FROM characters WHERE name='OldHero'");
                GS_CHECK(ids.Ok() && ids.Rows() == 1);
                const persist::CharacterId cid = ids.Ok() && ids.Rows() == 1 ? ids.I(0, 0) : 0;
                auto l = S->AcquireCharacterLease(cid, NodeIdentity{51, 0x5151}, 30000);
                auto cur = S->LoadCharacter(cid);
                GS_CHECK(l.ok() && cur.ok());
                if (l && cur) {
                    persist::CharacterFence f; f.characterId = cid; f.owner = l.value().owner; f.epoch = l.value().epoch;
                    persist::TransferTicketIssue t;
                    t.transferId.fill(0x12); t.ticketHash.fill(0x34);
                    t.destination = {1, cur.value().mapId == 2 ? 3u : 2u, 1};
                    GS_CHECK(S->IssueTransferTicket(cur.value(), f, t).ok());
                    auto r = S->LookupTransferReceipt(t.transferId);
                    GS_CHECK(r.ok() && r.value().found && r.value().characterId == cid);
                }
            }
        }
    }
    admin->Run("DROP SCHEMA " + upSchema + " CASCADE");
    std::printf("pg_game_store_tests: %d passed, %d failed\n", gs_contract::g_pass, gs_contract::g_fail);
    return gs_contract::g_fail == 0 ? 0 : 1;
}
