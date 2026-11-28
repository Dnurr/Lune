#include "liquidsurface.h"

#include <algorithm>

// ---------------------------------------------------------------------------------------------
// The liquid's field (Author). See "Traced liquids (Author)" in docs/materials.md.
// ---------------------------------------------------------------------------------------------

// Stand-in: every drop a sphere, the field the distance inside the nearest one (a union of
// spheres: the drops don't melt into each other, and `smoothing` is ignored). Its reach goes past
// the sphere, so the grid points just outside it get their real (negative) distance rather than
// field()'s "nothing near", and the surface lands where it should between them.

float LiquidSurface::reach(float radius, float smoothing)
{
    Q_UNUSED(smoothing);
    return 2.0f * radius;
}

float LiquidSurface::field(const QVector3D &x, const Drop *near, int count, float smoothing)
{
    Q_UNUSED(smoothing);
    float best = -1e30f;
    for (int i = 0; i < count; ++i)
        best = std::max(best, near[i].radius - (x - near[i].position).length());
    return count > 0 ? best : -1.0f;
}
