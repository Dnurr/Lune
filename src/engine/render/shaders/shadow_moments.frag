#version 440

// The moments of a point light's shadow depths (ShadowMaps, after the point atlas's pass): per
// texel of the light's row of cube faces, its distance along the face's axis divided by the
// light's far plane, d, and d^2 (two R32F targets). Drawn with fullscreen.vert over the row (one draw per point
// light, its near and far in rangeBuf); the target then gets mips. A mip's texel is the average
// of the texels it covers, and so are its moments (unlike a depth), which is what variance
// shadow maps need: mesh.frag reads them as pointShadowMoments.
layout(location = 0) out vec4 momentD;
layout(location = 1) out vec4 momentD2;

layout(binding = 0) uniform sampler2D pointDepth; // the point atlas (raw depth, perspective)
layout(std140, binding = 1) uniform rangeBuf {
    vec4 range; // x: near, y: far of this row's light
};

void main()
{
    float z = texelFetch(pointDepth, ivec2(gl_FragCoord.xy), 0).r;
    float near = range.x, far = range.y;
    float d = clamp(near * far / (far - z * (far - near)) / far, 0.0, 1.0);
    momentD = vec4(d, 0.0, 0.0, 1.0);
    momentD2 = vec4(d * d, 0.0, 0.0, 1.0);
}
