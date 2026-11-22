#version 440

// Caustic maps, pass 4 (CausticMaps): a photon's quad, filled with a Gaussian whose sum over the
// texels it covers is ~1, times the photon's weight. Added up (blending One, One).
layout(location = 0) in vec2 v_offset; // texels from where the photon lands
layout(location = 1) in vec3 v_weight;
layout(location = 0) out vec4 fragColor;

const float SPLAT_SIGMA = 0.75; // caustic_photon.vert has the same
const float PI = 3.14159265359;

void main()
{
    float s2 = SPLAT_SIGMA * SPLAT_SIGMA;
    float g = exp(-dot(v_offset, v_offset) / (2.0 * s2)) / (2.0 * PI * s2);
    fragColor = vec4(v_weight * g, 0.0);
}
