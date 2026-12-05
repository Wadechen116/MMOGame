#ifndef ASIO_STANDALONE
#define ASIO_STANDALONE
#endif
#include <asio.hpp>
#include "AsioNetworkManager.h"
#include "../Platform/Platform.h"

#include <array>
#include <cstdio>
#include <condition_variable>
#include <deque>
#include <limits>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace mmo::net::detail {
using Tcp = asio::ip::tcp;

struct SessionState;
struct SessionData
{
    std::weak_ptr<TransportCore> owner;
    std::atomic<bool> authenticated{false};
    std::atomic<bool> peerReadEnded{false};
    std::atomic<bool> wakeScheduled{false};
    std::mutex sendMutex;
    std::deque<std::shared_ptr<std::vector<char>>> outgoing;
    size_t allocatedSendBytes = 0; // pending buffers plus the buffer held by async_write
    size_t maxSendBytes = 0;
    // Guarded by the owner's event mutex; includes events not yet consumed by Update.
    size_t pendingEvents = 0;
    size_t pendingEventBytes = 0;
    // Owner/game-thread fields; never accessed by IO handlers.
    bool connectNotified = false;
    bool disconnectNotified = false;
};

struct SessionState
{
    SessionState(Tcp::socket incoming, std::shared_ptr<AsioNetworkSession> publicSession)
        : socket(std::move(incoming)), session(std::move(publicSession)) {}
    Tcp::socket socket; // only IO thread accesses or destroys the native socket
    std::shared_ptr<AsioNetworkSession> session;
    std::array<char, 4096> readBuffer{};
    std::vector<char> partial;
    uint64_t acceptedAt = 0;
    uint64_t partialStartedAt = 0;
    bool hasPartialFrame = false;
    bool closed = false;
    bool writing = false;
};

struct Event
{
    std::shared_ptr<AsioNetworkSession> session; // no socket/io_context ownership escapes to the game thread
    PacketType type{};
    std::vector<char> payload;
    size_t Charge() const { return sizeof(PacketHeader) + payload.size(); }
};

struct TransportCore : std::enable_shared_from_this<TransportCore>
{
    explicit TransportCore(AsioNetworkManager::Config limits)
        : config(limits), work(asio::make_work_guard(io)), acceptor(io), timer(io) {}

    const AsioNetworkManager::Config config;
    asio::io_context io;
    asio::executor_work_guard<asio::io_context::executor_type> work;
    Tcp::acceptor acceptor;
    asio::steady_timer timer;
    std::atomic<bool> running{false};
    std::mutex postMutex; // prevents posting work after shutdown reset the work guard
    uint16_t boundPort = 0;
    uint64_t nextSessionId = 1;
    bool stopping = false; // IO thread only
    std::unordered_map<uint32_t, std::shared_ptr<SessionState>> states; // IO thread only
    mutable std::mutex sessionsMutex;
    std::unordered_map<uint32_t, std::shared_ptr<AsioNetworkSession>> sessions;
    mutable std::mutex eventsMutex;
    std::deque<Event> events;
    size_t eventBytes = 0;
    uint64_t eventEpoch = 0; // guarded by eventsMutex; includes lifecycle changes without allocating events
    std::condition_variable activity;

    void SignalActivity()
    {
        std::lock_guard<std::mutex> lock(eventsMutex);
        ++eventEpoch;
        activity.notify_one();
    }

    bool Open(uint16_t port)
    {
        if (!config.maxConnections || !config.maxPendingEvents || !config.maxPendingEventBytes ||
            !config.maxSessionEvents || !config.maxSessionEventBytes || !config.maxQueuedSendBytes ||
            !config.timerIntervalMs || !config.loginTimeoutMs || !config.idleTimeoutMs || !config.partialFrameTimeoutMs)
            return false;
        asio::error_code error;
        acceptor.open(Tcp::v4(), error);
        if (error) return false;
#ifdef _WIN32
        const int exclusive = 1;
        if (setsockopt(acceptor.native_handle(), SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
            reinterpret_cast<const char*>(&exclusive), static_cast<int>(sizeof(exclusive))) == SOCKET_ERROR)
            return false;
#else
        acceptor.set_option(asio::socket_base::reuse_address(true), error);
        if (error) return false;
#endif
        acceptor.bind(Tcp::endpoint(Tcp::v4(), port), error);
        if (error) return false;
        acceptor.listen(asio::socket_base::max_listen_connections, error);
        if (error) return false;
        const auto endpoint = acceptor.local_endpoint(error);
        if (error) return false;
        boundPort = endpoint.port();
        return true;
    }

    std::vector<std::shared_ptr<AsioNetworkSession>> SnapshotSessions() const
    {
        std::vector<std::shared_ptr<AsioNetworkSession>> result;
        std::lock_guard<std::mutex> lock(sessionsMutex);
        result.reserve(sessions.size());
        for (const auto& entry : sessions) result.push_back(entry.second);
        return result;
    }

    void Accept()
    {
        if (!running) return;
        auto self = shared_from_this();
        acceptor.async_accept([self](const asio::error_code& error, Tcp::socket socket) {
            if (!self->running) return;
            if (!error)
            {
                if (NetworkPolicy::CanAcceptSession(self->states.size(), self->config.maxConnections) &&
                    self->nextSessionId <= (std::numeric_limits<uint32_t>::max)())
                {
                    asio::error_code optionError;
                    socket.set_option(Tcp::no_delay(true), optionError);
                    if (optionError)
                    {
                        self->Accept();
                        return;
                    }
                    auto data = std::make_shared<SessionData>();
                    data->owner = self;
                    data->maxSendBytes = self->config.maxQueuedSendBytes;
                    auto session = std::shared_ptr<AsioNetworkSession>(new AsioNetworkSession(
                        static_cast<uint32_t>(self->nextSessionId++), data));
                    auto state = std::make_shared<SessionState>(std::move(socket), session);
                    state->acceptedAt = mmo::platform::NowMs();
                    session->lastHeartbeat = state->acceptedAt;
                    self->states.emplace(session->sessionId, state);
                    {
                        std::lock_guard<std::mutex> lock(self->sessionsMutex);
                        self->sessions.emplace(session->sessionId, session);
                    }
                    self->SignalActivity();
                    self->Read(state);
                }
                // Rejected sockets are destroyed here on the IO thread.
            }
            if (self->running) self->Accept();
        });
    }

    bool EnqueuePacket(const std::shared_ptr<AsioNetworkSession>& session, PacketType type,
        const char* payload, size_t size)
    {
        Event event{session, type, std::vector<char>(payload, payload + size)};
        const size_t bytes = event.Charge();
        std::lock_guard<std::mutex> lock(eventsMutex);
        auto& data = *session->data_;
        if (events.size() >= config.maxPendingEvents || data.pendingEvents >= config.maxSessionEvents ||
            bytes > config.maxPendingEventBytes - eventBytes ||
            bytes > config.maxSessionEventBytes - data.pendingEventBytes)
            return false;
        events.push_back(std::move(event));
        eventBytes += bytes;
        ++data.pendingEvents;
        data.pendingEventBytes += bytes;
        ++eventEpoch;
        activity.notify_one();
        return true;
    }

    void Read(const std::shared_ptr<SessionState>& state)
    {
        if (state->closed || !running || !state->session->IsLive()) { Close(state); return; }
        const auto weak = weak_from_this();
        state->socket.async_read_some(asio::buffer(state->readBuffer),
            [weak, state](const asio::error_code& error, size_t count) {
                const auto self = weak.lock();
                if (!self) return;
                if (state->closed || !self->running || !state->session->IsLive()) { self->Close(state); return; }
                if (count)
                {
                    state->partial.insert(state->partial.end(), state->readBuffer.data(), state->readBuffer.data() + count);
                    size_t consumed = 0;
                    while (consumed < state->partial.size())
                    {
                        PacketHeader header{};
                        const auto status = PacketValidation::InspectClientPacket(state->partial.data() + consumed,
                            state->partial.size() - consumed, header);
                        if (status == PacketValidation::FrameStatus::Invalid) { self->Close(state); return; }
                        if (status == PacketValidation::FrameStatus::Incomplete) break;
                        if (!self->EnqueuePacket(state->session, header.type,
                            state->partial.data() + consumed + sizeof(header), header.size))
                        {
                            self->Close(state); // bounded packet queue, no control event slot needed
                            return;
                        }
                        state->session->lastHeartbeat = mmo::platform::NowMs();
                        consumed += sizeof(header) + header.size;
                    }
                    state->partial.erase(state->partial.begin(), state->partial.begin() + static_cast<std::ptrdiff_t>(consumed));
                    if (state->partial.empty()) state->hasPartialFrame = false;
                    else if (!state->hasPartialFrame || consumed)
                    {
                        state->hasPartialFrame = true;
                        state->partialStartedAt = mmo::platform::NowMs();
                    }
                }
                if (error)
                {
                    if (error == asio::error::eof && state->partial.empty())
                    {
                        state->session->data_->peerReadEnded = true; // Update dispatches preceding packets before FIN
                        self->SignalActivity();
                    }
                    else self->Close(state);
                    return;
                }
                self->Read(state);
            });
    }

    void Write(const std::shared_ptr<SessionState>& state)
    {
        if (state->closed || !state->session->IsLive()) { Close(state); return; }
        if (state->writing) return;
        struct Batch
        {
            std::vector<std::shared_ptr<std::vector<char>>> buffers;
            std::vector<asio::const_buffer> views;
            size_t bytes = 0;
        };
        auto batch = std::make_shared<Batch>();
        batch->buffers.reserve(64);
        batch->views.reserve(64);
        auto data = state->session->data_;
        {
            std::lock_guard<std::mutex> lock(data->sendMutex);
            if (data->outgoing.empty()) return;
            // Gather currently available complete frames without waiting or
            // copying payloads. A single larger frame remains indivisible.
            while (!data->outgoing.empty() && batch->buffers.size() < 64)
            {
                const auto& next = data->outgoing.front();
                if (!batch->buffers.empty() && next->size() > 64 * 1024 - batch->bytes) break;
                batch->bytes += next->size();
                batch->buffers.push_back(std::move(data->outgoing.front()));
                data->outgoing.pop_front();
                batch->views.push_back(asio::buffer(*batch->buffers.back()));
                if (batch->bytes >= 64 * 1024) break;
            }
            state->writing = true;
        }
        const auto weak = weak_from_this();
        asio::async_write(state->socket, batch->views,
            [weak, state, data, batch](const asio::error_code& error, size_t) {
                {
                    std::lock_guard<std::mutex> lock(data->sendMutex);
                    data->allocatedSendBytes -= batch->bytes;
                }
                state->writing = false;
                if (const auto self = weak.lock())
                {
                    if (error || !self->running) self->Close(state);
                    else self->Write(state);
                }
            });
    }

    void Wake(uint32_t id, const std::shared_ptr<SessionData>& data)
    {
        if (data->wakeScheduled.exchange(true)) return;
        std::lock_guard<std::mutex> lock(postMutex);
        if (!running) { data->wakeScheduled = false; return; }
        auto self = shared_from_this();
        asio::post(io, [self, id, data] {
            data->wakeScheduled = false;
            const auto it = self->states.find(id);
            if (it == self->states.end()) return;
            if (!it->second->session->IsLive()) self->Close(it->second);
            else self->Write(it->second);
        });
    }

    void Close(const std::shared_ptr<SessionState>& state)
    {
        if (state->closed) return;
        state->closed = true;
        state->session->isConnected = false;
        state->session->closeRequested = true;
        SignalActivity();
        asio::error_code ignored;
        state->socket.cancel(ignored);
        state->socket.shutdown(Tcp::socket::shutdown_both, ignored);
        state->socket.close(ignored);
        auto data = state->session->data_;
        std::lock_guard<std::mutex> lock(data->sendMutex);
        for (const auto& buffer : data->outgoing) data->allocatedSendBytes -= buffer->size();
        data->outgoing.clear(); // in-flight write allocation is released by its cancellation completion
    }

    void Retire(uint32_t id)
    {
        std::lock_guard<std::mutex> lock(postMutex);
        if (!running) return;
        auto self = shared_from_this();
        asio::post(io, [self, id] {
            const auto it = self->states.find(id);
            if (it != self->states.end())
            {
                self->Close(it->second);
                self->states.erase(it);
            }
            std::lock_guard<std::mutex> sessionLock(self->sessionsMutex);
            self->sessions.erase(id);
        });
    }

    void Tick()
    {
        if (!running) return;
        timer.expires_after(std::chrono::milliseconds(config.timerIntervalMs));
        auto self = shared_from_this();
        timer.async_wait([self](const asio::error_code& error) {
            if (error || !self->running) return;
            const uint64_t now = mmo::platform::NowMs();
            for (const auto& entry : self->states)
            {
                const auto& state = entry.second;
                if (state->closed) continue;
                const auto& session = state->session;
                const bool expired =
                    (!session->data_->authenticated && NetworkPolicy::DeadlineElapsed(now, state->acceptedAt, self->config.loginTimeoutMs)) ||
                    NetworkPolicy::DeadlineElapsed(now, session->lastHeartbeat.load(), self->config.idleTimeoutMs) ||
                    (state->hasPartialFrame && NetworkPolicy::DeadlineElapsed(now, state->partialStartedAt, self->config.partialFrameTimeoutMs));
                if (!session->IsLive() || expired) self->Close(state);
            }
            self->Tick();
        });
    }

    size_t EventCount() const
    {
        std::lock_guard<std::mutex> lock(eventsMutex);
        return events.size();
    }

    size_t SessionEventCount(const std::shared_ptr<AsioNetworkSession>& session) const
    {
        std::lock_guard<std::mutex> lock(eventsMutex);
        return session->data_->pendingEvents;
    }

    bool PopEvent(Event& result)
    {
        std::lock_guard<std::mutex> lock(eventsMutex);
        if (events.empty()) return false;
        result = std::move(events.front());
        events.pop_front();
        const size_t bytes = result.Charge();
        eventBytes -= bytes;
        --result.session->data_->pendingEvents;
        result.session->data_->pendingEventBytes -= bytes;
        return true;
    }

    void StopOnIO()
    {
        if (stopping) return;
        stopping = true;
        running = false;
        SignalActivity();
        asio::error_code ignored;
        acceptor.cancel(ignored);
        acceptor.close(ignored);
        timer.cancel();
        for (const auto& entry : states) Close(entry.second);
        states.clear();
        {
            std::lock_guard<std::mutex> lock(sessionsMutex);
            sessions.clear();
        }
        work.reset(); // run() drains cancelled reads/writes/accept/timer before returning
    }

    void RequestStop()
    {
        std::lock_guard<std::mutex> lock(postMutex);
        if (!running.exchange(false)) return;
        for (const auto& session : SnapshotSessions())
        {
            session->isConnected = false;
            session->closeRequested = true;
        }
        auto self = shared_from_this();
        asio::post(io, [self] { self->StopOnIO(); });
    }
};
} // namespace mmo::net::detail

AsioNetworkSession::AsioNetworkSession(uint32_t id, std::shared_ptr<mmo::net::detail::SessionData> data)
    : sessionId(id), data_(std::move(data)) {}
AsioNetworkSession::~AsioNetworkSession() = default; // contains no socket or owning IO-context reference

bool AsioNetworkSession::IsLive() const { return isConnected.load() && !closeRequested.load(); }
void AsioNetworkSession::MarkAuthenticated() { if (IsLive()) data_->authenticated = true; }

void AsioNetworkSession::QueueSend(const void* data, size_t size)
{
    if (!size || !IsLive()) return;
    {
        std::lock_guard<std::mutex> lock(data_->sendMutex);
        if (!IsLive()) return;
        if (!data || !NetworkPolicy::TryReserveBytes(data_->allocatedSendBytes, size, data_->maxSendBytes))
        {
            isConnected = false;
            closeRequested = true;
        }
        else
        {
            const auto* bytes = static_cast<const char*>(data);
            data_->outgoing.push_back(std::make_shared<std::vector<char>>(bytes, bytes + size));
        }
    }
    if (const auto owner = data_->owner.lock()) owner->Wake(sessionId, data_);
}

void AsioNetworkSession::Disconnect()
{
    isConnected = false;
    closeRequested = true;
    if (const auto owner = data_->owner.lock()) owner->Wake(sessionId, data_);
}

size_t AsioNetworkSession::QueuedSendBytes() const
{
    std::lock_guard<std::mutex> lock(data_->sendMutex);
    return data_->allocatedSendBytes;
}

struct AsioNetworkManager::Impl
{
    explicit Impl(Config limits) : config(limits) {}
    Config config;
    std::shared_ptr<mmo::net::detail::TransportCore> core;
    std::thread thread;
    uint64_t observedEventEpoch = 0;
};

AsioNetworkManager& AsioNetworkManager::GetInstance()
{
    static AsioNetworkManager instance;
    return instance;
}
AsioNetworkManager::AsioNetworkManager() : AsioNetworkManager(Config{}) {}
AsioNetworkManager::AsioNetworkManager(Config config) : impl_(std::make_unique<Impl>(config)) {}
AsioNetworkManager::~AsioNetworkManager() { Shutdown(); }

bool AsioNetworkManager::Initialize(uint16_t port)
{
    if (impl_->core || impl_->thread.joinable()) return false;
    auto core = std::make_shared<mmo::net::detail::TransportCore>(impl_->config);
    if (!core->Open(port)) return false;
    core->running = true;
    core->Accept();
    core->Tick();
    try
    {
        impl_->thread = std::thread([core] {
            for (;;)
            {
                try { core->io.run(); break; }
                catch (const std::exception& error)
                {
                    std::printf("[NETWORK] IO handler failed: %s\n", error.what());
                    core->StopOnIO();
                }
            }
        });
    }
    catch (const std::system_error&)
    {
        core->RequestStop();
        core->io.run();
        return false;
    }
    impl_->core = std::move(core);
    return true;
}

void AsioNetworkManager::Shutdown()
{
    if (!impl_->core) return;
    auto core = impl_->core;
    core->RequestStop();
    if (impl_->thread.joinable()) impl_->thread.join();
    // All socket handlers have completed. External sessions contain only weak
    // references to this context and can safely outlive the manager.
    impl_->core.reset();
}

void AsioNetworkManager::Update()
{
    auto core = impl_->core;
    if (!core) return;
    {
        std::lock_guard<std::mutex> lock(core->eventsMutex);
        impl_->observedEventEpoch = core->eventEpoch;
    }
    auto notifyConnect = [&](const std::shared_ptr<AsioNetworkSession>& session) {
        if (session->IsLive() && !session->data_->connectNotified)
        {
            session->data_->connectNotified = true;
            if (onConnect) onConnect(session);
        }
    };
    auto finish = [&](const std::shared_ptr<AsioNetworkSession>& session) {
        if (session->data_->peerReadEnded && core->SessionEventCount(session) == 0) session->Disconnect();
        if (!session->IsLive() && !session->data_->disconnectNotified)
        {
            session->Disconnect();
            session->data_->disconnectNotified = true;
            if (onDisconnect) onDisconnect(session);
            core->Retire(session->sessionId);
        }
    };
    const auto sessions = core->SnapshotSessions();
    for (const auto& session : sessions) notifyConnect(session);
    const size_t budget = core->EventCount(); // a busy peer cannot make a single game tick run forever
    for (size_t index = 0; index < budget; ++index)
    {
        mmo::net::detail::Event event;
        if (!core->PopEvent(event)) break;
        notifyConnect(event.session); // also handles a peer accepted after the initial snapshot
        if (event.session->IsLive() && onReceive)
            onReceive(event.session, event.type, event.payload.data(), event.payload.size());
        finish(event.session);
    }
    for (const auto& session : sessions) finish(session);
}

void AsioNetworkManager::WaitForEvents(uint32_t timeoutMs)
{
    auto core = impl_->core;
    if (!core || !timeoutMs) return;
    std::unique_lock<std::mutex> lock(core->eventsMutex);
    core->activity.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&] {
        return !core->running || core->eventEpoch != impl_->observedEventEpoch;
    });
}

void AsioNetworkManager::Broadcast(const void* data, size_t size, uint32_t excludeId)
{
    if (!impl_->core) return;
    for (const auto& session : impl_->core->SnapshotSessions())
        if (session->sessionId != excludeId) session->QueueSend(data, size);
}

void AsioNetworkManager::SendTo(uint32_t id, const void* data, size_t size)
{
    if (const auto session = GetSession(id)) session->QueueSend(data, size);
}

std::shared_ptr<AsioNetworkSession> AsioNetworkManager::GetSession(uint32_t id)
{
    if (!impl_->core) return {};
    std::lock_guard<std::mutex> lock(impl_->core->sessionsMutex);
    const auto it = impl_->core->sessions.find(id);
    return it == impl_->core->sessions.end() ? nullptr : it->second;
}

uint16_t AsioNetworkManager::BoundPort() const { return impl_->core ? impl_->core->boundPort : 0; }

AsioNetworkManager::Metrics AsioNetworkManager::GetMetrics() const
{
    Metrics metrics;
    if (!impl_->core) return metrics;
    {
        std::lock_guard<std::mutex> lock(impl_->core->sessionsMutex);
        metrics.sessions = impl_->core->sessions.size();
    }
    {
        std::lock_guard<std::mutex> lock(impl_->core->eventsMutex);
        metrics.pendingEvents = impl_->core->events.size();
        metrics.pendingEventBytes = impl_->core->eventBytes;
    }
    return metrics;
}
