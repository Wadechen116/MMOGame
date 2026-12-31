#include "PartyRosterPanelV2.h"
#include "UiLocalization.h"
#include "AppFonts.h"
#include <QApplication>
#include <QLabel>
#include <QPushButton>
#include <QPalette>
#include <QSignalSpy>
#include <QTableWidget>
#include <QtTest>
#include <algorithm>

using namespace mmo::qtclient;
namespace {
using State = PartyRosterPanelV2::State;
using Context = State::Context;
using Kind = PartyRosterIntentV2::Kind;
Context context(std::uint64_t viewer = 1) { return {3,4,5,viewer}; }
PartyRosterV2::Member online(std::uint64_t ref,std::uint32_t alias,const char* name) {
    PartyRosterV2::Member m;m.characterRef=ref;m.membershipEpoch=ref+100;m.presenceSeq=1;
    m.storedPresence=PartyRosterV2::Presence::Online;m.eligible=true;m.locationState=PartyRosterV2::Location::OnlineLocal;
    m.nodeRef=7;m.localAlias=alias;m.name=name;return m;
}
PartyRosterV2::Roster roster(Context binding,std::uint64_t serial = 1) {
    PartyRosterV2::Roster r;r.status=PartyRosterV2::Status::Available;r.viewSerial=serial;r.viewerRef=binding.viewerRef;
    r.partyRef=55;r.generation=7;r.storedLeaderRef=1;r.viewerManagement=binding.viewerRef==1?PartyRosterV2::AllManagement:0;
    r.members={online(1,10,"LeaderOne"),online(2,20,"MemberTwo")};return r;
}
void offline(PartyRosterV2::Member& m,std::uint32_t grace) {
    m.storedPresence=PartyRosterV2::Presence::Offline;m.eligible=false;m.locationState=PartyRosterV2::Location::OfflineGrace;
    m.localAlias=0;m.graceRemainingMs=grace;
}
bool begin(State& state,Context c) { return state.Bind(c) && state.Ready(c,true,PartyRosterV2::Version); }
bool apply(State& state,const PartyRosterV2::Roster& value,Context c,std::uint64_t now = 100) {
    return state.Apply(value,c,now)==State::Result::Updated;
}
void present(PartyRosterPanelV2& panel,State& state,std::uint64_t now = 100) { state.Tick(now);panel.setState(state,now); }
QTableWidget* table(PartyRosterPanelV2& p) { return p.findChild<QTableWidget*>(QStringLiteral("partyRosterV2Members")); }
QPushButton* button(PartyRosterPanelV2& p,const char* suffix) {
    return p.findChild<QPushButton*>(QStringLiteral("partyRosterV2")+QString::fromLatin1(suffix));
}
QLabel* status(PartyRosterPanelV2& p) { return p.findChild<QLabel*>(QStringLiteral("partyRosterV2Status")); }
int row(PartyRosterPanelV2& p,std::uint64_t ref) {
    auto* t=table(p);for(int i=0;i<t->rowCount();++i) if(t->item(i,0)->data(Qt::UserRole).toULongLong()==ref)return i;return -1;
}
void select(PartyRosterPanelV2& p,std::uint64_t ref) { table(p)->setCurrentCell(row(p,ref),0); }
PartyRosterIntentV2 take(QSignalSpy& spy) { return qvariant_cast<PartyRosterIntentV2>(spy.takeFirst().at(0)); }
State::VitalsBatch vitals(const PartyRosterV2::Roster& r,std::uint64_t serial = 1) {
    State::VitalsBatch b;b.partyRef=r.partyRef;b.generation=r.generation;b.viewSerial=r.viewSerial;b.serial=serial;b.count=2;
    for(std::size_t i=0;i<2;++i) {const auto& m=r.members[i];b.members[i]={m.characterRef,m.membershipEpoch,m.presenceSeq,i?42:100,100};}
    return b;
}
}
class PartyRosterPanelV2Tests : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { configureOffscreenFonts(); }
    void beforeReadyDisablesAllActions() {
        State s;QVERIFY(s.Bind(context()));PartyRosterPanelV2 p;present(p,s);
        QCOMPARE(table(p)->rowCount(),0);
        for(const char* name:{"Sync","Invite","Loot","Kick","Delegate"}) QVERIFY(!button(p,name)->isEnabled());
        QSignalSpy spy(&p,&PartyRosterPanelV2::intentRequested);
        QVERIFY(QMetaObject::invokeMethod(button(p,"Sync"),"clicked",Qt::DirectConnection,Q_ARG(bool,false)));QCOMPARE(spy.size(),0);
    }
    void offlineStoredLeaderIsNeverFirstOnlineMember() {
        const auto c=context(2);State s;QVERIFY(begin(s,c));auto r=roster(c);offline(r.members[0],30000);
        std::swap(r.members[0],r.members[1]);QVERIFY(apply(s,r,c));PartyRosterPanelV2 p;present(p,s);
        QCOMPARE(table(p)->item(0,0)->text(),QStringLiteral("MemberTwo"));
        QCOMPARE(table(p)->item(row(p,1),1)->text(),QStringLiteral("Leader"));
        QCOMPARE(table(p)->item(row(p,2),1)->text(),QStringLiteral("Member"));
        QCOMPARE(table(p)->item(row(p,1),3)->text(),QStringLiteral("Unknown"));
        select(p,1);for(const char* name:{"Invite","Loot","Kick","Delegate"}) QVERIFY(!button(p,name)->isEnabled());
        QVERIFY(button(p,"Sync")->isEnabled());
    }
    void explicitManagementBitsGateDialogAndTargetIntents_data() {
        QTest::addColumn<int>("mask");
        QTest::newRow("none")<<0;QTest::newRow("invite")<<int(PartyRosterV2::Invite);
        QTest::newRow("loot")<<int(PartyRosterV2::Loot);QTest::newRow("targets")<<int(PartyRosterV2::Kick|PartyRosterV2::Delegate);
        QTest::newRow("all")<<int(PartyRosterV2::AllManagement);
    }
    void explicitManagementBitsGateDialogAndTargetIntents() {
        QFETCH(int,mask);const auto c=context();State s;QVERIFY(begin(s,c));auto r=roster(c);r.viewerManagement=std::uint8_t(mask);
        QVERIFY(apply(s,r,c));PartyRosterPanelV2 p;present(p,s);select(p,2);
        QCOMPARE(button(p,"Invite")->isEnabled(),bool(mask&PartyRosterV2::Invite));
        QCOMPARE(button(p,"Loot")->isEnabled(),bool(mask&PartyRosterV2::Loot));
        QCOMPARE(button(p,"Kick")->isEnabled(),bool(mask&PartyRosterV2::Kick));
        QCOMPARE(button(p,"Delegate")->isEnabled(),bool(mask&PartyRosterV2::Delegate));
        QSignalSpy spy(&p,&PartyRosterPanelV2::intentRequested);
        button(p,"Invite")->click();button(p,"Loot")->click();button(p,"Kick")->click();button(p,"Delegate")->click();
        QCOMPARE(spy.size(),int(bool(mask&1))+int(bool(mask&2))+int(bool(mask&4))+int(bool(mask&8)));
        while(!spy.isEmpty()) {
            const auto intent=take(spy);QVERIFY(intent.context==c);QCOMPARE(intent.acceptedSerial,std::uint64_t(1));
            QCOMPARE(intent.partyRef,std::uint64_t(55));QCOMPARE(intent.generation,std::uint64_t(7));
            if(intent.kind==Kind::Kick || intent.kind==Kind::Delegate) {
                QCOMPARE(intent.characterRef,std::uint64_t(2));QCOMPARE(intent.membershipEpoch,std::uint64_t(102));
                QCOMPARE(intent.presenceSeq,std::uint64_t(1));QCOMPARE(intent.nodeRef,std::uint64_t(7));QCOMPARE(intent.localAlias,std::uint32_t(20));
            } else {QCOMPARE(intent.characterRef,std::uint64_t(0));QCOMPARE(intent.localAlias,std::uint32_t(0));}
        }
    }
    void unavailableGreysCacheButAllowsRecoverySync() {
        const auto c=context();State s;QVERIFY(begin(s,c));const auto r=roster(c);QVERIFY(apply(s,r,c));
        QVERIFY(s.ApplyVitals(vitals(r),c,101)==State::Result::Updated);PartyRosterPanelV2 p;present(p,s,101);select(p,2);
        QCOMPARE(table(p)->item(row(p,2),3)->text(),QStringLiteral("42 / 100"));
        PartyRosterV2::Roster unavailable;unavailable.status=PartyRosterV2::Status::Unavailable;unavailable.viewSerial=2;unavailable.viewerRef=c.viewerRef;
        QVERIFY(apply(s,unavailable,c,102));present(p,s,102);
        QCOMPARE(table(p)->rowCount(),2);QVERIFY(!table(p)->isEnabled());QVERIFY(status(p)->text().contains(QStringLiteral("cached")));
        QCOMPARE(table(p)->item(row(p,2),0)->foreground().color(),p.palette().color(QPalette::Disabled,QPalette::Text));
        QCOMPARE(table(p)->item(row(p,2),3)->text(),QStringLiteral("Unknown"));
        for(const char* name:{"Invite","Loot","Kick","Delegate"}) QVERIFY(!button(p,name)->isEnabled());
        QVERIFY(button(p,"Sync")->isEnabled());QSignalSpy spy(&p,&PartyRosterPanelV2::intentRequested);
        QVERIFY(QMetaObject::invokeMethod(button(p,"Kick"),"clicked",Qt::DirectConnection,Q_ARG(bool,false)));QCOMPARE(spy.size(),0);
        button(p,"Sync")->click();QCOMPARE(spy.size(),1);const auto intent=take(spy);QVERIFY(intent.kind==Kind::Sync);
        QCOMPARE(intent.acceptedSerial,std::uint64_t(2));QCOMPARE(intent.viewSerial,std::uint64_t(1));QVERIFY(intent.context==c);
        // Sync admission is context/paired-readiness/CanQuery/BeginQuery, not
        // Usable or equality of the new control serial and grey cache serial.
        QVERIFY(!s.Usable() && s.CanQuery());QVERIFY(s.BeginQuery(1,103));present(p,s,103);QVERIFY(!button(p,"Sync")->isEnabled());
        QVERIFY(s.CancelQuery(1));present(p,s,104);QVERIFY(button(p,"Sync")->isEnabled());
    }
    void noPartyStillAllowsReadyRecoveryQuery() {
        const auto c=context();State s;QVERIFY(begin(s,c));PartyRosterV2::Roster r;r.viewSerial=1;r.viewerRef=c.viewerRef;
        QVERIFY(apply(s,r,c));PartyRosterPanelV2 p;present(p,s);QCOMPARE(table(p)->rowCount(),0);QVERIFY(button(p,"Sync")->isEnabled());
        QSignalSpy spy(&p,&PartyRosterPanelV2::intentRequested);button(p,"Sync")->click();QCOMPARE(spy.size(),1);
        const auto intent=take(spy);QVERIFY(intent.kind==Kind::Sync);QCOMPARE(intent.partyRef,std::uint64_t(0));QCOMPARE(intent.viewerRef,c.viewerRef);
        for(const char* name:{"Invite","Loot","Kick","Delegate"}) QVERIFY(!button(p,name)->isEnabled());
    }
    void graceZeroOnlyWaitsWithoutElectionRemovalOrAutoQuery() {
        const auto c=context(2);State s;QVERIFY(begin(s,c));auto r=roster(c);offline(r.members[0],1000);QVERIFY(apply(s,r,c));
        PartyRosterPanelV2 p;present(p,s);select(p,1);QSignalSpy spy(&p,&PartyRosterPanelV2::intentRequested);
        QCOMPARE(table(p)->item(row(p,1),2)->text(),QStringLiteral("Offline · 1 s"));
        p.advanceTime(1100);QCOMPARE(table(p)->rowCount(),2);QCOMPARE(table(p)->item(row(p,1),1)->text(),QStringLiteral("Leader"));
        QCOMPARE(table(p)->item(row(p,1),2)->text(),QStringLiteral("Waiting for party sync"));
        QCOMPARE(status(p)->text(),QStringLiteral("Waiting for party sync"));QCOMPARE(p.selectedCharacter(),std::uint64_t(1));
        p.advanceTime(50);p.advanceTime(UINT64_MAX);QCOMPARE(table(p)->rowCount(),2);QCOMPARE(spy.size(),0);
        QCOMPARE(s.StoredLeader(),std::uint64_t(1));QCOMPARE(s.Cached().count,std::uint8_t(2));
    }
    void clockRollbackOnlyWaitsAndKeepsRecoveryAvailable() {
        const auto c=context();State s;QVERIFY(begin(s,c));const auto r=roster(c);QVERIFY(apply(s,r,c));
        QVERIFY(s.ApplyVitals(vitals(r),c,101)==State::Result::Updated);PartyRosterPanelV2 p;present(p,s,101);select(p,2);
        QVERIFY(button(p,"Invite")->isEnabled());QCOMPARE(table(p)->item(row(p,2),3)->text(),QStringLiteral("42 / 100"));
        p.advanceTime(151);p.advanceTime(150);QCOMPARE(status(p)->text(),QStringLiteral("Waiting for party sync"));
        QCOMPARE(table(p)->rowCount(),2);QCOMPARE(table(p)->item(row(p,1),1)->text(),QStringLiteral("Leader"));
        QCOMPARE(table(p)->item(row(p,2),3)->text(),QStringLiteral("Unknown"));
        for(const char* name:{"Invite","Loot","Kick","Delegate"}) QVERIFY(!button(p,name)->isEnabled());
        QVERIFY(button(p,"Sync")->isEnabled());QVERIFY(s.Usable()); // Render projection does not mutate Core.
    }
    void pendingElectionWaitsWithoutGrantingManagement() {
        const auto c=context();State s;QVERIFY(begin(s,c));auto r=roster(c);r.pendingElection=true;r.viewerManagement=0;
        QVERIFY(apply(s,r,c));PartyRosterPanelV2 p;present(p,s);select(p,2);QSignalSpy spy(&p,&PartyRosterPanelV2::intentRequested);
        QCOMPARE(status(p)->text(),QStringLiteral("Waiting for party sync"));
        for(const char* name:{"Invite","Loot","Kick","Delegate"}) QVERIFY(!button(p,name)->isEnabled());
        QVERIFY(button(p,"Sync")->isEnabled());p.advanceTime(UINT64_MAX);
        QCOMPARE(table(p)->rowCount(),2);QCOMPARE(table(p)->item(row(p,1),1)->text(),QStringLiteral("Leader"));QCOMPARE(spy.size(),0);
    }
    void stableCharacterSelectionFollowsReorderAndFreshAlias() {
        const auto c=context();State s;QVERIFY(begin(s,c));auto r=roster(c);QVERIFY(apply(s,r,c));PartyRosterPanelV2 p;present(p,s);select(p,2);
        r.viewSerial=2;r.generation=8;r.members[1].presenceSeq=2;r.members[1].localAlias=21;std::swap(r.members[0],r.members[1]);
        QVERIFY(apply(s,r,c,101));present(p,s,101);QCOMPARE(p.selectedCharacter(),std::uint64_t(2));
        QSignalSpy spy(&p,&PartyRosterPanelV2::intentRequested);button(p,"Kick")->click();QCOMPARE(spy.size(),1);const auto intent=take(spy);
        QCOMPARE(intent.characterRef,std::uint64_t(2));QCOMPARE(intent.localAlias,std::uint32_t(21));QCOMPARE(intent.presenceSeq,std::uint64_t(2));
        QCOMPARE(intent.viewSerial,std::uint64_t(2));QCOMPARE(intent.generation,std::uint64_t(8));
    }
    void aliasReuseAndNewMembershipCannotReuseSelectionOrVitals() {
        const auto c=context();State s;QVERIFY(begin(s,c));auto r=roster(c);QVERIFY(apply(s,r,c));
        QVERIFY(s.ApplyVitals(vitals(r),c,101)==State::Result::Updated);PartyRosterPanelV2 p;present(p,s,101);select(p,2);
        r.viewSerial=2;r.generation=8;r.members[1]=online(3,20,"OtherThree");QVERIFY(apply(s,r,c,102));present(p,s,102);
        QCOMPARE(row(p,2),-1);QCOMPARE(p.selectedCharacter(),std::uint64_t(0));QCOMPARE(table(p)->item(row(p,3),3)->text(),QStringLiteral("Unknown"));
        QVERIFY(!button(p,"Kick")->isEnabled());select(p,3);
        r.viewSerial=3;r.generation=9;++r.members[1].membershipEpoch;QVERIFY(apply(s,r,c,103));present(p,s,103);
        QCOMPARE(p.selectedCharacter(),std::uint64_t(0));QVERIFY(!button(p,"Delegate")->isEnabled());
    }
    void offlineAndIneligibleTargetsNeverUseLocalAliasOrHp() {
        const auto c=context();State s;QVERIFY(begin(s,c));auto r=roster(c);r.members[1].eligible=false;QVERIFY(apply(s,r,c));PartyRosterPanelV2 p;present(p,s);select(p,2);
        QVERIFY(!button(p,"Kick")->isEnabled());QVERIFY(!button(p,"Delegate")->isEnabled());QCOMPARE(table(p)->item(row(p,2),3)->text(),QStringLiteral("Unknown"));
        r.viewSerial=2;r.members[1].presenceSeq=2;offline(r.members[1],30000);QVERIFY(apply(s,r,c,101));present(p,s,101);select(p,2);
        QSignalSpy spy(&p,&PartyRosterPanelV2::intentRequested);
        QVERIFY(QMetaObject::invokeMethod(button(p,"Delegate"),"clicked",Qt::DirectConnection,Q_ARG(bool,false)));QCOMPARE(spy.size(),0);
        QCOMPARE(table(p)->item(row(p,2),3)->text(),QStringLiteral("Unknown"));select(p,1);QVERIFY(!button(p,"Kick")->isEnabled());
    }
    void disconnectOrWorldChangeClearsCopiedRowsAndRights() {
        auto c=context();State s;QVERIFY(begin(s,c));QVERIFY(apply(s,roster(c),c));PartyRosterPanelV2 p;present(p,s);select(p,2);
        s.Unbind();present(p,s,101);QCOMPARE(table(p)->rowCount(),0);QVERIFY(!button(p,"Sync")->isEnabled());
        ++c.worldGeneration;QVERIFY(begin(s,c));present(p,s,102);QCOMPARE(table(p)->rowCount(),0);QVERIFY(button(p,"Sync")->isEnabled());
        auto r=roster(c);r.partyRef=66;QVERIFY(apply(s,r,c,103));present(p,s,103);QCOMPARE(table(p)->rowCount(),2);
        QCOMPARE(p.selectedCharacter(),std::uint64_t(0));QCOMPARE(table(p)->item(row(p,2),3)->text(),QStringLiteral("Unknown"));
    }
    void failedCoreKeepsGreyNamesButDisablesRecovery() {
        const auto c=context();State s;QVERIFY(begin(s,c));auto r=roster(c);QVERIFY(apply(s,r,c));PartyRosterPanelV2 p;present(p,s);select(p,2);
        r.viewSerial=2;r.members[1].localAlias=21;QVERIFY(s.Apply(r,c,101)==State::Result::Malformed);present(p,s,101);
        QCOMPARE(table(p)->rowCount(),2);QVERIFY(!table(p)->isEnabled());
        for(const char* name:{"Sync","Invite","Loot","Kick","Delegate"}) QVERIFY(!button(p,name)->isEnabled());
    }
    void copiedSnapshotOwnsNamesAndRequiresHostRevalidation() {
        PartyRosterPanelV2 p;const auto c=context();
        {State temporary;QVERIFY(begin(temporary,c));QVERIFY(apply(temporary,roster(c),c));present(p,temporary);}
        QCOMPARE(table(p)->item(row(p,2),0)->text(),QStringLiteral("MemberTwo"));select(p,2);
        QSignalSpy spy(&p,&PartyRosterPanelV2::intentRequested);button(p,"Kick")->click();QCOMPARE(spy.size(),1);const auto stale=take(spy);
        State current;auto newer=c;++newer.connectionGeneration;QVERIFY(begin(current,newer));QVERIFY(apply(current,roster(newer),newer));
        int wireRequests=0;if(stale.context==current.Binding() && stale.viewSerial==current.Cached().viewSerial && current.TargetAllowed(PartyRosterV2::Kick,stale.characterRef))++wireRequests;
        QCOMPARE(wireRequests,0); // Signals are intent snapshots, never network authorization.
    }
    void stableReferencesKeepFullWidthAndUnicodeNames() {
        const auto c=context();State s;QVERIFY(begin(s,c));auto r=roster(c);const std::uint64_t large=(std::uint64_t(1)<<48)+3;
        r.members[1]=online(large,20,"\xE9\x9A\x8A\xE5\x8F\x8B");QVERIFY(apply(s,r,c));PartyRosterPanelV2 p;present(p,s);select(p,large);
        QCOMPARE(p.selectedCharacter(),large);QCOMPARE(table(p)->item(row(p,large),0)->text(),QString::fromUtf8("\xE9\x9A\x8A\xE5\x8F\x8B"));
        QSignalSpy spy(&p,&PartyRosterPanelV2::intentRequested);button(p,"Kick")->click();QCOMPARE(spy.size(),1);QCOMPARE(take(spy).characterRef,large);
    }
    void traditionalChineseComponentStrings() {
        UiTranslator translator;QVERIFY(!translator.isEmpty());QVERIFY(qApp->installTranslator(&translator));
        struct Remove { UiTranslator& t;~Remove(){qApp->removeTranslator(&t);} } remove{translator};
        const auto c=context(2);State s;QVERIFY(begin(s,c));auto r=roster(c);offline(r.members[0],0);QVERIFY(apply(s,r,c));PartyRosterPanelV2 p;present(p,s);
        QCOMPARE(status(p)->text(),QStringLiteral("等待隊伍同步"));QCOMPARE(table(p)->item(row(p,1),1)->text(),QStringLiteral("隊長"));
        QCOMPARE(table(p)->item(row(p,1),3)->text(),QStringLiteral("未知"));QCOMPARE(button(p,"Sync")->text(),QStringLiteral("重新整理"));
        QCOMPARE(table(p)->horizontalHeaderItem(2)->text(),QStringLiteral("狀態"));
    }
};
QTEST_MAIN(PartyRosterPanelV2Tests)
#include "qt_party_roster_panel_v2_tests.moc"
