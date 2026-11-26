#include "rayscene.h"

#include <rhi/qrhi.h>

#include <cstring>

namespace
{
constexpr int kInstanceFloats = 16 + 16 + 4 * 7; // two mat4, lo, hi, material0..3, info
constexpr quint32 kInstanceSize = kInstanceFloats * 4;
constexpr quint32 kHeaderSize = 16;

void putMat4(float *dst, const QMatrix4x4 &m)
{
    std::memcpy(dst, m.constData(), 16 * sizeof(float)); // column-major, as std430 mat4
}
} // namespace

RayScene::RayScene(int maxInstances)
    : m_maxInstances(qMax(1, maxInstances))
{
}
RayScene::~RayScene() = default;

void RayScene::initialize(QRhi *rhi)
{
    m_rhi = rhi;
    m_trees.clear();
    m_instances.reset(m_rhi->newBuffer(QRhiBuffer::Static, QRhiBuffer::StorageBuffer,
                                       kHeaderSize + kInstanceSize * quint32(m_maxInstances)));
    m_instances->create();
    // Empty trees until the first update: valid (tiny) buffers to bind.
    for (auto *b : { &m_nodes, &m_vertices, &m_triangles }) {
        b->reset(m_rhi->newBuffer(QRhiBuffer::Static, QRhiBuffer::StorageBuffer, 32));
        (*b)->create();
    }
    m_instanceCount = 0;
    m_placed.clear();
    m_maxDepth = 0;
    ++m_generation;
}

void RayScene::release()
{
    m_nodes.reset();
    m_vertices.reset();
    m_triangles.reset();
    m_instances.reset();
    m_trees.clear();
    m_placed.clear();
    m_rhi = nullptr;
}

quint64 RayScene::triangleCount() const
{
    quint64 n = 0;
    for (const auto &[key, tree] : m_trees)
        n += tree.bvh.triangles.size();
    return n;
}

void RayScene::upload(QRhiResourceUpdateBatch *rub)
{
    // Every kept tree, one after the other, with its indices made global.
    std::vector<Bvh::Node> nodes;
    std::vector<Bvh::Vertex> vertices;
    std::vector<Bvh::Triangle> triangles;
    m_maxDepth = 0;
    for (auto &[key, tree] : m_trees) {
        tree.nodeOffset = quint32(nodes.size());
        tree.vertexOffset = quint32(vertices.size());
        tree.triangleOffset = quint32(triangles.size());
        for (Bvh::Node n : tree.bvh.nodes) {
            n.left += std::int32_t(n.count > 0 ? tree.triangleOffset : tree.nodeOffset);
            nodes.push_back(n);
        }
        vertices.insert(vertices.end(), tree.bvh.vertices.begin(), tree.bvh.vertices.end());
        for (Bvh::Triangle t : tree.bvh.triangles) {
            for (int k = 0; k < 3; ++k)
                t.v[k] += tree.vertexOffset;
            triangles.push_back(t);
        }
        m_maxDepth = qMax(m_maxDepth, tree.bvh.depth);
    }
    auto make = [&](std::unique_ptr<QRhiBuffer> &buffer, const void *data, size_t bytes) {
        const quint32 size = quint32(qMax<size_t>(bytes, 32));
        buffer.reset(m_rhi->newBuffer(QRhiBuffer::Static, QRhiBuffer::StorageBuffer, size));
        buffer->create();
        if (bytes > 0)
            rub->uploadStaticBuffer(buffer.get(), 0, quint32(bytes), data);
    };
    make(m_nodes, nodes.data(), nodes.size() * sizeof(Bvh::Node));
    make(m_vertices, vertices.data(), vertices.size() * sizeof(Bvh::Vertex));
    make(m_triangles, triangles.data(), triangles.size() * sizeof(Bvh::Triangle));
    ++m_generation;
}

void RayScene::update(QRhiResourceUpdateBatch *rub, const std::vector<Instance> &instances)
{
    if (!m_rhi)
        return;
    for (auto &[key, tree] : m_trees)
        tree.used = false;

    // Trees for the mesh ranges not seen yet.
    bool changed = false;
    const size_t count = qMin(instances.size(), size_t(m_maxInstances));
    for (size_t i = 0; i < count; ++i) {
        const Instance &inst = instances[i];
        if (!inst.mesh || inst.submesh < 0 || inst.submesh >= int(inst.mesh->submeshes.size()))
            continue;
        const auto key = std::make_pair(inst.mesh.get(), inst.submesh);
        auto it = m_trees.find(key);
        if (it == m_trees.end()) {
            Tree tree;
            tree.mesh = inst.mesh;
            const Mesh &m = *inst.mesh;
            std::vector<float> positions, normals;
            positions.reserve(m.vertices.size() * 3);
            normals.reserve(m.vertices.size() * 3);
            for (const MeshVertex &v : m.vertices) {
                positions.insert(positions.end(), { v.position.x(), v.position.y(), v.position.z() });
                normals.insert(normals.end(), { v.normal.x(), v.normal.y(), v.normal.z() });
            }
            const Submesh &sm = m.submeshes[size_t(inst.submesh)];
            const quint32 end = qMin<quint32>(sm.firstIndex + sm.indexCount, quint32(m.indices.size()));
            const int triangleCount = int((end - qMin(sm.firstIndex, end)) / 3);
            tree.bvh = Bvh::build(positions.data(), normals.data(), int(m.vertices.size()),
                                  m.indices.data() + sm.firstIndex, triangleCount);
            it = m_trees.emplace(key, std::move(tree)).first;
            changed = true;
        }
        it->second.used = true;
    }
    if (changed) {
        // Trees no instance used (a mesh gone, a material no longer glass) go with this upload.
        std::erase_if(m_trees, [](const auto &kv) { return !kv.second.used; });
        upload(rub);
    }

    // The instances.
    std::vector<float> data(size_t(kInstanceFloats) * qMax<size_t>(count, 1), 0.0f);
    int written = 0;
    m_placed.clear();
    for (size_t i = 0; i < count; ++i) {
        const Instance &inst = instances[i];
        if (!inst.mesh)
            continue;
        const auto it = m_trees.find(std::make_pair(inst.mesh.get(), inst.submesh));
        if (it == m_trees.end() || it->second.bvh.nodes.empty())
            continue;
        const Tree &tree = it->second;
        float *v = data.data() + size_t(written) * kInstanceFloats;
        putMat4(v, inst.model.inverted());
        putMat4(v + 16, inst.model);
        // World bounds: the root's box through the model matrix (its 8 corners).
        const Bvh::Node &root = tree.bvh.nodes[0];
        QVector3D lo(1e30f, 1e30f, 1e30f), hi(-1e30f, -1e30f, -1e30f);
        for (int c = 0; c < 8; ++c) {
            const QVector3D p = inst.model.map(QVector3D(c & 1 ? root.hi[0] : root.lo[0], c & 2 ? root.hi[1] : root.lo[1],
                                                         c & 4 ? root.hi[2] : root.lo[2]));
            lo = QVector3D(qMin(lo.x(), p.x()), qMin(lo.y(), p.y()), qMin(lo.z(), p.z()));
            hi = QVector3D(qMax(hi.x(), p.x()), qMax(hi.y(), p.y()), qMax(hi.z(), p.z()));
        }
        v[32] = lo.x(); v[33] = lo.y(); v[34] = lo.z(); v[35] = 0.0f;
        v[36] = hi.x(); v[37] = hi.y(); v[38] = hi.z(); v[39] = 0.0f;
        v[40] = inst.attenuationColor.x(); v[41] = inst.attenuationColor.y(); v[42] = inst.attenuationColor.z();
        v[43] = inst.ior;
        v[44] = inst.transmission; v[45] = inst.attenuationDistance; v[46] = inst.dispersion; v[47] = inst.roughness;
        v[48] = inst.baseColor.x(); v[49] = inst.baseColor.y(); v[50] = inst.baseColor.z(); v[51] = inst.metallic;
        v[52] = inst.emission.x(); v[53] = inst.emission.y(); v[54] = inst.emission.z(); v[55] = 0.0f;
        const quint32 info[4] = { tree.nodeOffset, quint32(tree.bvh.depth), tree.triangleOffset,
                                  quint32(tree.bvh.triangles.size()) };
        std::memcpy(v + 56, info, sizeof(info));
        m_placed.push_back({ it->first, &tree.bvh, inst.model });
        ++written;
    }
    m_instanceCount = written;
    const quint32 header[4] = { quint32(written), 0, 0, 0 };
    rub->uploadStaticBuffer(m_instances.get(), 0, kHeaderSize, header);
    if (written > 0)
        rub->uploadStaticBuffer(m_instances.get(), kHeaderSize, kInstanceSize * quint32(written), data.data());
}
