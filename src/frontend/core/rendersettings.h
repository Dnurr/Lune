#pragma once

#include <QJsonObject>
#include <QSize>
#include <QString>
#include <QStringList>

struct ViewSettings;

// Settings of the Render menu (Render > Render Settings), saved per scene in the "editor"
// section of the scene file ("render").
//
//   F4  Render Image    the final image (the "rendered" pass) at the current frame
//   F5  Render Video    every frame of the timeline, then an MP4 (ffmpeg)
//   F6  Render Passes   one image per pass listed in `passes` (ids of imagePasses())
//
// The background follows the viewport's Sky toggle (ViewSettings::skybox).
//
// Files: <folder>/<scene>_frame0001.png, and <scene>_frame0001_<pass>.png for F6. Each video
// gets a version folder of its own: <folder>/v3/<scene>.mp4 and <folder>/v3/frames/<scene>_frame0001.png.
// The folder defaults to "renders" next to the scene file (Pictures/Lune for an unsaved scene).
struct RenderSettings
{
    bool viewportSize = true; // the viewport's size in pixels; false: width x height
    int width = 1920;
    int height = 1080;
    QString folder;           // empty: the default folder
    QStringList passes = defaultPasses();
    // With the viewport's shading on Traced, the final image (F4, F5) is the traced render with
    // this many samples per pixel.
    int tracedSamples = 256;
    // The traced render's noise options (ViewSettings::tracedClamp, tracedFilterGlossy; 0: off),
    // for the viewport and the images.
    float tracedClamp = 10.0f;
    float tracedFilterGlossy = 0.3f;
    // The traced images denoised (ViewSettings::tracedDenoise).
    bool tracedDenoise = true;
    // The traced render's photon caustics (ViewSettings::tracedPhotons, tracedPhotonRadius).
    int tracedPhotons = 262144;
    float tracedPhotonRadius = 0.0f;
    static constexpr int MaxTracedPhotons = 1 << 22; // PhotonMap::MaxPhotons

    static constexpr int MinSize = 16;
    static constexpr int MaxSize = 16384;
    static constexpr int MaxTracedSamples = 65536;

    static QStringList defaultPasses();

    // Copies the traced render's noise options into `view`.
    void applyTraced(ViewSettings &view) const;

    QJsonObject toJson() const;
    // Missing or invalid values (older files, unknown passes): defaults, sizes clamped.
    static RenderSettings fromJson(const QJsonObject &json);

    // Where the images go, for a scene saved at `scenePath` (empty: never saved).
    QString outputFolder(const QString &scenePath) const;
    // "<base>_frame0001.png", or "<base>_frame0001_<passId>.png".
    static QString fileName(const QString &base, int frame, const QString &passId = QString());
    // The next video's version folder in `outputFolder`: "<outputFolder>/v<N>", N one more than
    // the highest "v<number>" folder already there (v1 in an empty or missing folder). Not created.
    static QString nextVersionFolder(const QString &outputFolder);
    // The size to render at, given the viewport's size in pixels.
    QSize imageSize(const QSize &viewportPixels) const;
};
