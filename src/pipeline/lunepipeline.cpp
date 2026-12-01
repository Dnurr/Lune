// lune_pipeline: OpenVDB and Alembic behind a C interface (see lunepipeline.h).

#define LUNE_PIPELINE_BUILD
#include "lunepipeline.h"

#include <Alembic/Abc/ArchiveInfo.h>
#include <Alembic/AbcCoreFactory/All.h>
#include <Alembic/AbcCoreOgawa/All.h>
#include <Alembic/AbcGeom/All.h>
#include <Alembic/Util/Config.h>
#include <openvdb/io/File.h>
#include <openvdb/openvdb.h>
#include <openvdb/tools/Interpolation.h>
#include <openvdb/version.h>

#include <algorithm>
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

// --- Reading: OpenVDB ---

namespace
{
void copyName(char *out, size_t size, const std::string &name)
{
    const size_t n = std::min(name.size(), size - 1);
    std::memcpy(out, name.data(), n);
    out[n] = '\0';
}

// A scalar grid Lune reads: float, or half (OpenVDB 13's HalfGrid, file version 225, which
// Houdini can write to halve a cache), turned into float on reading.
bool isScalarGrid(const openvdb::GridBase &g)
{
#if OPENVDB_LIBRARY_MAJOR_VERSION_NUMBER >= 13
    if (g.isType<openvdb::HalfGrid>())
        return true;
#endif
    return g.isType<openvdb::FloatGrid>();
}

openvdb::FloatGrid::Ptr asFloatGrid(const openvdb::GridBase::Ptr &g)
{
    if (openvdb::FloatGrid::Ptr f = openvdb::gridPtrCast<openvdb::FloatGrid>(g))
        return f;
#if OPENVDB_LIBRARY_MAJOR_VERSION_NUMBER >= 13
    if (const openvdb::HalfGrid::Ptr h = openvdb::gridPtrCast<openvdb::HalfGrid>(g)) {
        openvdb::FloatGrid::Ptr f = openvdb::FloatGrid::create(float(h->background()));
        f->setTransform(h->transform().copy());
        f->setGridClass(h->getGridClass());
        f->setName(h->getName());
        openvdb::FloatGrid::Accessor acc = f->getAccessor();
        for (auto it = h->cbeginValueOn(); it; ++it) {
            if (it.isVoxelValue())
                acc.setValue(it.getCoord(), float(*it));
            else
                f->tree().addTile(it.getLevel(), it.getCoord(), float(*it), true);
        }
        return f;
    }
#endif
    throw std::runtime_error("the grid \"" + g->getName() + "\" isn't a float or half grid");
}

// Adds every active value of `grid` inside `box` (index space) into `out` (component `c` of 2),
// voxel v of the box landing in dense voxel (v - box.min) / step.
void accumulate(const openvdb::FloatGrid &grid, const openvdb::CoordBBox &box, int step, int nx, int ny, int nz,
                int c, std::vector<float> &out)
{
    auto add = [&](const openvdb::Coord &v, float value) {
        const int i = (v.x() - box.min().x()) / step, j = (v.y() - box.min().y()) / step,
                  k = (v.z() - box.min().z()) / step;
        if (v.x() < box.min().x() || v.y() < box.min().y() || v.z() < box.min().z() || i >= nx || j >= ny || k >= nz)
            return;
        out[((size_t(k) * size_t(ny) + size_t(j)) * size_t(nx) + size_t(i)) * 2 + size_t(c)] += value;
    };
    for (auto it = grid.cbeginValueOn(); it; ++it) {
        if (it.isVoxelValue()) {
            add(it.getCoord(), *it);
            continue;
        }
        openvdb::CoordBBox tile;
        it.getBoundingBox(tile);
        tile.intersect(box);
        if (tile.empty())
            continue;
        for (auto v = tile.begin(); v; ++v)
            add(*v, *it);
    }
}
} // namespace

LuneVdbVolume *lune_vdb_read(const char *path, int maxVoxels, char *error, int errorSize)
{
    try {
        initializeOpenVdb();
        openvdb::io::File file(nativePath(path));
        file.open(false); // no delayed loading: the file is read once
        auto out = std::make_unique<LuneVdbVolume>();
        std::memset(out.get(), 0, sizeof(LuneVdbVolume));
        out->step = 1;

        // Which grids: by name first, by class and type after.
        const openvdb::GridPtrVecPtr metas = file.readAllGridMetadata();
        std::string list, smokeName, fogName, firstFloat;
        for (const openvdb::GridBase::Ptr &g : *metas) {
            list += (list.empty() ? "" : ", ") + g->getName() + " (" + g->valueType() + ")";
            if (!isScalarGrid(*g))
                continue;
            if (g->getName() == "density" && smokeName.empty())
                smokeName = g->getName();
            if (g->getGridClass() == openvdb::GRID_FOG_VOLUME && fogName.empty())
                fogName = g->getName();
            if (firstFloat.empty())
                firstFloat = g->getName();
        }
        copyName(out->grids, sizeof(out->grids), list);
        if (smokeName.empty())
            smokeName = !fogName.empty() ? fogName : firstFloat;
        if (smokeName.empty())
            throw std::runtime_error("no float or half grid in the file (grids: " + (list.empty() ? std::string("none") : list) + ")");
        std::string heatName;
        for (const char *candidate : { "temperature", "heat", "flame" }) {
            for (const openvdb::GridBase::Ptr &g : *metas)
                if (heatName.empty() && g->getName() == candidate && isScalarGrid(*g))
                    heatName = candidate;
        }
        copyName(out->smokeGrid, sizeof(out->smokeGrid), smokeName);
        copyName(out->temperatureGrid, sizeof(out->temperatureGrid), heatName);

        const openvdb::FloatGrid::Ptr smoke = asFloatGrid(file.readGrid(smokeName));
        const openvdb::FloatGrid::Ptr heat = heatName.empty() ? nullptr : asFloatGrid(file.readGrid(heatName));
        file.close();
        if (!smoke->transform().isLinear())
            throw std::runtime_error("the grid \"" + smokeName + "\" has a frustum (non-linear) transform");

        const openvdb::CoordBBox box = smoke->evalActiveVoxelBoundingBox();
        if (box.empty())
            return out.release(); // nothing there this frame
        const openvdb::Coord dim = box.dim();
        const int limit = std::max(1, maxVoxels);
        const int longest = std::max(dim.x(), std::max(dim.y(), dim.z()));
        const int step = std::max(1, (longest + limit - 1) / limit);
        const int nx = (dim.x() + step - 1) / step, ny = (dim.y() + step - 1) / step, nz = (dim.z() + step - 1) / step;
        std::vector<float> values(size_t(nx) * size_t(ny) * size_t(nz) * 2, 0.0f);

        accumulate(*smoke, box, step, nx, ny, nz, 0, values);
        const bool sameGrid = heat && heat->transform() == smoke->transform();
        if (sameGrid)
            accumulate(*heat, box, step, nx, ny, nz, 1, values);
        const float average = 1.0f / float(step * step * step);
        if (step > 1)
            for (float &v : values)
                v *= average;

        // Dense voxel (a, b, c) covers the file's voxels box.min + step * (a, b, c) and the step - 1
        // after; its center: box.min + step * (a, b, c) + (step - 1) / 2, in the file's index space.
        const openvdb::math::Mat4d m = smoke->transform().baseMap()->getAffineMap()->getMat4(); // row vectors
        const double offset[3] = { box.min().x() + 0.5 * (step - 1), box.min().y() + 0.5 * (step - 1),
                                   box.min().z() + 0.5 * (step - 1) };
        for (int r = 0; r < 3; ++r) {
            double t = m[3][r];
            for (int c = 0; c < 3; ++c) {
                out->indexToWorld[r * 4 + c] = m[c][r] * step;
                t += m[c][r] * offset[c];
            }
            out->indexToWorld[r * 4 + 3] = t;
        }
        out->indexToWorld[15] = 1.0;

        if (heat && !sameGrid) {
            // On another voxel grid: sampled (trilinear) at each dense voxel's center.
            openvdb::tools::GridSampler<openvdb::FloatGrid, openvdb::tools::BoxSampler> sampler(*heat);
            const double *w = out->indexToWorld;
            for (int k = 0; k < nz; ++k)
                for (int j = 0; j < ny; ++j)
                    for (int i = 0; i < nx; ++i) {
                        const openvdb::Vec3d p(w[0] * i + w[1] * j + w[2] * k + w[3], w[4] * i + w[5] * j + w[6] * k + w[7],
                                               w[8] * i + w[9] * j + w[10] * k + w[11]);
                        values[((size_t(k) * size_t(ny) + size_t(j)) * size_t(nx) + size_t(i)) * 2 + 1] = sampler.wsSample(p);
                    }
        }
        out->nx = nx;
        out->ny = ny;
        out->nz = nz;
        out->step = step;
        out->hasTemperature = heat ? 1 : 0;
        out->values = new float[values.size()];
        std::memcpy(out->values, values.data(), values.size() * sizeof(float));
        return out.release();
    } catch (const std::exception &e) {
        setError(error, errorSize, std::string("OpenVDB: ") + e.what());
    } catch (...) {
        setError(error, errorSize, "OpenVDB: unknown error");
    }
    return nullptr;
}

void lune_vdb_free(LuneVdbVolume *volume)
{
    if (!volume)
        return;
    delete[] volume->values;
    delete volume;
}

// --- Reading: Alembic ---

namespace
{
struct AbcReadObject
{
    Abc::IObject object;
    LuneAbcObjectInfo info;
};

struct AbcReader
{
    Abc::IArchive archive;
    std::vector<AbcReadObject> objects;
    double start = 0.0, end = 0.0;
};

void collect(AbcReader &r, const Abc::IObject &object)
{
    for (size_t i = 0; i < object.getNumChildren(); ++i) {
        const Abc::IObject child = object.getChild(i);
        const Abc::MetaData &md = child.getMetaData();
        int kind = LuneAbcKindOther;
        if (AbcGeom::IPolyMesh::matches(md) || AbcGeom::ISubD::matches(md))
            kind = LuneAbcKindMesh;
        else if (AbcGeom::ICamera::matches(md))
            kind = LuneAbcKindCamera;
        if (kind != LuneAbcKindOther) {
            AbcReadObject o;
            std::memset(&o.info, 0, sizeof(o.info));
            o.object = child;
            o.info.kind = kind;
            copyName(o.info.path, sizeof(o.info.path), child.getFullName());
            // A shape takes its transform's name (as Houdini and Blender show it).
            const bool underXform = AbcGeom::IXform::matches(object.getMetaData());
            copyName(o.info.name, sizeof(o.info.name), underXform ? object.getName() : child.getName());
            for (Abc::IObject p = object; p.valid(); p = p.getParent()) {
                if (AbcGeom::IXform::matches(p.getMetaData())) {
                    AbcGeom::IXform x(p, Abc::kWrapExisting);
                    if (!x.getSchema().isConstant())
                        o.info.animatedTransform = 1;
                }
            }
            if (AbcGeom::IPolyMesh::matches(md))
                o.info.animatedShape = AbcGeom::IPolyMesh(child, Abc::kWrapExisting).getSchema().isConstant() ? 0 : 1;
            else if (AbcGeom::ISubD::matches(md))
                o.info.animatedShape = AbcGeom::ISubD(child, Abc::kWrapExisting).getSchema().isConstant() ? 0 : 1;
            r.objects.push_back(o);
        }
        collect(r, child);
    }
}

// The world matrix (Imath, row vectors) of the transforms above `object` at `seconds`.
Imath::M44d worldAbove(const Abc::IObject &object, double seconds)
{
    Imath::M44d world; // identity
    const Abc::ISampleSelector sel(seconds);
    for (Abc::IObject p = object.getParent(); p.valid(); p = p.getParent()) {
        if (!AbcGeom::IXform::matches(p.getMetaData()))
            continue;
        AbcGeom::IXform x(p, Abc::kWrapExisting);
        AbcGeom::XformSample sample;
        x.getSchema().get(sample, sel);
        world = world * sample.getMatrix(); // the child's first (row vectors: child * parent)
        if (!sample.getInheritsXforms())
            break;
    }
    return world;
}

void toColumnVectors(const Imath::M44d &m, double *out)
{
    for (int r = 0; r < 4; ++r)
        for (int c = 0; c < 4; ++c)
            out[r * 4 + c] = m[c][r];
}

const AbcReadObject &readObject(void *reader, int index)
{
    auto *r = static_cast<AbcReader *>(reader);
    if (!r || index < 0 || index >= int(r->objects.size()))
        throw std::runtime_error("no such object");
    return r->objects[size_t(index)];
}

// Where a value of a geometry parameter is for a face corner: per corner (face-varying), per
// point (vertex, varying) or per face (uniform); -1 when its scope or count doesn't fit.
long long scoped(AbcGeom::GeometryScope scope, size_t count, size_t corner, size_t point, size_t face, size_t corners,
                 size_t points, size_t faces)
{
    if (scope == AbcGeom::kFacevaryingScope && count >= corners)
        return (long long)corner;
    if ((scope == AbcGeom::kVertexScope || scope == AbcGeom::kVaryingScope) && count >= points)
        return (long long)point;
    if (scope == AbcGeom::kUniformScope && count >= faces)
        return (long long)face;
    return -1;
}
} // namespace

void *lune_abc_read_open(const char *path, char *error, int errorSize)
{
    try {
        auto r = std::make_unique<AbcReader>();
        AbcCoreFactory::IFactory factory;
        factory.setPolicy(Abc::ErrorHandler::kThrowPolicy);
        r->archive = factory.getArchive(nativePath(path));
        if (!r->archive.valid())
            throw std::runtime_error("not an Alembic archive");
        collect(*r, r->archive.getTop());
        Abc::GetArchiveStartAndEndTime(r->archive, r->start, r->end);
        if (r->start > r->end)
            r->start = r->end = 0.0; // no samples over time: a static archive
        return r.release();
    } catch (const std::exception &e) {
        setError(error, errorSize, std::string("Alembic: ") + e.what());
    } catch (...) {
        setError(error, errorSize, "Alembic: unknown error");
    }
    return nullptr;
}

int lune_abc_read_object_count(void *reader)
{
    return reader ? int(static_cast<AbcReader *>(reader)->objects.size()) : 0;
}

int lune_abc_read_object(void *reader, int index, LuneAbcObjectInfo *info)
{
    try {
        *info = readObject(reader, index).info;
        return 1;
    } catch (...) {
    }
    return 0;
}

void lune_abc_read_time_range(void *reader, double *startSeconds, double *endSeconds)
{
    auto *r = static_cast<AbcReader *>(reader);
    *startSeconds = r ? r->start : 0.0;
    *endSeconds = r ? r->end : 0.0;
}

int lune_abc_read_transform(void *reader, int index, double seconds, double *matrix, char *error, int errorSize)
{
    try {
        toColumnVectors(worldAbove(readObject(reader, index).object, seconds), matrix);
        return 1;
    } catch (const std::exception &e) {
        setError(error, errorSize, std::string("Alembic: ") + e.what());
    } catch (...) {
        setError(error, errorSize, "Alembic: unknown error");
    }
    return 0;
}

LuneAbcMesh *lune_abc_read_mesh(void *reader, int index, double seconds, char *error, int errorSize)
{
    try {
        const AbcReadObject &o = readObject(reader, index);
        const Abc::ISampleSelector sel(seconds);
        Abc::P3fArraySamplePtr points;
        Abc::Int32ArraySamplePtr faceIndices, faceCounts;
        AbcGeom::IN3fGeomParam normalParam;
        AbcGeom::IV2fGeomParam uvParam;
        if (AbcGeom::IPolyMesh::matches(o.object.getMetaData())) {
            AbcGeom::IPolyMeshSchema schema = AbcGeom::IPolyMesh(o.object, Abc::kWrapExisting).getSchema();
            AbcGeom::IPolyMeshSchema::Sample sample;
            schema.get(sample, sel);
            points = sample.getPositions();
            faceIndices = sample.getFaceIndices();
            faceCounts = sample.getFaceCounts();
            normalParam = schema.getNormalsParam();
            uvParam = schema.getUVsParam();
        } else if (AbcGeom::ISubD::matches(o.object.getMetaData())) {
            AbcGeom::ISubDSchema schema = AbcGeom::ISubD(o.object, Abc::kWrapExisting).getSchema();
            AbcGeom::ISubDSchema::Sample sample;
            schema.get(sample, sel);
            points = sample.getPositions();
            faceIndices = sample.getFaceIndices();
            faceCounts = sample.getFaceCounts();
            uvParam = schema.getUVsParam();
        } else {
            throw std::runtime_error(std::string(o.info.path) + " is not a mesh");
        }
        const size_t pointCount = points ? points->size() : 0;
        const size_t faces = faceCounts ? faceCounts->size() : 0;
        size_t corners = 0, triangles = 0;
        for (size_t f = 0; f < faces; ++f) {
            const int n = (*faceCounts)[f];
            corners += size_t(std::max(n, 0));
            triangles += size_t(std::max(n - 2, 0));
        }
        if (corners > 0 && (!faceIndices || faceIndices->size() < corners))
            throw std::runtime_error(std::string(o.info.path) + ": the face indices don't match the face counts");

        AbcGeom::N3fArraySamplePtr normals;
        AbcGeom::GeometryScope normalScope = AbcGeom::kUnknownScope;
        if (normalParam.valid()) {
            const AbcGeom::IN3fGeomParam::Sample ns = normalParam.getExpandedValue(sel);
            normals = ns.getVals();
            normalScope = normalParam.getScope();
        }
        AbcGeom::V2fArraySamplePtr uvs;
        AbcGeom::GeometryScope uvScope = AbcGeom::kUnknownScope;
        if (uvParam.valid()) {
            const AbcGeom::IV2fGeomParam::Sample us = uvParam.getExpandedValue(sel);
            uvs = us.getVals();
            uvScope = uvParam.getScope();
        }

        std::vector<float> pos(corners * 3), nor(corners * 3, 0.0f), uv;
        std::vector<int> tri;
        tri.reserve(triangles * 3);
        bool haveNormals = normals != nullptr, haveUvs = uvs != nullptr;
        if (haveUvs)
            uv.resize(corners * 2);
        size_t corner = 0;
        for (size_t f = 0; f < faces; ++f) {
            const int n = std::max((*faceCounts)[f], 0);
            for (int c = 0; c < n; ++c) {
                const size_t k = corner + size_t(c);
                const int32_t point = (*faceIndices)[k];
                if (point < 0 || size_t(point) >= pointCount)
                    throw std::runtime_error(std::string(o.info.path) + ": a face index is out of range");
                const Imath::V3f &p = (*points)[size_t(point)];
                pos[k * 3 + 0] = p.x;
                pos[k * 3 + 1] = p.y;
                pos[k * 3 + 2] = p.z;
                if (haveNormals) {
                    const long long i = scoped(normalScope, normals->size(), k, size_t(point), f, corners, pointCount, faces);
                    if (i < 0) {
                        haveNormals = false;
                    } else {
                        const Imath::V3f &nv = (*normals)[size_t(i)];
                        nor[k * 3 + 0] = nv.x;
                        nor[k * 3 + 1] = nv.y;
                        nor[k * 3 + 2] = nv.z;
                    }
                }
                if (haveUvs) {
                    const long long i = scoped(uvScope, uvs->size(), k, size_t(point), f, corners, pointCount, faces);
                    if (i < 0) {
                        haveUvs = false;
                    } else {
                        const Imath::V2f &t = (*uvs)[size_t(i)];
                        uv[k * 2 + 0] = t.x;
                        uv[k * 2 + 1] = 1.0f - t.y; // Alembic's v grows up the image, Lune's down
                    }
                }
            }
            // Alembic winds front faces clockwise: a fan from the first corner, reversed.
            for (int c = 1; c + 1 < n; ++c) {
                tri.push_back(int(corner));
                tri.push_back(int(corner) + c + 1);
                tri.push_back(int(corner) + c);
            }
            corner += size_t(n);
        }
        if (!haveNormals) {
            // Smooth normals per point: the faces around it, weighted by their area.
            std::vector<Imath::V3f> sum(pointCount, Imath::V3f(0.0f));
            for (size_t t = 0; t + 2 < tri.size(); t += 3) {
                const size_t a = size_t(tri[t]), b = size_t(tri[t + 1]), c = size_t(tri[t + 2]);
                const Imath::V3f pa(pos[a * 3], pos[a * 3 + 1], pos[a * 3 + 2]);
                const Imath::V3f pb(pos[b * 3], pos[b * 3 + 1], pos[b * 3 + 2]);
                const Imath::V3f pc(pos[c * 3], pos[c * 3 + 1], pos[c * 3 + 2]);
                const Imath::V3f face = (pb - pa).cross(pc - pa); // counter-clockwise: outward
                for (size_t k : { a, b, c })
                    sum[size_t((*faceIndices)[k])] += face;
            }
            for (size_t k = 0; k < corners; ++k) {
                Imath::V3f nv = sum[size_t((*faceIndices)[k])];
                const float len = nv.length();
                nv = len > 0.0f ? nv / len : Imath::V3f(0.0f, 1.0f, 0.0f);
                nor[k * 3 + 0] = nv.x;
                nor[k * 3 + 1] = nv.y;
                nor[k * 3 + 2] = nv.z;
            }
        }
        auto out = std::make_unique<LuneAbcMesh>();
        std::memset(out.get(), 0, sizeof(LuneAbcMesh));
        out->vertexCount = int(corners);
        out->triangleCount = int(tri.size() / 3);
        out->positions = new float[pos.size() + 1];
        std::memcpy(out->positions, pos.data(), pos.size() * sizeof(float));
        out->normals = new float[nor.size() + 1];
        std::memcpy(out->normals, nor.data(), nor.size() * sizeof(float));
        if (haveUvs) {
            out->uvs = new float[uv.size() + 1];
            std::memcpy(out->uvs, uv.data(), uv.size() * sizeof(float));
        }
        out->triangles = new int[tri.size() + 1];
        std::memcpy(out->triangles, tri.data(), tri.size() * sizeof(int));
        return out.release();
    } catch (const std::exception &e) {
        setError(error, errorSize, std::string("Alembic: ") + e.what());
    } catch (...) {
        setError(error, errorSize, "Alembic: unknown error");
    }
    return nullptr;
}

void lune_abc_free_mesh(LuneAbcMesh *mesh)
{
    if (!mesh)
        return;
    delete[] mesh->positions;
    delete[] mesh->normals;
    delete[] mesh->uvs;
    delete[] mesh->triangles;
    delete mesh;
}

int lune_abc_read_camera(void *reader, int index, double seconds, double *matrix, double *verticalFovDegrees,
                         double *aspect, double *nearPlane, double *farPlane, char *error, int errorSize)
{
    try {
        const AbcReadObject &o = readObject(reader, index);
        if (!AbcGeom::ICamera::matches(o.object.getMetaData()))
            throw std::runtime_error(std::string(o.info.path) + " is not a camera");
        AbcGeom::CameraSample sample;
        AbcGeom::ICamera(o.object, Abc::kWrapExisting).getSchema().get(sample, Abc::ISampleSelector(seconds));
        toColumnVectors(worldAbove(o.object, seconds), matrix);
        // Apertures in cm, the focal length in mm.
        const double vertical = sample.getVerticalAperture(), horizontal = sample.getHorizontalAperture();
        const double focal = std::max(1e-6, sample.getFocalLength());
        *verticalFovDegrees = 2.0 * std::atan(vertical * 10.0 * 0.5 / focal) * 180.0 / 3.14159265358979323846;
        *aspect = vertical > 0.0 ? horizontal / vertical : 1.0;
        *nearPlane = sample.getNearClippingPlane();
        *farPlane = sample.getFarClippingPlane();
        return 1;
    } catch (const std::exception &e) {
        setError(error, errorSize, std::string("Alembic: ") + e.what());
    } catch (...) {
        setError(error, errorSize, "Alembic: unknown error");
    }
    return 0;
}

void lune_abc_read_close(void *reader)
{
    try {
        delete static_cast<AbcReader *>(reader);
    } catch (...) {
    }
}
