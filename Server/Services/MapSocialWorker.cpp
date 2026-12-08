#include "MapSocialWorker.h"
#include "../Platform/Platform.h"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <limits>
#include <map>
#include <mutex>
#include <thread>

namespace mmo::services {
namespace {
std::atomic<uint64_t> publicationSequence{0}; // survives bridge replacement within this process
uint64_t NextPublication()
{
    auto previous = publicationSequence.load();
    do { if (previous == UINT64_C(0x7fffffffffffffff)) return 0; }
    while (!publicationSequence.compare_exchange_weak(previous,previous+1));
    return previous+1;
}
bool SameTarget(const MapSocialTarget& a,const MapSocialTarget& b)
{ return a.character == b.character && a.leaseEpoch == b.leaseEpoch && a.sessionToken == b.sessionToken; }
bool SameAck(const SocialAck& a,const SocialAck& b)
{
    return a.world == b.world && a.recipient == b.recipient && a.recipientLeaseEpoch == b.recipientLeaseEpoch &&
        a.server == b.server && a.recipientSequence == b.recipientSequence;
}
template<class T> bool Valid(const T& value)
{ try { static_cast<void>(EncodeSocial(SocialMessage{value})); return true; } catch (...) { return false; } }
uint64_t Later(uint64_t now,uint32_t delay)
{ return now > UINT64_MAX-delay ? UINT64_MAX : now+delay; }
class Worker final : public IMapSocialBridge {
public:
    explicit Worker(MapSocialWorkerConfig config) : config_(std::move(config))
    {
        if (!config_.world || !config_.authorityUsable || !config_.makeClient ||
            !config_.maxRecipients || config_.maxRecipients > 8192 || !config_.maxJobs || config_.maxJobs > 4096 ||
            !config_.maxCompletions || config_.maxCompletions > 4096 || !config_.maxDrain || config_.maxDrain > 64 ||
            !config_.pollIntervalMs || config_.pollIntervalMs > 60000 || !config_.retryIntervalMs || config_.retryIntervalMs > 60000)
            throw std::invalid_argument("invalid Map social worker configuration");
        if (!config_.nowMs) config_.nowMs = [] { return mmo::platform::NowMs(); };
        thread_ = std::thread([this] { Run(); });
    }
    ~Worker() override { Stop(); }
    bool TrackRecipient(const MapSocialTarget& target) override
    {
        if (!Live(target)) return false;
        std::lock_guard<std::mutex> lock(mutex_);
        auto found = targets_.find(target.character);
        if (found != targets_.end()) {
            const auto& old = found->second.target;
            if (target.sessionToken < old.sessionToken || target.leaseEpoch < old.leaseEpoch ||
                (target.sessionToken == old.sessionToken && target.leaseEpoch != old.leaseEpoch)) return false;
            if (!SameTarget(old,target)) found->second.nextPoll = 0;
            found->second.target = target;
        } else {
            if (targets_.size() >= config_.maxRecipients) return false;
            targets_.emplace(target.character,Subscription{target,0});
        }
        wake_.notify_one(); return true;
    }
    void ForgetRecipient(uint64_t character,uint64_t token) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = targets_.find(character);
        if (found != targets_.end() && found->second.target.sessionToken == token) targets_.erase(found);
        wake_.notify_one();
    }
    bool Publish(const MapSocialTarget& target,ChatScope scope,uint64_t destination,const std::string& text) override
    {
        if (!Live(target) || (scope != ChatScope::Whisper && scope != ChatScope::Guild) || !destination ||
            !ChatTextRules::Valid(text)) return false;
        std::lock_guard<std::mutex> lock(mutex_);
        MapSocialTarget current;
        if (jobSlots_ >= config_.maxJobs || !CurrentLocked(target,current)) return false;
        const auto sequence = NextPublication(); if (!sequence) return false;
        Job job; job.target = current;
        job.publication = {config_.world,target.character,target.leaseEpoch,{target.leaseEpoch,sequence},scope,destination,text};
        jobs_.push_back(std::move(job)); ++jobSlots_; wake_.notify_one(); return true;
    }
    bool Acknowledge(const MapSocialTarget& target,const SocialAck& ack) override
    {
        if (!Live(target) || !Valid(ack) || ack.world != config_.world || ack.recipient != target.character ||
            ack.recipientLeaseEpoch != target.leaseEpoch) return false;
        std::lock_guard<std::mutex> lock(mutex_);
        MapSocialTarget current;
        if (jobSlots_ >= config_.maxJobs || !CurrentLocked(target,current)) return false;
        // Repeated UI receipts need no extra queue slot for the same logical Ack.
        for (const auto& job : jobs_) if (job.isAck && SameTarget(job.target,target) && SameAck(job.ack,ack)) return true;
        Job job; job.target = current; job.isAck = true; job.ack = ack;
        jobs_.push_back(std::move(job)); ++jobSlots_; wake_.notify_one(); return true;
    }
    std::vector<MapSocialCompletion> Drain() override
    {
        std::vector<MapSocialCompletion> result;
        std::lock_guard<std::mutex> lock(mutex_);
        for (size_t count = 0; !completions_.empty() && count < config_.maxDrain; ++count) {
            auto value = std::move(completions_.front()); completions_.pop_front();
            MapSocialTarget current;
            const auto& target = std::visit([](const auto& event) -> const MapSocialTarget& { return event.target; },value);
            if (CurrentLocked(target,current)) {
                std::visit([&](auto& event) { event.target = current; },value);
                result.push_back(std::move(value));
            }
        }
        wake_.notify_one(); return result;
    }
    void Stop() override
    {
        stopping_.store(true); wake_.notify_all();
        if (thread_.joinable()) thread_.join();
    }
private:
    struct Subscription { MapSocialTarget target; uint64_t nextPoll; };
    struct Job {
        MapSocialTarget target;
        SocialPublish publication;
        SocialAck ack;
        bool isAck = false;
        uint64_t due = 0;
    };
    uint64_t Now() const noexcept { try { return config_.nowMs(); } catch (...) { return UINT64_MAX; } }
    bool Healthy() const noexcept
    { try { return !stopping_.load() && config_.authorityUsable(); } catch (...) { return false; } }
    bool Live(const MapSocialTarget& target) const
    { return target.character && target.leaseEpoch && target.sessionToken && Healthy() && Now() < target.usableUntilMs; }
    // mutex held; only immutable snapshots are observed, never a Core object.
    bool CurrentLocked(const MapSocialTarget& target,MapSocialTarget& current) const
    {
        const auto found = targets_.find(target.character);
        if (found == targets_.end() || !SameTarget(found->second.target,target) || !Live(found->second.target)) return false;
        current = found->second.target; return true;
    }
    bool Current(const MapSocialTarget& target,MapSocialTarget& current)
    { std::lock_guard<std::mutex> lock(mutex_); return CurrentLocked(target,current); }
    void Complete(MapSocialCompletion value)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto& target = std::visit([](const auto& event) -> const MapSocialTarget& { return event.target; },value);
        MapSocialTarget current;
        if (completions_.size() < config_.maxCompletions && CurrentLocked(target,current)) {
            std::visit([&](auto& event) { event.target = current; },value);
            completions_.push_back(std::move(value));
        }
    }
    bool TakeJob(Job& job)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = jobs_.begin(); it != jobs_.end();) {
            MapSocialTarget current;
            if (!CurrentLocked(it->target,current)) { it = jobs_.erase(it); --jobSlots_; continue; }
            if (it->due <= Now() && (it->isAck || completions_.size() < config_.maxCompletions)) {
                job = std::move(*it); job.target = current; jobs_.erase(it); return true;
            }
            ++it;
        }
        return false;
    }
    bool TakeTarget(MapSocialTarget& target)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (targets_.empty() || completions_.size() >= config_.maxCompletions) return false;
        auto it = targets_.upper_bound(cursor_);
        for (size_t count = 0; count < targets_.size(); ++count) {
            if (it == targets_.end()) it = targets_.begin();
            auto& sub = it->second;
            if (Live(sub.target) && sub.nextPoll <= Now()) {
                target = sub.target; cursor_ = it->first; sub.nextPoll = Later(Now(),config_.pollIntervalMs); return true;
            }
            ++it;
        }
        return false;
    }
    void ProcessJob(Job job,IMapSocialClient& client)
    {
        bool retry = false;
        MapSocialTarget current;
        if (Current(job.target,current)) {
            try {
                if (job.isAck) {
                    const auto result = client.Ack(job.ack);
                    retry = !Valid(result) || !SameAck(result.ack,job.ack) ||
                        result.status == SocialStatus::RetryLater || result.status == SocialStatus::Overloaded;
                } else {
                    const auto result = client.Publish(job.publication);
                    retry = !Valid(result) || result.world != job.publication.world || result.sender != job.publication.sender ||
                        !(result.client == job.publication.client) || result.status == SocialStatus::RetryLater || result.status == SocialStatus::Overloaded;
                    if (!retry) Complete(MapSocialPublished{current,result});
                }
            } catch (...) { retry = true; client.Close(); }
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (retry && CurrentLocked(job.target,current)) {
            job.target = current; job.due = Later(Now(),config_.retryIntervalMs); jobs_.push_back(std::move(job));
        } else --jobSlots_;
    }
    void Poll(MapSocialTarget target,IMapSocialClient& client)
    {
        MapSocialTarget current;
        if (!Current(target,current)) return;
        const SocialPoll request{config_.world,current.character,current.leaseEpoch};
        const auto result = client.Poll(request);
        if (!Current(target,current) || !Valid(result) || result.status != SocialStatus::Ok ||
            result.poll.world != request.world || result.poll.recipient != request.recipient ||
            result.poll.recipientLeaseEpoch != request.recipientLeaseEpoch || !result.candidate) return;
        const auto& delivery = *result.candidate;
        const SocialAck identity{delivery.world,delivery.recipient,delivery.recipientLeaseEpoch,delivery.server,delivery.recipientSequence};
        const auto accepted = client.Accept(SocialAccept{delivery});
        if (!Current(target,current) || !Valid(accepted) || !SameAck(accepted.identity,identity) ||
            accepted.status != SocialStatus::Ok || (accepted.outcome != SocialAcceptOutcome::Accepted &&
            accepted.outcome != SocialAcceptOutcome::Duplicate)) return;
        Complete(MapSocialDeliveryEvent{current,delivery,accepted.outcome});
    }
    void Run() noexcept
    {
        try {
            auto client = config_.makeClient();
            if (!client) throw std::runtime_error("social client unavailable");
            while (!stopping_.load()) {
                bool worked = false;
                if (Healthy()) {
                    Job job;
                    if (TakeJob(job)) { ProcessJob(std::move(job),*client); worked = true; }
                    MapSocialTarget target;
                    if (TakeTarget(target)) {
                        try { Poll(target,*client); } catch (...) { client->Close(); }
                        worked = true;
                    }
                } else client->Close();
                if (!worked) { std::unique_lock<std::mutex> lock(mutex_); wake_.wait_for(lock,std::chrono::milliseconds(10)); }
            }
            client->Close();
        } catch (...) { stopping_.store(true); }
    }
    MapSocialWorkerConfig config_;
    std::atomic<bool> stopping_{false};
    std::mutex mutex_;
    std::condition_variable wake_;
    std::thread thread_;
    std::map<uint64_t,Subscription> targets_;
    std::deque<Job> jobs_;
    std::deque<MapSocialCompletion> completions_;
    size_t jobSlots_ = 0;
    uint64_t cursor_ = 0;
};
} // namespace
std::shared_ptr<IMapSocialBridge> MakeMapSocialWorker(MapSocialWorkerConfig config)
{ return std::make_shared<Worker>(std::move(config)); }
} // namespace mmo::services
