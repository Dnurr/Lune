#include "curveoverlay.h"

#include <QColor>
#include <cmath>

#include "engine/scene/curve.h"
#include "engine/scene/scene.h"
#include "overlaydraw.h"

namespace
{
const QColor kLine("#B9BDC9");
const QColor kLineSelected("#8FB0F2"); // palette primary, like the selection outline
const QColor kPoint("#E8EAF0");
constexpr float kWidth = 1.5f;
constexpr float kPointHalf = 3.5f;

struct ScreenSample
{
    QPointF p;
    bool inFront = false;
};

// The curve's samples on screen (and in its own space, in `samples`).
std::vector<ScreenSample> project(const Entity &e, const OrbitCamera &camera, const QSizeF &viewSize,
                                  std::vector<CurveMath::Sample> *samples = nullptr)
{
    std::vector<ScreenSample> out;
    if (!e.curve)
        return out;
    const std::vector<CurveMath::Sample> s = CurveMath::sample(*e.curve);
    const QMatrix4x4 m = e.transform.matrix();
    out.reserve(s.size());
    for (const CurveMath::Sample &k : s) {
        ScreenSample q;
        q.p = camera.project(m.map(k.position), viewSize, &q.inFront);
        out.push_back(q);
    }
    if (samples)
        *samples = s;
    return out;
}

// The sample segment nearest `point` on screen: its index, where along it (0..1), how far.
bool nearestSegment(const std::vector<ScreenSample> &s, const QPointF &point, int *index, double *u, double *distance)
{
    double best = INFINITY;
    for (size_t i = 0; i + 1 < s.size(); ++i) {
        if (!s[i].inFront || !s[i + 1].inFront)
            continue;
        const QPointF a = s[i].p, ab = s[i + 1].p - a;
        const double len2 = ab.x() * ab.x() + ab.y() * ab.y();
        const double t = len2 > 0.0 ? qBound(0.0, ((point.x() - a.x()) * ab.x() + (point.y() - a.y()) * ab.y()) / len2, 1.0) : 0.0;
        const QPointF q = a + ab * t;
        const double d = std::hypot(point.x() - q.x(), point.y() - q.y());
        if (d < best) {
            best = d;
            *index = int(i);
            *u = t;
        }
    }
    *distance = best;
    return std::isfinite(best);
}
} // namespace

namespace CurveOverlay
{
void append(const Scene &scene, const OrbitCamera &camera, const QSizeF &viewSize, EntityId selected, int selectedPoint,
            std::vector<OverlayVertex> &out)
{
    for (const Entity &e : scene.entities()) {
        if (!e.curve)
            continue;
        const bool isSelected = e.id == selected;
        const std::vector<ScreenSample> s = project(e, camera, viewSize);
        for (size_t i = 0; i + 1 < s.size(); ++i)
            if (s[i].inFront && s[i + 1].inFront)
                OverlayDraw::segment(out, s[i].p, s[i + 1].p, isSelected ? kWidth + 0.5f : kWidth,
                                     isSelected ? kLineSelected : kLine);
        if (!isSelected)
            continue;
        const QMatrix4x4 m = e.transform.matrix();
        for (int k = 0; k < int(e.curve->points.size()); ++k) {
            bool inFront = false;
            const QPointF c = camera.project(m.map(e.curve->points[size_t(k)]), viewSize, &inFront);
            if (!inFront)
                continue;
            OverlayDraw::square(out, c, kPointHalf + 1.0f, kLineSelected);
            OverlayDraw::square(out, c, kPointHalf - 0.5f, k == selectedPoint ? kLineSelected : kPoint);
        }
    }
}

EntityId hitTest(const Scene &scene, const OrbitCamera &camera, const QSizeF &viewSize, const QPointF &point, double *distance)
{
    EntityId best = InvalidEntity;
    double bestDistance = HitRadius;
    for (const Entity &e : scene.entities()) {
        if (!e.curve)
            continue;
        int index = 0;
        double u = 0.0, d = 0.0;
        if (nearestSegment(project(e, camera, viewSize), point, &index, &u, &d) && d <= bestDistance) {
            best = e.id;
            bestDistance = d;
        }
    }
    if (distance)
        *distance = bestDistance;
    return best;
}

int hitPoint(const Entity &e, const OrbitCamera &camera, const QSizeF &viewSize, const QPointF &point)
{
    if (!e.curve)
        return -1;
    const QMatrix4x4 m = e.transform.matrix();
    int best = -1;
    double bestDistance = HitRadius;
    for (int k = 0; k < int(e.curve->points.size()); ++k) {
        bool inFront = false;
        const QPointF c = camera.project(m.map(e.curve->points[size_t(k)]), viewSize, &inFront);
        const double d = std::hypot(point.x() - c.x(), point.y() - c.y());
        if (inFront && d <= bestDistance) {
            best = k;
            bestDistance = d;
        }
    }
    return best;
}

bool hitSegment(const Entity &e, const OrbitCamera &camera, const QSizeF &viewSize, const QPointF &point, int *segment,
                QVector3D *local)
{
    std::vector<CurveMath::Sample> samples;
    const std::vector<ScreenSample> s = project(e, camera, viewSize, &samples);
    int index = 0;
    double u = 0.0, d = 0.0;
    if (!nearestSegment(s, point, &index, &u, &d) || d > HitRadius)
        return false;
    const int per = e.curve->type == Curve::Smooth ? CurveMath::SmoothSamples : 1;
    *segment = index / per;
    *local = samples[size_t(index)].position + (samples[size_t(index) + 1].position - samples[size_t(index)].position) * float(u);
    return true;
}
} // namespace CurveOverlay
