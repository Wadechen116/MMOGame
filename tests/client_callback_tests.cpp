#include "Protocol.h"
#include "NetworkClient.h"

#include <chrono>
#include <cstdio>
#include <future>
#include <stdexcept>

namespace {
void Check(bool value) { if (!value) throw std::runtime_error("client callback check failed"); }
void Write(SOCKET socket,const char* bytes,size_t count)
{
    while (count) {
        const int sent = send(socket,bytes,static_cast<int>(count),0);
        Check(sent > 0); bytes += sent; count -= size_t(sent);
    }
}
void Read(SOCKET socket,char* bytes,size_t count)
{
    while (count) {
        const int received = recv(socket,bytes,static_cast<int>(count),0);
        Check(received > 0); bytes += received; count -= size_t(received);
    }
}
}
int main()
{
    SOCKET listener = INVALID_SOCKET;
    auto& client = NetworkClient::GetInstance();
    try {
        Check(client.Initialize());
        listener = socket(AF_INET,SOCK_STREAM,IPPROTO_TCP); Check(listener != INVALID_SOCKET);
        sockaddr_in address{}; address.sin_family = AF_INET; address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        Check(bind(listener,reinterpret_cast<sockaddr*>(&address),sizeof address) == 0);
        int size = sizeof address; Check(getsockname(listener,reinterpret_cast<sockaddr*>(&address),&size) == 0);
        Check(listen(listener,1) == 0);
        auto server = std::async(std::launch::async,[&] {
            fd_set readable; FD_ZERO(&readable); FD_SET(listener,&readable);
            timeval acceptTimeout{2,0}; Check(select(0,&readable,nullptr,nullptr,&acceptTimeout) == 1);
            SOCKET peer = accept(listener,nullptr,nullptr); Check(peer != INVALID_SOCKET);
            struct Close { SOCKET socket; ~Close() { closesocket(socket); } } close{peer};
            const DWORD timeout = 2000;
            Check(setsockopt(peer,SOL_SOCKET,SO_RCVTIMEO,reinterpret_cast<const char*>(&timeout),sizeof timeout) == 0);
            Check(setsockopt(peer,SOL_SOCKET,SO_SNDTIMEO,reinterpret_cast<const char*>(&timeout),sizeof timeout) == 0);
            const S2C_SocialReady ready{1,1,2};
            const PacketHeader header{PacketType::S2C_SocialReady,sizeof ready};
            Write(peer,reinterpret_cast<const char*>(&header),sizeof header);
            Write(peer,reinterpret_cast<const char*>(&ready),sizeof ready);
            PacketHeader received{}; Read(peer,reinterpret_cast<char*>(&received),sizeof received);
            Check(received.type == PacketType::C2S_SocialReceipt && received.size == sizeof(C2S_SocialReceipt));
            C2S_SocialReceipt receipt{}; Read(peer,reinterpret_cast<char*>(&receipt),sizeof receipt);
            Check(receipt.world == 1 && receipt.recipientCharacter == 2 && receipt.serverHi == 3 &&
                  receipt.serverLo == 4 && receipt.recipientSeq == 5);
        });
        bool callback = false;
        client.onReceive = [&](PacketType type,const char*,size_t count) {
            Check(type == PacketType::S2C_SocialReady && count == sizeof(S2C_SocialReady));
            const C2S_SocialReceipt receipt{1,2,3,4,5};
            const PacketHeader header{PacketType::C2S_SocialReceipt,sizeof receipt};
            char bytes[sizeof header+sizeof receipt];
            memcpy(bytes,&header,sizeof header); memcpy(bytes+sizeof header,&receipt,sizeof receipt);
            client.Send(bytes,sizeof bytes); // regression: Update used to hold sendMutex here
            callback = true;
        };
        Check(client.Connect("127.0.0.1",ntohs(address.sin_port)));
        const auto deadline = std::chrono::steady_clock::now()+std::chrono::seconds(3);
        while (server.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready) {
            Check(std::chrono::steady_clock::now() < deadline);
            client.Update(); std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        server.get(); Check(callback);
        client.Disconnect(); closesocket(listener); listener = INVALID_SOCKET;
        client.onReceive = {};
        std::puts("PASS client receive callback queues and flushes a Social receipt without deadlock");
        return 0;
    } catch (...) {
        client.Disconnect(); if (listener != INVALID_SOCKET) closesocket(listener);
        std::puts("FAIL client callback receipt integration"); return 1;
    }
}
