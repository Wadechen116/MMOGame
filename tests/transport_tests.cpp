#ifndef ASIO_STANDALONE
#define ASIO_STANDALONE
#endif
#include <asio.hpp>
#include "AsioNetworkManager.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <future>
#include <limits>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#define CHECK(condition) do { if (!(condition)) throw std::runtime_error( \
    std::string("line ") + std::to_string(__LINE__) + ": " #condition); } while (false)

using Clock = std::chrono::steady_clock;
using Session = std::shared_ptr<AsioNetworkSession>;
using Tcp = asio::ip::tcp;

class Client
{
public:
    explicit Client(uint16_t port) : socket(io)
    {
        socket.connect(Tcp::endpoint(asio::ip::address_v4::loopback(), port));
        socket.non_blocking(true);
    }
    void Send(const std::vector<char>& data)
    {
        size_t offset = 0;
        const auto deadline = Clock::now() + std::chrono::seconds(3);
        while (offset < data.size() && Clock::now() < deadline)
        {
            asio::error_code error;
            offset += socket.write_some(asio::buffer(data.data() + offset, data.size() - offset), error);
            CHECK(!error || error == asio::error::would_block || error == asio::error::try_again);
            if (error) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        CHECK(offset == data.size());
    }
    void Close()
    {
        asio::error_code ignored;
        socket.close(ignored);
    }
    bool IsClosed()
    {
        char byte{};
        asio::error_code error;
        socket.read_some(asio::buffer(&byte, 1), error);
        return error == asio::error::eof || error == asio::error::connection_reset ||
            error == asio::error::operation_aborted || error == asio::error::bad_descriptor;
    }
    void ReadAvailable(std::vector<char>& result)
    {
        for (;;)
        {
            char bytes[8192];
            asio::error_code error;
            const size_t count = socket.read_some(asio::buffer(bytes), error);
            result.insert(result.end(), bytes, bytes + count);
            if (error == asio::error::would_block || error == asio::error::try_again || error == asio::error::eof) return;
            CHECK(!error);
        }
    }
    asio::io_context io;
    Tcp::socket socket;
};

static std::vector<char> Frame(PacketType type, const void* payload, size_t size)
{
    PacketHeader header{type, static_cast<uint32_t>(size)};
    std::vector<char> frame(sizeof(header) + size);
    std::memcpy(frame.data(), &header, sizeof(header));
    if (size) std::memcpy(frame.data() + sizeof(header), payload, size);
    return frame;
}
static std::vector<char> Heartbeat() { const char one = 1; return Frame(PacketType::C2S_Heartbeat, &one, 1); }

// Polling pumps only the game-owner Update API; IO continues independently.
template <typename Predicate>
static void PumpUntil(AsioNetworkManager& manager, Predicate condition, uint32_t timeoutMs = 3000)
{
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
    do
    {
        manager.Update();
        if (condition()) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while (Clock::now() < deadline);
    throw std::runtime_error("timed out while pumping game events");
}

template <typename Predicate>
static void WaitWithoutUpdate(Predicate condition, uint32_t timeoutMs = 3000)
{
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
    do
    {
        if (condition()) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while (Clock::now() < deadline);
    throw std::runtime_error("timed out waiting for IO activity");
}

static void TestLifecycleAndQuota()
{
    AsioNetworkManager::Config config;
    config.maxConnections = 1;
    AsioNetworkManager manager(config);
    manager.Shutdown(); manager.Shutdown();
    CHECK(manager.Initialize(0));
    const uint16_t port = manager.BoundPort();
    CHECK(port != 0 && !manager.Initialize(0) && manager.BoundPort() == port);
    AsioNetworkManager conflict;
    CHECK(!conflict.Initialize(port));
    conflict.Shutdown(); conflict.Shutdown();
    CHECK(conflict.Initialize(0));
    conflict.Shutdown();

    int connects = 0, disconnects = 0;
    Session held;
    const auto owner = std::this_thread::get_id();
    manager.onConnect = [&](Session session) { CHECK(std::this_thread::get_id() == owner); held = session; ++connects; };
    manager.onDisconnect = [&](Session) { CHECK(std::this_thread::get_id() == owner); ++disconnects; };
    Client first(port);
    WaitWithoutUpdate([&] { return manager.GetMetrics().sessions == 1; });
    CHECK(connects == 0); // no application callbacks on IO thread
    Client excess(port);
    WaitWithoutUpdate([&] { return excess.IsClosed(); });
    CHECK(manager.GetMetrics().sessions == 1 && connects == 0);
    PumpUntil(manager, [&] { return connects == 1; });
    CHECK(held && manager.GetSession(held->sessionId) == held);
    first.Close();
    PumpUntil(manager, [&] { return disconnects == 1 && manager.GetMetrics().sessions == 0; });
    Client replacement(port);
    PumpUntil(manager, [&] { return connects == 2; });
    const int beforeShutdown = disconnects;
    manager.Shutdown(); manager.Shutdown();
    CHECK(disconnects == beforeShutdown && !held->IsLive());
    CHECK(manager.BoundPort() == 0 && manager.GetMetrics().sessions == 0);
    held->Disconnect(); held->QueueSend("later", 5); // safe after IO-context destruction
    CHECK(held->QueuedSendBytes() == 0);
    CHECK(manager.Initialize(0));
    manager.Shutdown();
    std::puts("PASS transport lifecycle, occupied port, connection quota and external session lifetime");
}

static void TestFramingAndOutput()
{
    AsioNetworkManager manager;
    CHECK(manager.Initialize(0));
    const auto owner = std::this_thread::get_id();
    Session session;
    std::vector<PacketType> received;
    std::vector<char> payloads;
    manager.onConnect = [&](Session s) { CHECK(std::this_thread::get_id() == owner); session = s; s->MarkAuthenticated(); };
    manager.onReceive = [&](Session s, PacketType type, const char* bytes, size_t size) {
        CHECK(std::this_thread::get_id() == owner);
        received.push_back(type);
        payloads.insert(payloads.end(), bytes, bytes + size);
        const auto echo = Frame(type, bytes, size);
        s->QueueSend(echo.data(), echo.size());
    };
    Client client(manager.BoundPort());
    PumpUntil(manager, [&] { return bool(session); });
    C2S_Login login{};
    std::memcpy(login.username, "transport_user", sizeof("transport_user"));
    std::memcpy(login.password, "password1", sizeof("password1"));
    const auto loginFrame = Frame(PacketType::C2S_Login, &login, sizeof(login));
    // Split every possible header/body boundary into real TCP writes and let IO
    // observe incomplete input before delivering the remaining bytes.
    for (size_t index = 0; index + 1 < loginFrame.size(); ++index)
    {
        client.Send(std::vector<char>{loginFrame[index]});
        manager.Update();
        CHECK(received.empty());
    }
    client.Send(std::vector<char>{loginFrame.back()});
    PumpUntil(manager, [&] { return received.size() == 1; });
    CHECK(received[0] == PacketType::C2S_Login && payloads.size() == sizeof(login));
    CHECK(std::memcmp(payloads.data(), &login, sizeof(login)) == 0);
    const auto heartbeat = Heartbeat();
    auto coalesced = heartbeat;
    coalesced.insert(coalesced.end(), heartbeat.begin(), heartbeat.end());
    client.Send(coalesced);
    PumpUntil(manager, [&] { return received.size() == 3; });
    std::vector<char> echo;
    auto expected = loginFrame;
    expected.insert(expected.end(), coalesced.begin(), coalesced.end());
    PumpUntil(manager, [&] { client.ReadAvailable(echo); return echo.size() == expected.size(); });
    CHECK(echo == expected);

    std::vector<char> gathered;
    for (size_t frameIndex = 0; frameIndex < 193; ++frameIndex)
    {
        std::vector<char> frame(997, static_cast<char>(frameIndex % 127));
        gathered.insert(gathered.end(), frame.begin(), frame.end());
        session->QueueSend(frame.data(), frame.size());
    }
    std::vector<char> gatheredActual;
    PumpUntil(manager, [&] { client.ReadAvailable(gatheredActual); return gatheredActual.size() == gathered.size(); });
    CHECK(gatheredActual == gathered);
    PumpUntil(manager, [&] { return session->QueuedSendBytes() == 0; });

    // A large reliable byte stream exercises composed async writes and buffer
    // lifetime while the receiving socket reads independently in smaller chunks.
    std::vector<char> bulk(512 * 1024);
    for (size_t i = 0; i < bulk.size(); ++i) bulk[i] = static_cast<char>(i % 127);
    manager.SendTo(session->sessionId, bulk.data(), bulk.size());
    std::vector<char> actual;
    PumpUntil(manager, [&] { client.ReadAvailable(actual); return actual.size() == bulk.size(); });
    CHECK(actual == bulk);
    PumpUntil(manager, [&] { return session->QueuedSendBytes() == 0; });
    manager.Shutdown();
    std::puts("PASS transport fragmented/coalesced frames, owner-thread callbacks and reliable output");
}

static void TestMalformedAndLogoutOrdering()
{
    AsioNetworkManager manager;
    CHECK(manager.Initialize(0));
    Session current;
    int connects = 0, disconnects = 0, packets = 0;
    manager.onConnect = [&](Session s) { current = s; ++connects; };
    manager.onDisconnect = [&](Session) { ++disconnects; };
    manager.onReceive = [&](Session s, PacketType type, const char*, size_t) {
        ++packets;
        if (type == PacketType::C2S_Logout) s->Disconnect();
    };
    const PacketHeader malformed[] = {
        {PacketType::C2S_Login, UINT32_MAX},
        {static_cast<PacketType>(65535), 0},
        {PacketType::S2C_LoginResult, 0},
        {PacketType::C2S_Move, 0}
    };
    int expectedConnections = 0;
    for (const auto& header : malformed)
    {
        Client client(manager.BoundPort());
        ++expectedConnections;
        PumpUntil(manager, [&] { return connects == expectedConnections; });
        std::vector<char> bytes(sizeof(header));
        std::memcpy(bytes.data(), &header, sizeof(header));
        client.Send(bytes);
        PumpUntil(manager, [&] { return disconnects == expectedConnections; });
        CHECK(packets == 0 && !current->IsLive());
    }
    {
        Client client(manager.BoundPort());
        ++expectedConnections;
        PumpUntil(manager, [&] { return connects == expectedConnections; });
        C2S_Login login{};
        std::memset(login.username, 'x', sizeof(login.username));
        client.Send(Frame(PacketType::C2S_Login, &login, sizeof(login)));
        PumpUntil(manager, [&] { return disconnects == expectedConnections; });
        CHECK(packets == 0);
    }
    {
        Client client(manager.BoundPort());
        ++expectedConnections;
        PumpUntil(manager, [&] { return connects == expectedConnections; });
        C2S_Move move{std::numeric_limits<float>::quiet_NaN(), 1, 0};
        client.Send(Frame(PacketType::C2S_Move, &move, sizeof(move)));
        PumpUntil(manager, [&] { return disconnects == expectedConnections; });
        CHECK(packets == 0);
    }
    {
        Client client(manager.BoundPort());
        ++expectedConnections;
        PumpUntil(manager, [&] { return connects == expectedConnections; });
        auto bytes = Frame(PacketType::C2S_Logout, nullptr, 0);
        const auto heartbeat = Heartbeat();
        bytes.insert(bytes.end(), heartbeat.begin(), heartbeat.end());
        client.Send(bytes);
        PumpUntil(manager, [&] { return disconnects == expectedConnections; });
        CHECK(packets == 1); // coalesced command after logout must never reach the game
    }
    manager.Shutdown();
    std::puts("PASS transport malformed input rejected before callbacks and logout suppresses trailing commands");
}

static void TestDataBeforeFin()
{
    AsioNetworkManager manager;
    CHECK(manager.Initialize(0));
    int connects = 0, disconnects = 0;
    std::vector<PacketType> types;
    manager.onConnect = [&](Session) { ++connects; };
    manager.onDisconnect = [&](Session) { ++disconnects; };
    manager.onReceive = [&](Session, PacketType type, const char*, size_t) { types.push_back(type); };
    Client client(manager.BoundPort());
    PumpUntil(manager, [&] { return connects == 1; });
    C2S_Move move{12, 34, 0};
    auto bytes = Frame(PacketType::C2S_Move, &move, sizeof(move));
    const auto logout = Frame(PacketType::C2S_Logout, nullptr, 0);
    bytes.insert(bytes.end(), logout.begin(), logout.end());
    client.Send(bytes);
    client.socket.shutdown(Tcp::socket::shutdown_send);
    // Let IO observe both the payload and FIN before the next game update.
    WaitWithoutUpdate([&] { return manager.GetMetrics().pendingEvents == 2; });
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    PumpUntil(manager, [&] { return disconnects == 1; });
    CHECK(types.size() == 2 && types[0] == PacketType::C2S_Move && types[1] == PacketType::C2S_Logout);
    manager.Shutdown();
    std::puts("PASS transport dispatches validated TCP data preceding FIN");
}

static void TestInboundBudgets()
{
    // Each configuration makes a different cap decisive; lifecycle cleanup has
    // no dependency on available packet slots or bytes in that bounded queue.
    for (int mode = 0; mode < 4; ++mode)
    {
        AsioNetworkManager::Config config;
        config.maxPendingEvents = 16;
        config.maxSessionEvents = 16;
        config.maxPendingEventBytes = 1024;
        config.maxSessionEventBytes = 1024;
        if (mode == 0) config.maxSessionEvents = 2;
        if (mode == 1) config.maxSessionEventBytes = Heartbeat().size() * 2;
        if (mode == 2) config.maxPendingEvents = 2;
        if (mode == 3) config.maxPendingEventBytes = Heartbeat().size() * 2;
        AsioNetworkManager manager(config);
        CHECK(manager.Initialize(0));
        Session session;
        int disconnects = 0;
        int callbacks = 0;
        manager.onConnect = [&](Session s) { session = s; };
        manager.onDisconnect = [&](Session) { ++disconnects; };
        manager.onReceive = [&](Session, PacketType, const char*, size_t) { ++callbacks; };
        Client client(manager.BoundPort());
        PumpUntil(manager, [&] { return bool(session); });
        auto bytes = Heartbeat();
        const auto heartbeat = Heartbeat();
        bytes.insert(bytes.end(), heartbeat.begin(), heartbeat.end());
        bytes.insert(bytes.end(), heartbeat.begin(), heartbeat.end());
        client.Send(bytes);
        WaitWithoutUpdate([&] { return !session->IsLive(); });
        const auto metrics = manager.GetMetrics();
        CHECK(metrics.pendingEvents == 2 && metrics.pendingEventBytes == heartbeat.size() * 2);
        CHECK(metrics.pendingEvents <= config.maxPendingEvents && metrics.pendingEventBytes <= config.maxPendingEventBytes);
        CHECK(callbacks == 0 && disconnects == 0);
        PumpUntil(manager, [&] { return disconnects == 1 && manager.GetMetrics().sessions == 0; });
        CHECK(manager.GetMetrics().pendingEvents == 0 && callbacks == 0);
        manager.Shutdown();
    }
    std::puts("PASS transport global/per-session event count and byte limits retain disconnect cleanup");
}

static void TestOutboundBudgetAndManagerLifetime()
{
    Session held;
    {
        AsioNetworkManager::Config config;
        config.maxQueuedSendBytes = 4096;
        AsioNetworkManager manager(config);
        CHECK(manager.Initialize(0));
        int disconnected = 0;
        manager.onConnect = [&](Session s) { held = s; };
        manager.onDisconnect = [&](Session) { ++disconnected; };
        Client client(manager.BoundPort());
        PumpUntil(manager, [&] { return bool(held); });
        std::vector<char> tooLarge(config.maxQueuedSendBytes + 1, 'x');
        held->QueueSend(tooLarge.data(), tooLarge.size());
        CHECK(!held->IsLive() && held->QueuedSendBytes() <= config.maxQueuedSendBytes);
        PumpUntil(manager, [&] { return disconnected == 1; });
        manager.Shutdown();
        CHECK(held->QueuedSendBytes() == 0);
    }
    // Public session lifetime is independent of a destroyed manager/io_context.
    held->Disconnect(); held->MarkAuthenticated(); held->QueueSend("post-destruction", 16);
    CHECK(!held->IsLive() && held->QueuedSendBytes() == 0);
    std::puts("PASS transport outbound allocation cap and session use after manager destruction");
}

static void TestMovedOutput()
{
    AsioNetworkManager::Config config;
    config.maxQueuedSendBytes = 4096;
    AsioNetworkManager manager(config);
    CHECK(manager.Initialize(0));
    Session session;
    int disconnects = 0;
    manager.onConnect = [&](Session s) { session = std::move(s); };
    manager.onDisconnect = [&](Session) { ++disconnects; };
    Client client(manager.BoundPort());
    PumpUntil(manager, [&] { return bool(session); });
    const auto ingress = session->GetIngressSecurity();
    std::vector<char> empty;
    empty.reserve(128);
    const auto* emptyStorage = empty.data();
    const auto emptyCapacity = empty.capacity();
    session->QueueSend(std::move(empty));
    CHECK(empty.empty() && empty.data() == emptyStorage && empty.capacity() == emptyCapacity);
    CHECK(!session->TryQueueSend(std::move(empty)));  // empty: refused, nothing queued, still live
    CHECK(empty.data() == emptyStorage && empty.capacity() == emptyCapacity);
    CHECK(session->IsLive() && session->QueuedSendBytes() == 0);

    std::vector<char> expected;
    for (int index = 0; index < 16; ++index)
    {
        std::vector<char> bytes(73, static_cast<char>(index));
        expected.insert(expected.end(), bytes.begin(), bytes.end());
        if (index % 2) session->QueueSend(bytes.data(), bytes.size());
        else if (index % 4 == 0)
        {
            CHECK(session->TryQueueSend(std::move(bytes)));  // explicit synchronous enqueue success
            CHECK(bytes.empty() && bytes.capacity() == 0);
        }
        else
        {
            session->QueueSend(std::move(bytes));
            CHECK(bytes.empty() && bytes.capacity() == 0);
        }
    }
    std::vector<char> received;
    // IO must wake and send without another owner-thread Update.
    WaitWithoutUpdate([&] { client.ReadAvailable(received); return received.size() == expected.size(); });
    CHECK(received == expected);
    WaitWithoutUpdate([&] { return session->QueuedSendBytes() == 0; });
    auto exact = std::vector<char>(config.maxQueuedSendBytes, 'm');
    exact.resize(1); // Spare capacity remains charged until completion.
    expected = exact;
    session->QueueSend(std::move(exact));
    CHECK(exact.empty() && exact.capacity() == 0);
    received.clear();
    WaitWithoutUpdate([&] { client.ReadAvailable(received); return received.size() == expected.size(); });
    CHECK(received == expected && session->GetIngressSecurity() == ingress);
    WaitWithoutUpdate([&] { return session->QueuedSendBytes() == 0; });

    std::vector<char> rejected(config.maxQueuedSendBytes + 1, 'r');
    rejected.resize(1); // A tiny payload cannot bypass retained-allocation caps.
    const auto* rejectedStorage = rejected.data();
    CHECK(!session->TryQueueSend(std::move(rejected)));  // over budget: false, unchanged, close requested
    CHECK(rejected.data() == rejectedStorage && rejected.size() == 1 && !session->IsLive());
    session->QueueSend(std::move(rejected));
    CHECK(rejected.data() == rejectedStorage && rejected.size() == 1);
    CHECK(std::all_of(rejected.begin(), rejected.end(), [](char value) { return value == 'r'; }));
    CHECK(!session->IsLive() && session->QueuedSendBytes() == 0);
    PumpUntil(manager, [&] { return disconnects == 1; });
    manager.Shutdown();
    session->QueueSend(std::move(rejected));
    CHECK(rejected.data() == rejectedStorage && rejected.size() == 1);
    CHECK(session->QueuedSendBytes() == 0);
    CHECK(!session->TryQueueSend(std::move(rejected)));  // closed: refused, caller buffer unchanged
    CHECK(rejected.data() == rejectedStorage && rejected.size() == 1);

    // Shutdown drains an accepted allocation whether pending or in async_write.
    AsioNetworkManager pending;
    CHECK(pending.Initialize(0));
    Session held;
    pending.onConnect = [&](Session s) { held = std::move(s); };
    Client unread(pending.BoundPort());
    PumpUntil(pending, [&] { return bool(held); });
    std::vector<char> bulk(NetworkPolicy::MaxQueuedSendBytes, 'q');
    bulk.resize(1);
    held->QueueSend(std::move(bulk));
    CHECK(bulk.empty() && bulk.capacity() == 0);
    pending.Shutdown();
    CHECK(!held->IsLive() && held->QueuedSendBytes() == 0);
    std::puts("PASS transport moved allocations, mixed FIFO bytes, IO wake, bounds and shutdown");
}

static void TestDeadlines()
{
    for (int mode = 0; mode < 3; ++mode)
    {
        AsioNetworkManager::Config config;
        config.loginTimeoutMs = mode == 0 ? 100 : 2000;
        config.idleTimeoutMs = mode == 1 ? 100 : 2000;
        config.partialFrameTimeoutMs = mode == 2 ? 100 : 2000;
        config.timerIntervalMs = 2;
        AsioNetworkManager manager(config);
        CHECK(manager.Initialize(0));
        Session session;
        int disconnects = 0;
        manager.onConnect = [&](Session s) { session = s; if (mode) s->MarkAuthenticated(); };
        manager.onReceive = [](Session, PacketType, const char*, size_t) {};
        manager.onDisconnect = [&](Session) { ++disconnects; };
        Client client(manager.BoundPort());
        PumpUntil(manager, [&] { return bool(session); });
        if (mode == 2)
        {
            const PacketHeader header{PacketType::C2S_Login, sizeof(C2S_Login)};
            std::vector<char> prefix(sizeof(header));
            std::memcpy(prefix.data(), &header, sizeof(header));
            client.Send(prefix); // valid header; body stays incomplete throughout the trickle
        }
        const auto start = Clock::now();
        while (session->IsLive() && Clock::now() - start < std::chrono::seconds(2))
        {
            if (mode == 0 || mode == 2)
            {
                const auto heartbeat = Heartbeat();
                const char zero = 0;
                asio::error_code error;
                if (mode == 0) client.socket.write_some(asio::buffer(heartbeat), error);
                else client.socket.write_some(asio::buffer(&zero, 1), error);
                if (error) break; // the deadline may close the peer between the public-state check and write
            }
            manager.Update();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        CHECK(!session->IsLive());
        PumpUntil(manager, [&] { return disconnects == 1; });
        CHECK(Clock::now() - start >= std::chrono::milliseconds(60));
        CHECK(Clock::now() - start < std::chrono::milliseconds(1500));
        manager.Shutdown();
    }
    std::puts("PASS transport independent login, idle and partial-frame deadlines");
}

static void TestWakeups()
{
    AsioNetworkManager manager;
    CHECK(manager.Initialize(0));
    int connects = 0, received = 0, disconnects = 0;
    manager.onConnect = [&](Session) { ++connects; };
    manager.onReceive = [&](Session, PacketType, const char*, size_t) { ++received; };
    manager.onDisconnect = [&](Session) { ++disconnects; };
    manager.Update();
    const auto port = manager.BoundPort();
    auto incoming = std::async(std::launch::async, [port] {
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
        return std::make_unique<Client>(port);
    });
    auto start = Clock::now();
    manager.WaitForEvents(1000);
    CHECK(Clock::now() - start < std::chrono::milliseconds(800));
    auto client = incoming.get();
    PumpUntil(manager, [&] { return connects == 1; });
    auto sending = std::async(std::launch::async, [&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
        client->Send(Heartbeat());
    });
    start = Clock::now();
    manager.WaitForEvents(1000);
    CHECK(Clock::now() - start < std::chrono::milliseconds(800));
    sending.get();
    PumpUntil(manager, [&] { return received == 1; });
    // Activity that arrives after Update but BEFORE Wait must not be lost.
    client->Send(Heartbeat());
    WaitWithoutUpdate([&] { return manager.GetMetrics().pendingEvents == 1; });
    start = Clock::now();
    manager.WaitForEvents(1000);
    CHECK(Clock::now() - start < std::chrono::milliseconds(200));
    PumpUntil(manager, [&] { return received == 2; });
    manager.Update(); // acknowledge activity handled by the previous Update before measuring an idle wait
    start = Clock::now();
    manager.WaitForEvents(25);
    const auto elapsed = Clock::now() - start;
    CHECK(elapsed >= std::chrono::milliseconds(15) && elapsed < std::chrono::milliseconds(500));
    auto closing = std::async(std::launch::async, [&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
        client->Close();
    });
    start = Clock::now();
    manager.WaitForEvents(1000);
    CHECK(Clock::now() - start < std::chrono::milliseconds(800));
    closing.get();
    PumpUntil(manager, [&] { return disconnects == 1; });
    manager.Shutdown();
    std::puts("PASS transport activity wait wakes for connect/packet/disconnect, timeout and pre-wait arrival");
}

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try
    {
        TestLifecycleAndQuota();
        TestFramingAndOutput();
        TestMalformedAndLogoutOrdering();
        TestDataBeforeFin();
        TestInboundBudgets();
        TestOutboundBudgetAndManagerLifetime();
        TestMovedOutput();
        TestDeadlines();
        TestWakeups();
    }
    catch (const std::exception& error)
    {
        std::printf("FAIL transport_tests: %s\n", error.what());
        return 1;
    }
    std::puts("transport_tests: all actual-socket checks passed");
    return 0;
}
