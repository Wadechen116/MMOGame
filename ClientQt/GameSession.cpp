#include "GameSession.h"
#include "UiLocalization.h"
#include <PortalRules.h>
#include <PartyRules.h>
#include <HitEventRules.h>
#include <MonsterAttackRules.h>
#include <GameplayV2Wire.h>
#include <EdinburghCityLayout.h>

#include <QRegularExpression>
#include <QTime>
#include <QSet>
#include <QRandomGenerator>
#include <algorithm>
#include <cmath>

namespace mmo::qtclient {
namespace {
template<class T> bool decode(const QByteArray& bytes,T& value)
{
    if (bytes.size() != qsizetype(sizeof value)) return false;
    std::memcpy(&value,bytes.constData(),sizeof value); return true;
}
template<size_t N> bool copy(char (&out)[N],const QString& value)
{
    const auto bytes = value.toUtf8();
    if (bytes.size() >= qsizetype(N) || bytes.contains('\0')) return false;
    std::memset(out,0,N); std::memcpy(out,bytes.constData(),size_t(bytes.size())); return true;
}
template<size_t N> bool text(const char (&value)[N],QString& out)
{
    const auto end = static_cast<const char*>(std::memchr(value,0,N));
    if (!end) return false;
    out = QString::fromUtf8(value,qsizetype(end-value)); return true;
}
template<size_t N> bool text(const std::array<char,N>& value,QString& out)
{
    const auto end = static_cast<const char*>(std::memchr(value.data(),0,N));
    if (!end) return false;
    const QByteArray raw(value.data(),qsizetype(end-value.data()));
    out = QString::fromUtf8(raw);
    return out.toUtf8() == raw; // reject invalid UTF-8, rather than displaying replacement characters
}
bool position(float x,float y) { return std::isfinite(x) && std::isfinite(y) && std::abs(x) < 1e7f && std::abs(y) < 1e7f; }
uint8_t facing(QPointF delta,uint8_t previous)
{
    if (!std::isfinite(delta.x()) || !std::isfinite(delta.y()) ||
        std::hypot(delta.x(),delta.y()) < 1e-6) return previous;
    return std::abs(delta.x()) > std::abs(delta.y()) ? (delta.x() < 0 ? 2 : 3) : (delta.y() < 0 ? 0 : 1);
}
constexpr qsizetype MaxEntities = 16384;
}
GameSession::GameSession(QObject* parent) : QObject(parent)
{
    status = tr("Disconnected");
    elapsed_.start();
    rewardFeedback_.Reset(rewardGeneration_);
    rewardReadyTimeout_.setSingleShot(true); rewardReadyTimeout_.setInterval(3000);
    rewardReadyTimeout_.setTimerType(Qt::PreciseTimer);
    connect(&rewardReadyTimeout_,&QTimer::timeout,this,[this] {
        if (rewardEnabled_ || !rewardRequested_ || rewardBlocked_) return;
        const auto at=now();
        if (rewardReadyDeadline_ && at < rewardReadyDeadline_) {
            rewardReadyTimeout_.start(int(rewardReadyDeadline_-at)); return;
        }
        rewardEnabled_=false; rewardBlocked_=true; rewardReadyDeadline_=0;
    });
    guildInviteTimeout_.setSingleShot(true);
    guildInviteTimeout_.setTimerType(Qt::PreciseTimer);
    connect(&guildInviteTimeout_,&QTimer::timeout,this,[this] {
        const auto remaining = guildInviteRemainingMs();
        if (remaining) { guildInviteTimeout_.start(int(remaining)); return; }
        closeGuildInvitation(); notify(GuildChanged);
    });
    followTimer_.setInterval(int(mmo::client::PartyFollow::IntervalMs));
    followTimer_.setTimerType(Qt::PreciseTimer);
    connect(&followTimer_,&QTimer::timeout,this,[this] { advanceFollow(); });
    partyInviteTimeout_.setSingleShot(true);
    partyInviteTimeout_.setTimerType(Qt::PreciseTimer);
    connect(&partyInviteTimeout_,&QTimer::timeout,this,[this] {
        const auto remaining = partyInviteRemainingMs();
        if (remaining) {
            partyInviteTimeout_.start(int(remaining));
            return;
        }
        partyInvitation = {}; partyResponding = false; notify(PartyChanged);
    });
    respawnCooldown_.setSingleShot(true); respawnCooldown_.setInterval(3000);
    respawnCooldown_.setTimerType(Qt::PreciseTimer);
    respawnTimeout_.setSingleShot(true); respawnTimeout_.setInterval(5000);
    connect(&respawnCooldown_,&QTimer::timeout,this,[this] { notify(Stats); });
    connect(&respawnTimeout_,&QTimer::timeout,this,[this] {
        respawnPending = false; notify(Stats);
        if (isDead() && error) error(tr("No respawn response. You can try again."));
    });
    authTimeout_.setSingleShot(true); authTimeout_.setInterval(15000);
    connect(&authTimeout_,&QTimer::timeout,this,[this] {
        resetReleaseHandshake(); busy = false; wire.close(); setStatus(tr("Sign-in timed out"));
        if (error) error(tr("Sign-in timed out. Please try again."));
    });
    releaseHelloTimeout_.setSingleShot(true);
    releaseHelloTimeout_.setInterval(int(mmo::client::ReleaseHandshake::TimeoutMs));
    releaseHelloTimeout_.setTimerType(Qt::PreciseTimer);
    connect(&releaseHelloTimeout_,&QTimer::timeout,this,[this] {
        if (releaseHello_.Current()!=mmo::client::ReleaseHandshake::State::Awaiting) return;
        if (!releaseHello_.Expire(now())) { releaseHelloTimeout_.start(1); return; }
        rejectReleaseHandshake(tr("Client version check timed out. Please update the client and try again."));
    });
    transferDeadline_.setSingleShot(true); transferRetry_.setSingleShot(true);
    connect(&transferDeadline_,&QTimer::timeout,this,[this] { if (transfer_.Active()) failTransfer(); });
    connect(&transferRetry_,&QTimer::timeout,this,[this] {
        if (!transfer_.Live(now())) { if (transfer_.Active()) failTransfer(); return; }
        if (transfer_.State() == mmo::client::Transfer::Phase::Connecting)
            wire.open(request_.host,request_.port,request_.transport);
        else if (wire.isConnected()) sendTransferStep();
        else failTransfer();
    });
    wire.connected = [this] { beginReleaseHandshake(); };
    wire.disconnected = [this] {
        edinburghLayoutVerified_ = false;
        floatingDamage.Clear();
        resetReleaseHandshake();
        cancelFollowing(tr("Follow stopped: disconnected."));
        clearPartyState();
        if (transfer_.Active()) { transferDisconnected(); return; }
        clearRespawnState();
        timing_.Reset(tickHz_);
        haveSnapshot_ = false; tracks_.clear();
        authTimeout_.stop(); busy = inGame = socialReady = motionReady = false;
        socialWorld = socialCharacter = 0; request_.password.clear();
        authenticated_ = characterRequested_ = portalNegotiated_ = false;
        setStatus(tr("Disconnected"));
    };
    wire.error = [this](const QString& message) {
        edinburghLayoutVerified_ = false;
        floatingDamage.Clear();
        resetReleaseHandshake();
        cancelFollowing(tr("Follow stopped: connection failed."));
        clearPartyState();
        if (transfer_.Active()) { transferDisconnected(); return; }
        timing_.Reset(tickHz_);
        motionReady = haveSnapshot_ = false; tracks_.clear();
        busy = false; authTimeout_.stop(); setStatus(tr("Connection failed")); if (error) error(message);
    };
    wire.packet = [this](PacketType type,const QByteArray& bytes) { receive(type,bytes); };
}
GameSession::~GameSession()
{
    releaseHelloTimeout_.stop();
    followTimer_.stop(); following_.Stop();
    clearTransfer();
    wire.connected = {}; wire.disconnected = {}; wire.packet = {}; wire.error = {}; wire.close();
}
void GameSession::notify(unsigned flags)
{
    if (flags & (World|Stats|PartyChanged|Connection)) recheckFollowing();
    if (changed) changed(flags);
}
void GameSession::setStatus(const QString& value) { status = value; notify(Connection); }
void GameSession::appendChat(const QString& value)
{
    const auto line = QTime::currentTime().toString(QStringLiteral("HH:mm"))+QStringLiteral("  ")+value;
    history.push_back(line); while (history.size() > 400) history.removeFirst();
    if (chatAdded) chatAdded(line);
}
bool GameSession::login(const LoginRequest& request)
{
    cancelFollowing(tr("Follow stopped: a new sign-in was requested."));
    static const QRegularExpression account(QStringLiteral("^[A-Za-z0-9_]{3,31}$"));
    static const QRegularExpression character(QStringLiteral("^[A-Za-z0-9_]{2,15}$"));
    const auto password = request.password.toUtf8();
    if (!account.match(request.username).hasMatch() || !character.match(request.character).hasMatch() ||
        password.size() < 6 || password.size() > 31 || password.contains('\0') || request.host.trimmed().isEmpty() ||
        request.port == 0 || request.characterClass > 3 || request.email.toUtf8().size() > 63 ||
        !PartyRules::Valid(C2S_PartyCapabilities{request.partyVersion})) {
        if (error) error(tr("Check the account, password and character name. Passwords need 6–31 bytes."));
        return false;
    }
    if (busy || inGame || transfer_.Active()) return false;
    floatingDamage.Clear();
    resetReleaseHandshake();
    clearTransfer(); authenticated_ = characterRequested_ = portalNegotiated_ = false;
    clearPartyState();
    portalTransfers = 0; portalSourceMap = portalMap = 0;
    request_ = request; request_.host = request.host.trimmed(); busy = true; socialReady = false; socialWorld = socialCharacter = 0;
    tickHz_ = 30; timing_.Reset(tickHz_);
    clearRespawnState();
    sessionId = mapId = 0; local = {}; players.clear(); monsters.clear(); items.clear(); guild = {}; rankings.clear();
    exp = 0; requiredExp = 100; rankingEncoding_ = 0;
    motionReady = haveSnapshot_ = false; snapshots_ = {}; tracks_.clear(); snapshotTicks_ = 0; actionStartedAt = 0; actionSequence = 0;
    motionAcks = motionSnapshots = actionResults = 0;
    socialDeliveries = socialReceipts = 0;
    inventory = {}; equipment = {}; tiles_.clear(); edinburghLayoutVerified_ = false; expectedTiles_ = expectedRankings_ = 0; history.clear(); heartbeatAcks = 0;
    setStatus(tr("Connecting…")); wire.open(request.host.trimmed(),request.port,request.transport); return true;
}
void GameSession::sendLogin()
{
    if (!releaseHello_.CanAuthenticate()) return;
    C2S_Login login{};
    if (!copy(login.username,request_.username) || !copy(login.password,request_.password)) { protocolError(); return; }
    setStatus(tr("Signing in…")); wire.send(PacketType::C2S_Login,login);
}
void GameSession::logout()
{
    floatingDamage.Clear();
    const bool maySendLogout = wire.isConnected() && releaseHello_.CanAuthenticate();
    cancelFollowing(tr("Follow stopped: signed out."));
    clearPartyState();
    timing_.Reset(tickHz_);
    motionReady = haveSnapshot_ = false; tracks_.clear();
    clearTransfer(); request_.password.clear(); authenticated_ = characterRequested_ = portalNegotiated_ = false;
    clearRespawnState();
    if (maySendLogout) wire.send(PacketType::C2S_Logout);
    resetReleaseHandshake();
    inGame = busy = false; socialReady = false; wire.close(); notify(All);
}
void GameSession::protocolError()
{
    edinburghLayoutVerified_ = false;
    floatingDamage.Clear();
    resetReleaseHandshake();
    cancelFollowing(tr("Follow stopped: invalid server data."));
    clearPartyState();
    timing_.Reset(tickHz_);
    motionReady = haveSnapshot_ = false; tracks_.clear();
    if (transfer_.Active()) { failTransfer(); return; }
    request_.password.clear(); authenticated_ = characterRequested_ = portalNegotiated_ = false;
    clearRespawnState();
    wire.close(); busy = false; inGame = false; authTimeout_.stop();
    setStatus(tr("Connection closed")); if (error) error(tr("The server sent invalid game data."));
}
void GameSession::resetReleaseHandshake()
{
    clearGuildInviteState();
    rewardReadyTimeout_.stop(); rewardRequested_=rewardEnabled_=rewardBlocked_=false; rewardReadyDeadline_=0;
    if (rewardGeneration_ != UINT64_MAX) rewardFeedback_.Reset(++rewardGeneration_);
    else rewardBlocked_=true;
    releaseHelloTimeout_.stop(); releaseHello_.Reset(); wire.setHeartbeatEnabled(false);
}
void GameSession::beginReleaseHandshake()
{
    if (transfer_.Active() && (transfer_.State()!=mmo::client::Transfer::Phase::Connecting || !transfer_.Live(now()))) {
        failTransfer(); return;
    }
    resetReleaseHandshake();
    ClientReleaseRules::HelloBytes hello{};
    if (!releaseHello_.Begin(now(),hello)) { protocolError(); return; }
    setStatus(tr("Checking client version…")); releaseHelloTimeout_.start();
    if (!wire.send(PacketType::C2S_ClientHello,QByteArray(reinterpret_cast<const char*>(hello.data()),qsizetype(hello.size()))))
        rejectReleaseHandshake(tr("Could not check the client version."));
}
void GameSession::afterReleaseHandshake()
{
    if (!releaseHello_.CanAuthenticate()) return;
    wire.setHeartbeatEnabled(true);
    if (transfer_.Active()) { sendTransferStep(); return; }
    authTimeout_.start();
    if (request_.createAccount) {
        C2S_Register registration{};
        if (!copy(registration.username,request_.username) || !copy(registration.password,request_.password) ||
            !copy(registration.email,request_.email)) { protocolError(); return; }
        setStatus(tr("Creating account…")); wire.send(PacketType::C2S_Register,registration);
    } else sendLogin();
}
void GameSession::rejectReleaseHandshake(const QString& message)
{
    floatingDamage.Clear();
    resetReleaseHandshake(); authTimeout_.stop(); busy = inGame = false;
    if (transfer_.Active()) failTransfer(); else wire.close();
    setStatus(tr("Client update required")); if (error) error(message);
}
bool GameSession::securePortalProfile() const
{
    const auto& p = request_.transport;
    return p.tls && p.routePreface && !p.caFile.isEmpty() && !p.peerName.trimmed().isEmpty() &&
        PortalRules::Destination(p.world,uint32_t(p.map),p.region) && p.map <= 65535;
}
void GameSession::clearTransfer()
{
    transferDeadline_.stop(); transferRetry_.stop(); transfer_.Clear();
}
void GameSession::failTransfer()
{
    floatingDamage.Clear();
    cancelFollowing(tr("Follow stopped: map transfer failed."));
    clearPartyState();
    clearTransfer(); clearRespawnState(); authTimeout_.stop();
    request_.password.clear(); request_.createAccount = false;
    authenticated_ = characterRequested_ = portalNegotiated_ = false;
    inGame = busy = socialReady = motionReady = false;
    socialWorld = socialCharacter = 0; wire.close();
    timing_.Reset(tickHz_);
    setStatus(tr("Please sign in again to continue.")); notify(All);
    if (loginRequired) loginRequired();
}
void GameSession::transferDisconnected()
{
    if (!transfer_.Active()) return;
    if (transferRetry_.isActive()) return;
    const auto delay = wire.gatewayRetryAfterMs();
    if (transfer_.State() == mmo::client::Transfer::Phase::Connecting && delay && transfer_.Retry(delay,now())) {
        transferRetry_.start(int(transfer_.RetryAt()-now())); return;
    }
    failTransfer();
}
void GameSession::beginTransfer(S2C_MapTransfer& value)
{
    cancelFollowing(tr("Follow stopped: map transfer."));
    if (!inGame || !portalNegotiated_ || !securePortalProfile() || !PortalRules::Valid(value) || transfer_.Active()) {
        mmo::client::WipeTransferBytes(&value,sizeof value); protocolError(); return;
    }
    std::array<uint8_t,16> attempt{};
    for (std::size_t i = 0; i < attempt.size(); i += sizeof(quint32)) {
        auto random = QRandomGenerator::system()->generate();
        std::memcpy(attempt.data()+i,&random,sizeof random); mmo::client::WipeTransferBytes(&random,sizeof random);
    }
    const bool started = transfer_.Start(value,attempt,now());
    mmo::client::WipeTransferBytes(attempt.data(),attempt.size()); mmo::client::WipeTransferBytes(&value,sizeof value);
    if (!started) { protocolError(); return; }
    floatingDamage.Clear();
    resetReleaseHandshake();
    clearPartyState();
    portalSourceMap = mapId; portalMap = transfer_.map;
    request_.transport.world = transfer_.world; request_.transport.map = transfer_.map; request_.transport.region = transfer_.region;
    request_.password.clear(); request_.createAccount = false;
    clearRespawnState(); authTimeout_.stop(); inGame = false; busy = true;
    socialReady = motionReady = haveSnapshot_ = false; socialWorld = socialCharacter = 0;
    portalNegotiated_ = false;
    sessionId = mapId = 0; local = {}; players.clear(); monsters.clear(); items.clear(); guild = {}; rankings.clear();
    motionAcks = motionSnapshots = actionResults = heartbeatAcks = 0;
    socialDeliveries = socialReceipts = 0;
    inventory = {}; equipment = {}; tiles_.clear(); edinburghLayoutVerified_ = false; expectedTiles_ = expectedRankings_ = 0;
    snapshots_ = {}; tracks_.clear(); snapshotTicks_ = 0; actionStartedAt = 0; actionSequence = 0;
    timing_.Reset(tickHz_);
    const auto current = now();
    if (!transfer_.Live(current)) { failTransfer(); return; }
    transferDeadline_.start(int(transfer_.Deadline()-current));
    setStatus(tr("Changing maps…")); notify(All);
    if (transfer_.Active()) wire.open(request_.host,request_.port,request_.transport);
}
void GameSession::sendTransferStep()
{
    if (!releaseHello_.CanAuthenticate()) return;
    if (!transfer_.Live(now()) || !wire.isConnected()) { failTransfer(); return; }
    bool sent = false;
    if (transfer_.State() == mmo::client::Transfer::Phase::Connecting || transfer_.State() == mmo::client::Transfer::Phase::Claiming) {
        C2S_ClaimTransfer claim{};
        if (transfer_.Claim(claim,now()))
            sent = wire.send(PacketType::C2S_ClaimTransfer,QByteArray::fromRawData(reinterpret_cast<const char*>(&claim),sizeof claim));
        mmo::client::WipeTransferBytes(&claim,sizeof claim);
    } else if (transfer_.State() == mmo::client::Transfer::Phase::Finalizing) {
        C2S_FinalizeTransfer finalize{};
        if (transfer_.Finalize(finalize,now())) sent = wire.send(PacketType::C2S_FinalizeTransfer,finalize);
        mmo::client::WipeTransferBytes(&finalize,sizeof finalize);
    }
    if (!sent) failTransfer();
}
void GameSession::transferResult(const S2C_TransferResult& result)
{
    using Phase = mmo::client::Transfer::Phase;
    if (!transfer_.Active()) return; // duplicate/late result cannot enter a second world
    if (!wire.isConnected() || !transfer_.Live(now()) || !transfer_.Correlated(result)) { failTransfer(); return; }
    const auto status = TransferStatus(result.status);
    if (status == TransferStatus::Claimed) {
        const auto previous = transfer_.State();
        if (!transfer_.Claimed(result,now())) { failTransfer(); return; }
        if (previous == Phase::Claiming) {
            transferRetry_.stop();
            sessionId = result.sessionId; local.id = sessionId; local.name = request_.character;
            local.characterClass = request_.characterClass; sendTransferStep();
        }
    } else if (status == TransferStatus::Complete) {
        if (!transfer_.Complete(result,now())) failTransfer();
        else transferRetry_.stop();
    } else if (status == TransferStatus::RetryLater) {
        if ((transfer_.State() != Phase::Claiming && transfer_.State() != Phase::Finalizing) ||
            !transfer_.RetryCorrelated(result) || !transfer_.Retry(result.retryAfterMs,now())) { failTransfer(); return; }
        transferRetry_.start(int(transfer_.RetryAt()-now()));
    } else failTransfer();
}
void GameSession::enterCharacter()
{
    floatingDamage.Clear();
    authTimeout_.stop(); busy = false; inGame = true; setStatus(tr("Connected"));
    if (securePortalProfile() && !portalNegotiated_) {
        portalNegotiated_ = wire.send(PacketType::C2S_PortalCapabilities,C2S_PortalCapabilities{PortalRules::Version});
    }
    if (request_.partyRewardFeedback && !rewardRequested_ && releaseHello_.AcceptedBuild()==2 && !rewardBlocked_) {
        const QByteArray body = QByteArray::fromHex("0100");
        rewardRequested_=wire.send(PacketType::C2S_PartyRewardCapabilities,body);
        if (rewardRequested_) {
            const auto at=now();
            if (at > UINT64_MAX-3000) rewardBlocked_=true;
            else { rewardReadyDeadline_=at+3000; rewardReadyTimeout_.start(); }
        }
    }
    if (releaseHello_.AcceptedBuild()==2 && !guildInviteRequested_ && guildInviteGeneration_ != UINT64_MAX) {
        const auto body = GuildInviteWire::EncodeCapabilities();
        guildInviteRequested_ = wire.send(PacketType::C2S_GuildCapabilities,
            QByteArray(reinterpret_cast<const char*>(body.data()),qsizetype(body.size())));
    }
    wire.send(PacketType::C2S_SocialCapabilities,C2S_SocialCapabilities{1});
    partyNegotiated_ = wire.send(PacketType::C2S_PartyCapabilities,C2S_PartyCapabilities{request_.partyVersion});
    wire.send(PacketType::C2S_MotionCapabilities,C2S_MotionCapabilities{1}); heartbeat(); notify(All);
}
void GameSession::clearRespawnState()
{
    respawnCooldown_.stop(); respawnTimeout_.stop(); respawnPending = deathObserved_ = false;
}
void GameSession::respawn()
{
    if (!isDead() || respawnPending || respawnDelayMs()) return;
    if (!wire.send(PacketType::C2S_Respawn)) return;
    respawnPending = true; respawnTimeout_.start(); notify(Stats);
}
bool GameSession::usePortal(uint32_t portalId)
{
    if (!portalId || !inGame || isDead() || transfer_.Active() || !portalNegotiated_ || !securePortalProfile()) return false;
    return wire.send(PacketType::C2S_UsePortal,C2S_UsePortal{portalId});
}
void GameSession::updateDeathState()
{
    if (isDead() && !deathObserved_) {
        deathObserved_ = true; respawnCooldown_.start(); actionStartedAt = 0; local.motionState = 0;
    } else if (!isDead()) clearRespawnState();
}
void GameSession::move(QPointF point,uint8_t direction)
{
    cancelFollowing(tr("Follow stopped: manual movement."));
    sendMove(point,direction,true);
}
bool GameSession::sendMove(QPointF point,uint8_t direction,bool allowLegacy)
{
    if (!inGame || local.hp <= 0 || transfer_.Active() || direction > 3 ||
        !position(float(point.x()),float(point.y()))) return false;
    if (motionReady) {
        const auto input = prediction_.Move({float(point.x()),float(point.y())},direction,now(),local.hp);
        const bool sent = input && wire.send(PacketType::C2S_MoveInput,*input);
        if (sent) local.direction = direction;
        return sent;
    }
    const bool sent = allowLegacy && wire.send(PacketType::C2S_Move,C2S_Move{float(point.x()),float(point.y()),direction});
    if (sent) local.direction = direction;
    return sent;
}
QPointF GameSession::movementOrigin() const
{
    if (!motionReady || isDead()) return local.position;
    const auto position = prediction_.Predicted(); return {position.x,position.y};
}
QPointF GameSession::presentedPosition(uint8_t kind,uint32_t id,QPointF fallback) const
{
    if (!motionReady || (kind == 1 && id == sessionId && isDead())) return fallback;
    if (kind == 1 && id == sessionId) {
        const auto position = prediction_.Presented(now()); return {position.x,position.y};
    }
    const auto found = tracks_.constFind((quint64(kind)<<32)|id);
    if (found == tracks_.cend() || !haveSnapshot_) return fallback;
    const auto current = now();
    const uint64_t estimated = snapshotTicks_*1000/tickHz_ + std::min<uint64_t>(200,current >= snapshotArrival_ ? current-snapshotArrival_ : 0);
    const auto renderTime = request_.adaptiveInterpolation ? timing_.RenderTimeMs(current) : (estimated > 100 ? estimated-100 : 0);
    const auto position = found.value().At(renderTime,{float(fallback.x()),float(fallback.y())});
    return {position.x,position.y};
}
bool GameSession::sendAction(uint8_t kind,uint32_t skill,uint32_t target,QPointF point)
{
    if (!inGame || local.hp <= 0 || actionSequence == UINT32_MAX) return false;
    const auto sequence = ++actionSequence;
    const bool sent = wire.send(PacketType::C2S_ActionV1,C2S_ActionV1{sequence,kind,skill,target,float(point.x()),float(point.y())});
    if (sent) actionStartedAt = now()+1;
    return sent;
}
void GameSession::attack(uint32_t id)
{
    cancelFollowing(tr("Follow stopped: manual attack."));
    if (!inGame || local.hp <= 0 || transfer_.Active() || !id) return;
    const bool sent = motionReady ? sendAction(1,0,id,{}) : wire.send(PacketType::C2S_Attack,C2S_Attack{id});
    if (sent) {
        actionStartedAt = now()+1;
        const auto target = monsters.constFind(id);
        if (target != monsters.cend()) local.direction = facing(target->position-movementOrigin(),local.direction);
    }
}
void GameSession::skill(unsigned slot,uint32_t target,QPointF point)
{
    cancelFollowing(tr("Follow stopped: manual skill."));
    if (!inGame || local.hp <= 0 || transfer_.Active() || slot >= 4) return;
    const uint32_t skill = uint32_t(local.characterClass)*4+slot+1;
    const bool sent = motionReady ? sendAction(2,skill,target,point) :
        wire.send(PacketType::C2S_UseSkill,C2S_UseSkill{skill,target,float(point.x()),float(point.y())});
    if (sent) {
        actionStartedAt = now()+1;
        const auto monster = monsters.constFind(target);
        local.direction = facing((monster != monsters.cend() ? monster->position : point)-movementOrigin(),local.direction);
    }
}
void GameSession::pickup(uint32_t id) { if (inGame && local.hp > 0 && id) wire.send(PacketType::C2S_PickupItem,C2S_PickupItem{id}); }
void GameSession::useItem(uint32_t id) { if (inGame && local.hp > 0 && id) wire.send(PacketType::C2S_UseItem,C2S_UseItem{id,sessionId}); }
void GameSession::equipItem(uint32_t id) { if (inGame && local.hp > 0 && id) wire.send(PacketType::C2S_EquipItem,C2S_EquipItem{id}); }
void GameSession::closeGuildInvitation()
{
    guildInviteClosedThrough_ = std::max(guildInviteClosedThrough_,guildInvitation.id);
    guildInviteTimeout_.stop(); guildInvitation = {}; guildResponding = false;
}
void GameSession::clearGuildInviteState()
{
    closeGuildInvitation(); guildInviteClosedThrough_ = 0;
    guildInviteReady = guildInviteRequested_ = false;
    if (guildInviteGeneration_ != UINT64_MAX) ++guildInviteGeneration_;
}
uint32_t GameSession::guildInviteRemainingMs() const
{
    const auto at = now();
    return guildInvitation.id && guildInvitation.deadline > at ? uint32_t(guildInvitation.deadline-at) : 0;
}
bool GameSession::canInviteGuild(uint32_t target) const
{
    const auto self = guild.members.constFind(sessionId);
    return inGame && wire.isConnected() && !transfer_.Active() && local.hp > 0 && guildInviteReady &&
        guild.id && self != guild.members.cend() && (self->rank == 1 || self->rank == 3) &&
        target && target != sessionId && players.contains(target) && !players[target].guildId;
}
bool GameSession::inviteGuild(uint32_t target)
{
    return canInviteGuild(target) && wire.send(PacketType::C2S_GuildInvite,C2S_GuildInvite{target});
}
bool GameSession::respondGuild(uint32_t inviteId,bool accept)
{
    if (!inGame || !wire.isConnected() || transfer_.Active() || local.hp <= 0 || !guildInviteReady ||
        guild.id || !inviteId || guildInvitation.id != inviteId || !guildInviteRemainingMs() || guildResponding) return false;
    std::array<uint8_t,5> body{};
    if (!GuildInviteWire::EncodeReply({inviteId,uint8_t(accept ? 1 : 0)},body) ||
        !wire.send(PacketType::C2S_GuildInviteReply,QByteArray(reinterpret_cast<const char*>(body.data()),qsizetype(body.size())))) return false;
    guildResponding = true; notify(GuildChanged); return true;
}
void GameSession::joinGuild(uint32_t id) { if (inGame && local.hp > 0 && id) wire.send(PacketType::C2S_GuildJoin,C2S_GuildJoin{id}); }
void GameSession::leaveGuild() { if (inGame && local.hp > 0) wire.send(PacketType::C2S_GuildLeave); }
bool GameSession::canKickGuildMember(uint32_t member) const
{
    if (!inGame || local.hp <= 0 || !guild.id || !member || member == sessionId) return false;
    const auto actor = guild.members.constFind(sessionId),target = guild.members.constFind(member);
    if (actor == guild.members.cend() || target == guild.members.cend() || target->rank == 3) return false;
    // Match GuildCache::PersistRankOf: only wire rank 1 is Officer, rank 3 is Master.
    return actor->rank == 3 || (actor->rank == 1 && target->rank != 1);
}
bool GameSession::kickGuildMember(uint32_t member)
{
    return canKickGuildMember(member) && wire.send(PacketType::C2S_GuildKick,C2S_GuildKick{member});
}
void GameSession::setGuildRank(uint32_t member,uint8_t rank)
{ if (inGame && local.hp > 0 && member && rank <= 1) wire.send(PacketType::C2S_GuildSetRank,C2S_GuildSetRank{member,rank}); }
void GameSession::transferGuild(uint32_t member)
{ if (inGame && local.hp > 0 && member) wire.send(PacketType::C2S_GuildTransferLeader,C2S_GuildTransferLeader{member}); }
bool GameSession::createGuild(const QString& name)
{
    C2S_GuildCreate request{}; if (!inGame || local.hp <= 0 || !copy(request.guildName,name)) return false;
    return wire.send(PacketType::C2S_GuildCreate,request);
}
void GameSession::requestRankings() { if (inGame && !expectedRankings_) wire.send(PacketType::C2S_Leaderboard); }
void GameSession::heartbeat() { if (releaseHello_.CanAuthenticate()) wire.send(PacketType::C2S_Heartbeat,QByteArray(1,'\1')); }
void GameSession::clearPartyState()
{
    cancelFollowing(tr("Follow stopped: party is unavailable."));
    visibleFollowPlayers_.clear();
    partyInviteTimeout_.stop(); partyReady = partyResponding = partyNegotiated_ = false;
    partyVitalsReady = partySnapshotSeen_ = false; partyVersion = 0;
    partyLootKnown = partyLootPending = false; partyLootRequest_ = 0;
    partyLootMode = partyLootRequestedMode_ = uint8_t(PartyLootMode::Basic);
    partyMaximum = 0; partyInviteTtlMs_ = partyRequestSequence_ = 0;
    party = {}; partyInvitation = {}; partyRequests_.clear(); notify(PartyChanged);
}
QString GameSession::followRefusal(uint32_t target,bool starting) const
{
    if (transfer_.Active()) return tr("Follow stopped: map transfer.");
    if (!inGame || !wire.isConnected()) return tr("Follow stopped: disconnected.");
    if (!motionReady) return tr("Follow stopped: motion is unavailable.");
    if (local.hp <= 0) return tr("Follow stopped: you are defeated.");
    if (!mapId || (!starting && following_.Map() != mapId)) return tr("Follow stopped: map changed.");
    if (!partyReady || !party.id || (!starting && following_.Party() != party.id))
        return tr("Follow stopped: your party changed.");
    const auto self = std::find_if(party.members.cbegin(),party.members.cend(),
        [this](const PartyMemberView& entry) { return entry.alias == sessionId; });
    if (self != party.members.cend() && self->vitalsKnown && self->hp <= 0)
        return tr("Follow stopped: you are defeated.");
    if (!target || target == sessionId) return tr("Choose another party member to follow.");
    const auto member = std::find_if(party.members.cbegin(),party.members.cend(),
        [target](const PartyMemberView& entry) { return entry.alias == target; });
    if (member == party.members.cend()) return tr("Follow stopped: target left your party.");
    const auto player = players.constFind(target);
    if (player == players.cend() || !visibleFollowPlayers_.contains(target))
        return tr("Follow stopped: target is no longer visible.");
    if (player->motionState == 3 || (player->hpKnown && player->hp <= 0) ||
        (member->vitalsKnown && member->hp <= 0)) return tr("Follow stopped: target is defeated.");
    if (starting && !(player->hpKnown && player->hp > 0) && !(member->vitalsKnown && member->hp > 0))
        return tr("Follow unavailable: target health is not known.");
    if (!position(float(player->position.x()),float(player->position.y())) ||
        !position(float(movementOrigin().x()),float(movementOrigin().y())))
        return tr("Follow stopped: invalid position.");
    return {};
}
bool GameSession::canFollowParty(uint32_t target) const { return followRefusal(target,true).isEmpty(); }
bool GameSession::followParty(uint32_t target)
{
    const auto refused = followRefusal(target,true);
    if (!refused.isEmpty()) {
        if (following_.Target()) cancelFollowing(refused);
        else { followStatus_ = refused; notify(FollowChanged); }
        return false;
    }
    following_.Start(target,party.id,mapId,now());
    followStatus_ = tr("Following %1").arg(players.value(target).name);
    followTimer_.start(); notify(FollowChanged); return true;
}
void GameSession::cancelFollowing(const QString& reason)
{
    if (!following_.Target()) return;
    following_.Stop(); followTimer_.stop(); followStatus_ = reason; notify(FollowChanged);
}
void GameSession::stopFollowing() { cancelFollowing(tr("Follow stopped by manual control.")); }
void GameSession::recheckFollowing()
{
    if (!following_.Target()) return;
    const auto refused = followRefusal(following_.Target(),false);
    if (!refused.isEmpty()) cancelFollowing(refused);
}
void GameSession::advanceFollow()
{
    recheckFollowing();
    const auto target = following_.Target();
    if (!target) return;
    const auto origin = movementOrigin();
    const auto destination = players.value(target).position;
    const auto step = following_.Step({origin.x(),origin.y()},{destination.x(),destination.y()},now(),PLAYER_MOVE_SPEED);
    const auto status = following_.Nearby() ? tr("Following %1 · Waiting nearby.").arg(players.value(target).name)
                                          : tr("Following %1").arg(players.value(target).name);
    if (followStatus_ != status) { followStatus_ = status; notify(FollowChanged); }
    // Prediction can temporarily refuse a step (no elapsed credit or a bounded
    // pending queue). Keep the intent and retry at the normal timer rate.
    if (step) sendMove({step->position.x,step->position.y},step->direction,false);
}
uint32_t GameSession::partyInviteRemainingMs() const
{
    const auto current = now();
    return partyInvitation.id && partyInvitation.deadline > current ? uint32_t(partyInvitation.deadline-current) : 0;
}
uint32_t GameSession::nextPartyRequest(uint8_t operation)
{
    if (!inGame || !partyReady || transfer_.Active() || partyRequestSequence_ == UINT32_MAX) return 0;
    if (partyRequests_.size() >= 64) {
        const auto keys = partyRequests_.keys();
        partyRequests_.remove(*std::min_element(keys.cbegin(),keys.cend()));
    }
    const uint32_t id = ++partyRequestSequence_;
    partyRequests_.insert(id,operation); return id;
}
bool GameSession::partyTarget(uint32_t alias) const
{
    if (!alias || alias == sessionId || !party.id || party.leader != sessionId) return false;
    return std::any_of(party.members.cbegin(),party.members.cend(),[alias](const PartyMemberView& member) { return member.alias == alias; });
}
bool GameSession::createParty()
{
    if (party.id) return false;
    const auto request = nextPartyRequest(6);
    return request && wire.send(PacketType::C2S_PartyCreate,C2S_PartyCreate{request,0});
}
bool GameSession::inviteParty(uint32_t target)
{
    if (!target || target == sessionId || (party.id && (party.leader != sessionId || party.members.size() >= partyMaximum))) return false;
    const auto request = nextPartyRequest(1);
    return request && wire.send(PacketType::C2S_PartyInvite,C2S_PartyInvite{request,party.id,target});
}
bool GameSession::respondParty(bool accept)
{
    if (!partyInvitation.id || !partyInviteRemainingMs() || partyResponding) return false;
    const auto request = nextPartyRequest(2);
    if (!request || !wire.send(PacketType::C2S_PartyRespond,C2S_PartyRespond{request,partyInvitation.id,uint8_t(accept)})) return false;
    partyResponding = true; notify(PartyChanged); return true;
}
bool GameSession::leaveParty()
{
    if (!party.id) return false;
    const auto request = nextPartyRequest(3);
    return request && wire.send(PacketType::C2S_PartyLeave,C2S_PartyLeave{request,party.id});
}
bool GameSession::kickParty(uint32_t target)
{
    if (!partyTarget(target)) return false;
    const auto request = nextPartyRequest(4);
    return request && wire.send(PacketType::C2S_PartyKick,C2S_PartyKick{request,party.id,target});
}
bool GameSession::delegateParty(uint32_t target)
{
    if (!partyTarget(target)) return false;
    const auto request = nextPartyRequest(7);
    return request && wire.send(PacketType::C2S_PartyDelegate,C2S_PartyDelegate{request,party.id,target});
}
bool GameSession::syncParty()
{
    const auto request = nextPartyRequest(5);
    return request && wire.send(PacketType::C2S_PartySync,C2S_PartySync{request});
}
bool GameSession::canSetPartyLootMode() const
{
    return inGame && partyReady && PartyRules::SupportsLoot(partyVersion) && partySnapshotSeen_ &&
        party.id && party.leader == sessionId && partyLootKnown && !partyLootPending && !transfer_.Active();
}
bool GameSession::setPartyLootMode(uint8_t mode)
{
    if (!canSetPartyLootMode() || mode > uint8_t(PartyLootMode::Random)) return false;
    const auto request = nextPartyRequest(uint8_t(PartyOperation::LootMode));
    if (!request) return false;
    if (!wire.send(PacketType::C2S_PartyLootMode,C2S_PartyLootMode{request,party.id,mode})) {
        partyRequests_.remove(request); return false;
    }
    partyLootRequest_ = request; partyLootRequestedMode_ = mode; partyLootPending = true;
    notify(PartyChanged); return true;
}
bool GameSession::chat(ChatChannel channel,const QString& message,const QString& recipient)
{
    if (!inGame || message.isEmpty()) return false;
    if (socialReady && (channel == ChatChannel::Whisper || channel == ChatChannel::Guild)) {
        C2S_SocialPublish publish{}; publish.scope = channel == ChatChannel::Whisper ? 1 : 2;
        const auto bytes = message.toUtf8();
        if (bytes.size() > qsizetype(sizeof publish.text) || !ChatTextRules::Valid(std::string_view(bytes.constData(),size_t(bytes.size())))) return false;
        if (publish.scope == 1 && !copy(publish.targetName,recipient)) return false;
        publish.textLength = uint16_t(bytes.size()); std::memcpy(publish.text,bytes.constData(),size_t(bytes.size()));
        if (!wire.send(PacketType::C2S_SocialPublish,publish)) return false;
        if (publish.scope == 1) appendChat(tr("To %1: %2").arg(recipient,message));
        return true;
    }
    if (channel == ChatChannel::Party && (!partyReady || !party.id)) {
        if (error) error(tr("Join or create a party before using party chat."));
        return false;
    }
    if (channel == ChatChannel::Whisper) {
        if (error) error(tr("This server has not enabled that chat channel."));
        return false;
    }
    if (channel == ChatChannel::Guild) {
        C2S_GuildChat chat{}; if (!copy(chat.message,message)) return false;
        return wire.send(PacketType::C2S_GuildChat,chat);
    }
    C2S_Chat chat{}; chat.channel = uint8_t(channel); if (!copy(chat.message,message)) return false;
    return wire.send(PacketType::C2S_Chat,chat);
}
uint8_t GameSession::tile(int x,int y) const
{
    if (x < 0 || y < 0 || x >= int(mapWidth) || y >= int(mapHeight)) return uint8_t(TileType::Wall);
    const qsizetype offset = qsizetype(y)*mapWidth+x;
    if (offset < tiles_.size()) return uint8_t(tiles_[offset]);
    if (x == 0 || y == 0 || x == int(mapWidth)-1 || y == int(mapHeight)-1) return uint8_t(TileType::Wall);
    if (x%20 == 0 || y%20 == 0) return uint8_t(TileType::Path);
    if ((x*7+y*13)%37 == 0) return uint8_t(TileType::Tree);
    if ((x*11+y*17)%53 == 0) return uint8_t(TileType::Rock);
    if ((x*3+y*5)%71 == 0) return uint8_t(TileType::Water);
    return uint8_t(TileType::Grass);
}
bool GameSession::edinburghCityLayoutReady() const
{
    return inGame && edinburghLayoutVerified_ &&
        mapId == EdinburghCityLayout::MapId && mapWidth == EdinburghCityLayout::Width &&
        mapHeight == EdinburghCityLayout::Height;
}
void GameSession::receive(PacketType type,const QByteArray& bytes)
{
#define READ_PACKET(T) T value{}; if (!decode(bytes,value)) { protocolError(); return; }
    if (type==PacketType::S2C_HelloResult) {
        const auto reply=releaseHello_.Receive(bytes.constData(),std::size_t(bytes.size()),now());
        releaseHelloTimeout_.stop();
        if (reply==mmo::client::ReleaseHandshake::Reply::Accepted) afterReleaseHandshake();
        else if (reply==mmo::client::ReleaseHandshake::Reply::UpdateRequired) {
            S2C_HelloResult result{};
            if (!ClientReleaseRules::DecodeResult(bytes.constData(),std::size_t(bytes.size()),result)) { protocolError(); return; }
            rejectReleaseHandshake(tr("Client update required. Install server release %1, build %2.")
                .arg(result.serverReleaseProtocolVersion).arg(result.requiredClientBuild));
        }
        else if (reply==mmo::client::ReleaseHandshake::Reply::Malformed)
            rejectReleaseHandshake(tr("The server rejected this client's version information."));
        else protocolError();
        return;
    }
    if (!releaseHello_.CanAuthenticate()) {
        if (type==PacketType::S2C_Error) {
            READ_PACKET(S2C_Error)
            QString message; if (!text(value.message,message)) { protocolError(); return; }
            rejectReleaseHandshake(message);
        } else protocolError();
        return;
    }
    if (transfer_.Active() && type != PacketType::S2C_TransferResult && type != PacketType::S2C_HeartbeatAck &&
        type != PacketType::S2C_HitEvent && type != PacketType::S2C_PartyRewardHint && type != PacketType::S2C_PartyRewardReady &&
        !(transfer_.State() == mmo::client::Transfer::Phase::AwaitWorld && type == PacketType::S2C_CharacterCreated)) {
        failTransfer(); return;
    }
    switch (type) {
    case PacketType::S2C_GuildReady: {
        GuildInviteWire::Ready value;
        if (!inGame || !guildInviteRequested_ || !wire.isConnected() ||
            !GuildInviteWire::DecodeReady(bytes.constData(),size_t(bytes.size()),value)) { protocolError(); return; }
        guildInviteReady = value.version == GuildInviteWire::Version;
        if (!guildInviteReady) closeGuildInvitation();
        notify(GuildChanged); return;
    }
    case PacketType::S2C_GuildInviteNotify: {
        GuildInviteWire::Notify value;
        const GuildInviteWire::Context context{uint16_t(guildInviteReady ? 1 : 0),!transfer_.Active(),wire.isConnected(),inGame};
        if (!GuildInviteWire::DecodeNotify(context,bytes.constData(),size_t(bytes.size()),value) || guild.id) { protocolError(); return; }
        if (guildInvitation.id && !guildInviteRemainingMs()) { closeGuildInvitation(); notify(GuildChanged); }
        if (value.inviteId <= guildInviteClosedThrough_) return;
        if (guildInvitation.id && guildInvitation.id != value.inviteId && guildInviteRemainingMs()) { protocolError(); return; }
        GuildInvitation next{value.inviteId,value.guildId,value.inviterAlias,QString::fromUtf8(value.guildName.data()),
            QString::fromUtf8(value.inviterName.data()),now()+value.ttlMs};
        if (guildInvitation.id == value.inviteId && (guildInvitation.guild != next.guild || guildInvitation.inviter != next.inviter)) {
            protocolError(); return;
        }
        if (guildInvitation.id != value.inviteId) guildResponding = false;
        guildInvitation = next; guildInviteTimeout_.start(int(value.ttlMs)); notify(GuildChanged); return;
    }
    case PacketType::S2C_GuildInviteClosed: {
        GuildInviteWire::Closed value;
        const GuildInviteWire::Context context{uint16_t(guildInviteReady ? 1 : 0),!transfer_.Active(),wire.isConnected(),inGame};
        if (!GuildInviteWire::DecodeClosed(context,bytes.constData(),size_t(bytes.size()),value)) { protocolError(); return; }
        // Closed(0) means consumed; only authoritative GuildInfo confirms membership.
        if (value.inviteId == guildInvitation.id) { closeGuildInvitation(); notify(GuildChanged); }
        return;
    }
    case PacketType::S2C_PartyRewardReady: {
        // Optional presentation fails closed, never changes character state.
        if (!request_.partyRewardFeedback || !rewardRequested_ || rewardBlocked_ ||
            !inGame || transfer_.Active() || !wire.isConnected() || releaseHello_.AcceptedBuild()!=2 || bytes.size()!=4 ||
            (!rewardEnabled_ && (!rewardReadyDeadline_ || now() >= rewardReadyDeadline_))) {
            rewardEnabled_=false; rewardBlocked_=true; rewardReadyDeadline_=0; rewardReadyTimeout_.stop(); return;
        }
        const bool accepted = bytes == QByteArray::fromHex("01001100");
        const bool unavailable = bytes == QByteArray::fromHex("00000000");
        if ((!accepted && !unavailable) || (rewardEnabled_ && !accepted)) {
            rewardEnabled_=false; rewardBlocked_=true;
        } else if (unavailable) { rewardEnabled_=false; rewardBlocked_=true; }
        else rewardEnabled_=true;
        rewardReadyDeadline_=0; rewardReadyTimeout_.stop(); return;
    }
    case PacketType::S2C_PartyRewardHint: {
        PartyRewardFeedbackWire::Context context{releaseHello_.AcceptedBuild(),rewardEnabled_ ? 17u : 0u,
            uint16_t(rewardEnabled_ ? 1 : 0),wire.isConnected() && !transfer_.Active(),wire.isConnected(),inGame};
        PartyRewardFeedbackWire::Receipt display;
        const auto result = rewardFeedback_.Accept(rewardGeneration_,context,bytes.constData(),size_t(bytes.size()),display);
        if (result==mmo::client::PartyRewardFeedback::Result::Malformed) {
            rewardEnabled_=false; rewardBlocked_=true; return;
        }
        if (result==mmo::client::PartyRewardFeedback::Result::Show && rewardAdded) {
            auto message=tr("Party reward · +%1 EXP, +%2 gold").arg(qulonglong(display.experience)).arg(display.gold);
            if (display.flags) message+=tr(" (capped)");
            rewardAdded(message);
        }
        return;
    }
    case PacketType::S2C_ExpUpdate64: {
        GameplayV2Wire::ExpUpdate value{};
        if (!inGame || !GameplayV2Wire::DecodeExp(releaseHello_.AcceptedBuild(),bytes.constData(),size_t(bytes.size()),value)) {
            protocolError(); return;
        }
        exp = value.current; requiredExp = value.required;
        local.level = uint16_t(value.level); notify(Stats); break;
    }
    case PacketType::S2C_MonsterDie64: {
        GameplayV2Wire::MonsterDeath value{};
        if (!inGame || !GameplayV2Wire::DecodeDeath(releaseHello_.AcceptedBuild(),bytes.constData(),size_t(bytes.size()),value)) {
            protocolError(); return;
        }
        monsters.remove(value.monsterId); tracks_.remove((quint64(2)<<32)|value.monsterId);
        if (value.killerId == sessionId)
            appendChat(tr("Monster defeated · +%1 EXP, +%2 gold").arg(qulonglong(value.exp)).arg(value.gold));
        notify(World); break;
    }
    case PacketType::S2C_LeaderboardEntry64: {
        GameplayV2Wire::RankingEntry value{};
        Ranking row;
        if (!inGame || !expectedRankings_ || rankingEncoding_ == 1 ||
            !GameplayV2Wire::DecodeRanking(releaseHello_.AcceptedBuild(),bytes.constData(),size_t(bytes.size()),value) ||
            !text(value.name,row.name) || !text(value.guild,row.guild)) { protocolError(); return; }
        row.id = value.playerId; row.level = value.level; row.exp = value.exp;
        rankingEncoding_ = 2; --expectedRankings_; rankings.push_back(row); notify(Rankings); break;
    }
    case PacketType::S2C_PartyReady: {
        READ_PACKET(S2C_PartyReady)
        if (!inGame || !partyNegotiated_ || !PartyRules::Valid(value) ||
            value.version != request_.partyVersion) { protocolError(); return; }
        partyReady = true; partyVersion = value.version; partyMaximum = value.maxMembers; partyInviteTtlMs_ = value.inviteTtlMs;
        notify(PartyChanged); break;
    }
    case PacketType::S2C_PartySnapshot: {
        READ_PACKET(S2C_PartySnapshot)
        if (!inGame || !partyReady || !PartyRules::Valid(value)) { protocolError(); return; }
        Party update; update.id = value.partyId; update.leader = value.leaderAlias;
        bool includesSelf = false;
        for (uint8_t index = 0; index < value.memberCount; ++index) {
            PartyMemberView member; member.alias = value.members[index].alias;
            if (!text(value.members[index].name,member.name)) { protocolError(); return; }
            includesSelf = includesSelf || member.alias == sessionId;
            update.members.push_back(member);
        }
        if (update.id && !includesSelf) { protocolError(); return; }
        if (update.id != party.id || !update.id) { partyLootPending = false; partyLootRequest_ = 0; }
        party = update; partySnapshotSeen_ = true; partyVitalsReady = false;
        partyLootKnown = false; partyLootMode = uint8_t(PartyLootMode::Basic);
        notify(PartyChanged); break;
    }
    case PacketType::S2C_PartyLootMode: {
        READ_PACKET(S2C_PartyLootMode)
        if (!inGame || !partyReady || !partySnapshotSeen_ || !PartyRules::Valid(value,partyVersion) ||
            value.partyId != party.id) { protocolError(); return; }
        partyLootMode = value.mode; partyLootKnown = true;
        notify(PartyChanged); break;
    }
    case PacketType::S2C_PartyMemberVitals: {
        READ_PACKET(S2C_PartyMemberVitals)
        if (!inGame || !partyReady || !PartyRules::SupportsVitals(partyVersion) || !partySnapshotSeen_ ||
            !PartyRules::Valid(value) || value.partyId != party.id) { protocolError(); return; }
        const bool full = (value.flags & PartyRules::VitalsFull) != 0;
        if ((full && value.count != party.members.size()) || (!full && !partyVitalsReady)) {
            protocolError(); return;
        }
        // Validate all identities before mutating any member. Full must match
        // the Snapshot exactly; a delta only updates existing members.
        QVector<qsizetype> indexes;
        for (uint8_t i = 0; i < value.count; ++i) {
            const auto found = std::find_if(party.members.cbegin(),party.members.cend(),
                [&value,i](const PartyMemberView& member) { return member.alias == value.members[i].alias; });
            if (found == party.members.cend() || (full && found-party.members.cbegin() != i)) {
                protocolError(); return;
            }
            indexes.push_back(found-party.members.cbegin());
        }
        for (uint8_t i = 0; i < value.count; ++i) {
            auto& member = party.members[indexes[i]];
            const auto& vitals = value.members[i];
            member.vitalsKnown = true; member.hp = vitals.hp; member.hpMax = vitals.hpMax;
            member.shieldAvailable = (vitals.fields & PartyRules::ShieldAvailable) != 0;
            member.shield = vitals.shield; member.shieldMax = vitals.shieldMax;
        }
        if (full) partyVitalsReady = true;
        notify(PartyChanged); break;
    }
    case PacketType::S2C_PartyInvite: {
        READ_PACKET(S2C_PartyInvite)
        if (!inGame || !partyReady || !PartyRules::Valid(value) || value.expiresInMs > partyInviteTtlMs_ ||
            value.inviterAlias == sessionId || party.id) { protocolError(); return; }
        PartyInvitation invitation; invitation.id = value.inviteId; invitation.inviter = value.inviterAlias;
        invitation.party = value.partyId; invitation.deadline = now()+value.expiresInMs;
        if (!text(value.inviterName,invitation.name)) { protocolError(); return; }
        partyInvitation = invitation; partyResponding = false; partyInviteTimeout_.start(int(value.expiresInMs));
        notify(PartyChanged); break;
    }
    case PacketType::S2C_PartyInviteClosed: {
        READ_PACKET(S2C_PartyInviteClosed)
        if (!inGame || !partyReady || !PartyRules::Valid(value)) { protocolError(); return; }
        if (partyInvitation.id == value.inviteId) {
            partyInviteTimeout_.stop(); partyInvitation = {}; partyResponding = false; notify(PartyChanged);
        }
        break;
    }
    case PacketType::S2C_PartyResult: {
        READ_PACKET(S2C_PartyResult)
        if (!inGame || !partyReady || !PartyRules::Valid(value,partyVersion) || value.requestId > partyRequestSequence_) { protocolError(); return; }
        const auto found = partyRequests_.constFind(value.requestId);
        if (found == partyRequests_.cend()) break; // A cached/late result cannot change current membership.
        if (*found != value.operation) { protocolError(); return; }
        partyRequests_.remove(value.requestId);
        if (value.operation == uint8_t(PartyOperation::LootMode) && value.requestId == partyLootRequest_) {
            partyLootPending = false; partyLootRequest_ = 0;
            // A result confirms the request, not the current mode. A missing
            // state packet leaves the display unknown until a refresh.
            if (!value.result && value.partyId == party.id && partyLootMode != partyLootRequestedMode_)
                partyLootKnown = false;
        }
        if (value.operation == 2) partyResponding = false;
        if (value.result) {
            static const char* reasons[] = {"","Choose an online player on this map.","Choose another player.","Only the party leader can do that.",
                "That player is not in your party.","That player already has a party.","The party is full.","That player already has an invitation.",
                "There is no pending invitation.","The invitation expired.","The invitation is no longer valid.","The server's party limit was reached.",
                "Party identifiers are unavailable.","That invitation has been replaced.","Your party changed. Try again.","Please wait before trying again.",
                "That request is too old.","That request identifier was already used.","Party operations are temporarily unavailable.","You already have a party."};
            if (error) error(tr(reasons[value.result]));
        }
        notify(PartyChanged); break;
    }
    case PacketType::S2C_MapTransfer: {
        READ_PACKET(S2C_MapTransfer)
        beginTransfer(value); break;
    }
    case PacketType::S2C_TransferResult: {
        READ_PACKET(S2C_TransferResult)
        transferResult(value); break;
    }
    case PacketType::S2C_WrongMapHint: {
        READ_PACKET(S2C_WrongMapHint)
        if (!securePortalProfile() || !authenticated_ || !characterRequested_ || inGame || !PortalRules::Valid(value)) {
            protocolError(); return;
        }
        request_.transport.world = value.world; request_.transport.map = value.map; request_.transport.region = value.region;
        failTransfer(); break;
    }
    case PacketType::S2C_RegisterResult:
    case PacketType::S2C_LoginResult: {
        READ_PACKET(S2C_LoginResult)
        QString message; if (value.success > 1 || !text(value.message,message)) { protocolError(); return; }
        if (!value.success) {
            request_.password.clear(); busy = false; wire.close();
            if (error) error(serverUiText(message));
            setStatus(tr("Sign-in failed")); return;
        }
        if (type == PacketType::S2C_RegisterResult) { sendLogin(); return; }
        sessionId = value.accountId; local.id = sessionId; local.name = request_.character;
        local.characterClass = request_.characterClass; request_.password.clear();
        authenticated_ = true;
        if (securePortalProfile()) {
            portalNegotiated_ = wire.send(PacketType::C2S_PortalCapabilities,C2S_PortalCapabilities{PortalRules::Version});
            if (!portalNegotiated_) { protocolError(); return; }
        }
        C2S_CreateCharacter character{}; copy(character.name,request_.character); character.characterClass = request_.characterClass;
        characterRequested_ = true;
        setStatus(tr("Entering world…")); wire.send(PacketType::C2S_CreateCharacter,character); break;
    }
    case PacketType::S2C_CharacterCreated: {
        READ_PACKET(S2C_CharacterCreated)
        if (!value.playerId || value.playerId != sessionId) { protocolError(); return; }
        if (transfer_.Active()) {
            if (!transfer_.Entered(value.playerId,now())) { failTransfer(); return; }
            clearTransfer(); ++portalTransfers; authenticated_ = characterRequested_ = true;
        } else if (inGame) break; // duplicate CharacterCreated cannot re-enter
        enterCharacter(); break;
    }
    case PacketType::S2C_MapData: {
        if (expectedTiles_) {
            if (bytes.size() != expectedTiles_) { protocolError(); return; }
            for (char tile : bytes) if (uint8_t(tile) > uint8_t(TileType::DungeonEntrance)) { protocolError(); return; }
            tiles_ = bytes; expectedTiles_ = 0;
            edinburghLayoutVerified_ = EdinburghCityLayout::Matches(mapId,mapWidth,mapHeight,
                [this](int x,int y) { return uint8_t(tiles_[qsizetype(y)*mapWidth+x]); });
            notify(World); break;
        }
        READ_PACKET(S2C_MapData)
        const uint64_t area = uint64_t(value.width)*value.height;
        if (!value.width || !value.height || value.width > 8192 || value.height > 8192 ||
            (value.tileCount && (value.tileCount != area || value.tileCount > uint32_t(WireClient::MaxFrame)))) { protocolError(); return; }
        if (mapId != value.mapId) {
            floatingDamage.Clear();
            cancelFollowing(tr("Follow stopped: map changed.")); visibleFollowPlayers_.clear();
        }
        mapId = value.mapId; mapWidth = value.width; mapHeight = value.height; expectedTiles_ = value.tileCount;
        tiles_.clear(); edinburghLayoutVerified_ = false; notify(World); break;
    }
    case PacketType::S2C_PlayerEnter: {
        READ_PACKET(S2C_PlayerEnter)
        Player player; player.id = value.playerId; player.level = value.level; player.characterClass = value.characterClass;
        player.position = {value.x,value.y}; player.guildId = value.guildId;
        if (!player.id || player.characterClass > 3 || !position(value.x,value.y) ||
            !text(value.name,player.name) || !text(value.guildName,player.guildName)) { protocolError(); return; }
        if (player.id == sessionId) {
            player.hp = local.hp; player.maxHp = local.maxHp; player.mp = local.mp; player.maxMp = local.maxMp;
            player.attack = local.attack; player.defense = local.defense; player.hpKnown = local.hpKnown; local = player;
        } else {
            if (!players.contains(player.id) && players.size() >= MaxEntities) { protocolError(); return; }
            players.insert(player.id,player);
            visibleFollowPlayers_.insert(player.id);
        }
        notify(World|Stats); break;
    }
    case PacketType::S2C_PlayerLeave: {
        READ_PACKET(S2C_PlayerLeave)
        const uint32_t id = value.playerId; players.remove(id); visibleFollowPlayers_.remove(id);
        floatingDamage.Remove(mmo::client::HitTargetKind::Player,id);
        tracks_.remove((quint64(1)<<32)|id); notify(World); break;
    }
    case PacketType::S2C_PlayerMove: {
        READ_PACKET(S2C_PlayerMove)
        if (!position(value.x,value.y) || value.direction > 3) { protocolError(); return; }
        const uint32_t id = value.playerId;
        if (id == sessionId) { local.position = {value.x,value.y}; local.direction = value.direction; }
        else if (players.contains(id)) { players[id].position = {value.x,value.y}; players[id].direction = value.direction; }
        notify(World); break;
    }
    case PacketType::S2C_PlayerUpdate: {
        READ_PACKET(S2C_PlayerUpdate)
        if (value.maxHp <= 0 || value.maxMp < 0 || value.hp < 0 || value.mp < 0) { protocolError(); return; }
        const uint32_t id = value.playerId;
        Player* player = id == sessionId ? &local : players.contains(id) ? &players[id] : nullptr;
        if (player) {
            player->level = value.level; player->hp = value.hp; player->maxHp = value.maxHp;
            player->hpKnown = true;
            player->mp = value.mp; player->maxMp = value.maxMp; player->attack = value.attack; player->defense = value.defense;
        }
        if (id == sessionId) updateDeathState();
        notify(Stats|World); break;
    }
    case PacketType::S2C_PlayerRespawn: {
        READ_PACKET(S2C_PlayerRespawn)
        if (!inGame || !PortalRules::Valid(value) || !position(value.x,value.y) ||
            value.x < 0.5f || value.y < 0.5f || value.x > float(mapWidth)-0.5f || value.y > float(mapHeight)-0.5f) {
            protocolError(); return;
        }
        const bool self = value.playerId == sessionId;
        Player* player = self ? &local : players.contains(value.playerId) ? &players[value.playerId] : nullptr;
        if (!player) break; // AOI membership requires PlayerEnter metadata.
        if (self && !isDead() && !respawnPending) break; // Late duplicate cannot rewind live prediction.
        player->position = {value.x,value.y}; player->hp = value.hp; player->maxHp = value.maxHp;
        player->hpKnown = true;
        player->mp = value.mp; player->maxMp = value.maxMp; player->motionState = 0;
        tracks_.remove((quint64(1)<<32)|value.playerId);
        if (self) {
            clearRespawnState(); actionStartedAt = 0;
            prediction_.Reposition({value.x,value.y},now(),float(mapWidth),float(mapHeight));
            snapshots_.DiscardPending(); haveSnapshot_ = false; snapshotTick_ = 0; snapshotTicks_ = snapshotArrival_ = 0;
            tracks_.clear();
            timing_.Reset(tickHz_);
        }
        notify(Stats|World); break;
    }
    case PacketType::S2C_MonsterSpawn: {
        READ_PACKET(S2C_MonsterSpawn)
        Monster monster; monster.id = value.monsterId; monster.type = value.monsterType; monster.level = value.level;
        monster.position = {value.x,value.y}; monster.hp = value.hp; monster.maxHp = value.maxHp;
        if (!monster.id || monster.type > 6 || monster.maxHp <= 0 || monster.hp < 0 || !position(value.x,value.y) ||
            (!monsters.contains(monster.id) && monsters.size() >= MaxEntities)) { protocolError(); return; }
        monsters.insert(monster.id,monster); notify(World); break;
    }
    case PacketType::S2C_MonsterDie: {
        READ_PACKET(S2C_MonsterDie)
        const uint32_t id = value.monsterId; monsters.remove(id); tracks_.remove((quint64(2)<<32)|id);
        if (value.killerId == sessionId) appendChat(tr("Monster defeated · +%1 EXP, +%2 gold").arg(value.expReward).arg(value.goldReward));
        notify(World); break;
    }
    case PacketType::S2C_HitEvent: {
        READ_PACKET(S2C_HitEvent)
        if (!HitEventRules::Valid(value)) { protocolError(); return; }
        if (!inGame || transfer_.Active()) break;
        QPointF targetPosition;
        uint16_t monsterType = 0;
        double bodyLength = 1.0;
        mmo::client::HitTargetKind kind;
        if (value.targetKind == uint8_t(HitEntityKind::Player)) {
            kind = mmo::client::HitTargetKind::Player;
            if (value.targetId == sessionId) targetPosition = local.position;
            else {
                const auto target = players.constFind(value.targetId);
                if (target == players.cend() || !visibleFollowPlayers_.contains(value.targetId)) break;
                targetPosition = target->position;
            }
        } else {
            kind = mmo::client::HitTargetKind::Monster;
            const auto target = monsters.constFind(value.targetId);
            if (target == monsters.cend()) break;
            targetPosition = target->position;
            monsterType = target->type;
            bodyLength = MonsterAttackRules::BodyLength(target->type);
        }
        if (floatingDamage.Add(kind,value.targetId,value.damage,(value.flags & HitEventRules::Critical) != 0,
                               targetPosition.x(),targetPosition.y(),now(),monsterType,bodyLength)) notify(World);
        break;
    }
    case PacketType::S2C_DamageResult: {
        READ_PACKET(S2C_DamageResult)
        if (value.damage < 0 || value.damage > 1000000000) { protocolError(); return; }
        const uint32_t target = value.targetId;
        if (target == sessionId) { local.hp = std::max(0,local.hp-value.damage); updateDeathState(); }
        else if (monsters.contains(target)) monsters[target].hp = std::max(0,monsters[target].hp-value.damage);
        notify(Stats|World); break;
    }
    case PacketType::S2C_LevelUp: {
        READ_PACKET(S2C_LevelUp)
        if (value.playerId == sessionId) {
            local.level = value.newLevel; local.maxHp = value.newMaxHp; local.maxMp = value.newMaxMp;
            local.attack = value.newAttack; local.defense = value.newDefense; notify(Stats);
        }
        break;
    }
    case PacketType::S2C_ExpUpdate: {
        READ_PACKET(S2C_ExpUpdate)
        exp = value.currentExp; requiredExp = value.requiredExp; notify(Stats); break;
    }
    case PacketType::S2C_ItemDrop: {
        READ_PACKET(S2C_ItemDrop)
        GroundItem item; item.id = value.itemEntityId; item.itemId = value.itemId; item.rarity = value.rarity; item.position = {value.x,value.y};
        if (!item.id || !item.itemId || item.rarity > 4 || !position(value.x,value.y) || !text(value.itemName,item.name) ||
            (!items.contains(item.id) && items.size() >= MaxEntities)) { protocolError(); return; }
        items.insert(item.id,item); notify(World); break;
    }
    case PacketType::S2C_ItemPickup: {
        READ_PACKET(S2C_ItemPickup)
        const uint32_t id = value.itemEntityId; items.remove(id); notify(World); break;
    }
    case PacketType::S2C_ItemLeave: {
        if (!PacketValidation::ValidItemLeavePayload(bytes.constData(),size_t(bytes.size()))) { protocolError(); return; }
        READ_PACKET(S2C_ItemLeave)
        const uint32_t id = value.itemEntityId; items.remove(id); notify(World); break;
    }
    case PacketType::S2C_InventoryUpdate: {
        READ_PACKET(S2C_InventoryUpdate)
        const uint32_t slot = value.slotIndex;
        InventoryItem item; item.itemId = value.itemId; item.quantity = value.quantity; item.rarity = value.rarity; item.type = value.itemType;
        if (slot >= inventory.size() || !text(value.itemName,item.name)) { protocolError(); return; }
        inventory[slot] = item; notify(Inventory); break;
    }
    case PacketType::S2C_EquipUpdate: {
        READ_PACKET(S2C_EquipUpdate)
        if (value.playerId != sessionId) break;
        const uint8_t slot = value.slotIndex;
        InventoryItem item; item.itemId = value.itemId;
        if (slot >= equipment.size() || !text(value.itemName,item.name)) { protocolError(); return; }
        equipment[slot] = item; notify(Inventory); break;
    }
    case PacketType::S2C_ChatMessage: {
        READ_PACKET(S2C_ChatMessage)
        QString name,message;
        if (value.channel > 4 || !text(value.senderName,name) || !text(value.message,message)) { protocolError(); return; }
        appendChat(value.channel == uint8_t(ChatChannel::Party) ? tr("[Party] %1: %2").arg(name,message) : tr("%1: %2").arg(name,message)); break;
    }
    case PacketType::S2C_GuildChat: {
        READ_PACKET(S2C_GuildChat)
        QString name,message;
        if (!text(value.senderName,name) || !text(value.message,message)) { protocolError(); return; }
        appendChat(tr("[Guild] %1: %2").arg(name,message)); break;
    }
    case PacketType::S2C_GuildInfo: {
        READ_PACKET(S2C_GuildInfo)
        if (guild.id != value.guildId) guild.members.clear();
        guild.id = value.guildId; guild.leader = value.masterId; guild.count = value.memberCount; guild.maximum = value.maxMembers;
        if (!text(value.guildName,guild.name) || !text(value.masterName,guild.leaderName)) { protocolError(); return; }
        local.guildId = guild.id; local.guildName = guild.name;
        if (guild.id) closeGuildInvitation();
        notify(GuildChanged|Stats); break;
    }
    case PacketType::S2C_GuildMemberUpdate: {
        READ_PACKET(S2C_GuildMemberUpdate)
        if (value.guildId != guild.id) break;
        GuildMember member; member.id = value.memberId; member.rank = value.rank;
        if (value.action > 1 || member.rank > 3 || !text(value.memberName,member.name)) { protocolError(); return; }
        if (value.action == 0) {
            if (guild.members.size() >= 4096 && !guild.members.contains(member.id)) { protocolError(); return; }
            guild.members.insert(member.id,member);
        } else guild.members.remove(member.id);
        notify(GuildChanged); break;
    }
    case PacketType::S2C_LeaderboardData: {
        if (bytes.size() == qsizetype(sizeof(S2C_LeaderboardData))) {
            READ_PACKET(S2C_LeaderboardData)
            if (value.entryCount > 50) { protocolError(); return; }
            expectedRankings_ = value.entryCount; rankingEncoding_ = 0; rankings.clear(); notify(Rankings);
        } else {
            READ_PACKET(LeaderboardEntry)
            Ranking row; row.id = value.playerId; row.level = value.level; row.exp = value.exp;
            if (!expectedRankings_ || rankingEncoding_ == 2 || !text(value.name,row.name) || !text(value.guildName,row.guild)) { protocolError(); return; }
            rankingEncoding_ = 1; --expectedRankings_; rankings.push_back(row); notify(Rankings);
        }
        break;
    }
    case PacketType::S2C_MotionReady: {
        READ_PACKET(S2C_MotionReady)
        if (!inGame || motionReady || !MotionRules::Valid(value)) { protocolError(); return; }
        if (!value.version) break;
        tickHz_ = value.tickHz; motionReady = true; tracks_.clear(); haveSnapshot_ = false; snapshots_ = {};
        timing_.Reset(tickHz_);
        prediction_.Reset({float(local.position.x()),float(local.position.y())},now(),float(mapWidth),float(mapHeight));
        wire.send(PacketType::C2S_TimeSync,C2S_TimeSync{uint32_t(now())}); break;
    }
    case PacketType::S2C_SelfAck: {
        READ_PACKET(S2C_SelfAck)
        const uint32_t previous = prediction_.LastAck();
        if (!motionReady || !prediction_.Acknowledge(value,now(),local.hp)) { protocolError(); return; }
        if (value.ackSeq <= previous) break;
        ++motionAcks;
        local.position = {value.x,value.y}; notify(World); break;
    }
    case PacketType::S2C_WorldSnapshot: {
        if (!motionReady) { protocolError(); return; }
        const auto result = snapshots_.Push(bytes.constData(),size_t(bytes.size()));
        if (result == mmo::client::SnapshotAssembler::Result::Invalid) { protocolError(); return; }
        if (result != mmo::client::SnapshotAssembler::Result::Complete) break;
        ++motionSnapshots;
        const uint32_t tick = snapshots_.Tick();
        if (haveSnapshot_) snapshotTicks_ += uint32_t(tick-snapshotTick_);
        else { haveSnapshot_ = true; snapshotTicks_ = 0; }
        snapshotTick_ = tick; snapshotArrival_ = now();
        QSet<uint32_t> presentMonsters,presentPlayers;
        bool acceptedRemote = false;
        for (const auto& entity : snapshots_.Batch()) {
            const uint32_t id = entity.id;
            if (entity.kind == 2) presentMonsters.insert(id);
            QPointF position{qreal(entity.qx)/64.0,qreal(entity.qy)/64.0};
            if (entity.kind == 1 && players.contains(id)) {
                presentPlayers.insert(id); visibleFollowPlayers_.insert(id);
                auto& player = players[id];
                player.direction = facing(position-player.position,player.direction);
                player.position = position; player.motionState = entity.state;
            }
            else if (entity.kind == 2 && monsters.contains(id)) { monsters[id].position = position; monsters[id].motionState = entity.state; }
            else continue;  // Metadata enter/spawn defines AOI membership.
            tracks_[mmo::client::EntityKey(entity)].Push({float(position.x()),float(position.y())},snapshotTicks_*1000/tickHz_);
            if (entity.kind != 1 || id != sessionId) acceptedRemote = true;
        }
        if (snapshots_.Keyframe()) {
            visibleFollowPlayers_ = presentPlayers;
            for (auto it = monsters.begin(); it != monsters.end();) {
                if (!presentMonsters.contains(it.key())) {
                    floatingDamage.Remove(mmo::client::HitTargetKind::Monster,it.key());
                    tracks_.remove((quint64(2)<<32)|it.key()); it = monsters.erase(it);
                }
                else ++it;
            }
        }
        if (request_.adaptiveInterpolation) timing_.ObserveComplete(tick,snapshotArrival_,acceptedRemote);
        notify(World); break;
    }
    case PacketType::S2C_ActionResult: {
        READ_PACKET(S2C_ActionResult)
        if (!motionReady || !MotionRules::Valid(value) || value.castSeq > actionSequence) { protocolError(); return; }
        ++actionResults;
        if (value.result && value.castSeq == actionSequence) {
            actionStartedAt = 0;
            static const char* reasons[] = {"","Action is cooling down.","Target is out of range.","Not enough MP.",
                "Choose a valid target.","Your character is defeated.","Action is unavailable."};
            appendChat(tr(reasons[value.result]));
        }
        break;
    }
    case PacketType::S2C_CombatEvent: {
        READ_PACKET(S2C_CombatEvent)
        if (!motionReady || !MotionRules::Valid(value)) { protocolError(); return; }
        const uint32_t target = value.targetId;
        if (value.attackerId == sessionId || players.contains(value.attackerId)) {
            if (monsters.contains(target)) monsters[target].hp = value.targetHp;
        } else if (target == sessionId) { local.hp = value.targetHp; local.hpKnown = true; }
        else if (players.contains(target)) { players[target].hp = value.targetHp; players[target].hpKnown = true; }
        notify(Stats|World); break;
    }
    case PacketType::S2C_TimeSync: {
        READ_PACKET(S2C_TimeSync)
        if (!motionReady) { protocolError(); return; }
        break; // Client arrival/tick anchors drive presentation; never movement credit.
    }
    case PacketType::S2C_SocialReady: {
        READ_PACKET(S2C_SocialReady)
        if (!SocialPlayerRules::Valid(value)) { protocolError(); return; }
        socialReady = value.version == 1; socialWorld = value.world; socialCharacter = value.character; notify(Connection); break;
    }
    case PacketType::S2C_SocialDelivery: {
        READ_PACKET(S2C_SocialDelivery)
        if (!socialReady || value.world != socialWorld || value.recipientCharacter != socialCharacter) break;
        const auto seen = socialInbox_.Inspect(value);
        if (seen == SocialInbox::Observation::Invalid || seen == SocialInbox::Observation::Conflict) { protocolError(); return; }
        if (seen == SocialInbox::Observation::New) {
            appendChat(tr("%1%2: %3").arg(value.scope == 2 ? tr("[Guild] ") : tr("[Whisper] "),
                QString::fromLatin1(value.senderName),QString::fromUtf8(value.text,value.textLength)));
            ++socialDeliveries;
        }
        if (!socialInbox_.RememberDisplayed(value)) break;
        if (wire.send(PacketType::C2S_SocialReceipt,
            C2S_SocialReceipt{value.world,value.recipientCharacter,value.serverHi,value.serverLo,value.recipientSeq})) ++socialReceipts;
        break;
    }
    case PacketType::S2C_Error: {
        READ_PACKET(S2C_Error)
        QString message; if (!text(value.message,message)) { protocolError(); return; }
        const bool lootReserved = inGame && isLootReservationError(value.errorCode,message);
        const auto display = lootReserved ? serverErrorUiText(value.errorCode,message) : serverUiText(message);
        if (busy) { busy = false; authTimeout_.stop(); wire.close(); }
        if (error) error(display);
        appendChat(tr("Server: %1").arg(display));
        // No connection state changed for this gameplay refusal. Refreshing Connection here would immediately
        // replace the visible loot notice with "Connected" in GameWindow's status bar.
        if (!lootReserved) notify(Connection);
        break;
    }
    case PacketType::S2C_HeartbeatAck:
        if (bytes.size() != 1 || bytes[0] != '\1') { protocolError(); return; }
        ++heartbeatAcks; break;
    default: break; // reserved prototype events do not mutate state
    }
#undef READ_PACKET
}
} // namespace mmo::qtclient
