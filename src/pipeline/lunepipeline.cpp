// lune_pipeline: OpenVDB and Alembic behind a C interface (see lunepipeline.h).

#define LUNE_PIPELINE_BUILD
#include "lunepipeline.h"

#include <Alembic/AbcCoreOgawa/All.h>
#include <Alembic/AbcGeom/All.h>
#include <Alembic/Util/Config.h>
#include <openvdb/io/File.h>
#include <openvdb/openvdb.h>
#include <openvdb/version.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace
{
void setError(char *error, int errorSize, const std::string &message)
{
    if (!error || errorSize <= 0)
        return;
    const size_t n = std::min(message.size(), size_t(errorSize - 1));
    std::memcpy(error, message.data(), n);
    error[n] = '\0';
}

// UTF-8 path -> the narrow one the libraries open files with (the ANSI code page on Windows;
// a character it lacks throws, reported as the error).
std::string nativePath(const char *utf8)
{
    const std::filesystem::path p = std::filesystem::u8path(utf8);
    return p.string();
}

// Our matrix (column vectors, row-major) -> OpenVDB's / Imath's (row vectors: the transpose).
template<typename M> M rowVectorMatrix(const double *m)
{
    M out;
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            out[r][c] = m[c * 4 + r];
    return out;
}

void initializeOpenVdb()
{
    static std::once_flag once;
    std::call_once(once, [] { openvdb::initialize(); });
}

openvdb::GridBase::Ptr makeGrid(const LunePipelineGrid &g)
{
    using openvdb::Coord;
    const openvdb::math::Mat4d m = rowVectorMatrix<openvdb::math::Mat4d>(g.indexToWorld);
    const openvdb::math::Transform::Ptr transform = openvdb::math::Transform::createLinearTransform(m);
    const size_t nx = size_t(g.nx), ny = size_t(g.ny);
    openvdb::GridBase::Ptr base;
    if (g.components == 1) {
        openvdb::FloatGrid::Ptr grid = openvdb::FloatGrid::create(0.0f);
        openvdb::FloatGrid::Accessor a = grid->getAccessor();
        for (int k = 0; k < g.nz; ++k)
            for (int j = 0; j < g.ny; ++j)
                for (int i = 0; i < g.nx; ++i) {
                    const float v = g.values[(size_t(k) * ny + size_t(j)) * nx + size_t(i)];
                    if (std::fabs(v) > g.tolerance)
                        a.setValue(Coord(i, j, k), v);
                }
        grid->setGridClass(g.fogVolume ? openvdb::GRID_FOG_VOLUME : openvdb::GRID_UNKNOWN);
        base = grid;
    } else if (g.components == 3) {
        openvdb::Vec3SGrid::Ptr grid = openvdb::Vec3SGrid::create(openvdb::Vec3s(0.0f));
        openvdb::Vec3SGrid::Accessor a = grid->getAccessor();
        const float tolerance2 = g.tolerance * g.tolerance;
        for (int k = 0; k < g.nz; ++k)
            for (int j = 0; j < g.ny; ++j)
                for (int i = 0; i < g.nx; ++i) {
                    const float *v = g.values + ((size_t(k) * ny + size_t(j)) * nx + size_t(i)) * 3;
                    if (v[0] * v[0] + v[1] * v[1] + v[2] * v[2] > tolerance2)
                        a.setValue(Coord(i, j, k), openvdb::Vec3s(v[0], v[1], v[2]));
                }
        grid->setVectorType(openvdb::VEC_CONTRAVARIANT_RELATIVE);
        grid->setIsInWorldSpace(g.worldSpaceVectors != 0);
        base = grid;
    } else {
        throw std::runtime_error("a grid needs 1 or 3 components");
    }
    base->setName(g.name ? g.name : "");
    base->setTransform(transform);
    return base;
}

// --- Alembic ---

using namespace Alembic;

struct AbcObject
{
    AbcGeom::OXform xform;
    AbcGeom::OPolyMesh mesh;     // a mesh object's
    AbcGeom::OCamera camera;     // a camera object's
    bool meshWritten = false;
};

struct AbcArchive
{
    Abc::OArchive archive;
    uint32_t timeSampling = 0;
    std::vector<std::unique_ptr<AbcObject>> objects;
};
} // namespace

int lune_pipeline_version(void)
{
    return LUNE_PIPELINE_VERSION;
}

const char *lune_pipeline_libraries(void)
{
    static const std::string text = std::string("OpenVDB ") + openvdb::getLibraryVersionString() + ", Alembic "
                                    + std::to_string((ALEMBIC_LIBRARY_VERSION) / 10000) + "."
                                    + std::to_string((ALEMBIC_LIBRARY_VERSION) / 100 % 100) + "."
                                    + std::to_string((ALEMBIC_LIBRARY_VERSION) % 100);
    return text.c_str();
}

int lune_vdb_write(const char *path, const LunePipelineGrid *grids, int count, char *error, int errorSize)
{
    try {
        initializeOpenVdb();
        openvdb::GridPtrVec out;
        for (int i = 0; i < count; ++i)
            out.push_back(makeGrid(grids[i]));
        openvdb::io::File file(nativePath(path));
        file.setCompression(openvdb::io::COMPRESS_ACTIVE_MASK | openvdb::io::COMPRESS_BLOSC);
        openvdb::MetaMap meta;
        meta.insertMeta("creator", openvdb::StringMetadata("Lune"));
        file.write(out, meta);
        file.close();
        return 1;
    } catch (const std::exception &e) {
        setError(error, errorSize, std::string("OpenVDB: ") + e.what());
    } catch (...) {
        setError(error, errorSize, "OpenVDB: unknown error");
    }
    return 0;
}

void *lune_abc_open(const char *path, double framesPerSecond, double startSeconds, char *error, int errorSize)
{
    try {
        auto a = std::make_unique<AbcArchive>();
        // With the application's name, which abcls / Houdini show as the file's writer.
        a->archive = Abc::CreateArchiveWithInfo(AbcCoreOgawa::WriteArchive(), nativePath(path), "Lune", "",
                                                Abc::ErrorHandler::kThrowPolicy);
        const AbcCoreAbstract::TimeSampling sampling(1.0 / framesPerSecond, startSeconds);
        a->timeSampling = a->archive.addTimeSampling(sampling);
        return a.release();
    } catch (const std::exception &e) {
        setError(error, errorSize, std::string("Alembic: ") + e.what());
    } catch (...) {
        setError(error, errorSize, "Alembic: unknown error");
    }
    return nullptr;
}

int lune_abc_add_object(void *archive, const char *name, char *error, int errorSize)
{
    try {
        auto *a = static_cast<AbcArchive *>(archive);
        auto o = std::make_unique<AbcObject>();
        o->xform = AbcGeom::OXform(a->archive.getTop(), name, a->timeSampling);
        o->mesh = AbcGeom::OPolyMesh(o->xform, std::string(name) + "Shape", a->timeSampling);
        a->objects.push_back(std::move(o));
        return int(a->objects.size()) - 1;
    } catch (const std::exception &e) {
        setError(error, errorSize, std::string("Alembic: ") + e.what());
    } catch (...) {
        setError(error, errorSize, "Alembic: unknown error");
    }
    return -1;
}

int lune_abc_write_mesh(void *archive, int object, const float *positions, int pointCount, const float *normals,
                        const int *triangles, int triangleCount, char *error, int errorSize)
{
    try {
        auto *a = static_cast<AbcArchive *>(archive);
        AbcObject &o = *a->objects.at(size_t(object));
        // Alembic winds front faces clockwise: each triangle reversed.
        std::vector<int32_t> indices(size_t(triangleCount) * 3);
        for (int t = 0; t < triangleCount; ++t) {
            indices[size_t(t) * 3 + 0] = triangles[t * 3 + 0];
            indices[size_t(t) * 3 + 1] = triangles[t * 3 + 2];
            indices[size_t(t) * 3 + 2] = triangles[t * 3 + 1];
        }
        const std::vector<int32_t> counts(size_t(triangleCount), 3);
        const AbcGeom::V3fArraySample points(reinterpret_cast<const Imath::V3f *>(positions), size_t(pointCount));
        AbcGeom::OPolyMeshSchema::Sample sample(points, AbcGeom::Int32ArraySample(indices),
                                                AbcGeom::Int32ArraySample(counts));
        if (normals) {
            // Per point (Houdini and Blender read the vertex scope as point normals).
            sample.setNormals(AbcGeom::ON3fGeomParam::Sample(
                AbcGeom::N3fArraySample(reinterpret_cast<const Imath::V3f *>(normals), size_t(pointCount)),
                AbcGeom::kVertexScope));
        }
        o.mesh.getSchema().set(sample);
        o.meshWritten = true;
        return 1;
    } catch (const std::exception &e) {
        setError(error, errorSize, std::string("Alembic: ") + e.what());
    } catch (...) {
        setError(error, errorSize, "Alembic: unknown error");
    }
    return 0;
}

int lune_abc_write_transform(void *archive, int object, const double *matrix, char *error, int errorSize)
{
    try {
        auto *a = static_cast<AbcArchive *>(archive);
        AbcObject &o = *a->objects.at(size_t(object));
        AbcGeom::XformSample sample;
        sample.setMatrix(rowVectorMatrix<Imath::M44d>(matrix));
        o.xform.getSchema().set(sample);
        return 1;
    } catch (const std::exception &e) {
        setError(error, errorSize, std::string("Alembic: ") + e.what());
    } catch (...) {
        setError(error, errorSize, "Alembic: unknown error");
    }
    return 0;
}

int lune_abc_add_camera(void *archive, const char *name, char *error, int errorSize)
{
    try {
        auto *a = static_cast<AbcArchive *>(archive);
        auto o = std::make_unique<AbcObject>();
        o->xform = AbcGeom::OXform(a->archive.getTop(), name, a->timeSampling);
        o->camera = AbcGeom::OCamera(o->xform, std::string(name) + "Shape", a->timeSampling);
        a->objects.push_back(std::move(o));
        return int(a->objects.size()) - 1;
    } catch (const std::exception &e) {
        setError(error, errorSize, std::string("Alembic: ") + e.what());
    } catch (...) {
        setError(error, errorSize, "Alembic: unknown error");
    }
    return -1;
}

int lune_abc_write_camera(void *archive, int object, const double *matrix, double verticalFovDegrees, double aspect,
                          double nearPlane, double farPlane, char *error, int errorSize)
{
    try {
        auto *a = static_cast<AbcArchive *>(archive);
        AbcObject &o = *a->objects.at(size_t(object));
        AbcGeom::XformSample xform;
        xform.setMatrix(rowVectorMatrix<Imath::M44d>(matrix));
        o.xform.getSchema().set(xform);
        // Alembic describes the lens as a film back (apertures in cm) and a focal length (mm):
        // a 35 mm-style back 2.4 cm high, the focal length that gives the vertical field of view.
        const double verticalAperture = 2.4;
        const double halfAngle = verticalFovDegrees * 0.5 * 3.14159265358979323846 / 180.0;
        AbcGeom::CameraSample camera;
        camera.setVerticalAperture(verticalAperture);
        camera.setHorizontalAperture(verticalAperture * aspect);
        camera.setFocalLength(verticalAperture * 10.0 * 0.5 / std::tan(halfAngle));
        camera.setNearClippingPlane(nearPlane);
        camera.setFarClippingPlane(farPlane);
        o.camera.getSchema().set(camera);
        return 1;
    } catch (const std::exception &e) {
        setError(error, errorSize, std::string("Alembic: ") + e.what());
    } catch (...) {
        setError(error, errorSize, "Alembic: unknown error");
    }
    return 0;
}

void lune_abc_close(void *archive)
{
    try {
        delete static_cast<AbcArchive *>(archive); // the destructors finish the file
    } catch (...) {
    }
}
