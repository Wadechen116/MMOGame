#include "SocialConnection.h"
#include "MapSocialWorker.h"
#include "SocialDaemon.h"
#include "../Server/Platform/Platform.h"
#include "SocialTlsFixture.h"
#include "StoreFactory.h"
#include "StoreSocialBackend.h"
#include "sqlite3.h"
#ifdef MMO_HAVE_POSTGRES
#include "PgConn.h"
#endif

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <future>
#include <thread>
#include <stdexcept>

using namespace mmo;
using namespace mmo::services;
namespace {
void Check(bool value) { if (!value) throw std::runtime_error("durable social TLS check failed"); }
const AuthenticatedPeer mapPeer{2, 200, ControlRole::Map};
std::string ConnectionConfig()
{
#ifdef _WIN32
    size_t size = 0;
    Check(getenv_s(&size, nullptr, 0, "MMO_PG_CONNINFO") == 0);
    if (!size) return {};
    std::string value(size, '\0');
    Check(getenv_s(&size, value.data(), value.size(), "MMO_PG_CONNINFO") == 0);
    value.resize(size ? size - 1 : 0);
    return value;
#else
    const char* value = std::getenv("MMO_PG_CONNINFO");
    return value ? value : "";
#endif
}

class DatabaseFixture {
public:
    explicit DatabaseFixture(bool postgres)
    {
        try {
            unsigned char bytes[12];
            Check(RAND_bytes(bytes, sizeof bytes) == 1);
            std::string suffix;
            for (auto b : bytes) {
                suffix += "0123456789abcdef"[b >> 4];
                suffix += "0123456789abcdef"[b & 15];
            }
            if (postgres) {
#ifdef MMO_HAVE_POSTGRES
                const std::string base = ConnectionConfig();
                Check(!base.empty());
                std::string bounded, error;
                Check(pg::PrepareBoundedConninfo(base, bounded, error));
                admin_ = pg::Conn::Open(bounded, error);
                Check(bool(admin_));
                schema_ = "mmo_social_tls_" + suffix;
                // Mark for cleanup before CREATE: a failed response can still have committed.
                Check(admin_->Run("CREATE SCHEMA " + schema_));
                url = "postgres:" + bounded + " options='-csearch_path=" + schema_ +
                      " -cstatement_timeout=5000 -clock_timeout=3000'";
#else
                throw std::runtime_error("PostgreSQL backend unavailable");
#endif
            } else {
                directory_ = std::filesystem::temp_directory_path() / ("mmo_social_tls_db_" + suffix);
                Check(std::filesystem::create_directory(directory_));
                url = "sqlite:" + (directory_ / "social.db").string();
            }
            std::string error;
            auto game = store::OpenGameStore(url, 1000, error);
            Check(bool(game));
#ifdef MMO_HAVE_POSTGRES
            if (postgres) {
                rawPg_ = pg::Conn::Open(url.substr(9), error);
                Check(bool(rawPg_));
            } else
#endif
            {
                Check(sqlite3_open(url.substr(7).c_str(), &rawSqlite_) == SQLITE_OK);
                sqlite3_busy_timeout(rawSqlite_, 3000);
            }
            Exec("INSERT INTO registry_node_policy(node_id,authorized_role,enabled) VALUES(1,4,TRUE),(2,3,TRUE)");
            Exec("INSERT INTO registry_nodes(node_id,active_boot,registration_epoch,role) VALUES(1,100,1,4),(2,200,1,3)");
            const auto account = game->CreateAccount("social_tls", "fixture_password");
            Check(account.ok());
            const auto a = game->CreateCharacter(account.value(), "TlsSender", 0);
            const auto b = game->CreateCharacter(account.value(), "TlsRecipient", 0);
            Check(a.ok() && b.ok());
            sender = uint64_t(a.value()); recipient = uint64_t(b.value());
            game = store::OpenGameStore(url, 1000, store::StoreOptions{true}, error);
            Check(bool(game));
            const auto sa = game->AcquireCharacterLease(a.value(), {2, 200}, 60000);
            const auto sb = game->AcquireCharacterLease(b.value(), {2, 200}, 60000);
            Check(sa.ok() && sb.ok());
            senderEpoch = sa.value().epoch; recipientEpoch = sb.value().epoch;
        } catch (...) { Cleanup(); throw; }
    }
    ~DatabaseFixture() { Cleanup(); }
    void Exec(const std::string& sql)
    {
#ifdef MMO_HAVE_POSTGRES
        if (rawPg_) { Check(rawPg_->Run(sql)); return; }
#endif
        Check(sqlite3_exec(rawSqlite_, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
    }
    std::unique_ptr<store::social::ISocialStore> Open() const
    {
        std::string error;
        store::social::SocialConfig config;
        config.self = {1, 100}; config.world = 1;
        auto result = store::OpenSocialStore(url, config, store::StoreOptions{true}, error);
        Check(bool(result));
        return result;
    }
    void Finish()
    {
        CloseRaw();
#ifdef MMO_HAVE_POSTGRES
        if (admin_) {
            Check(admin_->Run("DROP SCHEMA IF EXISTS " + schema_ + " CASCADE"));
            schema_.clear();
        }
#endif
        std::error_code error;
        if (!directory_.empty()) { std::filesystem::remove_all(directory_, error); Check(!error); }
    }
    std::string url;
    uint64_t sender = 0, recipient = 0, senderEpoch = 0, recipientEpoch = 0;
private:
    void CloseRaw()
    {
        if (rawSqlite_) { sqlite3_close(rawSqlite_); rawSqlite_ = nullptr; }
#ifdef MMO_HAVE_POSTGRES
        rawPg_.reset();
#endif
    }
    void Cleanup() noexcept
    {
        CloseRaw();
#ifdef MMO_HAVE_POSTGRES
        if (admin_ && !schema_.empty()) admin_->Run("DROP SCHEMA IF EXISTS " + schema_ + " CASCADE");
#endif
        std::error_code error;
        if (!directory_.empty()) std::filesystem::remove_all(directory_, error);
    }
    sqlite3* rawSqlite_ = nullptr;
    std::filesystem::path directory_;
#ifdef MMO_HAVE_POSTGRES
    std::unique_ptr<pg::Conn> admin_, rawPg_;
    std::string schema_;
#endif
};

template<class Message>
Frame Request(const Message& value, uint64_t sequence)
{
    const SocialMessage message(value);
    return {SocialTypeOf(message), 99, sequence, 2, 200, EncodeSocial(message)};
}
Frame Exchange(NodeChannel& channel, const Frame& request)
{
    Check(bool(channel.SendFrame(request)));
    Frame reply;
    Check(bool(channel.ReceiveFrame(reply)));
    Check(reply.sourceNode == 1 && reply.sourceBoot == 100 && reply.requestHi == request.requestHi &&
          reply.requestLo == request.requestLo);
    return reply;
}
template<class Message>
Message ExchangeSocial(NodeChannel& channel, const Frame& request)
{
    const auto reply = Exchange(channel, request);
    SocialMessage result;
    Check(DecodeSocial(reply.type, reply.payload, result));
    Check(std::holds_alternative<Message>(result));
    return std::get<Message>(result);
}
void Connect(DatabaseFixture& database, mmo_test::social_tls::Fixtures& tls,
             uint32_t requests, const std::function<void(NodeChannel&)>& work)
{
    NodeListener listener(tls.Tls(1));
    Check(bool(listener.Listen()));
    const auto port = listener.BoundPort();
    auto server = std::async(std::launch::async, [&] {
        // The provider and its DB connection are created and used on one worker.
        StoreSocialBackend backend(database.Open());
        auto channel = listener.Accept();
        Check(bool(channel));
        SocialConnectionConfig config{{1, 100, mapPeer, {true, true, true, true}}, requests};
        const auto result = RunSocialConnection(*channel, config, &backend);
        Check(result.finish == SocialConnectionFinish::RequestLimit && result.dispatched == requests);
    });
    auto channel = NodeChannel::Connect(tls.Tls(2), "127.0.0.1", port);
    Check(bool(channel));
    const ControlMessage hello = NodeHello{ControlRole::Map};
    const auto reply = Exchange(*channel, {MessageTypeOf(hello), 99, 1, 2, 200, EncodeControl(hello)});
    ControlMessage accepted;
    Check(DecodeControl(reply.type, reply.payload, accepted));
    Check(std::holds_alternative<NodeHelloResult>(accepted) && std::get<NodeHelloResult>(accepted).status == WireStatus::Ok);
    work(*channel);
    channel->Close();
    server.get();
}

template<class Probe> void WaitWorker(Probe probe)
{
    const auto deadline = std::chrono::steady_clock::now()+std::chrono::seconds(8);
    while (!probe()) {
        Check(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}
void RunWorker(DatabaseFixture& database,mmo_test::social_tls::Fixtures& tls)
{
    std::string error;
    auto game = store::OpenGameStore(database.url,1000,store::StoreOptions{true},error); Check(bool(game));
    const auto account = game->CreateAccount("worker_tls","fixture_password"); Check(account.ok());
    const auto sender = game->CreateCharacter(account.value(),"WorkerSender",0);
    const auto recipient = game->CreateCharacter(account.value(),"WorkerRecipient",0); Check(sender.ok() && recipient.ok());
    const auto senderLease = game->AcquireCharacterLease(sender.value(),{2,200},60000);
    const auto recipientLease = game->AcquireCharacterLease(recipient.value(),{2,200},60000); Check(senderLease.ok() && recipientLease.ok());
    auto mailbox = database.Open();
    SocialDaemonConfig daemonConfig;
    daemonConfig.tls = tls.Tls(1,1000); daemonConfig.tls.expectedPeerNode = 0;
    daemonConfig.peers = {{2,ControlRole::Map,{true,true,true,true}}};
    daemonConfig.maxWorkers = 2; daemonConfig.maxQueued = 2; daemonConfig.maxRequests = 8;
    daemonConfig.authorityUsable = [] { return true; };
    daemonConfig.backendOpener = [&](std::string&) { return std::make_unique<StoreSocialBackend>(database.Open()); };
    auto daemon = SocialDaemon::Start(daemonConfig,error); Check(bool(daemon));
    MapSocialClientConfig clientConfig; clientConfig.tls = tls.Tls(2,1000); clientConfig.port = daemon->BoundPort();
    clientConfig.expectedPeerBoot = 100; clientConfig.requestNamespaceHi = 333; clientConfig.rpcTimeoutMs = 1500;
    // A certificate-valid but wrong service boot must never execute a publish.
    auto wrongConfig = clientConfig; wrongConfig.expectedPeerBoot = 999;
    auto wrongClient = MakeMapSocialClient(wrongConfig);
    Check(wrongClient->Publish({1,uint64_t(sender.value()),senderLease.value().epoch,{senderLease.value().epoch,999},
        ChatScope::Whisper,uint64_t(recipient.value()),"wrong peer boot"}).status == SocialStatus::RetryLater);
    wrongClient->Close();
    const auto pending = [&] { return mailbox->PollPending(mapPeer,1,uint64_t(recipient.value()),recipientLease.value().epoch,10,5120); };
    Check(pending().deliveries.empty());
    MapSocialWorkerConfig workerConfig; workerConfig.world = 1;
    workerConfig.pollIntervalMs = workerConfig.retryIntervalMs = 20;
    workerConfig.authorityUsable = [] { return true; };
    workerConfig.makeClient = [clientConfig] { return MakeMapSocialClient(clientConfig); };
    const auto until = platform::NowMs()+30000;
    const MapSocialTarget a{uint64_t(sender.value()),senderLease.value().epoch,1,until};
    const MapSocialTarget b{uint64_t(recipient.value()),recipientLease.value().epoch,2,until};
    auto worker = MakeMapSocialWorker(workerConfig);
    Check(worker->TrackRecipient(a) && worker->TrackRecipient(b));
    Check(worker->Publish(a,ChatScope::Whisper,b.character,"durable worker 你好"));
    std::optional<SocialDelivery> delivery;
    bool published = false;
    WaitWorker([&] {
        for (const auto& completion : worker->Drain()) {
            if (const auto* receipt = std::get_if<MapSocialPublished>(&completion)) published = receipt->receipt.status == SocialStatus::Ok;
            if (const auto* event = std::get_if<MapSocialDeliveryEvent>(&completion)) {
                Check(event->target.sessionToken == b.sessionToken && event->delivery.text == "durable worker 你好");
                delivery = event->delivery;
            }
        }
        return published && delivery.has_value();
    });
    Check(pending().deliveries.size() == 1); // Delivery/Accept never terminally Ack the outbox.
    worker->Stop(); worker.reset();
    // Recreating the worker/session replays the persistent inbox as Duplicate.
    worker = MakeMapSocialWorker(workerConfig); auto next = b; next.sessionToken = 3;
    Check(worker->TrackRecipient(next)); bool duplicate = false;
    WaitWorker([&] {
        for (const auto& completion : worker->Drain()) if (const auto* event = std::get_if<MapSocialDeliveryEvent>(&completion))
            duplicate = event->outcome == SocialAcceptOutcome::Duplicate && event->delivery.server == delivery->server;
        return duplicate;
    });
    const SocialAck ack{1,b.character,b.leaseEpoch,delivery->server,delivery->recipientSequence};
    Check(worker->Acknowledge(next,ack)); WaitWorker([&] { return pending().deliveries.empty(); });
    worker->Stop(); worker.reset(); daemon->Stop();
    Check(game->ReleaseCharacterLease({sender.value(),{2,200},a.leaseEpoch}).ok());
    Check(game->ReleaseCharacterLease({recipient.value(),{2,200},b.leaseEpoch}).ok());
}

void Run(DatabaseFixture& database)
{
    mmo_test::social_tls::Fixtures tls;
    const SocialPublish publish{1, database.sender, database.senderEpoch, {database.senderEpoch, 1},
                                ChatScope::Whisper, database.recipient, "durable TLS fixture"};
    SocialReceipt original;
    Connect(database, tls, 2, [&](NodeChannel& channel) {
        original = ExchangeSocial<SocialReceipt>(channel, Request(publish, 2));
        Check(original.status == SocialStatus::Ok && original.server && original.recipientCount == 1);
    });
    // A new TLS session opens a fresh provider/connection; receipt is durable.
    Connect(database, tls, 3, [&](NodeChannel& channel) {
        const auto replay = ExchangeSocial<SocialReceipt>(channel, Request(publish, 2));
        Check(replay.status == SocialStatus::Ok && replay.server == original.server && replay.recipientCount == 1);
        auto changed = publish; changed.text = "different body";
        Check(ExchangeSocial<SocialReceipt>(channel, Request(changed, 3)).status == SocialStatus::Conflict);
    });
    auto mailbox = database.Open();
    const auto pending = mailbox->PollPending(mapPeer, 1, database.recipient, database.recipientEpoch, 10, 5120);
    Check(pending.status == SocialStatus::Ok && pending.deliveries.size() == 1);
    const auto& delivery = pending.deliveries.front();
    Check(delivery.server == *original.server && delivery.text == publish.text && delivery.recipientSequence == 1);
    const SocialPoll poll{1,database.recipient,database.recipientEpoch};
    const SocialAccept accept{delivery};
    Connect(database, tls, 3, [&](NodeChannel& channel) {
        const auto fetched = ExchangeSocial<SocialPollResult>(channel,Request(poll,2));
        Check(fetched.status == SocialStatus::Ok && fetched.candidate &&
              EncodeSocial(*fetched.candidate) == EncodeSocial(delivery));
        const auto accepted = ExchangeSocial<SocialAcceptResult>(channel,Request(accept,3));
        Check(accepted.status == SocialStatus::Ok && accepted.outcome == SocialAcceptOutcome::Accepted);
    });
    const SocialAck ack{1, database.recipient, database.recipientEpoch, delivery.server, delivery.recipientSequence};
    // A fresh service DB connection remembers the accepted inbox after reconnect.
    Connect(database, tls, 4, [&](NodeChannel& channel) {
        const auto duplicate = ExchangeSocial<SocialAcceptResult>(channel,Request(accept,2));
        Check(duplicate.status == SocialStatus::Ok && duplicate.outcome == SocialAcceptOutcome::Duplicate);
        Check(ExchangeSocial<SocialAckResult>(channel, Request(ack, 3)).status == SocialStatus::Ok);
        Check(ExchangeSocial<SocialAckResult>(channel, Request(ack, 4)).status == SocialStatus::Ok);
    });
    const auto acknowledged = mailbox->PollPending(mapPeer, 1, database.recipient, database.recipientEpoch, 10, 5120);
    Check(acknowledged.status == SocialStatus::Ok && acknowledged.deliveries.empty());
    RunWorker(database,tls);
    // Revocation must beat both durable publish dedup and durable Ack replay.
    database.Exec("UPDATE registry_node_policy SET enabled=FALSE WHERE node_id=2");
    Connect(database, tls, 5, [&](NodeChannel& channel) {
        Check(ExchangeSocial<SocialReceipt>(channel, Request(publish, 2)).status == SocialStatus::Unauthorized);
        Check(ExchangeSocial<SocialAckResult>(channel, Request(ack, 3)).status == SocialStatus::Unauthorized);
        const auto fetched = ExchangeSocial<SocialPollResult>(channel,Request(poll,4));
        Check(fetched.status == SocialStatus::Unauthorized && !fetched.candidate);
        const auto rejected = ExchangeSocial<SocialAcceptResult>(channel,Request(accept,5));
        Check(rejected.status == SocialStatus::Unauthorized && rejected.outcome == SocialAcceptOutcome::Unknown);
    });
    database.Exec("UPDATE registry_node_policy SET enabled=TRUE WHERE node_id=2");
    database.Exec("UPDATE registry_node_policy SET enabled=FALSE WHERE node_id=1");
    Connect(database, tls, 4, [&](NodeChannel& channel) {
        Check(ExchangeSocial<SocialReceipt>(channel, Request(publish, 2)).status == SocialStatus::Unauthorized);
        const auto fetched = ExchangeSocial<SocialPollResult>(channel,Request(poll,3));
        Check(fetched.status == SocialStatus::Unauthorized && !fetched.candidate);
        const auto rejected = ExchangeSocial<SocialAcceptResult>(channel,Request(accept,4));
        Check(rejected.status == SocialStatus::Unauthorized && rejected.outcome == SocialAcceptOutcome::Unknown);
    });
    mailbox.reset();
}
} // namespace

int main(int argc, char** argv)
{
    const bool postgres = argc == 2 && std::string(argv[1]) == "--postgres";
    if (postgres && ConnectionConfig().empty()) {
        std::puts("SKIP: PostgreSQL social TLS connection configuration unset"); return 77;
    }
    try {
        DatabaseFixture database(postgres);
        Run(database);
        database.Finish();
        std::puts("PASS: real TLS + durable social provider replay, conflict, inbox/Ack and revocation");
        return 0;
    } catch (...) {
        // Never print DB errors, connection strings, argv or message bodies.
        std::puts("FAIL: durable social TLS integration"); return 1;
    }
}
