#pragma once

#include <QMatrix4x4>
#include <QString>
#include <vector>

#include "engine/scene/entity.h"

class Scene;

// Alembic archives read for the entities that follow them (AlembicLink; docs/rendering.md,
// "Alembic import"), through lune_pipeline.dll (engine/io/pipelinelibrary.h).
//
// Time: timeline frame F reads the archive at (F + frameOffset - 1) / fps seconds, Houdini's
// convention (frame 1 at 0 s), which Lune's own Alembic export follows too.
//
// The archives stay open, one reader each, shared by the process (a mutex each: the readers
// aren't thread-safe); the meshes read are kept within a memory budget, a mesh that doesn't
// move read once.
namespace AlembicSource
{
struct Object
{
    QString path;       // full path in the archive
    QString name;       // as Houdini and Blender show it (the transform's above a shape)
    bool mesh = false;  // a mesh (polygons or subdivision cage)
    bool camera = false;
    bool animatedTransform = false;
    bool animatedShape = false;
};
struct Archive
{
    std::vector<Object> objects;
    double startSeconds = 0.0, endSeconds = 0.0; // the samples' range (equal: static)
};

// What's in `file` (meshes and cameras). False and `error` when it can't be read.
bool describe(const QString &file, Archive *archive, QString *error);

double seconds(const AlembicLink &link, double frame, double fps);

// The object's world transform at `seconds`, and for a camera its lens (its world transform
// looks along -Z, +Y up, as Lune's cameras do). False and `error` on failure.
bool transformAt(const AlembicLink &link, double seconds, QMatrix4x4 *world, Camera *lens, QString *error);
// The mesh at `seconds` (the same MeshPtr while it doesn't change). Null and `error` on failure.
MeshPtr meshAt(const AlembicLink &link, double seconds, QString *error);
// Lune's transform for a world matrix (translation, rotation, scale; a shear is lost).
Transform decompose(const QMatrix4x4 &m, const Transform &closeTo = {});

// Brings `entity` to `frame`: its transform, its lens (cameras), its mesh (meshes). True when
// something changed. `withMesh` false: the transform and lens only (cheap).
bool applyTo(Entity &entity, double frame, double fps, bool withMesh = true, QString *error = nullptr);
// Every entity of `scene` with an AlembicLink, at the scene's frame (Animation::apply calls it).
void apply(Scene &scene);

// Drops the open archives and the meshes (a file exported again is read anew).
void clear();
} // namespace AlembicSource
