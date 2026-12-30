#pragma once

#include "WireClient.h"
#include "SocialInbox.h"
#include "GameTypes.h"
#include "Motion.h"
#include "SnapshotTiming.h"
#include "Transfer.h"
#include "Follow.h"
#include "ReleaseHandshake.h"
#include "FloatingDamage.h"
#include "PartyRewardFeedback.h"
#include <GuildInviteWire.h>
#include <QElapsedTimer>
#include <QHash>
#include <QPointF>
#include <QSet>
#include <QStringList>
#include <QVector>
#include <array>
#include <algorithm>

namespace mmo::qtclient {
struct Player {
    uint32_t id = 0; QString name,guildName;
    uint8_t characterClass = 0,motionState = 0; uint16_t level = 1; QPointF position{50,50};
    int hp = 0,maxHp = 1,mp = 0,maxMp = 1,attack = 0,defense = 0;
    uint32_t guildId = 0;
    bool hpKnown = false;
    uint8_t direction = 1; // Visual facing: north, south, west, east; not combat authority.
};
struct Monster { uint32_t id = 0; uint8_t type = 0,motionState = 0; uint16_t level = 1; QPointF position; int hp = 0,maxHp = 1; };
struct GroundItem { uint32_t id = 0,itemId = 0; QString name; uint8_t rarity = 0; QPointF position; };
struct InventoryItem { uint32_t itemId = 0,quantity = 0; QString name; uint8_t type = 0,rarity = 0; };
struct GuildInvitation {
    uint32_t id = 0,guild = 0,inviter = 0; QString guildName,inviterName; uint64_t deadline = 0;
};
struct GuildMember { uint32_t id = 0; QString name; uint8_t rank = 0; };
struct Guild { uint32_t id = 0,leader = 0,count = 0,maximum = 0; QString name,leaderName; QHash<uint32_t,GuildMember> members; };
struct PartyMemberView {
    uint32_t alias = 0; QString name;
    bool vitalsKnown = false,shieldAvailable = false;
    int32_t hp = 0,hpMax = 0,shield = 0,shieldMax = 0;
};
struct Party { uint32_t id = 0,leader = 0; QVector<PartyMemberView> members; };
struct PartyInvitation { uint32_t id = 0,inviter = 0,party = 0; QString name; uint64_t deadline = 0; };
struct Ranking { QString name,guild; uint16_t level = 0; uint64_t exp = 0; uint32_t id = 0; };
struct LoginRequest {
    QString host = QStringLiteral("127.0.0.1"),username,password,email,character;
    quint16 port = 9000; uint8_t characterClass = 0; bool createAccount = false;
    TransportProfile transport;
    bool adaptiveInterpolation = false;
    bool partyRewardFeedback = false; // matching draft schema17 backend only
    uint16_t partyVersion = 2;
};

class GameSession : public QObject {
public:
    enum Change : unsigned { World = 1,Stats = 2,Inventory = 4,GuildChanged = 8,Rankings = 16,Connection = 32,PartyChanged = 64,FollowChanged = 128,All = 255 };
    explicit GameSession(QObject* parent = nullptr);
    ~GameSession() override;
    bool login(const LoginRequest&);
    void logout();
    TransportProfile transportProfile() const { return request_.transport; }
    bool portalTransitionActive() const { return transfer_.Active(); }
    uint64_t portalTransfers = 0;
    uint32_t portalSourceMap = 0,portalMap = 0;
    std::function<void()> loginRequired;
    void respawn();
    bool usePortal(uint32_t portalId);
    bool isDead() const { return inGame && local.hp <= 0; }
    int respawnDelayMs() const { return std::max(0,respawnCooldown_.remainingTime()); }
    void move(QPointF position,uint8_t direction);
    void attack(uint32_t monster);
    void skill(unsigned slot,uint32_t monster,QPointF position);
    void pickup(uint32_t item);
    void useItem(uint32_t item);
    void equipItem(uint32_t item);
    bool chat(ChatChannel channel,const QString& message,const QString& recipient = {});
    bool createParty();
    bool inviteParty(uint32_t target);
    bool respondParty(bool accept);
    bool leaveParty();
    bool kickParty(uint32_t target);
    bool delegateParty(uint32_t target);
    bool syncParty();
    bool canSetPartyLootMode() const;
    bool setPartyLootMode(uint8_t mode);
    bool canFollowParty(uint32_t target) const;
    bool followParty(uint32_t target);
    void stopFollowing();
    uint32_t followTarget() const { return following_.Target(); }
    QString followStatus() const { return followStatus_; }
    uint32_t partyInviteRemainingMs() const;
    bool createGuild(const QString& name);
    void joinGuild(uint32_t id);
    bool inviteGuild(uint32_t target);
    bool canInviteGuild(uint32_t target) const;
    bool respondGuild(uint32_t inviteId,bool accept);
    uint32_t guildInviteRemainingMs() const;
    uint64_t guildInviteGeneration() const { return guildInviteGeneration_; }
    bool guildInviteReady = false,guildResponding = false;
    GuildInvitation guildInvitation;
    void leaveGuild();
    bool canKickGuildMember(uint32_t member) const;
    bool kickGuildMember(uint32_t member);
    void setGuildRank(uint32_t member,uint8_t rank);
    void transferGuild(uint32_t member);
    void requestRankings();
    void heartbeat();
    uint8_t tile(int x,int y) const;
    bool edinburghCityLayoutReady() const;
    uint64_t now() const { return uint64_t(elapsed_.elapsed()); }
    QPointF movementOrigin() const;
    QPointF presentedPosition(uint8_t kind,uint32_t id,QPointF fallback) const;
    uint32_t interpolationDelayMs() const { return request_.adaptiveInterpolation ? timing_.DelayMs() : 100; }
    bool interpolationCadenceKnown() const { return request_.adaptiveInterpolation && timing_.CadenceKnown(); }
    std::function<void(unsigned)> changed;
    std::function<void(const QString&)> chatAdded;
    std::function<void(const QString&)> rewardAdded;
    bool partyRewardFeedbackReady() const { return rewardEnabled_; }
    std::function<void(const QString&)> error;

    WireClient wire;
    bool inGame = false,busy = false,socialReady = false,motionReady = false;
    bool respawnPending = false;
    uint64_t actionStartedAt = 0;
    uint32_t actionSequence = 0;
    QString status = QStringLiteral("Disconnected");
    uint32_t sessionId = 0,mapId = 0,mapWidth = 100,mapHeight = 100;
    uint64_t exp = 0,requiredExp = 100;
    uint64_t socialWorld = 0,socialCharacter = 0,heartbeatAcks = 0;
    uint64_t motionAcks = 0,motionSnapshots = 0,actionResults = 0;
    uint64_t socialDeliveries = 0,socialReceipts = 0;
    // Presentation events only; authoritative HP remains in the existing packet handlers.
    mmo::client::FloatingDamageQueue floatingDamage;
    Player local;
    QHash<uint32_t,Player> players;
    QHash<uint32_t,Monster> monsters;
    QHash<uint32_t,GroundItem> items;
    std::array<InventoryItem,50> inventory;
    std::array<InventoryItem,6> equipment;
    Guild guild;
    bool partyReady = false;
    bool partyVitalsReady = false;
    bool partyLootKnown = false,partyLootPending = false;
    uint8_t partyLootMode = uint8_t(PartyLootMode::Basic);
    uint16_t partyVersion = 0;
    bool partyResponding = false;
    uint8_t partyMaximum = 0;
    Party party;
    PartyInvitation partyInvitation;
    QVector<Ranking> rankings;
    QStringList history;
private:
    void receive(PacketType,const QByteArray&);
    void protocolError();
    void appendChat(const QString&);
    void notify(unsigned flags);
    void setStatus(const QString&);
    void sendLogin();
    void beginReleaseHandshake();
    void afterReleaseHandshake();
    void resetReleaseHandshake();
    void rejectReleaseHandshake(const QString& message);
    void clearRespawnState();
    bool securePortalProfile() const;
    void beginTransfer(S2C_MapTransfer&);
    void failTransfer();
    void clearTransfer();
    void transferDisconnected();
    void sendTransferStep();
    void transferResult(const S2C_TransferResult&);
    void enterCharacter();
    void clearPartyState();
    void clearGuildInviteState();
    void closeGuildInvitation();
    QTimer guildInviteTimeout_;
    bool guildInviteRequested_ = false;
    uint64_t guildInviteGeneration_ = 1;
    uint32_t guildInviteClosedThrough_ = 0;
    uint32_t nextPartyRequest(uint8_t operation);
    bool partyTarget(uint32_t alias) const;
    bool sendMove(QPointF position,uint8_t direction,bool allowLegacy);
    void advanceFollow();
    QString followRefusal(uint32_t target,bool starting) const;
    void cancelFollowing(const QString& reason);
    void recheckFollowing();
    mmo::client::PartyFollow following_;
    QTimer followTimer_;
    QString followStatus_;
    QSet<uint32_t> visibleFollowPlayers_;
    uint32_t partyRequestSequence_ = 0;
    QHash<uint32_t,uint8_t> partyRequests_;
    uint32_t partyLootRequest_ = 0;
    uint8_t partyLootRequestedMode_ = uint8_t(PartyLootMode::Basic);
    QTimer partyInviteTimeout_;
    uint32_t partyInviteTtlMs_ = 0;
    bool partyNegotiated_ = false;
    bool partySnapshotSeen_ = false;
    mmo::client::ReleaseHandshake releaseHello_;
    QTimer releaseHelloTimeout_;
    QTimer rewardReadyTimeout_;
    mmo::client::PartyRewardFeedback rewardFeedback_;
    uint64_t rewardGeneration_ = 1;
    uint64_t rewardReadyDeadline_ = 0;
    bool rewardRequested_ = false,rewardEnabled_ = false,rewardBlocked_ = false;
    mmo::client::Transfer transfer_;
    QTimer transferDeadline_,transferRetry_;
    bool authenticated_ = false,characterRequested_ = false,portalNegotiated_ = false;
    void updateDeathState();
    bool sendAction(uint8_t kind,uint32_t skill,uint32_t target,QPointF point);
    LoginRequest request_;
    QTimer authTimeout_;
    QTimer respawnCooldown_,respawnTimeout_;
    bool deathObserved_ = false;
    QByteArray tiles_;
    bool edinburghLayoutVerified_ = false;
    uint32_t expectedTiles_ = 0,expectedRankings_ = 0;
    uint8_t rankingEncoding_ = 0; // 0=unset, 1=legacy32, 2=wide64 within this batch
    SocialInbox socialInbox_;
    QElapsedTimer elapsed_;
    mmo::client::SelfPrediction prediction_;
    mmo::client::SnapshotAssembler snapshots_;
    mutable mmo::client::SnapshotTiming timing_;
    QHash<quint64,mmo::client::RemoteTrack> tracks_;
    uint16_t tickHz_ = 30;
    uint32_t snapshotTick_ = 0;
    uint64_t snapshotTicks_ = 0,snapshotArrival_ = 0;
    bool haveSnapshot_ = false;
};
} // namespace mmo::qtclient
