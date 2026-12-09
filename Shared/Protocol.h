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
    C2S_GuildSetRank = 21,
    C2S_GuildTransferLeader = 22,
    C2S_SocialReceipt = 23,
    C2S_SocialCapabilities = 24,
    C2S_SocialPublish = 25,
    C2S_MotionCapabilities = 26,
    C2S_MoveInput = 27,
    C2S_ActionV1 = 28,
    C2S_TimeSync = 29,
    C2S_UsePortal = 30,
    C2S_ClaimTransfer = 31,
    C2S_PortalCapabilities = 32,
    C2S_FinalizeTransfer = 33,
    C2S_Respawn = 34, // empty body, like Logout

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
    S2C_HeartbeatAck,
    S2C_SocialDelivery = 1028,
    S2C_SocialReady = 1029,
    S2C_MotionReady = 1030,
    S2C_SelfAck = 1031,
    S2C_WorldSnapshot = 1032,
    S2C_ActionResult = 1033,
    S2C_CombatEvent = 1034,
    S2C_TimeSync = 1035,
    S2C_MapTransfer = 1036,
    S2C_WrongMapHint = 1037,
    S2C_TransferResult = 1038,
    S2C_PlayerRespawn = 1039,
    S2C_ItemLeave = 1040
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

// Portal v1. Secrets are binary; never include them in logs. Syntax validation
// grants no account/character, world or transport authority.
struct C2S_UsePortal { uint32_t portalId; };
struct C2S_ClaimTransfer { uint8_t ticket[32],attemptId[16]; };
struct C2S_PortalCapabilities { uint16_t version; };
struct C2S_FinalizeTransfer { uint8_t transferId[16],attemptId[16]; };
struct S2C_MapTransfer {
    uint16_t version;
    uint8_t transferId[16];
    uint64_t world;
    uint32_t map;
    uint64_t region;
    uint8_t ticket[32];
    uint32_t remainingMs;
};
struct S2C_WrongMapHint { uint64_t world; uint32_t map; uint64_t region; };
enum class TransferStatus : uint16_t {
    Claimed = 0, Complete = 1, RetryLater = 2, Invalid = 3,
    Expired = 4, Consumed = 5, Refused = 6
};
struct S2C_TransferResult {
    uint16_t status;
    uint8_t transferId[16],attemptId[16];
    uint32_t sessionId,retryAfterMs;
};
struct S2C_PlayerRespawn {
    uint32_t playerId;
    float x,y;
    int32_t hp,maxHp,mp,maxMp;
};
static_assert(sizeof(C2S_UsePortal) == 4 && sizeof(C2S_ClaimTransfer) == 48 &&
    sizeof(C2S_PortalCapabilities) == 2 && sizeof(C2S_FinalizeTransfer) == 32,"portal request wire sizes");
static_assert(sizeof(S2C_MapTransfer) == 74 && sizeof(S2C_WrongMapHint) == 20 &&
    sizeof(S2C_TransferResult) == 42 && sizeof(S2C_PlayerRespawn) == 28,"portal and respawn reply wire sizes");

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

// Opt-in motion protocol. Legacy movement/action packets keep their layout.
struct C2S_MotionCapabilities { uint16_t version; };
struct C2S_MoveInput
{
    uint32_t seq;
    float x,y;
    uint8_t direction;
    uint16_t clientTimeMs; // presentation/diagnostics only; never earns movement credit
};
struct C2S_ActionV1
{
    uint32_t castSeq;
    uint8_t kind; // 1 attack, 2 skill
    uint32_t skillId,targetId;
    float tx,ty;
};
struct C2S_TimeSync { uint32_t clientTimeMs; };

struct S2C_MotionReady
{
    uint16_t version,tickHz;
    uint32_t serverTick,serverTimeMs;
};
struct S2C_SelfAck
{
    uint32_t ackSeq,serverTick;
    float x,y;
    uint8_t flags; // bit0 clamped, bit1 rejected
};
struct S2C_WorldSnapshot
{
    uint32_t serverTick;
    uint16_t count;
    uint8_t flags; // bit0 full AOI keyframe
    uint16_t partIndex,partCount; // <=64 parts, <=200 entities/part; assemble keyframes before applying
};
struct MotionEntity
{
    uint32_t id;
    uint8_t kind; // 1 player, 2 monster (separate ID namespaces)
    int32_t qx,qy; // coordinates *64
    uint8_t direction,state; // direction 0..3; state 0 idle,1 move,2 attack,3 dead
};
struct S2C_ActionResult
{
    uint32_t castSeq;
    uint8_t result; // 0 ok,1 cooldown,2 range,3 MP,4 target,5 dead,6 unknown
    uint32_t serverTick;
    uint16_t cooldownRemainMs;
};
struct S2C_CombatEvent
{
    uint32_t serverTick,attackerId,targetId;
    int32_t damage;
    uint8_t flags; // bit0 critical, bit1 skill
    int32_t targetHp;
};
struct S2C_TimeSync { uint32_t clientTimeMs,serverTick,serverTimeMs; };
static_assert(sizeof(C2S_MoveInput) == 15 && sizeof(C2S_ActionV1) == 21, "motion input wire sizes");
static_assert(sizeof(S2C_MotionReady) == 12 && sizeof(S2C_SelfAck) == 17, "motion acknowledgement wire sizes");
static_assert(sizeof(S2C_WorldSnapshot) == 11 && sizeof(MotionEntity) == 15, "multipart motion snapshot wire sizes");
static_assert(sizeof(S2C_ActionResult) == 11 && sizeof(S2C_CombatEvent) == 21, "motion action wire sizes");
static_assert(sizeof(C2S_TimeSync) == 4 && sizeof(S2C_TimeSync) == 12, "time sync wire sizes");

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

struct C2S_SocialCapabilities { uint16_t version; }; // version 1 enables reliable social delivery
struct C2S_SocialReceipt
{
    uint64_t world, recipientCharacter, serverHi, serverLo, recipientSeq;
};
struct C2S_SocialPublish
{
    uint8_t scope; // Whisper=1, Guild=2; no client-selected sender/guild identity
    char targetName[32]; // Whisper character name; all zero for Guild
    uint16_t textLength;
    char text[512]; // UTF-8; remaining bytes must be zero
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

// IDs follow S2C_GuildMemberUpdate.memberId: online session IDs, not DB IDs.
// The server resolves the current target character and authorizes the actor.
struct C2S_GuildSetRank
{
    uint32_t memberId;
    uint8_t rank; // 0 = Member, 1 = Officer; leadership uses TransferLeader.
};

struct C2S_GuildTransferLeader
{
    uint32_t newLeaderId;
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

// Visibility removal only: does not imply pickup, expiry or inventory credit.
// A later ItemDrop for the same entity restores its visible metadata.
struct S2C_ItemLeave
{
    uint32_t itemEntityId;
};

static_assert(sizeof(S2C_ItemLeave) == 4, "ItemLeave wire body must remain 4 bytes");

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

struct S2C_SocialDelivery
{
    uint64_t world, recipientCharacter, senderCharacter, serverHi, serverLo, recipientSeq;
    uint8_t scope; // Whisper=1, Guild=2
    uint64_t target;
    char senderName[32];
    uint16_t textLength;
    char text[512];
};
struct S2C_SocialReady
{
    uint16_t version; // 1: opted in; 0: Social bridge unavailable (legacy chat remains)
    uint64_t world, character;
};
static_assert(sizeof(C2S_SocialCapabilities) == 2, "social capabilities wire size");
static_assert(sizeof(C2S_SocialReceipt) == 40, "social receipt wire size");
static_assert(sizeof(C2S_SocialPublish) == 547, "social publish wire size");
static_assert(sizeof(S2C_SocialDelivery) == 603, "social delivery wire size");
static_assert(sizeof(S2C_SocialReady) == 18, "social ready wire size");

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
