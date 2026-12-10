#include "GameSession.h"
#include <QtTest>
#include <QUuid>

using namespace mmo::qtclient;

namespace {
LoginRequest credentials(quint16 port,const QString& suffix,const QString& label)
{
    LoginRequest request;
    request.port = port;
    request.username = label+suffix;
    request.password = QStringLiteral("fixture_")+suffix;
    request.email = QStringLiteral("qt-party@example.invalid");
    request.character = QStringLiteral("Pc")+label+suffix;
    request.createAccount = true;
    request.partyVersion = 2;
    return request;
}
bool members(const GameSession& session,uint32_t party,uint32_t leader,
             const QVector<uint32_t>& expected)
{
    if (session.party.id != party || session.party.leader != leader ||
        session.party.members.size() != expected.size()) return false;
    for (qsizetype i = 0; i < expected.size(); ++i)
        if (session.party.members[i].alias != expected[i] || session.party.members[i].name.isEmpty()) return false;
    return true;
}

bool vitals(const GameSession& view,const GameSession& a,const GameSession& b)
{
    if (!view.partyVitalsReady) return false;
    for (const auto& member : view.party.members) {
        const auto* source = member.alias == a.sessionId ? &a : member.alias == b.sessionId ? &b : nullptr;
        if (!source || !member.vitalsKnown || member.hpMax <= 0 || member.hp < 0 || member.hp > member.hpMax ||
            member.hp != source->local.hp || member.hpMax != source->local.maxHp ||
            member.shieldAvailable || member.shield || member.shieldMax) return false;
    }
    return true;
}

struct VitalsOrder {
    int snapshots = 0,fulls = 0;
    bool awaitingFull = false,bad = false;
};
}

// Only the Python fixture launches a server. This executable never attaches to
// an arbitrary host and never fabricates PartyReady or membership snapshots.
class PartyProcessTests : public QObject {
    Q_OBJECT
private slots:
    void sameMapLifecycle()
    {
        const auto configured = qEnvironmentVariable("MMO_QT_PARTY_PORT");
        if (configured.isEmpty()) QSKIP("Owned real-server fixture is not configured.");
        bool valid = false;
        const auto port = configured.toUInt(&valid);
        QVERIFY(valid && port > 0 && port <= 65535 && port != 19001);
        const auto suffix = QUuid::createUuid().toString(QUuid::Id128).left(10);
        int errors = 0;
        int aSyncResults = 0,bSyncResults = 0;
        VitalsOrder aOrder,bOrder;
        QStringList aChats,bChats;
        GameSession a,b;
        const auto observeSync = [](GameSession& session,int& replies,VitalsOrder& order) {
            const auto receive = session.wire.packet;
            session.wire.packet = [receive,&session,&replies,&order](PacketType type,const QByteArray& body) {
                receive(type,body);
                if (type == PacketType::S2C_PartyResult && body.size() == qsizetype(sizeof(S2C_PartyResult))) {
                    S2C_PartyResult result{};
                    std::memcpy(&result,body.constData(),sizeof result);
                    if (result.operation == uint8_t(PartyOperation::Sync) && result.result == 0) ++replies;
                }
                if (type == PacketType::S2C_PartySnapshot) {
                    ++order.snapshots;
                    order.bad = order.bad || session.partyVitalsReady;
                    for (const auto& member : session.party.members)
                        order.bad = order.bad || member.vitalsKnown || member.shieldAvailable ||
                            member.hp || member.hpMax || member.shield || member.shieldMax;
                    order.awaitingFull = true;
                }
                if (uint16_t(type) == 1046) {
                    order.bad = order.bad || !session.partyReady || session.partyVersion != 2 || body.size() != 153;
                    if (body.size() != 153) return;
                    const bool full = (uint8_t(body[4]) & 1u) != 0;
                    if (full) {
                        ++order.fulls;
                        uint32_t wireParty = 0;
                        std::memcpy(&wireParty,body.constData(),sizeof wireParty);
                        order.bad = order.bad || !order.awaitingFull || !session.partyVitalsReady ||
                            wireParty != session.party.id || uint8_t(body[5]) != session.party.members.size();
                        const auto count = uint8_t(body[5]);
                        if (count <= 7 && count == session.party.members.size()) {
                            for (uint8_t index = 0; index < count; ++index) {
                                uint32_t alias = 0;
                                std::memcpy(&alias,body.constData()+6+index*21,sizeof alias);
                                order.bad = order.bad || alias != session.party.members[index].alias;
                            }
                        } else {
                            order.bad = true;
                        }
                        order.awaitingFull = false;
                    } else {
                        order.bad = order.bad || order.awaitingFull;
                    }
                }
            };
        };
        observeSync(a,aSyncResults,aOrder); observeSync(b,bSyncResults,bOrder);
        a.error = b.error = [&errors](const QString&) { ++errors; };
        a.chatAdded = [&aChats](const QString& line) { aChats.push_back(line); };
        b.chatAdded = [&bChats](const QString& line) { bChats.push_back(line); };
        QVERIFY(a.login(credentials(quint16(port),suffix,QStringLiteral("qa"))));
        QVERIFY(b.login(credentials(quint16(port),suffix,QStringLiteral("qb"))));
        QTRY_VERIFY_WITH_TIMEOUT(a.inGame && b.inGame && a.partyReady && b.partyReady &&
                                a.partyVitalsReady && b.partyVitalsReady &&
                                a.heartbeatAcks >= 1 && b.heartbeatAcks >= 1,15000);
        QVERIFY(a.sessionId && b.sessionId && a.sessionId != b.sessionId);
        QCOMPARE(a.partyMaximum,uint8_t(7));
        QCOMPARE(b.partyMaximum,uint8_t(7));
        QCOMPARE(a.partyVersion,uint16_t(2));
        QCOMPARE(b.partyVersion,uint16_t(2));
        QVERIFY(members(a,0,0,{}));
        QVERIFY(members(b,0,0,{}));
        QVERIFY(a.createParty());
        QTRY_VERIFY_WITH_TIMEOUT(a.party.id != 0,5000);
        const auto party = a.party.id;
        QVERIFY(members(a,party,a.sessionId,{a.sessionId}));
        QTRY_VERIFY_WITH_TIMEOUT(vitals(a,a,b),5000);
        QVERIFY(a.inviteParty(b.sessionId));
        QTRY_VERIFY_WITH_TIMEOUT(b.partyInvitation.id != 0,5000);
        QCOMPARE(b.partyInvitation.inviter,a.sessionId);
        QCOMPARE(b.partyInvitation.party,party);
        QVERIFY(b.partyInviteRemainingMs() > 0);
        QVERIFY(b.respondParty(true));
        QTRY_VERIFY_WITH_TIMEOUT(members(a,party,a.sessionId,{a.sessionId,b.sessionId}) &&
                                members(b,party,a.sessionId,{a.sessionId,b.sessionId}),5000);
        QTRY_VERIFY_WITH_TIMEOUT(!b.partyInvitation.id && !b.partyResponding,5000);
        QTRY_VERIFY_WITH_TIMEOUT(vitals(a,a,b) && vitals(b,a,b),5000);
        QVERIFY(a.delegateParty(b.sessionId));
        QTRY_VERIFY_WITH_TIMEOUT(members(a,party,b.sessionId,{b.sessionId,a.sessionId}) &&
                                members(b,party,b.sessionId,{b.sessionId,a.sessionId}),5000);
        QTRY_VERIFY_WITH_TIMEOUT(vitals(a,a,b) && vitals(b,a,b),5000);
        const auto marker = QStringLiteral("qt_party_")+suffix;
        QVERIFY(b.chat(ChatChannel::Party,marker));
        const auto delivered = [&marker](const QStringList& lines) {
            return std::count_if(lines.cbegin(),lines.cend(),[&marker](const QString& line) {
                return line.contains(QStringLiteral("[Party]")) && line.endsWith(marker);
            });
        };
        QTRY_VERIFY_WITH_TIMEOUT(delivered(aChats) >= 1 && delivered(bChats) >= 1,5000);
        // Automatic heartbeats share a fixed ACK and cannot identify a fresh
        // barrier. These are the first Sync operations on the two connections;
        // observe their correlated results after the normal GameSession handler.
        QVERIFY(b.syncParty());
        QTRY_COMPARE_WITH_TIMEOUT(bSyncResults,1,5000);
        QVERIFY(a.syncParty());
        QTRY_COMPARE_WITH_TIMEOUT(aSyncResults,1,5000);
        QTRY_VERIFY_WITH_TIMEOUT(vitals(a,a,b) && vitals(b,a,b),5000);
        QCOMPARE(delivered(aChats),1);
        QCOMPARE(delivered(bChats),1);
        QVERIFY(a.leaveParty());
        QTRY_VERIFY_WITH_TIMEOUT(members(a,0,0,{}) && members(b,party,b.sessionId,{b.sessionId}),5000);
        QTRY_VERIFY_WITH_TIMEOUT(a.partyVitalsReady && vitals(b,a,b),5000);
        QVERIFY(!a.chat(ChatChannel::Party,QStringLiteral("partyless")));
        // The local rejection above is an expected UI error, not a server error.
        QCOMPARE(errors,1);
        QVERIFY(b.leaveParty());
        QTRY_VERIFY_WITH_TIMEOUT(members(b,0,0,{}),5000);
        QTRY_VERIFY_WITH_TIMEOUT(b.partyVitalsReady,5000);
        QCOMPARE(errors,1);
        QVERIFY(!aOrder.bad && !bOrder.bad);
        QVERIFY(!aOrder.awaitingFull && !bOrder.awaitingFull);
        // Several snapshots in a tick may coalesce into one Full for the final
        // roster. Each snapshot clears state, and no delta may precede that Full.
        QVERIFY(aOrder.fulls > 0 && aOrder.fulls <= aOrder.snapshots);
        QVERIFY(bOrder.fulls > 0 && bOrder.fulls <= bOrder.snapshots);
        a.logout(); b.logout();
        QVERIFY(!a.inGame && !b.inGame && !a.partyReady && !b.partyReady);
        QVERIFY(!a.partyVitalsReady && !b.partyVitalsReady);
        QCOMPARE(a.partyVersion,uint16_t(0));
        QCOMPARE(b.partyVersion,uint16_t(0));
        QVERIFY(members(a,0,0,{}) && members(b,0,0,{}));
    }
};

QTEST_MAIN(PartyProcessTests)
#include "qt_party_process_tests.moc"
