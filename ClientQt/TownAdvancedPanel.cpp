#include "TownAdvancedPanel.h"

#include <QAbstractItemView>
#include <QByteArray>
#include <QComboBox>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QPushButton>
#include <QSignalBlocker>
#include <QStringList>
#include <QTableWidget>
#include <QVBoxLayout>
#include <algorithm>
#include <utility>

namespace mmo::qtclient {
namespace {
namespace aw = TownAdvancedWire;
namespace ce = CompanionEffects;

QString name(const aw::Name& value)
{
    const auto end = std::find(value.begin(),value.end(),'\0');
    return QString::fromUtf8(value.data(),qsizetype(end-value.begin()));
}
bool utf8Name(const aw::Name& value)
{
    if (!aw::ValidName(value)) return false;
    const auto end = std::find(value.begin(),value.end(),'\0');
    const QByteArray raw(value.data(),qsizetype(end-value.begin()));
    return QString::fromUtf8(raw).toUtf8() == raw;
}
QString tenureText(ce::Tenure value)
{
    switch (value) {
    case ce::Tenure::SevenDays: return QStringLiteral("7 天");
    case ce::Tenure::ThirtyDays: return QStringLiteral("30 天");
    case ce::Tenure::Permanent: return QStringLiteral("永久");
    }
    return {};
}
QString currencyText(TownItemRules::Currency value)
{ return value == TownItemRules::Currency::Gold ? QStringLiteral("金幣") : QStringLiteral("點數"); }
QString remainingText(const ce::OwnedCompanion& pet,std::uint64_t epoch)
{
    if (pet.tenure == ce::Tenure::Permanent) return QStringLiteral("永久");
    if (!ce::IsActive(pet,epoch)) return QStringLiteral("已到期");
    const auto seconds = (pet.expiresAtMs-epoch+999)/1000;
    if (seconds >= 86400) return QStringLiteral("%1 天 %2 小時").arg(qulonglong(seconds/86400)).arg(qulonglong((seconds%86400)/3600));
    if (seconds >= 3600) return QStringLiteral("%1 小時 %2 分").arg(qulonglong(seconds/3600)).arg(qulonglong((seconds%3600)/60));
    if (seconds >= 60) return QStringLiteral("%1 分 %2 秒").arg(qulonglong(seconds/60)).arg(qulonglong(seconds%60));
    return QStringLiteral("%1 秒").arg(qulonglong(seconds));
}
QString effectText(const ce::Effect& effect)
{
    switch (effect.kind) {
    case ce::EffectKind::AutoLoot: return QStringLiteral("自動拾取半徑 %1 格").arg(double(effect.value)/1000.0,0,'f',3);
    case ce::EffectKind::ExperienceBonus: return QStringLiteral("經驗加成 %1%").arg(double(effect.value)/100.0,0,'f',2);
    case ce::EffectKind::AssistAttack: return QStringLiteral("協助攻擊 %1").arg(qulonglong(effect.value));
    case ce::EffectKind::AssistHeal: return QStringLiteral("協助治療 %1").arg(qulonglong(effect.value));
    case ce::EffectKind::ArmorPenetration: return QStringLiteral("護甲穿透 %1").arg(qulonglong(effect.value));
    case ce::EffectKind::MagicProc: return QStringLiteral("技能 %1，觸發率 %2%").arg(effect.skillId).arg(double(effect.chanceBasisPoints)/100.0,0,'f',2);
    default: return {};
    }
}
QTableWidget* table(QWidget* parent,const char* object,const QStringList& columns)
{
    auto* result = new QTableWidget(parent);
    result->setObjectName(QString::fromLatin1(object)); result->setColumnCount(int(columns.size()));
    result->setHorizontalHeaderLabels(columns);
    result->setSelectionBehavior(QAbstractItemView::SelectRows);
    result->setSelectionMode(QAbstractItemView::SingleSelection);
    result->setEditTriggers(QAbstractItemView::NoEditTriggers);
    result->verticalHeader()->hide(); result->horizontalHeader()->setStretchLastSection(true);
    result->setMinimumHeight(110);
    return result;
}
}

TownAdvancedPanel::TownAdvancedPanel(QWidget* parent) : QWidget(parent)
{
    setObjectName(QStringLiteral("townAdvancedPanel"));
    auto* layout = new QVBoxLayout(this);
    npc_ = new QLabel(this); npc_->setObjectName(QStringLiteral("advancedNpc")); layout->addWidget(npc_);
    wallet_ = new QLabel(this); wallet_->setObjectName(QStringLiteral("advancedWallet")); layout->addWidget(wallet_);
    auto* goddess = new QGroupBox(QStringLiteral("女神祝福"),this);
    auto* goddessLayout = new QVBoxLayout(goddess);
    auto* explanation = new QLabel(QStringLiteral("向女神請求恢復；生命、魔力與狀態以伺服器回覆為準。"),goddess);
    explanation->setWordWrap(true); goddessLayout->addWidget(explanation);
    restore_ = new QPushButton(QStringLiteral("請求恢復"),goddess);
    restore_->setObjectName(QStringLiteral("advancedRestore")); goddessLayout->addWidget(restore_); layout->addWidget(goddess);
    auto* pets = new QGroupBox(QStringLiteral("寵物服務"),this); auto* petLayout = new QVBoxLayout(pets);
    catalog_ = table(pets,"advancedCatalog",{QStringLiteral("寵物"),QStringLiteral("效果（由伺服器結算）")}); petLayout->addWidget(catalog_);
    auto* purchase = new QHBoxLayout;
    tenure_ = new QComboBox(pets); tenure_->setObjectName(QStringLiteral("advancedTenure"));
    for (const auto tenure : {ce::Tenure::SevenDays,ce::Tenure::ThirtyDays,ce::Tenure::Permanent}) tenure_->addItem(tenureText(tenure),int(tenure));
    purchase->addWidget(tenure_); price_ = new QLabel(pets); price_->setObjectName(QStringLiteral("advancedPrice")); purchase->addWidget(price_,1);
    buy_ = new QPushButton(QStringLiteral("購買／續期"),pets); buy_->setObjectName(QStringLiteral("advancedBuy")); purchase->addWidget(buy_); petLayout->addLayout(purchase);
    roster_ = table(pets,"advancedRoster",{QStringLiteral("持有寵物"),QStringLiteral("期限"),QStringLiteral("剩餘時間（伺服器快照）"),QStringLiteral("召喚狀態")}); petLayout->addWidget(roster_);
    auto* actions = new QHBoxLayout;
    summon_ = new QPushButton(QStringLiteral("召喚"),pets); summon_->setObjectName(QStringLiteral("advancedSummon"));
    dismiss_ = new QPushButton(QStringLiteral("收回"),pets); dismiss_->setObjectName(QStringLiteral("advancedDismiss"));
    actions->addWidget(summon_); actions->addWidget(dismiss_); petLayout->addLayout(actions); layout->addWidget(pets);
    status_ = new QLabel(this); status_->setObjectName(QStringLiteral("advancedStatus")); status_->setWordWrap(true); layout->addWidget(status_);
    connect(catalog_,&QTableWidget::itemSelectionChanged,this,[this] { refreshAvailability(); });
    connect(roster_,&QTableWidget::itemSelectionChanged,this,[this] { refreshAvailability(); });
    connect(tenure_,&QComboBox::currentIndexChanged,this,[this] { refreshAvailability(); });
    connect(restore_,&QPushButton::clicked,this,[this] { requestRestore(); });
    connect(buy_,&QPushButton::clicked,this,[this] { requestBuy(); });
    connect(summon_,&QPushButton::clicked,this,[this] { requestSummon(); });
    connect(dismiss_,&QPushButton::clicked,this,[this] { requestDismiss(); });
    renderView();
}
bool TownAdvancedPanel::validView(const View& value)
{
    if (value.npcName.contains(QChar('\0')) || value.resultText.contains(QChar('\0')) || value.npcName.size()>128 || value.resultText.size()>1024 ||
        QString::fromUtf8(value.npcName.toUtf8())!=value.npcName || QString::fromUtf8(value.resultText.toUtf8())!=value.resultText) return false;
    if (value.contextOpen && (!aw::v1::ValidNpcId(value.npcId) || !value.contextId || !aw::ValidServiceMask(value.services))) return false;
    if (value.walletKnown && !TownItemRules::ValidBalance(value.wallet)) return false;
    if (value.catalogKnown) {
        if (!aw::Valid(value.catalog)) return false;
        for (const auto& entry : value.catalog.entries) if (!utf8Name(entry.name)) return false;
        if (value.contextOpen && (value.services&aw::Pet) &&
            (value.catalog.npcId!=value.npcId || value.catalog.contextId!=value.contextId)) return false;
    }
    return !value.rosterKnown || aw::Valid(value.roster);
}
bool TownAdvancedPanel::setView(const View& value)
{
    if (!validView(value)) return false;
    view_ = value; renderView(); return true;
}
void TownAdvancedPanel::setRestoreHandler(RestoreHandler handler) { restoreHandler_=std::move(handler); refreshAvailability(); }
void TownAdvancedPanel::setBuyHandler(BuyHandler handler) { buyHandler_=std::move(handler); refreshAvailability(); }
void TownAdvancedPanel::setSummonHandler(PetHandler handler) { summonHandler_=std::move(handler); refreshAvailability(); }
void TownAdvancedPanel::setDismissHandler(PetHandler handler) { dismissHandler_=std::move(handler); refreshAvailability(); }
bool TownAdvancedPanel::ready() const
{ return view_.enabled&&view_.accepted&&view_.connected&&view_.inGame&&view_.alive&&!view_.pending; }
bool TownAdvancedPanel::contextReady(std::uint32_t service) const
{ return ready()&&view_.contextOpen&&view_.inRange&&(view_.services&service); }
const aw::CatalogEntry* TownAdvancedPanel::selectedCatalog() const
{
    const auto row = catalog_->currentRow();
    return view_.catalogKnown && row>=0 && std::size_t(row)<view_.catalog.entries.size() ? &view_.catalog.entries[std::size_t(row)] : nullptr;
}
const ce::OwnedCompanion* TownAdvancedPanel::selectedPet() const
{
    const auto row = roster_->currentRow();
    return view_.rosterKnown && row>=0 && std::size_t(row)<view_.roster.pets.size() ? &view_.roster.pets[std::size_t(row)] : nullptr;
}
ce::Tenure TownAdvancedPanel::selectedTenure() const
{ return static_cast<ce::Tenure>(tenure_->currentData().toInt()); }
std::uint64_t TownAdvancedPanel::selectedPrice() const
{
    const auto* entry = selectedCatalog(); if (!entry) return 0;
    switch (selectedTenure()) {
    case ce::Tenure::SevenDays: return entry->price7;
    case ce::Tenure::ThirtyDays: return entry->price30;
    case ce::Tenure::Permanent: return entry->pricePermanent;
    }
    return 0;
}
bool TownAdvancedPanel::restoreAllowed() const
{ return bool(restoreHandler_)&&contextReady(aw::Goddess); }
bool TownAdvancedPanel::buyAllowed() const
{
    const auto* entry = selectedCatalog(); const auto price = selectedPrice();
    if (!buyHandler_ || !contextReady(aw::Pet) || !view_.walletKnown || !entry || !price ||
        view_.catalog.npcId!=view_.npcId || view_.catalog.contextId!=view_.contextId) return false;
    if (view_.rosterKnown)
        for (const auto& pet : view_.roster.pets)
            if (pet.catalogId==entry->catalogId && pet.tenure==ce::Tenure::Permanent) return false;
    const auto balance = entry->currency==TownItemRules::Currency::Gold ? view_.wallet.gold : view_.wallet.points;
    return price<=balance;
}
bool TownAdvancedPanel::summonAllowed() const
{
    const auto* pet=selectedPet();
    return bool(summonHandler_)&&ready()&&view_.allowRosterActions&&pet&&
        ce::IsActive(*pet,view_.roster.serverEpochMs)&&view_.roster.activeUid==0;
}
bool TownAdvancedPanel::dismissAllowed() const
{
    const auto* pet=selectedPet();
    return bool(dismissHandler_)&&ready()&&view_.allowRosterActions&&pet&&view_.roster.activeUid==pet->instanceUid;
}
void TownAdvancedPanel::renderView()
{
    const auto* selectedCatalogItem=catalog_->currentRow()>=0 ? catalog_->item(catalog_->currentRow(),0) : nullptr;
    const auto* selectedRosterItem=roster_->currentRow()>=0 ? roster_->item(roster_->currentRow(),0) : nullptr;
    const auto selectedId=selectedCatalogItem ? selectedCatalogItem->data(Qt::UserRole).toULongLong() : 0;
    const auto selectedUid=selectedRosterItem ? selectedRosterItem->data(Qt::UserRole).toULongLong() : 0;
    const QSignalBlocker catalogSignals(catalog_),rosterSignals(roster_);
    npc_->setText(view_.contextOpen ? QStringLiteral("服務對象：%1").arg(view_.npcName.isEmpty()?QStringLiteral("NPC %1").arg(view_.npcId):view_.npcName) : QStringLiteral("尚未開啟服務對話"));
    wallet_->setText(view_.walletKnown ? QStringLiteral("金幣：%1　點數：%2").arg(qulonglong(view_.wallet.gold)).arg(qulonglong(view_.wallet.points)) : QStringLiteral("金幣：—　點數：—"));
    catalog_->setRowCount(0); catalog_->setRowCount(view_.catalogKnown ? int(view_.catalog.entries.size()) : 0);
    for (int row=0;row<catalog_->rowCount();++row) {
        const auto& entry=view_.catalog.entries[std::size_t(row)]; auto* item=new QTableWidgetItem(name(entry.name));
        item->setData(Qt::UserRole,qulonglong(entry.catalogId)); catalog_->setItem(row,0,item);
        QStringList effects; for (const auto& effect : entry.effects) effects.push_back(effectText(effect));
        catalog_->setItem(row,1,new QTableWidgetItem(effects.isEmpty()?QStringLiteral("無附加效果"):effects.join(QStringLiteral("；"))));
        if (entry.catalogId==selectedId) catalog_->setCurrentCell(row,0);
    }
    roster_->setRowCount(0); roster_->setRowCount(view_.rosterKnown ? int(view_.roster.pets.size()) : 0);
    for (int row=0;row<roster_->rowCount();++row) {
        const auto& pet=view_.roster.pets[std::size_t(row)]; QString display=QStringLiteral("寵物 #%1").arg(pet.catalogId);
        if (view_.catalogKnown)
            for (const auto& entry : view_.catalog.entries) if (entry.catalogId==pet.catalogId) { display=name(entry.name); break; }
        auto* item=new QTableWidgetItem(display); item->setData(Qt::UserRole,qulonglong(pet.instanceUid)); roster_->setItem(row,0,item);
        roster_->setItem(row,1,new QTableWidgetItem(tenureText(pet.tenure)));
        roster_->setItem(row,2,new QTableWidgetItem(remainingText(pet,view_.roster.serverEpochMs)));
        roster_->setItem(row,3,new QTableWidgetItem(view_.roster.activeUid==pet.instanceUid?QStringLiteral("已召喚"):QStringLiteral("未召喚")));
        if (pet.instanceUid==selectedUid) roster_->setCurrentCell(row,0);
    }
    refreshAvailability();
}
void TownAdvancedPanel::refreshAvailability()
{
    const auto* entry=selectedCatalog(); const auto price=selectedPrice();
    price_->setText(entry ? (price ? QStringLiteral("%1 %2").arg(qulonglong(price)).arg(currencyText(entry->currency)) : QStringLiteral("未提供此期限")) : QStringLiteral("選擇寵物與期限"));
    restore_->setEnabled(restoreAllowed()); buy_->setEnabled(buyAllowed()); summon_->setEnabled(summonAllowed()); dismiss_->setEnabled(dismissAllowed());
    catalog_->setEnabled(ready()&&view_.catalogKnown); roster_->setEnabled(ready()&&view_.rosterKnown); tenure_->setEnabled(ready()&&view_.catalogKnown);
    if (view_.pending) status_->setText(QStringLiteral("等待伺服器確認…"));
    else if (!view_.enabled || !view_.accepted) status_->setText(QStringLiteral("進階城鎮服務尚未開放"));
    else if (!view_.connected || !view_.inGame) status_->setText(QStringLiteral("請先連線並進入遊戲"));
    else if (!view_.alive) status_->setText(QStringLiteral("角色死亡時無法使用服務"));
    else if (!view_.resultText.isEmpty()) status_->setText(view_.resultText);
    else if (view_.contextOpen && !view_.inRange) status_->setText(QStringLiteral("請靠近服務對象"));
    else status_->setText(QStringLiteral("選擇服務；結果以伺服器確認為準。"));
}
void TownAdvancedPanel::requestRestore() { if (restoreAllowed()) restoreHandler_(); }
void TownAdvancedPanel::requestBuy()
{
    if (!buyAllowed()) return;
    const auto* entry=selectedCatalog(); buyHandler_(entry->catalogId,selectedTenure(),entry->currency);
}
void TownAdvancedPanel::requestSummon() { if (summonAllowed()) summonHandler_(selectedPet()->instanceUid); }
void TownAdvancedPanel::requestDismiss() { if (dismissAllowed()) dismissHandler_(selectedPet()->instanceUid); }

} // namespace mmo::qtclient
