#version 440

// Caustic maps, pass 6 (CausticMaps): causticMap = (the light that came through glass, from the
// beams; the glass's front axis depth, 0 where there's no glass). glassFront0 has the map's
// size; the accumulation map is twice as large: the average of its 2 x 2 texels.
layout(location = 0) out vec4 fragColor;

layout(binding = 0) uniform sampler2D accumMap;    // beams added up, at twice the resolution
layout(binding = 1) uniform sampler2D glassFront0; // w: the glass's front axis depth

void main()
{
    ivec2 texel = ivec2(gl_FragCoord.xy);
    vec3 light = (texelFetch(accumMap, texel * 2, 0).rgb + texelFetch(accumMap, texel * 2 + ivec2(1, 0), 0).rgb
                  + texelFetch(accumMap, texel * 2 + ivec2(0, 1), 0).rgb + texelFetch(accumMap, texel * 2 + ivec2(1, 1), 0).rgb)
        * 0.25;
    fragColor = vec4(light, texelFetch(glassFront0, texel, 0).w);
}
