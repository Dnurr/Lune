#version 440

// Caustic maps, pass 4 (CausticMaps): photons. One instance per texel of a caustic view (the
// view from a light, fitted to the glass): where that texel sees glass, a beam of the light
// enters it there. The instance follows it through the glass to the surface it falls on
// (tracePhoton), and draws a small quad there (6 vertices) that caustic_splat.frag fills with
// a Gaussian; all photons add up in the accumulation map, which becomes causticMap.rgb.
//
// Normalization: without glass every photon would land on its own texel with weight 1, so a
// texel would collect 1 = "as much light as if nothing were in the way". A photon's weight is
// the share of its beam that gets through: (1 - F) at each surface, Beer-Lambert inside.
layout(location = 0) out vec2 v_offset; // texels from where the photon lands
layout(location = 1) out vec3 v_weight; // its light (1 = an unblocked texel's)

// This view (CausticMaps: the same block as the geometry passes' view, all of it).
layout(std140, binding = 1) uniform viewBuf {
    mat4 viewClip;    // world -> clip space of the view (corrected for the backend)
    vec4 viewForward; // xyz: the view's axis (unit), w: dot(eye, forward). Axis depth of a point
                      // p = dot(p, viewForward.xyz) - viewForward.w (distance along the axis)
    mat4 viewToUv;    // world -> atlas uv: q = viewToUv * vec4(p, 1.0), uv = q.xy / q.w
    vec4 viewEye;     // xyz: the eye (point lights: the light), w: 1 point light, 0 directional
    vec4 viewRegion;  // this view's region in the atlases, in texels: xy origin, zw size
    vec4 viewAtlas;   // xy: atlas size in texels, zw: 1 / size
};

// The view's maps (all the atlas size; texelFetch, or fetchAt() below for any point). For each,
// w = 0 where there's nothing.
layout(binding = 2) uniform sampler2D glassFront0; // xyz world position where the light enters the glass, w axis depth
layout(binding = 3) uniform sampler2D glassFront1; // xyz the normal there (facing the light), w ior
layout(binding = 4) uniform sampler2D glassFront2; // rgb attenuationColor, a transmission
layout(binding = 5) uniform sampler2D glassFront3; // x attenuationDistance, y dispersion, z roughness, w 1
layout(binding = 6) uniform sampler2D glassBack;   // xyz normal of the glass's far side (pointing OUT), w axis depth
layout(binding = 7) uniform sampler2D receiverMap; // xyz world position of the opaque surface, w axis depth

// The Gaussian's width, in texels (caustic_splat.frag has the same).
const float SPLAT_SIGMA = 0.75;

// ---------------------------------------------------------------------------------------------
// Helpers (Claude)
// ---------------------------------------------------------------------------------------------

// This instance's texel in the atlas.
ivec2 photonTexel()
{
    int res = int(viewRegion.z);
    return ivec2(viewRegion.xy) + ivec2(gl_InstanceIndex % res, gl_InstanceIndex / res);
}

// World position -> vec3(atlas uv, axis depth).
vec3 viewUv(vec3 p)
{
    vec4 q = viewToUv * vec4(p, 1.0);
    return vec3(q.xy / q.w, dot(p, viewForward.xyz) - viewForward.w);
}

// Whether an atlas uv is inside this view's region (and in front of a point light).
bool inView(vec3 p)
{
    vec4 q = viewToUv * vec4(p, 1.0);
    if (q.w <= 0.0)
        return false;
    vec2 texel = q.xy / q.w * viewAtlas.xy;
    return all(greaterThanEqual(texel, viewRegion.xy)) && all(lessThan(texel, viewRegion.xy + viewRegion.zw));
}

// A map's texel at an atlas uv (the nearest; clamped to this view's region).
vec4 fetchAt(sampler2D map, vec2 uv)
{
    vec2 texel = clamp(floor(uv * viewAtlas.xy), viewRegion.xy, viewRegion.xy + viewRegion.zw - 1.0);
    return texelFetch(map, ivec2(texel), 0);
}

// The direction the light travels at p (unit): from a point light outward, or the sun's.
vec3 lightDirection(vec3 p)
{
    return viewEye.w > 0.5 ? normalize(p - viewEye.xyz) : viewForward.xyz;
}

// ---------------------------------------------------------------------------------------------
// TODO(Author): the photon's path. See "Caustics" in docs/materials.md.
//
// The light enters the glass at P (normal N, facing the light) travelling along lightDirection(P).
// Follow it: refract into the glass (ior), find where it leaves (a march along the refracted
// direction against glassBack's axis depth, as ExitDistance in mesh.frag), refract out (the
// back face's normal; total internal reflection: the photon is lost, or follows the
// reflection), then march along the new direction until it passes behind receiverMap's axis
// depth (as SceneAlong): that's where it lands (`hit`). `weight`: the share of the beam that
// gets there, per channel. Return false if it gets nowhere (no receiver, off the view).
//
// glass: glassFront2/3 at the photon's texel (attenuation, transmission, distance, dispersion).
// ---------------------------------------------------------------------------------------------
bool tracePhoton(vec3 P, vec3 N, float ior, vec4 front2, vec4 front3, out vec3 hit, out vec3 weight)
{
    vec3 I     = lightDirection(P);
    float F0   = ((ior - 1.0) / (ior + 1.0)) * ((ior - 1.0) / (ior + 1.0));
    float cosI = -dot(I, N);

    float F1 = F0 + (1.0 - F0) * pow(1.0 - cosI, 5.0);

    vec3 t1 = refract(I, N, 1.0 / ior);
    
    vec3 Nb = vec3(0.0);

    float sFront = 0.0;
    float sBack = -1.0;
    float s = 0.0;
    float thickness = fetchAt(glassBack, viewUv(P).xy).w - viewUv(P).z;
    float stepLen = max(thickness, 0.02) / 8.0;

    float L = thickness;
    for (int k = 0; k < 16; k++)
    {
        if (!inView(P + t1 * s)) break;
        s += stepLen;
        stepLen *= 1.15;
        vec3 q = viewUv(P + t1 * s);
        if (q.z <= 0.0 || any(lessThan(q.xy, vec2(0.0))) || any(greaterThan(q.xy, vec2(1.0))))
            break;
        float backW = fetchAt(glassBack, q.xy).w;
        if (backW <= 0.0 || q.z > backW) { sBack = s; break; }
        sFront = s;
    }
    
    if (sBack <= 0.0)
    {
        Nb = textureLod(glassBack, viewUv(P + t1 * thickness).xy, 0.0).xyz;
    }
    else {
        for (int k = 0; k < 5; k++)
        {
            float mid = 0.5 * (sFront + sBack);
            vec3 q = viewUv(P + t1 * mid);
            float backW = fetchAt(glassBack, q.xy).w;
            if (backW <= 0.0 || q.z > backW) sBack = mid;
            else sFront = mid;
        }

        L = sBack;
        Nb = textureLod(glassBack, viewUv(P + t1 * sFront).xy, 0.0).xyz;
    }

    vec3 t2 = refract(t1, -Nb, ior);
    if (dot(t2, t2) < 1e-6) return false;

    float cosT = dot(t2, Nb);

    float F2 = F0 + (1.0 - F0) * pow(1.0 - cosT, 5.0);

    vec3 sigma = -log(max(front2.rgb, vec3(1e-4))) / front3.x;
    vec3 absorbed = exp(-sigma * L);

    vec3 P1 = P + t1 * L;
    s = 0.0;
    sFront = 0.0;
    sBack = -1.0;
    stepLen = 0.05;

    for (int k = 0; k < 24; k++)
    {
        s += stepLen;
        stepLen *= 1.2;
        vec3 q = P1 + t2 * s;
        if (!inView(q)) return false;
        vec3 v = viewUv(q);
        vec4 r = fetchAt(receiverMap, v.xy);
        if (r.w > 0.0 && v.z > r.w)
        {
            sBack = s; break;
        }
        sFront = s;
    }

    if (sBack < 0.0) return false;

    for (int k = 0; k < 5; k++)
    {
        float mid = 0.5 * (sFront + sBack);
        vec3 v = viewUv(P1 + t2 * mid);
        vec4 r = fetchAt(receiverMap, v.xy);
        if (r.w > 0.0 && v.z > r.w) sBack = mid;
        else sFront = mid;
    }

    hit = P1 + t2 * sBack;
    weight = front2.a * (1.0 - F1) * (1.0 - F2) * absorbed;
    return true;
}

void main()
{
    ivec2 texel = photonTexel();
    vec4 front0 = texelFetch(glassFront0, texel, 0);
    v_offset = vec2(0.0);
    v_weight = vec3(0.0);
    gl_Position = vec4(2.0, 2.0, 0.0, 1.0); // outside the clip volume: nothing drawn
    if (front0.w <= 0.0)
        return; // no glass at this texel

    vec4 front1 = texelFetch(glassFront1, texel, 0);
    vec3 hit, weight;
    if (!tracePhoton(front0.xyz, normalize(front1.xyz), front1.w, texelFetch(glassFront2, texel, 0),
                     texelFetch(glassFront3, texel, 0), hit, weight))
        return;
    if (max(weight.r, max(weight.g, weight.b)) <= 0.0)
        return;

    // A quad 3 sigma wide around the landing point, in this view's clip space (the viewport is
    // its region: one texel = 2 / size in NDC).
    vec4 c = viewClip * vec4(hit, 1.0);
    if (c.w <= 0.0)
        return;
    const vec2 corners[6] = vec2[](vec2(-1.0, -1.0), vec2(1.0, -1.0), vec2(1.0, 1.0),
                                   vec2(-1.0, -1.0), vec2(1.0, 1.0), vec2(-1.0, 1.0));
    vec2 offset = corners[gl_VertexIndex] * 3.0 * SPLAT_SIGMA;
    v_offset = offset;
    v_weight = weight;
    gl_Position = vec4(c.xy + offset * (2.0 / viewRegion.zw) * c.w, 0.0, c.w);
}
