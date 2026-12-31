#include "AppFonts.h"
#include "WorldView.h"
#include "RenderProfileStats.h"

#include <QApplication>
#include <QCommandLineParser>
#include <QElapsedTimer>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLineF>
#include <QMouseEvent>
#include <QFile>
#include <QSysInfo>
#include <QTextStream>
#include <QWheelEvent>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cmath>

using namespace mmo::qtclient;
namespace {
struct Cohort { const char* name; unsigned players,monsters,items; };
struct Camera { const char* name; double yaw,tilt; int zoom; };
constexpr std::array<Cohort,3> Cohorts{{{"baseline",0,1,0},{"mixed-64",31,32,16},{"mixed-256",127,128,64}}};
constexpr std::array<Camera,3> Cameras{{{"front",0,0.65,32},{"rotated",0.7,0.55,24},{"close",1.4,0.8,48}}};
constexpr int Width = 900,Height = 650;
QString exact(uint64_t value) { return QString::number(qulonglong(value)); }
QString compilerIdentity()
{
#if defined(__clang__)
    return QStringLiteral("Clang ")+QString::fromLatin1(__clang_version__);
#elif defined(_MSC_VER)
    return QStringLiteral("MSVC %1").arg(_MSC_VER);
#elif defined(__GNUC__)
    return QStringLiteral("GCC ")+QString::fromLatin1(__VERSION__);
#else
    return QStringLiteral("unknown compiler");
#endif
}
QJsonObject stats(const mmo::client::RenderTimingSummary& value)
{
    return {{"count",int(value.count)},{"total_ns",exact(value.totalNs)},{"min_ns",exact(value.minNs)},
        {"p50_ns",exact(value.p50Ns)},{"p95_ns",exact(value.p95Ns)},{"p99_ns",exact(value.p99Ns)},
        {"max_ns",exact(value.maxNs)}};
}
QPointF grid(unsigned index,unsigned lane)
{
    return {41.25+double(index%16)*1.125+double(lane)*0.12,
            43.25+double(index/16)*1.25+double(lane)*0.18};
}
void populate(GameSession& session,const Cohort& cohort)
{
    session.inGame = true; session.sessionId = 17; session.local.id = 17;
    session.local.hp = session.local.maxHp = 100; session.local.position = {50,50};
    session.local.name = QStringLiteral("Original Knight");
    for (unsigned i = 0; i < cohort.players; ++i) {
        Player player; player.id = 1000+i; player.name = QStringLiteral("Player %1").arg(i);
        player.position = grid(i,0); player.motionState = uint8_t(i%2); player.direction = uint8_t(i%4);
        player.hp = 75; player.maxHp = 100; session.players.insert(player.id,player);
    }
    for (unsigned i = 0; i < cohort.monsters; ++i) {
        Monster monster; monster.id = 10000+i; monster.type = uint8_t(i%3);
        monster.position = grid(i,1); monster.motionState = uint8_t(i%2); monster.hp = 60; monster.maxHp = 80;
        if (cohort.players == 0) { monster.type = 1; monster.position = {54,52}; }
        session.monsters.insert(monster.id,monster);
    }
    for (unsigned i = 0; i < cohort.items; ++i) {
        GroundItem item; item.id = 20000+i; item.itemId = 1; item.position = grid(i,2);
        session.items.insert(item.id,item);
    }
}
bool configureCamera(WorldView& view,const Camera& camera)
{
    const QPointF from(160,160),to = from+QPointF(camera.yaw/0.008,(camera.tilt-0.65)/0.003);
    QMouseEvent press(QEvent::MouseButtonPress,from,QPointF(view.mapToGlobal(from.toPoint())),Qt::RightButton,Qt::RightButton,Qt::NoModifier);
    QApplication::sendEvent(&view,&press);
    QMouseEvent move(QEvent::MouseMove,to,QPointF(view.mapToGlobal(to.toPoint())),Qt::NoButton,Qt::RightButton,Qt::NoModifier);
    QApplication::sendEvent(&view,&move);
    QMouseEvent release(QEvent::MouseButtonRelease,to,QPointF(view.mapToGlobal(to.toPoint())),Qt::RightButton,Qt::NoButton,Qt::NoModifier);
    QApplication::sendEvent(&view,&release);
    for (int zoom = 32; zoom != camera.zoom; zoom += camera.zoom > 32 ? 2 : -2) {
        const QPointF center(view.rect().center());
        QWheelEvent wheel(center,QPointF(view.mapToGlobal(center.toPoint())),QPoint(),QPoint(0,camera.zoom > 32 ? 120 : -120),Qt::NoButton,Qt::NoModifier,Qt::NoScrollPhase,false);
        QApplication::sendEvent(&view,&wheel);
    }
    const QPointF origin = view.projectWorld({50,50}),unit = view.projectWorld({51,50});
    const double expected = camera.zoom*std::hypot(std::cos(camera.yaw),std::sin(camera.yaw)*camera.tilt);
    return std::abs(view.cameraYaw()-camera.yaw) < 1e-8 && std::abs(view.cameraTilt()-camera.tilt) < 1e-8 &&
        std::abs(QLineF(origin,unit).length()-expected) < 1e-6;
}
QJsonObject signature(const QImage& image)
{
    uint64_t fold = UINT64_C(14695981039346656037);
    unsigned covered = 0,opaque = 0;
    for (int y = 0; y < image.height(); ++y) {
        const auto* line = reinterpret_cast<const QRgb*>(image.constScanLine(y));
        for (int x = 0; x < image.width(); ++x) {
            const QRgb pixel = line[x];
            covered += qAlpha(pixel) != 0; opaque += qAlpha(pixel) == 255;
            fold = (fold^uint64_t(pixel))*UINT64_C(1099511628211);
        }
    }
    return {{"painted_surface_pixels",int(covered)},{"opaque_surface_pixels",int(opaque)},
        {"pixel_fold64",QString::number(qulonglong(fold),16).rightJustified(16,QLatin1Char('0'))}};
}
QJsonObject measure(const Cohort& cohort,const Camera& camera,unsigned warmup,unsigned requested,const QElapsedTimer& runClock,int budgetMs)
{
    GameSession session; populate(session,cohort);
    WorldView view(session); view.setAttribute(Qt::WA_DontShowOnScreen,true); view.setFixedSize(Width,Height); view.show();
    QApplication::processEvents(); // startup only; no event processing in render loops
    const bool cameraReady = configureCamera(view,camera);
    QImage image(Width,Height,QImage::Format_ARGB32_Premultiplied); image.setDevicePixelRatio(1);
    QElapsedTimer scenario; scenario.start();
    unsigned warmed = 0,coveredFrames = 0,rendered = 0,timedAttempts = 0;
    bool complete = cameraReady; QString reason = cameraReady ? QString() : QStringLiteral("camera_setup_mismatch");
    QElapsedTimer warmupClock; warmupClock.start();
    for (; complete && warmed < warmup; ++warmed) {
        if (runClock.elapsed() > budgetMs) { complete = false; reason = QStringLiteral("run_budget_exceeded"); break; }
        image.fill(Qt::transparent); view.render(&image); ++rendered;
    }
    const qint64 warmupNs = warmupClock.nsecsElapsed();
    mmo::client::RenderProfileSamples samples;
    QJsonArray raw,signatures;
    for (unsigned i = 0; complete && i < requested; ++i) {
        if (runClock.elapsed() > budgetMs) { complete = false; reason = QStringLiteral("run_budget_exceeded"); break; }
        image.fill(Qt::transparent);
        QElapsedTimer paint; paint.start(); view.render(&image); const qint64 duration = paint.nsecsElapsed();
        ++rendered; ++timedAttempts;
        if (duration < 0 || !samples.Add(uint64_t(duration))) { complete = false; reason = QStringLiteral("timing_accounting_refused"); break; }
        raw.append(exact(uint64_t(duration)));
        auto frame = signature(image); frame.insert(QStringLiteral("sample"),int(i+1)); signatures.append(frame);
        if (frame.value(QStringLiteral("painted_surface_pixels")).toInt() == Width*Height) ++coveredFrames;
        else { complete = false; reason = QStringLiteral("incomplete_painted_surface"); }
    }
    if (runClock.elapsed() > budgetMs) { complete = false; reason = QStringLiteral("run_budget_exceeded"); }
    const auto countFoot = [&](QPointF point) { return QRectF(view.rect()).contains(view.projectWorld(point)) ? 1u : 0u; };
    unsigned remoteFeet = 0,monsterFeet = 0,itemFeet = 0;
    for (const auto& player : session.players) remoteFeet += countFoot(player.position);
    for (const auto& monster : session.monsters) monsterFeet += countFoot(monster.position);
    for (const auto& item : session.items) itemFeet += countFoot(item.position);
    const QJsonObject footEstimates{{"local_players",int(countFoot(session.local.position))},
        {"remote_players",int(remoteFeet)},{"monsters",int(monsterFeet)},{"items",int(itemFeet)},
        {"policy",QStringLiteral("projected world feet inside viewport; estimate only, not body cull/draw/occlusion counts")}};
    QJsonObject result{{"cohort",QString::fromLatin1(cohort.name)},{"camera",QString::fromLatin1(camera.name)},
        {"status",complete ? QStringLiteral("complete") : QStringLiteral("partial")},{"reason",reason},
        {"local_players",1},{"remote_players",int(cohort.players)},{"monsters",int(cohort.monsters)},{"items",int(cohort.items)},
        {"in_view_foot_estimates",footEstimates},{"warmup_requested",int(warmup)},{"warmup_completed",int(warmed)},
        {"warmup_total_ns",exact(uint64_t(std::max<qint64>(0,warmupNs)))},{"samples_requested",int(requested)},
        {"explicit_render_calls",int(rendered)},{"timed_render_attempts",int(timedAttempts)},{"fully_painted_sample_frames",int(coveredFrames)},
        {"summary",stats(samples.Summary())},{"raw_ns",raw},{"frame_signatures",signatures},
        {"actual_yaw",view.cameraYaw()},{"actual_tilt",view.cameraTilt()},{"requested_zoom",camera.zoom},
        {"widget_device_pixel_ratio",view.devicePixelRatioF()},{"scenario_wall_ms",double(scenario.elapsed())}};
    return result;
}
}
int main(int argc,char** argv)
{
    QApplication application(argc,argv); configureOffscreenFonts();
    QCoreApplication::setApplicationName(QStringLiteral("MMOGame render profile"));
    QCommandLineParser parser; parser.setApplicationDescription(QStringLiteral("Bounded offscreen QWidget raster-render measurements; no display FPS/GPU claim.")); parser.addHelpOption();
    parser.addOption({QStringLiteral("samples"),QStringLiteral("Timed explicit frames per scenario (1..512)."),QStringLiteral("count"),QStringLiteral("120")});
    parser.addOption({QStringLiteral("warmup"),QStringLiteral("Untimed render frames per scenario (0..120)."),QStringLiteral("count"),QStringLiteral("20")});
    parser.addOption({QStringLiteral("cohort"),QStringLiteral("baseline, mixed-64, mixed-256 or all."),QStringLiteral("name"),QStringLiteral("all")});
    parser.addOption({QStringLiteral("camera"),QStringLiteral("front, rotated, close or all."),QStringLiteral("name"),QStringLiteral("all")});
    parser.addOption({QStringLiteral("budget-ms"),QStringLiteral("Whole-run wall limit, checked between frames (1000..120000)."),QStringLiteral("ms"),QStringLiteral("60000")});
    parser.addOption({QStringLiteral("run-label"),QStringLiteral("Explicit load/run annotation, at most256 characters."),QStringLiteral("text"),QStringLiteral("unannotated")});
    parser.addOption({{QStringLiteral("o"),QStringLiteral("output")},QStringLiteral("Fresh exclusive JSON file in an existing owned directory; otherwise stdout."),QStringLiteral("file")});
    parser.process(application);
    bool okSamples = false,okWarmup = false,okBudget = false;
    const int samples = parser.value(QStringLiteral("samples")).toInt(&okSamples),warmup = parser.value(QStringLiteral("warmup")).toInt(&okWarmup),budget = parser.value(QStringLiteral("budget-ms")).toInt(&okBudget);
    const auto cohort = parser.value(QStringLiteral("cohort")),camera = parser.value(QStringLiteral("camera"));
    const auto knownCohort = std::any_of(Cohorts.begin(),Cohorts.end(),[&](const auto& value) { return cohort == QString::fromLatin1(value.name); });
    const auto knownCamera = std::any_of(Cameras.begin(),Cameras.end(),[&](const auto& value) { return camera == QString::fromLatin1(value.name); });
    if (!okSamples || samples < 1 || samples > int(mmo::client::RenderProfileSamples::Capacity) || !okWarmup || warmup < 0 || warmup > 120 ||
        !okBudget || budget < 1000 || budget > 120000 || (!knownCohort && cohort != QStringLiteral("all")) || (!knownCamera && camera != QStringLiteral("all")) ||
        parser.value(QStringLiteral("run-label")).size() > 256 || QGuiApplication::platformName() != QStringLiteral("offscreen")) {
        QTextStream(stderr) << "Invalid bounds, fixture/camera, run label, or platform (requires -platform offscreen).\n"; return 2;
    }
    const auto output = parser.value(QStringLiteral("output"));
    QFile outputFile;
    if (!output.isEmpty()) {
        outputFile.setFileName(output);
        if (!outputFile.open(QIODevice::WriteOnly|QIODevice::NewOnly)) {
            QTextStream(stderr) << "Output must be a fresh exclusive file in an existing directory.\n"; return 2;
        }
    }
    QJsonArray results; bool complete = true;
    QElapsedTimer runClock; runClock.start();
    const int requestedScenarios = (cohort == QStringLiteral("all") ? int(Cohorts.size()) : 1)*
                                  (camera == QStringLiteral("all") ? int(Cameras.size()) : 1);
    for (const auto& fixture : Cohorts) {
        if (!complete) break;
        for (const auto& angle : Cameras) {
            if ((cohort != QStringLiteral("all") && cohort != QString::fromLatin1(fixture.name)) ||
                (camera != QStringLiteral("all") && camera != QString::fromLatin1(angle.name))) continue;
            const auto result = measure(fixture,angle,unsigned(warmup),unsigned(samples),runClock,budget);
            complete = result.value(QStringLiteral("status")).toString() == QStringLiteral("complete"); results.append(result);
            if (!complete) break; // Retain partial work; do not spend time on unmeasured cohorts.
        }
    }
    if (runClock.elapsed() > budget) complete = false;
    QJsonObject report{{"format",QStringLiteral("mmogame-qwidget-render-profile-v1")},{"status",complete ? QStringLiteral("complete") : QStringLiteral("partial")},
        {"run_label",parser.value(QStringLiteral("run-label"))},{"qt_compiled",QString::fromLatin1(QT_VERSION_STR)},
        {"qt_runtime",QString::fromLatin1(qVersion())},{"compiler",compilerIdentity()},{"font",application.font().toString()},{"platform",QGuiApplication::platformName()},
        {"os",QSysInfo::prettyProductName()},{"architecture",QSysInfo::currentCpuArchitecture()},
        {"requested_scenarios",requestedScenarios},{"recorded_scenarios",int(results.size())},{"budget_ms",budget},{"run_wall_ms",double(runClock.elapsed())},
        {"viewport_width",Width},{"viewport_height",Height},{"image_format",QStringLiteral("ARGB32_Premultiplied")},
        {"image_device_pixel_ratio",1},{"clock_monotonic",QElapsedTimer::isMonotonic()},
        {"percentiles",QStringLiteral("nearest rank ceil(percent*N/100), from accepted timed samples only")},
        {"timed_scope",QStringLiteral("QWidget::render(QImage) wall duration; excludes fill/checksum/fixture/warmup/event processing")},
        {"event_policy",QStringLiteral("startup events once per scenario; direct rendering without event-loop processing in loops")},
        {"budget_policy",QStringLiteral("one shared run wall cap, including scenario setup; checked between frames and at end; cannot interrupt an in-flight render")},
        {"painted_surface_policy",QStringLiteral("background fill normally covers100%; alpha coverage is not evidence of actor drawing")},
        {"fixture_version",1},{"scene_map",QStringLiteral("100x100 original procedural tiles, local foot50,50; other poses from fixed grid")},
        {"animation_clock",QStringLiteral("live elapsed time; pixel signatures are observations, not cross-run golden hashes")},
        {"signature_algorithm",QStringLiteral("64-bit numeric-ARGB pixel XOR/multiply fold, not cryptographic")},
        {"display_gpu_or_fps_measurement",false},{"scenarios",results}};
    const QByteArray bytes = QJsonDocument(report).toJson(QJsonDocument::Indented);
    if (output.isEmpty()) QTextStream(stdout) << QString::fromUtf8(bytes);
    else {
        if (outputFile.write(bytes) != bytes.size() || !outputFile.flush()) {
            QTextStream(stderr) << "Cannot write profile JSON; partial output is retained.\n"; return 2;
        }
        outputFile.close();
    }
    return complete ? 0 : 3;
}
