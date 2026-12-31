#include "AppFonts.h"
#include "MonsterLabelFrame.h"
#include "WorldView.h"
#include "GroundClipFixture.h"
#include <QCoreApplication>
#include <QHash>
#include <QStringList>
#include <QtTest>
#include <array>
#include <cstring>

using namespace mmo::qtclient;
namespace {
const std::array<const char*,8> Keys{{"Slime","Goblin","Skeleton","Orc","Demon","Dragon","Boss","Monster"}};

// Exact former implementation retained as a test oracle, including its eager
// fallback argument. It is not linked into the product paint path.
QString LegacyName(uint8_t type)
{
    const QStringList names{uiText("Slime"),uiText("Goblin"),uiText("Skeleton"),
        uiText("Orc"),uiText("Demon"),uiText("Dragon"),uiText("Boss")};
    return names.value(type,uiText("Monster"));
}
class TranslatorScope {
public:
    explicit TranslatorScope(QTranslator& translator) : translator_(&translator),installed_(QCoreApplication::installTranslator(&translator)) {}
    ~TranslatorScope() { if (installed_) QCoreApplication::removeTranslator(translator_); }
    bool Installed() const { return installed_; }
    TranslatorScope(const TranslatorScope&) = delete;
    TranslatorScope& operator=(const TranslatorScope&) = delete;
private:
    QTranslator* translator_;
    bool installed_;
};
class CountingTranslator : public QTranslator {
public:
    explicit CountingTranslator(QString prefix,bool emptySlime = false) : prefix_(prefix),emptySlime_(emptySlime) {}
    bool isEmpty() const override { return false; }
    QString translate(const char* context,const char* source,const char*,int) const override
    {
        if (!context || !source || std::strcmp(context,"MMOGameUI")) return {};
        for (const auto key : Keys) if (!std::strcmp(source,key)) {
            ++counts_[QByteArray(source)];
            if (emptySlime_ && !std::strcmp(source,"Slime")) return QStringLiteral("");
            return prefix_+QString::fromLatin1(source);
        }
        return {};
    }
    void Reset() { counts_.clear(); }
    int Hits(const char* source) const { return counts_.value(QByteArray(source)); }
private:
    QString prefix_;
    bool emptySlime_;
    mutable QHash<QByteArray,int> counts_;
};
class ObservedWorldView : public WorldView {
public:
    explicit ObservedWorldView(GameSession& session) : WorldView(session) {}
    unsigned paints = 0;
protected:
    void paintEvent(QPaintEvent* event) override { ++paints; WorldView::paintEvent(event); }
};
void VisibleRepeatedTypes(GameSession& session)
{
    groundtest::StaticGround(session);
    const std::array<uint8_t,8> types{{0,1,2,3,4,5,6,255}};
    unsigned index = 0;
    for (const auto type : types) for (unsigned repeat = 0; repeat < 2; ++repeat,++index) {
        Monster monster; monster.id = 100+index; monster.type = type;
        monster.position = {49+double(index%4)*0.6,49+double(index/4)*0.6};
        monster.hp = 60; monster.maxHp = 80; session.monsters.insert(monster.id,monster);
    }
}
}
class MonsterLabelTests : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { configureOffscreenFonts(); }
    void all256TypesMatchOriginalWithoutTranslator()
    {
        MonsterLabelFrame frame;
        for (unsigned type = 0; type < 256; ++type) QCOMPARE(frame.Name(uint8_t(type)),LegacyName(uint8_t(type)));
    }
    void all256TypesMatchOriginalEmbeddedCatalog()
    {
        UiTranslator translator; QVERIFY(!translator.isEmpty()); TranslatorScope installed(translator); QVERIFY(installed.Installed());
        MonsterLabelFrame frame;
        for (unsigned type = 0; type < 256; ++type) QCOMPARE(frame.Name(uint8_t(type)),LegacyName(uint8_t(type)));
    }
    void all256TypesMatchOriginalReplacementTranslator()
    {
        CountingTranslator translator(QStringLiteral("Custom/")); TranslatorScope installed(translator); QVERIFY(installed.Installed());
        MonsterLabelFrame frame;
        for (unsigned type = 0; type < 256; ++type) QCOMPARE(frame.Name(uint8_t(type)),LegacyName(uint8_t(type)));
    }
    void onlyRequestedKeysAreLazyAndUnknownTypesShareFallback()
    {
        CountingTranslator translator(QStringLiteral("Lazy/")); TranslatorScope installed(translator); QVERIFY(installed.Installed());
        LegacyName(0); for (const auto key : Keys) QCOMPARE(translator.Hits(key),1); // confirms the old eight-query path
        translator.Reset(); MonsterLabelFrame frame;
        QCOMPARE(frame.Name(0),QStringLiteral("Lazy/Slime")); QCOMPARE(frame.Name(0),QStringLiteral("Lazy/Slime"));
        QCOMPARE(translator.Hits("Slime"),1);
        for (unsigned type = 7; type < 256; ++type) QCOMPARE(frame.Name(uint8_t(type)),QStringLiteral("Lazy/Monster"));
        QCOMPARE(translator.Hits("Monster"),1);
        for (unsigned type = 1; type < 7; ++type) QCOMPARE(translator.Hits(Keys[type]),0);
    }
    void emptyTranslatorResultIsCachedAccordingToUiTextSemantics()
    {
        CountingTranslator translator(QStringLiteral("Empty/"),true); TranslatorScope installed(translator); QVERIFY(installed.Installed());
        const auto expected = uiText("Slime"); translator.Reset(); MonsterLabelFrame frame;
        QCOMPARE(frame.Name(0),expected); QCOMPARE(frame.Name(0),expected); QCOMPARE(translator.Hits("Slime"),1);
    }
    void replacementIsObservedByTheNextFrame()
    {
        CountingTranslator first(QStringLiteral("First/")); TranslatorScope installed(first); QVERIFY(installed.Installed());
        MonsterLabelFrame oldFrame; QCOMPARE(oldFrame.Name(0),QStringLiteral("First/Slime"));
        {
            CountingTranslator second(QStringLiteral("Second/")); TranslatorScope replaced(second); QVERIFY(replaced.Installed());
            MonsterLabelFrame nextFrame; QCOMPARE(nextFrame.Name(0),QStringLiteral("Second/Slime"));
            QCOMPARE(oldFrame.Name(0),QStringLiteral("First/Slime"));
            QCOMPARE(second.Hits("Slime"),1);
        }
        MonsterLabelFrame restored; QCOMPARE(restored.Name(0),QStringLiteral("First/Slime"));
    }
    void realWorldViewQueriesEachVisibleKeyOncePerActualPaint()
    {
        CountingTranslator first(QStringLiteral("Paint-A/")); TranslatorScope installed(first); QVERIFY(installed.Installed());
        GameSession session; VisibleRepeatedTypes(session); ObservedWorldView view(session);
        QVERIFY(groundtest::Configure(view,{900,650},{})); QApplication::processEvents();
        first.Reset(); view.paints = 0;
        const auto image = groundtest::Image(view); QVERIFY(!image.isNull()); QVERIFY(view.paints > 0);
        for (const auto key : Keys) QCOMPARE(first.Hits(key),int(view.paints));
        CountingTranslator second(QStringLiteral("Paint-B/")); TranslatorScope replaced(second); QVERIFY(replaced.Installed());
        QApplication::processEvents(); second.Reset(); view.paints = 0;
        const auto next = groundtest::Image(view); QVERIFY(!next.isNull()); QVERIFY(view.paints > 0);
        for (const auto key : Keys) QCOMPARE(second.Hits(key),int(view.paints));
    }
    void realWorldViewDoesNotQueryOffscreenOrAbsentTypes()
    {
        CountingTranslator translator(QStringLiteral("Cull/")); TranslatorScope installed(translator); QVERIFY(installed.Installed());
        GameSession session; groundtest::StaticGround(session);
        for (unsigned i = 0; i < 4; ++i) {
            Monster monster; monster.id = i+1; monster.type = i < 3 ? 0 : 255;
            monster.position = {50+double(i)*0.25,50}; monster.hp = monster.maxHp = 100;
            session.monsters.insert(monster.id,monster);
        }
        Monster offscreen; offscreen.id = 99; offscreen.type = 6; offscreen.position = {90,90}; offscreen.hp = offscreen.maxHp = 100;
        session.monsters.insert(offscreen.id,offscreen);
        ObservedWorldView view(session); QVERIFY(groundtest::Configure(view,{900,650},{})); QApplication::processEvents();
        translator.Reset(); view.paints = 0; const auto image = groundtest::Image(view); QVERIFY(!image.isNull()); QVERIFY(view.paints > 0);
        QCOMPARE(translator.Hits("Slime"),int(view.paints)); QCOMPARE(translator.Hits("Monster"),int(view.paints));
        for (unsigned type = 1; type < 7; ++type) QCOMPARE(translator.Hits(Keys[type]),0);
    }
};
QTEST_MAIN(MonsterLabelTests)
#include "qt_monster_label_tests.moc"
