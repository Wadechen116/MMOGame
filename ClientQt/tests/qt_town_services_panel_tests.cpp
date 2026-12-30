#include "TownServicesPanel.h"
#include <TownServicesWire.h>
#include "AppFonts.h"
#include "GameWindow.h"

#include <QLabel>
#include <QPushButton>
#include <QSpinBox>
#include <QStandardItemModel>
#include <QTableWidget>
#include <QtTest>
#include <limits>

using namespace mmo::qtclient;
namespace {
using Panel = TownServicesPanel;
Panel::View view()
{
    Panel::View value;
    value.requestContext = 0x1234567800000011ull; value.revision = 0x100000003ull;
    value.npcId = 3001; value.shopId = 81; value.services = Panel::ShopService;
    value.npcName = QStringLiteral("Armsmaster"); value.characterClass = 0; value.level = 25;
    value.wallet = {0x100000007ull, 0x200000009ull};
    Panel::ShopItem sword;
    sword.itemId = 8001; sword.name = QStringLiteral("Town Sword");
    sword.metadata = {ItemType::Weapon, WeaponClass::OneHandSword, 1, 1, 1};
    sword.currencies = 3; sword.goldPrice = 10; sword.pointsPrice = 7; sword.maximumQuantity = 8;
    value.shop.push_back(sword);
    Panel::OwnedItem potion;
    potion.inventorySlot = 7; potion.name = QStringLiteral("Tonic");
    potion.instance = {0xfedcba9876543210ull, 9001, 4, 0, 0, {}, 0};
    potion.metadata = {ItemType::Potion, WeaponClass::None, 0, 0, 1};
    potion.currencies = 3; potion.goldPrice = 2; potion.pointsPrice = 1;
    value.inventory.push_back(potion);
    value.equipment[3] = {0x8000000000000001ull, 8002, 1, 5, 1, {901,0,0,0}, 0};
    value.equipmentMetadata[3] = {ItemType::Armor, WeaponClass::None, 0, 1, 1};
    value.equipmentNames[3] = QStringLiteral("Town Chest");
    return value;
}
template<class T> T* child(Panel& panel, const char* name) { return panel.findChild<T*>(QString::fromLatin1(name)); }
QPushButton* buy(Panel& panel) { return child<QPushButton>(panel, "townBuy"); }
QPushButton* sell(Panel& panel) { return child<QPushButton>(panel, "townSell"); }
QTableWidget* shop(Panel& panel) { return child<QTableWidget>(panel, "townShopItems"); }
QTableWidget* inventory(Panel& panel) { return child<QTableWidget>(panel, "townInventoryItems"); }
bool present(Panel& panel, const Panel::View& value)
{ panel.setTownAccepted(true); panel.setConnected(true); return panel.applyAuthoritativeView(value); }
void forceClick(QPushButton* button)
{ QVERIFY(QMetaObject::invokeMethod(button, "clicked", Qt::DirectConnection, Q_ARG(bool, false))); }
}

class TownServicesPanelTests : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { configureOffscreenFonts(); }

    void sniperRequiresExplicitGateAndRevocationRetiresSelection()
    {
        TownClassSelector selector;
        QCOMPARE(selector.count(), 5); QCOMPARE(selector.selectedClass(), std::uint32_t(0));
        auto* model = qobject_cast<QStandardItemModel*>(selector.model()); QVERIFY(model);
        for (int i = 0; i < 4; ++i) { QVERIFY(model->item(i)->isEnabled()); QVERIFY(selector.selectClass(std::uint32_t(i))); }
        QVERIFY(!model->item(4)->isEnabled()); QVERIFY(!selector.selectClass(4));
        selector.setCurrentIndex(4); QCOMPARE(selector.currentIndex(), 0);
        selector.setTownAccepted(true); QVERIFY(model->item(4)->isEnabled()); QVERIFY(selector.selectClass(4));
        QCOMPARE(selector.selectedClass(), std::uint32_t(4));
        selector.setTownAccepted(false); QVERIFY(!model->item(4)->isEnabled());
        QCOMPARE(selector.currentIndex(), 0); QCOMPARE(selector.selectedClass(), std::uint32_t(0));
        QVERIFY(!selector.selectClass((std::numeric_limits<std::uint32_t>::max)()));
    }

    void loginFormContainsFiveClassSelectorWithSniperDisabled()
    {
        GameWindow window;
        auto* selector = window.findChild<QComboBox*>(QStringLiteral("townClassSelector"));
        QVERIFY(selector); QCOMPARE(selector->count(), 5); QCOMPARE(selector->currentIndex(), 0);
        auto* model = qobject_cast<QStandardItemModel*>(selector->model()); QVERIFY(model);
        for (int row = 0; row < 4; ++row) QVERIFY(model->item(row)->isEnabled());
        QCOMPARE(selector->itemData(4).toUInt(), uint(4));
        QVERIFY(!model->item(4)->isEnabled());
    }

    void defaultsAreUnknownAndNoCallbackCannotSpend()
    {
        Panel panel; const auto value = view();
        QVERIFY(!panel.applyAuthoritativeView(value)); QVERIFY(!buy(panel)->isEnabled()); QVERIFY(!sell(panel)->isEnabled());
        QVERIFY(child<QLabel>(panel, "townGold")->text().contains(QStringLiteral("—")));
        panel.setTownAccepted(true); QVERIFY(!panel.applyAuthoritativeView(value));
        panel.setConnected(true); QVERIFY(panel.applyAuthoritativeView(value));
        shop(panel)->setCurrentCell(0, 0); inventory(panel)->setCurrentCell(0, 0);
        QVERIFY(!buy(panel)->isEnabled()); QVERIFY(!sell(panel)->isEnabled());
        forceClick(buy(panel)); forceClick(sell(panel));
        QCOMPARE(panel.authoritativeView().wallet.gold, value.wallet.gold);
        QCOMPARE(panel.authoritativeView().wallet.points, value.wallet.points);
    }

    void walletAndEquipmentKeepHighBitsAndExactTownSlots()
    {
        Panel panel; const auto value = view(); QVERIFY(present(panel, value));
        QCOMPARE(child<QLabel>(panel, "townGold")->text().section(QStringLiteral(": "), 1), QString::number(qulonglong(value.wallet.gold)));
        QCOMPARE(child<QLabel>(panel, "townPoints")->text().section(QStringLiteral(": "), 1), QString::number(qulonglong(value.wallet.points)));
        auto* equipment = child<QTableWidget>(panel, "townEquipment"); QCOMPARE(equipment->rowCount(), 20);
        const QStringList expectedSlots{QStringLiteral("Main hand"),QStringLiteral("Off hand"),QStringLiteral("Helmet"),
            QStringLiteral("Chest"),QStringLiteral("Gloves"),QStringLiteral("Legs"),QStringLiteral("Boots"),QStringLiteral("Belt"),
            QStringLiteral("Necklace"),QStringLiteral("Earring (left)"),QStringLiteral("Earring (right)"),
            QStringLiteral("Bracelet (left)"),QStringLiteral("Bracelet (right)"),QStringLiteral("Ring (left)"),
            QStringLiteral("Ring (right)"),QStringLiteral("Wings"),QStringLiteral("Mount")};
        for (int row = 0; row < expectedSlots.size(); ++row) QCOMPARE(equipment->item(row,0)->text(), expectedSlots[row]);
        QCOMPARE(equipment->item(3,1)->text(), QStringLiteral("Town Chest"));
        QCOMPARE(equipment->item(3,1)->data(Qt::UserRole).toULongLong(), qulonglong(value.equipment[3].instanceUid));
        QCOMPARE(inventory(panel)->item(0,0)->data(Qt::UserRole).toULongLong(), qulonglong(value.inventory[0].instance.instanceUid));
        for (int row = 17; row < 20; ++row)
            for (int column = 0; column < equipment->columnCount(); ++column) {
                QVERIFY(!(equipment->item(row,column)->flags() & Qt::ItemIsEnabled));
                QVERIFY(!(equipment->item(row,column)->flags() & Qt::ItemIsSelectable));
            }
    }

    void buyAndSellTransmitIntentWithNoLocalBalanceMutation()
    {
        Panel panel; QVector<Panel::Request> buys, sells;
        panel.setBuyHandler([&](const auto& value) { buys.push_back(value); });
        panel.setSellHandler([&](const auto& value) { sells.push_back(value); });
        const auto value = view(); QVERIFY(present(panel, value));
        shop(panel)->setCurrentCell(0,0); inventory(panel)->setCurrentCell(0,0);
        child<QComboBox>(panel, "townCurrency")->setCurrentIndex(1);
        child<QSpinBox>(panel, "townBuyQuantity")->setValue(3);
        QVERIFY(buy(panel)->isEnabled()); forceClick(buy(panel)); QCOMPARE(buys.size(), 1);
        const auto request = buys.front();
        QCOMPARE(request.requestContext, value.requestContext); QCOMPARE(request.revision, value.revision);
        QCOMPARE(request.npcId, value.npcId); QCOMPARE(request.shopId, value.shopId);
        QCOMPARE(request.itemId, value.shop[0].itemId); QCOMPARE(request.quantity, std::uint32_t(3));
        QCOMPARE(int(request.currency), int(TownItemRules::Currency::Points)); QCOMPARE(request.instanceUid, std::uint64_t(0));
        child<QSpinBox>(panel, "townSellQuantity")->setValue(2);
        QVERIFY(sell(panel)->isEnabled()); forceClick(sell(panel)); QCOMPARE(sells.size(), 1);
        QCOMPARE(sells.front().instanceUid, value.inventory[0].instance.instanceUid);
        QCOMPARE(sells.front().inventorySlot, value.inventory[0].inventorySlot);
        QCOMPARE(sells.front().itemId, value.inventory[0].instance.itemId); QCOMPARE(sells.front().quantity, std::uint32_t(2));
        QCOMPARE(int(sells.front().currency), int(TownItemRules::Currency::Points));
        QCOMPARE(panel.authoritativeView().wallet.gold, value.wallet.gold); QCOMPARE(panel.authoritativeView().wallet.points, value.wallet.points);
        QCOMPARE(panel.authoritativeView().inventory[0].instance.quantity, std::uint32_t(4));
        QVERIFY(!child<QLabel>(panel, "townStatus")->text().contains(QStringLiteral("success"), Qt::CaseInsensitive));
    }

    void losingContextOrConnectionImmediatelyDisablesForcedClicks()
    {
        Panel panel; int calls = 0;
        panel.setBuyHandler([&](const auto&) { ++calls; }); panel.setSellHandler([&](const auto&) { ++calls; });
        const auto value = view(); QVERIFY(present(panel, value));
        shop(panel)->setCurrentCell(0,0); inventory(panel)->setCurrentCell(0,0); QVERIFY(buy(panel)->isEnabled());
        panel.closeDialog(); QVERIFY(!buy(panel)->isEnabled()); QVERIFY(!sell(panel)->isEnabled());
        forceClick(buy(panel)); forceClick(sell(panel)); QCOMPARE(calls, 0);
        QCOMPARE(panel.authoritativeView().wallet.gold, value.wallet.gold);
        QVERIFY(panel.applyAuthoritativeView(value)); shop(panel)->setCurrentCell(0,0); panel.setConnected(false);
        QVERIFY(!panel.hasAuthoritativeView()); forceClick(buy(panel)); forceClick(sell(panel)); QCOMPARE(calls, 0);
        QVERIFY(!panel.applyAuthoritativeView(value));
        panel.setConnected(true); QVERIFY(!buy(panel)->isEnabled()); QVERIFY(panel.applyAuthoritativeView(value));
        shop(panel)->setCurrentCell(0,0); panel.setTownAccepted(false); forceClick(buy(panel)); QCOMPARE(calls, 0);
        QVERIFY(!panel.hasAuthoritativeView()); QVERIFY(!panel.applyAuthoritativeView(value));
    }

    void invalidIncomingViewsLeavePreviousStateIntact()
    {
        Panel panel; const auto value = view(); QVERIFY(present(panel, value));
        auto reject = [&](Panel::View invalid) {
            QVERIFY(!panel.applyAuthoritativeView(invalid));
            QCOMPARE(panel.authoritativeView().requestContext, value.requestContext);
            QCOMPARE(panel.authoritativeView().wallet.points, value.wallet.points);
            QCOMPARE(shop(panel)->item(0,0)->text(), value.shop[0].name);
        };
        auto invalid = value; invalid.requestContext = 0; reject(invalid);
        invalid = value; invalid.npcId = 65536; reject(invalid);
        invalid = value; invalid.services = 64; reject(invalid);
        invalid = value; invalid.services = 0; reject(invalid);
        invalid = value; invalid.wallet.points = TownItemRules::kMaxBalance + 1; reject(invalid);
        invalid = value; invalid.shop[0].goldPrice = TownItemRules::kMaxBalance + 1; reject(invalid);
        invalid = value; invalid.shop[0].metadata.type = static_cast<ItemType>(255); reject(invalid);
        invalid = value; invalid.shop[0].itemId = 0; reject(invalid);
        invalid = value; invalid.shop.push_back(invalid.shop.front()); reject(invalid);
        invalid = value; invalid.inventory[0].instance.instanceUid = value.equipment[3].instanceUid; reject(invalid);
        invalid = value; invalid.equipment[17] = value.equipment[3]; reject(invalid);
        invalid = value; invalid.revision = value.revision - 1; reject(invalid);
        invalid = value; invalid.characterClass = 255; reject(invalid);
    }

    void knownMixedServicesKeepShopAndOtherServicesStayReadOnly()
    {
        Panel panel; int calls = 0; panel.setBuyHandler([&](const auto&) { ++calls; });
        auto value = view(); value.services = Panel::KnownServices;
        value.npcId = Panel::MaximumNpcId; QVERIFY(present(panel, value));
        shop(panel)->setCurrentCell(0,0); QVERIFY(buy(panel)->isEnabled()); forceClick(buy(panel)); QCOMPARE(calls, 1);
        value.requestContext += 1; value.services = 2; value.shopId = 0; value.shop.clear();
        QVERIFY(panel.applyAuthoritativeView(value)); QVERIFY(!buy(panel)->isEnabled()); QVERIFY(!sell(panel)->isEnabled());
        forceClick(buy(panel)); forceClick(sell(panel)); QCOMPARE(calls, 1);
        QCOMPARE(child<QLabel>(panel, "townStatus")->text(), QStringLiteral("Service unavailable"));
    }

    void quantityAffordabilityOverflowAndFakeRowsCannotSend()
    {
        Panel panel; int calls = 0; panel.setBuyHandler([&](const auto&) { ++calls; }); panel.setSellHandler([&](const auto&) { ++calls; });
        auto value = view(); value.wallet = {20, 1}; QVERIFY(present(panel, value));
        shop(panel)->setCurrentCell(0,0); child<QSpinBox>(panel, "townBuyQuantity")->setValue(3);
        QVERIFY(!buy(panel)->isEnabled()); forceClick(buy(panel)); QCOMPARE(calls, 0);
        child<QSpinBox>(panel, "townBuyQuantity")->setValue(9); QVERIFY(!buy(panel)->isEnabled());
        value.wallet.gold = TownItemRules::kMaxBalance; value.shop[0].goldPrice = TownItemRules::kMaxBalance;
        ++value.revision; QVERIFY(panel.applyAuthoritativeView(value)); shop(panel)->setCurrentCell(0,0);
        child<QSpinBox>(panel, "townBuyQuantity")->setValue(2); QVERIFY(!buy(panel)->isEnabled());
        inventory(panel)->setCurrentCell(0,0); QVERIFY(!sell(panel)->isEnabled());
        shop(panel)->setRowCount(2); shop(panel)->setItem(1,0,new QTableWidgetItem(QStringLiteral("Unknown item"))); shop(panel)->setCurrentCell(1,0);
        forceClick(buy(panel)); forceClick(sell(panel)); QCOMPARE(calls, 0);
    }
};
QTEST_MAIN(TownServicesPanelTests)
#include "qt_town_services_panel_tests.moc"
