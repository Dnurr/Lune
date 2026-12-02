#include "batchrender.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QtGlobal>
#include <cmath>
#include <cstdio>

#include "appsettings.h"
#include "displaysettings.h"
#include "engine/io/mitsubaexport.h"
#include "engine/io/sceneio.h"
#include "engine/io/simexport.h"
#include "engine/render/gpuselect.h"
#include "engine/render/imagerender.h"
#include "engine/scene/animation.h"
#include "engine/scene/scene.h"
#include "rendersettings.h"

namespace
{
void print(FILE *to, const QString &text)
{
    std::fputs(qPrintable(text + QLatin1Char('\n')), to);
    std::fflush(to);
}

// A scene opened as the editor would: its saved frame, render settings and camera.
struct CommandLineScene
{
    QString path;
    Scene scene;
    QJsonObject state;
    RenderSettings settings;
    OrbitCamera camera;
    int frame = 0;
};

bool loadScene(const QString &file, CommandLineScene &s)
{
    s.path = QFileInfo(file).absoluteFilePath();
    QStringList warnings;
    QString error;
    if (!SceneIO::load(s.scene, s.path, &s.state, &warnings, &error)) {
        print(stderr, error);
        return false;
    }
    for (const QString &w : warnings)
        print(stderr, QStringLiteral("Warning: ") + w);

    // The frame saved with the scene, as the editor opens it.
    s.frame = int(std::lround(
        s.scene.timeline().clamp(s.state["timeline"].toObject()["frame"].toDouble(s.scene.timeline().start))));
    s.scene.setFrame(s.frame);
    Animation::apply(s.scene);
    s.settings = RenderSettings::fromJson(s.state["render"].toObject());

    // From the scene camera; without one, from the viewport camera saved with the scene.
    if (const Entity *cam = s.scene.sceneCamera()) {
        s.camera = OrbitCamera::fromSceneCamera(cam->transform, *cam->camera);
    } else {
        const QJsonObject c = s.state["camera"].toObject();
        const QJsonArray t = c["target"].toArray();
        if (t.size() == 3)
            s.camera.target = QVector3D(float(t[0].toDouble()), float(t[1].toDouble()), float(t[2].toDouble()));
        s.camera.yaw = float(c["yaw"].toDouble(s.camera.yaw));
        s.camera.pitch = qBound(-89.0f, float(c["pitch"].toDouble(s.camera.pitch)), 89.0f);
        s.camera.distance = qBound(0.5f, float(c["distance"].toDouble(s.camera.distance)), 500.0f);
    }
    return true;
}

// Portable float map (.pfm) of a Format_RGBA32FPx4 image: RGB floats, little-endian, rows
// from the bottom.
// "first-last" (e.g. "1-48"): false if it isn't.
bool parseFrames(const QString &text, int &first, int &last)
{
    const QStringList parts = text.split(QLatin1Char('-'));
    bool okFirst = false, okLast = false;
    if (parts.size() == 2) {
        first = parts[0].toInt(&okFirst);
        last = parts[1].toInt(&okLast);
    }
    return okFirst && okLast && first <= last;
}

bool savePfm(const QImage &image, const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly))
        return false;
    const int w = image.width(), h = image.height();
    file.write(QStringLiteral("PF\n%1 %2\n-1.0\n").arg(w).arg(h).toLatin1());
    QByteArray data;
    data.reserve(qsizetype(w) * h * 12);
    for (int y = h - 1; y >= 0; --y) {
        const float *row = reinterpret_cast<const float *>(image.constScanLine(y));
        for (int x = 0; x < w; ++x)
            data.append(reinterpret_cast<const char *>(row + x * 4), 12);
    }
    return file.write(data) == data.size();
}
// Frames `first`..`last` of the timeline (clamped to it) as PNGs into `folder` (empty: a new
// version folder's "frames", as F5), from the scene camera at each frame, in one session. Prints
// each file as it's written (tools/render_farm.py follows them). Returns the exit code.
int renderSequence(CommandLineScene &s, ViewSettings view, const QSize &size, int first, int last, QString folder)
{
    const Timeline timeline = s.scene.timeline();
    first = qMax(first, timeline.start);
    last = qMin(last, timeline.end);
    if (first > last) {
        print(stderr, QStringLiteral("--frames: the timeline goes from %1 to %2.").arg(timeline.start).arg(timeline.end));
        return 2;
    }
    if (folder.isEmpty())
        folder = QDir(RenderSettings::nextVersionFolder(s.settings.outputFolder(s.path))).filePath(QStringLiteral("frames"));
    if (!QDir().mkpath(folder)) {
        print(stderr, QStringLiteral("Can't create the folder ") + QDir::toNativeSeparators(folder));
        return 1;
    }
    const QJsonObject display = s.state["display"].toObject();
    const QJsonObject shading = s.state["shading"].toObject();
    QString error;
    ImageRenderSession session;
    session.preferHardwareRayTracing(view.shading == Shading::Traced);
    if (!session.begin(AppSettings::backend(), nullptr, size, float(display["exposure"].toDouble(0.0)),
                       qMax(0, DisplaySettings::tonemapperIds().indexOf(display["tonemapper"].toString())), &error)) {
        print(stderr, error);
        return 1;
    }
    view.skybox = shading["skybox"].toBool(true);
    view.post = shading["post"].toBool(true);
    view.tracedShadows = shading["tracedShadows"].toBool(true);
    const QString base = QFileInfo(s.path).completeBaseName();
    for (int f = first; f <= last; ++f) {
        s.scene.setFrame(f);
        Animation::apply(s.scene);
        OrbitCamera camera = s.camera; // the scene camera at this frame (it may be animated)
        if (const Entity *cam = s.scene.sceneCamera())
            camera = OrbitCamera::fromSceneCamera(cam->transform, *cam->camera);
        const QImage image = session.render(s.scene, camera, view, float(timeline.seconds(f)), &error);
        if (image.isNull()) {
            print(stderr, error.isEmpty() ? QStringLiteral("Rendering failed.") : error);
            return 1;
        }
        const QString path = QDir(folder).filePath(RenderSettings::fileName(base, f));
        if (!image.save(path)) {
            print(stderr, QStringLiteral("Can't write ") + QDir::toNativeSeparators(path));
            return 1;
        }
        print(stdout, QDir::toNativeSeparators(path));
    }
    for (const QString &w : session.warnings())
        print(stderr, QStringLiteral("Warning: ") + w);
    return 0;
}
} // namespace

int renderFromCommandLine(const QStringList &arguments)
{
    // --samples N: the traced render (Shading::Traced), N samples per pixel.
    QStringList args = arguments;
    int tracedSamples = 0;
    const int samplesAt = args.indexOf(QStringLiteral("--samples"));
    if (samplesAt >= 0) {
        tracedSamples = samplesAt + 1 < args.size() ? args.at(samplesAt + 1).toInt() : 0;
        if (tracedSamples <= 0) {
            print(stderr, QStringLiteral("--samples needs a number of samples per pixel."));
            return 2;
        }
        args.remove(samplesAt, 2);
    }
    // --gpu N: on GPU N of Lune --list-gpus (a render farm: one Lune per GPU, tools/render_farm.py).
    const int gpuAt = args.indexOf(QStringLiteral("--gpu"));
    if (gpuAt >= 0) {
        bool ok = false;
        const int gpu = gpuAt + 1 < args.size() ? args.at(gpuAt + 1).toInt(&ok) : -1;
        QString error;
        if (!ok || !GpuSelect::choose(gpu, &error)) {
            print(stderr, ok ? error : QStringLiteral("--gpu needs a GPU's number (Lune --list-gpus lists them)."));
            return 2;
        }
        args.remove(gpuAt, 2);
    }
    // --sample-offset K: a traced .pfm from sample K on (with --samples N: samples K .. K+N-1), one
    // share of an image whose samples a render farm splits (PathTracer::setSampleOffset).
    int sampleOffset = 0;
    const int offsetAt = args.indexOf(QStringLiteral("--sample-offset"));
    if (offsetAt >= 0) {
        bool ok = false;
        sampleOffset = offsetAt + 1 < args.size() ? args.at(offsetAt + 1).toInt(&ok) : -1;
        if (!ok || sampleOffset < 0) {
            print(stderr, QStringLiteral("--sample-offset needs the index of the first sample (0 or more)."));
            return 2;
        }
        args.remove(offsetAt, 2);
    }
    // --frames first-last: those frames of the timeline, as PNGs into a folder (what F5 writes,
    // in one session: textures, pipelines and the simulations carry over from frame to frame).
    int firstFrame = 0, lastFrame = -1;
    const int framesAt = args.indexOf(QStringLiteral("--frames"));
    if (framesAt >= 0) {
        if (framesAt + 1 >= args.size() || !parseFrames(args.at(framesAt + 1), firstFrame, lastFrame)) {
            print(stderr, QStringLiteral("--frames takes first-last, e.g. 1-48."));
            return 2;
        }
        args.remove(framesAt, 2);
    }
    const bool sequence = framesAt >= 0;
    // --size WxH: the image's size instead of the Render Settings' (comparisons with another
    // renderer at its resolution).
    QSize sizeOverride;
    const int sizeAt = args.indexOf(QStringLiteral("--size"));
    if (sizeAt >= 0) {
        const QStringList wh = sizeAt + 1 < args.size() ? args.at(sizeAt + 1).split(QLatin1Char('x')) : QStringList();
        sizeOverride = wh.size() == 2 ? QSize(wh[0].toInt(), wh[1].toInt()) : QSize();
        if (sizeOverride.width() <= 0 || sizeOverride.height() <= 0) {
            print(stderr, QStringLiteral("--size takes WIDTHxHEIGHT, e.g. 1280x720."));
            return 2;
        }
        args.remove(sizeAt, 2);
    }
    // --exact: the traced render without its noise options (clamp, glossy filter), for comparisons.
    const bool exact = args.removeAll(QStringLiteral("--exact")) > 0;
    // --no-denoise: the traced image as accumulated (--exact implies it).
    const bool noDenoise = args.removeAll(QStringLiteral("--no-denoise")) > 0 || exact;
    // --no-photons: caustics from the paths alone (no photon map), the reference for the photons.
    const bool noPhotons = args.removeAll(QStringLiteral("--no-photons")) > 0;
    // --timings: where the time went (the device, until the first sample, the samples, the denoise).
    const bool printTimings = args.removeAll(QStringLiteral("--timings")) > 0;
    // --software-rays: the traced render with the compute BVH even where the RT cores could trace
    // (comparisons, timings).
    if (args.removeAll(QStringLiteral("--software-rays")) > 0)
        qputenv("LUNE_SOFTWARE_RAYS", "1");
    if (args.isEmpty() || args.size() > 2) {
        print(stderr, QStringLiteral("Usage: Lune --render scene.lune [image.png | image.pfm | folder] [--samples N] "
                                     "[--exact] [--no-denoise] [--no-photons] [--size WxH] [--timings] [--software-rays] "
                                     "[--gpu N] [--frames first-last] [--sample-offset K]"));
        return 2;
    }
    if (sampleOffset > 0
        && (sequence || args.size() != 2 || !args.at(1).endsWith(QLatin1String(".pfm"), Qt::CaseInsensitive))) {
        print(stderr, QStringLiteral("--sample-offset renders one traced .pfm (the farm merges the shares, then denoises)."));
        return 2;
    }
    CommandLineScene s;
    if (!loadScene(args.at(0), s))
        return 1;
    // Without --samples, a scene saved with the Traced shading renders traced, with its Render
    // Settings' samples (as F4 would).
    auto traced = [&](ViewSettings v) {
        int samples = tracedSamples;
        if (samples <= 0 && s.state["shading"].toObject()["mode"].toString() == QLatin1String("traced"))
            samples = s.settings.tracedSamples;
        if (samples > 0) {
            v.shading = Shading::Traced;
            v.tracedSamples = samples;
            s.settings.applyTraced(v);
            if (exact)
                v.tracedClamp = v.tracedFilterGlossy = 0.0f;
            if (noDenoise)
                v.tracedDenoise = false;
            if (noPhotons)
                v.tracedPhotons = 0;
        }
        return v;
    };

    const QJsonObject display = s.state["display"].toObject();
    const QJsonObject shading = s.state["shading"].toObject();
    const QSize size = sizeOverride.isValid() ? sizeOverride : s.settings.imageSize(QSize(1920, 1080));
    const float seconds = float(s.scene.timeline().seconds(s.frame));

    if (sequence)
        return renderSequence(s, traced(imagePasses().front().view), size, firstFrame, lastFrame,
                              args.size() == 2 ? QFileInfo(args.at(1)).absoluteFilePath() : QString());

    QString out;
    if (args.size() == 2) {
        out = QFileInfo(args.at(1)).absoluteFilePath();
    } else {
        const QString folder = s.settings.outputFolder(s.path);
        QDir().mkpath(folder);
        out = QDir(folder).filePath(RenderSettings::fileName(QFileInfo(s.path).completeBaseName(), s.frame));
    }
    QString error;

    // Linear radiance for comparisons: no exposure, tonemapping or effects; with the frame time.
    if (out.endsWith(QLatin1String(".pfm"), Qt::CaseInsensitive)) {
        ViewSettings view = traced(imagePasses().front().view);
        ImageRenderSession session;
        session.preferHardwareRayTracing(view.shading == Shading::Traced);
        if (!session.begin(AppSettings::backend(), nullptr, size, 0.0f, 0, &error, true)) {
            print(stderr, error);
            return 1;
        }
        session.setSampleOffset(sampleOffset);
        view.skybox = shading["skybox"].toBool(true);
        view.post = false;
        view.tracedShadows = shading["tracedShadows"].toBool(true);
        const QImage image = session.render(s.scene, s.camera, view, seconds, &error);
        if (image.isNull()) {
            print(stderr, error.isEmpty() ? QStringLiteral("Rendering failed.") : error);
            return 1;
        }
        for (const QString &w : session.warnings())
            print(stderr, QStringLiteral("Warning: ") + w);
        if (!savePfm(image, out)) {
            print(stderr, QStringLiteral("Can't write ") + QDir::toNativeSeparators(out));
            return 1;
        }
        print(stdout, QDir::toNativeSeparators(out));
        if (view.shading == Shading::Traced) {
            // The traced image's own times (not a frame loop): the samples (GPU, waited for)
            // and the denoise; the device and the simulation's catch-up aren't in them.
            const ImageRenderSession::Timings t = session.timings();
            print(stdout, QStringLiteral("traced_samples %1").arg(t.samples));
            if (sampleOffset > 0)
                print(stdout, QStringLiteral("traced_sample_offset %1").arg(sampleOffset));
            print(stdout, QStringLiteral("traced_sampling_ms %1").arg(t.sampling, 0, 'f', 3));
            if (t.denoiseFilter >= 0.0)
                print(stdout, QStringLiteral("traced_denoise_ms %1")
                                  .arg(qMax(0.0, t.denoiseReadback) + t.denoiseFilter + qMax(0.0, t.denoiseUpload), 0, 'f', 3));
            return 0;
        }
        session.frameMilliseconds(s.scene, s.camera, 5); // warm-up
        double gpuMs = -1.0;
        const double ms = session.frameMilliseconds(s.scene, s.camera, 30, &gpuMs);
        print(stdout, QStringLiteral("frame_ms %1").arg(ms, 0, 'f', 3));
        if (gpuMs >= 0.0)
            print(stdout, QStringLiteral("gpu_ms %1").arg(gpuMs, 0, 'f', 3));
        return 0;
    }

    ImageRenderRequest request;
    request.size = size;
    request.exposure = float(display["exposure"].toDouble(0.0));
    request.tonemapper = qMax(0, DisplaySettings::tonemapperIds().indexOf(display["tonemapper"].toString()));
    request.skybox = shading["skybox"].toBool(true);
    request.post = shading["post"].toBool(true);
    request.tracedShadows = shading["tracedShadows"].toBool(true);
    request.seconds = seconds;
    request.views.push_back(traced(imagePasses().front().view)); // the final image

    QStringList warnings;
    std::vector<QImage> images;
    if (!printTimings) {
        images = renderImages(AppSettings::backend(), nullptr, s.scene, s.camera, request, &error, &warnings);
    } else { // renderImages(), timed
        QElapsedTimer timer;
        timer.start();
        ImageRenderSession session;
        ViewSettings v = request.views.front();
        session.preferHardwareRayTracing(v.shading == Shading::Traced);
        if (session.begin(AppSettings::backend(), nullptr, request.size, request.exposure, request.tonemapper, &error)) {
            const double deviceMs = double(timer.nsecsElapsed()) / 1e6;
            v.skybox = request.skybox;
            v.post = request.post;
            v.tracedShadows = request.tracedShadows;
            const QImage image = session.render(s.scene, s.camera, v, request.seconds, &error);
            if (!image.isNull())
                images.push_back(image);
            warnings = session.warnings();
            const ImageRenderSession::Timings t = session.timings();
            auto ms = [](double v) { return v < 0.0 ? QStringLiteral("-") : QString::number(v, 'f', 1); };
            print(stdout, QStringLiteral("device %1 ms").arg(ms(deviceMs)));
            print(stdout, QStringLiteral("until first sample %1 ms").arg(ms(t.untilFirstSample)));
            print(stdout, QStringLiteral("sampling %1 ms, %2 samples, %3 ms/sample")
                              .arg(ms(t.sampling))
                              .arg(t.samples)
                              .arg(t.samples > 0 ? ms(t.sampling / t.samples) : QStringLiteral("-")));
            if (t.samplingGpu >= 0.0) // the frames after the first sample's
                print(stdout, QStringLiteral("  GPU busy %1 ms of it, %2 ms/sample")
                                  .arg(ms(t.samplingGpu))
                                  .arg(t.samples > 1 ? QString::number(t.samplingGpu / (t.samples - 1), 'f', 2)
                                                     : QStringLiteral("-")));
            print(stdout, QStringLiteral("denoise readback %1 ms, filter %2 ms (%3), upload %4 ms")
                              .arg(ms(t.denoiseReadback), ms(t.denoiseFilter),
                                   t.denoiseDevice.isEmpty() ? QStringLiteral("-") : t.denoiseDevice, ms(t.denoiseUpload)));
            print(stdout, QStringLiteral("render %1 ms").arg(ms(t.total)));
        }
    }
    if (images.size() != 1) {
        print(stderr, error.isEmpty() ? QStringLiteral("Rendering failed.") : error);
        return 1;
    }
    for (const QString &w : warnings)
        print(stderr, QStringLiteral("Warning: ") + w);
    if (!images.front().save(out)) {
        print(stderr, QStringLiteral("Can't write ") + QDir::toNativeSeparators(out));
        return 1;
    }
    print(stdout, QDir::toNativeSeparators(out));
    return 0;
}

int listGpusFromCommandLine()
{
    const std::vector<GpuSelect::Gpu> gpus = GpuSelect::list();
    if (gpus.empty()) {
        print(stderr, QStringLiteral("No GPU found (the list works on Windows)."));
        return 1;
    }
    for (size_t i = 0; i < gpus.size(); ++i)
        print(stdout, QStringLiteral("%1: %2 (%3 GB)")
                          .arg(i)
                          .arg(gpus[i].name)
                          .arg(double(gpus[i].memory) / (1024.0 * 1024.0 * 1024.0), 0, 'f', 1));
    return 0;
}

int exportMitsubaFromCommandLine(const QStringList &args)
{
    if (args.size() != 2) {
        print(stderr, QStringLiteral("Usage: Lune --export-mitsuba scene.lune folder"));
        return 2;
    }
    CommandLineScene s;
    if (!loadScene(args.at(0), s))
        return 1;
    const QJsonObject shading = s.state["shading"].toObject();
    const QString folder = QFileInfo(args.at(1)).absoluteFilePath();
    QStringList warnings;
    QString error;
    if (!MitsubaExport::write(s.scene, s.camera, s.settings.imageSize(QSize(1920, 1080)),
                              shading["skybox"].toBool(true), folder, &warnings, &error)) {
        print(stderr, error);
        return 1;
    }
    for (const QString &w : warnings)
        print(stderr, QStringLiteral("Warning: ") + w);
    print(stdout, QDir::toNativeSeparators(QDir(folder).filePath(QStringLiteral("scene.xml"))));
    return 0;
}

int exportSimulationFromCommandLine(const QStringList &arguments)
{
    const QString usage = QStringLiteral("Usage: Lune --export-sim scene.lune [--vdb folder] [--abc file.abc] "
                                         "[--frames first-last]");
    QStringList args = arguments;
    // A flag's value, removed from args with it; `ok` false when the flag has none.
    auto take = [&](const QString &flag, bool &ok) {
        const int at = args.indexOf(flag);
        if (at < 0)
            return QString();
        if (at + 1 >= args.size() || args.at(at + 1).startsWith(QLatin1String("--"))) {
            ok = false;
            return QString();
        }
        const QString value = args.at(at + 1);
        args.remove(at, 2);
        return value;
    };
    bool ok = true;
    const QString vdb = take(QStringLiteral("--vdb"), ok);
    const QString abc = take(QStringLiteral("--abc"), ok);
    const QString frames = take(QStringLiteral("--frames"), ok);
    if (!ok || args.size() != 1 || (vdb.isEmpty() && abc.isEmpty())) {
        print(stderr, usage);
        return 2;
    }
    QString why;
    if (!SimExport::available(&why)) {
        print(stderr, why);
        return 1;
    }
    CommandLineScene s;
    if (!loadScene(args.at(0), s))
        return 1;

    SimExport::Options options;
    options.vdbFolder = vdb.isEmpty() ? QString() : QFileInfo(vdb).absoluteFilePath();
    options.abcFile = abc.isEmpty() ? QString() : QFileInfo(abc).absoluteFilePath();
    options.firstFrame = s.scene.timeline().start;
    options.lastFrame = s.scene.timeline().end;
    options.imageSize = s.settings.imageSize(QSize(1920, 1080));
    if (!frames.isEmpty()) { // "12-48", or "12" for one frame
        const QStringList parts = frames.split(QLatin1Char('-'));
        bool a = false, b = true;
        options.firstFrame = parts.value(0).toInt(&a);
        options.lastFrame = parts.size() > 1 ? parts.value(1).toInt(&b) : options.firstFrame;
        if (!a || !b || parts.size() > 2) {
            print(stderr, QStringLiteral("--frames takes first-last, e.g. 1-48."));
            return 2;
        }
    }
    print(stdout, SimExport::libraries());
    QElapsedTimer timer;
    timer.start();
    QStringList written, warnings;
    QString error;
    const bool done = SimExport::run(AppSettings::backend(), nullptr, s.scene, options,
                                     [](int done, int count) {
                                         print(stdout, QStringLiteral("frame %1 of %2").arg(done).arg(count));
                                         return true;
                                     },
                                     &written, &error, &warnings);
    for (const QString &w : warnings)
        print(stderr, QStringLiteral("Warning: ") + w);
    if (!done) {
        print(stderr, error);
        return 1;
    }
    for (const QString &file : written)
        print(stdout, QDir::toNativeSeparators(file));
    print(stdout, QStringLiteral("export %1 s").arg(timer.elapsed() / 1000.0, 0, 'f', 1));
    return 0;
}
