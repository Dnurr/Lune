// The surface reflection shared by the rasterized scene and the traced render (Author): included
// by mesh.frag above its material begin marker (so every variant of a material sees it) and by
// path_trace.comp, so both shade surfaces with the same Cook-Torrance BRDF. Needs nothing but
// GLSL; node materials compile mesh.frag again at runtime: Renderer expands this include itself
// (the file is in the shadersrc resources).
//
// What belongs here: PI, the GGX distribution (DistGGX), Smith's geometry term (GeomShlickGGX,
// GeomSmith), Schlick's Fresnel (Fresnel, FresnelRoughness), and a function evaluating the whole
// BRDF for one light direction. See "The traced render (Author)" in docs/materials.md.
const float PI = 3.14159265359;

float DistGGX(vec3 N, vec3 H, float a)
{
    float a2 = a*a;
    float NdotH = max(dot(N, H), 0.0);
    float NdotH2 = NdotH*NdotH;

    float denom = (NdotH2 * (a2 - 1.0) + 1.0);
    denom = PI * denom * denom;

    return a2 / denom;
}

float GeomShlickGGX(float NdotV, float k)
{
    float denom = NdotV * (1.0 - k) + k;
    
    return NdotV / denom;
}

float GeomSmith(vec3 N, vec3 V, vec3 L, float k)
{
    float NdotV = max(dot(N, V), 0.0);
    float NdotL = max(dot(N, L), 0.0);
    float ggx1 = GeomShlickGGX(NdotV, k);
    float ggx2 = GeomShlickGGX(NdotL, k);

    return ggx1 * ggx2;
}

vec3 Fresnel(float cosTheta, vec3 F0)
{
    return F0 + (1.0 - F0) * pow(1.0 - cosTheta, 5.0);
}

vec3 EvalBRDFk(vec3 N, vec3 V, vec3 L, vec3 baseColor, float metallic, float roughness, float k)
{
    vec3 H = normalize(V + L);
    float NdotV = max(dot(N, V), 1e-4), NdotL = max(dot(N, L), 1e-4);
    vec3 F0 = mix(vec3(0.04), baseColor, metallic);
    float D = DistGGX(N, H, roughness * roughness);
    float G = GeomSmith(N, V, L, k);
    vec3 F = Fresnel(max(dot(H, V), 0.0), F0);
    vec3 specular = D * G * F / (4.0 * NdotV * NdotL);
    vec3 kD = (1.0 - F) * (1.0 - metallic);
    return kD * baseColor / PI + specular;
}

vec3 EvalBRDF(vec3 N, vec3 V, vec3 L, vec3 baseColor, float metallic, float roughness)
{
    return EvalBRDFk(N, V, L, baseColor, metallic, roughness, (roughness + 1.0) * (roughness + 1.0) / 8.0);
}

float brdfPdf(vec3 N, vec3 V, vec3 L, float roughness, float pSpec)
{
    float NdotL = dot(N, L);
    if (NdotL <= 0.0) return 0.0;
    vec3 H = normalize(V + L);
    float NdotH = max(dot(N, H), 1e-4), VdotH = max(dot(V, H), 1e-4);
    float spec = DistGGX(N, H, roughness * roughness) * NdotH / (4.0 * VdotH);
    return pSpec * spec + (1.0 - pSpec) * NdotL / PI;
}