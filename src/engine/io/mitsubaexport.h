#pragma once

#include <QSize>
#include <QString>
#include <QStringList>

class OrbitCamera;
class Scene;

// A Lune scene as a Mitsuba 3 scene, to render a path-traced reference of the same frame
// (tools/compare_mitsuba.py). Writes into `folder`:
//
//   scene.xml          Mitsuba 3 scene (spectral variants: the sensor has a spectral response)
//   meshes/*.ply       one mesh per entity and material slot, in world space
//   environment.hdr    the environment (its image, or Lune's sky/ground gradient)
//   lune_mitsuba.json  what scene.xml can't say: size, background, the dispersive materials
//
// In scene.xml the environment and the lights sit between "<!-- lune:environment begin/end -->"
// and "<!-- lune:lights begin/end -->" comments, so the comparison can render them apart.
//
// What maps to what:
//   camera             perspective, the same eye, direction, up, vertical field of view
//   point light        a sphere of radius `size` with the same intensity, linear color x
//                      intensity (Lune's "radiance at 1 unit" is the irradiance at 1 unit, a
//                      point's intensity): a path tracer can't reach a point light through glass
//                      (no caustics); size 0: a point emitter
//   directional light  directional emitter, irradiance = linear color x intensity
//   no light           Lune's default sun, as the renderer adds it
//   environment        envmap (scale = intensity, rotation included), hidden from the camera
//                      when Lune doesn't show it (hide_emitters)
//   opaque surface     principled (base color, roughness, metallic, specular 0.5 = F0 0.04)
//   blend + transmission > 0
//                      dielectric (roughdielectric above roughness 0.05), int_ior = ior;
//                      attenuation as an absorbing interior medium whose sigma_t is the
//                      spectrum of attenuationColor (Jakob-Hanika, as mesh.frag) per distance;
//                      transmission < 1 blends it with the opaque surface
//   dispersion > 0     the dielectric's int_ior is "$ior_<n>", a parameter the comparison
//                      script sets per wavelength band (Mitsuba's dielectric has no spectral
//                      ior); Cauchy's A and B (as mesh.frag) are in lune_mitsuba.json
//   blend, no transmission  mask (opacity = alpha) over the opaque surface
//   clip               the shape is left out if its alpha is below the cutoff
//   emission           area emitter on the shape
//
// Materials use the Material Output's unlinked values; linked inputs, subsurface scattering,
// particles and fluids aren't exported (a warning says so).
namespace MitsubaExport
{
// `size`: the image size. `skybox`: the viewport's Sky toggle (with the environment's own
// `background`, whether the environment is seen behind the scene). False and `error` on
// failure; `warnings` lists what didn't translate.
bool write(const Scene &scene, const OrbitCamera &camera, const QSize &size, bool skybox, const QString &folder,
           QStringList *warnings, QString *error);

// Cauchy's n(lambda) = a + b / lambda^2 (lambda in micrometers) from the ior at 587.6 nm and
// glTF's dispersion (20 / Abbe number), as mesh.frag computes it.
void cauchy(float ior, float dispersion, double *a, double *b);
} // namespace MitsubaExport
