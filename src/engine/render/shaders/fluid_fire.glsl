// Fire emission (Pyro, phase 2): the light hot gas and flames give off, per unit of length
// through them (multiply by the step). One function for both tiers: fluid_volume.frag's march
// and path_trace.comp's (trace_volumes.glsl), so the viewport and the traced render glow alike.
// Author: to be written.
//
//   temperature  density.y (any sign; the gas's own, not above the stratified air)
//   flame        density.w, 0..1 (fluid_combustion.comp: where fuel burns now, then fading)
//   emission     FluidVolume::emission: brightness per unit of temperature
//   color        FluidVolume::emissionColor (linear)
//   fire         x = model: 0 color (color * emission * temperature), 1 blackbody;
//                y = the flame's brightness (FluidVolume::flame);
//                z, w = kelvin at temperature 0 and 1 (linear in between and beyond:
//                kelvin = z + temperature * (w - z))
//
// Blackbody: Planck's law at three wavelengths, one per channel (within ~10% of the exact CIE
// integral's color over 1000..6500 K), so both the color and the visible brightness follow the
// kelvin; divided by the luminance at temperature 1, so `emission` is still the brightness there.
// The flame adds its temperature's color at luminance flame * fire.y.
//
// Until then: the color model only, without the flame (the look before Pyro).
vec3 fireEmission(float temperature, float flame, float emission, vec3 color, vec4 fire)
{
    return color * emission * temperature;
}
