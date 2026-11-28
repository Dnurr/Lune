#pragma once

#include <QVector3D>

// The liquid's surface for the traced render (Author): the implicit field the LiquidMesher
// extracts a mesh from, the 3D counterpart of what liquid_smooth.frag does to the screen-space
// depth. See "Traced liquids (Author)" in docs/materials.md.
//
// The field is a function of space built from the drops near a point: > 0 inside the liquid,
// < 0 outside, and the surface is where it crosses 0. The mesher samples it on a grid (cells a
// fraction of the drop radius wide), finds the cells it changes sign in and joins them into a
// closed mesh (surface nets), with normals from its gradient (pointing toward decreasing values:
// out of the liquid). Its scale doesn't matter, only its sign and where it crosses 0; smooth
// fields make smooth surfaces.
namespace LiquidSurface
{
// One drop: a living particle (LiquidMesher leaves out the dead and the unborn).
struct Drop
{
    QVector3D position; // world
    float radius;       // world units: the To Liquid node's radius (or half the particle's size),
                        // grown from 0 as the particle is born and shrunk to 0 before it dies
};

// How far from its center a drop of `radius` changes the field, with the To Liquid node's
// `smoothing` (in drop radii): the mesher hands field() every drop whose reach covers the point,
// and treats a point no drop reaches as outside.
float reach(float radius, float smoothing);

// The field at `x` from the `count` drops near it (each within its reach() of `x`), with the To
// Liquid node's `smoothing`. `count` may be 0 (the result must then be < 0: outside).
float field(const QVector3D &x, const Drop *near, int count, float smoothing);
} // namespace LiquidSurface
