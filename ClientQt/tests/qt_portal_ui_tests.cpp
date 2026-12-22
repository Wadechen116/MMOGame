#include "GameWindow.h"
#include "AppFonts.h"
#include "UiLocalization.h"

#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QtTest>

using namespace mmo::qtclient;

class PortalUiTests : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { configureOffscreenFonts(); }
    void fallbackKeepsDestinationAndGatewayTrust()
    {
        LoginRequest source;
        source.host = QStringLiteral("gateway.example.invalid"); source.port = 19077;
        source.username = QStringLiteral("portal_user"); source.password = QStringLiteral("secret123");
        source.character = QStringLiteral("PortalHero");
        source.transport.tls = true; source.transport.routePreface = true;
        source.transport.caFile = QStringLiteral(":/portal-ui-test/missing-ca.pem");
        source.transport.peerName = QStringLiteral("gateway.example.invalid");
        source.transport.world = 1; source.transport.map = 7; source.transport.region = 3;
        GameWindow window; window.setLoginRequest(source); window.show();

        // The public callback is the existing session/UI boundary. An invalid
        // local CA stores the request without opening a socket or needing TLS
        // fixtures; this test exercises UI handling, not the portal protocol.
        auto target = source;
        target.transport.world = 2; target.transport.map = 9; target.transport.region = 5;
        QVERIFY(window.session().login(target));
        QTRY_VERIFY(!window.session().busy);
        QVERIFY(!window.session().wire.isConnected());
        QVERIFY(window.session().loginRequired);
        window.session().loginRequired();

        auto* password = window.findChild<QLineEdit*>(QStringLiteral("password")); QVERIFY(password);
        auto* host = window.findChild<QLineEdit*>(QStringLiteral("serverHost")); QVERIFY(host);
        auto* port = window.findChild<QSpinBox*>(QStringLiteral("serverPort")); QVERIFY(port);
        auto* login = window.findChild<QPushButton*>(QStringLiteral("loginButton")); QVERIFY(login);
        auto* status = window.findChild<QLabel*>(QStringLiteral("loginStatus")); QVERIFY(status);
        QVERIFY(password->text().isEmpty()); QVERIFY(password->isVisible() && password->isEnabled());
        QVERIFY(login->isVisible() && login->isEnabled());
        QCOMPARE(host->text(),source.host); QCOMPARE(port->value(),int(source.port));
        QCOMPARE(status->text(),uiText("Destination saved. Please sign in again."));
        const auto reminder = status->text();
        window.session().status = QStringLiteral("Disconnected");
        window.session().changed(GameSession::Connection);
        QCOMPARE(status->text(),reminder);

        // A missing password fails local validation and keeps the destination
        // reminder. A subsequent explicit sign-in reuses the saved route only.
        window.startLogin(); QCOMPARE(status->text(),reminder);
        password->setText(QStringLiteral("secret456")); window.startLogin();
        QTRY_VERIFY(!window.session().busy);
        const auto retained = window.session().transportProfile();
        QCOMPARE(retained.world,target.transport.world); QCOMPARE(retained.map,target.transport.map);
        QCOMPARE(retained.region,target.transport.region); QVERIFY(retained.routePreface && retained.tls);
        QCOMPARE(retained.caFile,source.transport.caFile); QCOMPARE(retained.peerName,source.transport.peerName);
        QCOMPARE(host->text(),source.host); QCOMPARE(port->value(),int(source.port));
        QVERIFY(status->text() != reminder);
        QVERIFY(!window.session().wire.isConnected());
    }
};

QTEST_MAIN(PortalUiTests)
#include "qt_portal_ui_tests.moc"
