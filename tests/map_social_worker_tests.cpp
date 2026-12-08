#include "MapSocialWorker.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <stdexcept>
#include <thread>

using namespace mmo::services;
namespace {
int checks = 0;
void Check(bool value,int line) { ++checks; if (!value) throw std::runtime_error("check line "+std::to_string(line)); }
#define CHECK(value) Check(bool(value),__LINE__)
template<class F> void Wait(F probe)
{
    const auto deadline = std::chrono::steady_clock::now()+std::chrono::seconds(4);
    while (!probe()) {
        if (std::chrono::steady_clock::now() >= deadline) throw std::runtime_error("worker deadline");
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}
struct State {
    std::atomic<uint64_t> now{1000}; std::atomic<bool> healthy{true};
    std::atomic<unsigned> polls{0},accepts{0},acks{0},closes{0};
    std::atomic<bool> entered{false},wrongThread{false};
    std::mutex mutex; std::condition_variable wake;
    std::vector<SocialPublish> published;
    std::thread::id main = std::this_thread::get_id();
    bool blockPublish = false,blockPoll = false,blockAccept = false,release = false;
    unsigned retryPublications = 0;
    std::optional<SocialDelivery> delivery;
    SocialAcceptOutcome outcome = SocialAcceptOutcome::Accepted;
    bool forged = false,badAccept = false,loseHealthAfterPoll = false,loseHealthAfterAccept = false;
    void Unblock() { std::lock_guard<std::mutex> lock(mutex); release = true; wake.notify_all(); }
};
class FakeClient final : public IMapSocialClient {
public:
    explicit FakeClient(std::shared_ptr<State> state) : state_(std::move(state)) {}
    SocialReceipt Publish(const SocialPublish& request) override
    {
        WorkerThread(); std::unique_lock<std::mutex> lock(state_->mutex);
        state_->published.push_back(request); Block(lock,state_->blockPublish);
        if (state_->retryPublications) { --state_->retryPublications; return {SocialStatus::RetryLater,request.world,request.sender,request.client,{},{}}; }
        return {SocialStatus::Ok,request.world,request.sender,request.client,ChatId{7,8},uint32_t(1)};
    }
    SocialPollResult Poll(const SocialPoll& request) override
    {
        WorkerThread(); ++state_->polls; std::unique_lock<std::mutex> lock(state_->mutex); Block(lock,state_->blockPoll);
        auto delivery = state_->delivery;
        if (delivery && delivery->recipient != request.recipient) delivery.reset();
        if (delivery && state_->forged) ++delivery->recipientLeaseEpoch;
        if (state_->loseHealthAfterPoll) state_->healthy.store(false);
        return {SocialStatus::Ok,request,delivery};
    }
    SocialAcceptResult Accept(const SocialAccept& request) override
    {
        WorkerThread(); ++state_->accepts; std::unique_lock<std::mutex> lock(state_->mutex); Block(lock,state_->blockAccept);
        const auto& d = request.delivery;
        SocialAck identity{d.world,d.recipient,d.recipientLeaseEpoch,d.server,d.recipientSequence};
        if (state_->badAccept) ++identity.recipientSequence;
        if (state_->loseHealthAfterAccept) state_->healthy.store(false);
        return {SocialStatus::Ok,identity,state_->outcome};
    }
    SocialAckResult Ack(const SocialAck& request) override
    { WorkerThread(); ++state_->acks; return {SocialStatus::Ok,request}; }
    void Close() override { WorkerThread(); ++state_->closes; }
private:
    void WorkerThread() { if (std::this_thread::get_id() == state_->main) state_->wrongThread.store(true); }
    void Block(std::unique_lock<std::mutex>& lock,bool block)
    { if (block) { state_->entered.store(true); state_->wake.wait(lock,[&] { return state_->release; }); } }
    std::shared_ptr<State> state_;
};
MapSocialWorkerConfig Config(const std::shared_ptr<State>& state)
{
    MapSocialWorkerConfig config; config.world = 1; config.pollIntervalMs = config.retryIntervalMs = 10;
    config.nowMs = [state] { return state->now.load(); }; config.authorityUsable = [state] { return state->healthy.load(); };
    config.makeClient = [state] { return std::make_unique<FakeClient>(state); }; return config;
}
MapSocialTarget Target(uint64_t character = 100,uint64_t token = 1)
{ return {character,3,token,5000}; }
SocialDelivery Delivery()
{ return {1,200,100,3,{2,1},{7,8},ChatScope::Whisper,100,1,"hello"}; }
std::vector<MapSocialCompletion> Completions(IMapSocialBridge& bridge)
{ std::vector<MapSocialCompletion> result; Wait([&] { result = bridge.Drain(); return !result.empty(); }); return result; }
void PublishRetryAndBounds()
{
    auto state = std::make_shared<State>(); state->retryPublications = 1; state->blockPublish = true;
    auto config = Config(state); config.maxRecipients = 1; config.maxJobs = 1; config.maxCompletions = 1;
    auto worker = MakeMapSocialWorker(config);
    CHECK(worker->TrackRecipient(Target())); CHECK(!worker->TrackRecipient(Target(101)));
    CHECK(!worker->Publish(Target(),ChatScope::Party,200,"hello"));
    CHECK(!worker->Publish(Target(),ChatScope::Whisper,200,"bad\ntext"));
    CHECK(worker->Publish(Target(),ChatScope::Whisper,200,"你好"));
    Wait([&] { return state->entered.load(); });
    CHECK(!worker->Publish(Target(),ChatScope::Whisper,200,"queue full"));
    state->Unblock(); Wait([&] { std::lock_guard<std::mutex> lock(state->mutex); return state->published.size() == 1; });
    state->now.store(1020); CHECK(worker->TrackRecipient(Target()));
    std::vector<MapSocialCompletion> completions;
    Wait([&] { state->now.fetch_add(10); completions = worker->Drain(); return !completions.empty(); });
    CHECK(completions.size() == 1 && std::holds_alternative<MapSocialPublished>(completions.front()));
    {
        std::lock_guard<std::mutex> lock(state->mutex); CHECK(state->published.size() == 2);
        CHECK(state->published[0].client == state->published[1].client);
        CHECK(state->published[0].text == state->published[1].text && state->published[0].client.hi == 3 && state->published[0].client.lo > 0);
    }
    worker->Stop(); CHECK(!state->wrongThread.load()); CHECK(!worker->TrackRecipient(Target()));
}
void NoAckBeforeUiReceipt()
{
    auto state = std::make_shared<State>(); state->delivery = Delivery(); auto worker = MakeMapSocialWorker(Config(state));
    CHECK(worker->TrackRecipient(Target()));
    const auto values = Completions(*worker); CHECK(values.size() == 1);
    const auto& event = std::get<MapSocialDeliveryEvent>(values.front()); CHECK(event.outcome == SocialAcceptOutcome::Accepted);
    CHECK(state->accepts.load() == 1 && state->acks.load() == 0);
    const auto& d = event.delivery; const SocialAck ack{d.world,d.recipient,d.recipientLeaseEpoch,d.server,d.recipientSequence};
    auto wrong = ack; ++wrong.recipientLeaseEpoch; CHECK(!worker->Acknowledge(Target(),wrong));
    CHECK(worker->Acknowledge(Target(),ack)); Wait([&] { return state->acks.load() == 1; });
    worker->Stop(); CHECK(!state->wrongThread.load());
}
void StaleInFlightAndForget()
{
    auto state = std::make_shared<State>(); state->blockPublish = true; auto worker = MakeMapSocialWorker(Config(state));
    CHECK(worker->TrackRecipient(Target())); CHECK(worker->Publish(Target(),ChatScope::Whisper,200,"old session"));
    Wait([&] { return state->entered.load(); }); CHECK(worker->TrackRecipient(Target(100,2)));
    worker->ForgetRecipient(100,1); CHECK(!worker->TrackRecipient(Target()));
    CHECK(worker->Publish(Target(100,2),ChatScope::Whisper,200,"new session"));
    state->Unblock(); const auto values = Completions(*worker);
    CHECK(values.size() == 1 && std::get<MapSocialPublished>(values.front()).target.sessionToken == 2);
    worker->ForgetRecipient(100,2); CHECK(!worker->Publish(Target(100,2),ChatScope::Whisper,200,"gone"));
    worker->Stop();
}
void DeliveryGates(unsigned mode)
{
    auto state = std::make_shared<State>(); state->delivery = Delivery();
    state->forged = mode == 0; state->badAccept = mode == 1;
    if (mode == 2) state->outcome = SocialAcceptOutcome::Cancelled;
    state->loseHealthAfterPoll = mode == 3; state->loseHealthAfterAccept = mode == 4;
    state->blockAccept = mode == 5 || mode == 6;
    auto worker = MakeMapSocialWorker(Config(state)); CHECK(worker->TrackRecipient(Target()));
    if (mode == 5 || mode == 6) {
        Wait([&] { return state->entered.load(); });
        if (mode == 5) state->now.store(5000);
        else {
            CHECK(worker->TrackRecipient(Target(100,2)));
            std::lock_guard<std::mutex> lock(state->mutex); state->delivery.reset();
        }
        state->Unblock();
    }
    Wait([&] { return state->polls.load() > 0; });
    if (mode == 0 || mode == 3) { std::this_thread::sleep_for(std::chrono::milliseconds(20)); CHECK(state->accepts.load() == 0); }
    else Wait([&] { return state->accepts.load() > 0; });
    std::this_thread::sleep_for(std::chrono::milliseconds(20)); CHECK(worker->Drain().empty()); CHECK(state->acks.load() == 0);
    worker->Stop();
}
void DrainRechecksAndHealth()
{
    auto state = std::make_shared<State>(); state->delivery = Delivery(); auto worker = MakeMapSocialWorker(Config(state));
    CHECK(worker->TrackRecipient(Target())); Wait([&] { return state->accepts.load() == 1; });
    state->healthy.store(false); CHECK(worker->Drain().empty());
    CHECK(!worker->TrackRecipient(Target(101))); CHECK(!worker->Publish(Target(),ChatScope::Whisper,200,"unhealthy"));
    worker->Stop();
}
}
int main()
{
    try {
        PublishRetryAndBounds(); NoAckBeforeUiReceipt(); StaleInFlightAndForget();
        for (unsigned mode = 0; mode < 7; ++mode) DeliveryGates(mode);
        DrainRechecksAndHealth();
        std::printf("PASS Map social worker %d checks\n",checks); return 0;
    } catch (const std::exception& error) { std::fprintf(stderr,"FAIL %s\n",error.what()); return 1; }
}
