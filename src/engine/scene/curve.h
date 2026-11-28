#pragma once

#include <QVector3D>
#include <vector>

#include "entity.h"

// Curves as the renderer and the particles use them: a polyline dense enough to stand for the
// curve, with the distance along it at each sample.
//
// Smooth curves are centripetal Catmull-Rom splines through the control points (the knot
// spacing is the square root of the distance between points: no loops or cusps where points
// bunch up). An open curve's ends get a mirrored phantom point, so the curve starts and ends
// on its first and last points heading toward their neighbours.
namespace CurveMath
{
constexpr int SmoothSamples = 16; // samples per segment of a smooth curve

struct Sample
{
    QVector3D position; // the curve's own space
    float length = 0.0f; // distance along the curve from its start
};

// The curve as a polyline: SmoothSamples per segment for Smooth curves, the points themselves
// for Polyline ones; a closed curve's last sample is its first point again. Empty with fewer
// than 2 points.
std::vector<Sample> sample(const Curve &curve);

// The point of the polyline `samples` nearest to `x`: where it is, the unit direction along
// the curve there, and how far along the curve (0..1 of its length). False if there are no
// samples. The particles' Curve node does the same on the GPU (curveNearest() in
// particles.comp).
bool nearest(const std::vector<Sample> &samples, const QVector3D &x, QVector3D *point, QVector3D *tangent, float *t);

// Where a new point goes to extend the curve past its last point (one step further along the
// last segment), or between `index` and the next one (their midpoint on the curve).
QVector3D extended(const Curve &curve);
QVector3D between(const Curve &curve, int index);
} // namespace CurveMath
