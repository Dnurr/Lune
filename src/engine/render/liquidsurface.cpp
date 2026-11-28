#include "liquidsurface.h"

#include <algorithm>

// ---------------------------------------------------------------------------------------------
// The liquid's field (Author). See "Traced liquids (Author)" in docs/materials.md.
// ---------------------------------------------------------------------------------------------

// Stand-in: every drop a sphere, the field the distance inside the nearest one (a union of
// spheres: the drops don't melt into each other, and `smoothing` is ignored). Its reach goes past
// the sphere, so the grid points just outside it get their real (negative) distance rather than
// field()'s "nothing near", and the surface lands where it should between them.

namespace
{
    float supportScale(float smoothing)
    {
        return 1.0f + std::max(smoothing, 0.1f);
    }

    float threshold(float smoothing)
    {
        const float s = 1.0f / supportScale(smoothing);
        const float a = 1.0f - s * s;
        return a * a * a;
    }
} // namespace

float LiquidSurface::reach(float radius, float smoothing)
{
    return radius * supportScale(smoothing);
}

float LiquidSurface::field(const QVector3D &x, const Drop *near, int count, float smoothing)
{
    float density = 0.0f;
    for (int i = 0; i < count; ++i)
    {
        const float R  = reach(near[i].radius, smoothing);
        const float s2 = (x - near[i].position).lengthSquared() / (R * R);
        const float a  = std::max(0.0f, 1.0f - s2);
        density += a * a * a;
    }
    return density - threshold(smoothing);
}
