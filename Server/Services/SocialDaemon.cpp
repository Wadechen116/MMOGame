#include "SocialDaemon.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <limits>
#include <mutex>
#include <thread>
#include <utility>

namespace mmo::services {
namespace {
constexpr uint64_t kMaxBoot = uint64_t(std::numeric_limits<int64_t>::max());

bool Valid(const SocialDaemonConfig& c)
{
    if (!c.tls.localNode || !c.tls.localBoot || c.tls.localBoot > kMaxBoot || c.tls.expectedPeerNode ||
        !c.tls.timeoutMs || c.tls.timeoutMs > 60000 || !c.backendOpener || !c.authorityUsable ||
        c.peers.empty() || c.peers.size() > NodeMaxAllowedPeers ||
        !c.maxWorkers || c.maxWorkers > 16 || !c.maxQueued || c.maxQueued > 256 ||
        !c.maxRequests || c.maxRequests > 4096)
        return false;
    std::vector<uint64_t> ids;
    for (const auto& peer : c.peers) {
        if (!peer.node || peer.node == c.tls.localNode ||
            peer.role != ControlRole::Map) return false;
        ids.push_back(peer.node);
    }
    std::sort(ids.begin(), ids.end());
    return std::adjacent_find(ids.begin(), ids.end()) == ids.end();
}
} // namespace

struct SocialDaemon::Impl {
    explicit Impl(SocialDaemonConfig value) : config(std::move(value)) {}
    SocialDaemonConfig config;
    std::atomic<bool> stop{false};
    mutable std::mutex mutex;
    std::condition_variable queuedCv, startupCv;
    std::deque<std::unique_ptr<NodeChannel>> queue;
    std::vector<std::thread> workers;
    std::thread listener;
    SocialDaemonStats stats;
    uint16_t boundPort = 0;
    bool startupDone = false, listening = false;

    void RequestStop()
    {
        {
            // R-53 (same as R-35): publish stop under the queue mutex. Without it a worker that has just
            // found (stop == false, queue empty) but not yet blocked misses this notify and Stop() joins forever.
            std::lock_guard<std::mutex> lock(mutex);
            stop.store(true);
        }
        queuedCv.notify_all();
    }
    void Listener()
    {
        bool announced = false;
        try {
            std::vector<uint64_t> ids;
            for (const auto& peer : config.peers) ids.push_back(peer.node);
            NodeListener acceptor(config.tls, std::move(ids));
            const bool ready = acceptor.Listen(config.numericAddress, config.port);
            {
                std::lock_guard<std::mutex> lock(mutex);
                boundPort = ready ? acceptor.BoundPort() : 0;
                listening = ready;
                startupDone = true;
                announced = true;
                startupCv.notify_one();
            }
            if (!ready) { RequestStop(); return; }
            while (!stop.load()) {
                if (!config.authorityUsable()) { RequestStop(); break; }
                auto channel = acceptor.Accept(); // TLS itself is bounded; no DB work on this thread
                if (!channel) continue; // malformed TLS/timeout affects only that connection
                bool reject = false;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    ++stats.accepted;
                    if (stop.load() || queue.size() >= config.maxQueued) {
                        ++stats.rejectedQueue;
                        reject = true;
                    } else {
                        queue.push_back(std::move(channel));
                        stats.queued = static_cast<uint32_t>(queue.size());
                        stats.peakQueued = std::max(stats.peakQueued, stats.queued);
                    }
                }
                if (reject) channel->Close(); // still owned by listener, no outstanding operations
                else queuedCv.notify_one(); // quiescent channel ownership transfers to exactly one worker
            }
            acceptor.Close();
        } catch (...) {
            if (!announced) {
                std::lock_guard<std::mutex> lock(mutex);
                startupDone = true;
                startupCv.notify_one();
            }
            RequestStop();
        }
    }

    void Refused(bool identity)
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (identity) ++stats.identityRefusals;
        else ++stats.protocolRefusals;
    }

    void Serve(NodeChannel& channel, std::unique_ptr<ISocialBackend>& backend)
    {
        const uint64_t node = channel.PeerNode(); // derived from verified certificate, never frame selection
        const auto peer = std::find_if(config.peers.begin(), config.peers.end(),
            [node](const TrustedSocialPeer& value) { return value.node == node; });
        if (peer == config.peers.end()) { Refused(true); channel.Close(); return; }
        Frame first;
        if (!channel.ReceiveFrame(first)) {
            Refused(channel.Error() == ChannelError::PeerIdentity);
            channel.Close();
            return;
        }
        if (stop.load() || !config.authorityUsable()) { channel.Close(); return; }
        if (!(first.requestHi | first.requestLo) || first.sourceNode != node || !first.sourceBoot || first.sourceBoot > kMaxBoot ||
            channel.PeerBoot() != first.sourceBoot) {
            Refused(true); channel.Close(); return;
        }
        ControlMessage hello;
        if (first.type != static_cast<uint16_t>(ControlType::NodeHello) ||
            !DecodeControl(first.type, first.payload, hello) || !std::holds_alternative<NodeHello>(hello)) {
            Refused(false); channel.Close(); return;
        }
        SocialConnectionConfig connection;
        connection.session = {config.tls.localNode, config.tls.localBoot,
            {node, first.sourceBoot, peer->role}, peer->acl};
        connection.maxRequests = config.maxRequests;
        connection.authorityUsable = config.authorityUsable;
        if (std::get<NodeHello>(hello).role != peer->role) {
            // Return the normal session's final Unauthorized reply without
            // opening a backend for a role-forging Hello.
            SocialSession reject(connection.session, nullptr);
            const auto reply = reject.Dispatch(first);
            if (reply) channel.SendFrame(*reply);
            Refused(true); channel.Close(); return;
        }
        if (!backend) {
            std::string ignored;
            try { backend = config.backendOpener(ignored); }
            catch (...) { backend.reset(); }
            if (!backend) {
                std::lock_guard<std::mutex> lock(mutex);
                ++stats.backendFailures;
                channel.Close();
                return;
            }
        }
        if (stop.load() || !config.authorityUsable()) { channel.Close(); return; }
        // Root-owned adapter dispatches the prefetched Hello exactly once and
        // checks stop before each receive/dispatch; it always closes on exit.
        const auto result = RunSocialConnection(channel, connection, backend.get(), std::move(first), &stop);
        if (result.finish == SocialConnectionFinish::PeerIdentity ||
            result.finish == SocialConnectionFinish::AuthorityLost)
            Refused(true);
        else if (result.finish == SocialConnectionFinish::ProtocolError)
            Refused(false);
    }

    void Worker()
    {
        // One DB connection/backend per worker; it is created and destroyed on
        // this thread and never concurrently used by another connection.
        std::unique_ptr<ISocialBackend> backend;
        for (;;) {
            std::unique_ptr<NodeChannel> channel;
            {
                std::unique_lock<std::mutex> lock(mutex);
                while (!stop.load() && queue.empty()) {
                    if (config.testBeforeIdleWait) config.testBeforeIdleWait();
                    queuedCv.wait(lock);
                }
                if (stop.load()) return;
                channel = std::move(queue.front()); queue.pop_front();
                stats.queued = static_cast<uint32_t>(queue.size());
                ++stats.started; ++stats.active;
                stats.peakActive = std::max(stats.peakActive, stats.active);
            }
            try { Serve(*channel, backend); }
            catch (...) { channel->Close(); Refused(false); }
            channel.reset(); // destroys only this worker's owned channel
            {
                std::lock_guard<std::mutex> lock(mutex);
                --stats.active; ++stats.finished;
            }
        }
    }
};

SocialDaemon::SocialDaemon(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
SocialDaemon::~SocialDaemon() { Stop(); }

std::unique_ptr<SocialDaemon> SocialDaemon::Start(SocialDaemonConfig config, std::string& error)
{
    try {
        if (!Valid(config) || !config.authorityUsable()) {
            error = "invalid or unhealthy Social daemon configuration"; return nullptr;
        }
    } catch (...) { error = "Social registration health unavailable"; return nullptr; }
    auto daemon = std::unique_ptr<SocialDaemon>(new SocialDaemon(std::make_unique<Impl>(std::move(config))));
    try {
        auto& p = *daemon->impl_;
        for (uint32_t i = 0; i < p.config.maxWorkers; ++i)
            p.workers.emplace_back([&p] { p.Worker(); });
        p.listener = std::thread([&p] { p.Listener(); });
        std::unique_lock<std::mutex> lock(p.mutex);
        p.startupCv.wait(lock, [&] { return p.startupDone; });
        if (!p.listening) { error = "Social listener could not start"; return nullptr; }
        error.clear();
        return daemon;
    } catch (...) {
        error = "Social daemon could not start its workers";
        return nullptr;
    }
}

uint16_t SocialDaemon::BoundPort() const
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->boundPort;
}
SocialDaemonStats SocialDaemon::Stats() const
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->stats;
}
bool SocialDaemon::IsStopping() const { return impl_->stop.load(); }
void SocialDaemon::RequestStop() { impl_->RequestStop(); }
void SocialDaemon::Stop()
{
    if (!impl_) return;
    impl_->RequestStop();
    if (impl_->listener.joinable()) impl_->listener.join();
    for (auto& worker : impl_->workers) if (worker.joinable()) worker.join();
    // No operation remains on queued channels; ownership transfers from the
    // stopped queue to this thread solely to close them without provider calls.
    std::deque<std::unique_ptr<NodeChannel>> abandoned;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        abandoned.swap(impl_->queue);
        impl_->stats.queued = 0;
    }
    for (auto& channel : abandoned) channel->Close();
}

} // namespace mmo::services
