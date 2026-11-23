#include "bvh.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>

namespace
{
struct Box
{
    float lo[3] = { std::numeric_limits<float>::max(), std::numeric_limits<float>::max(),
                    std::numeric_limits<float>::max() };
    float hi[3] = { -std::numeric_limits<float>::max(), -std::numeric_limits<float>::max(),
                    -std::numeric_limits<float>::max() };

    void grow(const float *p)
    {
        for (int k = 0; k < 3; ++k) {
            lo[k] = std::min(lo[k], p[k]);
            hi[k] = std::max(hi[k], p[k]);
        }
    }
    void grow(const Box &b)
    {
        for (int k = 0; k < 3; ++k) {
            lo[k] = std::min(lo[k], b.lo[k]);
            hi[k] = std::max(hi[k], b.hi[k]);
        }
    }
    bool empty() const { return lo[0] > hi[0]; }
    float area() const
    {
        if (empty())
            return 0.0f;
        const float x = hi[0] - lo[0], y = hi[1] - lo[1], z = hi[2] - lo[2];
        return 2.0f * (x * y + y * z + z * x);
    }
};

struct Builder
{
    std::vector<Box> boxes;           // per triangle
    std::vector<std::array<float, 3>> centroids;
    std::vector<std::uint32_t> order; // triangle indices, partitioned in place
    std::vector<Bvh::Node> nodes;
    int depth = 0;

    Box bounds(int begin, int end) const
    {
        Box b;
        for (int i = begin; i < end; ++i)
            b.grow(boxes[order[size_t(i)]]);
        return b;
    }

    void makeLeaf(int node, int begin, int end, const Box &b)
    {
        Bvh::Node &n = nodes[size_t(node)];
        std::memcpy(n.lo, b.lo, sizeof(n.lo));
        std::memcpy(n.hi, b.hi, sizeof(n.hi));
        n.left = begin;
        n.count = end - begin;
    }

    void split(int node, int begin, int end, int level)
    {
        depth = std::max(depth, level);
        const Box b = bounds(begin, end);
        const int count = end - begin;
        if (count <= Bvh::MaxLeafTriangles) {
            makeLeaf(node, begin, end, b);
            return;
        }

        // Binned SAH over the centroids' extent, on each axis.
        Box c;
        for (int i = begin; i < end; ++i)
            c.grow(centroids[order[size_t(i)]].data());
        int bestAxis = -1, bestBin = 0;
        float bestCost = std::numeric_limits<float>::max();
        for (int axis = 0; axis < 3; ++axis) {
            const float extent = c.hi[axis] - c.lo[axis];
            if (extent <= 0.0f)
                continue;
            std::array<Box, Bvh::Bins> binBox;
            std::array<int, Bvh::Bins> binCount {};
            const float scale = Bvh::Bins / extent;
            for (int i = begin; i < end; ++i) {
                const std::uint32_t t = order[size_t(i)];
                const int bin = std::min(Bvh::Bins - 1, int((centroids[t][axis] - c.lo[axis]) * scale));
                binBox[size_t(bin)].grow(boxes[t]);
                ++binCount[size_t(bin)];
            }
            // Sweep: areas and counts left of each split, then right of it.
            std::array<float, Bvh::Bins - 1> leftArea {}, rightArea {};
            std::array<int, Bvh::Bins - 1> leftCount {}, rightCount {};
            Box acc;
            int n = 0;
            for (int i = 0; i < Bvh::Bins - 1; ++i) {
                acc.grow(binBox[size_t(i)]);
                n += binCount[size_t(i)];
                leftArea[size_t(i)] = acc.area();
                leftCount[size_t(i)] = n;
            }
            acc = Box();
            n = 0;
            for (int i = Bvh::Bins - 1; i > 0; --i) {
                acc.grow(binBox[size_t(i)]);
                n += binCount[size_t(i)];
                rightArea[size_t(i - 1)] = acc.area();
                rightCount[size_t(i - 1)] = n;
            }
            for (int i = 0; i < Bvh::Bins - 1; ++i) {
                if (leftCount[size_t(i)] == 0 || rightCount[size_t(i)] == 0)
                    continue;
                const float cost = leftArea[size_t(i)] * leftCount[size_t(i)] + rightArea[size_t(i)] * rightCount[size_t(i)];
                if (cost < bestCost) {
                    bestCost = cost;
                    bestAxis = axis;
                    bestBin = i;
                }
            }
        }

        int mid = begin;
        const float parentArea = std::max(b.area(), 1e-30f);
        // Cost of splitting (one traversal step + the children's triangles weighted by the
        // chance to enter them) against a leaf with all of them.
        const float splitCost = 1.0f + bestCost / parentArea;
        if (bestAxis >= 0) {
            if (splitCost >= float(count) && count <= 4 * Bvh::MaxLeafTriangles) {
                makeLeaf(node, begin, end, b);
                return;
            }
            const float scale = Bvh::Bins / (c.hi[bestAxis] - c.lo[bestAxis]);
            auto *first = order.data() + begin, *last = order.data() + end;
            mid = int(std::partition(first, last,
                                     [&](std::uint32_t t) {
                                         const int bin = std::min(Bvh::Bins - 1,
                                                                  int((centroids[t][bestAxis] - c.lo[bestAxis]) * scale));
                                         return bin <= bestBin;
                                     })
                      - order.data());
        }
        if (mid == begin || mid == end) // all centroids in one place: split by count
            mid = begin + count / 2;

        const int left = int(nodes.size());
        nodes.resize(nodes.size() + 2);
        Bvh::Node &n = nodes[size_t(node)];
        std::memcpy(n.lo, b.lo, sizeof(n.lo));
        std::memcpy(n.hi, b.hi, sizeof(n.hi));
        n.left = left;
        n.count = 0;
        split(left, begin, mid, level + 1);
        split(left + 1, mid, end, level + 1);
    }
};
} // namespace

namespace Bvh
{
Tree build(const float *positions, const float *normals, int vertexCount, const std::uint32_t *indices,
           int triangleCount)
{
    Tree tree;
    if (triangleCount <= 0 || vertexCount <= 0)
        return tree;

    // Only the vertices the triangles use, renumbered.
    std::vector<std::int32_t> remap(size_t(vertexCount), -1);
    std::vector<Triangle> tris(static_cast<size_t>(triangleCount));
    for (int t = 0; t < triangleCount; ++t) {
        for (int k = 0; k < 3; ++k) {
            const std::uint32_t v = indices[size_t(t) * 3 + size_t(k)];
            if (remap[v] < 0) {
                remap[v] = std::int32_t(tree.vertices.size());
                Vertex out {};
                std::memcpy(out.position, positions + size_t(v) * 3, 3 * sizeof(float));
                out.position[3] = 1.0f;
                if (normals)
                    std::memcpy(out.normal, normals + size_t(v) * 3, 3 * sizeof(float));
                tree.vertices.push_back(out);
            }
            tris[size_t(t)].v[k] = std::uint32_t(remap[v]);
        }
        tris[size_t(t)].v[3] = 0;
    }

    Builder b;
    b.boxes.resize(size_t(triangleCount));
    b.centroids.resize(size_t(triangleCount));
    b.order.resize(size_t(triangleCount));
    for (int t = 0; t < triangleCount; ++t) {
        Box box;
        for (int k = 0; k < 3; ++k)
            box.grow(tree.vertices[tris[size_t(t)].v[k]].position);
        b.boxes[size_t(t)] = box;
        for (int k = 0; k < 3; ++k)
            b.centroids[size_t(t)][size_t(k)] = 0.5f * (box.lo[k] + box.hi[k]);
        b.order[size_t(t)] = std::uint32_t(t);
    }
    b.nodes.reserve(size_t(triangleCount) * 2 / MaxLeafTriangles + 2);
    b.nodes.resize(1);
    b.split(0, 0, triangleCount, 0);

    tree.triangles.resize(size_t(triangleCount));
    for (int i = 0; i < triangleCount; ++i)
        tree.triangles[size_t(i)] = tris[b.order[size_t(i)]];
    tree.nodes = std::move(b.nodes);
    tree.depth = b.depth;

    // SAH cost of the result, relative to the root's area.
    const auto area = [](const Node &n) {
        const float x = n.hi[0] - n.lo[0], y = n.hi[1] - n.lo[1], z = n.hi[2] - n.lo[2];
        return 2.0 * (double(x) * y + double(y) * z + double(z) * x);
    };
    const double root = std::max(area(tree.nodes[0]), 1e-30);
    for (const Node &n : tree.nodes)
        tree.sahCost += area(n) / root * (n.count > 0 ? double(n.count) : 1.0);
    return tree;
}
} // namespace Bvh
