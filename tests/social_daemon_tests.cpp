#include "SocialDaemon.h"
#include "SocialTlsFixture.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <string>
#include <thread>

using namespace mmo::services;
namespace {
unsigned checks = 0;
void Check(bool value) { ++checks; if (!value) throw std::runtime_error("social daemon check failed"); }
template<class Predicate>
void Wait(Predicate predicate)
{
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    while (!predicate()) {
        Check(std::chrono::steady_clock::now() < until);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}
struct State {
    std::atomic<unsigned> opened{0}, calls{0};
    std::atomic<bool> healthy{true}, hold{false}, entered{false}, release{false}, correctOwner{true};
};
class Backend final : public ISocialBackend {
public:
    explicit Backend(std::shared_ptr<State> state) : state_(std::move(state)), owner_(std::this_thread::get_id())
    { ++state_->opened; }
    ~Backend() override { if (owner_ != std::this_thread::get_id()) state_->correctOwner = false; }
    SocialReceipt Publish(const AuthenticatedPeer& peer, const SocialRequestId&, const SocialPublish& p) override
    {
        if (owner_ != std::this_thread::get_id() || peer.node != 2 || peer.boot != 200) state_->correctOwner = false;
        ++state_->calls; state_->entered = true;
        if (state_->hold) {
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            while (!state_->release && std::chrono::steady_clock::now() < until)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return {SocialStatus::Ok,p.world,p.sender,p.client,ChatId{10,20},1};
    }
    SocialAckResult Ack(const AuthenticatedPeer&, const SocialRequestId&, const SocialAck& a) override
    { return {SocialStatus::NotFound,a}; }
private:
    std::shared_ptr<State> state_;
    std::thread::id owner_;
};
SocialDaemonConfig Config(mmo_test::social_tls::Fixtures& tls, const std::shared_ptr<State>& state)
{
    SocialDaemonConfig c;
    c.tls = tls.Tls(1,500); c.tls.expectedPeerNode = 0;
    c.peers = {{2,ControlRole::Map,{true,true,true,true}}};
    c.maxWorkers = 1; c.maxQueued = 1; c.maxRequests = 3;
    c.authorityUsable = [state] { return state->healthy.load(); };
    c.backendOpener = [state](std::string&) { return std::make_unique<Backend>(state); };
    return c;
}
Frame Hello(ControlRole role = ControlRole::Map)
{
    const ControlMessage hello = NodeHello{role};
    return {MessageTypeOf(hello),1,1,2,200,EncodeControl(hello)};
}
void Enter(NodeChannel& channel, WireStatus expected = WireStatus::Ok, ControlRole role = ControlRole::Map)
{
    Check(bool(channel.SendFrame(Hello(role))));
    Frame response;
    Check(bool(channel.ReceiveFrame(response)));
    Check(response.sourceNode == 1 && response.sourceBoot == 100 && response.requestHi == 1 && response.requestLo == 1);
    ControlMessage message;
    Check(DecodeControl(response.type,response.payload,message));
    Check(std::holds_alternative<NodeHelloResult>(message) && std::get<NodeHelloResult>(message).status == expected);
}
void Publish(NodeChannel& channel)
{
    const SocialMessage publication = SocialPublish{1,2,3,{3,1},ChatScope::Whisper,6,"fixture"};
    Check(bool(channel.SendFrame({SocialTypeOf(publication),1,2,2,200,EncodeSocial(publication)})));
}
// R-53 (same root cause as R-35): SocialDaemon::RequestStop() stored `stop` and notified queuedCv
// without the queue mutex, so a worker between its predicate check and its untimed wait lost the
// wakeup and Stop() joined it forever. The seam parks the worker in exactly that window while Stop()
// runs. Fixed: 1 pass. Mutant (notify without the mutex): hang -> _Exit(3) after the 5 s watchdog.
void StopNeverLosesIdleWorkerWakeup(mmo_test::social_tls::Fixtures& tls)
{
    auto state = std::make_shared<State>();
    std::promise<void> inWindow; std::atomic<bool> armed{false};
    auto c = Config(tls,state);
    c.testBeforeIdleWait = [&] {
        if (!armed.exchange(false)) return;
        inWindow.set_value();
        std::this_thread::sleep_for(std::chrono::milliseconds(300)); // Stop() is requested meanwhile
    };
    std::string error;
    auto daemon = SocialDaemon::Start(c,error);
    Check(bool(daemon));
    armed = true; // the first idle wait already happened inside Start()
    {
        auto client = NodeChannel::Connect(tls.Tls(2),"127.0.0.1",daemon->BoundPort());
        Check(bool(client));
        Enter(*client);
        client->Close();
    }
    Check(inWindow.get_future().wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    auto stopped = std::async(std::launch::async, [&] { daemon->Stop(); });
    if (stopped.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
        std::fprintf(stderr,"social_daemon_tests: R-53 SocialDaemon::Stop() hung > 5 s (lost idle-worker wakeup)\n");
        std::fflush(stderr);
        std::_Exit(3); // the stuck worker can never be joined
    }
    stopped.get();
    ++checks;
}
void Run()
{
    mmo_test::social_tls::Fixtures tls;
    std::string error;
    for (unsigned mutation = 0; mutation < 8; ++mutation) {
        auto state = std::make_shared<State>();
        auto c = Config(tls,state);
        if (mutation == 0) c.authorityUsable = {};
        if (mutation == 1) state->healthy = false;
        if (mutation == 2) c.maxWorkers = 17;
        if (mutation == 3) c.maxQueued = 0;
        if (mutation == 4) c.peers[0].role = ControlRole::Gateway;
        if (mutation == 5) c.peers.push_back(c.peers[0]);
        if (mutation == 6) c.tls.expectedPeerNode = 2;
        if (mutation == 7) c.authorityUsable = []() -> bool { throw std::runtime_error("health failure"); };
        Check(!SocialDaemon::Start(c,error) && state->opened == 0);
    }
    {
        auto state = std::make_shared<State>();
        auto daemon = SocialDaemon::Start(Config(tls,state),error);
        Check(bool(daemon));
        auto client = NodeChannel::Connect(tls.Tls(2),"127.0.0.1",daemon->BoundPort());
        Check(bool(client));
        Enter(*client,WireStatus::Unauthorized,ControlRole::Gateway);
        Frame response; Check(!client->ReceiveFrame(response));
        Wait([&] { return daemon->Stats().finished == 1; });
        Check(state->opened == 0 && daemon->Stats().identityRefusals == 1);
        daemon->Stop();
    }
    {
        auto state = std::make_shared<State>(); state->hold = true;
        auto daemon = SocialDaemon::Start(Config(tls,state),error);
        Check(bool(daemon));
        auto first = NodeChannel::Connect(tls.Tls(2),"127.0.0.1",daemon->BoundPort());
        Check(bool(first)); Enter(*first); Publish(*first);
        Wait([&] { return state->entered.load(); });
        auto queued = NodeChannel::Connect(tls.Tls(2),"127.0.0.1",daemon->BoundPort());
        Check(bool(queued));
        Wait([&] { return daemon->Stats().queued == 1; });
        auto rejected = NodeChannel::Connect(tls.Tls(2),"127.0.0.1",daemon->BoundPort());
        Check(bool(rejected));
        Wait([&] { return daemon->Stats().rejectedQueue == 1; });
        const auto stats = daemon->Stats();
        Check(stats.active == 1 && stats.peakActive == 1 && stats.peakQueued == 1 && state->opened == 1);
        daemon->RequestStop(); state->release = true;
        daemon->Stop();
        Frame response; Check(!first->ReceiveFrame(response)); // no success reply after stop
        Check(!queued->ReceiveFrame(response) && !rejected->ReceiveFrame(response));
        Check(state->calls == 1 && state->correctOwner && daemon->Stats().queued == 0 && daemon->Stats().finished == 1);
    }
    {
        auto state = std::make_shared<State>();
        auto daemon = SocialDaemon::Start(Config(tls,state),error);
        Check(bool(daemon));
        state->healthy = false;
        Wait([&] { return daemon->IsStopping(); });
        daemon->Stop();
        Check(state->opened == 0);
    }
    StopNeverLosesIdleWorkerWakeup(tls);
}
} // namespace
int main(int argc, char** argv)
{
    if (argc > 1 && std::string(argv[1]) == "--only-stop-wakeup") {
        try { mmo_test::social_tls::Fixtures tls; StopNeverLosesIdleWorkerWakeup(tls); std::puts("stop-wakeup PASS"); return 0; }
        catch (...) { std::puts("FAIL: stop-wakeup"); return 1; }
    }
    try { Run(); std::printf("social_daemon_tests: %u checks PASS (mock provider, real TLS)\n",checks); return 0; }
    catch (...) { std::puts("FAIL: bounded Social daemon integration"); return 1; }
}
