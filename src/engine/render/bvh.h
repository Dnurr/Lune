#pragma once

#include <cstdint>
#include <vector>

// A bounding volume hierarchy over triangles, built on the CPU (surface area heuristic, binned)
// and laid out for the GPU: the bottom level of Lune's ray tracing (RayScene), one per mesh
// range, in the mesh's own space. Plain C++: no Qt, so it can be built and tested on its own.
//
// Layout (what the shaders read, std430 = 16-byte aligned vec4s):
//   Node      vec4 lo, vec4 hi: the box (xyz). lo.w = first child (interior: the two children
//             are lo.w and lo.w + 1) or first triangle (leaf), hi.w = triangle count (0 =
//             interior), both as float bits of an int (floatBitsToInt in GLSL).
//   Vertex    vec4 position (w 1), vec4 normal (w 0)
//   Triangle  uvec4: three vertex indices, w unused
// Indices are local to the BVH (node 0 is the root; triangles and vertices start at 0): the
// RayScene adds each BVH's offsets when it puts them together.
namespace Bvh
{
struct Node
{
    float lo[3];
    std::int32_t left; // interior: first child; leaf: first triangle
    float hi[3];
    std::int32_t count; // triangles (0: interior)
};
static_assert(sizeof(Node) == 32, "Node is uploaded as two vec4s");

struct Vertex
{
    float position[4];
    float normal[4];
};
static_assert(sizeof(Vertex) == 32, "Vertex is uploaded as two vec4s");

struct Triangle
{
    std::uint32_t v[4]; // three vertex indices, v[3] unused
};
static_assert(sizeof(Triangle) == 16, "Triangle is uploaded as a uvec4");

struct Tree
{
    std::vector<Node> nodes;          // nodes[0] is the root; empty if there are no triangles
    std::vector<Vertex> vertices;
    std::vector<Triangle> triangles;  // in leaf order: a leaf's are contiguous
    int depth = 0;                    // longest path from the root (a traversal stack needs this many entries, + 1)
    double sahCost = 0.0;             // of the tree (traversal 1, triangle test 1): to compare builds
};

constexpr int MaxLeafTriangles = 4;
constexpr int Bins = 16;

// Builds the tree over `triangleCount` triangles of `indices` (3 per triangle, into the
// vertices), keeping only the vertices they use. `positions` and `normals`: 3 floats per vertex.
Tree build(const float *positions, const float *normals, int vertexCount, const std::uint32_t *indices,
           int triangleCount);
} // namespace Bvh
