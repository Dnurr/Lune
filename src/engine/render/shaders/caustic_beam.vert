#version 440

// Caustic maps, pass 5 (CausticMaps): beams. One instance per cell of 2 x 2 neighboring photons
// of a view (caustic_trace.frag's hits). The light of a cell (the average of its 4 photons'
// weights, over one texel of the view) lands on the quad spanned by their 4 landing points:
// spread over its area it fills the receivers without gaps, faint where the light spreads and
// bright where it focuses. Two triangles (6 vertices) per cell, no vertex buffer.
//
// A cell smaller than MIN_AREA texels would fall between pixel centers and be lost (the focus,
// the brightest part): it becomes a small Gaussian at its center with the same light instead.
// A cell stretched over more than MAX_EDGE texels spans a discontinuity (its photons land on
// different surfaces, or across the glass's silhouette): it's dropped.
layout(location = 0) flat out vec3 v_light;   // quad: light per texel; splat: the cell's whole light
layout(location = 1) flat out float v_splat;  // 1: Gaussian splat, 0: quad
layout(location = 2) out vec2 v_offset;       // splat: texels from its center

layout(std140, binding = 1) uniform viewBuf {
    mat4 viewClip;
    vec4 viewForward;
    mat4 viewToUv;
    vec4 viewEye;
    vec4 viewRegion; // texels: xy origin, zw size
    vec4 viewAtlas;
};
layout(binding = 2) uniform sampler2D hitMap0; // xyz landing point, w 1 (0: lost)
layout(binding = 3) uniform sampler2D hitMap1; // rgb weight

const float MIN_AREA = 0.5;     // texels^2 (the accumulation map has 4 pixels per texel)
const float MAX_EDGE = 24.0;    // texels
const float SPLAT_SIGMA = 0.75; // texels (caustic_beam.frag has the same)

void main()
{
    v_light = vec3(0.0);
    v_splat = 0.0;
    v_offset = vec2(0.0);
    gl_Position = vec4(2.0, 2.0, 0.0, 1.0); // outside the clip volume: nothing drawn

    int res = int(viewRegion.z);
    ivec2 cell = ivec2(gl_InstanceIndex % res, gl_InstanceIndex / res);
    if (cell.x >= res - 1 || cell.y >= res - 1)
        return;
    ivec2 origin = ivec2(viewRegion.xy) + cell;
    const ivec2 corners[4] = ivec2[](ivec2(0, 0), ivec2(1, 0), ivec2(1, 1), ivec2(0, 1));

    vec4 clip[4];
    vec2 p[4];     // in texels of the view (only differences matter)
    vec3 light = vec3(0.0);
    for (int i = 0; i < 4; ++i) {
        vec4 h = texelFetch(hitMap0, origin + corners[i], 0);
        if (h.w <= 0.0)
            return; // a photon of the cell landed nowhere
        clip[i] = viewClip * vec4(h.xyz, 1.0);
        if (clip[i].w <= 0.0)
            return;
        p[i] = clip[i].xy / clip[i].w * 0.5 * viewRegion.zw;
        light += texelFetch(hitMap1, origin + corners[i], 0).rgb * 0.25;
    }
    if (max(light.r, max(light.g, light.b)) <= 0.0)
        return;

    float edge = 0.0;
    for (int i = 0; i < 4; ++i)
        edge = max(edge, length(p[(i + 1) % 4] - p[i]));
    if (edge > MAX_EDGE)
        return;
    // Shoelace: the quad's area (a fold, where the light crosses itself, counts as positive).
    float area = 0.5 * abs((p[0].x * p[1].y - p[1].x * p[0].y) + (p[1].x * p[2].y - p[2].x * p[1].y)
                           + (p[2].x * p[3].y - p[3].x * p[2].y) + (p[3].x * p[0].y - p[0].x * p[3].y));

    const int order[6] = int[](0, 1, 2, 0, 2, 3);
    int v = gl_VertexIndex;
    if (area >= MIN_AREA) {
        // The cell's light (one texel's worth) spread over the quad.
        v_light = light / area;
        vec4 c = clip[order[v]];
        gl_Position = vec4(c.xy, 0.0, c.w);
        return;
    }
    // Too small for the pixel grid: a Gaussian at the center, 3 sigma wide, with all its light.
    vec4 center = (clip[0] / clip[0].w + clip[1] / clip[1].w + clip[2] / clip[2].w + clip[3] / clip[3].w) * 0.25;
    const vec2 quad[6] = vec2[](vec2(-1.0, -1.0), vec2(1.0, -1.0), vec2(1.0, 1.0),
                                vec2(-1.0, -1.0), vec2(1.0, 1.0), vec2(-1.0, 1.0));
    vec2 offset = quad[v] * 3.0 * SPLAT_SIGMA;
    v_light = light;
    v_splat = 1.0;
    v_offset = offset;
    gl_Position = vec4(center.xy + offset * (2.0 / viewRegion.zw), 0.0, 1.0);
}
