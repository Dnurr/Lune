#pragma once

#include <QMatrix4x4>
#include <QVector3D>
#include <map>
#include <memory>
#include <utility>
#include <vector>

#include "bvh.h"
#include "engine/scene/mesh.h"

class QRhi;
class QRhiBuffer;
class QRhiResourceUpdateBatch;

// What Lune's compute ray tracing traces against: a two-level structure.
//
//   bottom  a BVH per mesh range (a submesh), in the mesh's own space (Bvh::build), built once
//           and kept while the mesh is used. All of them share three storage buffers: nodes,
//           vertices, triangles, with their indices already global (a node's children, a
//           leaf's triangles, a triangle's vertices point into the shared buffers).
//   top     the instances of the frame (update(), every frame): which mesh range, where (its
//           matrices), its world bounds, its material's values. Which instances go in is the
//           caller's choice: the Renderer keeps one RayScene of the glass (closed blend meshes
//           with transmission: caustics, traced glass shadows) and one of the whole scene (the
//           traced render), built only while something traces it.
//
// GPU layout (std430, all 16-byte aligned; caustic_trace.comp declares the same):
//   nodes      Bvh::Node: vec4 lo (w: first child or first triangle, int bits), vec4 hi (w: count)
//   vertices   Bvh::Vertex: vec4 position, vec4 normal (object space)
//   triangles  uvec4: three vertex indices
//   instances  uvec4 header (x: count), then per instance:
//                mat4 worldToObject, mat4 objectToWorld,
//                vec4 lo, vec4 hi              world bounds (xyz)
//                vec4 material0                attenuationColor (linear), ior
//                vec4 material1                transmission, attenuationDistance, dispersion, roughness
//                vec4 material2                baseColor (linear), metallic
//                vec4 material3                emission (linear), 0
//                uvec4 info                    x: root node, y: tree depth, z: first triangle, w: triangle count
//
// Materials: the Material Output's unlinked values (a linked input gets its value as typed; a
// slot without a node material, the entity's own color, roughness and metallic).
class RayScene
{
public:
    static constexpr int DefaultMaxInstances = 64;

    struct Instance
    {
        MeshPtr mesh;
        int submesh = 0;
        QMatrix4x4 model;
        QVector3D attenuationColor { 1.0f, 1.0f, 1.0f }; // linear
        float ior = 1.5f;
        float transmission = 1.0f;
        float attenuationDistance = 1.0f;
        float dispersion = 0.0f;
        float roughness = 0.0f;
        QVector3D baseColor { 0.8f, 0.8f, 0.8f }; // linear
        float metallic = 0.0f;
        QVector3D emission { 0.0f, 0.0f, 0.0f };  // linear
    };

    // `maxInstances`: how many instances update() keeps (the rest are left out).
    explicit RayScene(int maxInstances = DefaultMaxInstances);
    ~RayScene();

    void initialize(QRhi *rhi);
    void release();

    // This frame's instances (up to maxInstances(); the rest are left out). Builds the trees of
    // mesh ranges it hasn't seen (and then uploads all the trees again: the buffers change, see
    // generation()), and the instances every frame.
    void update(QRhiResourceUpdateBatch *rub, const std::vector<Instance> &instances);

    QRhiBuffer *nodes() const { return m_nodes.get(); }
    QRhiBuffer *vertices() const { return m_vertices.get(); }
    QRhiBuffer *triangles() const { return m_triangles.get(); }
    QRhiBuffer *instances() const { return m_instances.get(); }
    int instanceCount() const { return m_instanceCount; }
    int maxInstances() const { return m_maxInstances; }
    // Triangles in all the kept trees (the stats).
    quint64 triangleCount() const;
    // Changes whenever the buffers are created again: binding sets that use them must be too.
    quint64 generation() const { return m_generation; }
    // The deepest tree's depth: a traversal stack needs this many entries (+ 1).
    int maxDepth() const { return m_maxDepth; }

    // What the last update() wrote, in the order of the GPU instances (rayInstances[i]): the
    // mesh range, its tree (vertices and triangles in the tree's own order, as the shared
    // buffers have them from triangleOffset on) and the model matrix. For the hardware
    // acceleration structures (RtPathTracer), which are built from the same triangles so that a
    // ray query's primitive index is the tree's triangle index.
    struct Placed
    {
        std::pair<const Mesh *, int> key;
        const Bvh::Tree *bvh = nullptr; // valid until the next update()
        QMatrix4x4 model;
    };
    const std::vector<Placed> &placed() const { return m_placed; }

private:
    struct Tree
    {
        MeshPtr mesh; // keeps it alive (and its address unique) while the tree is kept
        Bvh::Tree bvh;
        quint32 nodeOffset = 0, vertexOffset = 0, triangleOffset = 0; // in the shared buffers
        bool used = false; // by the last update()
    };
    void upload(QRhiResourceUpdateBatch *rub);

    QRhi *m_rhi = nullptr;
    int m_maxInstances = DefaultMaxInstances;
    std::map<std::pair<const Mesh *, int>, Tree> m_trees;
    std::unique_ptr<QRhiBuffer> m_nodes, m_vertices, m_triangles, m_instances;
    int m_instanceCount = 0;
    std::vector<Placed> m_placed;
    int m_maxDepth = 0;
    quint64 m_generation = 0;
};
