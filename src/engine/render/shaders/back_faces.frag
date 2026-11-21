#version 440

// The far side of closed blend meshes (glass, liquids), for refraction: drawn with mesh.vert,
// front faces culled and depth tested on a depth buffer of its own, so each pixel keeps the
// nearest back face (Renderer, between the opaque and the blend surfaces). mesh.frag reads
// it as sceneBackFaces: xyz = the normal there (world space, pointing out of the mesh),
// w = its view depth (world units along the view, as scene_distance.frag's). Cleared to 0:
// w = 0 where no closed blend mesh is.

layout(location = 0) in vec3 v_normal;
layout(location = 1) in vec3 v_world;
layout(location = 0) out vec4 fragColor;

void main()
{
    fragColor = vec4(normalize(v_normal), 1.0 / gl_FragCoord.w);
}
