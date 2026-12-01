#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QtTest>

#include "engine/io/sceneio.h"
#include "engine/io/vdbsequence.h"
#include "engine/scene/scene.h"

// VDB sequences (engine/io/vdbsequence.h): from a timeline frame to the file's name, the range on
// disk, and a Fluid Volume in File mode through a scene file. Reading the files needs
// lune_pipeline.dll, which the tests don't load.
class TestVdbSequence : public QObject
{
    Q_OBJECT

private slots:
    void frameFile()
    {
        QCOMPARE(VdbSequence::frameFile(QStringLiteral("C:/sim/pyro.0001.vdb"), 42), QStringLiteral("C:/sim/pyro.0042.vdb"));
        QCOMPARE(VdbSequence::frameFile(QStringLiteral("C:/sim/pyro_12.vdb"), 7), QStringLiteral("C:/sim/pyro_07.vdb"));
        // More digits than the padding: all of them.
        QCOMPARE(VdbSequence::frameFile(QStringLiteral("C:/sim/pyro.001.vdb"), 1234), QStringLiteral("C:/sim/pyro.1234.vdb"));
        // Digits in the folder or the name's start don't count; only those right before .vdb.
        QCOMPARE(VdbSequence::frameFile(QStringLiteral("C:/sim2/v2pyro.0005.VDB"), 6), QStringLiteral("C:/sim2/v2pyro.0006.VDB"));
        // No number: a single file, the same at every frame.
        QCOMPARE(VdbSequence::frameFile(QStringLiteral("C:/sim/smoke.vdb"), 9), QStringLiteral("C:/sim/smoke.vdb"));
    }

    void frameNumber()
    {
        QCOMPARE(VdbSequence::frameNumber(QStringLiteral("pyro.0042.vdb")), 42);
        QCOMPARE(VdbSequence::frameNumber(QStringLiteral("smoke.vdb")), -1);
    }

    void range()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        for (const char *name : { "pyro.0003.vdb", "pyro.0004.vdb", "pyro.0010.vdb", "other.0001.vdb", "pyrox.0001.vdb" }) {
            QFile f(dir.filePath(QString::fromLatin1(name)));
            QVERIFY(f.open(QIODevice::WriteOnly));
        }
        int first = 0, last = 0;
        QVERIFY(VdbSequence::range(dir.filePath(QStringLiteral("pyro.0004.vdb")), &first, &last));
        QCOMPARE(first, 3);
        QCOMPARE(last, 10);
        QVERIFY(!VdbSequence::range(dir.filePath(QStringLiteral("single.vdb")), &first, &last));
    }

    void missingFile()
    {
        // A file that isn't there: a frame with no voxels and the reason, not a failure.
        const VdbFramePtr frame = VdbCache::read(QStringLiteral("C:/nowhere/pyro.0001.vdb"), 64);
        QVERIFY(frame);
        QCOMPARE(frame->nx, 0);
        QVERIFY(!frame->error.isEmpty());
    }

    void fileModeInSceneFile()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        Scene scene;
        Entity e;
        e.name = QStringLiteral("Pyro");
        FluidVolume f;
        f.mode = FluidVolume::File;
        f.file = QDir(dir.path()).filePath(QStringLiteral("cache/pyro.0001.vdb"));
        f.frameOffset = -1000;
        f.resolution = 200;
        e.fluid = f;
        scene.createEntity(e);
        const QString path = dir.filePath(QStringLiteral("scene.lune"));
        QString error;
        QVERIFY2(SceneIO::save(scene, path, {}, &error), qPrintable(error));

        // Relative to the scene in the file.
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QByteArray text = file.readAll();
        QVERIFY(text.contains("\"file.file\": \"cache/pyro.0001.vdb\""));

        Scene loaded;
        QVERIFY2(SceneIO::load(loaded, path, nullptr, nullptr, &error), qPrintable(error));
        QCOMPARE(int(loaded.entities().size()), 1);
        const Entity &l = loaded.entities().front();
        QVERIFY(l.fluid);
        QCOMPARE(l.fluid->mode, FluidVolume::File);
        QCOMPARE(QDir::cleanPath(l.fluid->file), QDir::cleanPath(f.file));
        QCOMPARE(l.fluid->frameOffset, -1000);
        QCOMPARE(l.fluid->resolution, 200);
    }
};

QTEST_GUILESS_MAIN(TestVdbSequence)
#include "tst_vdbsequence.moc"
