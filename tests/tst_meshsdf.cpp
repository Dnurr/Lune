// Signed distance fields of meshes (engine/render/meshsdf.h), checked against the shapes'
// exact distances.
#include <QTest>

#include <cmath>

#include "engine/render/meshsdf.h"
#include "engine/scene/primitives.h"

class TestMeshSdf : public QObject
{
    Q_OBJECT

private slots:
    void cubeDistances();
    void sphereDistances();
    void planeIsSolidBehind();
    void gridCoversPadding();
    void keptPerMeshAndResolution();
    void emptyMesh();
};

namespace
{
// The exact signed distance to the unit cube centered on the origin.
float cubeDistance(float x, float y, float z)
{
    const float q[3] = { std::abs(x) - 0.5f, std::abs(y) - 0.5f, std::abs(z) - 0.5f };
    const float ox = std::max(q[0], 0.0f), oy = std::max(q[1], 0.0f), oz = std::max(q[2], 0.0f);
    const float outside = std::sqrt(ox * ox + oy * oy + oz * oz);
    const float inside = std::min(std::max({ q[0], q[1], q[2] }), 0.0f);
    return outside + inside;
}
} // namespace

void TestMeshSdf::cubeDistances()
{
    const auto grid = MeshSdf::build(*Primitives::cube(), 32);
    QVERIFY(grid);
    // At the grid points the values are exact (up to float error); signs everywhere.
    int wrongSign = 0;
    float worst = 0.0f;
    for (int z = 0; z < grid->size[2]; ++z)
        for (int y = 0; y < grid->size[1]; ++y)
            for (int x = 0; x < grid->size[0]; ++x) {
                const float px = grid->origin[0] + x * grid->voxel, py = grid->origin[1] + y * grid->voxel,
                            pz = grid->origin[2] + z * grid->voxel;
                const float exact = cubeDistance(px, py, pz), got = grid->at(x, y, z);
                worst = std::max(worst, std::abs(exact - got));
                if (std::abs(exact) > 1e-4f && (exact < 0.0f) != (got < 0.0f))
                    ++wrongSign;
            }
    QCOMPARE(wrongSign, 0);
    QVERIFY2(worst < 1e-4f, qPrintable(QString::number(worst)));
    // Between grid points: trilinear, close to the exact value.
    QVERIFY(std::abs(grid->sample(0.0f, 0.0f, 0.0f) + 0.5f) < 0.01f);
    QVERIFY(std::abs(grid->sample(0.61f, 0.03f, -0.07f) - 0.11f) < 0.01f);
}

void TestMeshSdf::sphereDistances()
{
    const auto grid = MeshSdf::build(*Primitives::sphere(), 64);
    QVERIFY(grid);
    // A tessellated sphere: the distance to the faceted surface is a little off the round one.
    for (float r : { 0.0f, 0.2f, 0.45f, 0.55f, 0.6f }) {
        const float d = grid->sample(r * 0.6f, r * 0.8f, 0.0f);
        QVERIFY2(std::abs(d - (r - 0.5f)) < 0.02f, qPrintable(QStringLiteral("r %1: %2").arg(r).arg(d)));
    }
}

void TestMeshSdf::planeIsSolidBehind()
{
    const auto grid = MeshSdf::build(*Primitives::plane(), 32); // XZ, facing +Y
    QVERIFY(grid);
    QVERIFY(std::abs(grid->sample(0.1f, 0.05f, -0.2f) - 0.05f) < 1e-3f);
    QVERIFY(std::abs(grid->sample(0.1f, -0.05f, -0.2f) + 0.05f) < 1e-3f);
}

void TestMeshSdf::gridCoversPadding()
{
    const auto grid = MeshSdf::build(*Primitives::plane(), 32);
    QCOMPARE(grid->voxel, 1.0f / 32.0f);
    QCOMPARE(grid->size[0], 33 + 2 * MeshSdf::Padding);
    QCOMPARE(grid->size[1], 1 + 2 * MeshSdf::Padding); // flat: just the border across
    QCOMPARE(grid->origin[0], -0.5f - MeshSdf::Padding / 32.0f);
}

void TestMeshSdf::keptPerMeshAndResolution()
{
    const MeshPtr cube = Primitives::cube();
    const auto a = MeshSdf::get(cube, 16), b = MeshSdf::get(cube, 16), c = MeshSdf::get(cube, 24);
    QVERIFY(a && c);
    QCOMPARE(a.get(), b.get());
    QVERIFY(a.get() != c.get());
    QCOMPARE(MeshSdf::get(cube, 2).get(), MeshSdf::get(cube, 8).get()); // clamped
}

void TestMeshSdf::emptyMesh()
{
    QVERIFY(!MeshSdf::build(Mesh {}, 32));
    QVERIFY(!MeshSdf::get(nullptr, 32));
}

QTEST_APPLESS_MAIN(TestMeshSdf)
#include "tst_meshsdf.moc"
