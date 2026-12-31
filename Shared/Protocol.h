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
    C2S_PartyCapabilities = 35,
    C2S_PartyInvite = 36,
    C2S_PartyRespond = 37,
    C2S_PartyLeave = 38,
    C2S_PartyKick = 39,
    C2S_PartySync = 40,
    C2S_PartyCreate = 41,
    C2S_PartyDelegate = 42,
    C2S_PartyLootMode = 43,
    C2S_ClientHello = 44,
    C2S_ServerProbePong = 59, // Existing Root development codec; independent town gate.
    C2S_GuildCapabilities = 53,
    C2S_GuildInviteReply = 54,
    C2S_PartyRewardCapabilities = 52, // isolated draft, opt-in only
    // Exact DevelopmentTownV1 only. Adding identities does not admit their
    // syntax to legacy framing; bodies use TownServicesWire LE codecs.
    C2S_TownCapabilities = 80,
    C2S_TownNpcInteract = 81,
    C2S_TownNpcClose = 82,
    C2S_TownShopBuy = 83,
    C2S_TownShopSell = 84,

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
    S2C_ItemLeave = 1040,
    S2C_PartyReady = 1041,
    S2C_PartyResult = 1042,
    S2C_PartyInvite = 1043,
    S2C_PartySnapshot = 1044,
    S2C_PartyInviteClosed = 1045,
    S2C_PartyMemberVitals = 1046,
    S2C_PartyLootMode = 1047,
    S2C_HelloResult = 1048,
    S2C_HitEvent = 1049, // build-2 presentation event; never send to build 1
    // Unpublished Build2 bodies use GameplayV2Wire's explicit LE codecs.
    S2C_ExpUpdate64 = 1050,
    S2C_MonsterDie64 = 1051,
    S2C_LeaderboardEntry64 = 1052,
    S2C_MonsterSpawnV2 = 1053, // reserved, still disabled
    S2C_ServerProbePing = 1060, // Existing Root development codec; independent town gate.
    S2C_PartyRewardHint = 1054,
    S2C_PartyRewardReady = 1055,
    S2C_GuildReady = 1056,
    S2C_GuildInviteNotify = 1057,
    S2C_GuildInviteClosed = 1058,
    S2C_TownNpcSpawn = 1100,
    S2C_TownNpcDespawn = 1101,
    S2C_TownNpcDialogOpen = 1102,
    S2C_TownNpcDialogClose = 1103,
    S2C_TownShopList = 1104,
    S2C_TownServiceResult = 1105,
    S2C_TownWallet = 1106,
    S2C_TownEquipmentFull = 1107
};

enum class ClientHelloResultCode : uint8_t { Ok = 0, UpdateRequired = 1, Malformed = 2 };
// Pre-login bodies use the explicit little-endian codec in ClientReleaseRules.h.
struct C2S_ClientHello { uint32_t magic, releaseProtocolVersion, clientBuild; };
struct S2C_HelloResult { uint8_t result; uint32_t serverReleaseProtocolVersion, requiredClientBuild; };
static_assert(sizeof(C2S_ClientHello) == 12, "client release hello wire size");
static_assert(sizeof(S2C_HelloResult) == 9, "server release hello result wire size");

// Party v1: same-Map online aliases on the wire; database character ids stay in Core.
enum class PartyOperation : uint8_t {
    Invite = 1, Respond = 2, Leave = 3, Kick = 4, Sync = 5, Create = 6, Delegate = 7, LootMode = 8
};
enum class PartyLootMode : uint8_t { Basic = 0, Sequential = 1, Random = 2 };
enum class PartyResultCode : uint8_t {
    Ok = 0, InvalidTarget = 1, SelfTarget = 2, NotLeader = 3, NotMember = 4,
    TargetInParty = 5, PartyFull = 6, InvitePending = 7, NoInvite = 8, Expired = 9,
    InviteStale = 10, CapReached = 11, IdsExhausted = 12, InviteMismatch = 13,
    PartyMismatch = 14, RateLimited = 15, RequestExpired = 16, RequestConflict = 17,
    Unavailable = 18, AlreadyInParty = 19
};
enum class PartySnapshotReason : uint8_t {
    Sync = 0, MembershipChanged = 1, Left = 2, Kicked = 3, Disbanded = 4
};
enum class PartyInviteCloseReason : uint8_t {
    Accepted = 0, Declined = 1, Expired = 2, Invalidated = 3, Offline = 4
};

struct C2S_PartyCapabilities { uint16_t version; };
struct C2S_PartyInvite { uint32_t requestId, expectedPartyId, targetAlias; };
struct C2S_PartyRespond { uint32_t requestId, inviteId; uint8_t accept; };
struct C2S_PartyLeave { uint32_t requestId, expectedPartyId; };
struct C2S_PartyKick { uint32_t requestId, expectedPartyId, targetAlias; };
struct C2S_PartySync { uint32_t requestId; };
struct C2S_PartyCreate { uint32_t requestId, expectedPartyId; };
struct C2S_PartyDelegate { uint32_t requestId, expectedPartyId, targetAlias; };
// Party v3 only. Mode is authoritative only after S2C_PartyLootMode, never a local request.
struct C2S_PartyLootMode { uint32_t requestId, expectedPartyId; uint8_t mode; };
struct S2C_PartyLootMode { uint32_t partyId; uint8_t mode; }; // party 0 => Basic (cleared state)
struct S2C_PartyReady { uint16_t version; uint8_t maxMembers; uint32_t inviteTtlMs; };
struct S2C_PartyResult {
    uint32_t requestId; uint8_t operation, result; uint32_t partyId, inviteId;
};
struct S2C_PartyInvite {
    uint32_t inviteId, inviterAlias; char inviterName[32]; uint32_t partyId, expiresInMs;
};
struct PartyMember { uint32_t alias; char name[32]; };
struct S2C_PartySnapshot {
    uint32_t partyId, leaderAlias; uint8_t memberCount, reason; uint32_t subjectAlias;
    PartyMember members[7];
};
struct S2C_PartyInviteClosed { uint32_t inviteId; uint8_t reason; };
struct PartyMemberVitals {
    uint32_t alias;
    int32_t hp, hpMax, shield, shieldMax;
    uint8_t fields;
};
struct S2C_PartyMemberVitals {
    uint32_t partyId;
    uint8_t flags, count;
    PartyMemberVitals members[7];
};
static_assert(sizeof(PartyMemberVitals) == 21, "party member vitals wire size");
static_assert(sizeof(S2C_PartyMemberVitals) == 153, "seven-member party vitals wire size");
static_assert(sizeof(C2S_PartyCapabilities) == 2, "party capabilities wire size");
static_assert(sizeof(C2S_PartyInvite) == 12, "party invite wire size");
static_assert(sizeof(C2S_PartyRespond) == 9, "party respond wire size");
static_assert(sizeof(C2S_PartyLeave) == 8, "party leave wire size");
static_assert(sizeof(C2S_PartyKick) == 12, "party kick wire size");
static_assert(sizeof(C2S_PartySync) == 4, "party sync wire size");
static_assert(sizeof(C2S_PartyCreate) == 8, "party create wire size");
static_assert(sizeof(C2S_PartyDelegate) == 12, "party delegate wire size");
static_assert(sizeof(C2S_PartyLootMode) == 9, "party loot mode request wire size");
static_assert(sizeof(S2C_PartyLootMode) == 5, "party loot mode state wire size");
static_assert(sizeof(S2C_PartyReady) == 7, "party ready wire size");
static_assert(sizeof(S2C_PartyResult) == 14, "party result wire size");
static_assert(sizeof(S2C_PartyInvite) == 48, "party invitation wire size");
static_assert(sizeof(PartyMember) == 36, "party member wire size");
static_assert(sizeof(S2C_PartySnapshot) == 266, "seven-member party snapshot wire size");
static_assert(sizeof(S2C_PartyInviteClosed) == 5, "party invitation closure wire size");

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
// Explicit entity namespaces for damage presentation. HP/state stay authoritative.
// Server emission requires an accepted build-2 Hello.
enum class HitEntityKind : uint8_t { Player = 1, Monster = 2 };
struct S2C_HitEvent
{
    uint32_t attackerId;
    uint8_t attackerKind;
    uint32_t targetId;
    uint8_t targetKind;
    int32_t damage;
    uint8_t flags; // bit0 critical, bit1 skill; zero damage has no floating label
};
static_assert(sizeof(S2C_HitEvent) == 15, "typed hit presentation wire size");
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

// Guild invitation v1. Explicit codecs in GuildInviteWire.h are authoritative.
struct C2S_GuildCapabilities { uint16_t version; };
struct C2S_GuildInviteReply { uint32_t inviteId; uint8_t accept; };
struct S2C_GuildReady { uint16_t version; uint32_t ttlMs; uint8_t maxOutstanding; };
struct S2C_GuildInviteNotify { uint32_t inviteId,guildId,inviterAlias,ttlMs; char guildName[32],inviterName[32]; };
struct S2C_GuildInviteClosed { uint32_t inviteId; uint8_t reason; };
static_assert(sizeof(C2S_GuildCapabilities)==2 && sizeof(C2S_GuildInviteReply)==5,"guild request sizes");
static_assert(sizeof(S2C_GuildReady)==7 && sizeof(S2C_GuildInviteNotify)==80 && sizeof(S2C_GuildInviteClosed)==5,"guild response sizes");
#pragma pack(pop)
