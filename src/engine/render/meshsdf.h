#pragma once

#include <memory>
#include <vector>

#include "engine/scene/mesh.h"

// Signed distance fields of meshes, for particle collisions (Collider components,
// engine/render/particles.h).
//
// A field is a grid of distances in the mesh's own space, at the corners of cubic voxels:
// `resolution` voxels along the mesh's longest side, plus a border of Padding voxels all
// around (room for the particles' thickness, and for flat meshes: a plane gets 2 x Padding
// voxels across). Negative = inside. Values in between are interpolated trilinearly.
//
// Each grid point gets the distance to the nearest triangle (a BVH of the mesh, searched
// nearest first); its sign comes from that triangle's facing: inside when the point is behind
// it. Where several triangles are about as near (an edge, a corner), the one the point faces
// most squarely decides, which keeps the sign right around the edges of closed meshes. Open
// meshes (a plane) are solid behind their faces, near them.
//
// Made on the CPU, on every core, once per mesh and resolution: fields are kept, process-wide,
// while their mesh exists.
namespace MeshSdf
{
constexpr int Padding = 4;

struct Grid
{
    float origin[3] = {};  // the position (mesh space) of grid point (0, 0, 0)
    float voxel = 1.0f;    // the spacing of the grid points (mesh space)
    int size[3] = {};      // grid points per axis
    std::vector<float> distance; // size[0] * size[1] * size[2], x fastest, then y, then z

    float at(int x, int y, int z) const { return distance[(size_t(z) * size_t(size[1]) + size_t(y)) * size_t(size[0]) + size_t(x)]; }
    // Trilinear, at a point of mesh space; outside the grid, clamped to its border.
    float sample(float x, float y, float z) const;
};

// The field of `mesh` at `resolution` (8..256), made now if it isn't kept already. Null for a
// mesh without triangles.
std::shared_ptr<const Grid> get(const MeshPtr &mesh, int resolution);

// Made from scratch (no cache): for tests.
std::shared_ptr<const Grid> build(const Mesh &mesh, int resolution);
} // namespace MeshSdf
