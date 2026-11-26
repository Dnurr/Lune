// Ray tracing the glass (RayScene): included by the compute shaders that trace rays against it
// (caustic_trace.comp, glass_shadow.comp). Needs #extension GL_GOOGLE_include_directive in the
// including shader; uses bindings 8..11.
//
// The glass as triangles, in two levels (Claude: declarations and lookups):
//   rayInstances  the glass objects of this frame: matrices, world bounds, material, root node
//   bvhNodes      every object's tree (in its own space), all in one buffer
//   bvhTriangles  three indices into bvhVertices
//   bvhVertices   position and normal, in the object's space
// A node: lo.xyz / hi.xyz its box; nodeCount(n) > 0: a leaf with triangles nodeFirst(n) ..
// nodeFirst(n) + nodeCount(n) - 1; 0: interior, children nodeFirst(n) and nodeFirst(n) + 1.
// All the indices are already global (into these buffers): only an instance's root,
// rayInstances[i].info.x, says where its tree starts.
struct BvhNode
{
    vec4 lo; // xyz: box min, w: first child or first triangle (int bits: nodeFirst())
    vec4 hi; // xyz: box max, w: triangle count, 0 for an interior node (int bits: nodeCount())
};
struct BvhVertex
{
    vec4 position; // object space, w 1
    vec4 normal;   // object space, w 0
};
struct RayInstance
{
    mat4 worldToObject;
    mat4 objectToWorld;
    vec4 lo;        // world bounds (xyz)
    vec4 hi;
    vec4 material0; // rgb attenuationColor (linear), a ior
    vec4 material1; // x transmission, y attenuationDistance, z dispersion, w roughness
    vec4 material2; // rgb baseColor (linear), a metallic
    vec4 material3; // rgb emission (linear), a 0
    uvec4 info;     // x root node, y tree depth, z first triangle, w triangle count
};
layout(std430, binding = 8) readonly buffer BvhNodes { BvhNode bvhNodes[]; };
layout(std430, binding = 9) readonly buffer BvhVertices { BvhVertex bvhVertices[]; };
layout(std430, binding = 10) readonly buffer BvhTriangles { uvec4 bvhTriangles[]; };
layout(std430, binding = 11) readonly buffer RayInstances {
    uvec4 rayInstanceCount; // x: how many
    RayInstance rayInstances[];
};

// The deepest tree has fewer levels than this (RayScene::maxDepth(); SAH trees of a few million
// triangles stay under 40): enough for a traversal stack.
const int BVH_STACK = 64;

int nodeFirst(BvhNode n) { return floatBitsToInt(n.lo.w); }
int nodeCount(BvhNode n) { return floatBitsToInt(n.hi.w); }

// A triangle's corners and vertex normals (object space).
void triangleAt(int t, out vec3 p0, out vec3 p1, out vec3 p2, out vec3 n0, out vec3 n1, out vec3 n2)
{
    uvec4 v = bvhTriangles[t];
    p0 = bvhVertices[v.x].position.xyz; n0 = bvhVertices[v.x].normal.xyz;
    p1 = bvhVertices[v.y].position.xyz; n1 = bvhVertices[v.y].normal.xyz;
    p2 = bvhVertices[v.z].position.xyz; n2 = bvhVertices[v.z].normal.xyz;
}

// A ray, and what it hits.
struct Ray
{
    vec3 origin;
    vec3 dir;
};
struct Hit
{
    float t;        // distance along the ray (in units of its dir: world units for a unit dir)
    vec3 position;  // world
    vec3 normal;    // world, unit, interpolated from the vertex normals, pointing OUT of the mesh
    int instance;   // which rayInstances[]
    bool entering;  // the ray hit the outside of the surface (dot(dir, normal) < 0)
};

// A world ray in instance i's own space. The direction isn't normalized: a distance t along it
// is the same point as t along the world ray, so hits compare across instances.
Ray toObject(int i, Ray r)
{
    Ray o;
    o.origin = (rayInstances[i].worldToObject * vec4(r.origin, 1.0)).xyz;
    o.dir = mat3(rayInstances[i].worldToObject) * r.dir;
    return o;
}

// A normal of instance i's space in the world (unit): through the inverse transpose.
vec3 normalToWorld(int i, vec3 n)
{
    return normalize(transpose(mat3(rayInstances[i].worldToObject)) * n);
}

// ---------------------------------------------------------------------------------------------
// Ray tracing the glass (Author). See "Ray tracing the glass" in docs/materials.md.
// ---------------------------------------------------------------------------------------------

// Whether the ray (origin o, inverse direction invDir = 1 / dir) crosses the box [lo, hi]
// between t = 0 and tMax; tNear: where it enters it (slab test).
bool intersectBox(vec3 o, vec3 invDir, vec3 lo, vec3 hi, float tMax, out float tNear)
{
    vec3 low  = (lo - o) * invDir;
    vec3 high = (hi - o) * invDir;
    vec3 tEnter = min(low, high);
    vec3 tExit  = max(low, high);

    tNear = max(max(tEnter.x, tEnter.y), max(tEnter.z, 0.0));
    
    float tFar = min(min(tExit.x, tExit.y), min(tExit.z, tMax));

    return tNear <= tFar;
}

// Whether the ray hits triangle p0 p1 p2 at t in (tMin, tMax); t and the barycentrics of the hit
// (uv: the weights of p1 and p2; p0's is 1 - u - v) (Moller-Trumbore).
bool intersectTriangle(Ray r, vec3 p0, vec3 p1, vec3 p2, float tMin, float tMax, out float t, out vec2 uv)
{
    const float EPSILON = 1.19 * 1e-7;
    
    vec3 edge1 = p1 - p0;
    vec3 edge2 = p2 - p0;

    vec3 rCross = cross(r.dir, edge2);
    float det   = dot(edge1, rCross);

    if (abs(det) < 1e-12) return false;

    float invDet = 1.0 / det;
    vec3 s       = r.origin - p0;
    float u      = invDet * dot(s, rCross);

    if (u < -EPSILON || u - 1.0 > EPSILON) return false;

    vec3 sCross = cross(s, edge1);
    float v     = invDet * dot(r.dir, sCross);

    if (v < -EPSILON || u + v - 1.0 > EPSILON) return false;

    t = invDet * dot(edge2, sCross);
    if (t <= tMin || t >= tMax) return false;

    uv = vec2(u, v);
    return true;
}

#ifndef LUNE_RAY_QUERY
// The nearest glass surface the world ray hits at t in (tMin, tMax): every instance whose bounds
// it crosses, its tree traversed with a stack (nearest child first), its triangles tested.
bool traceGlass(Ray r, float tMin, float tMax, out Hit hit)
{
    float best       = tMax;
    int bestInstance = -1;
    vec3 bestNormal  = vec3(0.0);

    vec3 invWorld = 1.0 / r.dir;

    for (int i = 0; i < int(rayInstanceCount.x); i++)
    {
        float tBox;
        if (!intersectBox(r.origin, invWorld, rayInstances[i].lo.xyz, rayInstances[i].hi.xyz, best, tBox)) continue;

        Ray ro = toObject(i, r);
        vec3 inv = 1.0 / ro.dir;

        int stack[BVH_STACK];
        int sp = 0;
        stack[sp++] = int(rayInstances[i].info.x);

        while (sp > 0) {
            BvhNode n = bvhNodes[stack[--sp]];

            float tNode;
            if (! intersectBox(ro.origin, inv, n.lo.xyz, n.hi.xyz, best, tNode)) continue;

            if (nodeCount(n) > 0)
            {
                for (int k = 0; k < nodeCount(n); k++)
                {
                    vec3 p0, p1, p2, n0, n1, n2;
                    triangleAt(nodeFirst(n) + k, p0, p1, p2, n0, n1, n2);
                    float t;
                    vec2 uv;
                    if (intersectTriangle(ro, p0, p1, p2, tMin, best, t, uv))
                    {
                        best = t;
                        bestInstance = i;
                        bestNormal = (1.0 - uv.x - uv.y) * n0 + uv.x * n1 + uv.y * n2;
                    }
                }
            }
            else {
                if (sp + 2 <= BVH_STACK)
                {
                    stack[sp++] = nodeFirst(n) + 1;
                    stack[sp++] = nodeFirst(n);
                }
            }
        }
    }

    hit.t = best;
    hit.position = r.origin + r.dir * best;
    hit.normal = bestInstance >= 0 ? normalToWorld(bestInstance, bestNormal) : vec3(0.0);
    hit.instance = bestInstance;
    hit.entering = dot(r.dir, hit.normal) < 0.0;
    return bestInstance >= 0;
}
#else
// ---------------------------------------------------------------------------------------------
// The same on the RT cores (Claude): built only into the ray query variant of path_trace.comp
// (path_trace_rq.spv, RtPathTracer), where LUNE_RAY_QUERY is defined. The TLAS holds the ray
// scene's instances (custom index = rayInstances[] index), each a BLAS of its tree's triangles
// in the tree's order: the primitive index is the triangle's index in the tree, so the normal
// comes from bvhTriangles / bvhVertices as above.
// ---------------------------------------------------------------------------------------------
layout(binding = 12) uniform accelerationStructureEXT rayTlas;

bool traceGlass(Ray r, float tMin, float tMax, out Hit hit)
{
    rayQueryEXT q;
    rayQueryInitializeEXT(q, rayTlas, gl_RayFlagsOpaqueEXT, 0xFF, r.origin, tMin, r.dir, tMax);
    while (rayQueryProceedEXT(q)) {}
    if (rayQueryGetIntersectionTypeEXT(q, true) != gl_RayQueryCommittedIntersectionTriangleEXT) {
        hit.t = tMax;
        hit.position = r.origin + r.dir * tMax;
        hit.normal = vec3(0.0);
        hit.instance = -1;
        hit.entering = false;
        return false;
    }
    int i = rayQueryGetIntersectionInstanceCustomIndexEXT(q, true);
    int t = int(rayInstances[i].info.z) + rayQueryGetIntersectionPrimitiveIndexEXT(q, true);
    vec2 uv = rayQueryGetIntersectionBarycentricsEXT(q, true); // the weights of the 2nd and 3rd corners
    vec3 p0, p1, p2, n0, n1, n2;
    triangleAt(t, p0, p1, p2, n0, n1, n2);
    hit.t = rayQueryGetIntersectionTEXT(q, true);
    hit.position = r.origin + r.dir * hit.t;
    hit.normal = normalToWorld(i, (1.0 - uv.x - uv.y) * n0 + uv.x * n1 + uv.y * n2);
    hit.instance = i;
    hit.entering = dot(r.dir, hit.normal) < 0.0;
    return true;
}
#endif
