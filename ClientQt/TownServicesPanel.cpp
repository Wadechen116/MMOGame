#include "TownServicesPanel.h"
#include "UiLocalization.h"

#include <QHeaderView>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QSpinBox>
#include <QSignalBlocker>
#include <QStandardItemModel>
#include <QTableWidget>
#include <QTabWidget>
#include <QVBoxLayout>
#include <algorithm>
#include <set>
#include <utility>

namespace mmo::qtclient {
namespace {
QString number(std::uint64_t value) { return QString::number(qulonglong(value)); }
QTableWidget* table(QWidget* parent, const char* name, const QStringList& headers)
{
    auto* result = new QTableWidget(parent);
    result->setObjectName(QString::fromLatin1(name));
    result->setColumnCount(headers.size()); result->setHorizontalHeaderLabels(headers);
    result->setSelectionBehavior(QAbstractItemView::SelectRows);
    result->setSelectionMode(QAbstractItemView::SingleSelection);
    result->setEditTriggers(QAbstractItemView::NoEditTriggers);
    result->verticalHeader()->hide(); result->horizontalHeader()->setStretchLastSection(true);
    return result;
}
const char* const slotNames[] = {"Main hand", "Off hand", "Helmet", "Chest", "Gloves", "Legs", "Boots", "Belt",
    "Necklace", "Earring (left)", "Earring (right)", "Bracelet (left)", "Bracelet (right)",
    "Ring (left)", "Ring (right)", "Wings", "Mount", "Reserved", "Reserved", "Reserved"};
}

TownClassSelector::TownClassSelector(QWidget* parent) : QComboBox(parent)
{
    setObjectName(QStringLiteral("townClassSelector"));
    for (std::uint32_t raw = 0; raw < CharacterClassMetadata::Count; ++raw)
        addItem(uiText(CharacterClassMetadata::Name(raw)), QVariant::fromValue(raw));
    connect(this, &QComboBox::currentIndexChanged, this, [this](int raw) {
        if (!CharacterClassMetadata::SupportsClass(std::uint32_t(raw), townAccepted_)) {
            const QSignalBlocker guard(this); setCurrentIndex(0);
        }
    });
    setTownAccepted(false);
}
void TownClassSelector::setTownAccepted(bool accepted)
{
    townAccepted_ = accepted;
    if (auto* standard = qobject_cast<QStandardItemModel*>(model()))
        if (auto* sniper = standard->item(int(CharacterClass::Sniper))) sniper->setEnabled(accepted);
    if (!CharacterClassMetadata::SupportsClass(std::uint32_t(currentIndex()), accepted)) setCurrentIndex(0);
}
bool TownClassSelector::selectClass(std::uint32_t rawClass)
{
    if (!CharacterClassMetadata::SupportsClass(rawClass, townAccepted_)) return false;
    setCurrentIndex(int(rawClass)); return true;
}
std::uint32_t TownClassSelector::selectedClass() const
{
    const auto raw = std::uint32_t(currentIndex());
    return CharacterClassMetadata::SupportsClass(raw, townAccepted_) ? raw : 0;
}

TownServicesPanel::TownServicesPanel(QWidget* parent) : QWidget(parent)
{
    setObjectName(QStringLiteral("townServicesPanel"));
    auto* layout = new QVBoxLayout(this);
    auto* balances = new QHBoxLayout;
    gold_ = new QLabel(this); gold_->setObjectName(QStringLiteral("townGold"));
    points_ = new QLabel(this); points_->setObjectName(QStringLiteral("townPoints"));
    balances->addWidget(gold_); balances->addWidget(points_); balances->addStretch(); layout->addLayout(balances);
    npc_ = new QLabel(this); npc_->setObjectName(QStringLiteral("townNpc")); npc_->setTextFormat(Qt::PlainText); layout->addWidget(npc_);
    status_ = new QLabel(this); status_->setObjectName(QStringLiteral("townStatus")); status_->setTextFormat(Qt::PlainText); layout->addWidget(status_);
    auto* tabs = new QTabWidget(this); tabs->setObjectName(QStringLiteral("townTabs")); layout->addWidget(tabs);
    auto* shopPage = new QWidget(tabs); auto* shopLayout = new QVBoxLayout(shopPage);
    currency_ = new QComboBox(shopPage); currency_->setObjectName(QStringLiteral("townCurrency"));
    currency_->addItems({uiText("Gold"), uiText("Points")}); shopLayout->addWidget(currency_);
    shop_ = table(shopPage, "townShopItems", {uiText("Item"), uiText("Gold"), uiText("Points"), uiText("Level")}); shopLayout->addWidget(shop_);
    auto* buyRow = new QHBoxLayout;
    buyQuantity_ = new QSpinBox(shopPage); buyQuantity_->setObjectName(QStringLiteral("townBuyQuantity"));
    buyQuantity_->setRange(1, int(MaximumQuantity));
    buy_ = new QPushButton(uiText("Buy"), shopPage); buy_->setObjectName(QStringLiteral("townBuy"));
    buyRow->addWidget(buyQuantity_); buyRow->addWidget(buy_); shopLayout->addLayout(buyRow);
    inventory_ = table(shopPage, "townInventoryItems", {uiText("Item"), uiText("Quantity"), uiText("Gold"), uiText("Points")}); shopLayout->addWidget(inventory_);
    auto* sellRow = new QHBoxLayout;
    sellQuantity_ = new QSpinBox(shopPage); sellQuantity_->setObjectName(QStringLiteral("townSellQuantity"));
    sellQuantity_->setRange(1, int(MaximumQuantity));
    sell_ = new QPushButton(uiText("Sell"), shopPage); sell_->setObjectName(QStringLiteral("townSell"));
    sellRow->addWidget(sellQuantity_); sellRow->addWidget(sell_); shopLayout->addLayout(sellRow);
    tabs->addTab(shopPage, uiText("Shop"));
    equipment_ = table(tabs, "townEquipment", {uiText("Slot"), uiText("Item"), uiText("Enhancement"), uiText("Sockets")});
    tabs->addTab(equipment_, uiText("Equipment"));
    connect(shop_, &QTableWidget::itemSelectionChanged, this, [this] { refreshAvailability(); });
    connect(inventory_, &QTableWidget::itemSelectionChanged, this, [this] { refreshAvailability(); });
    connect(buyQuantity_, &QSpinBox::valueChanged, this, [this] { refreshAvailability(); });
    connect(sellQuantity_, &QSpinBox::valueChanged, this, [this] { refreshAvailability(); });
    connect(currency_, &QComboBox::currentIndexChanged, this, [this] { refreshAvailability(); });
    connect(buy_, &QPushButton::clicked, this, [this] { requestBuy(); });
    connect(sell_, &QPushButton::clicked, this, [this] { requestSell(); });
    renderView();
}

bool TownServicesPanel::validName(const QString& value)
{
    return !value.trimmed().isEmpty() && value.toUtf8().size() <= 128 &&
        std::none_of(value.cbegin(), value.cend(), [](QChar c) { return c.unicode() < 32 || c.unicode() == 127; });
}
bool TownServicesPanel::validPrices(std::uint8_t currencies, std::uint64_t gold, std::uint64_t points)
{
    return currencies && !(currencies & ~3u) && gold <= TownItemRules::kMaxBalance && points <= TownItemRules::kMaxBalance &&
        ((currencies & 1u) || gold == 0) && ((currencies & 2u) || points == 0);
}
bool TownServicesPanel::validView(const View& value)
{
    if (!value.requestContext || !value.revision || !value.npcId || value.npcId > MaximumNpcId || !validName(value.npcName) ||
        !value.services || (value.services & ~KnownServices) || ((value.services & ShopService) && !value.shopId) ||
        !CharacterClassMetadata::Valid(value.characterClass) || !value.level || value.level > 1000 ||
        !TownItemRules::ValidBalance(value.wallet) || value.shop.size() > qsizetype(MaximumShopItems) ||
        value.inventory.size() > qsizetype(MaximumInventoryItems) ||
        !TownItemRules::ValidEquipmentWithMetadata(value.equipment, value.equipmentMetadata,
            static_cast<CharacterClass>(value.characterClass), value.level)) return false;
    if (!(value.services & ShopService) && (!value.shop.isEmpty() || value.shopId)) return false;
    std::set<std::uint32_t> catalog;
    for (const auto& item : value.shop) {
        if (!item.itemId || !catalog.insert(item.itemId).second || !validName(item.name) ||
            !TownItemRules::ValidItemMetadata(item.metadata) ||
            !validPrices(item.currencies, item.goldPrice, item.pointsPrice) ||
            !item.maximumQuantity || item.maximumQuantity > MaximumQuantity) return false;
    }
    std::set<std::uint32_t> inventorySlots;
    std::set<std::uint64_t> uids;
    for (std::size_t i = 0; i < TownItemRules::kActiveSlots; ++i) {
        const auto& item = value.equipment[i];
        if (!TownItemRules::EmptyItemInstance(item)) {
            if (!validName(value.equipmentNames[i])) return false;
            uids.insert(item.instanceUid);
        }
    }
    for (const auto& item : value.inventory) {
        if (item.inventorySlot >= MaximumInventoryItems || !inventorySlots.insert(item.inventorySlot).second ||
            !validName(item.name) || !TownItemRules::ValidItemMetadata(item.metadata) ||
            !TownItemRules::ValidItemInstance(item.instance) || TownItemRules::EmptyItemInstance(item.instance) ||
            item.instance.quantity > MaximumQuantity || !uids.insert(item.instance.instanceUid).second ||
            !validPrices(item.currencies, item.goldPrice, item.pointsPrice)) return false;
    }
    return true;
}

void TownServicesPanel::setTownAccepted(bool accepted)
{ townAccepted_ = accepted; if (!accepted) clearView(); else refreshAvailability(); }
void TownServicesPanel::setConnected(bool connected)
{ connected_ = connected; if (!connected) clearView(); else refreshAvailability(); }
void TownServicesPanel::setBuyHandler(Handler handler) { buyHandler_ = std::move(handler); refreshAvailability(); }
void TownServicesPanel::setSellHandler(Handler handler) { sellHandler_ = std::move(handler); refreshAvailability(); }
bool TownServicesPanel::applyAuthoritativeView(const View& value)
{
    if (!townAccepted_ || !connected_ || !validView(value)) return false;
    if (haveView_ && value.requestContext == view_.requestContext &&
        (value.revision < view_.revision || value.npcId != view_.npcId || value.shopId != view_.shopId)) return false;
    view_ = value; haveView_ = true; renderView(); return true;
}
void TownServicesPanel::clearView() { view_ = {}; haveView_ = false; renderView(); }
void TownServicesPanel::closeDialog()
{
    view_.requestContext = 0; view_.npcId = 0; view_.shopId = 0; view_.npcName.clear();
    view_.services = 0; view_.shop.clear(); renderView();
}
TownItemRules::Currency TownServicesPanel::selectedCurrency() const
{ return currency_->currentIndex() == 1 ? TownItemRules::Currency::Points : TownItemRules::Currency::Gold; }
bool TownServicesPanel::contextActive() const
{ return townAccepted_ && connected_ && haveView_ && view_.requestContext && view_.npcId && view_.shopId && view_.revision && (view_.services & ShopService); }
bool TownServicesPanel::totalPrice(std::uint64_t unit, std::uint32_t quantity, std::uint64_t& total)
{
    if (!quantity || (unit && quantity > TownItemRules::kMaxBalance / unit)) return false;
    total = unit * quantity; return true;
}
bool TownServicesPanel::buyAllowed() const
{
    const int row = shop_->currentRow();
    if (!contextActive() || !buyHandler_ || row < 0 || row >= view_.shop.size() || currency_->currentIndex() < 0 || currency_->currentIndex() > 1) return false;
    const auto& item = view_.shop[row]; const auto quantity = std::uint32_t(buyQuantity_->value());
    const auto currency = selectedCurrency(); const auto mask = 1u << unsigned(currency);
    if (!(item.currencies & mask) || quantity > item.maximumQuantity || view_.level < item.metadata.requiredLevel ||
        (TownItemRules::IsEquippable(item.metadata.type) && !(item.metadata.classMask & CharacterClassMetadata::Mask(view_.characterClass)))) return false;
    std::uint64_t cost = 0;
    return totalPrice(currency == TownItemRules::Currency::Gold ? item.goldPrice : item.pointsPrice, quantity, cost) &&
        cost <= (currency == TownItemRules::Currency::Gold ? view_.wallet.gold : view_.wallet.points);
}
bool TownServicesPanel::sellAllowed() const
{
    const int row = inventory_->currentRow();
    if (!contextActive() || !sellHandler_ || row < 0 || row >= view_.inventory.size() || currency_->currentIndex() < 0 || currency_->currentIndex() > 1) return false;
    const auto& item = view_.inventory[row]; const auto quantity = std::uint32_t(sellQuantity_->value());
    const auto currency = selectedCurrency();
    if (!(item.currencies & (1u << unsigned(currency))) || quantity > item.instance.quantity) return false;
    std::uint64_t payout = 0;
    const auto balance = currency == TownItemRules::Currency::Gold ? view_.wallet.gold : view_.wallet.points;
    return totalPrice(currency == TownItemRules::Currency::Gold ? item.goldPrice : item.pointsPrice, quantity, payout) &&
        payout <= TownItemRules::kMaxBalance - balance;
}

void TownServicesPanel::renderView()
{
    gold_->setText(uiText("Gold") + QStringLiteral(": ") + (haveView_ ? number(view_.wallet.gold) : QStringLiteral("—")));
    points_->setText(uiText("Points") + QStringLiteral(": ") + (haveView_ ? number(view_.wallet.points) : QStringLiteral("—")));
    npc_->setText(view_.requestContext ? view_.npcName : uiText("No NPC selected"));
    shop_->setRowCount(view_.shop.size());
    for (int row = 0; row < view_.shop.size(); ++row) {
        const auto& item = view_.shop[row];
        shop_->setItem(row, 0, new QTableWidgetItem(item.name));
        shop_->setItem(row, 1, new QTableWidgetItem(item.currencies & 1 ? number(item.goldPrice) : QStringLiteral("—")));
        shop_->setItem(row, 2, new QTableWidgetItem(item.currencies & 2 ? number(item.pointsPrice) : QStringLiteral("—")));
        shop_->setItem(row, 3, new QTableWidgetItem(QString::number(item.metadata.requiredLevel)));
    }
    inventory_->setRowCount(view_.inventory.size());
    for (int row = 0; row < view_.inventory.size(); ++row) {
        const auto& item = view_.inventory[row];
        auto* name = new QTableWidgetItem(item.name); name->setData(Qt::UserRole, QVariant::fromValue(qulonglong(item.instance.instanceUid)));
        inventory_->setItem(row, 0, name); inventory_->setItem(row, 1, new QTableWidgetItem(QString::number(item.instance.quantity)));
        inventory_->setItem(row, 2, new QTableWidgetItem(item.currencies & 1 ? number(item.goldPrice) : QStringLiteral("—")));
        inventory_->setItem(row, 3, new QTableWidgetItem(item.currencies & 2 ? number(item.pointsPrice) : QStringLiteral("—")));
    }
    equipment_->setRowCount(int(TownItemRules::kStorageSlots));
    for (std::size_t row = 0; row < TownItemRules::kStorageSlots; ++row) {
        const auto& item = view_.equipment[row]; const bool present = haveView_ && !TownItemRules::EmptyItemInstance(item);
        const QStringList cells{uiText(slotNames[row]), present ? view_.equipmentNames[row] : QStringLiteral("—"),
            present ? QStringLiteral("+%1").arg(item.enhance) : QStringLiteral("—"), present ? QString::number(item.socketCount) : QStringLiteral("—")};
        for (int column = 0; column < cells.size(); ++column) {
            auto* cell = new QTableWidgetItem(cells[column]);
            cell->setData(Qt::UserRole, QVariant::fromValue(qulonglong(item.instanceUid)));
            if (row >= TownItemRules::kActiveSlots) cell->setFlags(Qt::NoItemFlags);
            equipment_->setItem(int(row), column, cell);
        }
    }
    refreshAvailability();
}
void TownServicesPanel::refreshAvailability()
{
    buy_->setEnabled(buyAllowed()); sell_->setEnabled(sellAllowed());
    currency_->setEnabled(contextActive()); buyQuantity_->setEnabled(contextActive()); sellQuantity_->setEnabled(contextActive());
    status_->setText(contextActive() && (buyHandler_ || sellHandler_)
        ? uiText("Choose an item and quantity.") : uiText("Service unavailable"));
}
void TownServicesPanel::requestBuy()
{
    if (!buyAllowed()) return;
    const auto& item = view_.shop[shop_->currentRow()];
    const Request request{view_.requestContext, view_.revision, 0, view_.npcId, view_.shopId, item.itemId, 0, std::uint32_t(buyQuantity_->value()), selectedCurrency()};
    const auto handler = buyHandler_; handler(request);
}
void TownServicesPanel::requestSell()
{
    if (!sellAllowed()) return;
    const auto& item = view_.inventory[inventory_->currentRow()];
    const Request request{view_.requestContext, view_.revision, item.instance.instanceUid, view_.npcId, view_.shopId, item.instance.itemId, item.inventorySlot, std::uint32_t(sellQuantity_->value()), selectedCurrency()};
    const auto handler = sellHandler_; handler(request);
}
} // namespace mmo::qtclient
