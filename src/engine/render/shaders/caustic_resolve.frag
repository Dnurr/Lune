#version 440

// Caustic maps, pass 5 (CausticMaps): causticMap = (the light that came through glass, from the
// photons; the glass's front axis depth, 0 where there's no glass). Same size as its inputs:
// each pixel reads its own texel.
layout(location = 0) out vec4 fragColor;

layout(binding = 0) uniform sampler2D accumMap;    // photons added up
layout(binding = 1) uniform sampler2D glassFront0; // w: the glass's front axis depth

void main()
{
    ivec2 texel = ivec2(gl_FragCoord.xy);
    fragColor = vec4(texelFetch(accumMap, texel, 0).rgb, texelFetch(glassFront0, texel, 0).w);
}
