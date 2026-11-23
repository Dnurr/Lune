// The BVH builder (engine/render/bvh.h): the tree's structure, not a traversal.
#include <QElapsedTimer>
#include <QTest>

#include <algorithm>
#include <array>
#include <random>
#include <set>

#include "engine/render/bvh.h"
#include "engine/scene/primitives.h"

namespace
{
struct Input
{
    std::vector<float> positions, normals;
    std::vector<std::uint32_t> indices;
    int vertices() const { return int(positions.size() / 3); }
    int triangles() const { return int(indices.size() / 3); }
};

Input randomTriangles(int count, unsigned seed)
{
    std::mt19937 rng(seed);
    std::uniform_real_distribution<float> center(-10.0f, 10.0f), offset(-0.3f, 0.3f);
    Input in;
    for (int t = 0; t < count; ++t) {
        const float c[3] = { center(rng), center(rng), center(rng) };
        for (int k = 0; k < 3; ++k) {
            for (int a = 0; a < 3; ++a) {
                in.positions.push_back(c[a] + offset(rng));
                in.normals.push_back(a == 1 ? 1.0f : 0.0f);
            }
            in.indices.push_back(std::uint32_t(t * 3 + k));
        }
    }
    return in;
}

Input fromMesh(const Mesh &mesh)
{
    Input in;
    for (const MeshVertex &v : mesh.vertices) {
        in.positions.insert(in.positions.end(), { v.position.x(), v.position.y(), v.position.z() });
        in.normals.insert(in.normals.end(), { v.normal.x(), v.normal.y(), v.normal.z() });
    }
    in.indices = mesh.indices;
    return in;
}

using Corners = std::array<float, 9>;

Corners corners(const float *p, const std::uint32_t *tri)
{
    Corners c;
    for (int k = 0; k < 3; ++k)
        for (int a = 0; a < 3; ++a)
            c[size_t(k * 3 + a)] = p[size_t(tri[k]) * 3 + size_t(a)];
    return c;
}

bool inside(const float *p, const Bvh::Node &n)
{
    for (int a = 0; a < 3; ++a)
        if (p[a] < n.lo[a] - 1e-5f || p[a] > n.hi[a] + 1e-5f)
            return false;
    return true;
}

// Every check of the tree's structure; returns the first failure, or an empty string.
QString check(const Input &in, const Bvh::Tree &t)
{
    if (int(t.triangles.size()) != in.triangles())
        return QStringLiteral("triangle count");
    // Every triangle once: the leaves' ranges tile [0, n).
    std::vector<int> covered(t.triangles.size(), 0);
    std::vector<int> stack { 0 };
    while (!stack.empty()) {
        const Bvh::Node &n = t.nodes[size_t(stack.back())];
        stack.pop_back();
        if (n.count > 0) {
            if (n.count > 4 * Bvh::MaxLeafTriangles)
                return QStringLiteral("leaf too large");
            for (int i = n.left; i < n.left + n.count; ++i) {
                ++covered[size_t(i)];
                for (int k = 0; k < 3; ++k)
                    if (!inside(t.vertices[t.triangles[size_t(i)].v[k]].position, n))
                        return QStringLiteral("triangle outside its leaf");
            }
        } else {
            if (n.left <= 0 || n.left + 1 >= int(t.nodes.size()))
                return QStringLiteral("child index");
            for (int c = 0; c < 2; ++c) {
                const Bvh::Node &child = t.nodes[size_t(n.left + c)];
                if (!inside(child.lo, n) || !inside(child.hi, n))
                    return QStringLiteral("child outside its parent");
                stack.push_back(n.left + c);
            }
        }
    }
    if (std::any_of(covered.begin(), covered.end(), [](int c) { return c != 1; }))
        return QStringLiteral("triangles not covered exactly once");
    // The same triangles as the input (as corner positions).
    std::multiset<Corners> want, got;
    for (int i = 0; i < in.triangles(); ++i)
        want.insert(corners(in.positions.data(), in.indices.data() + size_t(i) * 3));
    std::vector<float> outPositions;
    for (const Bvh::Vertex &v : t.vertices)
        outPositions.insert(outPositions.end(), v.position, v.position + 3);
    for (const Bvh::Triangle &tri : t.triangles)
        got.insert(corners(outPositions.data(), tri.v));
    if (want != got)
        return QStringLiteral("geometry changed");
    return QString();
}
} // namespace

class TestBvh : public QObject
{
    Q_OBJECT

private slots:
    void empty()
    {
        const Bvh::Tree t = Bvh::build(nullptr, nullptr, 0, nullptr, 0);
        QVERIFY(t.nodes.empty());
        QVERIFY(t.triangles.empty());
    }

    void fewTriangles()
    {
        const Input in = randomTriangles(3, 1);
        const Bvh::Tree t = Bvh::build(in.positions.data(), in.normals.data(), in.vertices(), in.indices.data(),
                                       in.triangles());
        QCOMPARE(int(t.nodes.size()), 1); // one leaf
        QCOMPARE(t.nodes[0].count, 3);
        const QString error = check(in, t);
        QVERIFY2(error.isEmpty(), qPrintable(error));
    }

    void randomSoup()
    {
        const Input in = randomTriangles(20000, 7);
        const Bvh::Tree t = Bvh::build(in.positions.data(), in.normals.data(), in.vertices(), in.indices.data(),
                                       in.triangles());
        const QString error = check(in, t);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY(t.depth < 48);
        // Far better than one leaf with everything (cost = the triangle count).
        QVERIFY2(t.sahCost < in.triangles() * 0.01, qPrintable(QString::number(t.sahCost)));
    }

    void sphereMesh()
    {
        const Input in = fromMesh(*Primitives::sphere());
        const Bvh::Tree t = Bvh::build(in.positions.data(), in.normals.data(), in.vertices(), in.indices.data(),
                                       in.triangles());
        const QString error = check(in, t);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        // Normals carried along with their vertices.
        for (const Bvh::Vertex &v : t.vertices)
            QVERIFY(std::abs(v.normal[0] * v.normal[0] + v.normal[1] * v.normal[1] + v.normal[2] * v.normal[2] - 1.0f) < 1e-3f);
    }

    void largeBuildTime()
    {
        const Input in = randomTriangles(250000, 3); // about the subdivided monkey's size
        QElapsedTimer timer;
        timer.start();
        const Bvh::Tree t = Bvh::build(in.positions.data(), in.normals.data(), in.vertices(), in.indices.data(),
                                       in.triangles());
        qInfo("250k triangles: %lld ms, %zu nodes, depth %d, SAH cost %.1f", timer.elapsed(), t.nodes.size(), t.depth,
              t.sahCost);
        QCOMPARE(int(t.triangles.size()), 250000);
    }
};

QTEST_GUILESS_MAIN(TestBvh)
#include "tst_bvh.moc"
