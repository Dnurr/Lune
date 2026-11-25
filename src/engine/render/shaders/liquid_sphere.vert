#version 440
#extension GL_GOOGLE_include_directive : enable

// Liquids, passes 1 and 2 (LiquidRenderer): every particle a sphere of the drop's radius, drawn
// as a camera-facing quad around it (one instance per particle slot, six vertices). The
// fragment shaders find the sphere's surface inside the quad (impostors).

// The Particle of particles.comp, straight from the simulation's buffer.
layout(location = 0) in vec4 position; // xyz = world position, w = age (seconds)
layout(location = 1) in vec4 velocity; // xyz = world velocity, w = lifetime (seconds)
layout(location = 2) in vec4 color;    // linear RGB, a = opacity
layout(location = 3) in vec4 extra;    // x = size (world units), y = rotation, z = random 0..1

#include "liquid.glsl"

layout(location = 0) out vec2 v_corner;      // -1..1 across the quad: the sphere's silhouette is the unit circle
layout(location = 1) out vec3 v_centerView;  // the sphere's center in view space
layout(location = 2) out float v_radius;     // its radius (world units)

void main()
{
    const vec2 corners[6] = vec2[](vec2(-1.0, -1.0), vec2(1.0, -1.0), vec2(1.0, 1.0),
                                   vec2(-1.0, -1.0), vec2(1.0, 1.0), vec2(-1.0, 1.0));
    vec2 corner = corners[gl_VertexIndex];
    v_corner = corner;
    v_radius = liquid.x > 0.0 ? liquid.x : 0.5 * extra.x;
    v_centerView = (view * vec4(position.xyz, 1.0)).xyz;
    if (position.w >= velocity.w || v_radius <= 0.0) { // dead: outside the clip volume, nothing drawn
        gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
        return;
    }
    vec3 worldPos = position.xyz + (cameraRight.xyz * corner.x + cameraUp.xyz * corner.y) * v_radius;
    gl_Position = viewProj * vec4(worldPos, 1.0);
}
