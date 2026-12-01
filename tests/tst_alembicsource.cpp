#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QtTest>

#include "engine/io/alembicsource.h"
#include "engine/io/sceneio.h"
#include "engine/scene/scene.h"

// The Alembic import's parts that don't need lune_pipeline.dll (which the tests don't load): the
// world matrices into Lune's transforms, the frame -> seconds mapping, the link in scene files.
class TestAlembicSource : public QObject
{
    Q_OBJECT

    static bool near(const QVector3D &a, const QVector3D &b, float eps = 1e-4f)
    {
        return (a - b).length() < eps;
    }

private slots:
    void decompose_data()
    {
        QTest::addColumn<QVector3D>("position");
        QTest::addColumn<QVector3D>("rotation");
        QTest::addColumn<QVector3D>("scale");
        QTest::newRow("identity") << QVector3D(0, 0, 0) << QVector3D(0, 0, 0) << QVector3D(1, 1, 1);
        QTest::newRow("moved, turned") << QVector3D(1.5f, -2, 3) << QVector3D(10, 20, 30) << QVector3D(1, 1, 1);
        QTest::newRow("scaled") << QVector3D(0, 1, 0) << QVector3D(-35, 60, 5) << QVector3D(2, 0.5f, 3);
        QTest::newRow("mirrored") << QVector3D(0, 0, 0) << QVector3D(0, 45, 0) << QVector3D(-1, 1, 1);
    }

    void decompose()
    {
        QFETCH(QVector3D, position);
        QFETCH(QVector3D, rotation);
        QFETCH(QVector3D, scale);
        Transform t;
        t.position = position;
        t.rotation = rotation;
        t.scale = scale;
        const Transform d = AlembicSource::decompose(t.matrix(), t);
        QVERIFY(near(d.position, position));
        QVERIFY(near(d.scale, scale));
        // The same matrix back (the angles may be another equivalent set).
        const QMatrix4x4 a = t.matrix(), b = d.matrix();
        for (int i = 0; i < 16; ++i)
            QVERIFY2(std::fabs(a.constData()[i] - b.constData()[i]) < 1e-4f, qPrintable(QString::number(i)));
    }

    void seconds()
    {
        AlembicLink link;
        // Houdini's convention: frame 1 at 0 s.
        QCOMPARE(AlembicSource::seconds(link, 1.0, 24.0), 0.0);
        QCOMPARE(AlembicSource::seconds(link, 25.0, 24.0), 1.0);
        link.frameOffset = 1000;
        QCOMPARE(AlembicSource::seconds(link, 1.0, 50.0), 20.0);
    }

    void linkInSceneFile()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        Scene scene;
        Entity e;
        e.name = QStringLiteral("Shot");
        e.camera = Camera {};
        e.alembic = AlembicLink { QDir(dir.path()).filePath(QStringLiteral("cache/shot.abc")), QStringLiteral("/Shot/Camera"), -10 };
        scene.createEntity(e);
        const QString path = dir.filePath(QStringLiteral("scene.lune"));
        QString error;
        QVERIFY2(SceneIO::save(scene, path, {}, &error), qPrintable(error));
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        QVERIFY(file.readAll().contains("\"file\": \"cache/shot.abc\""));

        Scene loaded;
        QStringList warnings;
        QVERIFY2(SceneIO::load(loaded, path, nullptr, &warnings, &error), qPrintable(error));
        QCOMPARE(int(loaded.entities().size()), 1);
        const Entity &l = loaded.entities().front();
        QVERIFY(l.alembic);
        QCOMPARE(QDir::cleanPath(l.alembic->file), QDir::cleanPath(e.alembic->file));
        QCOMPARE(l.alembic->object, QStringLiteral("/Shot/Camera"));
        QCOMPARE(l.alembic->frameOffset, -10);
        QVERIFY(l.camera);
    }
};

QTEST_GUILESS_MAIN(TestAlembicSource)
#include "tst_alembicsource.moc"
