// Caustic maps, pass 3 (CausticMaps): the near side of the glass seen from a light, through its
// node material. The Renderer builds the fragment shader from mesh.frag's declarations (above
// its material begin marker), the material's generated code, then this file; the vertex shader
// is shadow_material.vert. Four targets (fragColor is mesh.frag's location 0):
//
//   glassFront0 = (world position, axis depth)        w = 0 where there's no glass
//   glassFront1 = (normal, facing the light, ior)
//   glassFront2 = (attenuationColor, transmission)
//   glassFront3 = (attenuationDistance, dispersion, roughness, 1)

layout(location = 1) out vec4 glassFront1;
layout(location = 2) out vec4 glassFront2;
layout(location = 3) out vec4 glassFront3;

// The view (as shadow_material.vert's block): shadowView = (forward, dot(eye, forward)).
layout(std140, binding = 20) uniform shadowViewBuf {
    mat4 shadowViewProj;
    vec4 shadowView;
};

void main()
{
    Surface surf = materialSurface();

    // The normal on the side the light comes from: against the direction it travels. The axis
    // is the light's direction for a directional light; for a point light, toward the point
    // (behind the eye: v_world - axis depth * forward is on the axis, not the light itself, but
    // only the side matters).
    float axisDepth = dot(v_world, shadowView.xyz) - shadowView.w;
    vec3 N = normalize(surf.normal);
    if (dot(N, shadowView.xyz) > 0.0)
        N = -N;

    fragColor = vec4(v_world, max(axisDepth, 1e-6));
    glassFront1 = vec4(N, surf.ior);
    glassFront2 = vec4(surf.attenuationColor, surf.transmission);
    glassFront3 = vec4(surf.attenuationDistance, surf.dispersion, surf.roughness, 1.0);
}
