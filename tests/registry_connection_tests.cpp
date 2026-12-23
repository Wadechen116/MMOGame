#include "RegistryConnection.h"
#include <openssl/ec.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/x509v3.h>

#include <array>
#include <cstdio>
#include <filesystem>
#include <future>
#include <memory>
#include <stdexcept>
#include <string>

#ifdef MMO_TEST_REGISTRY_STORAGE
#include "RegistryStore.h"
#include "WorldStore.h"
#endif

using namespace mmo::services;
#define CHECK(condition) do { if (!(condition)) throw std::runtime_error( \
    std::string("line ") + std::to_string(__LINE__) + ": " #condition); } while (false)

namespace {
using Key = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using Cert = std::unique_ptr<X509, decltype(&X509_free)>;
using Bio = std::unique_ptr<BIO, decltype(&BIO_free)>;

Key MakeKey()
{
    std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> context(
        EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr), EVP_PKEY_CTX_free);
    CHECK(context && EVP_PKEY_keygen_init(context.get()) == 1);
    CHECK(EVP_PKEY_CTX_set_ec_paramgen_curve_nid(context.get(), NID_X9_62_prime256v1) == 1);
    EVP_PKEY* raw = nullptr;
    CHECK(EVP_PKEY_keygen(context.get(), &raw) == 1);
    return Key(raw, EVP_PKEY_free);
}

void Extension(X509* certificate, X509* issuer, int id, const char* text)
{
    X509V3_CTX context{};
    X509V3_set_ctx(&context, issuer, certificate, nullptr, nullptr, 0);
    std::unique_ptr<X509_EXTENSION, decltype(&X509_EXTENSION_free)> extension(
        X509V3_EXT_conf_nid(nullptr, &context, id, text), X509_EXTENSION_free);
    CHECK(extension && X509_add_ext(certificate, extension.get(), -1) == 1);
}

Cert Certificate(EVP_PKEY* key, long serial, const std::string& name,
                 X509* issuer, EVP_PKEY* issuerKey)
{
    Cert certificate(X509_new(), X509_free);
    CHECK(certificate && X509_set_version(certificate.get(), 2) == 1);
    CHECK(ASN1_INTEGER_set(X509_get_serialNumber(certificate.get()), serial) == 1);
    CHECK(X509_gmtime_adj(X509_getm_notBefore(certificate.get()), -60));
    CHECK(X509_gmtime_adj(X509_getm_notAfter(certificate.get()), 86400));
    CHECK(X509_set_pubkey(certificate.get(), key) == 1);
    X509_NAME* subject = X509_get_subject_name(certificate.get());
    CHECK(X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_ASC,
        reinterpret_cast<const unsigned char*>(name.c_str()), -1, -1, 0) == 1);
    CHECK(X509_set_issuer_name(certificate.get(), issuer ? X509_get_subject_name(issuer) : subject) == 1);
    Extension(certificate.get(), issuer ? issuer : certificate.get(), NID_basic_constraints,
        issuer ? "critical,CA:FALSE" : "critical,CA:TRUE");
    Extension(certificate.get(), issuer ? issuer : certificate.get(), NID_key_usage,
        issuer ? "critical,digitalSignature" : "critical,keyCertSign,cRLSign");
    if (issuer)
    {
        Extension(certificate.get(), issuer, NID_ext_key_usage, "serverAuth,clientAuth");
        Extension(certificate.get(), issuer, NID_subject_alt_name, ("DNS:" + name).c_str());
    }
    CHECK(X509_sign(certificate.get(), issuer ? issuerKey : key, EVP_sha256()) > 0);
    return certificate;
}

void SaveCertificate(const std::filesystem::path& path, X509* certificate)
{
    Bio out(BIO_new_file(path.string().c_str(), "w"), BIO_free);
    CHECK(out && PEM_write_bio_X509(out.get(), certificate) == 1);
}

class Fixtures {
public:
    Fixtures()
    {
        std::array<unsigned char, 12> random{};
        CHECK(RAND_bytes(random.data(), static_cast<int>(random.size())) == 1);
        constexpr char hex[] = "0123456789abcdef";
        std::string suffix;
        for (const auto byte : random) { suffix += hex[byte >> 4]; suffix += hex[byte & 15]; }
        directory = std::filesystem::temp_directory_path() / ("mmogame_registry_tls_" + suffix);
        CHECK(std::filesystem::create_directory(directory));
        auto rootKey = MakeKey();
        auto root = Certificate(rootKey.get(), 1, "registry-fixture-root", nullptr, nullptr);
        ca = (directory / "ca.crt").string();
        SaveCertificate(ca, root.get());
        for (unsigned node = 1; node <= 2; ++node)
        {
            auto key = MakeKey();
            auto certificate = Certificate(key.get(), static_cast<long>(node + 1),
                "node" + std::to_string(node) + ".mmo.internal", root.get(), rootKey.get());
            const auto prefix = directory / ("node" + std::to_string(node));
            certificates[node - 1] = prefix.string() + ".crt";
            keys[node - 1] = prefix.string() + ".key";
            SaveCertificate(certificates[node - 1], certificate.get());
            Bio out(BIO_new_file(keys[node - 1].c_str(), "w"), BIO_free);
            CHECK(out && PEM_write_bio_PrivateKey(out.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr) == 1);
        }
    }
    ~Fixtures() { std::error_code ignored; std::filesystem::remove_all(directory, ignored); }
    NodeTlsConfig Tls(unsigned node, uint32_t timeoutMs = 2000) const
    {
        CHECK(node == 1 || node == 2);
        return {node, node * 100, node == 1 ? 2u : 1u, ca,
            certificates[node - 1], keys[node - 1], timeoutMs};
    }
#ifdef MMO_TEST_REGISTRY_STORAGE
    std::string DatabasePath() const { return (directory / "registry.db").string(); }
#endif
private:
    std::filesystem::path directory;
    std::string ca;
    std::array<std::string, 2> certificates, keys;
};

RegistryConnectionConfig Config(uint32_t limit)
{
    return {{1, 100, {2, 200, ControlRole::Map}, {true, true, true}}, limit};
}
ServiceEndpoint Endpoint()
{
    ServiceEndpoint endpoint;
    endpoint.family = 4; endpoint.port = 9001;
    endpoint.address[0] = 127; endpoint.address[3] = 1;
    return endpoint;
}
RegisterNode Registration() { return {ControlRole::Map, Endpoint(), 100}; }
Frame Request(const ControlMessage& message, uint64_t number, uint64_t boot = 200)
{
    return {MessageTypeOf(message), 9, number, 2, boot, EncodeControl(message)};
}
template <typename T>
T Exchange(NodeChannel& client, const ControlMessage& message, uint64_t number, uint64_t boot = 200)
{
    CHECK(client.SendFrame(Request(message, number, boot)));
    Frame reply;
    CHECK(client.ReceiveFrame(reply));
    CHECK(reply.sourceNode == 1 && reply.sourceBoot == 100);
    CHECK(reply.requestHi == 9 && reply.requestLo == number);
    ControlMessage decoded;
    CHECK(DecodeControl(reply.type, reply.payload, decoded) && std::holds_alternative<T>(decoded));
    return std::get<T>(decoded);
}
void NoMoreReplies(NodeChannel& client)
{
    Frame reply;
    CHECK(!client.ReceiveFrame(reply));
    CHECK(!client.IsOpen());
}
void Enter(NodeChannel& client)
{
    CHECK(Exchange<NodeHelloResult>(client, NodeHello{ControlRole::Map}, 1).status == WireStatus::Ok);
    CHECK(Exchange<RegisterNodeResult>(client, Registration(), 2).registrationEpoch == uint64_t{17});
}

// Only tests transport/session integration. This mock has no shared database,
// request log, admission, lease or readiness authority implementation.
class Backend : public IRegistryBackend {
public:
    unsigned registers = 0, heartbeats = 0, resolves = 0;
    WireStatus heartbeatStatus = WireStatus::Ok;
    bool throwHeartbeatOnce = false;
    RegisterNodeResult Register(const AuthenticatedPeer& peer, const RegistryRequestId& id,
        const RegisterNode& registration) override
    {
        CHECK(peer.node == 2 && peer.boot == 200 && peer.role == ControlRole::Map);
        CHECK(id.hi == 9 && id.lo == 2 && registration.role == ControlRole::Map);
        ++registers;
        return {WireStatus::Ok, 17};
    }
    HeartbeatResult Heartbeat(const AuthenticatedPeer& peer, const RegistryRequestId& id,
        const mmo::services::Heartbeat& heartbeat) override
    {
        CHECK(peer.node == 2 && peer.boot == 200 && peer.role == ControlRole::Map);
        CHECK(id.hi == 9 && id.lo >= 3 && heartbeat.registrationEpoch == 17);
        ++heartbeats;
        if (throwHeartbeatOnce) { throwHeartbeatOnce = false; throw std::runtime_error("fixture DB failure"); }
        return {heartbeatStatus};
    }
    ResolveRegionResult Resolve(const AuthenticatedPeer& peer, const RegistryRequestId& id,
        uint64_t epoch, const ResolveRegion& query) override
    {
        CHECK(peer.node == 2 && peer.boot == 200 && peer.role == ControlRole::Map);
        CHECK(id.hi == 9 && id.lo == 4 && epoch == 17);
        ++resolves;
        ResolveRegionResult result;
        result.region = query.region; result.ownerNode = 2; result.ownerBoot = 200;
        result.ownerEpoch = 7; result.committedSequence = 11; result.endpoint = Endpoint();
        result.ready = true; result.leaseRemainingMs = 1000; result.proofRemainingMs = 500;
        return result;
    }
};

template <typename Client>
RegistryConnectionResult Run(Fixtures& fixtures, RegistryConnectionConfig config,
    Backend& backend, Client clientWork, uint32_t serverTimeoutMs = 2000)
{
    NodeListener listener(fixtures.Tls(1, serverTimeoutMs));
    CHECK(listener.Listen());
    const auto port = listener.BoundPort();
    auto server = std::async(std::launch::async, [&] {
        auto channel = listener.Accept();
        CHECK(channel);
        const auto result = RunRegistryConnection(*channel, config, &backend);
        CHECK(!channel->IsOpen());
        return result;
    });
    auto client = NodeChannel::Connect(fixtures.Tls(2), "127.0.0.1", port);
    CHECK(client);
    clientWork(*client);
    client->Close();
    return server.get();
}

void SuccessfulFlowAndLimit(Fixtures& fixtures)
{
    Backend backend;
    const auto result = Run(fixtures, Config(4), backend, [](NodeChannel& client) {
        Enter(client);
        CHECK(Exchange<HeartbeatResult>(client,
            mmo::services::Heartbeat{17, 1, 10, 500, 50, true, false}, 3).status == WireStatus::Ok);
        const auto route = Exchange<ResolveRegionResult>(client, ResolveRegion{{1, 2, 3}}, 4);
        CHECK(route.ownerEpoch == uint64_t{7} && route.proofRemainingMs == uint32_t{500});
        NoMoreReplies(client);
    });
    CHECK(result.finish == RegistryConnectionFinish::RequestLimit);
    CHECK(result.received == 4 && result.dispatched == 4 && result.replies == 4);
    CHECK(backend.registers == 1 && backend.heartbeats == 1 && backend.resolves == 1);
}

void RejectionAndRevocation(Fixtures& fixtures)
{
    for (const auto status : {WireStatus::Unauthorized, WireStatus::StaleEpoch})
    {
        Backend backend; backend.heartbeatStatus = status;
        const auto result = Run(fixtures, Config(8), backend, [status](NodeChannel& client) {
            Enter(client);
            CHECK(Exchange<HeartbeatResult>(client,
                mmo::services::Heartbeat{17, 1, 0, 1, 0, false, false}, 3).status == status);
            NoMoreReplies(client); // final revocation frame arrives before socket EOF
        });
        CHECK(result.finish == RegistryConnectionFinish::AuthorizationDenied);
        CHECK(result.received == 3 && result.replies == 3 && backend.heartbeats == 1);
    }
    {
        Backend backend;
        const auto result = Run(fixtures, Config(8), backend, [](NodeChannel& client) {
            CHECK(Exchange<NodeHelloResult>(client, NodeHello{ControlRole::Registry}, 1).status == WireStatus::Unauthorized);
            NoMoreReplies(client);
        });
        CHECK(result.finish == RegistryConnectionFinish::AuthorizationDenied && result.replies == 1);
        CHECK(backend.registers == 0 && backend.heartbeats == 0 && backend.resolves == 0);
    }
    {
        Backend backend;
        auto config = Config(8); config.session.acl.allowRegister = false;
        const auto result = Run(fixtures, config, backend, [](NodeChannel& client) {
            CHECK(Exchange<NodeHelloResult>(client, NodeHello{ControlRole::Map}, 1).status == WireStatus::Ok);
            CHECK(Exchange<RegisterNodeResult>(client, Registration(), 2).status == WireStatus::Unauthorized);
            NoMoreReplies(client);
        });
        CHECK(result.finish == RegistryConnectionFinish::AuthorizationDenied && result.replies == 2);
        CHECK(backend.registers == 0 && backend.heartbeats == 0 && backend.resolves == 0);
    }
    for (unsigned mutation = 0; mutation < 2; ++mutation)
    {
        Backend backend;
        auto config = Config(8);
        if (!mutation) config.session.peer.node = 3;
        else config.session.peer.boot = 201;
        const auto result = Run(fixtures, config, backend, [](NodeChannel& client) {
            CHECK(client.SendFrame(Request(NodeHello{ControlRole::Map}, 1)));
            NoMoreReplies(client);
        });
        CHECK(result.finish == RegistryConnectionFinish::PeerIdentity);
        CHECK(result.received == 1 && result.dispatched == 0 && result.replies == 0);
        CHECK(backend.registers == 0 && backend.heartbeats == 0 && backend.resolves == 0);
    }
}

void MalformedExceptionsAndTimeout(Fixtures& fixtures)
{
    {
        Backend backend;
        const auto result = Run(fixtures, Config(8), backend, [](NodeChannel& client) {
            auto frame = Request(NodeHello{ControlRole::Map}, 1);
            frame.payload.resize(3);
            CHECK(client.SendFrame(frame));
            Frame reply;
            CHECK(client.ReceiveFrame(reply));
            ControlMessage decoded;
            CHECK(DecodeControl(reply.type, reply.payload, decoded));
            CHECK(std::get<ControlError>(decoded).status == WireStatus::InvalidInput);
            NoMoreReplies(client);
        });
        CHECK(result.finish == RegistryConnectionFinish::ProtocolError && result.replies == 1);
        CHECK(backend.registers == 0);
    }
    {
        Backend backend; backend.throwHeartbeatOnce = true;
        const auto result = Run(fixtures, Config(4), backend, [](NodeChannel& client) {
            Enter(client);
            const mmo::services::Heartbeat heartbeat{17, 1, 0, 1, 0, false, false};
            CHECK(Exchange<HeartbeatResult>(client, heartbeat, 3).status == WireStatus::RetryLater);
            CHECK(Exchange<HeartbeatResult>(client, heartbeat, 3).status == WireStatus::Ok);
            NoMoreReplies(client);
        });
        CHECK(result.finish == RegistryConnectionFinish::RequestLimit && result.replies == 4);
        CHECK(backend.heartbeats == 2);
    }
    {
        Backend backend;
        const auto result = Run(fixtures, Config(8), backend,
            [](NodeChannel& client) { NoMoreReplies(client); }, 150);
        CHECK(result.finish == RegistryConnectionFinish::ReceiveFailed && result.channelError == ChannelError::Timeout);
        CHECK(result.received == 0 && result.dispatched == 0 && result.replies == 0);
    }
    for (const uint32_t limit : {0u, 4097u})
    {
        Backend backend;
        const auto result = Run(fixtures, Config(limit), backend,
            [](NodeChannel& client) { NoMoreReplies(client); });
        CHECK(result.finish == RegistryConnectionFinish::InvalidConfig);
        CHECK(result.received == 0 && result.replies == 0 && backend.registers == 0);
    }
}

void FirstFrameHandoffAndStop(Fixtures& fixtures)
{
    for (unsigned mode = 0; mode < 4; ++mode) {
        std::atomic<bool> stop{mode == 1};
        struct StoppingBackend : Backend {
            std::atomic<bool>& stop;
            bool stopAfterRegister;
            StoppingBackend(std::atomic<bool>& flag, bool after) : stop(flag), stopAfterRegister(after) {}
            RegisterNodeResult Register(const AuthenticatedPeer& peer, const RegistryRequestId& id,
                                       const RegisterNode& value) override {
                auto result = Backend::Register(peer, id, value);
                if (stopAfterRegister) stop.store(true);
                return result;
            }
        } backend(stop, mode == 3);
        NodeListener listener(fixtures.Tls(1));
        CHECK(listener.Listen());
        const auto port = listener.BoundPort();
        auto server = std::async(std::launch::async, [&] {
            auto channel = listener.Accept();
            CHECK(channel && channel->PeerNode() == 2 && channel->PeerBoot() == 0);
            Frame initial;
            CHECK(channel->ReceiveFrame(initial));
            CHECK(channel->PeerNode() == 2 && channel->PeerBoot() == 200);
            if (mode == 2) initial.sourceBoot = 201; // Trusted handoff must not cross identities.
            return RunRegistryConnection(*channel, Config(mode == 3 ? 8 : 2), &backend,
                                         std::move(initial), &stop);
        });
        auto client = NodeChannel::Connect(fixtures.Tls(2), "127.0.0.1", port);
        CHECK(client);
        if (mode == 0 || mode == 3) {
            CHECK(Exchange<NodeHelloResult>(*client, NodeHello{ControlRole::Map}, 1).status == WireStatus::Ok);
            CHECK(Exchange<RegisterNodeResult>(*client, Registration(), 2).registrationEpoch == uint64_t{17});
        } else CHECK(client->SendFrame(Request(NodeHello{ControlRole::Map}, 1)));
        NoMoreReplies(*client);
        const auto result = server.get();
        if (mode == 0 || mode == 3) {
            CHECK(result.received == 2 && result.dispatched == 2 && result.replies == 2 && backend.registers == 1);
            CHECK(result.finish == (mode == 3 ? RegistryConnectionFinish::StopRequested : RegistryConnectionFinish::RequestLimit));
        } else {
            CHECK(result.received == 0 && result.dispatched == 0 && result.replies == 0 && backend.registers == 0);
            CHECK(result.finish == (mode == 1 ? RegistryConnectionFinish::StopRequested : RegistryConnectionFinish::PeerIdentity));
        }
    }
}

#ifdef MMO_TEST_REGISTRY_STORAGE
// Each worker constructs and destroys its own persistent provider/connection on
// that worker. The calling thread owns a separate trusted deployment connection.
template <typename Client>
RegistryConnectionResult RunPersistent(Fixtures& fixtures, const std::string& path,
    RegistryConnectionConfig config, Client clientWork)
{
    NodeListener listener(fixtures.Tls(1, 5000));
    CHECK(listener.Listen());
    const auto port = listener.BoundPort();
    auto server = std::async(std::launch::async, [&] {
        auto opened = mmo::persist::Database::Open(path);
        CHECK(opened.ok());
        auto database = std::move(opened.value());
        mmo::store::RegistryStore provider(*database, mmo::persist::kRawHandleForTest);
        auto channel = listener.Accept();
        CHECK(channel);
        const auto result = RunRegistryConnection(*channel, config, &provider);
        CHECK(!channel->IsOpen());
        return result;
    });
    auto tls = fixtures.Tls(2, 5000);
    tls.localBoot = config.session.peer.boot;
    auto client = NodeChannel::Connect(tls, "127.0.0.1", port);
    CHECK(client);
    clientWork(*client);
    client->Close();
    return server.get();
}

void PersistentSqliteRevocationAndRecovery(Fixtures& fixtures)
{
    using namespace mmo::store;
    const std::string path = fixtures.DatabasePath();
    auto opened = mmo::persist::Database::Open(path);
    CHECK(opened.ok());
    auto database = std::move(opened.value());
    RegistryStore admin(*database, mmo::persist::kRawHandleForTest);
    WorldStore world(*database, mmo::persist::kRawHandleForTest);
    world.SetRequireRegistration(true);
    CHECK(admin.SetPolicy(2, ControlRole::Map, true) == WErr::Ok);
    CHECK(admin.IssueAdmission(2, 200, 1, ControlRole::Map, 0, 60000) == WErr::Ok);

    const RegionKey region{41, 42, 43};
    const ResolveRegion query{{41, 42, 43}};
    const Fence oldFence{region, {2, 200}, 1};
    const auto first = RunPersistent(fixtures, path, Config(12), [&](NodeChannel& client) {
        CHECK(Exchange<NodeHelloResult>(client, NodeHello{ControlRole::Map}, 1).status == WireStatus::Ok);
        const auto registration = Exchange<RegisterNodeResult>(client, Registration(), 2);
        CHECK(registration.status == WireStatus::Ok && registration.registrationEpoch == uint64_t{1});
        CHECK(Exchange<HeartbeatResult>(client,
            mmo::services::Heartbeat{1, 1, 0, 1, 0, true, false}, 3).status == WireStatus::Ok);

        // The same wire RequestId is deliberately reused as durable state changes.
        const auto absent = Exchange<ResolveRegionResult>(client, query, 4);
        CHECK(absent.status == WireStatus::NotFound || absent.status == WireStatus::RetryLater);
        CHECK(!absent.ownerNode && !absent.endpoint);

        const auto acquired = world.Acquire(region, {2, 200}, 10000);
        CHECK(std::holds_alternative<Lease>(acquired));
        CHECK(std::get<Lease>(acquired).epoch == 1 && std::get<Lease>(acquired).committedSeq == 0);
        const auto appended = world.Append(oldFence, {800, 1}, 0,
            {{0, 0, 71, "owner-state"}}, {{440, 2, 1, 1, true, "hp=75;pos=8,9"}});
        CHECK(std::holds_alternative<uint64_t>(appended) && std::get<uint64_t>(appended) == 1);
        const auto noProof = Exchange<ResolveRegionResult>(client, query, 4);
        CHECK(noProof.status == WireStatus::RetryLater && !noProof.ownerNode && !noProof.endpoint);

        CHECK(admin.PublishReadyProof(oldFence, 1, 1, 5000) == WErr::Ok);
        const auto route = Exchange<ResolveRegionResult>(client, query, 4);
        CHECK(route.status == WireStatus::Ok && route.ownerNode == uint64_t{2} && route.ownerBoot == uint64_t{200});
        CHECK(route.ownerEpoch == uint64_t{1} && route.committedSequence == uint64_t{1});
        CHECK(route.leaseRemainingMs && *route.leaseRemainingMs > 0 && route.proofRemainingMs && *route.proofRemainingMs > 0);

        // Trusted bootstrap replaces the boot in a different DB connection while
        // the old mTLS connection remains live. No test calls a mock provider.
        CHECK(admin.IssueAdmission(2, 201, 2, ControlRole::Map, 1, 60000) == WErr::Ok);
        const auto replaced = admin.Register({2, 201, ControlRole::Map}, {500, 1}, Registration());
        CHECK(replaced.status == WireStatus::Ok && replaced.registrationEpoch == uint64_t{2});
        const auto revoked = Exchange<ResolveRegionResult>(client, query, 4);
        CHECK(revoked.status == WireStatus::Unauthorized || revoked.status == WireStatus::StaleEpoch);
        CHECK(!revoked.ownerNode && !revoked.ownerBoot && !revoked.endpoint && !revoked.leaseRemainingMs);
        NoMoreReplies(client);
    });
    CHECK(first.finish == RegistryConnectionFinish::AuthorizationDenied);
    CHECK(first.received == 7 && first.dispatched == 7 && first.replies == 7);
    const auto oldAcquire = world.Acquire(region, {2, 200}, 10000);
    CHECK(std::holds_alternative<WErr>(oldAcquire) && std::get<WErr>(oldAcquire) == WErr::NotOwner);
    const auto oldRenew = world.Renew(oldFence, 10000);
    CHECK(std::holds_alternative<WErr>(oldRenew) && std::get<WErr>(oldRenew) == WErr::NotOwner);
    const auto oldWrite = world.Append(oldFence, {800, 2}, 1, {{0, 0, 72, "retired-write"}}, {});
    CHECK(std::holds_alternative<WErr>(oldWrite));
    CHECK(std::get<WErr>(oldWrite) == WErr::ExpiredLease || std::get<WErr>(oldWrite) == WErr::NotOwner);
    CHECK(admin.PublishReadyProof(oldFence, 1, 1, 5000) == WErr::NotOwner);

    auto replacementConfig = Config(6);
    replacementConfig.session.peer.boot = 201;
    const Fence nextFence{region, {2, 201}, 2};
    const auto second = RunPersistent(fixtures, path, replacementConfig, [&](NodeChannel& client) {
        CHECK(Exchange<NodeHelloResult>(client, NodeHello{ControlRole::Map}, 101, 201).status == WireStatus::Ok);
        const auto registration = Exchange<RegisterNodeResult>(client, Registration(), 102, 201);
        CHECK(registration.status == WireStatus::Ok && registration.registrationEpoch == uint64_t{2});
        CHECK(Exchange<HeartbeatResult>(client,
            mmo::services::Heartbeat{2, 1, 0, 1, 0, true, false}, 103, 201).status == WireStatus::Ok);
        const auto revokedLease = Exchange<ResolveRegionResult>(client, query, 104, 201);
        CHECK(revokedLease.status == WireStatus::RetryLater && !revokedLease.ownerNode && !revokedLease.endpoint);

        const auto acquired = world.Acquire(region, {2, 201}, 10000);
        CHECK(std::holds_alternative<Lease>(acquired));
        CHECK(std::get<Lease>(acquired).epoch == 2 && std::get<Lease>(acquired).committedSeq == 1);
        const auto recovered = world.LoadRegion(region);
        CHECK(std::holds_alternative<RegionSnapshot>(recovered));
        const auto& snapshot = std::get<RegionSnapshot>(recovered);
        CHECK(snapshot.lease.epoch == 2 && snapshot.lease.committedSeq == 1);
        CHECK(snapshot.entities.size() == 1 && snapshot.entities[0].entityId == 440);
        CHECK(snapshot.entities[0].alive && snapshot.entities[0].state == "hp=75;pos=8,9");
        const auto noProof = Exchange<ResolveRegionResult>(client, query, 104, 201);
        CHECK(noProof.status == WireStatus::RetryLater && !noProof.ownerNode && !noProof.endpoint);
        CHECK(admin.PublishReadyProof(nextFence, 2, snapshot.lease.committedSeq, 5000) == WErr::Ok);
        const auto route = Exchange<ResolveRegionResult>(client, query, 104, 201);
        CHECK(route.status == WireStatus::Ok && route.ownerBoot == uint64_t{201});
        CHECK(route.ownerEpoch == uint64_t{2} && route.committedSequence == uint64_t{1});
        CHECK(route.leaseRemainingMs && *route.leaseRemainingMs > 0 && route.proofRemainingMs && *route.proofRemainingMs > 0);
        NoMoreReplies(client);
    });
    CHECK(second.finish == RegistryConnectionFinish::RequestLimit);
    CHECK(second.received == 6 && second.dispatched == 6 && second.replies == 6);
    std::puts("registry_connection_tests: PASS actual mTLS + persistent SQLite revocation/recovery (single host; no PG/multi-PC HA)");
}
#endif
} // namespace

int main()
{
    try
    {
        Fixtures fixtures;
        SuccessfulFlowAndLimit(fixtures);
        RejectionAndRevocation(fixtures);
        MalformedExceptionsAndTimeout(fixtures);
        FirstFrameHandoffAndStop(fixtures);
        std::puts("registry_connection_tests: PASS actual loopback mTLS/session integration (mock provider; no DB/HA)");
#ifdef MMO_TEST_REGISTRY_STORAGE
        PersistentSqliteRevocationAndRecovery(fixtures);
#endif
        return 0;
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "registry_connection_tests: %s\n", error.what());
        return 1;
    }
}
