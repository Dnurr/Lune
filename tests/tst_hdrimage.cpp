// Radiance HDR files: round trip, run-length encoded scanlines, bad files. The environment's
// importance sampling tables (EnvironmentDistribution).
#include <QFile>
#include <QTemporaryDir>
#include <QTest>

#include "engine/io/hdrimage.h"
#include "engine/render/envdistribution.h"

#include <cmath>

namespace
{
void writeFile(const QString &path, const QByteArray &content)
{
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(content);
}

// The first index whose inclusive CDF value is above u (what path_trace.comp's search finds).
int search(const EnvironmentDistribution &d, int y, int count, float u)
{
    int lo = 0, hi = count - 1;
    while (lo < hi) {
        const int mid = (lo + hi) / 2;
        if (d.at(mid, y) > u)
            hi = mid;
        else
            lo = mid + 1;
    }
    return lo;
}

HdrImage filled(int width, int height, float value)
{
    HdrImage image;
    image.width = width;
    image.height = height;
    image.pixels.assign(size_t(width) * size_t(height) * 3, value);
    return image;
}

float *pixelOf(HdrImage &image, int x, int y)
{
    return image.pixels.data() + (size_t(y) * size_t(image.width) + size_t(x)) * 3;
}

QByteArray header(int width, int height)
{
    return "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\nEXPOSURE=1.0\n\n-Y " + QByteArray::number(height) + " +X "
        + QByteArray::number(width) + "\n";
}
} // namespace

class TestHdrImage : public QObject
{
    Q_OBJECT

private slots:
    void roundTrip()
    {
        HdrImage image;
        image.width = 3;
        image.height = 2;
        image.pixels = { 1.0f, 0.5f, 0.25f, 0, 0, 0, 100.0f, 2.0f, 0.001f, //
                         0.75f, 0.75f, 0.75f, 4.0f, 0, 0, 0, 0, 1e-6f };
        QTemporaryDir dir;
        const QString path = dir.filePath("image.hdr");
        QString error;
        QVERIFY2(HdrIO::save(image, path, &error), qPrintable(error));

        const HdrImage loaded = HdrIO::load(path, &error);
        QVERIFY2(!loaded.isNull(), qPrintable(error));
        QCOMPARE(loaded.width, 3);
        QCOMPARE(loaded.height, 2);
        for (size_t i = 0; i < image.pixels.size(); ++i) {
            // RGBE keeps 8 bits of mantissa relative to the brightest channel of the pixel.
            const size_t first = i - i % 3;
            const float brightest = std::max({ image.pixels[first], image.pixels[first + 1], image.pixels[first + 2] });
            QVERIFY2(std::abs(loaded.pixels[i] - image.pixels[i]) <= brightest / 128.0f,
                     qPrintable(QStringLiteral("value %1: %2 != %3").arg(i).arg(loaded.pixels[i]).arg(image.pixels[i])));
        }
        QCOMPARE(loaded.pixel(0, 0)[0], 1.0f); // exact for powers of two
        QCOMPARE(loaded.pixel(1, 0)[0], 0.0f); // row 0 is the top row
        QCOMPARE(loaded.pixel(1, 1)[0], 4.0f);
        QCOMPARE(loaded.pixel(0, 1)[0], 0.75f);
    }

    void runLengthEncoded()
    {
        // One 8-pixel scanline: red is a run of 8 x 128, green 8 literals, blue a run,
        // exponent a run of 129 (scale 1/128): pixels (1, i/128, 0.5).
        QByteArray data = header(8, 1);
        data += QByteArray("\x02\x02\x00\x08", 4);
        data += QByteArray("\x88\x80", 2);                                // R: run of 8
        data += QByteArray("\x08\x00\x01\x02\x03\x04\x05\x06\x07", 9);   // G: 8 literals
        data += QByteArray("\x88\x40", 2);                                // B: run of 8
        data += QByteArray("\x88\x81", 2);                                // E: run of 8
        QTemporaryDir dir;
        const QString path = dir.filePath("rle.hdr");
        writeFile(path, data);

        QString error;
        const HdrImage image = HdrIO::load(path, &error);
        QVERIFY2(!image.isNull(), qPrintable(error));
        QCOMPARE(image.width, 8);
        for (int x = 0; x < 8; ++x) {
            QCOMPARE(image.pixel(x, 0)[0], 1.0f);
            QCOMPARE(image.pixel(x, 0)[1], x / 128.0f);
            QCOMPARE(image.pixel(x, 0)[2], 0.5f);
        }
    }

    void badFiles_data()
    {
        QTest::addColumn<QByteArray>("content");
        QTest::newRow("not hdr") << QByteArray("P6\n1 1\n255\nabc");
        QTest::newRow("no header end") << QByteArray("#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n");
        QTest::newRow("xyz format") << QByteArray("#?RADIANCE\nFORMAT=32-bit_rle_xyze\n\n-Y 1 +X 1\nabcd");
        QTest::newRow("flipped orientation") << QByteArray("#?RADIANCE\n\n+Y 1 +X 1\nabcd");
        QTest::newRow("truncated") << header(4, 4) + QByteArray(10, '\x01');
        QTest::newRow("run too long") << header(8, 1) + QByteArray("\x02\x02\x00\x08\x90\x01", 6);
    }

    void badFiles()
    {
        QFETCH(QByteArray, content);
        QTemporaryDir dir;
        const QString path = dir.filePath("bad.hdr");
        writeFile(path, content);
        QString error;
        QVERIFY(HdrIO::load(path, &error).isNull());
        QVERIFY(!error.isEmpty());
    }

    void downscale()
    {
        HdrImage image;
        image.width = 5; // odd: the last column is dropped
        image.height = 2;
        for (int i = 0; i < 10; ++i)
            image.pixels.insert(image.pixels.end(), { float(i), 1.0f, 0.0f });
        const HdrImage half = downscaled(image, 4);
        QCOMPARE(half.width, 2);
        QCOMPARE(half.height, 1);
        QCOMPARE(half.pixel(0, 0)[0], (0 + 1 + 5 + 6) / 4.0f);
        QCOMPARE(half.pixel(1, 0)[0], (2 + 3 + 7 + 8) / 4.0f);
        QCOMPARE(half.pixel(1, 0)[1], 1.0f);
        QCOMPARE(downscaled(image, 8).width, 5); // already small enough
    }

    void missingFile()
    {
        QString error;
        QVERIFY(HdrIO::load(QStringLiteral("does/not/exist.hdr"), &error).isNull());
        QVERIFY(error.contains(QStringLiteral("exist.hdr")));
    }

    void distributionTables()
    {
        constexpr int W = EnvironmentDistribution::Width, H = EnvironmentDistribution::Height;
        HdrImage image = filled(512, 256, 1.0f);
        for (int y = 0; y < image.height; ++y) // some variation along the rows
            for (int x = 0; x < image.width; ++x)
                pixelOf(image, x, y)[1] = float((x * 7 + y * 3) % 11);
        const EnvironmentDistribution d = EnvironmentDistribution::build(image);
        QCOMPARE(d.texels.size(), size_t(W) * size_t(H + 1));
        // Every CDF rises and ends at exactly 1: the rows', then the marginal one.
        for (int y = 0; y <= H; ++y) {
            const int count = y < H ? W : H;
            for (int x = 1; x < count; ++x)
                QVERIFY2(d.at(x, y) >= d.at(x - 1, y), qPrintable(QStringLiteral("row %1, column %2").arg(y).arg(x)));
            QVERIFY(d.at(0, y) >= 0.0f);
            QCOMPARE(d.at(count - 1, y), 1.0f);
        }
    }

    void distributionWeighsSolidAngle()
    {
        // A uniform sky: the columns are equally likely, the rows as likely as their solid angle
        // (sin of the polar angle): the equator's row about 1 / sin(half a row) times a pole's.
        constexpr int W = EnvironmentDistribution::Width, H = EnvironmentDistribution::Height;
        const EnvironmentDistribution d = EnvironmentDistribution::build(filled(64, 32, 2.0f));
        QVERIFY(std::abs(d.at(W / 2 - 1, 100) - 0.5f) < 1e-5f);
        auto rowProbability = [&](int y) { return d.at(y, H) - (y > 0 ? d.at(y - 1, H) : 0.0f); };
        const double ratio = rowProbability(H / 2) / rowProbability(0);
        const double expected = std::sin((H / 2 + 0.5) / H * 3.14159265358979) / std::sin(0.5 / H * 3.14159265358979);
        QVERIFY2(std::abs(ratio / expected - 1.0) < 1e-2, qPrintable(QString::number(ratio)));
    }

    void distributionFindsTheSun()
    {
        // A dim sky with a bright texel: most samples land on it.
        constexpr int W = EnvironmentDistribution::Width, H = EnvironmentDistribution::Height;
        // (Dim enough: two million texels of sky add up, at 0.01 to a quarter of the light.)
        HdrImage image = filled(W, H, 0.0001f);
        float *sun = pixelOf(image, 300, 200);
        sun[0] = sun[1] = sun[2] = 60000.0f;
        const EnvironmentDistribution d = EnvironmentDistribution::build(image);
        for (float u : { 0.2f, 0.5f, 0.8f }) {
            const int y = search(d, H, H, u);
            QCOMPARE(y, 200);
            QCOMPARE(search(d, y, W, u), 300);
        }
    }

    void distributionOfABlackSky()
    {
        // No light anywhere: uniform tables, every texel still reachable.
        constexpr int W = EnvironmentDistribution::Width, H = EnvironmentDistribution::Height;
        const EnvironmentDistribution d = EnvironmentDistribution::build(filled(16, 8, 0.0f));
        QVERIFY(std::abs(d.at(W / 4 - 1, 3) - 0.25f) < 1e-5f);
        QVERIFY(std::abs(d.at(H / 2 - 1, H) - 0.5f) < 1e-5f);
        QVERIFY(std::isfinite(d.at(0, 0)) && d.at(0, 0) > 0.0f);
    }
};

QTEST_GUILESS_MAIN(TestHdrImage)
#include "tst_hdrimage.moc"
