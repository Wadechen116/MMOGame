#include "GameWindow.h"
#include "AppFonts.h"
#include "UiLocalization.h"

#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QtTest>
#include <algorithm>
#include <cstring>

using namespace mmo::qtclient;

namespace {
struct ChatRecord { uint8_t channel; uint32_t sender; QString name,message; };
struct Observation { QVector<ChatRecord> chats; int syncReplies = 0; };

void observe(GameSession& session,Observation& observation)
{
    const auto receive = session.wire.packet;
    session.wire.packet = [receive,&observation](PacketType type,const QByteArray& body) {
        receive(type,body);
        if (type == PacketType::S2C_ChatMessage && body.size() == qsizetype(sizeof(S2C_ChatMessage))) {
            S2C_ChatMessage value{}; std::memcpy(&value,body.constData(),sizeof value);
            const auto name = QByteArray(value.senderName,sizeof value.senderName).split('\0').front();
            const auto message = QByteArray(value.message,sizeof value.message).split('\0').front();
            observation.chats.push_back({value.channel,value.senderId,QString::fromUtf8(name),QString::fromUtf8(message)});
        }
        if (type == PacketType::S2C_PartyResult && body.size() == qsizetype(sizeof(S2C_PartyResult))) {
            S2C_PartyResult value{}; std::memcpy(&value,body.constData(),sizeof value);
            if (value.operation == uint8_t(PartyOperation::Sync) && value.result == 0) ++observation.syncReplies;
        }
    };
}

int systemReplies(const Observation& observation,const QString& message)
{
    return int(std::count_if(observation.chats.cbegin(),observation.chats.cend(),[&](const ChatRecord& record) {
        return record.channel == uint8_t(ChatChannel::System) && record.sender == 0 &&
            record.name == QStringLiteral("[GM]") && record.message == message;
    }));
}

LoginRequest request(quint16 port,const char* account,const char* character)
{
    LoginRequest result; result.host = QStringLiteral("127.0.0.1"); result.port = port;
    result.username = qEnvironmentVariable(account); result.character = qEnvironmentVariable(character);
    result.password = qEnvironmentVariable("MMO_QT_GM_PASSWORD"); result.partyVersion = 2;
    return result;
}
}

// Only the Python fixture provisions authority and starts a private server. No
// client-side GM authority or gold model is fabricated: gold is checked by the
// driver in its own SQLite database after these real logout/relogin operations.
class GmProcessTests : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { configureOffscreenFonts(); }
    void chineseGmChatAndPersistence()
    {
        const auto configured = qEnvironmentVariable("MMO_QT_GM_PORT");
        if (configured.isEmpty()) QSKIP("Owned GM server fixture is not configured.");
        bool valid = false; const auto port = configured.toUInt(&valid);
        QVERIFY(valid && port > 0 && port <= 65535 && port != 19001);
        const auto gmRequest = request(quint16(port),"MMO_QT_GM_ACCOUNT","MMO_QT_GM_CHARACTER");
        const auto userRequest = request(quint16(port),"MMO_QT_GM_USER_ACCOUNT","MMO_QT_GM_USER_CHARACTER");
        QVERIFY(!gmRequest.username.isEmpty() && !userRequest.username.isEmpty());
        QVERIFY(!gmRequest.character.isEmpty() && !userRequest.character.isEmpty());
        QVERIFY(gmRequest.password.size() >= 6 && gmRequest.password.size() <= 31);
        UiTranslator translator; QVERIFY(!translator.isEmpty()); QVERIFY(qApp->installTranslator(&translator));
        Observation gmObserved,userObserved; // Must outlive the windows' receive callbacks.
        GameWindow gm,user; gm.show(); user.show();
        auto* gmInput = gm.findChild<QLineEdit*>(QStringLiteral("chatInput"));
        auto* userInput = user.findChild<QLineEdit*>(QStringLiteral("chatInput"));
        auto* gmHistory = gm.findChild<QPlainTextEdit*>(QStringLiteral("chatHistory"));
        auto* userHistory = user.findChild<QPlainTextEdit*>(QStringLiteral("chatHistory"));
        QVERIFY(gmInput && userInput && gmHistory && userHistory);
        auto* loginButton = gm.findChild<QPushButton*>(QStringLiteral("loginButton")); QVERIFY(loginButton);
        QCOMPARE(loginButton->text(),QStringLiteral("登入"));
        observe(gm.session(),gmObserved); observe(user.session(),userObserved);
        gm.setLoginRequest(gmRequest); user.setLoginRequest(userRequest);
        gm.startLogin(); user.startLogin();
        QTRY_VERIFY_WITH_TIMEOUT(gm.session().inGame && user.session().inGame &&
                                gm.session().partyReady && user.session().partyReady,15000);
        QCOMPARE(gm.session().local.name,gmRequest.character);
        QCOMPARE(user.session().local.name,userRequest.character);
        QVERIFY(gmInput->isVisible() && gmInput->isEnabled());
        QVERIFY(userInput->isVisible() && userInput->isEnabled());
        gmHistory->clear(); userHistory->clear(); gmObserved.chats.clear(); userObserved.chats.clear();

        // Go through the actual editable chat widget and its Return binding.
        // Each window installs an application event filter which consults the
        // active focus widget. Activate the intended window before sending keys;
        // setFocus alone on an inactive window can leave Return owned by its peer.
        gm.raise(); gm.activateWindow(); gmInput->setFocus(Qt::OtherFocusReason);
        QTRY_VERIFY_WITH_TIMEOUT(gmInput->hasFocus(),3000);
        QTest::keyClicks(gmInput,"/money 4321");
        QCOMPARE(gmInput->text(),QStringLiteral("/money 4321"));
        QTest::keyClick(gmInput,Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(gmInput->text().isEmpty(),3000);
        QTRY_COMPARE_WITH_TIMEOUT(systemReplies(gmObserved,QStringLiteral("Gold set to 4321")),1,10000);
        QTRY_VERIFY_WITH_TIMEOUT(gmHistory->toPlainText().contains(QStringLiteral("[GM]: Gold set to 4321")),3000);
        // The first correlated Sync reply on the observer follows command fanout
        // already enqueued by the game thread. It is not an uncorrelated timer ACK.
        QVERIFY(user.session().syncParty()); QTRY_COMPARE_WITH_TIMEOUT(userObserved.syncReplies,1,5000);
        QCOMPARE(userObserved.chats.size(),0); QVERIFY(userHistory->toPlainText().isEmpty());
        QCOMPARE(gmObserved.chats.size(),1);

        user.raise(); user.activateWindow(); userInput->setFocus(Qt::OtherFocusReason);
        QTRY_VERIFY_WITH_TIMEOUT(userInput->hasFocus(),3000);
        QTest::keyClicks(userInput,"/money 9");
        QCOMPARE(userInput->text(),QStringLiteral("/money 9"));
        QTest::keyClick(userInput,Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(userInput->text().isEmpty(),3000);
        QTRY_COMPARE_WITH_TIMEOUT(systemReplies(userObserved,QStringLiteral("Unknown command")),1,5000);
        QTRY_VERIFY_WITH_TIMEOUT(userHistory->toPlainText().contains(QStringLiteral("[GM]: Unknown command")),3000);
        QVERIFY(gm.session().syncParty()); QTRY_COMPARE_WITH_TIMEOUT(gmObserved.syncReplies,1,5000);
        QCOMPARE(gmObserved.chats.size(),1); QCOMPARE(userObserved.chats.size(),1);
        QVERIFY(!gmHistory->toPlainText().contains(QStringLiteral("/money")));
        QVERIFY(!userHistory->toPlainText().contains(QStringLiteral("/money")));

        const auto preview = qEnvironmentVariable("MMO_QT_GM_PREVIEW");
        if (!preview.isEmpty()) QVERIFY(gm.grab().save(preview));
        gm.session().logout(); user.session().logout();
        QTRY_VERIFY_WITH_TIMEOUT(!gm.session().wire.isConnected() && !user.session().wire.isConnected(),3000);
        QTest::qWait(1000); // Let server-side logout saves/lease release finish before the new sign-in.
        gm.setLoginRequest(gmRequest); user.setLoginRequest(userRequest);
        gm.startLogin(); user.startLogin();
        QTRY_VERIFY_WITH_TIMEOUT(gm.session().inGame && user.session().inGame,15000);
        QCOMPARE(gm.session().local.name,gmRequest.character);
        QCOMPARE(user.session().local.name,userRequest.character);
        // Both entry callbacks focus their own world view again. Prove each
        // editable chat input can regain active focus after the real re-login.
        gm.raise(); gm.activateWindow(); gmInput->setFocus(Qt::OtherFocusReason);
        QTRY_VERIFY_WITH_TIMEOUT(gmInput->hasFocus(),3000);
        user.raise(); user.activateWindow(); userInput->setFocus(Qt::OtherFocusReason);
        QTRY_VERIFY_WITH_TIMEOUT(userInput->hasFocus(),3000);
        gm.session().logout(); user.session().logout();
        QTRY_VERIFY_WITH_TIMEOUT(!gm.session().wire.isConnected() && !user.session().wire.isConnected(),3000);
    }
};

QTEST_MAIN(GmProcessTests)
#include "qt_gm_process_tests.moc"
