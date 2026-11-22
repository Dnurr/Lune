// The Mitsuba export: files, what the XML says for glass, dispersion and lights, the meshes.
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QTest>

#include <cmath>

#include "engine/io/mitsubaexport.h"
#include "engine/material/nodelibrary.h"
#include "engine/render/camera.h"
#include "engine/scene/primitives.h"
#include "engine/scene/scene.h"

namespace
{
QString readText(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
}

// "element vertex N" / "element face N" of a PLY header.
int plyCount(const QString &path, const QString &element)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return -1;
    while (!f.atEnd()) {
        const QString line = QString::fromLatin1(f.readLine()).trimmed();
        if (line.startsWith(QStringLiteral("element ") + element + QLatin1Char(' ')))
            return line.section(QLatin1Char(' '), 2).toInt();
        if (line == QLatin1String("end_header"))
            break;
    }
    return -1;
}
} // namespace

class TestMitsubaExport : public QObject
{
    Q_OBJECT

private slots:
    void cauchyMatchesAbbe()
    {
        // n(587.6 nm) is the ior; (n_d - 1) / (n_F - n_C) is 20 / dispersion.
        double a = 0.0, b = 0.0;
        MitsubaExport::cauchy(1.5f, 0.4f, &a, &b);
        auto n = [&](double nm) { return a + b / (nm * nm * 1e-6); };
        QVERIFY(std::abs(n(587.6) - 1.5) < 1e-6);
        QVERIFY(std::abs((n(587.6) - 1.0) / (n(486.1) - n(656.3)) - 20.0 / 0.4) < 1e-4);
        MitsubaExport::cauchy(1.5f, 0.0f, &a, &b);
        QCOMPARE(b, 0.0);
    }

    void glassScene()
    {
        Scene scene;
        Material glass;
        glass.name = QStringLiteral("Glass");
        glass.alphaMode = AlphaMode::Blend;
        glass.graph = Material::defaultGraph();
        GraphNode &out = glass.graph.nodes.front();
        QCOMPARE(out.type, QString::fromLatin1(NodeLibrary::OutputType));
        out.values[QStringLiteral("transmission")] = 1.0f;
        out.values[QStringLiteral("ior")] = 1.6f;
        out.values[QStringLiteral("dispersion")] = 0.5f;
        out.values[QStringLiteral("roughness")] = 0.0f;
        out.values[QStringLiteral("attenuationColor")] = QVector3D(1.0f, 0.5f, 0.25f);
        out.values[QStringLiteral("attenuationDistance")] = 2.0f;
        const MaterialId glassId = scene.addMaterial(glass);

        Entity cube;
        cube.name = QStringLiteral("Cube");
        cube.mesh = Primitives::cube();
        cube.transform.position = QVector3D(1, 2, 3);
        cube.transform.scale = QVector3D(-1, 1, 1); // mirrored: the faces must still face out
        cube.setMaterial(0, glassId);
        scene.createEntity(cube);

        Entity hidden;
        hidden.name = QStringLiteral("Hidden");
        hidden.mesh = Primitives::sphere();
        hidden.visible = false;
        scene.createEntity(hidden);

        Entity lamp;
        lamp.name = QStringLiteral("Lamp");
        lamp.light = Light();
        lamp.light->type = Light::Point;
        lamp.light->size = 0.0f;
        lamp.light->intensity = 5.0f;
        lamp.transform.position = QVector3D(0, 4, 0);
        scene.createEntity(lamp);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QStringList warnings;
        QString error;
        OrbitCamera camera;
        QVERIFY2(MitsubaExport::write(scene, camera, QSize(320, 180), true, dir.path(), &warnings, &error),
                 qPrintable(error));

        const QString xml = readText(dir.filePath(QStringLiteral("scene.xml")));
        QVERIFY(xml.contains(QStringLiteral("<scene version=\"3.0.0\">")));
        // One shape: the hidden sphere is left out.
        QCOMPARE(xml.count(QStringLiteral("<shape type=\"ply\">")), 1);
        QVERIFY(QFile::exists(dir.filePath(QStringLiteral("meshes/000.ply"))));
        QVERIFY(!QFile::exists(dir.filePath(QStringLiteral("meshes/001.ply"))));
        QVERIFY(QFile::exists(dir.filePath(QStringLiteral("environment.hdr"))));
        // Dispersive glass: a dielectric whose ior is a parameter, defaulting to the ior.
        QVERIFY(xml.contains(QStringLiteral("<default name=\"ior_0\" value=\"1.60000002\"/>")));
        QVERIFY(xml.contains(QStringLiteral("<bsdf type=\"dielectric\">")));
        QVERIFY(xml.contains(QStringLiteral("value=\"$ior_0\"")));
        // Absorption: an interior medium (volpath), and a point light of size 0 as a point.
        QVERIFY(xml.contains(QStringLiteral("<medium type=\"homogeneous\" name=\"interior\">")));
        QVERIFY(xml.contains(QStringLiteral("<integrator type=\"volpath\">")));
        QVERIFY(xml.contains(QStringLiteral("<emitter type=\"point\">")));
        QVERIFY(xml.contains(QStringLiteral("<rgb name=\"intensity\" value=\"5, 5, 5\"/>")));
        // No environment entity: Lune shows the editor sky, so the environment is hidden.
        QVERIFY(xml.contains(QStringLiteral("<boolean name=\"hide_emitters\" value=\"true\"/>")));
        // The markers the comparison splits the emitters with, around the right ones.
        const qsizetype envBegin = xml.indexOf(QStringLiteral("<!-- lune:environment begin -->"));
        const qsizetype envEnd = xml.indexOf(QStringLiteral("<!-- lune:environment end -->"));
        const qsizetype lightsBegin = xml.indexOf(QStringLiteral("<!-- lune:lights begin -->"));
        const qsizetype lightsEnd = xml.indexOf(QStringLiteral("<!-- lune:lights end -->"));
        QVERIFY(envBegin >= 0 && envEnd > envBegin && lightsBegin > envEnd && lightsEnd > lightsBegin);
        QVERIFY(xml.mid(envBegin, envEnd - envBegin).contains(QStringLiteral("type=\"envmap\"")));
        QVERIFY(xml.mid(lightsBegin, lightsEnd - lightsBegin).contains(QStringLiteral("<emitter type=\"point\">")));

        // The cube's 24 vertices and 12 triangles.
        const QString ply = dir.filePath(QStringLiteral("meshes/000.ply"));
        QCOMPARE(plyCount(ply, QStringLiteral("vertex")), 24);
        QCOMPARE(plyCount(ply, QStringLiteral("face")), 12);

        QFile infoFile(dir.filePath(QStringLiteral("lune_mitsuba.json")));
        QVERIFY(infoFile.open(QIODevice::ReadOnly));
        const QJsonObject info = QJsonDocument::fromJson(infoFile.readAll()).object();
        QCOMPARE(info["width"].toInt(), 320);
        QCOMPARE(info["height"].toInt(), 180);
        QCOMPARE(info["media"].toBool(), true);
        const QJsonArray dispersive = info["dispersive"].toArray();
        QCOMPARE(dispersive.size(), 1);
        double a = 0.0, b = 0.0;
        MitsubaExport::cauchy(1.6f, 0.5f, &a, &b);
        QCOMPARE(dispersive[0].toObject()["parameter"].toString(), QStringLiteral("ior_0"));
        QVERIFY(std::abs(dispersive[0].toObject()["a"].toDouble() - a) < 1e-9);
        QVERIFY(std::abs(dispersive[0].toObject()["b"].toDouble() - b) < 1e-9);
    }

    void defaultSun()
    {
        // No light: the renderer's default sun, so both renders are lit the same.
        Scene scene;
        Entity cube;
        cube.mesh = Primitives::cube();
        scene.createEntity(cube);
        QTemporaryDir dir;
        QString error;
        QVERIFY2(MitsubaExport::write(scene, OrbitCamera(), QSize(64, 64), true, dir.path(), nullptr, &error),
                 qPrintable(error));
        const QString xml = readText(dir.filePath(QStringLiteral("scene.xml")));
        QVERIFY(xml.contains(QStringLiteral("<emitter type=\"directional\">")));
        QVERIFY(xml.contains(QStringLiteral("<rgb name=\"irradiance\" value=\"3, 3, 3\"/>")));
        QVERIFY(xml.contains(QStringLiteral("<integrator type=\"path\">")));
        QVERIFY(xml.contains(QStringLiteral("<bsdf type=\"principled\">")));
    }
};

QTEST_GUILESS_MAIN(TestMitsubaExport)
#include "tst_mitsubaexport.moc"
