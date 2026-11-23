#version 440

// Caustic maps, pass 5 (CausticMaps): a beam's quad (its light per texel, flat) or, for a cell
// too small for the pixel grid, a Gaussian whose sum over the texels it covers is ~1 times the
// cell's light. Added up (blending One, One).
layout(location = 0) flat in vec3 v_light;
layout(location = 1) flat in float v_splat;
layout(location = 2) in vec2 v_offset;
layout(location = 0) out vec4 fragColor;

const float SPLAT_SIGMA = 0.75; // caustic_beam.vert has the same
const float PI = 3.14159265359;

void main()
{
    if (v_splat < 0.5) {
        fragColor = vec4(v_light, 0.0);
        return;
    }
    float s2 = SPLAT_SIGMA * SPLAT_SIGMA;
    float g = exp(-dot(v_offset, v_offset) / (2.0 * s2)) / (2.0 * PI * s2);
    fragColor = vec4(v_light * g, 0.0);
}
