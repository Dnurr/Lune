// Spectral data: the CIE tables, RGB to spectrum uplifting (Jakob-Hanika) and the table the
// build embeds in Lune.
#include <QFile>
#include <QTest>

#include <cmath>

#include "engine/spectral/spectral.h"

using namespace Spectral;

namespace
{
double maxError(const std::array<double, 3> &a, const std::array<float, 3> &b)
{
    double e = 0.0;
    for (size_t k = 0; k < 3; ++k)
        e = std::max(e, std::abs(a[k] - double(b[k])));
    return e;
}
} // namespace

class TestSpectral : public QObject
{
    Q_OBJECT

private slots:
    void cieData()
    {
        // y bar peaks at 1 at 555 nm, D65 is 100 at 560 nm.
        QCOMPARE(CieY[555 - LambdaMin], 1.0f);
        QCOMPARE(D65[560 - LambdaMin], 100.0f);
        // Known sum of the 1 nm y bar (CIE 1931 2 degree): 106.857.
        double sum = 0.0;
        for (int i = 0; i < SampleCount; ++i)
            sum += CieY[i];
        QVERIFY2(std::abs(sum - 106.857) < 1e-2, qPrintable(QString::number(sum)));
        // The matrices are inverses.
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c) {
                double v = 0.0;
                for (int k = 0; k < 3; ++k)
                    v += XyzToSrgb[r][k] * SrgbToXyz[k][c];
                QVERIFY(std::abs(v - (r == c ? 1.0 : 0.0)) < 1e-9);
            }
    }

    void whiteIsWhite()
    {
        // The flat spectrum 1 under D65 is linear sRGB white.
        const std::array<double, 3> white = spectrumToSrgb({ 0.0f, 0.0f, 1e9f });
        for (double v : white)
            QVERIFY2(std::abs(v - 1.0) < 2e-3, qPrintable(QString::number(v)));
    }

    void grays()
    {
        Rgb2SpecTable t;
        t.res = 2; // not read for grays
        for (float g : { 0.02f, 0.3f, 0.5f, 0.9f }) {
            const Coefficients c = t.fetch({ g, g, g });
            for (double lambda : { 380.0, 550.0, 700.0 })
                QVERIFY(std::abs(evalSpectrum(c, lambda) - g) < 1e-5);
        }
        // Black and white stay finite, just off 0 and 1.
        QVERIFY(std::isfinite(t.fetch({ 0.0f, 0.0f, 0.0f })[2]));
        QVERIFY(evalSpectrum(t.fetch({ 1.0f, 1.0f, 1.0f }), 600.0) > 0.999);
    }

    void optimize()
    {
        for (const std::array<double, 3> &rgb : std::vector<std::array<double, 3>> {
                 { 0.8, 0.2, 0.1 }, { 0.1, 0.6, 0.3 }, { 0.2, 0.3, 0.9 }, { 0.9, 0.9, 0.2 }, { 0.05, 0.02, 0.03 } }) {
            const Coefficients c = optimizeCoefficients(rgb);
            const std::array<double, 3> back = spectrumToSrgb(c);
            const std::array<float, 3> want { float(rgb[0]), float(rgb[1]), float(rgb[2]) };
            QVERIFY2(maxError(back, want) < 1e-3, qPrintable(QString("%1 %2 %3").arg(back[0]).arg(back[1]).arg(back[2])));
            for (int lambda = LambdaMin; lambda <= LambdaMax; lambda += 10) {
                const double s = evalSpectrum(c, lambda);
                QVERIFY(s >= 0.0 && s <= 1.0);
            }
        }
    }

    void serializeRoundTrip()
    {
        const Rgb2SpecTable t = buildRgb2SpecTable(6);
        const std::vector<char> bytes = serialize(t);
        Rgb2SpecTable back;
        std::string error;
        QVERIFY2(deserialize(bytes.data(), bytes.size(), &back, &error), error.c_str());
        QCOMPARE(back.res, 6);
        QVERIFY(back.data == t.data);
        QVERIFY(back.scale == t.scale);

        std::vector<char> bad = bytes;
        bad[0] = 'X';
        QVERIFY(!deserialize(bad.data(), bad.size(), &back, &error));
        QVERIFY(!deserialize(bytes.data(), bytes.size() - 4, &back, &error));
    }

    // The table Lune embeds: every color of a grid over the RGB cube comes back from its
    // spectrum (interpolated from the table, integrated under D65).
    void builtTable()
    {
        QFile file(QStringLiteral(LUNE_RGB2SPEC_TABLE));
        QVERIFY2(file.open(QIODevice::ReadOnly), LUNE_RGB2SPEC_TABLE);
        const QByteArray bytes = file.readAll();
        Rgb2SpecTable t;
        std::string error;
        QVERIFY2(deserialize(bytes.constData(), size_t(bytes.size()), &t, &error), error.c_str());
        QCOMPARE(t.res, 64);

        double worst = 0.0;
        std::array<float, 3> worstRgb {};
        constexpr int n = 12;
        for (int r = 0; r <= n; ++r)
            for (int g = 0; g <= n; ++g)
                for (int b = 0; b <= n; ++b) {
                    const std::array<float, 3> rgb { float(r) / n, float(g) / n, float(b) / n };
                    const double e = maxError(spectrumToSrgb(t.fetch(rgb)), rgb);
                    if (e > worst) {
                        worst = e;
                        worstRgb = rgb;
                    }
                }
        qInfo("worst round trip error %.5f at (%.3f, %.3f, %.3f)", worst, worstRgb[0], worstRgb[1], worstRgb[2]);
        QVERIFY(worst < 2e-3);
    }
};

QTEST_GUILESS_MAIN(TestSpectral)
#include "tst_spectral.moc"
