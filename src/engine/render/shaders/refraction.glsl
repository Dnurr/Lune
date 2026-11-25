// Refraction shared by the glass and the liquids (Author), included by mesh.frag above its material
// begin marker, so every variant of a material sees it: the scene pass, the shadow and caustic
// variants, and the liquid variant (liquid_material.glsl). Needs what mesh.frag declares before
// the include (sceneColor, sceneDistance, the environment, spectral.glsl's lookups, v_world) and
// #extension GL_GOOGLE_include_directive. Node materials compile mesh.frag again at runtime:
// Renderer expands this include itself (the file is in the shadersrc resources).
//
// What belongs here: what doesn't depend on the mesh. The ior per wavelength (Cauchy), the scene
// along a refracted ray (SceneAlong), the spectral absorption over a path length. What stays in
// mesh.frag: what marches the glass's back faces (ExitDistance, RefractedLight): a liquid knows
// its thickness instead. See "Liquids (Author)" in docs/materials.md.

float Cauchy(float ior, float dispersion, float lambda)
{
    float lambdaUm = lambda * 1e-3;

    const float invLambda = 1.0 / (0.5876 * 0.5876);
    const float invDiff   = 1.0 / (1.0 / (0.4861 * 0.4861) - 1.0 / (0.6563 * 0.6563));

    float invV = dispersion * 0.05;

    float b = (ior - 1.0) * invV * invDiff;
    float a = ior - b * invLambda;

    return a + b / (lambdaUm * lambdaUm);
}

vec3 SceneAlong(vec3 P, vec3 dir, float roughness, float travelled)
{
    float behind = 1.0;
    if (sceneInfo.z > 0.5)
    {
        float sFront = 0.0;
        float sBack = -1.0;
        float s = 0.0;
        float stepLen = 0.05;
        for (int k = 0; k < 24; k++)
        {
            s += stepLen;
            stepLen *= 1.2;
            vec3 q = sceneUv(P + dir * s);
            if (q.z <= 0.0 || any(lessThan(q.xy, vec2(0.0))) || any(greaterThan(q.xy, vec2(1.0))))
                break;
            if (q.z > textureLod(sceneDistance, q.xy, 0.0).r)
            {
                sBack = s;
                break;
            }
            sFront = s;
        }
        if (sBack > 0.0)
        {
            for (int k = 0; k < 5; k++)
            {
                float mid = 0.5 * (sFront + sBack);
                vec3 q = sceneUv(P + dir * mid);
                if (q.z > textureLod(sceneDistance, q.xy, 0.0).r) sBack = mid;
                else sFront = mid;
            }
            behind = sBack;
        }
        else
        {
            behind = max(s, 1.0);
        }
    }
    vec3 P2 = P + dir * behind;
    vec3 proj = sceneUv(P2);

    float spread = roughness * roughness;
    float radius = (travelled + behind) * spread;
    vec3 side = normalize(cross(dir, abs(dir.y) < 0.99 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0)));
    float pixels = length((sceneUv(P2 + side * radius).xy - proj.xy) * viewport.xy);

    vec2 du = dFdx(proj.xy) * viewport.xy;
    vec2 dv = dFdy(proj.xy) * viewport.xy;
    float footprint = sqrt(max(dot(du, du), dot(dv, dv)));

    float lod = clamp(log2(max(max(pixels, footprint), 1.0)), 0.0, sceneInfo.w);

    bool onScreen = proj.z > 0.0 && all(greaterThan(proj.xy, vec2(0.0))) && all(lessThan(proj.xy, vec2(1.0)));
    return onScreen ? textureLod(sceneColor, proj.xy, lod).rgb
                    : textureLod(prefilteredMap, toEnvironment(dir), roughness * envParams.y).rgb * envParams.x;
}

vec3 absorbRGB(vec3 sc, vec3 attenuationColor, float attenuationDistance, float path)
{
    vec3 sigma = -log(max(attenuationColor, vec3(1e-4))) / attenuationDistance;
    return sc * exp(-sigma * path);
}

float spectralLambda(int i, int n)
{
    return SPECTRAL_LAMBDA_MIN + (float(i) + 0.5) * (SPECTRAL_LAMBDA_MAX - SPECTRAL_LAMBDA_MIN) / float(n);
}

float transmittedAt(vec3 sc, vec3 cAtt, float attenuationDistance, float lambda, float path)
{
    float m = 2.0 * max(max(max(sc.r, sc.g), sc.b), 1e-6);
    float S = spectralEval(spectralCoefficients(sc / m), lambda) * m;
    float sigma = -log(max(spectralEval(cAtt, lambda), 1e-4)) / attenuationDistance;
    return S * exp(-sigma * path);
}

void addWavelength(inout vec3 xyz, inout vec3 white, float lambda, float S)
{
    vec4 cie = spectralCieAt(lambda);
    xyz += cie.xyz * cie.w * S;
    white += cie.xyz * cie.w;
}
vec3 xyzToLinear(vec3 xyz, vec3 white)
{
    return (XYZ_TO_LINEAR_SRGB * xyz) / (XYZ_TO_LINEAR_SRGB * white);
}