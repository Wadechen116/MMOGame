// Native Windows integration test: exercises real Winsock ownership and sockets.
#include "NetworkManager.h"
#include <cstdio>
#include <thread>
#include <utility>

#define CHECK(condition) do { if (!(condition)) { \
    std::printf("FAIL line %d: %s (WSA %d)\n", __LINE__, #condition, WSAGetLastError()); \
    return 1; } } while (false)

static SOCKET ConnectClient(const sockaddr_in& address)
{
    SOCKET client = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (client == INVALID_SOCKET) return INVALID_SOCKET;
    if (connect(client, reinterpret_cast<const sockaddr*>(&address), static_cast<int>(sizeof(address))) == SOCKET_ERROR)
    {
        closesocket(client);
        return INVALID_SOCKET;
    }
    return client;
}

static int TestMovedQueue()
{
    NetworkSession session;
    session.isConnected = true;
    std::vector<char> moved(128, 'm');
    moved.reserve(NetworkPolicy::MaxQueuedSendBytes / 2);
    const auto firstCapacity = moved.capacity();
    const auto* storage = moved.data();
    const NetworkSession& observed = session;
    CHECK(observed.QueuedSendBytes() == 0);
    session.QueueSend(std::move(moved));
    CHECK(observed.QueuedSendBytes() == firstCapacity);
    CHECK(moved.empty() && moved.capacity() == 0);
    {
        std::lock_guard<std::mutex> lock(session.sendMutex);
        CHECK(session.sendQueue.front().data() == storage);
        CHECK(session.sendQueue.front() == std::vector<char>(128, 'm'));
        CHECK(session.queuedSendBytes == firstCapacity);
    }
    std::vector<char> fill(NetworkPolicy::MaxQueuedSendBytes - firstCapacity, 'f');
    fill.resize(1);
    session.QueueSend(std::move(fill));
    CHECK(fill.empty() && session.queuedSendBytes == NetworkPolicy::MaxQueuedSendBytes);
    std::vector<char> rejected(1, 'r');
    const auto* rejectedStorage = rejected.data();
    session.QueueSend(std::move(rejected));
    CHECK(session.closeRequested && rejected.data() == rejectedStorage && rejected.size() == 1);
    CHECK(session.queuedSendBytes == NetworkPolicy::MaxQueuedSendBytes && session.sendQueue.size() == 2);
    session.Disconnect();
    CHECK(observed.QueuedSendBytes() == 0);
    CHECK(session.sendQueue.empty() && session.queuedSendBytes == 0 && session.sendOffset == 0);
    session.QueueSend(std::move(rejected));
    CHECK(rejected.data() == rejectedStorage && rejected.size() == 1);
    NetworkSession invalid;
    invalid.isConnected = true;
    invalid.QueueSend(nullptr, 1);
    CHECK(invalid.closeRequested && invalid.queuedSendBytes == 0 && invalid.sendQueue.empty());
    NetworkSession oversized;
    oversized.isConnected = true;
    std::vector<char> tiny(NetworkPolicy::MaxQueuedSendBytes + 1, 'x');
    tiny.resize(1);
    const auto* tinyStorage = tiny.data();
    oversized.QueueSend(std::move(tiny));
    CHECK(oversized.closeRequested && oversized.queuedSendBytes == 0 && oversized.sendQueue.empty());
    CHECK(tiny.data() == tinyStorage && tiny.size() == 1);
    return 0;
}

int main()
{
    // The manager must preserve this independent Winsock reference on every
    // failure/teardown path. Creating a new socket detects excess WSACleanup.
    WSADATA wsa{};
    CHECK(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
    CHECK(TestMovedQueue() == 0);
    auto& network = NetworkManager::GetInstance();
    network.Shutdown();
    network.Shutdown();

    SOCKET blocker = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    CHECK(blocker != INVALID_SOCKET);
    int exclusive = 1;
    CHECK(setsockopt(blocker, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
        reinterpret_cast<const char*>(&exclusive), static_cast<int>(sizeof(exclusive))) == 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0; // Let Windows choose an unused test port.
    CHECK(bind(blocker, reinterpret_cast<const sockaddr*>(&address), static_cast<int>(sizeof(address))) == 0);
    CHECK(listen(blocker, 1) == 0);
    int addressSize = static_cast<int>(sizeof(address));
    CHECK(getsockname(blocker, reinterpret_cast<sockaddr*>(&address), &addressSize) == 0);

    CHECK(!network.Initialize(ntohs(address.sin_port)));
    network.Shutdown();
    network.Shutdown();
    SOCKET verification = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    CHECK(verification != INVALID_SOCKET);
    CHECK(closesocket(verification) == 0);
    CHECK(closesocket(blocker) == 0);

    // Retry after failed bind, then ensure duplicate initialization leaves the
    // original listener alive by establishing a real client connection to it.
    CHECK(network.Initialize(ntohs(address.sin_port)));
    CHECK(!network.Initialize(0));
    const auto ownerThread = std::this_thread::get_id();
    std::atomic<int> connects{0};
    std::atomic<int> disconnects{0};
    std::atomic<bool> callbacksOnOwnerThread{true};
    std::atomic<bool> rawIngressIsPlaintext{true};
    std::shared_ptr<NetworkSession> held;
    network.onConnect = [&](std::shared_ptr<NetworkSession> session) {
        held = session;
        ++connects;
        if (session->GetIngressSecurity() != mmo::net::IngressSecurity::Plaintext) rawIngressIsPlaintext = false;
        session->MarkAuthenticated();
        if (session->GetIngressSecurity() != mmo::net::IngressSecurity::Plaintext) rawIngressIsPlaintext = false;
        if (std::this_thread::get_id() != ownerThread) callbacksOnOwnerThread = false;
    };
    network.onDisconnect = [&](std::shared_ptr<NetworkSession> session) {
        ++disconnects;
        if (session->GetIngressSecurity() != mmo::net::IngressSecurity::Plaintext) rawIngressIsPlaintext = false;
        if (std::this_thread::get_id() != ownerThread) callbacksOnOwnerThread = false;
    };
    // A receive callback is required to exercise orderly peer-close detection.
    network.onReceive = [](std::shared_ptr<NetworkSession>, PacketType, const char*, size_t) {};

    SOCKET client = ConnectClient(address);
    CHECK(client != INVALID_SOCKET);
    for (int attempt = 0; attempt < 200 && connects < 1; ++attempt)
    {
        network.Update();
        Sleep(10);
    }
    CHECK(connects == 1 && callbacksOnOwnerThread);
    const std::vector<char> expected(1024, 's');
    auto outgoing = expected;
    const auto* outgoingStorage = outgoing.data();
    held->QueueSend(std::move(outgoing));
    CHECK(outgoing.empty() && outgoing.capacity() == 0);
    {
        std::lock_guard<std::mutex> lock(held->sendMutex);
        CHECK(held->sendQueue.front().data() == outgoingStorage);
    }
    network.Update();
    DWORD receiveTimeoutMs = 2000;
    CHECK(setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
        reinterpret_cast<const char*>(&receiveTimeoutMs), static_cast<int>(sizeof(receiveTimeoutMs))) == 0);
    std::vector<char> received(expected.size());
    size_t receivedSize = 0;
    while (receivedSize < received.size())
    {
        const int count = recv(client, received.data() + receivedSize,
            static_cast<int>(received.size() - receivedSize), 0);
        CHECK(count > 0);
        receivedSize += static_cast<size_t>(count);
    }
    CHECK(received == expected && held->queuedSendBytes == 0);
    CHECK(closesocket(client) == 0);
    for (int attempt = 0; attempt < 200 && disconnects < 1; ++attempt)
    {
        network.Update();
        Sleep(10);
    }
    for (int attempt = 0; attempt < 3; ++attempt) network.Update();
    CHECK(disconnects == 1 && callbacksOnOwnerThread && rawIngressIsPlaintext);

    // Shutdown must close live sessions without application callbacks: the game
    // owner has already saved/drained its state, and singleton teardown is safe.
    client = ConnectClient(address);
    CHECK(client != INVALID_SOCKET);
    for (int attempt = 0; attempt < 200 && connects < 2; ++attempt)
    {
        network.Update();
        Sleep(10);
    }
    CHECK(connects == 2);
    std::vector<char> shutdownBuffer(NetworkPolicy::MaxQueuedSendBytes, 'z');
    shutdownBuffer.resize(1);
    held->QueueSend(std::move(shutdownBuffer));
    CHECK(shutdownBuffer.empty() && held->queuedSendBytes == NetworkPolicy::MaxQueuedSendBytes);
    network.Shutdown();
    CHECK(held->sendQueue.empty() && held->queuedSendBytes == 0 && !held->IsLive());
    network.Shutdown();
    CHECK(disconnects == 1);
    CHECK(closesocket(client) == 0);
    verification = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    CHECK(verification != INVALID_SOCKET);
    CHECK(closesocket(verification) == 0);

    // A clean restart after a running server has stopped is also supported.
    CHECK(network.Initialize(0));
    network.Shutdown();
    network.onConnect = {};
    network.onReceive = {};
    network.onDisconnect = {};
    CHECK(WSACleanup() == 0);
    std::puts("network_lifecycle_tests: bind failure, Winsock balance, duplicate init, callback thread and restart passed");
    return 0;
}
