#version 440

// The traced render shown (PathTracer::resolve()): the accumulation's average, fullscreen in the
// scene pass (linear HDR; exposure and tonemapping come after, as for the rasterized scene).

layout(location = 0) out vec4 fragColor;

layout(std140, binding = 0) uniform ResolveBuf {
    ivec4 info; // x: 1 when the framebuffer's y goes up (OpenGL: flip, the image's row 0 is its top)
};
layout(binding = 1) uniform sampler2D accumulation; // rgb: the sum of the samples, a: how many

void main()
{
    ivec2 size = textureSize(accumulation, 0);
    ivec2 pixel = ivec2(gl_FragCoord.xy);
    if (info.x != 0)
        pixel.y = size.y - 1 - pixel.y;
    vec4 sum = texelFetch(accumulation, clamp(pixel, ivec2(0), size - 1), 0);
    fragColor = vec4(sum.rgb / max(sum.a, 1.0), 1.0);
}
