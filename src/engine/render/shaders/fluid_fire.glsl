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
vec3 PlanckRGB(float kelvin)
{
    const vec3 lambda = vec3(0.620, 0.520, 0.430);
    vec3 lS           = lambda * lambda * lambda * lambda * lambda;
    return 1.0 / (lS * (exp(14388.0 / (lambda * kelvin)) - 1.0));
}

float FireLuminance(vec3 c)
{
    return dot(c, vec3(0.2126, 0.7152, 0.0722));
}

vec3 fireEmission(float temperature, float flame, float emission, vec3 color, vec4 fire)
{
    if (fire.x < 0.5) return color * (emission * temperature + fire.y * flame);

    float t      = clamp(temperature, 0.0, 1.0);
    float kelvin = max(fire.z + t * (fire.w - fire.z), 1.0);
    vec3 glow    = PlanckRGB(kelvin);
    float hot    = FireLuminance(PlanckRGB(max(fire.w, 1.0)));
    vec3 tint    = glow / max(FireLuminance(glow), 1e-30);

    return emission * glow / hot + fire.y * flame * tint;
}
