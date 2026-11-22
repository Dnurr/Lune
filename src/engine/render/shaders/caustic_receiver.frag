#version 440

// Caustic maps, pass 1 (CausticMaps): the opaque surfaces seen from a light with caustics, the
// nearest per texel. receiverMap = (world position, axis depth); cleared to 0 (w = 0: nothing).
// v_normal unused, but declared: Direct3D 11 matches the inputs with shadow_material.vert's
// outputs in order, so a shader starting at location 1 would read location 0 there.
layout(location = 0) in vec3 v_normal;
layout(location = 1) in vec3 v_world;
layout(location = 0) out vec4 fragColor;

// The view (as shadow_material.vert's block): shadowView = (forward, dot(eye, forward)).
layout(std140, binding = 20) uniform shadowViewBuf {
    mat4 shadowViewProj;
    vec4 shadowView;
};

void main()
{
    float axisDepth = dot(v_world, shadowView.xyz) - shadowView.w;
    fragColor = vec4(v_world, max(axisDepth, 1e-6));
}
