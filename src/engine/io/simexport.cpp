#include "simexport.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QLibrary>
#include <QRegularExpression>
#include <cmath>
#include <memory>
#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "engine/render/imagerender.h"
#include "engine/scene/animation.h"
#include "engine/scene/scene.h"
#include "pipeline/lunepipeline.h"

namespace
{
// lune_pipeline.dll's functions, resolved once.
struct Pipeline
{
    QLibrary library;
    bool loaded = false;
    QString why;
    LunePipelineLibrariesFn libraries = nullptr;
    LuneVdbWriteFn vdbWrite = nullptr;
    LuneAbcOpenFn abcOpen = nullptr;
    LuneAbcAddObjectFn abcAddObject = nullptr;
    LuneAbcWriteMeshFn abcWriteMesh = nullptr;
    LuneAbcWriteTransformFn abcWriteTransform = nullptr;
    LuneAbcAddCameraFn abcAddCamera = nullptr;
    LuneAbcWriteCameraFn abcWriteCamera = nullptr;
    LuneAbcCloseFn abcClose = nullptr;
};

Pipeline &pipeline()
{
    static Pipeline p;
    static bool tried = false;
    if (tried)
        return p;
    tried = true;
    // In pipeline/ next to the executable, with the libraries it links. Windows looks for those
    // in the DLL's own folder only when asked (LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR), which QLibrary
    // doesn't: loaded here first, QLibrary then finds it loaded.
    const QString path = QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("pipeline/lune_pipeline"));
#ifdef Q_OS_WIN
    const QString dll = QDir::toNativeSeparators(path + QStringLiteral(".dll"));
    HMODULE preload = LoadLibraryExW(reinterpret_cast<const wchar_t *>(dll.utf16()), nullptr,
                                     LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
#endif
    p.library.setFileName(path);
    const bool loaded = p.library.load();
#ifdef Q_OS_WIN
    if (preload)
        FreeLibrary(preload); // QLibrary holds its own reference
#endif
    if (!loaded) {
        p.why = QFileInfo::exists(path + QStringLiteral(".dll"))
                    ? QStringLiteral("lune_pipeline.dll didn't load (%1).").arg(p.library.errorString())
                    : QStringLiteral("This Lune was built without OpenVDB and Alembic (third_party/vcpkg-pipeline, "
                                     "see docs/rendering.md, \"Simulation export\").");
        return p;
    }
    auto version = reinterpret_cast<LunePipelineVersionFn>(p.library.resolve("lune_pipeline_version"));
    if (!version || version() != LUNE_PIPELINE_VERSION) {
        p.why = QStringLiteral("lune_pipeline.dll is from another build of Lune.");
        p.library.unload();
        return p;
    }
    auto get = [&](auto &fn, const char *name) {
        fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(p.library.resolve(name));
        return fn != nullptr;
    };
    if (!get(p.libraries, "lune_pipeline_libraries") || !get(p.vdbWrite, "lune_vdb_write")
        || !get(p.abcOpen, "lune_abc_open") || !get(p.abcAddObject, "lune_abc_add_object")
        || !get(p.abcWriteMesh, "lune_abc_write_mesh") || !get(p.abcWriteTransform, "lune_abc_write_transform")
        || !get(p.abcAddCamera, "lune_abc_add_camera") || !get(p.abcWriteCamera, "lune_abc_write_camera")
        || !get(p.abcClose, "lune_abc_close")) {
        p.why = QStringLiteral("lune_pipeline.dll lacks some functions.");
        p.library.unload();
        return p;
    }
    p.loaded = true;
    return p;
}

// QMatrix4x4 -> the pipeline's layout (column vectors, row-major).
void toRowMajor(const QMatrix4x4 &m, double *out)
{
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            out[r * 4 + c] = double(m(r, c));
}

// A name for files and Alembic objects: letters, digits, '_' and '-'.
QString safeName(const QString &name, const QString &fallback)
{
    QString s = name;
    s.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9_-]+")), QStringLiteral("_"));
    return s.isEmpty() ? fallback : s;
}

// Values at or below this stay inactive in the VDB grids: densities that don't show, and the
// rounding of the 16-bit textures.
constexpr float kDensityTolerance = 1e-4f;
// Velocity: the pressure solve leaves tiny motions everywhere in the box; below a centimetre a
// second they move nothing that shows, and leaving them out keeps the files sparse.
constexpr float kVelocityTolerance = 0.01f; // world units per second

// One volume at one frame -> a .vdb with density, temperature (if any) and vel.
bool writeVolume(const QString &path, const ImageRenderSession::FluidFields &f, QString *error)
{
    const size_t voxels = size_t(f.nx) * size_t(f.ny) * size_t(f.nz);
    std::vector<float> density(voxels), temperature(voxels);
    bool hot = false;
    for (size_t i = 0; i < voxels; ++i) {
        density[i] = f.density[i * 2];
        temperature[i] = f.density[i * 2 + 1];
        hot = hot || std::fabs(temperature[i]) > kDensityTolerance;
    }
    // Voxel (i, j, k)'s center in the unit box: ((i + 0.5) / nx - 0.5, ...), then the box to
    // world. The box's voxels may be a little off cubic (the counts are rounded): per axis.
    QMatrix4x4 indexToBox;
    indexToBox.scale(1.0f / float(f.nx), 1.0f / float(f.ny), 1.0f / float(f.nz));
    indexToBox.translate(0.5f - 0.5f * float(f.nx), 0.5f - 0.5f * float(f.ny), 0.5f - 0.5f * float(f.nz));
    const QMatrix4x4 indexToWorld = f.model * indexToBox;

    std::vector<LunePipelineGrid> grids;
    auto grid = [&](const char *name, int components, const float *values, bool fog, float tolerance) {
        LunePipelineGrid g {};
        g.name = name;
        g.nx = f.nx;
        g.ny = f.ny;
        g.nz = f.nz;
        g.components = components;
        g.values = values;
        toRowMajor(indexToWorld, g.indexToWorld);
        g.fogVolume = fog ? 1 : 0;
        g.worldSpaceVectors = components == 3 ? 1 : 0;
        g.tolerance = tolerance;
        grids.push_back(g);
    };
    grid("density", 1, density.data(), true, kDensityTolerance);
    if (hot)
        grid("temperature", 1, temperature.data(), true, kDensityTolerance);
    // Velocity: voxels per second along the box's axes -> world units per second along the
    // world's (the box's columns are its axes times its size: one voxel is column / n).
    std::vector<float> velocity;
    if (!f.velocity.empty()) {
        velocity.resize(voxels * 3);
        const QVector3D ax = f.model.column(0).toVector3D() / float(f.nx);
        const QVector3D ay = f.model.column(1).toVector3D() / float(f.ny);
        const QVector3D az = f.model.column(2).toVector3D() / float(f.nz);
        for (size_t i = 0; i < voxels; ++i) {
            const QVector3D w = ax * f.velocity[i * 3] + ay * f.velocity[i * 3 + 1] + az * f.velocity[i * 3 + 2];
            velocity[i * 3] = w.x();
            velocity[i * 3 + 1] = w.y();
            velocity[i * 3 + 2] = w.z();
        }
        grid("vel", 3, velocity.data(), false, kVelocityTolerance);
    }
    char message[512] = {};
    if (!pipeline().vdbWrite(QDir::toNativeSeparators(path).toUtf8().constData(), grids.data(), int(grids.size()),
                             message, int(sizeof(message)))) {
        if (error)
            *error = QStringLiteral("Can't write %1: %2").arg(QDir::toNativeSeparators(path), QString::fromUtf8(message));
        return false;
    }
    return true;
}

// The Alembic archive, closed when it goes.
struct Abc
{
    void *archive = nullptr;
    ~Abc()
    {
        if (archive)
            pipeline().abcClose(archive);
    }
};

bool abcFailed(const char *message, QString *error)
{
    if (error)
        *error = QString::fromUtf8(message);
    return false;
}

bool writeMesh(void *archive, int object, const Mesh *mesh, QString *error)
{
    std::vector<float> positions, normals;
    std::vector<int> triangles;
    if (mesh) {
        positions.reserve(mesh->vertices.size() * 3);
        normals.reserve(mesh->vertices.size() * 3);
        for (const MeshVertex &v : mesh->vertices) {
            positions.insert(positions.end(), { v.position.x(), v.position.y(), v.position.z() });
            normals.insert(normals.end(), { v.normal.x(), v.normal.y(), v.normal.z() });
        }
        triangles.assign(mesh->indices.begin(), mesh->indices.end());
    }
    char message[512] = {};
    if (!pipeline().abcWriteMesh(archive, object, positions.data(), int(positions.size() / 3),
                                 normals.empty() ? nullptr : normals.data(), triangles.data(),
                                 int(triangles.size() / 3), message, int(sizeof(message))))
        return abcFailed(message, error);
    return true;
}
} // namespace

bool SimExport::available(QString *why)
{
    const Pipeline &p = pipeline();
    if (why)
        *why = p.why;
    return p.loaded;
}

QString SimExport::libraries()
{
    return available() ? QString::fromUtf8(pipeline().libraries()) : QString();
}

bool SimExport::run(QRhi::Implementation backend, QWindow *window, const Scene &source, const Options &options,
                    const Progress &progress, QStringList *written, QString *error, QStringList *warnings)
{
    auto fail = [&](const QString &message) {
        if (error)
            *error = message;
        return false;
    };
    QString why;
    if (!available(&why))
        return fail(why);
    if (options.vdbFolder.isEmpty() && options.abcFile.isEmpty())
        return fail(QStringLiteral("Nothing to export: no VDB folder and no Alembic file."));

    // A copy of the scene goes from frame to frame, so the original stays where it is.
    const Timeline timeline = source.timeline();
    Scene scene;
    for (const Material &m : source.materials())
        scene.insertMaterial(m);
    for (const Entity &e : source.entities())
        scene.insertEntity(e);
    scene.setTimeline(timeline);
    const int first = int(timeline.clamp(qMin(options.firstFrame, options.lastFrame)));
    const int last = int(timeline.clamp(qMax(options.firstFrame, options.lastFrame)));

    if (!options.vdbFolder.isEmpty() && !QDir().mkpath(options.vdbFolder))
        return fail(QStringLiteral("Can't create the folder %1.").arg(QDir::toNativeSeparators(options.vdbFolder)));
    if (!options.abcFile.isEmpty() && !QDir().mkpath(QFileInfo(options.abcFile).absolutePath()))
        return fail(QStringLiteral("Can't create the folder of %1.").arg(QDir::toNativeSeparators(options.abcFile)));

    // A tiny image no one sees: only the simulations matter. The liquid's mesh comes from the
    // traced render (one sample, nothing else of it), so traced only for the Alembic of a
    // scene with a liquid (an emitter whose graph has a To Liquid node).
    bool hasLiquid = false;
    for (const Entity &e : scene.entities())
        if (e.emitter && e.visible)
            for (const GraphNode &n : e.emitter->graph.nodes)
                hasLiquid = hasLiquid || n.type == QLatin1String("to_liquid");
    const bool traced = !options.abcFile.isEmpty() && hasLiquid;
    ImageRenderSession session;
    session.preferHardwareRayTracing(traced);
    if (!session.begin(backend, window, QSize(64, 64), 0.0f, 0, error))
        return false;
    ViewSettings view = imagePasses().front().view;
    view.post = false;
    if (traced) {
        view.shading = Shading::Traced;
        view.tracedSamples = 1;
        view.tracedDenoise = false;
        view.tracedPhotons = 0;
    }

    // The Alembic objects: the liquid, then every visible mesh entity (by id: names may repeat).
    Abc abc;
    int liquidObject = -1;
    int cameraObject = -1;
    std::vector<std::pair<EntityId, int>> meshObjects;
    if (!options.abcFile.isEmpty()) {
        char message[512] = {};
        // Frame f at time (f - 1) / fps: Houdini's convention (frame 1 at time 0), so its
        // Alembic SOP shows Lune's frame numbers.
        abc.archive = pipeline().abcOpen(QDir::toNativeSeparators(options.abcFile).toUtf8().constData(), timeline.fps,
                                         double(first - 1) / timeline.fps, message, int(sizeof(message)));
        if (!abc.archive)
            return fail(QStringLiteral("Can't write %1: %2")
                            .arg(QDir::toNativeSeparators(options.abcFile), QString::fromUtf8(message)));
        QStringList used;
        auto unique = [&](const QString &name) {
            QString n = name;
            for (int i = 2; used.contains(n); ++i)
                n = name + QStringLiteral("_%1").arg(i);
            used.append(n);
            return n;
        };
        if (hasLiquid) {
            liquidObject = pipeline().abcAddObject(abc.archive, unique(QStringLiteral("Liquid")).toUtf8().constData(),
                                                   message, int(sizeof(message)));
            if (liquidObject < 0)
                return abcFailed(message, error);
        }
        // The scene camera (the first enabled one), so the other application frames the same.
        if (const Entity *cam = scene.sceneCamera()) {
            cameraObject = pipeline().abcAddCamera(abc.archive,
                                                   unique(safeName(cam->name, QStringLiteral("Camera"))).toUtf8().constData(),
                                                   message, int(sizeof(message)));
            if (cameraObject < 0)
                return abcFailed(message, error);
        }
        for (const Entity &e : scene.entities()) {
            if (!e.mesh || !e.visible)
                continue;
            const int o = pipeline().abcAddObject(abc.archive,
                                                  unique(safeName(e.name, QStringLiteral("Mesh"))).toUtf8().constData(),
                                                  message, int(sizeof(message)));
            if (o < 0)
                return abcFailed(message, error);
            meshObjects.emplace_back(e.id, o);
        }
    }

    const int count = last - first + 1;
    for (int f = first; f <= last; ++f) {
        scene.setFrame(f);
        Animation::apply(scene);
        OrbitCamera camera;
        if (const Entity *cam = scene.sceneCamera())
            camera = OrbitCamera::fromSceneCamera(cam->transform, *cam->camera);
        const float seconds = float(timeline.seconds(f));
        if (session.render(scene, camera, view, seconds, error).isNull())
            return false;
        // A long catch-up (the first frame far from the timeline's start) can outlast render()'s wait.
        for (int extra = 0; session.needsAnotherFrame() && extra < 1000; ++extra)
            if (session.render(scene, camera, view, seconds, error).isNull())
                return false;

        if (!options.vdbFolder.isEmpty()) {
            std::vector<ImageRenderSession::FluidFields> fields;
            if (!session.readFluidFields(fields, error))
                return false;
            if (f == first && fields.empty() && warnings)
                warnings->append(QStringLiteral("The scene has no enabled Fluid Volume: no VDB files."));
            for (const ImageRenderSession::FluidFields &v : fields) {
                const Entity *e = scene.entity(v.volume);
                if (v.velocity.empty() && warnings) {
                    const QString w = QStringLiteral("Some frames came from the fluid cache, which keeps no velocity: "
                                                     "they have no \"vel\" grid.");
                    if (!warnings->contains(w))
                        warnings->append(w);
                }
                const QString path = QDir(options.vdbFolder)
                                         .filePath(QStringLiteral("%1.%2.vdb")
                                                       .arg(safeName(e ? e->name : QString(), QStringLiteral("Fluid")))
                                                       .arg(f, 4, 10, QLatin1Char('0')));
                if (!writeVolume(path, v, error))
                    return false;
                if (written)
                    written->append(path);
            }
        }

        if (abc.archive) {
            char message[512] = {};
            const double identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
            if (liquidObject >= 0) {
                if (!pipeline().abcWriteTransform(abc.archive, liquidObject, identity, message, int(sizeof(message))))
                    return abcFailed(message, error);
                const MeshPtr liquid = session.liquidMesh(); // world space
                if (!writeMesh(abc.archive, liquidObject, liquid.get(), error))
                    return false;
            }
            if (cameraObject >= 0) {
                // The camera at this frame (it may be animated, or another camera may take over),
                // without its scale: a camera's lens isn't stretched by it.
                const Entity *cam = scene.sceneCamera();
                Transform t = cam ? cam->transform : Transform();
                t.scale = QVector3D(1.0f, 1.0f, 1.0f);
                const Camera lens = cam && cam->camera ? *cam->camera : Camera();
                double m[16];
                toRowMajor(t.matrix(), m);
                const QSize size = options.imageSize.isEmpty() ? QSize(1920, 1080) : options.imageSize;
                if (!pipeline().abcWriteCamera(abc.archive, cameraObject, m, lens.fieldOfView,
                                               double(size.width()) / double(size.height()), lens.nearPlane,
                                               lens.farPlane, message, int(sizeof(message))))
                    return abcFailed(message, error);
            }
            for (const auto &[id, object] : meshObjects) {
                const Entity *e = scene.entity(id);
                double m[16];
                toRowMajor(e ? e->transform.matrix() : QMatrix4x4(), m);
                if (!pipeline().abcWriteTransform(abc.archive, object, m, message, int(sizeof(message))))
                    return abcFailed(message, error);
                if (f == first && !writeMesh(abc.archive, object, e ? e->mesh.get() : nullptr, error))
                    return false;
            }
        }
        if (progress && !progress(f - first + 1, count))
            return fail(QStringLiteral("Cancelled after %1 of %2 frames.").arg(f - first + 1).arg(count));
    }
    if (abc.archive && written)
        written->append(options.abcFile);
    if (warnings)
        for (const QString &w : session.warnings())
            if (!warnings->contains(w))
                warnings->append(w);
    return true;
}
