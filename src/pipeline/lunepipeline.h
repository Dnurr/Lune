#pragma once

// lune_pipeline: the production file formats Lune writes and reads through the reference libraries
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
#define LUNE_PIPELINE_VERSION 3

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

// --- Reading ---------------------------------------------------------------------------------

// A volume read from a .vdb file, as Lune draws it: the smoke and the temperature on one dense
// grid over the smoke grid's active voxels. Freed with lune_vdb_free().
struct LuneVdbVolume
{
    int nx, ny, nz;            // voxels (0 when the smoke grid has no active voxel)
    double indexToWorld[16];   // voxel (i, j, k) of the dense grid -> world, its center (layout as
                               // LunePipelineGrid::indexToWorld)
    int step;                  // the file's voxels per dense voxel along each axis (1: as in the
                               // file; more: averaged down to fit maxVoxels)
    int hasTemperature;
    float *values;             // nx * ny * nz * 2: smoke, temperature; x fastest, then y, then z
    char smokeGrid[64];        // the grids read ("" when none)
    char temperatureGrid[64];
    char grids[1024];          // every grid of the file, "name (type)" separated by ", "
};
// The smoke: the float grid named "density", else the first fog volume, else the first float
// grid. The temperature: "temperature", else "heat", else "flame" (float grids). Half grids
// (OpenVDB 13 and later) count as float grids. `maxVoxels`: the
// most dense voxels along the longest axis. Null and `error` on failure.
typedef LuneVdbVolume *(*LuneVdbReadFn)(const char *path, int maxVoxels, char *error, int errorSize);
typedef void (*LuneVdbFreeFn)(LuneVdbVolume *volume);

// An Alembic archive opened for reading (any thread, one at a time per reader).
enum LuneAbcKind
{
    LuneAbcKindOther = 0,
    LuneAbcKindMesh = 1,   // a polygon or subdivision mesh (subdivision read as its cage)
    LuneAbcKindCamera = 2,
};
struct LuneAbcObjectInfo
{
    char path[512];        // the object's full path in the archive, e.g. "/pyro/smoke_geo/mesh"
    char name[128];        // its name (the transform's above a shape, as Houdini and Blender show)
    int kind;              // LuneAbcKind
    int animatedTransform; // its world transform changes over time
    int animatedShape;     // meshes: the points (or the topology) change over time
};
// The archive's objects (meshes and cameras; transforms are folded into their world matrices),
// and its time range in seconds.
typedef void *(*LuneAbcReadOpenFn)(const char *path, char *error, int errorSize);
typedef int (*LuneAbcReadObjectCountFn)(void *reader);
typedef int (*LuneAbcReadObjectFn)(void *reader, int index, LuneAbcObjectInfo *info);
typedef void (*LuneAbcReadTimeRangeFn)(void *reader, double *startSeconds, double *endSeconds);
// Object `index`'s world transform at `seconds` (its transforms and their parents', layout as
// LunePipelineGrid::indexToWorld).
typedef int (*LuneAbcReadTransformFn)(void *reader, int index, double seconds, double *matrix, char *error,
                                      int errorSize);
// A mesh at `seconds`, in its object space, as triangles: a vertex per face corner (so split
// normals and UV seams stay), counter-clockwise front faces (Lune's), UVs with (0, 0) at the
// image's top-left (Lune's). Normals: the file's, else smooth ones from the faces. Freed with
// lune_abc_free_mesh().
struct LuneAbcMesh
{
    int vertexCount;
    float *positions; // 3 per vertex
    float *normals;   // 3 per vertex
    float *uvs;       // 2 per vertex, or null without UVs
    int triangleCount;
    int *triangles;   // 3 per triangle
};
typedef LuneAbcMesh *(*LuneAbcReadMeshFn)(void *reader, int index, double seconds, char *error, int errorSize);
typedef void (*LuneAbcFreeMeshFn)(LuneAbcMesh *mesh);
// A camera at `seconds`: its world transform (looking along -Z, +Y up), vertical field of view
// (degrees), aspect of its film back, clipping planes.
typedef int (*LuneAbcReadCameraFn)(void *reader, int index, double seconds, double *matrix, double *verticalFovDegrees,
                                   double *aspect, double *nearPlane, double *farPlane, char *error, int errorSize);
typedef void (*LuneAbcReadCloseFn)(void *reader);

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
LUNE_PIPELINE_API LuneVdbVolume *lune_vdb_read(const char *path, int maxVoxels, char *error, int errorSize);
LUNE_PIPELINE_API void lune_vdb_free(LuneVdbVolume *volume);
LUNE_PIPELINE_API void *lune_abc_read_open(const char *path, char *error, int errorSize);
LUNE_PIPELINE_API int lune_abc_read_object_count(void *reader);
LUNE_PIPELINE_API int lune_abc_read_object(void *reader, int index, LuneAbcObjectInfo *info);
LUNE_PIPELINE_API void lune_abc_read_time_range(void *reader, double *startSeconds, double *endSeconds);
LUNE_PIPELINE_API int lune_abc_read_transform(void *reader, int index, double seconds, double *matrix, char *error,
                                              int errorSize);
LUNE_PIPELINE_API LuneAbcMesh *lune_abc_read_mesh(void *reader, int index, double seconds, char *error, int errorSize);
LUNE_PIPELINE_API void lune_abc_free_mesh(LuneAbcMesh *mesh);
LUNE_PIPELINE_API int lune_abc_read_camera(void *reader, int index, double seconds, double *matrix,
                                           double *verticalFovDegrees, double *aspect, double *nearPlane,
                                           double *farPlane, char *error, int errorSize);
LUNE_PIPELINE_API void lune_abc_read_close(void *reader);
