#pragma once

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <vector>
#include <functional>
#include <mutex>
#include <queue>
#include <thread>
#include <atomic>
#include <string>
#include <algorithm>
#include <climits>

class NetworkClient
{
public:
    static NetworkClient& GetInstance()
    {
        static NetworkClient instance;
        return instance;
    }

    bool Initialize()
    {
        WSADATA wsaData;
        if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0)
            return false;

        isConnected = false;
        isRunning = false;
        return true;
    }

    bool Connect(const char* host, uint16_t port)
    {
        if (isConnected) return true;

        socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (socket == INVALID_SOCKET)
            return false;

        sockaddr_in addr;
        ZeroMemory(&addr, sizeof(addr));
        addr.sin_family = AF_INET;
        inet_pton(AF_INET, host, &addr.sin_addr);
        addr.sin_port = htons(port);

        if (::connect(socket, (sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR)
        {
            closesocket(socket);
            socket = INVALID_SOCKET;
            return false;
        }

        isConnected = true;
        isRunning = true;
        recvThread = std::thread(&NetworkClient::RecvThreadFunc, this);

        return true;
    }

    void Disconnect()
    {
        isRunning = false;
        isConnected = false;

        if (socket != INVALID_SOCKET)
        {
            closesocket(socket);
            socket = INVALID_SOCKET;
        }

        if (recvThread.joinable())
            recvThread.join();

        recvBuffer.clear();
    }

    void Send(const void* data, size_t size)
    {
        if (!isConnected) return;
        std::lock_guard<std::mutex> lock(sendMutex);
        sendBuffer.insert(sendBuffer.end(), (char*)data, (char*)data + size);
    }

    void Update()
    {
        if (!isConnected) return;

        bool sendFailed = false;
        {
            std::lock_guard<std::mutex> lock(sendMutex);
            if (!sendBuffer.empty())
            {
                const auto count = (std::min)(sendBuffer.size(),size_t(INT_MAX));
                const int sent = ::send(socket,sendBuffer.data(),static_cast<int>(count),0);
                if (sent > 0) sendBuffer.erase(sendBuffer.begin(),sendBuffer.begin()+sent);
                else sendFailed = true;
            }
        }
        // Receipt/capability callbacks may call Send(). Never hold sendMutex
        // while dispatching received packets or joining the receive thread.
        if (sendFailed) { Disconnect(); if (onDisconnect) onDisconnect(); return; }

        std::lock_guard<std::mutex> lock2(recvMutex);
        while (recvBuffer.size() >= sizeof(PacketHeader))
        {
            PacketHeader* header = (PacketHeader*)recvBuffer.data();
            if (recvBuffer.size() < sizeof(PacketHeader) + header->size)
                break;

            if (onReceive)
                onReceive(header->type, recvBuffer.data() + sizeof(PacketHeader), header->size);

            recvBuffer.erase(recvBuffer.begin(), recvBuffer.begin() + sizeof(PacketHeader) + header->size);
        }
    }

    bool IsConnected() const { return isConnected; }

    std::function<void(PacketType, const char*, size_t)> onReceive;
    std::function<void()> onDisconnect;

private:
    SOCKET socket;
    std::atomic<bool> isConnected;
    std::atomic<bool> isRunning;
    std::thread recvThread;
    std::vector<char> recvBuffer;
    std::vector<char> sendBuffer;
    std::mutex recvMutex;
    std::mutex sendMutex;

    NetworkClient() : socket(INVALID_SOCKET) {}

    ~NetworkClient()
    {
        Disconnect();
        WSACleanup();
    }

    void RecvThreadFunc()
    {
        char buffer[4096];
        while (isRunning)
        {
            SOCKET currentSocket = socket;
            if (currentSocket == INVALID_SOCKET)
                break;

            fd_set readSet;
            FD_ZERO(&readSet);
            FD_SET(currentSocket, &readSet);

            timeval tv;
            tv.tv_sec = 0;
            tv.tv_usec = 100000;

            int result = select(0, &readSet, nullptr, nullptr, &tv);
            if (result > 0)
            {
                int bytesReceived = ::recv(currentSocket, buffer, sizeof(buffer), 0);
                if (bytesReceived > 0)
                {
                    std::lock_guard<std::mutex> lock(recvMutex);
                    recvBuffer.insert(recvBuffer.end(), buffer, buffer + bytesReceived);
                }
                else
                {
                    isRunning = false;
                    isConnected = false;
                    break;
                }
            }
        }
    }
};
