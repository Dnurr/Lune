#pragma once

#include <QPointF>
#include <QSizeF>
#include <vector>

#include "engine/render/camera.h"
#include "engine/render/renderer.h"
#include "engine/scene/entity.h"

class Scene;

// Curve entities in the viewport: their line in the overlay, and, for the selected one, its
// control points (squares; the selected point filled), which can be clicked and moved with the
// gizmo (Viewport). Clicking a curve's line selects it.
namespace CurveOverlay
{
constexpr float HitRadius = 8.0f; // pixels

void append(const Scene &scene, const OrbitCamera &camera, const QSizeF &viewSize, EntityId selected, int selectedPoint,
            std::vector<OverlayVertex> &out);

// The curve whose line is closest to `point` within HitRadius (InvalidEntity: none), and how
// far it is (pixels).
EntityId hitTest(const Scene &scene, const OrbitCamera &camera, const QSizeF &viewSize, const QPointF &point,
                 double *distance = nullptr);

// The control point of curve entity `e` under `point`, or -1.
int hitPoint(const Entity &e, const OrbitCamera &camera, const QSizeF &viewSize, const QPointF &point);

// Where on curve entity `e`'s line `point` is (within HitRadius): the control segment (a new
// point there goes at index segment + 1) and the spot, in the curve's own space.
bool hitSegment(const Entity &e, const OrbitCamera &camera, const QSizeF &viewSize, const QPointF &point, int *segment,
                QVector3D *local);
} // namespace CurveOverlay
