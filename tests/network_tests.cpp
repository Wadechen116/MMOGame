#include "PacketValidation.h"
#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <string>

#define CHECK(condition) do { if (!(condition)) { \
    std::cerr << "FAILED line " << __LINE__ << ": " #condition "\n"; std::exit(1); } } while (false)

using namespace PacketValidation;

static std::vector<char> Frame(PacketType type, const void* payload, std::size_t size)
{
    PacketHeader header{ type, static_cast<uint32_t>(size) };
    std::vector<char> bytes(sizeof(header) + size);
    std::memcpy(bytes.data(), &header, sizeof(header));
    if (size) std::memcpy(bytes.data() + sizeof(header), payload, size);
    return bytes;
}

template <typename T>
static FrameStatus Inspect(PacketType type, const T& value)
{
    const auto frame = Frame(type, &value, sizeof(value));
    PacketHeader header{};
    return InspectClientPacket(frame.data(), frame.size(), header);
}

static void TestFraming()
{
    C2S_Login login{};
    std::memcpy(login.username, "tester", sizeof("tester"));
    std::memcpy(login.password, "password", sizeof("password"));
    const auto loginBytes = Frame(PacketType::C2S_Login, &login, sizeof(login));
    PacketHeader header{};
    for (std::size_t length = 0; length < loginBytes.size(); ++length)
        CHECK(InspectClientPacket(loginBytes.data(), length, header) == FrameStatus::Incomplete);
    CHECK(InspectClientPacket(loginBytes.data(), loginBytes.size(), header) == FrameStatus::Ready);
    CHECK(header.size == sizeof(login));

    const auto heartbeat = Frame(PacketType::C2S_Heartbeat, "\1", 1);
    const auto logout = Frame(PacketType::C2S_Logout, nullptr, 0);
    auto stream = loginBytes;
    stream.insert(stream.end(), heartbeat.begin(), heartbeat.end());
    stream.insert(stream.end(), logout.begin(), logout.end());
    // Deliver one byte at a time and consume complete frames, as TCP may do.
    std::vector<char> received;
    std::vector<PacketType> types;
    for (const auto byte : stream)
    {
        received.push_back(byte);
        while (InspectClientPacket(received.data(), received.size(), header) == FrameStatus::Ready)
        {
            types.push_back(header.type);
            received.erase(received.begin(), received.begin() + sizeof(header) + header.size);
        }
    }
    CHECK(received.empty());
    CHECK(types.size() == 3);
    CHECK(types[0] == PacketType::C2S_Login && types[1] == PacketType::C2S_Heartbeat && types[2] == PacketType::C2S_Logout);

    std::size_t consumed = 0;
    std::size_t count = 0;
    while (consumed < stream.size())
    {
        CHECK(InspectClientPacket(stream.data() + consumed, stream.size() - consumed, header) == FrameStatus::Ready);
        consumed += sizeof(header) + header.size;
        ++count;
    }
    CHECK(count == 3);

    const PacketHeader malformed[] = {
        { PacketType::C2S_Login, 0 },
        { PacketType::C2S_Login, sizeof(C2S_Login) - 1 },
        { PacketType::C2S_Login, sizeof(C2S_Login) + 1 },
        { PacketType::C2S_Login, UINT32_MAX },
        { PacketType::S2C_LoginResult, sizeof(S2C_LoginResult) },
        { static_cast<PacketType>(65535), 0 },
        { PacketType::C2S_Logout, 1 },
        { PacketType::C2S_Heartbeat, 0 }
    };
    for (const auto& invalid : malformed)
        CHECK(InspectClientPacket(reinterpret_cast<const char*>(&invalid), sizeof(invalid), header) == FrameStatus::Invalid);

    // Verify every existing C2S packet has a recognized, valid zero-initialized payload.
    for (unsigned type = 1; type <= static_cast<unsigned>(PacketType::C2S_Logout); ++type)
    {
        std::size_t expected = 0;
        CHECK(ExpectedClientPayloadSize(static_cast<PacketType>(type), expected));
        std::vector<char> payload(expected, 0);
        const auto bytes = Frame(static_cast<PacketType>(type), payload.data(), expected);
        CHECK(InspectClientPacket(bytes.data(), bytes.size(), header) == FrameStatus::Ready);
    }
}

static void TestPayloadValidation()
{
    C2S_Login login{};
    std::memset(login.username, 'x', sizeof(login.username));
    CHECK(Inspect(PacketType::C2S_Login, login) == FrameStatus::Invalid);
    login.username[31] = '\0';
    CHECK(Inspect(PacketType::C2S_Login, login) == FrameStatus::Ready);
    std::memset(login.password, 'x', sizeof(login.password));
    CHECK(Inspect(PacketType::C2S_Login, login) == FrameStatus::Invalid);

    C2S_Register reg{};
    std::memset(reg.email, 'x', sizeof(reg.email));
    CHECK(Inspect(PacketType::C2S_Register, reg) == FrameStatus::Invalid);
    C2S_GuildCreate guild{};
    std::memset(guild.guildName, 'x', sizeof(guild.guildName));
    CHECK(Inspect(PacketType::C2S_GuildCreate, guild) == FrameStatus::Invalid);
    C2S_GuildChat guildChat{};
    std::memset(guildChat.message, 'x', sizeof(guildChat.message));
    CHECK(Inspect(PacketType::C2S_GuildChat, guildChat) == FrameStatus::Invalid);
    C2S_Chat chat{};
    std::memset(chat.message, 'x', sizeof(chat.message));
    CHECK(Inspect(PacketType::C2S_Chat, chat) == FrameStatus::Invalid);
    chat.message[255] = 0;
    chat.channel = 4;
    CHECK(Inspect(PacketType::C2S_Chat, chat) == FrameStatus::Invalid);
    chat.channel = 3;
    CHECK(Inspect(PacketType::C2S_Chat, chat) == FrameStatus::Ready);

    C2S_CreateCharacter character{};
    character.characterClass = 4;
    CHECK(Inspect(PacketType::C2S_CreateCharacter, character) == FrameStatus::Invalid);
    character.characterClass = 3;
    CHECK(Inspect(PacketType::C2S_CreateCharacter, character) == FrameStatus::Ready);
    std::memset(character.name, 'x', sizeof(character.name));
    CHECK(Inspect(PacketType::C2S_CreateCharacter, character) == FrameStatus::Invalid);

    C2S_Move move{ 1.0f, 2.0f, 0 };
    CHECK(Inspect(PacketType::C2S_Move, move) == FrameStatus::Ready);
    move.direction = 4;
    CHECK(Inspect(PacketType::C2S_Move, move) == FrameStatus::Invalid);
    move.direction = 0;
    move.x = std::numeric_limits<float>::quiet_NaN();
    CHECK(Inspect(PacketType::C2S_Move, move) == FrameStatus::Invalid);
    move.x = 0;
    move.y = std::numeric_limits<float>::infinity();
    CHECK(Inspect(PacketType::C2S_Move, move) == FrameStatus::Invalid);
    C2S_UseSkill skill{};
    skill.targetX = -std::numeric_limits<float>::infinity();
    CHECK(Inspect(PacketType::C2S_UseSkill, skill) == FrameStatus::Invalid);
    skill.targetX = 0;
    skill.targetY = std::numeric_limits<float>::quiet_NaN();
    CHECK(Inspect(PacketType::C2S_UseSkill, skill) == FrameStatus::Invalid);
}

static void TestGuildAdministration()
{
    // Append C2S codes without changing any existing packet's numeric value.
    static_assert(static_cast<uint16_t>(PacketType::C2S_GuildCreate) == 12);
    static_assert(static_cast<uint16_t>(PacketType::C2S_Heartbeat) == 19);
    static_assert(static_cast<uint16_t>(PacketType::C2S_Logout) == 20);
    static_assert(static_cast<uint16_t>(PacketType::C2S_GuildSetRank) == 21);
    static_assert(static_cast<uint16_t>(PacketType::C2S_GuildTransferLeader) == 22);
    static_assert(static_cast<uint16_t>(PacketType::S2C_LoginResult) == 1001);
    static_assert(static_cast<uint16_t>(PacketType::S2C_HeartbeatAck) == 1027);
    static_assert(sizeof(PacketHeader) == 6);
    static_assert(sizeof(C2S_GuildSetRank) == 5);
    static_assert(sizeof(C2S_GuildTransferLeader) == 4);
    static_assert(offsetof(C2S_GuildSetRank, rank) == 4);

    C2S_GuildSetRank rank{1, 0};
    CHECK(Inspect(PacketType::C2S_GuildSetRank, rank) == FrameStatus::Ready);
    rank.rank = 1;
    CHECK(Inspect(PacketType::C2S_GuildSetRank, rank) == FrameStatus::Ready);
    rank.memberId = UINT32_MAX; // Valid wire ID; existence/permissions are Core decisions.
    CHECK(Inspect(PacketType::C2S_GuildSetRank, rank) == FrameStatus::Ready);
    for (const uint8_t invalid : {uint8_t{2}, uint8_t{3}, uint8_t{255}})
    {
        rank.rank = invalid;
        CHECK(Inspect(PacketType::C2S_GuildSetRank, rank) == FrameStatus::Invalid);
    }
    rank = {0, 0};
    CHECK(Inspect(PacketType::C2S_GuildSetRank, rank) == FrameStatus::Invalid);
    rank = {1, 1};
    C2S_GuildTransferLeader transfer{1};
    CHECK(Inspect(PacketType::C2S_GuildTransferLeader, transfer) == FrameStatus::Ready);
    transfer.newLeaderId = UINT32_MAX;
    CHECK(Inspect(PacketType::C2S_GuildTransferLeader, transfer) == FrameStatus::Ready);
    transfer.newLeaderId = 0;
    CHECK(Inspect(PacketType::C2S_GuildTransferLeader, transfer) == FrameStatus::Invalid);
    transfer.newLeaderId = 1;

    const std::vector<char> frames[] = {
        Frame(PacketType::C2S_GuildSetRank, &rank, sizeof(rank)),
        Frame(PacketType::C2S_GuildTransferLeader, &transfer, sizeof(transfer))
    };
    for (const auto& frame : frames)
    {
        PacketHeader header{};
        for (std::size_t size = 0; size < frame.size(); ++size)
            CHECK(InspectClientPacket(frame.data(), size, header) == FrameStatus::Incomplete);
        CHECK(InspectClientPacket(frame.data(), frame.size(), header) == FrameStatus::Ready);
        std::memcpy(&header, frame.data(), sizeof(header));
        const uint32_t exactSize = header.size;
        for (const uint32_t size : {uint32_t{0}, exactSize - 1, exactSize + 1, UINT32_MAX})
        {
            header.size = size;
            PacketHeader inspected{};
            CHECK(InspectClientPacket(reinterpret_cast<const char*>(&header), sizeof(header), inspected)
                == FrameStatus::Invalid);
        }
    }

    auto joined = frames[0];
    joined.insert(joined.end(), frames[1].begin(), frames[1].end());
    joined.insert(joined.end(), frames[0].begin(), frames[0].end());
    std::size_t offset = 0;
    const PacketType expected[] = {PacketType::C2S_GuildSetRank, PacketType::C2S_GuildTransferLeader,
                                 PacketType::C2S_GuildSetRank};
    for (const auto type : expected)
    {
        PacketHeader header{};
        CHECK(InspectClientPacket(joined.data() + offset, joined.size() - offset, header) == FrameStatus::Ready);
        CHECK(header.type == type);
        offset += sizeof(header) + header.size;
    }
    CHECK(offset == joined.size());
}

static void TestResourcePolicies()
{
    CHECK(NetworkPolicy::CanAcceptSession(999, 1000));
    CHECK(!NetworkPolicy::CanAcceptSession(1000, 1000));
    CHECK(!NetworkPolicy::CanAcceptSession(1001, 1000));
    CHECK(!NetworkPolicy::CanAcceptSession(0, 0));

    std::size_t allocated = 0;
    const auto cap = NetworkPolicy::MaxQueuedSendBytes;
    CHECK(NetworkPolicy::TryReserveBytes(allocated, cap - 1, cap));
    CHECK(NetworkPolicy::TryReserveBytes(allocated, 1, cap));
    CHECK(allocated == cap);
    CHECK(!NetworkPolicy::TryReserveBytes(allocated, 1, cap));
    CHECK(allocated == cap);
    CHECK(!NetworkPolicy::TryReserveBytes(allocated, (std::numeric_limits<std::size_t>::max)(), cap));
    CHECK(allocated == cap);
    allocated = cap + 1;
    CHECK(!NetworkPolicy::TryReserveBytes(allocated, 0, cap));

    // Login deadline is absolute, even if the client keeps sending heartbeats.
    CHECK(!NetworkPolicy::ConnectionExpired(29999, 0, 29999, false, false, 0));
    CHECK(NetworkPolicy::ConnectionExpired(30000, 0, 30000, false, false, 0));
    CHECK(!NetworkPolicy::ConnectionExpired(30000, 0, 30000, true, false, 0));
    CHECK(!NetworkPolicy::ConnectionExpired(59999, 0, 30000, true, false, 0));
    CHECK(NetworkPolicy::ConnectionExpired(60000, 0, 30000, true, false, 0));
    // Trickle bytes / other activity cannot reset the incomplete-frame timer.
    CHECK(!NetworkPolicy::ConnectionExpired(19999, 0, 19999, true, true, 10000));
    CHECK(NetworkPolicy::ConnectionExpired(20000, 0, 20000, true, true, 10000));
    CHECK(!NetworkPolicy::ConnectionExpired(20000, 0, 20000, true, false, 10000));
    CHECK(!NetworkPolicy::DeadlineElapsed(99, 100, 1));

    // Memory accounting releases full packet allocation only after completion.
    std::queue<std::vector<char>> queue;
    queue.push({'a', 'b', 'c', 'd'});
    queue.push({'e'});
    std::size_t offset = 0;
    allocated = 5;
    int calls = 0;
    CHECK(PacketValidation::FlushSendQueue(queue, offset,
        [&](const char*, std::size_t) -> PacketValidation::SendAttempt {
            if (++calls == 1) return {PacketValidation::SendStatus::Sent, 2};
            return {PacketValidation::SendStatus::WouldBlock, 0};
        }, &allocated));
    CHECK(allocated == 5 && offset == 2 && queue.size() == 2);
    CHECK(PacketValidation::FlushSendQueue(queue, offset,
        [&](const char*, std::size_t size) -> PacketValidation::SendAttempt {
            return {PacketValidation::SendStatus::Sent, size};
        }, &allocated));
    CHECK(allocated == 0 && offset == 0 && queue.empty());
    queue.push({'x'});
    offset = 1;
    allocated = 0;
    CHECK(!PacketValidation::FlushSendQueue(queue, offset,
        [](const char*, std::size_t size) -> PacketValidation::SendAttempt {
            return {PacketValidation::SendStatus::Sent, size};
        }, &allocated));
    CHECK(allocated == 0 && queue.size() == 1);
}

static void TestSends()
{
    std::queue<std::vector<char>> pending;
    pending.push({'a', 'b', 'c', 'd'});
    pending.push({});
    pending.push({'e', 'f'});
    std::size_t offset = 0;
    std::string transmitted;
    int attempts = 0;
    CHECK(FlushSendQueue(pending, offset, [&](const char* data, std::size_t length) -> SendAttempt {
        if (++attempts == 2) return {SendStatus::WouldBlock, 0};
        const auto count = (std::min)(length, std::size_t(2));
        transmitted.append(data, count);
        return {SendStatus::Sent, count};
    }));
    CHECK(transmitted == "ab" && offset == 2 && pending.size() == 3);
    CHECK(FlushSendQueue(pending, offset, [&](const char* data, std::size_t length) -> SendAttempt {
        transmitted.append(data, length);
        return {SendStatus::Sent, length};
    }));
    CHECK(transmitted == "abcdef" && pending.empty() && offset == 0);
    pending.push({'g'});
    CHECK(!FlushSendQueue(pending, offset, [](const char*, std::size_t) -> SendAttempt { return {SendStatus::Fatal, 0}; }));
    CHECK(!FlushSendQueue(pending, offset, [](const char*, std::size_t) -> SendAttempt { return {SendStatus::Sent, 0}; }));
    CHECK(!FlushSendQueue(pending, offset, [](const char*, std::size_t size) -> SendAttempt { return {SendStatus::Sent, size + 1}; }));
    CHECK(pending.size() == 1 && offset == 0);
}

static void TestCapacityChargedSends()
{
    std::queue<std::vector<char>> queue;
    std::vector<char> first{'a','b','c','d'}, second{'e','f'};
    first.reserve(256); second.reserve(512);
    const auto firstCapacity = first.capacity(), secondCapacity = second.capacity();
    queue.push(std::move(first)); queue.push(std::move(second));
    size_t allocated = firstCapacity + secondCapacity, offset = 0;
    int attempts = 0;
    std::string sent;
    CHECK(FlushSendQueue(queue,offset,[&](const char* bytes,size_t) -> SendAttempt {
        if (++attempts == 2) return {SendStatus::WouldBlock,0};
        sent.append(bytes,2); return {SendStatus::Sent,2};
    },&allocated,true));
    CHECK(offset == 2 && allocated == firstCapacity + secondCapacity && queue.size() == 2);
    CHECK(FlushSendQueue(queue,offset,[&](const char* bytes,size_t count) -> SendAttempt {
        sent.append(bytes,count); return {SendStatus::Sent,count};
    },&allocated,true));
    CHECK(queue.empty() && allocated == 0 && offset == 0 && sent == "abcdef");
    std::vector<char> empty; empty.reserve(128);
    allocated = empty.capacity(); queue.push(std::move(empty));
    CHECK(FlushSendQueue(queue,offset,[](const char*,size_t) -> SendAttempt {
        CHECK(false); return {SendStatus::Fatal,0};
    },&allocated,true));
    CHECK(queue.empty() && allocated == 0);
    std::vector<char> invalid{'x'}; invalid.reserve(128);
    allocated = invalid.capacity() - 1; offset = invalid.size(); queue.push(std::move(invalid));
    CHECK(!FlushSendQueue(queue,offset,[](const char*,size_t) -> SendAttempt {
        return {SendStatus::Fatal,0};
    },&allocated,true));
    CHECK(queue.size() == 1 && allocated == queue.front().capacity() - 1);
}

int main()
{
    TestFraming();
    TestPayloadValidation();
    TestGuildAdministration();
    TestSends();
    TestCapacityChargedSends();
    TestResourcePolicies();
    std::cout << "network_tests: framing, payload validation, partial sends and resource policies passed\n";
}
