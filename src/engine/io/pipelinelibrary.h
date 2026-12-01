#pragma once

#include <QString>

#include "pipeline/lunepipeline.h"

// lune_pipeline.dll (src/pipeline/: OpenVDB and Alembic behind a C interface), loaded once for
// the process: the simulation export writes through it, the VDB and Alembic imports read through
// it. Built only when third_party/vcpkg-pipeline holds the libraries (docs/rendering.md,
// "Simulation export"); without it `loaded` is false and `why` says why.
struct PipelineLibrary
{
    bool loaded = false;
    QString why;

    LunePipelineLibrariesFn libraries = nullptr;
    // Writing
    LuneVdbWriteFn vdbWrite = nullptr;
    LuneAbcOpenFn abcOpen = nullptr;
    LuneAbcAddObjectFn abcAddObject = nullptr;
    LuneAbcWriteMeshFn abcWriteMesh = nullptr;
    LuneAbcWriteTransformFn abcWriteTransform = nullptr;
    LuneAbcAddCameraFn abcAddCamera = nullptr;
    LuneAbcWriteCameraFn abcWriteCamera = nullptr;
    LuneAbcCloseFn abcClose = nullptr;
    // Reading
    LuneVdbReadFn vdbRead = nullptr;
    LuneVdbFreeFn vdbFree = nullptr;
    LuneAbcReadOpenFn abcReadOpen = nullptr;
    LuneAbcReadObjectCountFn abcReadObjectCount = nullptr;
    LuneAbcReadObjectFn abcReadObject = nullptr;
    LuneAbcReadTimeRangeFn abcReadTimeRange = nullptr;
    LuneAbcReadTransformFn abcReadTransform = nullptr;
    LuneAbcReadMeshFn abcReadMesh = nullptr;
    LuneAbcFreeMeshFn abcFreeMesh = nullptr;
    LuneAbcReadCameraFn abcReadCamera = nullptr;
    LuneAbcReadCloseFn abcReadClose = nullptr;
};

// The library, loaded the first time (from any thread; later calls return the same).
const PipelineLibrary &pipelineLibrary();
