// Explicit-profile SocialStore contract on genuine schema16; no schema upgrade occurs in any opener.
#ifdef _WIN32
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#endif
#include "CappedOpen.h"
#include "SqliteSocialStore.h"
#include "StoreFactory.h"
#ifdef MMO_SOCIAL_PROFILE_HAVE_PG
#include "PgSocialStore.h"
#endif
#include "sqlite3.h"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif
using namespace mmo;
using store::ExperienceProfile;
using namespace store::social;
using services::ControlRole;
static int checks = 0, failures = 0;
#define CHECK(c) do { ++checks; if (!(c)) { ++failures; std::printf("FAIL social line %d: %s\n", __LINE__, #c); } } while (false)
#define NEED(c) do { ++checks; if (!bool(c)) { ++failures; std::printf("FAIL social line %d: %s\n", __LINE__, #c); return false; } } while (false)
static const std::string identity = "social_profile_fixture_trusted";
static SocialConfig Config()
{
    SocialConfig config;
    config.self = {21, 1};
    config.world = 7;
    return config;
}
static store::StoreOptions Options(ExperienceProfile profile, bool sqlite)
{
    store::StoreOptions options;
    options.experienceProfile = profile;
    if (sqlite && profile == ExperienceProfile::Exp16) options.dbInstanceId = identity;
    return options;
}
static bool RoundTrip(const std::string& url, bool sqlite)
{
    std::string error;
    const auto options = Options(ExperienceProfile::Exp16, sqlite);
    auto game = store::OpenGameStore(url, 1000, options, error);
    NEED(game);
    CHECK(game->SchemaVersion() == 16);
    auto account = game->CreateAccount("social_profile_account", "Password123");
    NEED(account);
    auto sender = game->CreateCharacter(account.value(), "SocialAlpha", 0);
    auto recipient = game->CreateCharacter(account.value(), "SocialBeta", 0);
    NEED(sender && recipient);
    const std::array<persist::CharacterId, 2> ids{{sender.value(), recipient.value()}};
    const std::array<int64_t, 2> exps{{INT64_C(9007199254740993), INT64_MAX}};
    for (std::size_t i = 0; i < ids.size(); ++i) {
        auto loaded = game->LoadCharacter(ids[i]);
        NEED(loaded);
        auto record = loaded.value();
        record.level = 1000;
        record.exp = exps[i];
        NEED(game->SaveCharacter(record));
    }
    const store::NodeIdentity node{11, 1};
    auto a = game->AcquireCharacterLease(sender.value(), node, 60000);
    auto b = game->AcquireCharacterLease(recipient.value(), node, 60000);
    NEED(a && b);
    auto social = store::OpenSocialStore(url, Config(), options, error);
    NEED(social);
    const services::AuthenticatedPeer peer{11, 1, ControlRole::Map};
    services::SocialPublish publish;
    publish.world = 7;
    publish.sender = static_cast<uint64_t>(sender.value());
    publish.senderLeaseEpoch = a.value().epoch;
    publish.client = {a.value().epoch, 1};
    publish.scope = services::ChatScope::Whisper;
    publish.target = static_cast<uint64_t>(recipient.value());
    publish.text = "schema16 social keeps exact experience";
    auto receipt = social->Publish(peer, {1, 1}, publish);
    NEED(receipt.status == services::SocialStatus::Ok && receipt.server && receipt.recipientCount);
    CHECK(*receipt.recipientCount == 1);
    const auto duplicate = social->Publish(peer, {1, 2}, publish);
    CHECK(duplicate.status == services::SocialStatus::Ok && duplicate.server == receipt.server);
    auto changed = publish;
    changed.text = "other content";
    CHECK(social->Publish(peer, {1, 3}, changed).status == services::SocialStatus::Conflict);
    auto stalePeer = peer;
    ++stalePeer.boot;
    CHECK(social->Publish(stalePeer, {1, 4}, publish).status == services::SocialStatus::NotOwner);
    const auto pending = social->PollPending(peer, 7, static_cast<uint64_t>(recipient.value()), b.value().epoch, 10, 1024);
    NEED(pending.status == services::SocialStatus::Ok && pending.deliveries.size() == 1);
    const auto delivery = pending.deliveries.front();
    CHECK(delivery.server == *receipt.server && delivery.text == publish.text && delivery.recipientSequence == 1);
    services::SocialAck ack;
    ack.world = delivery.world;
    ack.recipient = delivery.recipient;
    ack.recipientLeaseEpoch = delivery.recipientLeaseEpoch;
    ack.server = delivery.server;
    ack.recipientSequence = delivery.recipientSequence;
    CHECK(social->Ack(peer, {1, 5}, ack).status == services::SocialStatus::NotFound); // no InboxAccept yet
    const auto accepted = social->InboxAccept(peer, delivery);
    CHECK(accepted.status == services::SocialStatus::Ok && accepted.outcome == InboxOutcome::Accepted);
    const auto again = social->InboxAccept(peer, delivery);
    CHECK(again.status == services::SocialStatus::Ok && again.outcome == InboxOutcome::Duplicate);
    auto wrong = ack;
    ++wrong.recipientSequence;
    CHECK(social->Ack(peer, {1, 6}, wrong).status == services::SocialStatus::NotFound);
    CHECK(social->Ack(peer, {1, 7}, ack).status == services::SocialStatus::Ok);
    CHECK(social->Ack(peer, {1, 8}, ack).status == services::SocialStatus::Ok);
    const auto empty = social->PollPending(peer, 7, static_cast<uint64_t>(recipient.value()), b.value().epoch, 10, 1024);
    CHECK(empty.status == services::SocialStatus::Ok && empty.deliveries.empty());
    for (std::size_t i = 0; i < ids.size(); ++i) {
        const auto loaded = game->LoadCharacter(ids[i]);
        CHECK(loaded && loaded.value().level == 1000 && loaded.value().exp == exps[i]);
    }
    CHECK(game->ReleaseCharacterLease({sender.value(), node, a.value().epoch}));
    CHECK(game->ReleaseCharacterLease({recipient.value(), node, b.value().epoch}));
    std::printf("SOCIAL sender=%lld recipient=%lld sequence=%llu server_hi=%llu server_lo=%llu\n",
        static_cast<long long>(sender.value()), static_cast<long long>(recipient.value()),
        static_cast<unsigned long long>(delivery.recipientSequence),
        static_cast<unsigned long long>(delivery.server.hi), static_cast<unsigned long long>(delivery.server.lo));
    return true;
}
static bool Exec(sqlite3* db, const std::string& sql)
{ return sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK; }
static bool Alter(const std::string& path, const std::string& sql)
{
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(path.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
        sqlite3_close_v2(db); return false;
    }
    const bool ok = Exec(db, sql);
    sqlite3_close_v2(db);
    return ok;
}
static bool Fresh(const std::string& path, int version)
{
    deploy::LockStatus status;
    std::string error;
    auto lock = deploy::FileDeployLock::Acquire(path, deploy::LockMode::Exclusive, status, error);
    NEED(lock);
    std::unique_ptr<persist::Database> db;
    NEED(persist::offline::InitFresh(path, *lock, version, persist::DbIdentity::Exact(identity),
        "social-profile-test", db) == persist::offline::OfflineStatus::Ok);
    return true;
}
using Files = std::map<std::string, std::vector<char>>;
static Files Snapshot(const std::filesystem::path& dir)
{
    Files result;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        if (!entry.is_regular_file()) continue;
        std::ifstream stream(entry.path(), std::ios::binary);
        result[entry.path().filename().u8string()] = {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
    }
    return result;
}
static bool Sqlite(const std::filesystem::path& base)
{
    const auto good = (base/"good.db").u8string();
    NEED(Fresh(good, 16));
    NEED(RoundTrip("sqlite:"+good, true));
    {
        persist::CapPolicy policy{persist::DbMode::V16, persist::DbIdentity::Exact(identity), false};
        persist::OpenRefusal refusal;
        std::string detail;
        std::unique_ptr<deploy::FileDeployLock> actual;
        auto db = persist::OpenCappedAcquire(good, policy, actual, refusal, detail);
        NEED(db);
        deploy::LockStatus status;
        auto unrelated = deploy::AcquireShared((base/"other.db").u8string(), status, detail);
        NEED(unrelated);
        CHECK(!store::SqliteSocialStore::OpenProfile(std::move(db), ExperienceProfile::Exp16, Config(), detail, std::move(unrelated)));
        actual.reset();
        db = persist::OpenCappedAcquire(good, policy, actual, refusal, detail);
        NEED(db);
        CHECK(!store::SqliteSocialStore::FromCapped(std::move(db), Config(), detail));
    }
    const auto options = Options(ExperienceProfile::Exp16, true);
    std::string error;
    auto social = store::OpenSocialStore("sqlite:"+good, Config(), options, error);
    NEED(social);
    deploy::LockStatus status;
    auto exclusive = deploy::FileDeployLock::Acquire(good, deploy::LockMode::Exclusive, status, error);
    CHECK(!exclusive && status == deploy::LockStatus::Busy);
    social.reset();
    exclusive = deploy::FileDeployLock::Acquire(good, deploy::LockMode::Exclusive, status, error);
    CHECK(exclusive && status == deploy::LockStatus::Acquired);
    exclusive.reset();
    const std::array<std::string, 11> kinds{{"tag", "missing", "tampered", "contract", "trigger", "wrong-id",
        "no-id", "legacy-on16", "wide-on15", "bad-config", "unknown-on15"}};
    for (const auto& kind : kinds) {
        const auto path = (base/(kind+".db")).u8string();
        NEED(Fresh(path, kind == "tag" || kind == "wide-on15" || kind == "unknown-on15" ? 15 : 16));
        std::string sql = "PRAGMA journal_mode=DELETE;";
        if (kind == "tag") sql += "PRAGMA user_version=16;";
        if (kind == "missing") sql += "DROP TABLE mmo_exp_profile;";
        if (kind == "tampered") sql += "PRAGMA ignore_check_constraints=ON; DROP TRIGGER mmo_exp_profile_no_update; UPDATE mmo_exp_profile SET max_level=999;";
        if (kind == "contract") sql += "DROP TABLE mmo_exp16_migration;";
        if (kind == "trigger") sql += "DROP TRIGGER mmo_exp_profile_no_update;";
        NEED(Alter(path, sql));
        auto invalid = options;
        auto cfg = Config();
        if (kind == "wrong-id") invalid.dbInstanceId = "different_trusted_identity";
        if (kind == "no-id") invalid.dbInstanceId.clear();
        if (kind == "legacy-on16") invalid.experienceProfile = ExperienceProfile::Legacy;
        if (kind == "bad-config") cfg.world = 0;
        if (kind == "unknown-on15") invalid.experienceProfile = static_cast<ExperienceProfile>(99);
        const auto before = Snapshot(base);
        CHECK(!store::OpenSocialStore("sqlite:"+path, cfg, invalid, error));
        CHECK(Snapshot(base) == before);
    }
    auto invalid = options;
    invalid.experienceProfile = static_cast<ExperienceProfile>(99);
    CHECK(!store::OpenSocialStore("sqlite:"+good, Config(), invalid, error));
    return true;
}
int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2) return 2;
    const std::string mode = argv[1];
    if (mode == "sqlite") {
        if (argc != 3) return 2;
#ifdef _WIN32
        const int pid = _getpid();
#else
        const int pid = getpid();
#endif
        const auto base = std::filesystem::u8path(argv[2])/("social_profile_"+std::to_string(pid));
        std::filesystem::create_directories(base);
        {
            deploy::LockStatus status;
            std::string error;
            auto probe = deploy::FileDeployLock::Acquire((base/"probe.db").u8string(), deploy::LockMode::Exclusive, status, error);
#ifndef _WIN32
            if (!probe && status == deploy::LockStatus::Unsupported) {
                std::filesystem::remove_all(base);
                std::puts("SKIP: deployment locks unsupported; no assertion executed"); return 77;
            }
#endif
            CHECK(probe);
        }
        Sqlite(base);
        if (!failures) std::filesystem::remove_all(base);
    } else {
#ifdef MMO_SOCIAL_PROFILE_HAVE_PG
    mmo::pg::testing::SetUncappedProfileOpenAllowed(true);  // R-07 L4: uncapped Exp16/Party17/party-authority fixture opens
        const char* env = std::getenv("MMO_PG_CONNINFO");
        const std::string info = argc > 2 ? argv[2] : env ? env : "";
        if (info.empty()) { std::puts("SKIP: disposable PG conninfo not supplied; not tested"); return 77; }
        std::string error;
        if (mode == "roundtrip") {
            RoundTrip("postgres:"+info, false);
        } else if (mode == "v15") {
            auto legacy = store::PgSocialStore::Open(info, Config(), error);
            CHECK(legacy && legacy->ExpProfile() == ExperienceProfile::Legacy);
            CHECK(!store::PgSocialStore::Open(info, ExperienceProfile::Exp16, Config(), error));
            CHECK(store::OpenSocialStore("postgres:"+info, Config(), Options(ExperienceProfile::Legacy, false), error));
            CHECK(!store::OpenSocialStore("postgres:"+info, Config(), Options(ExperienceProfile::Exp16, false), error));
        } else if (mode == "refuse") {
            CHECK(!store::PgSocialStore::Open(info, ExperienceProfile::Exp16, Config(), error));
            CHECK(!store::OpenSocialStore("postgres:"+info, Config(), Options(ExperienceProfile::Exp16, false), error));
        } else if (mode == "legacy-refuse") {
            CHECK(!store::PgSocialStore::Open(info, Config(), error));
            CHECK(!store::OpenSocialStore("postgres:"+info, Config(), Options(ExperienceProfile::Legacy, false), error));
        } else if (mode == "invalid-enum") {
            CHECK(!store::PgSocialStore::Open(info, static_cast<ExperienceProfile>(99), Config(), error));
            CHECK(!store::OpenSocialStore("postgres:"+info, Config(), Options(static_cast<ExperienceProfile>(99), false), error));
        } else if (mode == "reconnect-refuse") {
            auto social = store::PgSocialStore::Open(info, ExperienceProfile::Exp16, Config(), error);
            CHECK(social);
            if (social) {
                int later = 0;
                social->Connection().ChainOnConnect([&](pg::Conn&, std::string&) { ++later; return true; });
                social->Connection().Reset();
                CHECK(social->Connection().Healthy() && later == 1);
                auto admin = pg::Conn::Open(info, error);
                CHECK(admin);
                if (admin) {
                    CHECK(admin->Run("ALTER TABLE mmo_exp_profile RENAME TO rejected_social_profile"));
                    social->Connection().Reset();
                    CHECK(!social->Connection().Healthy() && social->Connection().Poisoned());
                    CHECK(social->Connection().OwnershipLost() && later == 1);
                    CHECK(admin->Run("ALTER TABLE rejected_social_profile RENAME TO mmo_exp_profile"));
                }
            }
        } else return 2;
#else
        std::puts("SKIP: PG not compiled; not tested"); return 77;
#endif
    }
    std::printf("SOCIAL PROFILE: %d passed, %d failed\n", checks-failures, failures);
    return failures ? 1 : 0;
}
