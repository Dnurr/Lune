#pragma once

// lune_pipeline: the production file formats Lune writes through the reference libraries
// (OpenVDB for volumes, Alembic for animated meshes), as a DLL with a C interface.
//
// The libraries are C++ with heavy dependencies (TBB, Blosc, Boost, Imath), so Lune doesn't
// link them: this DLL does, and Lune loads it at run time (engine/io/simexport.*, like the
// denoiser loads OIDN). Built only when third_party/vcpkg-pipeline holds the libraries
// (docs/rendering.md, "Simulation export"); without it Lune builds and runs, and the exports
// say why they can't.
//
// Every function catches the libraries' exceptions: a failure returns 0 (or null) and writes
// a message into `error` (UTF-8, at most `errorSize` bytes with the terminating zero).
// Paths are UTF-8.

#ifdef _WIN32
#ifdef LUNE_PIPELINE_BUILD
#define LUNE_PIPELINE_API extern "C" __declspec(dllexport)
#else
#define LUNE_PIPELINE_API extern "C" __declspec(dllimport)
#endif
#else
#define LUNE_PIPELINE_API extern "C" __attribute__((visibility("default")))
#endif

// Bumped when a signature below changes: Lune refuses a DLL of another version.
#define LUNE_PIPELINE_VERSION 2

// A dense grid of voxels, written sparse (only the voxels whose magnitude is above
// `tolerance` become active).
struct LunePipelineGrid
{
    const char *name;       // "density", "temperature", "vel", ...
    int nx, ny, nz;         // voxels along each axis
    int components;         // 1 (a float grid) or 3 (a vector grid)
    const float *values;    // nx * ny * nz * components, x fastest, then y, then z
    // Voxel index (i, j, k) -> world: the voxel's center, as a 4x4 matrix for column vectors,
    // row-major (m[row * 4 + column]; the translation is m[3], m[7], m[11]). Affine.
    double indexToWorld[16];
    int fogVolume;          // 1: a fog volume (densities), 0: an unclassified grid
    int worldSpaceVectors;  // vector grids: 1 if the vectors are in world space
    float tolerance;        // values at or below this (absolute, or vector length) stay inactive
};

typedef int (*LunePipelineVersionFn)(void);
// The OpenVDB and Alembic versions, e.g. "OpenVDB 12.0.1, Alembic 1.8.11".
typedef const char *(*LunePipelineLibrariesFn)(void);
// One .vdb file holding `count` grids.
typedef int (*LuneVdbWriteFn)(const char *path, const LunePipelineGrid *grids, int count, char *error, int errorSize);

// An Alembic archive (Ogawa) sampled every 1 / framesPerSecond seconds from `startSeconds`.
typedef void *(*LuneAbcOpenFn)(const char *path, double framesPerSecond, double startSeconds, char *error,
                               int errorSize);
// A transform with a polygon mesh under it (`name` and `name`Shape); returns its index, or -1.
typedef int (*LuneAbcAddObjectFn)(void *archive, const char *name, char *error, int errorSize);
// The object's mesh at the next sample: triangles, counter-clockwise front faces (Lune's
// convention; written clockwise, Alembic's), normals per point (may be null). A mesh written
// once stays as it is for the whole range; writing it at every frame animates it (the
// topology may change from frame to frame).
typedef int (*LuneAbcWriteMeshFn)(void *archive, int object, const float *positions, int pointCount,
                                  const float *normals, const int *triangles, int triangleCount, char *error,
                                  int errorSize);
// The object's transform at the next sample (layout as LunePipelineGrid::indexToWorld).
typedef int (*LuneAbcWriteTransformFn)(void *archive, int object, const double *matrix, char *error, int errorSize);
// A transform with a camera under it (`name` and `name`Shape); returns its index, or -1.
typedef int (*LuneAbcAddCameraFn)(void *archive, const char *name, char *error, int errorSize);
// The camera at the next sample: its transform (layout as LunePipelineGrid::indexToWorld; the
// camera looks along its local -Z, +Y up, as Alembic's), the vertical field of view (degrees),
// the image's width / height, the clipping planes.
typedef int (*LuneAbcWriteCameraFn)(void *archive, int object, const double *matrix, double verticalFovDegrees,
                                    double aspect, double nearPlane, double farPlane, char *error, int errorSize);
// Finishes the file (also on failure: what was written so far stays readable).
typedef void (*LuneAbcCloseFn)(void *archive);

LUNE_PIPELINE_API int lune_pipeline_version(void);
LUNE_PIPELINE_API const char *lune_pipeline_libraries(void);
LUNE_PIPELINE_API int lune_vdb_write(const char *path, const LunePipelineGrid *grids, int count, char *error,
                                     int errorSize);
LUNE_PIPELINE_API void *lune_abc_open(const char *path, double framesPerSecond, double startSeconds, char *error,
                                      int errorSize);
LUNE_PIPELINE_API int lune_abc_add_object(void *archive, const char *name, char *error, int errorSize);
LUNE_PIPELINE_API int lune_abc_write_mesh(void *archive, int object, const float *positions, int pointCount,
                                          const float *normals, const int *triangles, int triangleCount, char *error,
                                          int errorSize);
LUNE_PIPELINE_API int lune_abc_write_transform(void *archive, int object, const double *matrix, char *error,
                                               int errorSize);
LUNE_PIPELINE_API int lune_abc_add_camera(void *archive, const char *name, char *error, int errorSize);
LUNE_PIPELINE_API int lune_abc_write_camera(void *archive, int object, const double *matrix, double verticalFovDegrees,
                                            double aspect, double nearPlane, double farPlane, char *error,
                                            int errorSize);
LUNE_PIPELINE_API void lune_abc_close(void *archive);
