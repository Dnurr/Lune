#include "curve.h"

#include <algorithm>
#include <cmath>

namespace
{
// The control points around segment i (from point i to point i + 1): its two ends and their
// neighbours, wrapping around a closed curve, mirrored past the ends of an open one.
void neighbours(const Curve &c, int i, QVector3D q[4])
{
    const int n = int(c.points.size());
    auto point = [&](int k) -> QVector3D {
        if (c.closed)
            return c.points[size_t(((k % n) + n) % n)];
        if (k < 0)
            return 2.0f * c.points[0] - c.points[1];
        if (k >= n)
            return 2.0f * c.points[size_t(n - 1)] - c.points[size_t(n - 2)];
        return c.points[size_t(k)];
    };
    for (int k = 0; k < 4; ++k)
        q[k] = point(i - 1 + k);
}

// Centripetal Catmull-Rom between q[1] and q[2], at u = 0..1 (Barry and Goldman's pyramid).
QVector3D catmullRom(const QVector3D q[4], float u)
{
    auto knot = [](const QVector3D &a, const QVector3D &b) { return std::max(std::sqrt((b - a).length()), 1e-4f); };
    const float t0 = 0.0f, t1 = t0 + knot(q[0], q[1]), t2 = t1 + knot(q[1], q[2]), t3 = t2 + knot(q[2], q[3]);
    const float t = t1 + (t2 - t1) * u;
    const QVector3D a1 = q[0] * ((t1 - t) / (t1 - t0)) + q[1] * ((t - t0) / (t1 - t0));
    const QVector3D a2 = q[1] * ((t2 - t) / (t2 - t1)) + q[2] * ((t - t1) / (t2 - t1));
    const QVector3D a3 = q[2] * ((t3 - t) / (t3 - t2)) + q[3] * ((t - t2) / (t3 - t2));
    const QVector3D b1 = a1 * ((t2 - t) / (t2 - t0)) + a2 * ((t - t0) / (t2 - t0));
    const QVector3D b2 = a2 * ((t3 - t) / (t3 - t1)) + a3 * ((t - t1) / (t3 - t1));
    return b1 * ((t2 - t) / (t2 - t1)) + b2 * ((t - t1) / (t2 - t1));
}

QVector3D onSegment(const Curve &c, int i, float u)
{
    const int n = int(c.points.size());
    const QVector3D &a = c.points[size_t(i)], &b = c.points[size_t((i + 1) % n)];
    if (c.type == Curve::Polyline)
        return a + (b - a) * u;
    QVector3D q[4];
    neighbours(c, i, q);
    return catmullRom(q, u);
}
} // namespace

namespace CurveMath
{
std::vector<Sample> sample(const Curve &curve)
{
    std::vector<Sample> out;
    const int n = int(curve.points.size());
    if (n < 2)
        return out;
    const int segments = curve.closed ? n : n - 1;
    const int per = curve.type == Curve::Smooth ? SmoothSamples : 1;
    out.reserve(size_t(segments * per + 1));
    out.push_back({ curve.points[0], 0.0f });
    for (int i = 0; i < segments; ++i) {
        for (int k = 1; k <= per; ++k) {
            const QVector3D p = k == per ? curve.points[size_t((i + 1) % n)] : onSegment(curve, i, float(k) / float(per));
            out.push_back({ p, out.back().length + (p - out.back().position).length() });
        }
    }
    return out;
}

bool nearest(const std::vector<Sample> &samples, const QVector3D &x, QVector3D *point, QVector3D *tangent, float *t)
{
    if (samples.empty())
        return false;
    float best = INFINITY, along = 0.0f;
    QVector3D bestPoint = samples[0].position, bestTangent(1.0f, 0.0f, 0.0f);
    for (size_t i = 0; i + 1 < samples.size(); ++i) {
        const QVector3D a = samples[i].position, ab = samples[i + 1].position - a;
        const float len2 = QVector3D::dotProduct(ab, ab);
        const float u = len2 > 0.0f ? std::clamp(QVector3D::dotProduct(x - a, ab) / len2, 0.0f, 1.0f) : 0.0f;
        const QVector3D p = a + ab * u;
        const float d2 = (x - p).lengthSquared();
        if (d2 < best && len2 > 0.0f) {
            best = d2;
            bestPoint = p;
            bestTangent = ab / std::sqrt(len2);
            along = samples[i].length + (samples[i + 1].length - samples[i].length) * u;
        }
    }
    const float total = samples.back().length;
    if (point)
        *point = bestPoint;
    if (tangent)
        *tangent = bestTangent;
    if (t)
        *t = total > 0.0f ? along / total : 0.0f;
    return true;
}

QVector3D extended(const Curve &curve)
{
    const size_t n = curve.points.size();
    if (n == 0)
        return QVector3D();
    if (n == 1)
        return curve.points[0] + QVector3D(1.0f, 0.0f, 0.0f);
    return 2.0f * curve.points[n - 1] - curve.points[n - 2];
}

QVector3D between(const Curve &curve, int index)
{
    const int n = int(curve.points.size());
    if (n < 2 || index < 0 || index >= n)
        return extended(curve);
    if (index == n - 1 && !curve.closed)
        return extended(curve);
    return onSegment(curve, index, 0.5f);
}
} // namespace CurveMath
