#pragma once

#include <rhi/qrhi.h> // QRhi::Implementation
#include <QSize>
#include <QString>
#include <QStringList>
#include <functional>

class QWindow;
class Scene;

// Lune's simulations in the production formats, for Houdini, Blender and the rest of a
// pipeline (docs/rendering.md, "Simulation export"):
//
//   VDB      every fluid volume, one OpenVDB file per volume per frame (<volume>.<frame>.vdb):
//            "density" (the smoke), "temperature" (when the volume has any heat) and "vel"
//            (world units per second, world axes), sparse, each voxel's center placed in world
//            space by the grid's transform (the box's position, rotation and voxel size).
//   Alembic  one .abc for the frame range: the scene camera (its transform and lens at every
//            frame, the image's aspect), the liquid's mesh ("Liquid", in scenes with a liquid; its topology changing
//            from frame to frame) and every visible mesh entity (its mesh once, its transform
//            at every frame), in world units, the scene's frame rate.
//
// The scene runs frame by frame from the timeline's start on an image render session of its
// own (ImageRenderSession, a tiny image no one sees): the fluids and particles simulate as in
// the editor, the liquid is meshed by the traced render's LiquidMesher (one sample a frame,
// only when the Alembic is wanted and there are liquids), and the fields are read back from
// the GPU after each frame.
//
// The writing is done by lune_pipeline.dll (src/pipeline/), next to Lune.exe in pipeline/,
// which links OpenVDB and Alembic. Built only when third_party/ has the libraries; without it
// available() says why and the exports are refused.
namespace SimExport
{
// Whether lune_pipeline.dll loaded; otherwise false and `why` (for a greyed-out menu entry or
// the command line). Loads it the first time.
bool available(QString *why = nullptr);
// "OpenVDB 12.0.1, Alembic 1.8.11", or empty when unavailable.
QString libraries();

struct Options
{
    QString vdbFolder; // empty: no VDB
    QString abcFile;   // empty: no Alembic
    int firstFrame = 0; // inclusive, within the timeline (clamped)
    int lastFrame = 0;
    QSize imageSize;    // the render's size (its aspect for the Alembic camera); empty: 1920 x 1080
};

// Called after each frame: (frames done, frames in all); false cancels.
using Progress = std::function<bool(int done, int count)>;

// Runs `scene` (copied: the original stays at its frame) over the frames and writes the files.
// `backend` / `window` as for ImageRenderSession::begin(). `written`: the files made (may be
// null). False and `error` on failure or cancel (what was written so far stays).
bool run(QRhi::Implementation backend, QWindow *window, const Scene &scene, const Options &options,
         const Progress &progress, QStringList *written, QString *error, QStringList *warnings = nullptr);
} // namespace SimExport
