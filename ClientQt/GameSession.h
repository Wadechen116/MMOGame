#pragma once

#include "WireClient.h"
#include "SocialInbox.h"
#include "GameTypes.h"
#include "Motion.h"
#include "RemoteFacing.h"
#include "SnapshotTiming.h"
#include "Transfer.h"
#include "Follow.h"
#include "ReleaseHandshake.h"
#include "ServerProbeResponder.h"
#include "FloatingDamage.h"
#include "SkillEffects.h"
#include <TownFeatureProfile.h>
#include <TownServicesWire.h>
#include <TownAdvancedProfile.h>
#include <EdinburghOutskirtsProfile.h>
#include "TownAdvancedState.h"
#include <QElapsedTimer>
#include <QHash>
#include <QPointF>
#include <QSet>
#include <QStringList>
#include <QVector>
#include <array>
#include <algorithm>
#include <optional>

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
struct GuildMember { uint32_t id = 0; QString name; uint8_t rank = 0; };
struct Guild { uint32_t id = 0,leader = 0,count = 0,maximum = 0; QString name,leaderName; QHash<uint32_t,GuildMember> members; };
struct PartyMemberView {
    uint32_t alias = 0; QString name;
    bool vitalsKnown = false,shieldAvailable = false;
    int32_t hp = 0,hpMax = 0,shield = 0,shieldMax = 0;
};
struct Party { uint32_t id = 0,leader = 0; QVector<PartyMemberView> members; };
struct PartyInvitation { uint32_t id = 0,inviter = 0,party = 0; QString name; uint64_t deadline = 0; };
struct TownNpc {
    uint32_t id = 0,mapId = 0,services = 0,shopTableId = 0;
    QPointF position; QString name; uint16_t facing = 0; float radius = 0;
};
struct Ranking { QString name,guild; uint16_t level = 0; uint64_t exp = 0; uint32_t id = 0; };
struct LoginRequest {
    QString host = QStringLiteral("127.0.0.1"),username,password,email,character;
    quint16 port = 9000; uint8_t characterClass = 0; bool createAccount = false;
    TransportProfile transport;
    bool adaptiveInterpolation = false;
    bool interpolateRemoteFacing = false; // Opt-in displacement-derived presentation, not wire heading.
    uint16_t partyVersion = 2;
};

class GameSession : public QObject {
public:
    enum Change : unsigned { World = 1,Stats = 2,Inventory = 4,GuildChanged = 8,Rankings = 16,Connection = 32,PartyChanged = 64,FollowChanged = 128,TownChanged = 256,All = 511 };
    explicit GameSession(QObject* parent = nullptr);
    explicit GameSession(DevelopmentFeatureProfile::Profile profile,QObject* parent = nullptr);
    explicit GameSession(TownFeatureProfile::Profile profile,QObject* parent = nullptr);
    ~GameSession() override;
    explicit GameSession(TownAdvancedProfile::Profile profile,QObject* parent = nullptr);
    explicit GameSession(EdinburghOutskirtsProfile::Profile profile,QObject* parent = nullptr);
    bool edinburghOutskirtsAccepted() const;
    bool advancedTownAccepted() const;
    bool restoreAtGoddess();
    bool buyTownPet(uint32_t catalogId,CompanionEffects::Tenure tenure,TownItemRules::Currency currency);
    bool summonTownPet(uint64_t uid);
    bool dismissTownPet(uint64_t uid);
    bool townNpcInRange(uint32_t npcId) const { return townInRange(npcId); }
    const mmo::client::TownAdvancedState& advancedTownState() const { return advancedTown_; }
    TownAdvancedWire::PetCatalog townPetCatalog{};
    bool townPetCatalogKnown = false;
    QString advancedTownStatus;
    bool townAccepted() const;
    bool townRequestPending() const;
    bool interactTownNpc(uint32_t npcId);
    bool closeTownDialog();
    bool buyTownItem(uint32_t itemId,uint32_t quantity,TownItemRules::Currency currency);
    bool sellTownItem(uint32_t inventorySlot,uint64_t instanceUid,uint32_t quantity,
                      TownItemRules::Currency currency = TownItemRules::Currency::Gold);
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
    // Current world-facing is used for self-anchored effects; aimed effects
    // resolve their continuous cast direction from the accepted local target.
    void skill(unsigned slot,uint32_t monster,QPointF position,std::optional<qreal> facingRadians = {});
    void pickup(uint32_t item);
    void useItem(uint32_t item);
    void equipItem(uint32_t item);
    bool requestEquipItem(uint32_t item);
    bool canEquipItem(uint32_t item) const;
    bool canUseItem(uint32_t item) const;
    QString equipItemUnavailableReason(uint32_t item) const;
    QString useItemUnavailableReason(uint32_t item) const;
    bool equipmentRequestPending() const { return equipmentPending_.itemId != 0; }
    uint64_t equipmentActionSerial = 0,equipmentStatsUpdateSequence = 0;
    bool equipmentLastSuccess = false;
    uint32_t equipmentLastItemId = 0;
    uint8_t equipmentLastSlot = 255;
    std::array<bool,6> legacyEquipmentKnown{};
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
    void leaveGuild();
    void setGuildRank(uint32_t member,uint8_t rank);
    void transferGuild(uint32_t member);
    void requestRankings();
    void heartbeat();
    uint8_t tile(int x,int y) const;
    bool edinburghCityLayoutReady() const;
    bool edinburghOutskirtsLayoutReady() const;
    uint64_t now() const { return uint64_t(elapsed_.elapsed()); }
    QPointF movementOrigin() const;
    QPointF presentedPosition(uint8_t kind,uint32_t id,QPointF fallback) const;
    // Sample every actor and camera from the same local clock instant.
    QPointF presentedPositionAt(uint8_t kind,uint32_t id,QPointF fallback,uint64_t currentMs) const;
    qreal presentedRemoteFacingAt(uint32_t id,uint8_t fallbackDirection,uint64_t currentMs) const;
    uint32_t interpolationDelayMs() const { return request_.adaptiveInterpolation ? timing_.DelayMs() : 100; }
    bool interpolationCadenceKnown() const { return request_.adaptiveInterpolation && timing_.CadenceKnown(); }
    std::function<void(unsigned)> changed;
    std::function<void(const QString&)> chatAdded;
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
    mmo::client::SkillEffectQueue skillEffects;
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
    QHash<uint32_t,TownNpc> townNpcs;
    TownServicesWire::DialogOpen townDialog{};
    TownServicesWire::ShopList townShop{};
    TownServicesWire::Wallet townWallet{};
    TownServicesWire::Equipment townEquipment{};
    std::array<TownItemRules::ItemInstance,50> townInventory{};
    QHash<uint32_t,TownServicesWire::Offer> townCatalog;
    bool townDialogOpen = false,townWalletKnown = false,townEquipmentKnown = false;
    uint64_t townInventoryRevision = 0,townViewRevision = 0;
    TownServicesWire::ServiceResult townLastResult{};
    bool townLastResultKnown = false;
    uint64_t townLastRequestId = 0;
private:
    struct EquipmentPending {
        uint32_t itemId = 0,quantity = 0;
        int inventorySlot = -1,legacySlot = -1;
        bool inventoryAcknowledged = false,equipmentAcknowledged = false;
    };
    EquipmentPending equipmentPending_;
    QTimer equipmentRequestTimeout_;
    void cancelEquipmentRequest();
    void finishEquipmentRequest();
    void initializeSession();
    void resetTown();
    void resetAdvancedTown();
    void retireAdvancedTownDialog();
    void initializeAdvancedTown();
    void advancedTownUpdated(mmo::client::TownAdvancedState::Update);
    bool receiveAdvancedTown(PacketType,const QByteArray&);
    bool sendAdvancedTown(uint16_t,const QByteArray&);
    mmo::client::TownAdvancedState advancedTown_;
    TownAdvancedProfile::Profile advancedTownProfile_ = TownAdvancedProfile::Profile::Disabled;
    EdinburghOutskirtsProfile::Profile outskirtsProfile_ = EdinburghOutskirtsProfile::Profile::Disabled;
    QTimer advancedTownTimeout_;
    QByteArray townPetCatalogBody_;
    void clearTownDialogState();
    bool receiveTown(PacketType,const QByteArray&);
    bool seedTownRequests();
    uint64_t nextTownRequest();
    bool townCanRequest() const;
    bool townInRange(uint32_t npcId) const;
    struct TownPending {
        uint16_t opcode = 0; uint32_t npcId = 0; uint64_t contextId = 0;
        uint32_t itemId = 0,inventorySlot = 0,quantity = 0; uint64_t instanceUid = 0;
    };
    QHash<uint64_t,TownPending> townPending_;
    uint64_t townRequestBase_ = 0,townRequestCounter_ = 0;
    QTimer townRequestTimeout_;
    QByteArray townShopBody_,townEquipmentBody_;
    TownFeatureProfile::Profile townProfile_ = TownFeatureProfile::Profile::Disabled;
    void receive(PacketType,const QByteArray&);
    void receiveWithContext(PacketType,const QByteArray&,WireClient::IngressContext);
    void receiveProbe(const QByteArray&,WireClient::IngressContext);
    bool developmentProfileAccepted() const;
    uint32_t gameplayPayloadBuild() const;
    bool enterProbeWorld();
    void resetProbeSocket();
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
    DevelopmentFeatureProfile::Profile featureProfile_ = DevelopmentFeatureProfile::Profile::Disabled;
    mmo::client::ReleaseHandshake releaseHello_;
    mmo::client::ServerProbeResponder probeResponder_;
    uint64_t probeSocketGeneration_ = 0;
    bool probeDeclared_ = false;
    QTimer releaseHelloTimeout_;
    mmo::client::Transfer transfer_;
    QTimer transferDeadline_,transferRetry_;
    bool authenticated_ = false,characterRequested_ = false,portalNegotiated_ = false;
    void updateDeathState();
    void clearSkillEffects();
    void pruneSkillCasts();
    void skillImpact(uint32_t attacker,QPointF target);
    struct PendingSkillCast {
        uint32_t sequence = 0;
        uint64_t serial = 0;
        mmo::client::SkillEffectEvent effect;
    };
    QVector<PendingSkillCast> pendingSkillCasts_;
    std::optional<qreal> lastLocalSkillFacing_;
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
    QHash<uint32_t,mmo::client::RemoteFacingTrack> remoteFacing_;
    uint64_t remoteFacingGeneration_ = 1,remoteFacingActor_ = 0;
    void resetRemoteFacing();
    void bindRemoteFacing(uint32_t id);
    uint64_t remoteRenderTimeAt(uint64_t currentMs) const;
    uint16_t tickHz_ = 30;
    uint32_t snapshotTick_ = 0;
    uint64_t snapshotTicks_ = 0,snapshotArrival_ = 0;
    bool haveSnapshot_ = false;
};
} // namespace mmo::qtclient
