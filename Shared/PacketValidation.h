#pragma once

#include "Protocol.h"
#include <cmath>
#include <cstddef>
#include <cstring>
#include <queue>
#include <vector>

// The existing wire protocol stores BODY bytes in PacketHeader::size.
namespace PacketValidation
{
    enum class FrameStatus { Incomplete, Invalid, Ready };

    inline bool ExpectedClientPayloadSize(PacketType type, std::size_t& size)
    {
        switch (type)
        {
#define CLIENT_PACKET(name) case PacketType::name: size = sizeof(name); return true
        CLIENT_PACKET(C2S_Login);
        CLIENT_PACKET(C2S_Register);
        CLIENT_PACKET(C2S_CreateCharacter);
        CLIENT_PACKET(C2S_Move);
        CLIENT_PACKET(C2S_Attack);
        CLIENT_PACKET(C2S_UseSkill);
        CLIENT_PACKET(C2S_UseItem);
        CLIENT_PACKET(C2S_EquipItem);
        CLIENT_PACKET(C2S_Chat);
        CLIENT_PACKET(C2S_PickupItem);
        CLIENT_PACKET(C2S_EnterDungeon);
        CLIENT_PACKET(C2S_GuildCreate);
        CLIENT_PACKET(C2S_GuildJoin);
        CLIENT_PACKET(C2S_GuildInvite);
        CLIENT_PACKET(C2S_GuildKick);
        CLIENT_PACKET(C2S_GuildChat);
#undef CLIENT_PACKET
        case PacketType::C2S_GuildLeave:
        case PacketType::C2S_Leaderboard:
        case PacketType::C2S_Logout: size = 0; return true;
        case PacketType::C2S_Heartbeat: size = 1; return true;
        default: return false;
        }
    }

    template <std::size_t N>
    inline bool Terminated(const char (&value)[N])
    {
        return std::memchr(value, '\0', N) != nullptr;
    }

    template <typename T>
    inline T Read(const char* payload)
    {
        T value;
        std::memcpy(&value, payload, sizeof(value));
        return value;
    }

    inline bool ValidClientPayload(PacketType type, const char* payload)
    {
        switch (type)
        {
        case PacketType::C2S_Login:
        {
            const auto value = Read<C2S_Login>(payload);
            return Terminated(value.username) && Terminated(value.password);
        }
        case PacketType::C2S_Register:
        {
            const auto value = Read<C2S_Register>(payload);
            return Terminated(value.username) && Terminated(value.password) && Terminated(value.email);
        }
        case PacketType::C2S_CreateCharacter:
        {
            const auto value = Read<C2S_CreateCharacter>(payload);
            return Terminated(value.name) && value.characterClass <= 3;
        }
        case PacketType::C2S_Move:
        {
            const auto value = Read<C2S_Move>(payload);
            return std::isfinite(value.x) && std::isfinite(value.y) && value.direction <= 3;
        }
        case PacketType::C2S_UseSkill:
        {
            const auto value = Read<C2S_UseSkill>(payload);
            return std::isfinite(value.targetX) && std::isfinite(value.targetY);
        }
        case PacketType::C2S_Chat:
        {
            const auto value = Read<C2S_Chat>(payload);
            return Terminated(value.message) && value.channel <= 3; // System is server-only.
        }
        case PacketType::C2S_GuildCreate:
            return Terminated(Read<C2S_GuildCreate>(payload).guildName);
        case PacketType::C2S_GuildChat:
            return Terminated(Read<C2S_GuildChat>(payload).message);
        case PacketType::C2S_EnterDungeon:
            return Read<C2S_EnterDungeon>(payload).dungeonType <= 3;
        default: return true;
        }
    }

    inline FrameStatus InspectClientPacket(const char* bytes, std::size_t available, PacketHeader& header)
    {
        if (available < sizeof(PacketHeader)) return FrameStatus::Incomplete;
        std::memcpy(&header, bytes, sizeof(header));
        std::size_t expected = 0;
        // Validate immediately, before waiting for an attacker-supplied body size.
        if (!ExpectedClientPayloadSize(header.type, expected) || header.size != expected)
            return FrameStatus::Invalid;
        if (available - sizeof(PacketHeader) < expected) return FrameStatus::Incomplete;
        return ValidClientPayload(header.type, bytes + sizeof(PacketHeader))
            ? FrameStatus::Ready : FrameStatus::Invalid;
    }

    enum class SendStatus { Sent, WouldBlock, Fatal };
    struct SendAttempt
    {
        SendStatus status;
        std::size_t bytes;
    };

    // Sender accepts a byte range and returns a normalized socket result. Retain
    // partial progress and the current front packet across non-blocking retries.
    template <typename Sender>
    inline bool FlushSendQueue(std::queue<std::vector<char>>& queue, std::size_t& offset, Sender sender,
        std::size_t* allocatedBytes = nullptr)
    {
        while (!queue.empty())
        {
            const auto& buffer = queue.front();
            if (offset > buffer.size()) return false;
            if (offset == buffer.size())
            {
                if (allocatedBytes)
                {
                    if (*allocatedBytes < buffer.size()) return false;
                    *allocatedBytes -= buffer.size();
                }
                queue.pop();
                offset = 0;
                continue;
            }
            const auto remaining = buffer.size() - offset;
            const auto result = sender(buffer.data() + offset, remaining);
            if (result.status == SendStatus::WouldBlock) return true;
            if (result.status != SendStatus::Sent || result.bytes == 0 || result.bytes > remaining)
                return false;
            offset += result.bytes;
        }
        return true;
    }
}

// Resource policies are portable so timeout and budget boundaries are tested
// without a live socket or access to game/player state.
namespace NetworkPolicy
{
    constexpr std::size_t MaxQueuedSendBytes = 1024 * 1024;
    constexpr uint64_t LoginTimeoutMs = 30000;
    constexpr uint64_t IdleTimeoutMs = 30000;
    constexpr uint64_t PartialFrameTimeoutMs = 10000;

    inline bool CanAcceptSession(std::size_t current, std::size_t maximum)
    {
        return current < maximum;
    }

    inline bool TryReserveBytes(std::size_t& allocated, std::size_t requested, std::size_t maximum)
    {
        if (allocated > maximum || requested > maximum - allocated) return false;
        allocated += requested;
        return true;
    }

    inline bool DeadlineElapsed(uint64_t now, uint64_t startedAt, uint64_t duration)
    {
        return now >= startedAt && now - startedAt >= duration;
    }

    inline bool ConnectionExpired(uint64_t now, uint64_t acceptedAt, uint64_t lastValidPacket,
        bool authenticated, bool hasPartialFrame, uint64_t partialStartedAt)
    {
        return (!authenticated && DeadlineElapsed(now, acceptedAt, LoginTimeoutMs))
            || DeadlineElapsed(now, lastValidPacket, IdleTimeoutMs)
            || (hasPartialFrame && DeadlineElapsed(now, partialStartedAt, PartialFrameTimeoutMs));
    }
}
