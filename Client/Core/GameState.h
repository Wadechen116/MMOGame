#pragma once

#include <Protocol.h>
#include <GameTypes.h>
#include <Constants.h>
#include <SocialInbox.h>
#include <string>
#include <vector>
#include <unordered_map>

struct ClientPlayer
{
    uint32_t id;
    char name[MAX_NAME_LENGTH];
    CharacterClass characterClass;
    uint16_t level;
    float x;
    float y;
    int32_t hp;
    int32_t maxHp;
    int32_t mp;
    int32_t maxMp;
    int32_t attack;
    int32_t defense;
    uint32_t exp;
    uint32_t requiredExp;
    uint32_t gold;
    uint32_t guildId;
    char guildName[MAX_NAME_LENGTH];
    int animFrame;
    uint64_t lastMoveTime;

    ClientPlayer()
        : id(0), characterClass(CharacterClass::Warrior), level(1)
        , x(50), y(50), hp(100), maxHp(100), mp(50), maxMp(50)
        , attack(10), defense(5), exp(0), requiredExp(100)
        , gold(0), guildId(0), animFrame(0), lastMoveTime(0)
    {
        ZeroMemory(name, sizeof(name));
        ZeroMemory(guildName, sizeof(guildName));
    }
};

struct ClientMonster
{
    uint32_t id;
    MonsterType type;
    float x;
    float y;
    uint16_t level;
    int32_t hp;
    int32_t maxHp;
    int animFrame;
    uint64_t lastHitTime;

    ClientMonster()
        : id(0), type(MonsterType::Slime), x(0), y(0)
        , level(1), hp(50), maxHp(50), animFrame(0), lastHitTime(0)
    {}
};

struct ClientItem
{
    uint32_t entityId;
    uint32_t itemId;
    char name[MAX_NAME_LENGTH];
    uint8_t rarity;
    float x;
    float y;

    ClientItem() : entityId(0), itemId(0), rarity(0), x(0), y(0)
    {
        ZeroMemory(name, sizeof(name));
    }
};

struct ChatMessage
{
    ChatChannel channel;
    uint32_t senderId;
    char senderName[MAX_NAME_LENGTH];
    char message[MAX_CHAT_LENGTH];
    uint64_t timestamp;

    ChatMessage() : channel(ChatChannel::Normal), senderId(0), timestamp(0)
    {
        ZeroMemory(senderName, sizeof(senderName));
        ZeroMemory(message, sizeof(message));
    }
};

struct InventoryItem
{
    uint32_t itemId;
    char name[MAX_NAME_LENGTH];
    uint8_t rarity;
    uint8_t type;
    uint32_t quantity;
    int32_t attackBonus;
    int32_t defenseBonus;

    InventoryItem() : itemId(0), rarity(0), type(0), quantity(0)
        , attackBonus(0), defenseBonus(0)
    {
        ZeroMemory(name, sizeof(name));
    }
};

struct EquippedItem
{
    uint32_t itemId;
    char name[MAX_NAME_LENGTH];

    EquippedItem() : itemId(0)
    {
        ZeroMemory(name, sizeof(name));
    }
};

struct GuildMemberInfo
{
    uint32_t playerId;
    char name[MAX_NAME_LENGTH];
    GuildRank rank;
    uint16_t level;
    bool isOnline;

    GuildMemberInfo() : playerId(0), rank(GuildRank::Member), level(1), isOnline(false)
    {
        ZeroMemory(name, sizeof(name));
    }
};

struct GuildInfo
{
    uint32_t id;
    char name[MAX_NAME_LENGTH];
    uint32_t masterId;
    char masterName[MAX_NAME_LENGTH];
    uint32_t memberCount;
    uint32_t maxMembers;
    uint16_t level;
    uint32_t exp;
    std::vector<GuildMemberInfo> members;

    GuildInfo() : id(0), masterId(0), memberCount(0), maxMembers(MAX_GUILD_MEMBERS)
        , level(1), exp(0)
    {
        ZeroMemory(name, sizeof(name));
        ZeroMemory(masterName, sizeof(masterName));
    }
};

class GameState
{
public:
    static GameState& GetInstance()
    {
        static GameState instance;
        return instance;
    }

    ClientPlayer localPlayer;
    std::unordered_map<uint32_t, ClientPlayer> remotePlayers;
    std::unordered_map<uint32_t, ClientMonster> monsters;
    std::unordered_map<uint32_t, ClientItem> droppedItems;
    std::vector<ChatMessage> chatMessages;
    std::vector<InventoryItem> inventory;
    std::vector<EquippedItem> equipment;
    GuildInfo guild;
    std::vector<LeaderboardEntry> leaderboard;
    std::vector<uint8_t> mapTiles;
    uint32_t mapWidth;
    uint32_t mapHeight;
    uint32_t sessionId;
    bool isLoggedIn;
    bool isInGame;
    bool loginResponseReceived;
    bool loginSuccess;
    bool characterCreated;
    bool socialReady = false;
    uint64_t socialWorld = 0, socialCharacter = 0;
    SocialInbox socialInbox;
    char lastErrorMessage[128];

    GameState()
        : mapWidth(MAP_WIDTH), mapHeight(MAP_HEIGHT)
        , sessionId(0), isLoggedIn(false), isInGame(false)
        , loginResponseReceived(false), loginSuccess(false), characterCreated(false)
    {
        ZeroMemory(lastErrorMessage, sizeof(lastErrorMessage));
        mapTiles.resize(MAP_WIDTH * MAP_HEIGHT, (uint8_t)TileType::Grass);
        inventory.resize(MAX_INVENTORY_SLOTS);
        equipment.resize(MAX_EQUIP_SLOTS);
    }

    void Reset()
    {
        localPlayer = ClientPlayer();
        remotePlayers.clear();
        monsters.clear();
        droppedItems.clear();
        chatMessages.clear();
        guild = GuildInfo();
        leaderboard.clear();
        isLoggedIn = false;
        isInGame = false;
        socialReady = false; socialWorld = socialCharacter = 0;
        inventory.assign(MAX_INVENTORY_SLOTS, InventoryItem());
        equipment.assign(MAX_EQUIP_SLOTS, EquippedItem());
    }

    void AddChatMessage(ChatChannel channel, uint32_t senderId, const CString& senderName, const CString& message)
    {
        ChatMessage msg;
        msg.channel = channel;
        msg.senderId = senderId;
        CW2A sn(senderName);
        strncpy_s(msg.senderName, sn, sizeof(msg.senderName) - 1);
        CW2A m(message);
        strncpy_s(msg.message, m, sizeof(msg.message) - 1);
        msg.timestamp = GetTickCount64();
        chatMessages.push_back(msg);

        while (chatMessages.size() > 100)
        {
            chatMessages.erase(chatMessages.begin());
        }
    }
};
