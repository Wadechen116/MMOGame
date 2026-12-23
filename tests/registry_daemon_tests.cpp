#include "RegistryDaemon.h"
#include "RegistryBackendFactory.h"
#include "WorldStore.h"
#include "RegistryDaemonTlsFixture.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>

using namespace mmo;
using namespace mmo::services;
using namespace std::chrono;

namespace {
int checks=0;
#define CHECK(c) do { if (!(c)) throw std::runtime_error(std::string("line ")+std::to_string(__LINE__)+": " #c); ++checks; } while(false)

template<class Predicate> void Await(Predicate predicate,const char* description,uint32_t timeout=5000)
{
    const auto deadline=steady_clock::now()+milliseconds(timeout);
    while (!predicate()) {
        if (steady_clock::now()>=deadline) throw std::runtime_error(description);
        std::this_thread::sleep_for(milliseconds(2));
    }
}
std::unique_ptr<RegistryBackend> Backend(const std::string& path)
{
    std::string error;
    auto result=OpenRegistryBackend(path,error);
    CHECK(result!=nullptr);
    return result;
}
void Seed(const std::string& path,bool gateway=false)
{
    auto backend=Backend(path);
    auto* registry=backend->Get();
    CHECK(registry->SetPolicy(2,ControlRole::Map,true)==store::WErr::Ok);
    CHECK(registry->IssueAdmission(2,200,200,ControlRole::Map,0,60000)==store::WErr::Ok);
    if (gateway) {
        CHECK(registry->SetPolicy(3,ControlRole::Gateway,true)==store::WErr::Ok);
        CHECK(registry->IssueAdmission(3,300,300,ControlRole::Gateway,0,60000)==store::WErr::Ok);
    }
}
RegistryDaemonConfig Config(const mmo_test::registry_daemon_tls::Fixtures& fixtures,const std::string& path)
{
    RegistryDaemonConfig config;
    config.tls=fixtures.Tls(1);
    config.maxWorkers=2; config.maxQueued=2; config.maxRequests=4096;
    config.peers={{2,ControlRole::Map,{true,true,true}},{3,ControlRole::Gateway,{true,true,true}}};
    config.backendOpener=[path](std::string& error)->std::unique_ptr<IRegistryBackend> {
        return OpenRegistryBackend(path,error);
    };
    return config;
}
std::unique_ptr<RegistryDaemon> Start(RegistryDaemonConfig config)
{
    std::string error;
    auto daemon=RegistryDaemon::Start(std::move(config),error);
    CHECK(daemon!=nullptr && daemon->BoundPort()!=0);
    return daemon;
}
std::unique_ptr<NodeChannel> Connect(const mmo_test::registry_daemon_tls::Fixtures& fixtures,unsigned node,const RegistryDaemon& daemon)
{
    auto channel=NodeChannel::Connect(fixtures.Tls(node),"127.0.0.1",daemon.BoundPort());
    CHECK(channel!=nullptr);
    return channel;
}
Frame Request(const ControlMessage& message,uint64_t node,uint64_t request,uint64_t boot=0)
{
    const uint64_t identity=boot?boot:node*100;
    return {MessageTypeOf(message),identity,request,node,identity,EncodeControl(message)};
}
template<class Reply> Reply Exchange(NodeChannel& client,const ControlMessage& message,uint64_t node,uint64_t request,uint64_t boot=0)
{
    CHECK(client.SendFrame(Request(message,node,request,boot)));
    Frame response;
    CHECK(client.ReceiveFrame(response));
    CHECK(response.sourceNode==1 && response.sourceBoot==100 && response.requestHi==(boot?boot:node*100) && response.requestLo==request);
    ControlMessage decoded;
    CHECK(DecodeControl(response.type,response.payload,decoded) && std::holds_alternative<Reply>(decoded));
    return std::get<Reply>(decoded);
}
RegisterNode Registration(ControlRole role,uint16_t port)
{
    RegisterNode value;
    value.role=role; value.capacity=100; value.endpoint.family=4; value.endpoint.port=port;
    value.endpoint.address[0]=127; value.endpoint.address[3]=1;
    return value;
}
void Enter(NodeChannel& client,uint64_t node,ControlRole role)
{
    CHECK(Exchange<NodeHelloResult>(client,NodeHello{role},node,1).status==WireStatus::Ok);
    const auto result=Exchange<RegisterNodeResult>(client,Registration(role,static_cast<uint16_t>(9000+node)),node,2);
    CHECK(result.status==WireStatus::Ok && result.registrationEpoch && *result.registrationEpoch==1);
}
void Closed(NodeChannel& channel)
{
    Frame ignored;
    CHECK(!channel.ReceiveFrame(ignored));
}

void RealProviderAndStop(const mmo_test::registry_daemon_tls::Fixtures& fixtures)
{
    const auto path=fixtures.Database("real");
    Seed(path,true);
    auto config=Config(fixtures,path);
    std::atomic<unsigned> opened{0};
    std::atomic<bool> wrongThread{false};
    const auto parent=std::this_thread::get_id();
    std::mutex mutex;
    std::set<std::thread::id> workerIds;
    config.backendOpener=[&](std::string& error)->std::unique_ptr<IRegistryBackend> {
        if (std::this_thread::get_id()==parent) wrongThread.store(true);
        {
            std::lock_guard<std::mutex> lock(mutex);
            workerIds.insert(std::this_thread::get_id());
        }
        ++opened;
        return OpenRegistryBackend(path,error);
    };
    auto daemon=Start(std::move(config));
    auto map=Connect(fixtures,2,*daemon);
    Enter(*map,2,ControlRole::Map);
    Heartbeat heartbeat{1,1,1,200,20,true,false};
    CHECK(Exchange<HeartbeatResult>(*map,heartbeat,2,3).status==WireStatus::Ok);
    auto gateway=Connect(fixtures,3,*daemon);
    Enter(*gateway,3,ControlRole::Gateway);
    auto missing=Exchange<ResolveRegionResult>(*gateway,ResolveRegion{{1,1,1}},3,3);
    CHECK(missing.status==WireStatus::NotFound || missing.status==WireStatus::RetryLater);
    auto db=persist::Database::Open(path);
    CHECK(db.ok());
    store::WorldStore world(*db.value(), mmo::persist::kRawHandleForTest);
    world.SetRequireRegistration(true);
    const store::RegionKey region{1,1,1};
    auto lease=world.Acquire(region,{2,200},30000);
    CHECK(std::holds_alternative<store::Lease>(lease));
    const store::Fence fence{region,{2,200},1};
    CHECK(std::holds_alternative<uint64_t>(world.Append(fence,{200,100},0,{{0,0,10,"spawn"}},{{5001,2,1,1,true,"hp=100"}})));
    auto admin=Backend(path);
    CHECK(admin->Get()->PublishReadyProof(fence,1,1,10000)==store::WErr::Ok);
    const auto route=Exchange<ResolveRegionResult>(*gateway,ResolveRegion{{1,1,1}},3,4);
    CHECK(route.status==WireStatus::Ok && route.ownerNode && *route.ownerNode==2 && route.ownerBoot && *route.ownerBoot==200);
    CHECK(route.endpoint && route.endpoint->port==9002 && route.committedSequence && *route.committedSequence==1);
    CHECK(opened.load()==2 && !wrongThread.load());
    {
        std::lock_guard<std::mutex> lock(mutex);
        CHECK(workerIds.size()==2);
    }
    // Both connections are live; stop must observe its flag between requests,
    // rather than wait for the entire 4096-request connection quota.
    std::atomic<unsigned> replies{0};
    std::atomic<bool> clientFailed{false};
    std::thread chatter([&] {
        try {
            uint64_t number=4;
            for (;;) {
                Heartbeat next{1,number-2,1,200,20,true,false};
                if (!map->SendFrame(Request(next,2,number))) break;
                Frame response;
                if (!map->ReceiveFrame(response)) break;
                ++replies; ++number;
            }
        } catch (...) { clientFailed.store(true); }
        map->Close();
    });
    struct Join {
        std::thread& t; RegistryDaemon& daemon;
        ~Join() { if(t.joinable()) { daemon.Stop(); t.join(); } }
    } join{chatter,*daemon};
    Await([&]{return replies.load()>=2;},"active heartbeat client did not run");
    const auto start=steady_clock::now();
    daemon->Stop();
    CHECK(steady_clock::now()-start<seconds(5));
    chatter.join();
    gateway->Close();
    CHECK(!clientFailed.load());
    const auto stats=daemon->Stats();
    CHECK(stats.active==0 && stats.queued==0 && stats.peakActive==2 && stats.finished==stats.started);
    CHECK(opened.load()<=2);
    daemon->Stop(); // idempotent
}

void FirstFrameAndRole(const mmo_test::registry_daemon_tls::Fixtures& fixtures)
{
    const auto path=fixtures.Database("refusals");
    Seed(path);
    auto config=Config(fixtures,path);
    config.peers.resize(1);
    std::atomic<unsigned> opens{0};
    config.backendOpener=[&](std::string& error)->std::unique_ptr<IRegistryBackend> {
        ++opens; return OpenRegistryBackend(path,error);
    };
    auto daemon=Start(std::move(config));
    {
        auto client=Connect(fixtures,2,*daemon);
        CHECK(Exchange<NodeHelloResult>(*client,NodeHello{ControlRole::Gateway},2,1).status==WireStatus::Unauthorized);
        Closed(*client);
    }
    {
        auto client=Connect(fixtures,2,*daemon);
        CHECK(client->SendFrame(Request(Registration(ControlRole::Map,9002),2,2)));
        Closed(*client); // Register cannot be the first message
    }
    {
        auto client=Connect(fixtures,2,*daemon);
        Frame malformed{static_cast<uint16_t>(ControlType::NodeHello),200,3,2,200,{0xff}};
        CHECK(client->SendFrame(malformed)); Closed(*client);
    }
    {
        auto client=Connect(fixtures,2,*daemon);
        Frame forged=Request(NodeHello{ControlRole::Map},2,4);
        forged.sourceNode=3;
        // The normal channel API refuses outbound impersonation before any
        // server/provider work. Raw-wire spoof rejection is covered by NodeChannel tests.
        CHECK(!client->SendFrame(forged));
        CHECK(client->Error()==ChannelError::PeerIdentity);
        client->Close();
    }
    // A correctly CA-signed node3 certificate is not in this daemon's allowlist.
    {
        auto unknown=NodeChannel::Connect(fixtures.Tls(3),"127.0.0.1",daemon->BoundPort());
        if (unknown) { unknown->SendFrame(Request(NodeHello{ControlRole::Map},3,1)); Closed(*unknown); }
    }
    Await([&]{return daemon->Stats().finished>=4;},"refused sessions did not finish");
    daemon->Stop();
    CHECK(opens.load()==0);
    const auto stats=daemon->Stats();
    CHECK(stats.identityRefusals>=1 && stats.protocolRefusals>=2);
    auto admin=Backend(path);
    // No refused first message can consume the deployment admission.
    const auto registration=admin->Get()->Register({2,200,ControlRole::Map},{200,500},Registration(ControlRole::Map,9002));
    CHECK(registration.status==WireStatus::Ok && registration.registrationEpoch && *registration.registrationEpoch==1);
}

void AclAndLiveReplacement(const mmo_test::registry_daemon_tls::Fixtures& fixtures)
{
    {
        const auto path=fixtures.Database("acl");
        Seed(path);
        auto config=Config(fixtures,path);
        config.peers[0].acl.allowRegister=false;
        auto daemon=Start(std::move(config));
        auto client=Connect(fixtures,2,*daemon);
        CHECK(Exchange<NodeHelloResult>(*client,NodeHello{ControlRole::Map},2,1).status==WireStatus::Ok);
        CHECK(Exchange<RegisterNodeResult>(*client,Registration(ControlRole::Map,9002),2,2).status==WireStatus::Unauthorized);
        Closed(*client);
        daemon->Stop();
        auto admin=Backend(path);
        const auto unused=admin->Get()->Register({2,200,ControlRole::Map},{200,500},Registration(ControlRole::Map,9002));
        CHECK(unused.status==WireStatus::Ok && unused.registrationEpoch && *unused.registrationEpoch==1);
    }
    {
        const auto path=fixtures.Database("replace");
        Seed(path);
        auto daemon=Start(Config(fixtures,path));
        auto original=Connect(fixtures,2,*daemon);
        Enter(*original,2,ControlRole::Map);
        CHECK(Exchange<HeartbeatResult>(*original,Heartbeat{1,1,1,20,0,true,false},2,3).status==WireStatus::Ok);
        auto db=persist::Database::Open(path);
        CHECK(db.ok());
        store::WorldStore world(*db.value(), mmo::persist::kRawHandleForTest);
        world.SetRequireRegistration(true);
        const store::RegionKey region{1,1,2};
        CHECK(std::holds_alternative<store::Lease>(world.Acquire(region,{2,200},30000)));
        auto admin=Backend(path);
        CHECK(admin->Get()->IssueAdmission(2,201,201,ControlRole::Map,1,60000)==store::WErr::Ok);
        auto replacementTls=fixtures.Tls(2);
        replacementTls.localBoot=201;
        auto replacement=NodeChannel::Connect(replacementTls,"127.0.0.1",daemon->BoundPort());
        CHECK(replacement!=nullptr);
        CHECK(Exchange<NodeHelloResult>(*replacement,NodeHello{ControlRole::Map},2,1,201).status==WireStatus::Ok);
        const auto result=Exchange<RegisterNodeResult>(*replacement,Registration(ControlRole::Map,9002),2,2,201);
        CHECK(result.status==WireStatus::Ok && result.registrationEpoch && *result.registrationEpoch==2);
        const auto revoked=Exchange<HeartbeatResult>(*original,Heartbeat{1,2,1,20,0,true,false},2,4);
        CHECK(revoked.status==WireStatus::StaleEpoch || revoked.status==WireStatus::Unauthorized);
        Closed(*original);
        const auto stale=world.Acquire(region,{2,200},30000);
        CHECK(std::holds_alternative<store::WErr>(stale) && std::get<store::WErr>(stale)==store::WErr::NotOwner);
        replacement->Close();
        daemon->Stop();
    }
}

void QueueAndRequestQuotas(const mmo_test::registry_daemon_tls::Fixtures& fixtures)
{
    const auto path=fixtures.Database("quota");
    Seed(path);
    auto config=Config(fixtures,path);
    config.tls.timeoutMs=2500; config.maxWorkers=1; config.maxQueued=1;
    std::atomic<unsigned> opens{0};
    config.backendOpener=[&](std::string& error)->std::unique_ptr<IRegistryBackend> {
        ++opens; return OpenRegistryBackend(path,error);
    };
    auto daemon=Start(std::move(config));
    auto active=Connect(fixtures,2,*daemon); // no first frame: occupies a bounded worker receive
    Await([&]{return daemon->Stats().active==1;},"worker was not occupied");
    auto queued=Connect(fixtures,2,*daemon);
    Await([&]{return daemon->Stats().queued==1;},"channel was not queued");
    auto overflow=Connect(fixtures,2,*daemon);
    Await([&]{return daemon->Stats().rejectedQueue>=1;},"accepted-channel queue did not reject overflow");
    Closed(*overflow);
    const auto start=steady_clock::now();
    daemon->Stop();
    CHECK(steady_clock::now()-start<seconds(7));
    const auto stats=daemon->Stats();
    CHECK(stats.peakActive==1 && stats.peakQueued==1 && stats.queued==0 && stats.active==0);
    CHECK(opens.load()==0); // no queued/idle unauthenticated session created a DB backend
    active->Close(); queued->Close();

    config=Config(fixtures,path); config.maxRequests=2;
    auto limited=Start(std::move(config));
    auto client=Connect(fixtures,2,*limited);
    Enter(*client,2,ControlRole::Map); // prefetched Hello counts as request 1; Register is request 2
    Closed(*client);
    limited->Stop();
    CHECK(limited->Stats().finished==1);
}

void InvalidAndUnavailable(const mmo_test::registry_daemon_tls::Fixtures& fixtures)
{
    const auto path=fixtures.Database("invalid");
    auto config=Config(fixtures,path);
    std::string error;
    config.peers.push_back(config.peers.front());
    CHECK(!RegistryDaemon::Start(config,error));
    config=Config(fixtures,path); config.maxWorkers=17;
    CHECK(!RegistryDaemon::Start(config,error));
    config=Config(fixtures,path); config.tls.expectedPeerNode=2;
    CHECK(!RegistryDaemon::Start(config,error));
    config=Config(fixtures,path); config.numericAddress="localhost";
    CHECK(!RegistryDaemon::Start(config,error));
    config=Config(fixtures,path);
    config.backendOpener=[](std::string& message)->std::unique_ptr<IRegistryBackend> {
        message="test-private-configuration-not-for-output"; return nullptr;
    };
    auto daemon=Start(std::move(config));
    auto client=Connect(fixtures,2,*daemon);
    CHECK(client->SendFrame(Request(NodeHello{ControlRole::Map},2,1)));
    Closed(*client);
    Await([&]{return daemon->Stats().backendFailures==1;},"backend-open failure did not finish");
    daemon->Stop();
    CHECK(daemon->Stats().active==0);
}
} // namespace

int main()
{
    std::setvbuf(stdout,nullptr,_IONBF,0);
    try {
        mmo_test::registry_daemon_tls::Fixtures fixtures;
        RealProviderAndStop(fixtures);
        FirstFrameAndRole(fixtures);
        AclAndLiveReplacement(fixtures);
        QueueAndRequestQuotas(fixtures);
        InvalidAndUnavailable(fixtures);
        std::printf("registry_daemon_tests: %d checks passed (real TLS + SQLite Registry provider)\n",checks);
        return 0;
    } catch(const std::exception& error) {
        std::printf("FAIL registry daemon after %d checks: %s\n",checks,error.what());
        return 1;
    }
}
