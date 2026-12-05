// Native Windows integration test: exercises real Winsock ownership and sockets.
#include "NetworkManager.h"
#include <cstdio>
#include <thread>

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

int main()
{
    // The manager must preserve this independent Winsock reference on every
    // failure/teardown path. Creating a new socket detects excess WSACleanup.
    WSADATA wsa{};
    CHECK(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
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
    network.onConnect = [&](std::shared_ptr<NetworkSession>) {
        ++connects;
        if (std::this_thread::get_id() != ownerThread) callbacksOnOwnerThread = false;
    };
    network.onDisconnect = [&](std::shared_ptr<NetworkSession>) {
        ++disconnects;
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
    CHECK(closesocket(client) == 0);
    for (int attempt = 0; attempt < 200 && disconnects < 1; ++attempt)
    {
        network.Update();
        Sleep(10);
    }
    for (int attempt = 0; attempt < 3; ++attempt) network.Update();
    CHECK(disconnects == 1 && callbacksOnOwnerThread);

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
    network.Shutdown();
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
