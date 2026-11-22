#version 440

// Caustic maps, pass 2 (CausticMaps): the far side of the glass seen from a light, the nearest
// per texel (front faces culled). glassBack = (normal pointing out of the mesh, axis depth);
// cleared to 0 (w = 0: no glass).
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
    fragColor = vec4(normalize(v_normal), max(axisDepth, 1e-6));
}
