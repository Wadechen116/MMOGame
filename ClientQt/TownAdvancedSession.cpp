#include "GameSession.h"
#include <algorithm>
#include <cmath>

namespace mmo::qtclient {
namespace {
namespace aw = TownAdvancedWire;
template<class T, std::size_t N> QByteArray encoded(const T& value, aw::Body<N>& body)
{
    if (!aw::Encode(value,body)) return {};
    return QByteArray(reinterpret_cast<const char*>(body.data()),qsizetype(body.size()));
}
bool wireName(const aw::Name& name,QString& out)
{
    if (!aw::ValidName(name)) return false;
    const QByteArray raw(name.data());
    out = QString::fromUtf8(raw); return out.toUtf8() == raw;
}
}
bool GameSession::advancedTownAccepted() const
{
    return edinburghOutskirtsAccepted() || (releaseHello_.CanAuthenticate() && TownAdvancedProfile::SessionAccepted(advancedTownProfile_,
        TownAdvancedProfile::kClientBuild,TownAdvancedProfile::kReleaseProtocolVersion,releaseHello_.AcceptedBuild()));
}
void GameSession::initializeAdvancedTown()
{
    advancedTownTimeout_.setSingleShot(true); advancedTownTimeout_.setInterval(5000);
    connect(&advancedTownTimeout_,&QTimer::timeout,this,[this] {
        advancedTown_.RetirePending();
        advancedTownStatus = QStringLiteral("尚未收到完整確認，請重新開啟服務以更新資料。");
        notify(TownChanged);
    });
}
void GameSession::resetAdvancedTown()
{
    advancedTownTimeout_.stop(); advancedTown_.Reset(advancedTownAccepted());
    townPetCatalog = {}; townPetCatalogKnown = false; townPetCatalogBody_.clear(); advancedTownStatus.clear();
}
void GameSession::retireAdvancedTownDialog()
{
    using Kind = mmo::client::TownAdvancedState::Kind;
    const bool contextual = advancedTown_.PendingKind() == Kind::Goddess || advancedTown_.PendingKind() == Kind::Buy;
    if (contextual || !advancedTown_.Pending()) {
        advancedTownTimeout_.stop(); advancedTown_.RetirePending(); advancedTownStatus.clear();
    }
    townPetCatalog = {}; townPetCatalogKnown = false; townPetCatalogBody_.clear();
}
bool GameSession::sendAdvancedTown(uint16_t opcode,const QByteArray& body)
{
    if (body.isEmpty() || !wire.send(static_cast<PacketType>(opcode),body)) {
        advancedTown_.RetirePending(); return false;
    }
    townLastRequestId = advancedTown_.PendingRequestId();
    advancedTownStatus = QStringLiteral("等待伺服器確認…");
    advancedTownTimeout_.start(); notify(TownChanged); return true;
}
bool GameSession::restoreAtGoddess()
{
    if (!advancedTownAccepted() || !townCanRequest() || townRequestPending() || equipmentRequestPending() ||
        !townDialogOpen || !(townDialog.services & aw::Goddess) || !townInRange(townDialog.npcId)) return false;
    const aw::GoddessRestore request{nextTownRequest(),townDialog.npcId,townDialog.contextId};
    aw::GoddessRestoreBody body{}; const auto bytes = encoded(request,body);
    if (bytes.isEmpty() || !advancedTown_.Begin(request)) return false;
    return sendAdvancedTown(aw::kGoddessRestoreOpcode,bytes);
}
bool GameSession::buyTownPet(uint32_t catalogId,CompanionEffects::Tenure tenure,TownItemRules::Currency currency)
{
    if (!advancedTownAccepted() || !townCanRequest() || townRequestPending() || equipmentRequestPending() ||
        !townDialogOpen || !(townDialog.services & aw::Pet) || !townInRange(townDialog.npcId) ||
        !townPetCatalogKnown || !townWalletKnown || !CompanionEffects::Valid(tenure) ||
        !TownItemRules::ValidCurrency(uint8_t(currency)) || townPetCatalog.npcId != townDialog.npcId ||
        townPetCatalog.contextId != townDialog.contextId) return false;
    const auto entry = std::find_if(townPetCatalog.entries.cbegin(),townPetCatalog.entries.cend(),
        [catalogId](const aw::CatalogEntry& value) { return value.catalogId == catalogId; });
    if (entry == townPetCatalog.entries.cend() || entry->currency != currency) return false;
    const uint64_t price = tenure == CompanionEffects::Tenure::Permanent ? entry->pricePermanent :
        tenure == CompanionEffects::Tenure::SevenDays ? entry->price7 : entry->price30;
    const uint64_t balance = currency == TownItemRules::Currency::Gold ? townWallet.balance.gold : townWallet.balance.points;
    if (!price || price > balance) return false;
    if (!advancedTown_.HasWallet()) {
        if (advancedTown_.Apply(townWallet) == mmo::client::TownAdvancedState::Update::Rejected) return false;
    }
    const aw::PetBuy request{nextTownRequest(),townDialog.npcId,townDialog.contextId,catalogId,tenure,currency};
    aw::PetBuyBody body{}; const auto bytes = encoded(request,body);
    if (bytes.isEmpty() || !advancedTown_.Begin(request)) return false;
    return sendAdvancedTown(aw::kPetBuyOpcode,bytes);
}
bool GameSession::summonTownPet(uint64_t uid)
{
    if (!advancedTownAccepted() || !townCanRequest() || townRequestPending() || equipmentRequestPending() ||
        !advancedTown_.HasRoster()) return false;
    const aw::PetSummon request{nextTownRequest(),advancedTown_.Roster().revision,uid};
    aw::PetSummonBody body{}; const auto bytes = encoded(request,body);
    if (bytes.isEmpty() || !advancedTown_.Begin(request)) return false;
    return sendAdvancedTown(aw::kPetSummonOpcode,bytes);
}
bool GameSession::dismissTownPet(uint64_t uid)
{
    if (!advancedTownAccepted() || !townCanRequest() || townRequestPending() || equipmentRequestPending() ||
        !advancedTown_.HasRoster()) return false;
    const aw::PetDismiss request{nextTownRequest(),advancedTown_.Roster().revision,uid};
    aw::PetDismissBody body{}; const auto bytes = encoded(request,body);
    if (bytes.isEmpty() || !advancedTown_.Begin(request)) return false;
    return sendAdvancedTown(aw::kPetDismissOpcode,bytes);
}
void GameSession::advancedTownUpdated(mmo::client::TownAdvancedState::Update update)
{
    using U = mmo::client::TownAdvancedState::Update;
    if (update == U::Completed || update == U::Refused || update == U::Stale) {
        advancedTownTimeout_.stop();
        if (update == U::Stale) advancedTownStatus = QStringLiteral("資料已更新，請重新查看目前的寵物狀態。");
        else if (update == U::Refused) {
            advancedTownStatus = QStringLiteral("伺服器未接受操作，請確認距離、狀態與服務條件。");
        } else advancedTownStatus = QStringLiteral("伺服器已確認操作。");
    }
    // Pet result balances are correlation data only. The Wallet packet remains
    // the authority displayed by the host; Goddess never predicts HP or MP.
    notify(TownChanged);
}
bool GameSession::receiveAdvancedTown(PacketType type,const QByteArray& bytes)
{
    const auto opcode = uint16_t(type); const auto* data = bytes.constData(); const auto size = std::size_t(bytes.size());
    if (opcode == aw::kNpcSpawnV2Opcode) {
        aw::NpcSpawnV2 value{}; if (!aw::Decode(data,size,value)) return false;
        if (value.mapId != mapId) return true;
        if (!townNpcs.contains(value.npcId) && townNpcs.size() >= 4096) return false;
        TownNpc npc; if (!wireName(value.name,npc.name)) return false;
        npc.id = value.npcId; npc.mapId = value.mapId; npc.position = {value.x,value.y};
        npc.services = value.services; npc.shopTableId = value.shopTableId; npc.facing = value.facing; npc.radius = value.radius;
        const auto old = townNpcs.constFind(npc.id);
        if (old != townNpcs.cend() && townDialogOpen && townDialog.npcId == npc.id &&
            (old->services != npc.services || old->shopTableId != npc.shopTableId || old->position != npc.position || old->radius != npc.radius))
            clearTownDialogState();
        townNpcs.insert(npc.id,npc); notify(TownChanged|World); return true;
    }
    if (opcode == aw::kDialogOpenV2Opcode) {
        aw::DialogOpenV2 value{}; if (!aw::Decode(data,size,value)) return false;
        const auto pending = townPending_.constFind(value.requestId);
        if (pending == townPending_.cend()) return true;
        if (pending->opcode != TownServicesWire::kInteractOpcode || pending->npcId != value.npcId) return false;
        const auto npc = townNpcs.constFind(value.npcId);
        if (npc == townNpcs.cend() || !townInRange(value.npcId) || isDead()) return true;
        if (npc->services != value.services || npc->shopTableId != value.shopTableId) return false;
        clearTownDialogState();
        townDialog = {value.requestId,value.npcId,value.contextId,value.services,value.shopTableId}; townDialogOpen = true;
        notify(TownChanged); return true;
    }
    if (opcode == aw::kPetCatalogOpcode) {
        aw::PetCatalog value{}; if (!aw::Decode(data,size,value)) return false;
        if (!townDialogOpen || value.npcId != townDialog.npcId || value.contextId != townDialog.contextId) return true;
        if (!(townDialog.services & aw::Pet)) return false;
        for (const auto& entry : value.entries) { QString name; if (!wireName(entry.name,name)) return false; }
        if (townPetCatalogKnown && value.revision < townPetCatalog.revision) return true;
        if (townPetCatalogKnown && value.revision == townPetCatalog.revision) return townPetCatalogBody_ == bytes;
        townPetCatalog = std::move(value); townPetCatalogKnown = true; townPetCatalogBody_ = bytes; notify(TownChanged); return true;
    }
    if (opcode == aw::kPetRosterOpcode) {
        aw::PetRoster value{}; if (!aw::Decode(data,size,value)) return false;
        if (isDead()) return true;
        if (advancedTown_.HasRoster() && value.revision < advancedTown_.Roster().revision) return true;
        const auto update = advancedTown_.Apply(value);
        if (update == mmo::client::TownAdvancedState::Update::Rejected) return false;
        advancedTownUpdated(update); return true;
    }
    if (opcode == aw::kGoddessResultOpcode) {
        aw::GoddessResult value{}; if (!aw::Decode(data,size,value)) return false;
        if (!advancedTown_.Pending() || value.requestId != advancedTown_.PendingRequestId()) return true; // retired episode/context
        const auto update = advancedTown_.Apply(value);
        if (update == mmo::client::TownAdvancedState::Update::Rejected) return false;
        advancedTownUpdated(update); return true;
    }
    if (opcode == aw::kPetResultOpcode) {
        aw::PetResult value{}; if (!aw::Decode(data,size,value)) return false;
        if (!advancedTown_.Pending() || value.requestId != advancedTown_.PendingRequestId()) return true;
        const auto update = advancedTown_.Apply(value);
        if (update == mmo::client::TownAdvancedState::Update::Rejected) return false;
        advancedTownUpdated(update); return true;
    }
    return false;
}
} // namespace mmo::qtclient
