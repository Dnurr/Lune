// Curves (engine/scene/curve.h): sampling, the nearest point, saving and undo; and copy and
// paste of entities (SceneIO::copyEntities), which carries curves like everything else.
#include <QTemporaryDir>
#include <QTest>
#include <QUndoStack>

#include <cmath>

#include "engine/io/sceneio.h"
#include "engine/scene/curve.h"
#include "engine/scene/primitives.h"
#include "engine/scene/scene.h"
#include "frontend/core/commands.h"

class TestCurve : public QObject
{
    Q_OBJECT

private slots:
    void polylineSamplesArePoints();
    void smoothPassesThroughPoints();
    void closedComesBack();
    void tooFewPoints();
    void nearestOnPolyline();
    void newPoints();
    void savedAndLoaded();
    void pointsUndo();
};

namespace
{
Curve line(std::vector<QVector3D> points, Curve::Type type = Curve::Polyline, bool closed = false)
{
    Curve c;
    c.points = std::move(points);
    c.type = type;
    c.closed = closed;
    return c;
}
} // namespace

void TestCurve::polylineSamplesArePoints()
{
    const auto s = CurveMath::sample(line({ { 0, 0, 0 }, { 3, 0, 0 }, { 3, 4, 0 } }));
    QCOMPARE(s.size(), size_t(3));
    QCOMPARE(s[1].position, QVector3D(3, 0, 0));
    QCOMPARE(s[1].length, 3.0f);
    QCOMPARE(s[2].length, 7.0f);
}

void TestCurve::smoothPassesThroughPoints()
{
    const Curve c = line({ { 0, 0, 0 }, { 1, 1, 0 }, { 2, 0, 0 }, { 3, 1, 0 } }, Curve::Smooth);
    const auto s = CurveMath::sample(c);
    QCOMPARE(s.size(), size_t(3 * CurveMath::SmoothSamples + 1));
    for (int k = 0; k < 4; ++k)
        QCOMPARE(s[size_t(k * CurveMath::SmoothSamples)].position, c.points[size_t(k)]);
    // Smooth: longer than the straight lines between the points, never shorter.
    QVERIFY(s.back().length > 3.0f * std::sqrt(2.0f));
    // Increasing lengths.
    for (size_t i = 1; i < s.size(); ++i)
        QVERIFY(s[i].length >= s[i - 1].length);
}

void TestCurve::closedComesBack()
{
    const auto s = CurveMath::sample(line({ { 0, 0, 0 }, { 1, 0, 0 }, { 1, 1, 0 } }, Curve::Polyline, true));
    QCOMPARE(s.size(), size_t(4));
    QCOMPARE(s.back().position, QVector3D(0, 0, 0));
    QVERIFY(std::abs(s.back().length - (2.0f + std::sqrt(2.0f))) < 1e-5f);
}

void TestCurve::tooFewPoints()
{
    QVERIFY(CurveMath::sample(line({ { 1, 2, 3 } })).empty());
    QVERIFY(!CurveMath::nearest({}, QVector3D(), nullptr, nullptr, nullptr));
}

void TestCurve::nearestOnPolyline()
{
    const auto s = CurveMath::sample(line({ { 0, 0, 0 }, { 4, 0, 0 }, { 4, 4, 0 } }));
    QVector3D p, t;
    float along = 0.0f;
    QVERIFY(CurveMath::nearest(s, QVector3D(1, 2, 0), &p, &t, &along));
    QCOMPARE(p, QVector3D(1, 0, 0));
    QCOMPARE(t, QVector3D(1, 0, 0));
    QCOMPARE(along, 1.0f / 8.0f);
    QVERIFY(CurveMath::nearest(s, QVector3D(6, 3, 0), &p, &t, &along));
    QCOMPARE(p, QVector3D(4, 3, 0));
    QCOMPARE(t, QVector3D(0, 1, 0));
    QCOMPARE(along, 7.0f / 8.0f);
}

void TestCurve::newPoints()
{
    const Curve c = line({ { 0, 0, 0 }, { 1, 0, 0 }, { 1, 2, 0 } });
    QCOMPARE(CurveMath::extended(c), QVector3D(1, 4, 0));
    QCOMPARE(CurveMath::between(c, 0), QVector3D(0.5f, 0, 0));
    QCOMPARE(CurveMath::between(c, 2), QVector3D(1, 4, 0)); // past the end of an open curve
}

void TestCurve::savedAndLoaded()
{
    QTemporaryDir dir;
    const QString path = dir.filePath("curve.lune");
    Scene scene;
    Entity e;
    e.name = "Path";
    e.curve = line({ { 0, 0, 0 }, { 1, 2, 3 }, { -1, 0.5f, 2 } }, Curve::Smooth, true);
    scene.createEntity(e);
    QString error;
    QVERIFY2(SceneIO::save(scene, path, QJsonObject(), &error), qPrintable(error));
    Scene loaded;
    QStringList warnings;
    QVERIFY2(SceneIO::load(loaded, path, nullptr, &warnings, &error), qPrintable(error));
    QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
    QCOMPARE(loaded.entities().size(), size_t(1));
    QVERIFY(loaded.entities()[0].curve);
    QCOMPARE(*loaded.entities()[0].curve, *e.curve);
}

void TestCurve::pointsUndo()
{
    Scene scene;
    Entity e;
    e.curve = Curve {};
    const EntityId id = scene.createEntity(e);
    const std::vector<QVector3D> before = e.curve->points;
    std::vector<QVector3D> after = before;
    after.push_back({ 5, 5, 5 });
    QUndoStack undo;
    undo.push(new SetCurvePointsCommand(&scene, id, before, after, "Add Curve Point"));
    QCOMPARE(scene.entity(id)->curve->points, after);
    undo.undo();
    QCOMPARE(scene.entity(id)->curve->points, before);
}

// Copy and paste go through the same document as files (SceneIO::copyEntities).
class TestCopyPaste : public QObject
{
    Q_OBJECT

private slots:
    void copiesTheEntityAndItsMaterial()
    {
        Scene scene;
        Material m;
        m.name = "Glass";
        const MaterialId mat = scene.addMaterial(m);
        Material other;
        other.name = "Unused";
        scene.addMaterial(other);
        Entity cube;
        cube.name = "Cube";
        cube.mesh = Primitives::cube();
        cube.transform.position = QVector3D(1, 2, 3);
        cube.collider = ParticleCollider {};
        cube.setMaterial(0, mat);
        const EntityId id = scene.createEntity(cube);
        Entity path;
        path.name = "Path";
        path.curve = Curve {};
        scene.createEntity(path);

        const QByteArray data = SceneIO::copyEntities(scene, { id });
        std::vector<Entity> entities;
        std::vector<Material> materials;
        QStringList warnings;
        QVERIFY(SceneIO::pasteEntities(data, &entities, &materials, &warnings));
        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
        QCOMPARE(entities.size(), size_t(1)); // the selected one only
        QCOMPARE(entities[0].name, QStringLiteral("Cube"));
        QCOMPARE(entities[0].transform.position, QVector3D(1, 2, 3));
        QVERIFY(entities[0].collider);
        QCOMPARE(entities[0].mesh, Primitives::cube());
        QCOMPARE(entities[0].material(0), mat);
        QCOMPARE(materials.size(), size_t(1)); // the material it uses only
        QCOMPARE(materials[0].name, QStringLiteral("Glass"));
    }

    void notADocument()
    {
        std::vector<Entity> entities;
        std::vector<Material> materials;
        QVERIFY(!SceneIO::pasteEntities("hello", &entities, &materials));
        QVERIFY(!SceneIO::pasteEntities("{\"format\":\"something\"}", &entities, &materials));
    }
};

int main(int argc, char **argv)
{
    int status = 0;
    {
        TestCurve t;
        status |= QTest::qExec(&t, argc, argv);
    }
    {
        TestCopyPaste t;
        status |= QTest::qExec(&t, argc, argv);
    }
    return status;
}
#include "tst_curve.moc"
