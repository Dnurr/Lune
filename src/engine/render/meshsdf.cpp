#include "meshsdf.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <map>
#include <mutex>
#include <thread>

#include "bvh.h"

namespace
{
struct V3
{
    float x, y, z;
};
V3 operator-(V3 a, V3 b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
V3 operator+(V3 a, V3 b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
V3 operator*(V3 a, float s) { return { a.x * s, a.y * s, a.z * s }; }
float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 cross(V3 a, V3 b) { return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
V3 position(const Bvh::Vertex &v) { return { v.position[0], v.position[1], v.position[2] }; }

// The point of triangle abc nearest to p (Ericson, Real-Time Collision Detection, 5.1.5).
V3 closestOnTriangle(V3 p, V3 a, V3 b, V3 c)
{
    const V3 ab = b - a, ac = c - a, ap = p - a;
    const float d1 = dot(ab, ap), d2 = dot(ac, ap);
    if (d1 <= 0.0f && d2 <= 0.0f)
        return a;
    const V3 bp = p - b;
    const float d3 = dot(ab, bp), d4 = dot(ac, bp);
    if (d3 >= 0.0f && d4 <= d3)
        return b;
    const float vc = d1 * d4 - d3 * d2;
    if (vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f)
        return a + ab * (d1 / (d1 - d3));
    const V3 cp = p - c;
    const float d5 = dot(ab, cp), d6 = dot(ac, cp);
    if (d6 >= 0.0f && d5 <= d6)
        return c;
    const float vb = d5 * d2 - d1 * d6;
    if (vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f)
        return a + ac * (d2 / (d2 - d6));
    const float va = d3 * d6 - d5 * d4;
    if (va <= 0.0f && (d4 - d3) >= 0.0f && (d5 - d6) >= 0.0f)
        return b + (c - b) * ((d4 - d3) / ((d4 - d3) + (d5 - d6)));
    const float denom = 1.0f / (va + vb + vc);
    return a + ab * (vb * denom) + ac * (vc * denom);
}

float boxDistance2(V3 p, const Bvh::Node &n)
{
    float d2 = 0.0f;
    const float q[3] = { p.x, p.y, p.z };
    for (int a = 0; a < 3; ++a) {
        const float d = std::max({ n.lo[a] - q[a], 0.0f, q[a] - n.hi[a] });
        d2 += d * d;
    }
    return d2;
}

// The signed distance from p to the mesh of `tree` (`faceNormals`: one unit normal per
// triangle, in the tree's order; zero for degenerate ones). `tie`: distances this close to the
// nearest count as equally near, for the sign.
float signedDistance(V3 p, const Bvh::Tree &tree, const std::vector<V3> &faceNormals, float tie,
                     std::vector<int> &stack)
{
    float best = INFINITY; // the nearest distance found so far
    float facing = 0.0f;   // dot(unit direction from the nearest point to p, its triangle's normal)
    int top = 0;
    stack[top++] = 0;
    while (top > 0) {
        const Bvh::Node &n = tree.nodes[size_t(stack[--top])];
        const float limit = best + tie;
        if (boxDistance2(p, n) > limit * limit)
            continue;
        if (n.count > 0) {
            for (int t = n.left; t < n.left + n.count; ++t) {
                const V3 &normal = faceNormals[size_t(t)];
                if (normal.x == 0.0f && normal.y == 0.0f && normal.z == 0.0f)
                    continue;
                const Bvh::Triangle &tri = tree.triangles[size_t(t)];
                const V3 c = closestOnTriangle(p, position(tree.vertices[tri.v[0]]), position(tree.vertices[tri.v[1]]),
                                               position(tree.vertices[tri.v[2]]));
                const V3 d = p - c;
                const float dist = std::sqrt(dot(d, d));
                const float f = dist > 0.0f ? dot(d, normal) / dist : 0.0f;
                if (dist < best - tie) {
                    best = dist;
                    facing = f;
                } else if (dist <= best + tie) {
                    // About as near: the triangle faced most squarely decides the sign.
                    if (std::abs(f) > std::abs(facing))
                        facing = f;
                    best = std::min(best, dist);
                }
            }
        } else {
            // Nearer child last, so it's searched first.
            const int a = n.left, b = n.left + 1;
            const bool aNearer = boxDistance2(p, tree.nodes[size_t(a)]) < boxDistance2(p, tree.nodes[size_t(b)]);
            stack[top++] = aNearer ? b : a;
            stack[top++] = aNearer ? a : b;
        }
    }
    return facing < 0.0f ? -best : best;
}

// Runs body(i) for i in [0, count) on every core.
template <typename F>
void parallelFor(int count, F body)
{
    const int threads = std::clamp(int(std::thread::hardware_concurrency()), 1, 32);
    std::atomic<int> next { 0 };
    std::vector<std::thread> pool;
    for (int t = 1; t < threads; ++t)
        pool.emplace_back([&] {
            for (int i; (i = next.fetch_add(1)) < count;)
                body(i);
        });
    for (int i; (i = next.fetch_add(1)) < count;)
        body(i);
    for (std::thread &t : pool)
        t.join();
}

struct Kept
{
    std::weak_ptr<const Mesh> mesh; // the key's pointer is only valid while this is alive
    std::shared_ptr<const MeshSdf::Grid> grid;
};
std::mutex g_mutex;
std::map<std::pair<const Mesh *, int>, Kept> g_kept;
} // namespace

namespace MeshSdf
{
float Grid::sample(float x, float y, float z) const
{
    const float q[3] = { x, y, z };
    int i0[3];
    float f[3];
    for (int a = 0; a < 3; ++a) {
        const float g = std::clamp((q[a] - origin[a]) / voxel, 0.0f, float(size[a] - 1));
        i0[a] = std::min(int(g), size[a] - 2 >= 0 ? size[a] - 2 : 0);
        f[a] = g - float(i0[a]);
    }
    auto v = [&](int dx, int dy, int dz) {
        return at(std::min(i0[0] + dx, size[0] - 1), std::min(i0[1] + dy, size[1] - 1), std::min(i0[2] + dz, size[2] - 1));
    };
    const float x00 = v(0, 0, 0) + (v(1, 0, 0) - v(0, 0, 0)) * f[0];
    const float x10 = v(0, 1, 0) + (v(1, 1, 0) - v(0, 1, 0)) * f[0];
    const float x01 = v(0, 0, 1) + (v(1, 0, 1) - v(0, 0, 1)) * f[0];
    const float x11 = v(0, 1, 1) + (v(1, 1, 1) - v(0, 1, 1)) * f[0];
    const float y0 = x00 + (x10 - x00) * f[1];
    const float y1 = x01 + (x11 - x01) * f[1];
    return y0 + (y1 - y0) * f[2];
}

std::shared_ptr<const Grid> build(const Mesh &mesh, int resolution)
{
    const int triangleCount = int(mesh.indices.size() / 3);
    if (triangleCount == 0 || mesh.vertices.empty())
        return nullptr;
    resolution = std::clamp(resolution, 8, 256);

    std::vector<float> positions, normals;
    positions.reserve(mesh.vertices.size() * 3);
    normals.reserve(mesh.vertices.size() * 3);
    for (const MeshVertex &v : mesh.vertices) {
        positions.insert(positions.end(), { v.position.x(), v.position.y(), v.position.z() });
        normals.insert(normals.end(), { v.normal.x(), v.normal.y(), v.normal.z() });
    }
    const Bvh::Tree tree = Bvh::build(positions.data(), normals.data(), int(mesh.vertices.size()), mesh.indices.data(),
                                      triangleCount);
    if (tree.nodes.empty())
        return nullptr;
    std::vector<V3> faceNormals(tree.triangles.size());
    for (size_t t = 0; t < tree.triangles.size(); ++t) {
        const Bvh::Triangle &tri = tree.triangles[t];
        const V3 a = position(tree.vertices[tri.v[0]]), b = position(tree.vertices[tri.v[1]]), c = position(tree.vertices[tri.v[2]]);
        const V3 n = cross(b - a, c - a); // counter-clockwise = front
        const float len = std::sqrt(dot(n, n));
        faceNormals[t] = len > 0.0f ? n * (1.0f / len) : V3 { 0.0f, 0.0f, 0.0f };
    }

    auto grid = std::make_shared<Grid>();
    const float lo[3] = { mesh.boundsMin.x(), mesh.boundsMin.y(), mesh.boundsMin.z() };
    const float extent[3] = { mesh.boundsMax.x() - lo[0], mesh.boundsMax.y() - lo[1], mesh.boundsMax.z() - lo[2] };
    const float longest = std::max({ extent[0], extent[1], extent[2], 1e-6f });
    grid->voxel = longest / float(resolution);
    for (int a = 0; a < 3; ++a) {
        grid->size[a] = int(std::ceil(extent[a] / grid->voxel - 1e-4f)) + 1 + 2 * Padding;
        grid->origin[a] = lo[a] - float(Padding) * grid->voxel;
    }
    const int nx = grid->size[0], ny = grid->size[1], nz = grid->size[2];
    grid->distance.resize(size_t(nx) * size_t(ny) * size_t(nz));
    const float tie = 1e-4f * grid->voxel;
    parallelFor(nz, [&](int z) {
        std::vector<int> stack(size_t(tree.depth) + 2);
        for (int y = 0; y < ny; ++y)
            for (int x = 0; x < nx; ++x) {
                const V3 p { grid->origin[0] + float(x) * grid->voxel, grid->origin[1] + float(y) * grid->voxel,
                             grid->origin[2] + float(z) * grid->voxel };
                grid->distance[(size_t(z) * size_t(ny) + size_t(y)) * size_t(nx) + size_t(x)]
                    = signedDistance(p, tree, faceNormals, tie, stack);
            }
    });
    return grid;
}

std::shared_ptr<const Grid> get(const MeshPtr &mesh, int resolution)
{
    if (!mesh)
        return nullptr;
    resolution = std::clamp(resolution, 8, 256);
    const std::pair<const Mesh *, int> key(mesh.get(), resolution);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        // Forget the fields of meshes that are gone (their pointers may come back for others).
        for (auto it = g_kept.begin(); it != g_kept.end();)
            it = it->second.mesh.expired() ? g_kept.erase(it) : std::next(it);
        const auto it = g_kept.find(key);
        if (it != g_kept.end())
            return it->second.grid;
    }
    std::shared_ptr<const Grid> grid = build(*mesh, resolution);
    std::lock_guard<std::mutex> lock(g_mutex);
    g_kept[key] = { mesh, grid };
    return grid;
}
} // namespace MeshSdf
