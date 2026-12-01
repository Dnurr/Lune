#include "alembicsource.h"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QMutex>
#include <QQuaternion>
#include <cmath>
#include <list>
#include <memory>

#include "engine/io/pipelinelibrary.h"
#include "engine/scene/scene.h"

namespace
{
constexpr quint64 kMeshBudget = 1024ull * 1024 * 1024; // the meshes read, for the process

// An open archive: its reader (one thread at a time) and what's in it.
struct OpenArchive
{
    void *reader = nullptr;
    QMutex mutex;
    QDateTime modified; // the file's, when opened: a newer file is opened again
    AlembicSource::Archive contents;
    QHash<QString, int> index; // object path -> the reader's index
    ~OpenArchive()
    {
        if (reader)
            pipelineLibrary().abcReadClose(reader);
    }
};

struct MeshEntry
{
    MeshPtr mesh;
    quint64 bytes = 0;
    std::list<QString>::iterator use;
};

struct State
{
    QMutex mutex; // the maps below
    QHash<QString, std::shared_ptr<OpenArchive>> archives;
    QHash<QString, MeshEntry> meshes;
    std::list<QString> uses; // most recent first
    quint64 meshBytes = 0;
};

State &state()
{
    static State s;
    return s;
}

// The archive of `file`, opened (again if the file changed since). Null and `error` on failure.
std::shared_ptr<OpenArchive> open(const QString &file, QString *error)
{
    const PipelineLibrary &p = pipelineLibrary();
    if (!p.loaded) {
        if (error)
            *error = p.why;
        return nullptr;
    }
    const QString path = QDir::cleanPath(QFileInfo(file).absoluteFilePath());
    const QFileInfo info(path);
    if (!info.exists()) {
        if (error)
            *error = QStringLiteral("No file %1").arg(QDir::toNativeSeparators(path));
        return nullptr;
    }
    State &s = state();
    QMutexLocker lock(&s.mutex);
    if (auto it = s.archives.find(path); it != s.archives.end() && (*it)->modified == info.lastModified())
        return *it;
    auto a = std::make_shared<OpenArchive>();
    a->modified = info.lastModified();
    char message[512] = {};
    a->reader = p.abcReadOpen(QDir::toNativeSeparators(path).toUtf8().constData(), message, int(sizeof(message)));
    if (!a->reader) {
        if (error)
            *error = QString::fromUtf8(message);
        return nullptr;
    }
    const int count = p.abcReadObjectCount(a->reader);
    for (int i = 0; i < count; ++i) {
        LuneAbcObjectInfo info {};
        if (!p.abcReadObject(a->reader, i, &info))
            continue;
        AlembicSource::Object o;
        o.path = QString::fromUtf8(info.path);
        o.name = QString::fromUtf8(info.name);
        o.mesh = info.kind == LuneAbcKindMesh;
        o.camera = info.kind == LuneAbcKindCamera;
        o.animatedTransform = info.animatedTransform != 0;
        o.animatedShape = info.animatedShape != 0;
        a->index.insert(o.path, i);
        a->contents.objects.push_back(o);
    }
    p.abcReadTimeRange(a->reader, &a->contents.startSeconds, &a->contents.endSeconds);
    // The file changed: its meshes too.
    for (auto it = s.meshes.begin(); it != s.meshes.end();) {
        if (it.key().startsWith(path + QLatin1Char('|'))) {
            s.meshBytes -= it->bytes;
            s.uses.erase(it->use);
            it = s.meshes.erase(it);
        } else {
            ++it;
        }
    }
    s.archives.insert(path, a);
    return a;
}

QMatrix4x4 toMatrix(const double *m)
{
    QMatrix4x4 q;
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            q(r, c) = float(m[r * 4 + c]);
    return q;
}
} // namespace

bool AlembicSource::describe(const QString &file, Archive *archive, QString *error)
{
    const std::shared_ptr<OpenArchive> a = open(file, error);
    if (!a)
        return false;
    *archive = a->contents;
    return true;
}

double AlembicSource::seconds(const AlembicLink &link, double frame, double fps)
{
    return (frame + double(link.frameOffset) - 1.0) / qMax(1e-6, fps);
}

bool AlembicSource::transformAt(const AlembicLink &link, double seconds, QMatrix4x4 *world, Camera *lens, QString *error)
{
    const std::shared_ptr<OpenArchive> a = open(link.file, error);
    if (!a)
        return false;
    const auto found = a->index.find(link.object);
    if (found == a->index.end()) {
        if (error)
            *error = QStringLiteral("No object %1 in %2").arg(link.object, QFileInfo(link.file).fileName());
        return false;
    }
    const PipelineLibrary &p = pipelineLibrary();
    const Object &o = a->contents.objects[size_t(found.value())];
    double m[16] = {};
    char message[512] = {};
    QMutexLocker lock(&a->mutex);
    if (o.camera && lens) {
        double fov = 0.0, aspect = 1.0, nearPlane = 0.1, farPlane = 1000.0;
        if (!p.abcReadCamera(a->reader, found.value(), seconds, m, &fov, &aspect, &nearPlane, &farPlane, message,
                             int(sizeof(message)))) {
            if (error)
                *error = QString::fromUtf8(message);
            return false;
        }
        lens->fieldOfView = float(qBound(1.0, fov, 170.0));
        lens->nearPlane = float(qMax(1e-4, nearPlane));
        lens->farPlane = float(qMax(nearPlane * 2.0, farPlane));
    } else if (!p.abcReadTransform(a->reader, found.value(), seconds, m, message, int(sizeof(message)))) {
        if (error)
            *error = QString::fromUtf8(message);
        return false;
    }
    *world = toMatrix(m);
    return true;
}

MeshPtr AlembicSource::meshAt(const AlembicLink &link, double seconds, QString *error)
{
    const std::shared_ptr<OpenArchive> a = open(link.file, error);
    if (!a)
        return nullptr;
    const auto found = a->index.find(link.object);
    if (found == a->index.end()) {
        if (error)
            *error = QStringLiteral("No object %1 in %2").arg(link.object, QFileInfo(link.file).fileName());
        return nullptr;
    }
    const Object &o = a->contents.objects[size_t(found.value())];
    if (!o.mesh) {
        if (error)
            *error = QStringLiteral("%1 isn't a mesh").arg(link.object);
        return nullptr;
    }
    // A mesh that doesn't move: one entry, whatever the time.
    const QString path = QDir::cleanPath(QFileInfo(link.file).absoluteFilePath());
    const QString key = path + QLatin1Char('|') + link.object + QLatin1Char('|')
                        + (o.animatedShape ? QString::number(seconds, 'g', 12) : QStringLiteral("static"));
    State &s = state();
    {
        QMutexLocker lock(&s.mutex);
        if (auto it = s.meshes.find(key); it != s.meshes.end()) {
            s.uses.erase(it->use);
            s.uses.push_front(key);
            it->use = s.uses.begin();
            return it->mesh;
        }
    }
    const PipelineLibrary &p = pipelineLibrary();
    char message[512] = {};
    LuneAbcMesh *m = nullptr;
    {
        QMutexLocker lock(&a->mutex);
        m = p.abcReadMesh(a->reader, found.value(), seconds, message, int(sizeof(message)));
    }
    if (!m) {
        if (error)
            *error = QString::fromUtf8(message);
        return nullptr;
    }
    auto mesh = std::make_shared<Mesh>();
    mesh->name = o.name;
    // Not saved as a file reference: the AlembicLink brings it back.
    mesh->vertices.resize(size_t(m->vertexCount));
    for (int i = 0; i < m->vertexCount; ++i) {
        MeshVertex &v = mesh->vertices[size_t(i)];
        v.position = QVector3D(m->positions[i * 3], m->positions[i * 3 + 1], m->positions[i * 3 + 2]);
        v.normal = QVector3D(m->normals[i * 3], m->normals[i * 3 + 1], m->normals[i * 3 + 2]);
        if (m->uvs)
            v.uv = QVector2D(m->uvs[i * 2], m->uvs[i * 2 + 1]);
    }
    mesh->indices.assign(m->triangles, m->triangles + size_t(m->triangleCount) * 3);
    p.abcFreeMesh(m);
    mesh->finish();
    const quint64 bytes = quint64(mesh->vertices.size()) * sizeof(MeshVertex) + quint64(mesh->indices.size()) * 4 + 256;

    QMutexLocker lock(&s.mutex);
    if (auto it = s.meshes.find(key); it != s.meshes.end()) // read meanwhile by another thread
        return it->mesh;
    s.uses.push_front(key);
    s.meshes.insert(key, { mesh, bytes, s.uses.begin() });
    s.meshBytes += bytes;
    while (s.meshBytes > kMeshBudget && s.uses.size() > 1) {
        const QString oldest = s.uses.back();
        s.uses.pop_back();
        if (auto it = s.meshes.find(oldest); it != s.meshes.end()) {
            s.meshBytes -= it->bytes;
            s.meshes.erase(it);
        }
    }
    return mesh;
}

Transform AlembicSource::decompose(const QMatrix4x4 &m, const Transform &closeTo)
{
    Transform t;
    t.position = QVector3D(m(0, 3), m(1, 3), m(2, 3));
    QVector3D x(m(0, 0), m(1, 0), m(2, 0)), y(m(0, 1), m(1, 1), m(2, 1)), z(m(0, 2), m(1, 2), m(2, 2));
    float sx = x.length(), sy = y.length(), sz = z.length();
    // A mirror (negative determinant) goes into the x scale.
    if (QVector3D::dotProduct(QVector3D::crossProduct(x, y), z) < 0.0f)
        sx = -sx;
    t.scale = QVector3D(sx, sy, sz);
    auto unit = [](const QVector3D &v, float s) { return std::fabs(s) > 1e-12f ? v / s : v; };
    x = unit(x, sx);
    y = unit(y, sy);
    z = unit(z, sz);
    QMatrix3x3 r;
    r(0, 0) = x.x(); r(1, 0) = x.y(); r(2, 0) = x.z();
    r(0, 1) = y.x(); r(1, 1) = y.y(); r(2, 1) = y.z();
    r(0, 2) = z.x(); r(1, 2) = z.y(); r(2, 2) = z.z();
    t.rotation = Transform::eulerFromQuaternion(QQuaternion::fromRotationMatrix(r), closeTo.rotation);
    return t;
}

bool AlembicSource::applyTo(Entity &entity, double frame, double fps, bool withMesh, QString *error)
{
    if (!entity.alembic || entity.alembic->file.isEmpty())
        return false;
    const AlembicLink &link = *entity.alembic;
    const double t = seconds(link, frame, fps);
    bool changed = false;
    QMatrix4x4 world;
    Camera lens = entity.camera ? *entity.camera : Camera();
    if (transformAt(link, t, &world, entity.camera ? &lens : nullptr, error)) {
        const Transform transform = decompose(world, entity.transform);
        if (!(transform == entity.transform)) {
            entity.transform = transform;
            changed = true;
        }
        if (entity.camera) {
            lens.enabled = entity.camera->enabled;
            if (!(lens == *entity.camera)) {
                *entity.camera = lens;
                changed = true;
            }
        }
    }
    if (withMesh && !entity.camera) {
        if (MeshPtr mesh = meshAt(link, t, error); mesh && mesh != entity.mesh) {
            entity.mesh = mesh;
            changed = true;
        }
    }
    return changed;
}

void AlembicSource::apply(Scene &scene)
{
    const double frame = scene.frame();
    const double fps = scene.timeline().fps;
    std::vector<std::pair<EntityId, Entity>> changed;
    for (const Entity &e : scene.entities()) {
        if (!e.alembic)
            continue;
        Entity copy = e;
        QString error;
        if (applyTo(copy, frame, fps, true, &error))
            changed.emplace_back(e.id, std::move(copy));
        // Reported once per entity and message, not at every frame.
        static QHash<EntityId, QString> reported;
        if (!error.isEmpty() && reported.value(e.id) != error)
            qWarning("%s: %s", qPrintable(e.name), qPrintable(error));
        reported.insert(e.id, error);
    }
    for (auto &[id, e] : changed)
        scene.modifyEntity(id, [&e](Entity &target) {
            target.transform = e.transform;
            target.mesh = e.mesh;
            if (target.camera && e.camera)
                target.camera = e.camera;
        });
}

void AlembicSource::clear()
{
    State &s = state();
    QMutexLocker lock(&s.mutex);
    s.archives.clear();
    s.meshes.clear();
    s.uses.clear();
    s.meshBytes = 0;
}
