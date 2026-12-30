#include "EdinburghCityPainter.h"
#include "AppFonts.h"

#include <QDir>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QFile>
#include <QtTest>
#include <algorithm>
#include <cmath>
#include <limits>

using namespace mmo::qtclient;
namespace City = mmo::qtclient::EdinburghCityPainter;
namespace {
constexpr int CanvasWidth=1360,CanvasHeight=1040;
constexpr QRgb Background=qRgb(19,34,38);
City::Options Options()
{
    City::Options options;
    options.mapId=EdinburghCityLayout::MapId;options.width=EdinburghCityLayout::Width;options.height=EdinburghCityLayout::Height;
    options.layoutAccepted=true;options.visibleWorld=QRectF(10,12,80,78);options.pixelsPerTile=12;
    return options;
}
struct Projection {
    qreal yaw=0,scale=12,tilt=0.65;QPointF center{50,50};
    QPointF operator()(QPointF p) const {
        p-=center;const qreal c=std::cos(yaw),s=std::sin(yaw);
        return {CanvasWidth*0.5+(p.x()*c-p.y()*s)*scale,CanvasHeight*0.52+(p.x()*s+p.y()*c)*scale*tilt};
    }
};
QImage Render(const City::Options& options,Projection project={},bool structures=true)
{
    project.scale=options.pixelsPerTile;QImage image(CanvasWidth,CanvasHeight,QImage::Format_ARGB32_Premultiplied);image.fill(Background);
    QPainter painter(&image);painter.setRenderHint(QPainter::Antialiasing);
    City::DrawGround(painter,options,project);if(structures)City::DrawStructures(painter,options,project);return image;
}
int Different(const QImage& a,const QImage& b)
{
    int count=0;
    for(int y=0;y<a.height();++y)for(int x=0;x<a.width();++x)if(a.pixel(x,y)!=b.pixel(x,y))++count;
    return count;
}
}

class EdinburghCityTests final:public QObject {
    Q_OBJECT
private slots:
    void initTestCase(){configureOffscreenFonts();}
    void explicitMatchingLayoutIsRequired()
    {
        auto options=Options();QVERIFY(City::Supported(options));
        const auto rendered=Render(options);QImage blank(rendered.size(),rendered.format());blank.fill(Background);
        QVERIFY(Different(rendered,blank)>100000);
        options.layoutAccepted=false;QVERIFY(!City::Supported(options));QVERIFY(Render(options)==blank);
        options=Options();options.mapId=1;QVERIFY(Render(options)==blank);
        options=Options();options.width=1000;QVERIFY(Render(options)==blank);
        options=Options();options.height=199;QVERIFY(Render(options)==blank);
    }
    void moatAndFourBridgesUseCanonicalTerrain()
    {
        const auto options=Options();const auto image=Render(options,{},false);const Projection project;
        const auto sample=[&](int x,int y){const auto p=project(QPointF(x+0.25,y+0.25));return image.pixelColor(qRound(p.x()),qRound(p.y()));};
        QCOMPARE(EdinburghCityLayout::TileAt(23,30),TileType::Water);
        const auto water=sample(23,30);QVERIFY(water.blue()>water.red()+20);
        for(const auto& bridge:EdinburghCityLayout::Bridges) {
            const int x=(bridge.left+bridge.right)/2,y=(bridge.top+bridge.bottom)/2;
            QCOMPARE(EdinburghCityLayout::TileAt(x,y),TileType::Path);
            const auto stone=sample(x,y);QVERIFY(stone.red()>stone.blue());
        }
        QCOMPARE(EdinburghCityLayout::TileAt(50,50),TileType::Path);
    }
    void waterFlowsWithoutChangingTerrain()
    {
        auto options=Options();const auto first=Render(options,{},false);
        options.seconds=0.75;const auto next=Render(options,{},false);
        QVERIFY(Different(first,next)>500);
        QCOMPARE(Render(options,{},false),next);
        QCOMPARE(EdinburghCityLayout::TileAt(23,30),TileType::Water);
    }
    void cameraYawAndTiltProjectTheWholeCity()
    {
        auto options=Options();Projection projection;const auto original=Render(options,projection);
        projection.yaw=0.55;const auto rotated=Render(options,projection);QVERIFY(Different(original,rotated)>100000);
        projection.tilt=0.45;const auto low=Render(options,projection);QVERIFY(Different(low,rotated)>50000);
        projection.yaw=-1.2;projection.tilt=0.85;QVERIFY(Different(low,Render(options,projection))>100000);
        for(const auto& object:City::Structures())QVERIFY(City::Finite(projection(object.foot)));
    }
    void animationRejectsNonfiniteValuesAndWrapsSafely()
    {
        auto options=Options();const auto zero=Render(options);
        options.seconds=(std::numeric_limits<qreal>::quiet_NaN)();QCOMPARE(Render(options),zero);
        options.seconds=(std::numeric_limits<qreal>::infinity)();QCOMPARE(Render(options),zero);
        options.seconds=-200;QCOMPARE(Render(options),zero);
        options.seconds=60;QCOMPARE(Render(options),zero);
        options.seconds=1.25;const auto finite=Render(options);options.seconds=121.25;QCOMPARE(Render(options),finite);
    }
    void structureEntriesRemainAvailableForActorDepthSorting()
    {
        auto options=Options();options.seconds=2;Projection projection;projection.yaw=0.7;
        const auto expected=Render(options,projection);
        QImage actual(CanvasWidth,CanvasHeight,QImage::Format_ARGB32_Premultiplied);actual.fill(Background);
        QPainter painter(&actual);painter.setRenderHint(QPainter::Antialiasing);City::DrawGround(painter,options,projection);
        std::vector<std::pair<qreal,std::size_t>> order;
        for(std::size_t i=0;i<City::Structures().size();++i)order.emplace_back(projection(City::Structures()[i].foot).y(),i);
        std::sort(order.begin(),order.end());
        for(const auto& item:order)City::DrawStructure(painter,item.second,options,projection);
        painter.end();QCOMPARE(actual,expected);
        int towers=0,stalls=0,rails=0,goddesses=0;
        for(const auto& object:City::Structures()) {
            if(object.kind==City::StructureKind::Tower)++towers;
            if(object.kind==City::StructureKind::Stall)++stalls;
            if(object.kind==City::StructureKind::BridgeRail)++rails;
            if(object.kind==City::StructureKind::GoddessMonument)++goddesses;
        }
        QCOMPARE(towers,4);QCOMPARE(stalls,9);QCOMPARE(rails,8);QCOMPARE(goddesses,1);
    }
    void monumentsDoNotOccupySpawnOrNpcInteractionAnchors()
    {
        for(const auto& object:City::Structures()) {
            QVERIFY(!object.bounds.contains(QPointF(50,50)));
            for(const auto& npc:EdinburghCityLayout::ExistingNpcAnchors)
                QVERIFY2(!object.bounds.contains(QPointF(npc.position.x,npc.position.y)),object.label?object.label:"wall/tower");
            if(object.kind==City::StructureKind::Wall||object.kind==City::StructureKind::Tower) {
                QCOMPARE(EdinburghCityLayout::TileAt(int(std::floor(object.foot.x())),int(std::floor(object.foot.y()))),TileType::Wall);
            }
        }
    }
    void cullingInvalidProjectionAndPainterStateAreSafe()
    {
        auto options=Options();options.visibleWorld={400,400,10,10};
        QImage image(CanvasWidth,CanvasHeight,QImage::Format_ARGB32_Premultiplied);image.fill(Background);const auto empty=image.copy();
        QPainter painter(&image);painter.setPen(Qt::magenta);painter.setBrush(Qt::yellow);painter.setOpacity(0.8);
        City::DrawGround(painter,options,Projection{});City::DrawStructures(painter,options,Projection{});
        QCOMPARE(painter.pen().color(),QColor(Qt::magenta));QCOMPARE(painter.brush().color(),QColor(Qt::yellow));QCOMPARE(painter.opacity(),qreal(0.8));
        options=Options();const auto bad=[](QPointF){return QPointF((std::numeric_limits<qreal>::quiet_NaN)(),0);};
        City::DrawGround(painter,options,bad);City::DrawStructures(painter,options,bad);
        City::DrawStructure(painter,City::Structures().size(),options,Projection{});painter.end();QCOMPARE(image,empty);
        options=Options();options.visibleWorld.setWidth((std::numeric_limits<qreal>::infinity)());QVERIFY(!City::Supported(options));
        options=Options();options.pixelsPerTile=(std::numeric_limits<qreal>::quiet_NaN)();QVERIFY(!City::Supported(options));
    }
    void produceOriginalCityRenderArtifacts()
    {
        const auto folder=qEnvironmentVariable("MMO_QT_EDINBURGH_ARTIFACT_DIR");if(folder.isEmpty())return;
        QVERIFY(QDir().mkpath(folder));QJsonArray rows;
        struct View {const char* name;qreal yaw,scale;QPointF center;QRectF visible;};
        const std::array<View,5> views{{
            {"edinburgh-city",0,12,{50,50},{10,12,80,78}},
            {"edinburgh-city-rotated",0.55,12,{50,50},{10,12,80,78}},
            {"edinburgh-city-opposite",-1.2,12,{50,50},{10,12,80,78}},
            {"edinburgh-moat-bridge-detail",0.3,30,{26,50},{3,22,48,55}},
            {"edinburgh-market-detail",-0.2,29,{55,42},{28,20,54,46}}
        }};
        for(const auto& item:views) {
            auto options=Options();options.seconds=1.25;options.pixelsPerTile=item.scale;options.visibleWorld=item.visible;
            Projection projection;projection.yaw=item.yaw;projection.center=item.center;
            auto image=Render(options,projection);QPainter painter(&image);
            painter.setPen(QColor("#f0dfb2"));QFont title=painter.font();title.setPixelSize(32);painter.setFont(title);
            painter.drawText(QRectF(36,22,1200,48),QString::fromUtf8(EdinburghCityLayout::DisplayName));
            title.setPixelSize(15);painter.setFont(title);painter.setPen(QColor("#adc2bd"));
            painter.drawText(QRectF(38,70,1200,30),QStringLiteral("Original castle-city terrain preview | moat, four bridges, masonry, markets | no monsters"));painter.end();
            const auto name=QString::fromLatin1(item.name)+QStringLiteral(".png");QVERIFY(image.save(QDir(folder).filePath(name)));
            rows.append(QJsonObject{{"file",name},{"yawRadians",item.yaw},{"pixelsPerTile",item.scale},{"width",image.width()},{"height",image.height()},{"layoutVersion",int(EdinburghCityLayout::LayoutVersion)}});
        }
        QFile manifest(QDir(folder).filePath(QStringLiteral("edinburgh-render-manifest.json")));QVERIFY(manifest.open(QIODevice::WriteOnly));
        const auto bytes=QJsonDocument(QJsonObject{{"images",rows},{"actualQtPainting",true},{"liveServerAcceptance",false},{"fakeNpcActors",false}}).toJson();QCOMPARE(manifest.write(bytes),qint64(bytes.size()));
    }
};
QTEST_MAIN(EdinburghCityTests)
#include "qt_edinburgh_city_tests.moc"
