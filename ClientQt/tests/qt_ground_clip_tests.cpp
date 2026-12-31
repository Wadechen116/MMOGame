#include "AppFonts.h"
#include "WorldView.h"
#include "GroundClipFixture.h"
#include "ground_clip_reference/ReferenceWorldView.h"
#include "GroundClip.h"
#include <QDir>
#include <QtTest>

using namespace mmo::qtclient;
namespace {
void SaveFailure(const QImage& reference,const QImage& candidate)
{
    const QString path = qEnvironmentVariable("MMO_GROUND_CLIP_FAILURE_DIR");
    if (path.isEmpty()) return;
    const QDir directory(path); if (!directory.exists()) return; // caller owns existing project-local directory
    const auto tag = QString::fromLatin1(QTest::currentDataTag());
    reference.save(directory.filePath(QStringLiteral("ground-%1-reference.png").arg(tag)));
    candidate.save(directory.filePath(QStringLiteral("ground-%1-candidate.png").arg(tag)));
}
void Equal(const QImage& reference,const QImage& candidate)
{
    QVERIFY2(!reference.isNull() && !candidate.isNull(),"Both render targets must allocate real pixel storage");
    const auto different = groundtest::Differences(reference,candidate);
    if (different) SaveFailure(reference,candidate);
    QVERIFY2(different == 0,qPrintable(QStringLiteral("Ground-only differential: %1 pixels differ").arg(different)));
}
}
class GroundClipTests : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { configureOffscreenFonts(); }
    void invalidImagesNeverCountAsEquivalent()
    {
        const QImage absent;
        QCOMPARE(groundtest::Differences(absent,absent),unsigned(-1));
        QImage blank(4,4,QImage::Format_ARGB32_Premultiplied); blank.fill(Qt::transparent);
        QCOMPARE(groundtest::Differences(blank,blank),unsigned(-1));
        QImage painted(4,4,QImage::Format_ARGB32_Premultiplied); painted.fill(Qt::black);
        QCOMPARE(groundtest::Differences(painted,painted),0u);
        QVERIFY(groundtest::Differences(blank,painted) != 0u);
    }
    void staticCameraSweep_data()
    {
        QTest::addColumn<QPointF>("origin"); QTest::addColumn<QSize>("size");
        QTest::addColumn<double>("yaw"); QTest::addColumn<double>("tilt"); QTest::addColumn<int>("zoom"); QTest::addColumn<double>("dpr");
        int row = 0;
        for (const double dpr : {1.0,1.5,2.0}) for (const double yaw : {0.0,0.7,1.4,2.8}) for (const double tilt : {0.45,0.85}) for (const int zoom : {20,32,48})
            QTest::newRow(qPrintable(QStringLiteral("center-dpr%1-y%2-t%3-z%4").arg(dpr).arg(yaw).arg(tilt).arg(zoom))) << QPointF(50,50) << QSize(901,651) << yaw << tilt << zoom << dpr;
        for (const double dpr : {1.0,1.5,2.0}) for (const QPointF origin : {QPointF(0.5,0.5),QPointF(99.5,99.5),QPointF(0.5,99.5),QPointF(99.5,0.5)})
            QTest::newRow(qPrintable(QStringLiteral("map-edge-dpr%1-case%2").arg(dpr).arg(row++))) << origin << QSize(560,340) << 1.4 << 0.55 << 24 << dpr;
    }
    void staticCameraSweep()
    {
        QFETCH(QPointF,origin); QFETCH(QSize,size); QFETCH(double,yaw); QFETCH(double,tilt); QFETCH(int,zoom); QFETCH(double,dpr);
        GameSession session; groundtest::StaticGround(session,origin);
        ReferenceWorldView reference(session); WorldView candidate(session);
        const groundtest::Camera camera{yaw,tilt,zoom};
        QVERIFY(groundtest::Configure(reference,size,camera)); QVERIFY(groundtest::Configure(candidate,size,camera));
        Equal(groundtest::Image(reference,dpr),groundtest::Image(candidate,dpr));
    }
    void offscreenGroundKeepsVisibleDecoration_data()
    {
        QTest::addColumn<int>("x"); QTest::addColumn<int>("y"); QTest::addColumn<int>("tile"); QTest::addColumn<QColor>("color"); QTest::addColumn<double>("dpr");
        for (const double dpr : {1.0,1.5,2.0}) {
            QTest::newRow(qPrintable(QStringLiteral("tree-canopy-%1").arg(dpr))) << 52 << 46 << int(TileType::Tree) << QColor("#173d32") << dpr;
            QTest::newRow(qPrintable(QStringLiteral("rock-top-%1").arg(dpr))) << 50 << 83 << int(TileType::Rock) << QColor("#667572") << dpr;
        }
    }
    void offscreenGroundKeepsVisibleDecoration()
    {
        QFETCH(int,x); QFETCH(int,y); QFETCH(int,tile); QFETCH(QColor,color); QFETCH(double,dpr);
        constexpr int height = 340,width = 560,zoom = 48;
        constexpr double tilt = 0.45,footY = height+20;
        const QPointF origin(x+0.5,y+0.5-(footY-height/2.0)/(zoom*tilt));
        GameSession session; groundtest::StaticGround(session,origin); QCOMPARE(int(session.tile(x,y)),tile);
        ReferenceWorldView reference(session); WorldView candidate(session);
        const groundtest::Camera camera{0,tilt,zoom};
        QVERIFY(groundtest::Configure(reference,{width,height},camera)); QVERIFY(groundtest::Configure(candidate,{width,height},camera));
        const std::array<QPointF,4> points{{reference.projectWorld({double(x),double(y)}),reference.projectWorld({double(x+1),double(y)}),
            reference.projectWorld({double(x+1),double(y+1)}),reference.projectWorld({double(x),double(y+1)})}};
        std::array<mmo::client::GroundClipPoint,4> quad{};
        for (unsigned i = 0; i < quad.size(); ++i) quad[i] = {points[i].x(),points[i].y()};
        QVERIFY(!mmo::client::GroundQuadMayTouchViewport(quad,width,height));
        const auto before = groundtest::Image(reference,dpr),after = groundtest::Image(candidate,dpr);
        QVERIFY(!before.isNull() && !after.isNull());
        unsigned colored = 0;
        for (int py = int((height-30)*dpr); py < int(height*dpr); ++py)
            for (int px = int((width/2-24)*dpr); px < int((width/2+24)*dpr); ++px)
            colored += before.pixelColor(px,py) == color;
        QVERIFY2(colored > 12,"Reference must actually show the decoration despite its rejected ground quad");
        Equal(before,after);
    }
};
QTEST_MAIN(GroundClipTests)
#include "qt_ground_clip_tests.moc"
