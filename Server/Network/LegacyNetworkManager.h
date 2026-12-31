#pragma once

// Winsock regression adapter. Select through NetworkManager.h in game code.

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <Protocol.h>
#include <PacketValidation.h>
#include "DevFeatureIngress.h"
#include <Constants.h>
#include "IngressSecurity.h"
#include <string>
#include <thread>
#include <system_error>
#include <exception>
#include <cstdio>
#include <limits>
#include <algorithm>
#include <vector>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <queue>
#include <memory>
#include <atomic>

class NetworkSession
{
public:
    SOCKET socket;
    sockaddr_in address;
    std::vector<char> recvBuffer;
    std::queue<std::vector<char>> sendQueue;
    mutable std::mutex sendMutex;
    size_t sendOffset;
    size_t queuedSendBytes;
    std::atomic<bool> closeRequested;
    bool connectNotified;
    bool disconnectNotified;
    bool authenticated;
    bool hasPartialFrame;
    uint64_t acceptedAt;
    uint64_t partialStartedAt;
    bool isConnected;
    uint32_t sessionId;
    uint64_t lastHeartbeat;

    NetworkSession()
        : socket(INVALID_SOCKET)
        , sendOffset(0)
        , queuedSendBytes(0)
        , closeRequested(false)
        , connectNotified(false)
        , disconnectNotified(false)
        , authenticated(false)
        , hasPartialFrame(false)
        , acceptedAt(0)
        , partialStartedAt(0)
        , isConnected(false)
        , sessionId(0)
        , lastHeartbeat(0)
    {
        ZeroMemory(&address, sizeof(address));
    }

    ~NetworkSession()
    {
        Disconnect();
    }

    void Disconnect()
    {
        std::lock_guard<std::mutex> lock(sendMutex);
        if (socket != INVALID_SOCKET)
        {
            closesocket(socket);
            socket = INVALID_SOCKET;
        }
        isConnected = false;
        while (!sendQueue.empty()) sendQueue.pop();
        sendOffset = queuedSendBytes = 0;
    }

    // Called by the game thread only, after successful account authentication.
    void MarkAuthenticated() { authenticated = true; }

    bool IsLive() const { return isConnected && !closeRequested.load(); }
    // The game thread uses this to drain refusal replies before disconnecting.
    // Queued capacity includes partially sent buffers until the adapter frees them.
    size_t QueuedSendBytes() const
    {
        std::lock_guard<std::mutex> lock(sendMutex);
        return queuedSendBytes;
    }
    mmo::net::IngressSecurity GetIngressSecurity() const { return mmo::net::IngressSecurity::Plaintext; }

    void QueueSend(const void* data, size_t size)
    {
        QueueSendImpl(data, size, nullptr);
    }

    // Accepted nonempty buffers transfer their allocation and become empty.
    // Empty, closed, over-budget and allocation-failed submissions leave the
    // caller unchanged. Capacity/allocation failures request connection close.
    void QueueSend(std::vector<char>&& data)
    {
        QueueSendImpl(data.data(), data.size(), &data);
    }

private:
    void QueueSendImpl(const void* data, size_t size, std::vector<char>* owned)
    {
        std::lock_guard<std::mutex> lock(sendMutex);
        if (!isConnected || closeRequested || size == 0) return;
        size_t charged = owned ? owned->capacity() : size;
        if (!data || !NetworkPolicy::TryReserveBytes(queuedSendBytes, charged, NetworkPolicy::MaxQueuedSendBytes))
        {
            // Never call game callbacks while holding sendMutex. Update closes
            // slow readers and invokes disconnect cleanup on the game thread.
            closeRequested = true;
            return;
        }
        try
        {
            std::vector<char> copy;
            if (!owned)
            {
                const auto* bytes = static_cast<const char*>(data);
                copy.assign(bytes, bytes + size);
            }
            const size_t actual = owned ? owned->capacity() : copy.capacity();
            if (actual > charged && !NetworkPolicy::TryReserveBytes(
                    queuedSendBytes, actual - charged, NetworkPolicy::MaxQueuedSendBytes))
            {
                queuedSendBytes -= charged;
                closeRequested = true;
                return;
            }
            charged = actual;
            // Queue allocation can fail; do it before taking caller storage.
            sendQueue.emplace();
            sendQueue.back().swap(owned ? *owned : copy);
        }
        catch (const std::exception&)
        {
            queuedSendBytes -= charged;
            closeRequested = true;
        }
    }
};

class NetworkManager
{
public:
    static NetworkManager& GetInstance()
    {
        static NetworkManager instance;
        return instance;
    }

    // Initialize/Shutdown belong to the owning game thread. acceptThread only
    // publishes new sessions; it never manages Winsock lifetime or game state.
    // bindAddress: empty = INADDR_ANY (unchanged default); otherwise numeric IPv4 only, checked before the socket is created.
    bool Initialize(uint16_t port, const std::string& bindAddress = std::string())
    {
        if (winsockInitialized || listenSocket != INVALID_SOCKET || acceptThread.joinable())
            return false;  // A duplicate initialization must not tear down the live server.

        WSADATA wsaData;
        if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0)
            return false;
        winsockInitialized = true;
        const auto fail = [this]() { Shutdown(); return false; };
        IN_ADDR bindIn{};
        bindIn.s_addr = INADDR_ANY;
        if (!bindAddress.empty() && InetPtonA(AF_INET, bindAddress.c_str(), &bindIn) != 1)
            return fail();

        listenSocket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listenSocket == INVALID_SOCKET)
            return fail();

        // Windows SO_REUSEADDR can let a second server steal an occupied port.
        // Exclusive ownership makes bind failure and retry deterministic.
        int opt = 1;
        if (setsockopt(listenSocket, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
            reinterpret_cast<const char*>(&opt), sizeof(opt)) == SOCKET_ERROR)
            return fail();

        sockaddr_in addr;
        ZeroMemory(&addr, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_addr = bindIn;
        addr.sin_port = htons(port);

        if (bind(listenSocket, (sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR)
            return fail();

        if (listen(listenSocket, SOMAXCONN) == SOCKET_ERROR)
            return fail();

        u_long mode = 1;
        if (ioctlsocket(listenSocket, FIONBIO, &mode) == SOCKET_ERROR)
            return fail();

        isRunning = true;
        try
        {
            acceptThread = std::thread(&NetworkManager::AcceptThreadFunc, this);
        }
        catch (const std::system_error& error)
        {
            printf("[NETWORK] Cannot start accept thread: %s\n", error.what());
            return fail();
        }
        printf("[NETWORK] Server listening on port %u (non-blocking)\n", port);
        return true;
    }

    // Idempotent, callback-free teardown: the game server must save/drain its
    // state before this call. Static destruction must never invoke callbacks
    // bound to GameServer or other singletons whose lifetimes may have ended.
    void Shutdown()
    {
        isRunning = false;
        if (acceptThread.joinable())
            acceptThread.join();

        std::lock_guard<std::recursive_mutex> lock(sessionsMutex);
        for (auto& pair : sessions)
        {
            pair.second->Disconnect();
        }
        sessions.clear();

        if (listenSocket != INVALID_SOCKET)
        {
            closesocket(listenSocket);
            listenSocket = INVALID_SOCKET;
        }
        if (winsockInitialized)
        {
            WSACleanup();
            winsockInitialized = false;
        }
    }

    void Update()
    {
        std::lock_guard<std::recursive_mutex> lock(sessionsMutex);
        auto it = sessions.begin();
        while (it != sessions.end())
        {
            auto session = it->second;
            if (!session->isConnected)
            {
                NotifyDisconnect(session);
                it = sessions.erase(it);
                continue;
            }

            if (!session->connectNotified)
            {
                session->connectNotified = true;
                if (onConnect) onConnect(session);
            }
            const uint64_t now = GetTickCount64();
            if (session->closeRequested || NetworkPolicy::ConnectionExpired(now,
                session->acceptedAt, session->lastHeartbeat, session->authenticated,
                session->hasPartialFrame, session->partialStartedAt))
            {
                NotifyDisconnect(session);
                it = sessions.erase(it);
                continue;
            }

            if (onReceive) ProcessReceive(session);

            if (session->closeRequested)
                NotifyDisconnect(session);
            else if (session->isConnected && !ProcessSend(session))
                NotifyDisconnect(session);
            ++it;
        }
    }

    // Compatibility adapter: wait on a bounded Winsock read set, with a short
    // polling fallback for peers outside FD_SETSIZE and newly accepted peers.
    // The Asio adapter provides a full event-driven wakeup for all sessions.
    void WaitForEvents(uint32_t timeoutMs)
    {
        if (timeoutMs == 0 || !isRunning) return;
        fd_set readable;
        FD_ZERO(&readable);
        {
            std::lock_guard<std::recursive_mutex> lock(sessionsMutex);
            if (listenSocket != INVALID_SOCKET) FD_SET(listenSocket, &readable);
            for (const auto& pair : sessions)
            {
                const auto& session = pair.second;
                if (!session->connectNotified || !session->IsLive()) return;
                if (readable.fd_count < FD_SETSIZE && session->socket != INVALID_SOCKET)
                    FD_SET(session->socket, &readable);
            }
        }
        if (readable.fd_count == 0) return;
        timeval timeout{};
        timeout.tv_usec = static_cast<long>((std::min)(timeoutMs, uint32_t{2}) * 1000);
        select(0, &readable, nullptr, nullptr, &timeout);
    }

    void Broadcast(const void* data, size_t size, uint32_t excludeId = 0)
    {
        std::lock_guard<std::recursive_mutex> lock(sessionsMutex);
        for (auto& pair : sessions)
        {
            if (pair.first != excludeId && pair.second->isConnected)
            {
                pair.second->QueueSend(data, size);
            }
        }
    }

    void SendTo(uint32_t sessionId, const void* data, size_t size)
    {
        std::lock_guard<std::recursive_mutex> lock(sessionsMutex);
        auto it = sessions.find(sessionId);
        if (it != sessions.end() && it->second->isConnected)
        {
            it->second->QueueSend(data, size);
        }
    }

    std::shared_ptr<NetworkSession> GetSession(uint32_t sessionId)
    {
        std::lock_guard<std::recursive_mutex> lock(sessionsMutex);
        auto it = sessions.find(sessionId);
        if (it != sessions.end())
            return it->second;
        return nullptr;
    }

    // Owner/game thread, before Initialize (refused while listening). Disabled (default) = legacy framing unchanged;
    // DevelopmentFeaturesV1 adds only C2S 55/5 B and 59/12 B receive syntax (net.dev_features_v1.enabled).
    // ProcessReceive runs on the game thread (Update), so the plain member needs no synchronization.
    bool ConfigureDevelopmentFeatureProfile(DevelopmentFeatureProfile::Profile profile)
    {
        if (listenSocket != INVALID_SOCKET || acceptThread.joinable()) return false;
        devProfile = profile;
        return true;
    }
    // DevelopmentDungeonV1 receive syntax (Server/Net/DungeonDevProfile.h); same lifetime rule as above.
    bool ConfigureDungeonProfile(DungeonDevProfile::Profile profile)
    {
        if (listenSocket != INVALID_SOCKET || acceptThread.joinable()) return false;
        dungeonProfile = profile;
        return true;
    }
    // DevelopmentTownV1 receive syntax (Server/Net/TownDevProfile.h); same lifetime rule as above.
    bool ConfigureTownProfile(TownDevProfile::Profile profile)
    {
        if (listenSocket != INVALID_SOCKET || acceptThread.joinable()) return false;
        townProfile = profile;
        return true;
    }
    // DevelopmentTownV2 receive syntax (Server/Net/TownAdvDevProfile.h, lane server6); same lifetime rule.
    bool ConfigureTownAdvProfile(TownAdvDevProfile::Profile profile)
    {
        if (listenSocket != INVALID_SOCKET || acceptThread.joinable()) return false;
        townAdvProfile = profile;
        return true;
    }
    // Listener port (Initialize(0) picks an ephemeral one); 0 when not listening.
    uint16_t BoundPort() const
    {
        if (listenSocket == INVALID_SOCKET) return 0;
        sockaddr_in addr{};
        int len = (int)sizeof(addr);
        if (getsockname(listenSocket, (sockaddr*)&addr, &len) != 0) return 0;
        return ntohs(addr.sin_port);
    }

    std::function<void(std::shared_ptr<NetworkSession>)> onConnect;
    std::function<void(std::shared_ptr<NetworkSession>, PacketType, const char*, size_t)> onReceive;
    std::function<void(std::shared_ptr<NetworkSession>)> onDisconnect;

private:
    DevelopmentFeatureProfile::Profile devProfile = DevelopmentFeatureProfile::Profile::Disabled;
    DungeonDevProfile::Profile dungeonProfile = DungeonDevProfile::Profile::Disabled;
    TownDevProfile::Profile townProfile = TownDevProfile::Profile::Disabled;
    TownAdvDevProfile::Profile townAdvProfile = TownAdvDevProfile::Profile::Disabled;
    SOCKET listenSocket;
    bool winsockInitialized;
    std::unordered_map<uint32_t, std::shared_ptr<NetworkSession>> sessions;
    std::recursive_mutex sessionsMutex;
    std::thread acceptThread;
    std::atomic<bool> isRunning;
    uint32_t nextSessionId;

    NetworkManager()
        : listenSocket(INVALID_SOCKET)
        , winsockInitialized(false)
        , isRunning(false)
        , nextSessionId(1)
    {}

    ~NetworkManager()
    {
        Shutdown();
    }

    void AcceptThreadFunc()
    {
        while (isRunning)
        {
            fd_set readSet;
            FD_ZERO(&readSet);
            FD_SET(listenSocket, &readSet);

            timeval tv;
            tv.tv_sec = 1;
            tv.tv_usec = 0;

            if (select(0, &readSet, nullptr, nullptr, &tv) <= 0)
                continue;
            if (!isRunning) break;

            sockaddr_in clientAddr;
            int addrLen = sizeof(clientAddr);
            SOCKET clientSocket = accept(listenSocket, (sockaddr*)&clientAddr, &addrLen);

            if (clientSocket != INVALID_SOCKET)
            {
                std::lock_guard<std::recursive_mutex> lock(sessionsMutex);
                if (!NetworkPolicy::CanAcceptSession(sessions.size(), MAX_PLAYERS))
                {
                    closesocket(clientSocket);
                    continue;
                }
                u_long mode = 1;
                if (ioctlsocket(clientSocket, FIONBIO, &mode) == SOCKET_ERROR)
                {
                    closesocket(clientSocket);
                    continue;
                }
                int noDelay = 1;
                if (setsockopt(clientSocket, IPPROTO_TCP, TCP_NODELAY,
                    reinterpret_cast<const char*>(&noDelay), sizeof(noDelay)) == SOCKET_ERROR)
                {
                    closesocket(clientSocket);
                    continue;
                }

                auto session = std::make_shared<NetworkSession>();
                session->socket = clientSocket;
                session->address = clientAddr;
                session->isConnected = true;
                session->sessionId = nextSessionId++;
                session->acceptedAt = GetTickCount64();
                session->lastHeartbeat = session->acceptedAt;
                sessions[session->sessionId] = session;
                // Application callbacks run only from Update, never on acceptThread.
            }
        }
    }

    void NotifyDisconnect(const std::shared_ptr<NetworkSession>& session)
    {
        session->Disconnect();
        if (!session->disconnectNotified)
        {
            session->disconnectNotified = true;
            if (onDisconnect) onDisconnect(session);
        }
    }

    void ProcessReceive(std::shared_ptr<NetworkSession> session)
    {
        char buffer[4096];
        const int bytesReceived = recv(session->socket, buffer, sizeof(buffer), 0);
        if (bytesReceived > 0)
        {
            session->recvBuffer.insert(session->recvBuffer.end(), buffer, buffer + bytesReceived);
            size_t consumed = 0;
            while (consumed < session->recvBuffer.size())
            {
                PacketHeader header{};
                const auto status = mmo::net::InspectIngress(
                    session->recvBuffer.data() + consumed, session->recvBuffer.size() - consumed, header, devProfile, dungeonProfile, townProfile,
                    townAdvProfile);
                if (status == PacketValidation::FrameStatus::Invalid)
                {
                    printf("[NET ERROR] Session %u: invalid client packet, disconnecting\n", session->sessionId);
                    NotifyDisconnect(session);
                    return;
                }
                if (status == PacketValidation::FrameStatus::Incomplete) break;

                session->lastHeartbeat = GetTickCount64();
                if (onReceive)
                    onReceive(session, header.type,
                        session->recvBuffer.data() + consumed + sizeof(PacketHeader), header.size);
                consumed += sizeof(PacketHeader) + header.size;
                // Logout closes the socket. Never process coalesced trailing commands.
                if (!session->isConnected || session->closeRequested) break;
            }
            session->recvBuffer.erase(session->recvBuffer.begin(), session->recvBuffer.begin() + consumed);
            if (session->recvBuffer.empty())
                session->hasPartialFrame = false;
            else if (!session->hasPartialFrame || consumed > 0)
            {
                session->hasPartialFrame = true;
                session->partialStartedAt = GetTickCount64();
            }
        }
        else if (bytesReceived == 0)
        {
            NotifyDisconnect(session);
        }
        else
        {
            const int error = WSAGetLastError();
            if (error != WSAEWOULDBLOCK && error != WSAEINTR)
            {
                printf("[NET] Session %u: receive failed (err=%d)\n", session->sessionId, error);
                NotifyDisconnect(session);
            }
        }
    }

    bool ProcessSend(std::shared_ptr<NetworkSession> session)
    {
        std::lock_guard<std::mutex> lock(session->sendMutex);
        return PacketValidation::FlushSendQueue(session->sendQueue, session->sendOffset,
            [&](const char* data, size_t size) -> PacketValidation::SendAttempt {
                const int length = static_cast<int>(
                    (std::min)(size, static_cast<size_t>((std::numeric_limits<int>::max)())));
                const int sent = send(session->socket, data, length, 0);
                if (sent > 0)
                    return { PacketValidation::SendStatus::Sent, static_cast<size_t>(sent) };
                if (sent == SOCKET_ERROR)
                {
                    const int error = WSAGetLastError();
                    if (error == WSAEWOULDBLOCK || error == WSAEINTR)
                        return { PacketValidation::SendStatus::WouldBlock, 0 };
                }
                return { PacketValidation::SendStatus::Fatal, 0 };
            }, &session->queuedSendBytes, true);
    }
};
