#include "AppFonts.h"
#include "WorldView.h"
#include "GroundClipFixture.h"
#include "ground_clip_reference/ReferenceWorldView.h"
#include "GroundClip.h"
#include "RenderProfileStats.h"
#include <QCommandLineParser>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSysInfo>
#include <QTextStream>
#include <array>
#include <cstdio>

using namespace mmo::qtclient;
namespace {
QString exact(uint64_t value) { return QString::number(qulonglong(value)); }
QJsonObject Summary(const mmo::client::RenderProfileSamples& samples,const QJsonArray& raw)
{
    const auto value = samples.Summary();
    return {{"count",int(value.count)},{"total_ns",exact(value.totalNs)},{"min_ns",exact(value.minNs)},
        {"p50_ns",exact(value.p50Ns)},{"p95_ns",exact(value.p95Ns)},{"p99_ns",exact(value.p99Ns)},
        {"max_ns",exact(value.maxNs)},{"raw_ns",raw}};
}
qint64 Paint(QWidget& view,QImage& image)
{
    image.fill(Qt::transparent);
    QElapsedTimer timer; timer.start(); view.render(&image); return timer.nsecsElapsed();
}
QJsonObject Measure(const char* name,const groundtest::Camera& camera,unsigned warmup,unsigned requested,
                    const QElapsedTimer& runClock,int budgetMs)
{
    GameSession session; groundtest::StaticGround(session);
    ReferenceWorldView reference(session); WorldView optimized(session);
    const QSize size(900,650);
    bool complete = groundtest::Configure(reference,size,camera) && groundtest::Configure(optimized,size,camera);
    QString reason = complete ? QString() : QStringLiteral("camera_setup_mismatch");
    QApplication::processEvents(); // startup only; no event processing in warmup/sample loops
    QImage before(size,QImage::Format_ARGB32_Premultiplied),after(size,QImage::Format_ARGB32_Premultiplied);
    before.setDevicePixelRatio(1); after.setDevicePixelRatio(1);
    if (complete && (before.isNull() || after.isNull() || before.size() != size || after.size() != size ||
        before.format() != QImage::Format_ARGB32_Premultiplied || after.format() != QImage::Format_ARGB32_Premultiplied)) {
        complete = false; reason = QStringLiteral("image_allocation_failed");
    }
    unsigned warmed = 0,referenceCalls = 0,optimizedCalls = 0,referenceAttempts = 0,optimizedAttempts = 0,equalPairs = 0;
    mmo::client::RenderProfileSamples referenceTimes,optimizedTimes;
    QJsonArray referenceRaw,optimizedRaw,pairs;
    const auto pair = [&](unsigned index,bool timed) {
        std::array<qint64,2> duration{{-1,-1}};
        std::array<bool,2> accepted{{false,false}};
        const unsigned first = index%2; // 0=reference first,1=optimized first
        for (unsigned step = 0; complete && step < 2; ++step) {
            if (runClock.elapsed() > budgetMs) { complete = false; reason = QStringLiteral("measurement_budget_exceeded"); break; }
            const unsigned variant = (first+step)%2;
            if (!variant) { duration[0] = Paint(reference,before); ++referenceCalls; if (timed) ++referenceAttempts; }
            else { duration[1] = Paint(optimized,after); ++optimizedCalls; if (timed) ++optimizedAttempts; }
            if (duration[variant] < 0) { complete = false; reason = QStringLiteral("negative_clock_reading"); break; }
            if (timed) {
                auto& samples = variant ? optimizedTimes : referenceTimes;
                auto& raw = variant ? optimizedRaw : referenceRaw;
                accepted[variant] = samples.Add(uint64_t(duration[variant]));
                if (accepted[variant]) raw.append(exact(uint64_t(duration[variant])));
                else { complete = false; reason = QStringLiteral("sample_accounting_refused"); }
            }
        }
        if (!timed) return;
        const bool both = duration[0] >= 0 && duration[1] >= 0;
        const unsigned different = both ? groundtest::Differences(before,after) : unsigned(-1);
        if (both && different == 0) ++equalPairs;
        else if (both) { complete = false; reason = different == unsigned(-1) ? QStringLiteral("invalid_or_unpainted_image") : QStringLiteral("pixel_difference"); }
        pairs.append(QJsonObject{{"pair",int(index+1)},{"first",first ? QStringLiteral("optimized") : QStringLiteral("reference")},
            {"reference_ns",duration[0] >= 0 ? QJsonValue(exact(uint64_t(duration[0]))) : QJsonValue(QJsonValue::Null)},
            {"optimized_ns",duration[1] >= 0 ? QJsonValue(exact(uint64_t(duration[1]))) : QJsonValue(QJsonValue::Null)},
            {"reference_accepted",accepted[0]},{"optimized_accepted",accepted[1]},
            {"different_pixels",both && different != unsigned(-1) ? QJsonValue(int(different)) : QJsonValue(QJsonValue::Null)}});
    };
    for (; complete && warmed < warmup;) {
        pair(warmed,false);
        if (complete) ++warmed; // only a completed two-variant warmup is counted
    }
    for (unsigned i = 0; complete && i < requested; ++i) pair(i,true);
    if (runClock.elapsed() > budgetMs) { complete = false; reason = QStringLiteral("measurement_budget_exceeded"); }
    return {{"camera",QString::fromLatin1(name)},{"status",complete ? QStringLiteral("complete") : QStringLiteral("partial")},
        {"reason",reason},{"yaw",camera.yaw},{"tilt",camera.tilt},{"zoom",camera.zoom},
        {"warmup_pairs_requested",int(warmup)},{"warmup_pairs_completed",int(warmed)},
        {"pairs_requested",int(requested)},{"pair_records",int(pairs.size())},{"equal_pairs",int(equalPairs)},
        {"reference_render_calls",int(referenceCalls)},{"optimized_render_calls",int(optimizedCalls)},
        {"reference_timed_attempts",int(referenceAttempts)},{"optimized_timed_attempts",int(optimizedAttempts)},
        {"reference",Summary(referenceTimes,referenceRaw)},{"optimized",Summary(optimizedTimes,optimizedRaw)},{"pairs",pairs}};
}
}
int main(int argc,char** argv)
{
    QApplication application(argc,argv); configureOffscreenFonts();
    QCoreApplication::setApplicationName(QStringLiteral("MMOGame ground clip paired comparison"));
    QCommandLineParser parser; parser.addHelpOption();
    parser.setApplicationDescription(QStringLiteral("Static ground-only interleaved QWidget raster A/B; no actor/FPS/GPU measurement."));
    parser.addOption({QStringLiteral("samples"),QStringLiteral("Even timed pairs per camera (2..120)."),QStringLiteral("pairs"),QStringLiteral("30")});
    parser.addOption({QStringLiteral("warmup"),QStringLiteral("Even untimed pairs per camera (0..20)."),QStringLiteral("pairs"),QStringLiteral("4")});
    parser.addOption({QStringLiteral("budget-ms"),QStringLiteral("Shared measurement-phase wall cap across cameras (1000..120000)."),QStringLiteral("ms"),QStringLiteral("120000")});
    parser.addOption({QStringLiteral("run-label"),QStringLiteral("Explicit concurrency/run annotation (at most256 characters)."),QStringLiteral("text"),QStringLiteral("unannotated")});
    parser.addOption({{QStringLiteral("o"),QStringLiteral("output")},QStringLiteral("Required fresh JSON file in an existing owned directory."),QStringLiteral("file")});
    parser.process(application);
    bool okSamples = false,okWarmup = false,okBudget = false;
    const int samples = parser.value(QStringLiteral("samples")).toInt(&okSamples),warmup = parser.value(QStringLiteral("warmup")).toInt(&okWarmup),budget = parser.value(QStringLiteral("budget-ms")).toInt(&okBudget);
    const auto output = parser.value(QStringLiteral("output"));
    if (!okSamples || samples < 2 || samples > 120 || samples%2 || !okWarmup || warmup < 0 || warmup > 20 || warmup%2 ||
        !okBudget || budget < 1000 || budget > 120000 || output.isEmpty() || !parser.positionalArguments().isEmpty() ||
        parser.value(QStringLiteral("run-label")).size() > 256 || QGuiApplication::platformName() != QStringLiteral("offscreen")) {
        QTextStream(stderr) << "Invalid profiling bounds/platform/output. Requires offscreen, even pair counts and a fresh --output.\n"; return 2;
    }
    QFile file(output);
    if (!file.open(QIODevice::WriteOnly|QIODevice::NewOnly)) { QTextStream(stderr) << "Fresh exclusive output required.\n"; return 2; }
    constexpr std::array<groundtest::Camera,3> cameras{{{0,0.65,32},{0.7,0.55,24},{1.4,0.8,48}}};
    constexpr std::array<const char*,3> names{{"front","rotated","close"}};
    QElapsedTimer runClock; runClock.start(); QJsonArray scenarios; bool complete = true;
    for (unsigned i = 0; complete && i < cameras.size(); ++i) {
        const auto result = Measure(names[i],cameras[i],unsigned(warmup),unsigned(samples),runClock,budget);
        complete = result.value(QStringLiteral("status")).toString() == QStringLiteral("complete"); scenarios.append(result);
    }
    if (runClock.elapsed() > budget) complete = false;
    const QJsonObject report{{"format",QStringLiteral("mmogame-ground-clip-ab-v1")},{"status",complete ? QStringLiteral("complete") : QStringLiteral("partial")},
        {"run_label",parser.value(QStringLiteral("run-label"))},{"requested_scenarios",3},{"recorded_scenarios",int(scenarios.size())},
        {"qt_compiled",QString::fromLatin1(QT_VERSION_STR)},{"qt_runtime",QString::fromLatin1(qVersion())},
        {"os",QSysInfo::prettyProductName()},{"architecture",QSysInfo::currentCpuArchitecture()},{"font",application.font().toString()},
        {"platform",QGuiApplication::platformName()},{"viewport_width",900},{"viewport_height",650},{"image_dpr",1},
        {"aa_margin_logical_pixels",mmo::client::GroundClipMarginPixels},{"clock_monotonic",QElapsedTimer::isMonotonic()},
        {"measurement_wall_ms",double(runClock.elapsed())},{"budget_ms",budget},
        {"timed_scope",QStringLiteral("QWidget::render(QImage) wall duration only; fill/pixel comparison excluded")},
        {"budget_scope",QStringLiteral("one measurement phase incl setup/warmup/paint/compare; checks before each render and after scenario; final serialization/output excluded; external timeout required")},
        {"order",QStringLiteral("alternating reference-first/optimized-first pairs, even counts")},
        {"percentiles",QStringLiteral("nearest rank ceil(percent*N/100), accepted durations only; nanoseconds are decimal strings")},
        {"scene",QStringLiteral("static original procedural ground/decor/HUD; no actors/items/floating labels/network")},
        {"reference",QStringLiteral("accepted V3 renderer with mechanical class/include rename only; no instrumentation")},
        {"actor_display_gpu_or_fps_measurement",false},{"scenarios",scenarios}};
    const auto bytes = QJsonDocument(report).toJson(QJsonDocument::Indented);
    if (file.write(bytes) != bytes.size() || !file.flush()) { QTextStream(stderr) << "Output write failed; partial file retained.\n"; return 2; }
    file.close(); return complete ? 0 : 3;
}
