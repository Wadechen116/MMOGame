#include "GameWindow.h"
#include "AppFonts.h"
#include "UiLocalization.h"
#include <PartyRules.h>
#include <ClientReleaseRules.h>

#include <QApplication>
#include <QCommandLineParser>
#include <QImage>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QTabWidget>
#include <cstdio>
#include <memory>

int main(int argc,char** argv)
{
    for (int index=1;index<argc;++index) if (QByteArray(argv[index])=="--build-info") {
        std::printf("{\"releaseProtocolVersion\":%u,\"clientBuild\":%u}\n",
            unsigned(ClientReleaseRules::kReleaseProtocolVersion),unsigned(ClientReleaseRules::kClientBuildId));
        return 0;
    }
    bool smoke = false;
    for (int index = 1; index < argc; ++index) if (QByteArray(argv[index]) == "--smoke") smoke = true;
    if (smoke && qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) qputenv("QT_QPA_PLATFORM","offscreen");
    QApplication app(argc,argv); app.setApplicationName(QStringLiteral("MMOGameQtClient")); app.setApplicationVersion(QStringLiteral("0.1"));
    mmo::qtclient::configureOffscreenFonts();
    QCommandLineParser parser; parser.setApplicationDescription(QStringLiteral("Cross-platform MMOGame client")); parser.addHelpOption(); parser.addVersionOption();
    parser.addOptions({
        {QStringLiteral("language"),QStringLiteral("UI language: zh-TW (default) or en"),QStringLiteral("language"),QStringLiteral("zh-TW")},
        {QStringLiteral("host"),QStringLiteral("Server address"),QStringLiteral("address"),QStringLiteral("127.0.0.1")},
        {QStringLiteral("port"),QStringLiteral("Server port"),QStringLiteral("port"),QStringLiteral("9000")},
        {QStringLiteral("tls"),QStringLiteral("Require TLS with certificate verification")},
        {QStringLiteral("tls-ca"),QStringLiteral("PEM CA bundle for TLS"),QStringLiteral("file")},
        {QStringLiteral("tls-peer-name"),QStringLiteral("Expected TLS certificate DNS name"),QStringLiteral("name")},
        {QStringLiteral("gateway-world"),QStringLiteral("Gateway destination world (requires TLS and all destination fields)"),QStringLiteral("id")},
        {QStringLiteral("gateway-map"),QStringLiteral("Gateway destination map"),QStringLiteral("id")},
        {QStringLiteral("gateway-region"),QStringLiteral("Gateway destination region"),QStringLiteral("id")},
        {QStringLiteral("account"),QStringLiteral("Account name"),QStringLiteral("name")},
        {QStringLiteral("character"),QStringLiteral("Character name"),QStringLiteral("name")},
        {QStringLiteral("password-env"),QStringLiteral("Environment variable containing the password"),QStringLiteral("variable")},
        {QStringLiteral("register"),QStringLiteral("Create the account before signing in")},
        {QStringLiteral("connect"),QStringLiteral("Connect using the supplied fields")},
        {QStringLiteral("party-reward-feedback"),QStringLiteral("Opt in to draft schema17 party reward hints (matching backend only)")},
        {QStringLiteral("adaptive-interpolation"),QStringLiteral("Use experimental bounded snapshot timing for remote entities")},
        {QStringLiteral("party-version"),QStringLiteral("Party protocol version (1, 2 or 3; 3 requires server loot support)"),QStringLiteral("version"),QStringLiteral("2")},
        {QStringLiteral("smoke"),QStringLiteral("Run an offscreen real-server connection/chat check, then exit")},
        {QStringLiteral("require-motion"),QStringLiteral("Require a real Motion v1 snapshot and movement acknowledgement during smoke")},
        {QStringLiteral("require-party-vitals"),QStringLiteral("Require a solo party and authoritative HP state during smoke")},
        {QStringLiteral("require-portal"),QStringLiteral("Require one real portal transition during the owned smoke test")},
        {QStringLiteral("portal-target-map"),QStringLiteral("Expected destination map during portal smoke"),QStringLiteral("id")},
        {QStringLiteral("portal-id"),QStringLiteral("Owned fixture portal identifier during smoke"),QStringLiteral("id")},
        {QStringLiteral("require-social"),QStringLiteral("Require a displayed Social v2 delivery and UI receipt during smoke")},
        {QStringLiteral("smoke-release-file"),QStringLiteral("Wait for an owned test controller's release file before completing smoke"),QStringLiteral("file")},
        {QStringLiteral("render"),QStringLiteral("Save a game screenshot during the smoke check"),QStringLiteral("file")},
        {QStringLiteral("timeout-ms"),QStringLiteral("Smoke deadline"),QStringLiteral("milliseconds"),QStringLiteral("15000")}
    });
    parser.process(app);
    mmo::qtclient::UiTranslator translator;
    const auto language = parser.value(QStringLiteral("language"));
    if (language != QStringLiteral("zh-TW") && language != QStringLiteral("en")) return 2;
    if (language == QStringLiteral("zh-TW") && (translator.isEmpty() || !app.installTranslator(&translator))) return 2;
    // Font fallback uses existing system fonts; no installation or redistribution.
    QFont uiFont = app.font();
    uiFont.setFamilies({QStringLiteral("Microsoft JhengHei"),QStringLiteral("Noto Sans CJK TC"),QStringLiteral("Segoe UI"),uiFont.family()});
    app.setFont(uiFont);
    bool validPort = false; const auto port = parser.value(QStringLiteral("port")).toUInt(&validPort);
    if (!validPort || !port || port > 65535) return 2;
    mmo::qtclient::LoginRequest request; request.host = parser.value(QStringLiteral("host")); request.port = quint16(port);
    request.adaptiveInterpolation = parser.isSet(QStringLiteral("adaptive-interpolation"));
    request.partyRewardFeedback = parser.isSet(QStringLiteral("party-reward-feedback"));
    bool partyVersionOk = false;
    const auto partyVersion = parser.value(QStringLiteral("party-version")).toUInt(&partyVersionOk);
    if (!partyVersionOk || partyVersion > UINT16_MAX || !PartyRules::SupportedVersion(uint16_t(partyVersion))) return 2;
    request.partyVersion = uint16_t(partyVersion);
    if (parser.isSet(QStringLiteral("require-party-vitals")) && !PartyRules::SupportsVitals(uint16_t(partyVersion))) return 2;
    request.transport.tls = parser.isSet(QStringLiteral("tls"));
    request.transport.caFile = parser.value(QStringLiteral("tls-ca"));
    request.transport.peerName = parser.value(QStringLiteral("tls-peer-name"));
    const bool anyRoute = parser.isSet(QStringLiteral("gateway-world")) || parser.isSet(QStringLiteral("gateway-map")) ||
        parser.isSet(QStringLiteral("gateway-region"));
    if (anyRoute) {
        bool worldOk = false,mapOk = false,regionOk = false;
        request.transport.world = parser.value(QStringLiteral("gateway-world")).toULongLong(&worldOk);
        request.transport.map = parser.value(QStringLiteral("gateway-map")).toULongLong(&mapOk);
        request.transport.region = parser.value(QStringLiteral("gateway-region")).toULongLong(&regionOk);
        if (!request.transport.tls || !worldOk || !mapOk || !regionOk || !request.transport.world ||
            request.transport.world > quint64(INT64_MAX) || !request.transport.map || request.transport.map > 65535 ||
            !request.transport.region || request.transport.region > quint64(INT64_MAX)) return 2;
        request.transport.routePreface = true;
    }
    if (request.transport.tls != (!request.transport.caFile.isEmpty() && !request.transport.peerName.trimmed().isEmpty()) ||
        (!request.transport.tls && (!request.transport.caFile.isEmpty() || !request.transport.peerName.isEmpty()))) return 2;
    const bool requirePortal = parser.isSet(QStringLiteral("require-portal"));
    bool validPortalMap = false,validPortalId = false;
    const auto portalMap = parser.value(QStringLiteral("portal-target-map")).toUInt(&validPortalMap);
    const auto portalId = parser.value(QStringLiteral("portal-id")).toUInt(&validPortalId);
    if (requirePortal && (!smoke || !request.transport.tls || !request.transport.routePreface ||
        !validPortalMap || !portalMap || portalMap > 65535 || !validPortalId || !portalId)) return 2;
    if (!requirePortal && (parser.isSet(QStringLiteral("portal-target-map")) || parser.isSet(QStringLiteral("portal-id")))) return 2;
    request.username = parser.value(QStringLiteral("account")); request.character = parser.value(QStringLiteral("character"));
    const auto environment = parser.value(QStringLiteral("password-env"));
    if (!environment.isEmpty()) {
        if (!QRegularExpression(QStringLiteral("^[A-Za-z_][A-Za-z0-9_]*$")).match(environment).hasMatch()) return 2;
        request.password = QString::fromUtf8(qgetenv(environment.toLatin1().constData()));
    }
    mmo::qtclient::GameWindow window; window.setLoginRequest(request); window.show();
    if (smoke) {
        bool validTimeout = false; const int timeout = parser.value(QStringLiteral("timeout-ms")).toInt(&validTimeout);
        if (!validTimeout || timeout < 1000 || timeout > 120000 || request.password.isEmpty()) return 2;
        auto* poll = new QTimer(&app); poll->setInterval(20);
        auto* deadline = new QTimer(&app); deadline->setSingleShot(true);
        auto finished = std::make_shared<bool>(false); auto sentChat = std::make_shared<bool>(false);
        auto sentMove = std::make_shared<bool>(false); auto moveStart = std::make_shared<QPointF>();
        auto sentAction = std::make_shared<bool>(false);
        auto portalLastMove = std::make_shared<quint64>(0);
        auto portalRequested = std::make_shared<bool>(false);
        auto partyRequested = std::make_shared<bool>(false);
        const auto report = [&window,&app,&parser,poll,deadline,finished,requirePortal,portalMap](bool ok) {
            if (*finished) return;
            *finished = true; poll->stop(); deadline->stop();
            const auto& session = window.session();
            const QJsonObject result{{QStringLiteral("ok"),ok},{QStringLiteral("inGame"),session.inGame},
                {QStringLiteral("map"),int(session.mapId)},{QStringLiteral("monsters"),int(session.monsters.size())},
                {QStringLiteral("heartbeatAcks"),qint64(session.heartbeatAcks)},
                {QStringLiteral("motionReady"),session.motionReady},{QStringLiteral("motionAcks"),qint64(session.motionAcks)},
                {QStringLiteral("motionSnapshots"),qint64(session.motionSnapshots)},
                {QStringLiteral("actionResults"),qint64(session.actionResults)}};
            auto summary = result;
            summary.insert(QStringLiteral("adaptiveInterpolation"),parser.isSet(QStringLiteral("adaptive-interpolation")));
            summary.insert(QStringLiteral("interpolationDelayMs"),int(session.interpolationDelayMs()));
            summary.insert(QStringLiteral("interpolationCadenceKnown"),session.interpolationCadenceKnown());
            summary.insert(QStringLiteral("socialReady"),session.socialReady);
            summary.insert(QStringLiteral("partyVersion"),int(session.partyVersion));
            summary.insert(QStringLiteral("partyVitalsReady"),session.partyVitalsReady);
            summary.insert(QStringLiteral("partyMembers"),int(session.party.members.size()));
            summary.insert(QStringLiteral("localHp"),session.local.hp);
            for (const auto& member : session.party.members) if (member.alias == session.sessionId) {
                summary.insert(QStringLiteral("partySelfHp"),member.hp);
                summary.insert(QStringLiteral("partySelfHpMax"),member.hpMax);
                summary.insert(QStringLiteral("partySelfShieldAvailable"),member.shieldAvailable);
            }
            summary.insert(QStringLiteral("socialDeliveries"),qint64(session.socialDeliveries));
            summary.insert(QStringLiteral("socialReceipts"),qint64(session.socialReceipts));
            summary.insert(QStringLiteral("portalTransfers"),qint64(session.portalTransfers));
            summary.insert(QStringLiteral("portalSourceMap"),int(session.portalSourceMap));
            summary.insert(QStringLiteral("portalMap"),int(session.mapId));
            summary.insert(QStringLiteral("portalCompleted"),requirePortal && session.portalTransfers >= 1 && session.mapId == portalMap);
            const auto bytes = QJsonDocument(summary).toJson(QJsonDocument::Compact);
            std::fwrite(bytes.constData(),1,size_t(bytes.size()),stdout); std::fputc('\n',stdout); std::fflush(stdout);
            window.session().logout(); QTimer::singleShot(150,&app,[&app,ok] { app.exit(ok ? 0 : 1); });
        };
        QObject::connect(deadline,&QTimer::timeout,&app,[report] { report(false); });
        QObject::connect(poll,&QTimer::timeout,&app,[&window,&parser,sentChat,sentMove,moveStart,sentAction,report,
            requirePortal,portalMap,portalId,portalLastMove,portalRequested,partyRequested] {
            auto& session = window.session();
            if (!session.inGame || !session.mapId || session.local.hp <= 0 || !session.heartbeatAcks) return;
            if (parser.isSet(QStringLiteral("require-party-vitals"))) {
                if (!PartyRules::SupportsVitals(session.partyVersion) || !session.partyVitalsReady) return;
                if (!session.party.id) {
                    if (!*partyRequested) { *partyRequested = true; if (!session.createParty()) { report(false); return; } }
                    return;
                }
                if (session.party.members.size() != 1) { report(false); return; }
                const auto& member = session.party.members[0];
                if (!member.vitalsKnown || member.alias != session.sessionId || member.hp != session.local.hp ||
                    member.hpMax != session.local.maxHp || member.shieldAvailable) return;
                auto* tabs = window.findChild<QTabWidget*>(QStringLiteral("gameTabs"));
                auto* page = window.findChild<QWidget*>(QStringLiteral("partyPage"));
                if (!tabs || !page) { report(false); return; }
                tabs->setCurrentWidget(page);
            }
            if (requirePortal && session.portalTransfers == 0) {
                if (!session.motionReady || !session.motionSnapshots) return;
                // The owned two-map fixture starts at (899.95,504), immediately
                // outside portal101. Ordinary input crosses its actual trigger.
                if (session.now()-*portalLastMove >= 100 && session.local.position.x() < 900.15) {
                    *portalLastMove = session.now();
                    session.move(session.movementOrigin()+QPointF(0.08,0),3);
                }
                if (!*portalRequested && session.local.position.x() >= 900.0) {
                    *portalRequested = true; session.usePortal(portalId);
                }
                return;
            }
            if (requirePortal && session.mapId != portalMap) { report(false); return; }
            if (parser.isSet(QStringLiteral("require-social")) &&
                (!session.socialReady || !session.socialDeliveries || !session.socialReceipts)) return;
            if (parser.isSet(QStringLiteral("require-motion"))) {
                if (!session.motionReady || !session.motionSnapshots) return;
                if (!*sentMove) {
                    *sentMove = true; *moveStart = session.local.position;
                    session.move(*moveStart+QPointF(0.12,0),3); return;
                }
                if (!session.motionAcks || session.local.position.x() <= moveStart->x()+0.005) return;
                if (!requirePortal && !*sentAction) {
                    if (session.monsters.isEmpty()) return;
                    *sentAction = true; session.attack(session.monsters.cbegin().key()); return;
                }
                if (!requirePortal && !session.actionResults) return;
            }
            // An opt-in smoke must exercise learned timing, not merely report
            // the unchanged 100ms fallback before enough snapshots arrive.
            if (parser.isSet(QStringLiteral("adaptive-interpolation")) &&
                !session.interpolationCadenceKnown()) return;
            if (!*sentChat) { *sentChat = session.chat(ChatChannel::Normal,QStringLiteral("Qt smoke check")); return; }
            bool echoed = false; for (const auto& line : session.history) if (line.contains(QStringLiteral("Qt smoke check"))) echoed = true;
            if (!echoed) return;
            const auto release = parser.value(QStringLiteral("smoke-release-file"));
            if (!release.isEmpty() && !QFileInfo::exists(release)) return;
            const auto render = parser.value(QStringLiteral("render"));
            if (!render.isEmpty()) {
                QImage image(window.size(),QImage::Format_ARGB32_Premultiplied); image.fill(Qt::transparent); window.render(&image);
                if (!image.save(render)) { report(false); return; }
            }
            report(true);
        });
        deadline->start(timeout); poll->start();
        QTimer::singleShot(0,&window,[&window,&parser] { window.startLogin(parser.isSet(QStringLiteral("register"))); });
    } else if (parser.isSet(QStringLiteral("connect"))) {
        QTimer::singleShot(0,&window,[&window,&parser] { window.startLogin(parser.isSet(QStringLiteral("register"))); });
    }
    return app.exec();
}
