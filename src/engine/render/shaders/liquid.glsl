// Liquids (LiquidRenderer, engine/render/liquids.h): the block every liquid pass shares, and the
// lookups between pixels, view space and the world (Claude). Needs
// #extension GL_GOOGLE_include_directive in the including shader; the block is at binding
// LIQUID_BINDING (0 unless the includer defines it: liquid_material.glsl, after mesh.frag's
// bindings, uses LiquidRenderer::UniformBinding).
//
// Spaces: "view" is the camera's (looking down -z, y up), in world units; a pixel's "view depth"
// is its distance along the camera's axis, -z, the measure of liquidDepth and sceneDistance.
// Screen-sized maps are read at a pixel with texelFetch(map, ivec2(pixel), 0), pixel =
// gl_FragCoord.xy (the same convention for every map and backend); with a sampler, at
// uv = pixel * screen.zw.
#ifndef LIQUID_BINDING
#define LIQUID_BINDING 0
#endif
layout(std140, binding = LIQUID_BINDING) uniform LiquidBuf {
    mat4 viewProj;      // world -> clip, for this backend
    mat4 view;          // world -> view
    mat4 invView;       // view -> world: mat3(invView) * n turns a view normal into a world one
    vec4 cameraRight;   // xyz: the camera's right axis in world space
    vec4 cameraUp;      // xyz: its up axis
    vec4 eyePos;        // xyz: the eye (not cameraPos: mesh.frag has one, and liquid_material.glsl sees both)
    vec4 projInfo;      // x, y: tan of half the field of view (horizontal, vertical); z: 1 or -1, the
                        // sign of view y along the pixels' y (see viewPosition()); w: unused
    vec4 projDepth;     // x, y: clip z = x * zView + y, clip w = -zView; z: 1 when the depth range
                        // is 0..1, 0 when -1..1 (see windowDepth()); w: unused
    vec4 screen;        // xy: size in pixels, zw: 1 / size
    vec4 liquid;        // x: the drops' radius (world units; 0: half each particle's size),
                        // y: smoothing (drop radii), z: 1 when sceneDistance holds the scene, w: unused
};

// The view position of the surface at `pixel` (gl_FragCoord.xy) with view depth `depth`.
vec3 viewPosition(vec2 pixel, float depth)
{
    vec2 uv = pixel * screen.zw;
    vec2 ndc = vec2(2.0 * uv.x - 1.0, (2.0 * uv.y - 1.0) * projInfo.z);
    return vec3(ndc * projInfo.xy, -1.0) * depth;
}

// The pixel (gl_FragCoord-like, not rounded) where a view position lands.
vec2 pixelOf(vec3 viewPos)
{
    vec2 ndc = (viewPos.xy / -viewPos.z) / projInfo.xy;
    return vec2(0.5 + 0.5 * ndc.x, 0.5 + 0.5 * ndc.y * projInfo.z) * screen.xy;
}

// gl_FragDepth for a view position (the depth buffer's convention on this backend).
float windowDepth(vec3 viewPos)
{
    float ndc = (projDepth.x * viewPos.z + projDepth.y) / -viewPos.z;
    return projDepth.z > 0.5 ? ndc : 0.5 * ndc + 0.5;
}
