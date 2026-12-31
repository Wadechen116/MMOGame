#include "TownAdvancedPanel.h"
#include "AppFonts.h"

#include <QComboBox>
#include <QLabel>
#include <QPushButton>
#include <QTableWidget>
#include <QtTest>
#include <algorithm>
#include <cstring>
#include <limits>

using namespace mmo::qtclient;
namespace {
using Panel=TownAdvancedPanel;
namespace aw=TownAdvancedWire;
namespace ce=CompanionEffects;
template<class T> T* child(Panel& panel,const char* object)
{ return panel.findChild<T*>(QString::fromLatin1(object)); }
QPushButton* button(Panel& panel,const char* object) { return child<QPushButton>(panel,object); }
QTableWidget* catalog(Panel& panel) { return child<QTableWidget>(panel,"advancedCatalog"); }
QTableWidget* roster(Panel& panel) { return child<QTableWidget>(panel,"advancedRoster"); }
void forceClick(QPushButton* value)
{ QVERIFY(QMetaObject::invokeMethod(value,"clicked",Qt::DirectConnection,Q_ARG(bool,false))); }
Panel::View view()
{
    Panel::View result;
    result.enabled=result.accepted=result.connected=result.inGame=result.alive=true;
    result.inRange=result.contextOpen=result.allowRosterActions=true;
    result.walletKnown=result.catalogKnown=result.rosterKnown=true;
    result.npcId=1011; result.contextId=0x100000003ull; result.services=aw::Goddess|aw::Pet;
    result.npcName=QStringLiteral("星光女神"); result.wallet={0x200000005ull,0x300000007ull};
    result.catalog.npcId=result.npcId; result.catalog.contextId=result.contextId; result.catalog.revision=0x400000001ull;
    aw::CatalogEntry entry; entry.catalogId=401;
    aw::MakeName("Starlight Fox",entry.name); entry.currency=TownItemRules::Currency::Points;
    entry.price7=5; entry.price30=20; entry.pricePermanent=50;
    entry.effects.push_back({ce::EffectKind::AutoLoot,1250,0,0}); result.catalog.entries.push_back(entry);
    result.roster.revision=0x500000001ull; result.roster.serverEpochMs=100000;
    result.roster.pets.push_back({0xfedcba9876543210ull,401,ce::CompanionKind::Pet,ce::Tenure::SevenDays,160000});
    return result;
}
}

class TownAdvancedPanelTests : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { configureOffscreenFonts(); }

    void unknownDefaultsAndNoHandlerCannotAct()
    {
        Panel panel;
        for (const auto* object : {"advancedRestore","advancedBuy","advancedSummon","advancedDismiss"})
            QVERIFY(!button(panel,object)->isEnabled());
        QVERIFY(child<QLabel>(panel,"advancedWallet")->text().contains(QStringLiteral("—")));
        QVERIFY(child<QLabel>(panel,"advancedStatus")->text().contains(QStringLiteral("尚未開放")));
        QVERIFY(panel.setView(view())); catalog(panel)->setCurrentCell(0,0); roster(panel)->setCurrentCell(0,0);
        for (const auto* object : {"advancedRestore","advancedBuy","advancedSummon","advancedDismiss"}) {
            QVERIFY(!button(panel,object)->isEnabled()); forceClick(button(panel,object));
        }
        QCOMPARE(panel.view().wallet.points,view().wallet.points);
    }

    void requestCallbacksCarryExactIdsAndNeverMutateAuthority()
    {
        Panel panel; int restores=0,buys=0,summons=0,dismisses=0;
        std::uint32_t bought=0; ce::Tenure tenure=ce::Tenure::Permanent;
        TownItemRules::Currency currency=TownItemRules::Currency::Gold; std::uint64_t uid=0;
        panel.setRestoreHandler([&] { ++restores; });
        panel.setBuyHandler([&](auto id,auto requestedTenure,auto requestedCurrency) { ++buys; bought=id; tenure=requestedTenure; currency=requestedCurrency; });
        panel.setSummonHandler([&](auto id) { ++summons; uid=id; });
        panel.setDismissHandler([&](auto id) { ++dismisses; uid=id; });
        const auto value=view(); QVERIFY(panel.setView(value));
        catalog(panel)->setCurrentCell(0,0); roster(panel)->setCurrentCell(0,0);
        child<QComboBox>(panel,"advancedTenure")->setCurrentIndex(1);
        QVERIFY(button(panel,"advancedRestore")->isEnabled()); forceClick(button(panel,"advancedRestore")); QCOMPARE(restores,1);
        QVERIFY(button(panel,"advancedBuy")->isEnabled()); forceClick(button(panel,"advancedBuy"));
        QCOMPARE(buys,1); QCOMPARE(bought,value.catalog.entries[0].catalogId);
        QCOMPARE(int(tenure),int(ce::Tenure::ThirtyDays)); QCOMPARE(int(currency),int(TownItemRules::Currency::Points));
        QVERIFY(button(panel,"advancedSummon")->isEnabled()); forceClick(button(panel,"advancedSummon"));
        QCOMPARE(summons,1); QCOMPARE(uid,value.roster.pets[0].instanceUid);
        QVERIFY(!button(panel,"advancedDismiss")->isEnabled()); forceClick(button(panel,"advancedDismiss")); QCOMPARE(dismisses,0);
        QCOMPARE(panel.view().wallet.gold,value.wallet.gold); QCOMPARE(panel.view().wallet.points,value.wallet.points);
        QCOMPARE(panel.view().roster.activeUid,std::uint64_t(0)); QCOMPARE(panel.view().roster.revision,value.roster.revision);
        QVERIFY(!child<QLabel>(panel,"advancedStatus")->text().contains(QStringLiteral("成功")));
    }

    void forcedSignalsHonorEverySessionGateAndPendingState()
    {
        Panel panel; int calls=0;
        panel.setRestoreHandler([&] { ++calls; }); panel.setBuyHandler([&](auto,auto,auto) { ++calls; });
        panel.setSummonHandler([&](auto) { ++calls; }); panel.setDismissHandler([&](auto) { ++calls; });
        bool Panel::View::* gates[] = {&Panel::View::enabled,&Panel::View::accepted,&Panel::View::connected,&Panel::View::inGame,&Panel::View::alive};
        for (const auto gate : gates) {
            auto value=view(); value.*gate=false; QVERIFY(panel.setView(value));
            catalog(panel)->setCurrentCell(0,0); roster(panel)->setCurrentCell(0,0);
            for (const auto* object : {"advancedRestore","advancedBuy","advancedSummon","advancedDismiss"}) {
                QVERIFY(!button(panel,object)->isEnabled()); forceClick(button(panel,object));
            }
        }
        auto value=view(); value.pending=true; QVERIFY(panel.setView(value));
        catalog(panel)->setCurrentCell(0,0); roster(panel)->setCurrentCell(0,0);
        for (const auto* object : {"advancedRestore","advancedBuy","advancedSummon","advancedDismiss"}) forceClick(button(panel,object));
        QCOMPARE(calls,0); QCOMPARE(child<QLabel>(panel,"advancedStatus")->text(),QStringLiteral("等待伺服器確認…"));
    }

    void rosterActionsWorkAwayFromNpcOnlyWhenHostAllowsThem()
    {
        Panel panel; int summons=0,dismisses=0;
        panel.setSummonHandler([&](auto) { ++summons; }); panel.setDismissHandler([&](auto) { ++dismisses; });
        auto value=view(); value.contextOpen=false; value.inRange=false; value.catalogKnown=false; value.walletKnown=false;
        QVERIFY(panel.setView(value)); roster(panel)->setCurrentCell(0,0);
        QCOMPARE(roster(panel)->item(0,0)->text(),QStringLiteral("寵物 #401"));
        QVERIFY(button(panel,"advancedSummon")->isEnabled()); forceClick(button(panel,"advancedSummon")); QCOMPARE(summons,1);
        value.roster.activeUid=value.roster.pets[0].instanceUid; QVERIFY(panel.setView(value));
        QVERIFY(!button(panel,"advancedSummon")->isEnabled()); QVERIFY(button(panel,"advancedDismiss")->isEnabled());
        forceClick(button(panel,"advancedDismiss")); QCOMPARE(dismisses,1);
        value.roster.pets.push_back({123,402,ce::CompanionKind::Pet,ce::Tenure::Permanent,0});
        QVERIFY(panel.setView(value)); roster(panel)->setCurrentCell(1,0);
        QVERIFY(!button(panel,"advancedSummon")->isEnabled()); forceClick(button(panel,"advancedSummon")); QCOMPARE(summons,1);
        roster(panel)->setCurrentCell(0,0);
        value.allowRosterActions=false; QVERIFY(panel.setView(value));
        forceClick(button(panel,"advancedDismiss")); QCOMPARE(dismisses,1);
        QVERIFY(!button(panel,"advancedDismiss")->isEnabled());
    }

    void expiredAtServerSnapshotCannotSummonAndPermanentRemainsActive()
    {
        Panel panel; int calls=0; panel.setSummonHandler([&](auto) { ++calls; });
        auto value=view(); value.roster.serverEpochMs=value.roster.pets[0].expiresAtMs;
        QVERIFY(panel.setView(value)); roster(panel)->setCurrentCell(0,0);
        QCOMPARE(roster(panel)->item(0,2)->text(),QStringLiteral("已到期"));
        QVERIFY(!button(panel,"advancedSummon")->isEnabled()); forceClick(button(panel,"advancedSummon")); QCOMPARE(calls,0);
        value.roster.pets[0].tenure=ce::Tenure::Permanent; value.roster.pets[0].expiresAtMs=0;
        value.roster.serverEpochMs=ce::kMaximumEpochMs; QVERIFY(panel.setView(value));
        QVERIFY(button(panel,"advancedSummon")->isEnabled()); QCOMPARE(roster(panel)->item(0,2)->text(),QStringLiteral("永久"));
        forceClick(button(panel,"advancedSummon")); QCOMPARE(calls,1);
    }

    void offeredTenureAndMatchingCurrencyBalanceControlPurchases()
    {
        Panel panel; int calls=0; panel.setBuyHandler([&](auto,auto,auto) { ++calls; });
        auto value=view(); value.wallet.points=4; value.wallet.gold=TownItemRules::kMaxBalance;
        value.catalog.entries[0].price30=0; QVERIFY(panel.setView(value)); catalog(panel)->setCurrentCell(0,0);
        QVERIFY(!button(panel,"advancedBuy")->isEnabled()); forceClick(button(panel,"advancedBuy")); QCOMPARE(calls,0);
        value.wallet.points=5; QVERIFY(panel.setView(value)); QVERIFY(button(panel,"advancedBuy")->isEnabled());
        child<QComboBox>(panel,"advancedTenure")->setCurrentIndex(1);
        QVERIFY(!button(panel,"advancedBuy")->isEnabled()); QCOMPARE(child<QLabel>(panel,"advancedPrice")->text(),QStringLiteral("未提供此期限"));
        child<QComboBox>(panel,"advancedTenure")->setCurrentIndex(0); forceClick(button(panel,"advancedBuy")); QCOMPARE(calls,1);
        value.walletKnown=false; QVERIFY(panel.setView(value)); forceClick(button(panel,"advancedBuy")); QCOMPARE(calls,1);
        value.walletKnown=true; value.roster.pets[0].tenure=ce::Tenure::Permanent; value.roster.pets[0].expiresAtMs=0;
        QVERIFY(panel.setView(value)); QVERIFY(!button(panel,"advancedBuy")->isEnabled());
    }

    void dialogAndServiceRevocationDisableNpcActionsButKeepRoster()
    {
        Panel panel; int calls=0;
        panel.setRestoreHandler([&] { ++calls; }); panel.setBuyHandler([&](auto,auto,auto) { ++calls; });
        auto value=view(); QVERIFY(panel.setView(value)); catalog(panel)->setCurrentCell(0,0);
        QVERIFY(button(panel,"advancedRestore")->isEnabled()); QVERIFY(button(panel,"advancedBuy")->isEnabled());
        value.inRange=false; QVERIFY(panel.setView(value));
        forceClick(button(panel,"advancedRestore")); forceClick(button(panel,"advancedBuy")); QCOMPARE(calls,0);
        value.inRange=true; value.contextOpen=false; QVERIFY(panel.setView(value));
        forceClick(button(panel,"advancedRestore")); forceClick(button(panel,"advancedBuy")); QCOMPARE(calls,0);
        value.contextOpen=true; value.services=aw::v1::Shop; QVERIFY(panel.setView(value));
        forceClick(button(panel,"advancedRestore")); forceClick(button(panel,"advancedBuy")); QCOMPARE(calls,0);
        QCOMPARE(roster(panel)->rowCount(),1);
    }

    void invalidCanonicalViewsAndInvalidUtf8DoNotReplacePreviousView()
    {
        Panel panel; const auto original=view(); QVERIFY(panel.setView(original));
        auto reject=[&](const Panel::View& value) {
            QVERIFY(!panel.setView(value)); QCOMPARE(panel.view().contextId,original.contextId);
            QCOMPARE(panel.view().wallet.points,original.wallet.points); QCOMPARE(catalog(panel)->item(0,0)->text(),QStringLiteral("Starlight Fox"));
        };
        auto value=original; value.contextId=0; reject(value);
        value=original; value.services=256; reject(value);
        value=original; value.catalog.contextId++; reject(value);
        value=original; value.wallet.gold=TownItemRules::kMaxBalance+1; reject(value);
        value=original; value.catalog.entries.push_back(value.catalog.entries[0]); reject(value);
        value=original; value.roster.pets.push_back(value.roster.pets[0]); reject(value);
        value=original; value.roster.activeUid=123; reject(value);
        value=original; const unsigned char invalid[]={0xc3,0x28}; std::memcpy(value.catalog.entries[0].name.data(),invalid,sizeof invalid); value.catalog.entries[0].name[2]='\0';
        std::fill(value.catalog.entries[0].name.begin()+3,value.catalog.entries[0].name.end(),'\0'); reject(value);
    }

    void revisedRosterKeepsSelectionByUidAndRetiresRemovedSelection()
    {
        Panel panel; panel.setSummonHandler([](auto) {});
        auto value=view(); value.roster.pets.push_back({0x100000001ull,402,ce::CompanionKind::Pet,ce::Tenure::Permanent,0});
        QVERIFY(panel.setView(value)); roster(panel)->setCurrentCell(1,0);
        const auto selected=value.roster.pets[1].instanceUid;
        std::swap(value.roster.pets[0],value.roster.pets[1]); ++value.roster.revision; QVERIFY(panel.setView(value));
        QCOMPARE(roster(panel)->currentRow(),0); QCOMPARE(roster(panel)->item(0,0)->data(Qt::UserRole).toULongLong(),qulonglong(selected));
        value.roster.pets.erase(value.roster.pets.begin()); ++value.roster.revision; QVERIFY(panel.setView(value));
        QCOMPARE(roster(panel)->currentRow(),-1); QVERIFY(!button(panel,"advancedSummon")->isEnabled());
    }

    void renderingRetainsUint64BalancesAndServerProvidedResultOnly()
    {
        Panel panel; auto value=view(); value.resultText=QStringLiteral("恢復請求已由伺服器確認");
        QVERIFY(panel.setView(value));
        QVERIFY(child<QLabel>(panel,"advancedWallet")->text().contains(QString::number(qulonglong(value.wallet.gold))));
        QVERIFY(child<QLabel>(panel,"advancedWallet")->text().contains(QString::number(qulonglong(value.wallet.points))));
        QCOMPARE(child<QLabel>(panel,"advancedStatus")->text(),value.resultText);
        QCOMPARE(roster(panel)->item(0,2)->text(),QStringLiteral("1 分 0 秒"));
        QVERIFY(catalog(panel)->item(0,1)->text().contains(QStringLiteral("1.250")));
        value.contextOpen=false; value.catalog.contextId=987; value.catalog.npcId=1002; QVERIFY(panel.setView(value));
        QCOMPARE(catalog(panel)->item(0,0)->text(),QStringLiteral("Starlight Fox"));
    }
};
QTEST_MAIN(TownAdvancedPanelTests)
#include "qt_town_advanced_panel_tests.moc"
