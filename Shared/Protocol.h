#pragma once

#include <cstdint>

#pragma pack(push, 1)

enum class PacketType : uint16_t
{
    C2S_Login = 1,
    C2S_Register,
    C2S_CreateCharacter,
    C2S_Move,
    C2S_Attack,
    C2S_UseSkill,
    C2S_UseItem,
    C2S_EquipItem,
    C2S_Chat,
    C2S_PickupItem,
    C2S_EnterDungeon,
    C2S_GuildCreate,
    C2S_GuildJoin,
    C2S_GuildLeave,
    C2S_GuildInvite,
    C2S_GuildKick,
    C2S_GuildChat,
    C2S_Leaderboard,
    C2S_Heartbeat,
    C2S_Logout,

    S2C_LoginResult = 1001,
    S2C_RegisterResult,
    S2C_CharacterCreated,
    S2C_MapData,
    S2C_PlayerEnter,
    S2C_PlayerLeave,
    S2C_PlayerMove,
    S2C_PlayerUpdate,
    S2C_MonsterSpawn,
    S2C_MonsterDie,
    S2C_MonsterAttack,
    S2C_DamageResult,
    S2C_LevelUp,
    S2C_ExpUpdate,
    S2C_ItemDrop,
    S2C_ItemPickup,
    S2C_InventoryUpdate,
    S2C_EquipUpdate,
    S2C_ChatMessage,
    S2C_GuildInfo,
    S2C_GuildMemberUpdate,
    S2C_GuildChat,
    S2C_LeaderboardData,
    S2C_DungeonEnter,
    S2C_DungeonClear,
    S2C_Error,
    S2C_HeartbeatAck
};

struct PacketHeader
{
    PacketType type;
    uint32_t size;
};

struct C2S_Login
{
    char username[32];
    char password[32];
};

struct C2S_Register
{
    char username[32];
    char password[32];
    char email[64];
};

struct C2S_CreateCharacter
{
    char name[32];
    uint8_t characterClass;
};

struct C2S_Move
{
    float x;
    float y;
    uint8_t direction;
};

struct C2S_Attack
{
    uint32_t targetId;
};

struct C2S_UseSkill
{
    uint32_t skillId;
    uint32_t targetId;
    float targetX;
    float targetY;
};

struct C2S_UseItem
{
    uint32_t itemId;
    uint32_t targetId;
};

struct C2S_EquipItem
{
    uint32_t itemId;
};

struct C2S_Chat
{
    uint8_t channel;
    char message[256];
    uint32_t targetId;
};

struct C2S_PickupItem
{
    uint32_t itemEntityId;
};

struct C2S_EnterDungeon
{
    uint8_t dungeonType;
};

struct C2S_GuildCreate
{
    char guildName[32];
};

struct C2S_GuildJoin
{
    uint32_t guildId;
};

struct C2S_GuildInvite
{
    uint32_t targetId;
};

struct C2S_GuildKick
{
    uint32_t targetId;
};

struct C2S_GuildChat
{
    char message[256];
};

struct S2C_LoginResult
{
    uint8_t success;
    uint32_t accountId;
    char message[64];
};

struct S2C_MapData
{
    uint32_t mapId;
    uint32_t width;
    uint32_t height;
    uint32_t tileCount;
};

struct S2C_CharacterCreated
{
    uint32_t playerId;
};

struct S2C_PlayerEnter
{
    uint32_t playerId;
    char name[32];
    uint8_t characterClass;
    uint16_t level;
    float x;
    float y;
    uint32_t guildId;
    char guildName[32];
};

struct S2C_PlayerLeave
{
    uint32_t playerId;
};

struct S2C_PlayerMove
{
    uint32_t playerId;
    float x;
    float y;
    uint8_t direction;
};

struct S2C_PlayerUpdate
{
    uint32_t playerId;
    uint16_t level;
    int32_t hp;
    int32_t maxHp;
    int32_t mp;
    int32_t maxMp;
    int32_t attack;
    int32_t defense;
};

struct S2C_MonsterSpawn
{
    uint32_t monsterId;
    uint8_t monsterType;
    float x;
    float y;
    uint16_t level;
    int32_t hp;
    int32_t maxHp;
};

struct S2C_MonsterDie
{
    uint32_t monsterId;
    uint32_t killerId;
    uint32_t expReward;
    uint32_t goldReward;
};

struct S2C_DamageResult
{
    uint32_t attackerId;
    uint32_t targetId;
    int32_t damage;
    bool isCritical;
    bool isSkill;
};

struct S2C_LevelUp
{
    uint32_t playerId;
    uint16_t newLevel;
    int32_t newMaxHp;
    int32_t newMaxMp;
    int32_t newAttack;
    int32_t newDefense;
};

struct S2C_ExpUpdate
{
    uint32_t currentExp;
    uint32_t requiredExp;
    uint32_t level;
};

struct S2C_ItemDrop
{
    uint32_t itemEntityId;
    uint32_t itemId;
    char itemName[32];
    uint8_t rarity;
    float x;
    float y;
};

struct S2C_ItemPickup
{
    uint32_t itemEntityId;
    uint32_t playerId;
};

struct S2C_InventoryUpdate
{
    uint32_t slotIndex;
    uint32_t itemId;
    char itemName[32];
    uint8_t rarity;
    uint8_t itemType;
    uint32_t quantity;
};

struct S2C_EquipUpdate
{
    uint32_t playerId;
    uint8_t slotIndex;
    uint32_t itemId;
    char itemName[32];
};

struct S2C_ChatMessage
{
    uint8_t channel;
    uint32_t senderId;
    char senderName[32];
    char message[256];
};

struct S2C_GuildInfo
{
    uint32_t guildId;
    char guildName[32];
    uint32_t masterId;
    char masterName[32];
    uint32_t memberCount;
    uint32_t maxMembers;
    uint16_t level;
    uint32_t exp;
};

struct S2C_GuildMemberUpdate
{
    uint32_t guildId;
    uint8_t action;
    uint32_t memberId;
    char memberName[32];
    uint8_t rank;
};

struct S2C_GuildChat
{
    uint32_t senderId;
    char senderName[32];
    char message[256];
};

struct LeaderboardEntry
{
    uint32_t playerId;
    char name[32];
    uint16_t level;
    uint32_t exp;
    char guildName[32];
};

struct S2C_LeaderboardData
{
    uint32_t entryCount;
};

struct S2C_Error
{
    uint32_t errorCode;
    char message[128];
};

struct ItemData
{
    uint32_t id;
    char name[32];
    uint8_t type;
    uint8_t rarity;
    int32_t attackBonus;
    int32_t defenseBonus;
    int32_t hpBonus;
    int32_t mpBonus;
    uint32_t price;
};

struct SkillData
{
    uint32_t id;
    char name[32];
    uint8_t type;
    uint32_t mpCost;
    uint32_t cooldown;
    int32_t damageMultiplier;
    float range;
};

#pragma pack(pop)
