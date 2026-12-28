#include "SocialDaemon.h"
#include "SocialTlsFixture.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <mutex>
#include <string>
#include <system_error>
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
// wakeup and Stop() joined it forever.
//
// Handshake seam (no fixed sleep on the mutant path):
//  1. The hook is armed from the start but fires only once the backend for the real Hello exists
//     (state->opened > 0), i.e. on an idle wait AFTER the intended connection was served; earlier idle
//     waits (first loop after Start) pass through without consuming it.
//  2. In the window (predicate false, queue mutex held, not yet waiting) it signals `inWindow`, then
//     blocks until the stopper thread reports that RequestStop() has RETURNED.
//  3. The stopper thread waits for `inWindow`, signals `stopEntered`, calls RequestStop(), signals
//     `stopReturned`, then Stop() (join).
// Mutant (no mutex): RequestStop never touches the mutex, so it returns while the worker is provably
// still in the window; the notify is lost before the worker waits -> join hangs -> watchdog _Exit(3).
// This ordering is enforced by the handshake, not by scheduling luck.
// Fixed: RequestStop blocks on the mutex the hook holds, so it can NEVER return inside the window. The
// hook therefore cannot wait for `stopReturned` unconditionally (that would deadlock). After
// `stopEntered` it waits a bounded kGrace for `stopReturned`; expiry is the fixed build's expected
// path, then the worker waits (atomically releasing the mutex), RequestStop takes it, publishes stop and
// the notify wakes the worker. The grace only bounds the fixed build's latency; a residual mutant
// escape needs the stopper thread, already running, to not finish two non-blocking statements
// (atomic store + notify_all) within kGrace. See build-reports/r53seam/RESULT.md.
//
// Bootstrap cleanup (Codex finding S1, rc5blockers): the stopper thread only exists after Enter/Close, the inWindow
// check and std::async all succeeded. Any failure before that unwinds through the daemon destructor (Stop needs the
// queue mutex the hook holds), so the hook must never wait for the stopper unboundedly:
//  * the first wait is bounded (kSetup) and also ends on `abortHook`; on either it returns at once (setupFailed), never
//    throwing from the worker callback; main checks the flag after cleanup;
//  * a scope guard declared AFTER the daemon (so destroyed BEFORE it) sets `abortHook` and notifies on every exit path.
// Bootstrap controls (Bootstrap != None): simulate the failure exactly where the stopper would be created.
enum class Bootstrap { None, FailWithGuard, FailBoundOnly };
struct BootstrapResult { bool simulatedThrown = false, setupFailed = false; double seconds = 0; };
void StopNeverLosesIdleWorkerWakeup(mmo_test::social_tls::Fixtures& tls, Bootstrap mode = Bootstrap::None,
                                    BootstrapResult* out = nullptr)
{
    using namespace std::chrono;
    constexpr auto kGrace = seconds(2);
    constexpr auto kSetup = seconds(10);  // stopper creation is microseconds after inWindow; only a failure waits this
    auto state = std::make_shared<State>();
    std::mutex hm; std::condition_variable hcv;
    bool inWindow = false, stopEntered = false, stopReturned = false, fired = false;
    bool returnedInsideWindow = false, graceExpired = false, abortHook = false, setupFailed = false;
    auto c = Config(tls,state);
    c.testBeforeIdleWait = [&] {
        // Runs under the daemon queue mutex; uses only its own mutex (never the daemon's).
        if (state->opened.load() == 0) return; // not yet the intended post-Hello idle wait
        std::unique_lock<std::mutex> l(hm);
        if (fired) return;
        fired = true; inWindow = true; hcv.notify_all();
        // Bounded: the stopper may never exist (setup failure) -> release the queue mutex for cleanup.
        if (!hcv.wait_for(l,kSetup,[&] { return stopEntered || abortHook; }) || !stopEntered) { setupFailed = true; return; }
        if (hcv.wait_for(l,kGrace,[&] { return stopReturned; })) returnedInsideWindow = true;
        else graceExpired = true;
    };
    struct HookRelease {  // declared after `daemon`, so destroyed BEFORE it: frees a hook stuck in its first wait
        std::mutex& m; std::condition_variable& cv; bool& abortHook; bool armed;
        ~HookRelease() { if (!armed) return; { std::lock_guard<std::mutex> l(m); abortHook = true; } cv.notify_all(); }
    };
    struct Report {  // declared before `daemon`, so destroyed AFTER it: records a bootstrap control's outcome
        BootstrapResult* out; const bool& setupFailed; steady_clock::time_point t0;
        ~Report() { if (out) { out->setupFailed = setupFailed; out->seconds = duration<double>(steady_clock::now() - t0).count(); } }
    } report{out, setupFailed, steady_clock::now()};
    std::string error;
    auto daemon = SocialDaemon::Start(c,error);
    HookRelease release{hm, hcv, abortHook, mode != Bootstrap::FailBoundOnly};
    Check(bool(daemon));
    {
        auto client = NodeChannel::Connect(tls.Tls(2),"127.0.0.1",daemon->BoundPort());
        Check(bool(client));
        Enter(*client);
        client->Close();
    }
    {
        std::unique_lock<std::mutex> l(hm);
        Check(hcv.wait_for(l,seconds(5),[&] { return inWindow; }));
    }
    if (mode != Bootstrap::None) {  // control: the stopper/watchdog creation fails (e.g. std::async cannot start a thread)
        if (out) out->simulatedThrown = true;
        throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again), "simulated std::async failure");
    }
    auto stopped = std::async(std::launch::async, [&] {
        { std::lock_guard<std::mutex> l(hm); stopEntered = true; } hcv.notify_all();
        daemon->RequestStop();
        { std::lock_guard<std::mutex> l(hm); stopReturned = true; } hcv.notify_all();
        daemon->Stop();
    });
    if (stopped.wait_for(kGrace + seconds(5)) != std::future_status::ready) {
        std::lock_guard<std::mutex> l(hm);
        std::fprintf(stderr,"social_daemon_tests: R-53 SocialDaemon::Stop() hung > 7 s (lost idle-worker wakeup; "
                     "RequestStop returned inside window=%d)\n", int(returnedInsideWindow));
        std::fflush(stderr);
        std::_Exit(3); // the stuck worker can never be joined
    }
    stopped.get();
    std::lock_guard<std::mutex> l(hm);
    // Fixed build: RequestStop needs the mutex the hook holds, so it can never return inside the window.
    Check(fired && graceExpired && !returnedInsideWindow && !setupFailed);
    ++checks;
}
// Bootstrap failure control (S1): the failure must unwind and the test exit in bounded time. With the guard the hook
// is released at once; without it (bound only) it is released by kSetup. Returns 0 on PASS.
int BootstrapControl(mmo_test::social_tls::Fixtures& tls, Bootstrap mode, double limitSeconds)
{
    BootstrapResult r;
    bool caught = false;
    try { StopNeverLosesIdleWorkerWakeup(tls, mode, &r); }
    catch (const std::system_error&) { caught = true; }
    const bool ok = caught && r.simulatedThrown && r.setupFailed && r.seconds < limitSeconds;
    std::printf("bootstrap-control %s: caught=%d simulated=%d hookReleased=%d elapsed=%.2fs (limit %.0fs) -> %s\n",
                mode == Bootstrap::FailWithGuard ? "guard" : "bound-only", int(caught), int(r.simulatedThrown),
                int(r.setupFailed), r.seconds, limitSeconds, ok ? "PASS" : "FAIL");
    std::fflush(stdout);
    return ok ? 0 : 1;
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
    Check(BootstrapControl(tls, Bootstrap::FailWithGuard, 5.0) == 0);
}
} // namespace
int main(int argc, char** argv)
{
    if (argc > 1 && std::string(argv[1]) == "--only-stop-wakeup") {
        try { mmo_test::social_tls::Fixtures tls; StopNeverLosesIdleWorkerWakeup(tls); std::puts("stop-wakeup PASS"); return 0; }
        catch (...) { std::puts("FAIL: stop-wakeup"); return 1; }
    }
    if (argc > 1 && std::string(argv[1]) == "--bootstrap-failure-control") {
        try {
            mmo_test::social_tls::Fixtures tls;
            const int a = BootstrapControl(tls, Bootstrap::FailWithGuard, 5.0);
            const int b = BootstrapControl(tls, Bootstrap::FailBoundOnly, 15.0);
            return a + b == 0 ? 0 : 1;
        }
        catch (...) { std::puts("FAIL: bootstrap-failure-control"); return 1; }
    }
    try { Run(); std::printf("social_daemon_tests: %u checks PASS (mock provider, real TLS)\n",checks); return 0; }
    catch (...) { std::puts("FAIL: bounded Social daemon integration"); return 1; }
}
