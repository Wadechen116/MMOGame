// --bind for the player listener (AsioNetworkManager::Initialize(port, bindAddress)): the acceptor's REAL
// local_endpoint() is checked, and a TCP client connects to 127.0.0.1 and is accepted as a session.
#include "AsioNetworkManager.h"

#include <asio.hpp>
#include <chrono>
#include <cstdio>
#include <thread>

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

int main()
{
    {   // loopback bind: local_endpoint is 127.0.0.1, a client on 127.0.0.1 is accepted
        AsioNetworkManager m;
        int connected = 0;
        m.onConnect = [&](std::shared_ptr<AsioNetworkSession>) { connected++; };
        CHECK(m.Initialize(0, "127.0.0.1"));
        CHECK(m.BoundAddress() == "127.0.0.1");
        CHECK(m.BoundPort() != 0);
        asio::io_context io;
        asio::ip::tcp::socket c(io);
        asio::error_code ec;
        c.connect({ asio::ip::make_address_v4("127.0.0.1"), m.BoundPort() }, ec);
        CHECK(!ec);
        for (int i = 0; i < 200 && !connected; i++) { m.Update(); std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
        CHECK(connected == 1);
        m.Shutdown();
    }
    {   // default (no address): unchanged, all IPv4 interfaces
        AsioNetworkManager m;
        CHECK(m.Initialize(0));
        CHECK(m.BoundAddress() == "0.0.0.0");
        m.Shutdown();
    }
    for (const char* bad : { "localhost", "256.0.0.1", "127.0.0", "::1", "1.2.3.4x", " 127.0.0.1" }) {
        AsioNetworkManager m;  // refused before any socket is opened
        CHECK(!m.Initialize(0, bad));
        CHECK(m.BoundPort() == 0 && m.BoundAddress().empty());
    }
    std::printf("net_bind_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
