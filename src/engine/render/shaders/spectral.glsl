// Spectral tables and lookups (Claude), included by mesh.frag and glass_shadow.comp. Needs
// #extension GL_GOOGLE_include_directive in the including shader; uses bindings 25..27.
// (Node materials compile mesh.frag again at runtime: Renderer expands this include itself.)

// ---------------------------------------------------------------------------
// Spectral tables (SpectralTables, docs/rendering.md).
//
//   spectralCie       471 x 1: texel i = 360 + i nm; rgb = CIE 1931 x bar, y bar, z bar,
//                     a = D65 divided by the integral of y bar x D65 (spectralCieAt())
//   spectralRgbTable  Jakob-Hanika RGB -> spectrum coefficients (spectralCoefficients())
//
// A color c in 0..1 (a reflectance, a transmittance, attenuationColor) becomes the smooth
// spectrum, 0..1 at every wavelength (nm),
//     c(lambda) = spectralEval(spectralCoefficients(c), lambda)
// and a spectrum S(lambda) becomes linear sRGB integrated lit by D65:
//     vec4 k = spectralCieAt(lambda);
//     XYZ += k.xyz * k.w * S(lambda) * dLambda      (N wavelengths over 360..830: dLambda = 470 / N)
//     rgb = XYZ_TO_LINEAR_SRGB * XYZ
// S = 1 gives white, rgb ~ (1, 1, 1); S = c(lambda) gives c back. A color brighter than 1
// (light, the scene behind): uplift c / m with m = 2 * max(c), then scale the spectrum by m
// (pbrt's unbounded spectra).
// ---------------------------------------------------------------------------
layout(binding = 25) uniform texture2D spectralCie;
layout(binding = 26) uniform texture3D spectralRgbTable;
layout(binding = 27) uniform sampler spectralSampler; // nearest: the lookups interpolate themselves

const float SPECTRAL_LAMBDA_MIN = 360.0; // nm
const float SPECTRAL_LAMBDA_MAX = 830.0;
// CIE XYZ -> linear sRGB (D65 white). GLSL matrices are column-major: these are its columns.
const mat3 XYZ_TO_LINEAR_SRGB = mat3( 3.2409699, -0.9692436,  0.0556301,
                                     -1.5373832,  1.8759675, -0.2039770,
                                     -0.4986108,  0.0415551,  1.0569715);

// xyz: the CIE functions, w: D65 (normalized as above) at a wavelength in nm, linear
// between the 1 nm samples; clamped to 360..830.
vec4 spectralCieAt(float lambda)
{
    float x = clamp(lambda - SPECTRAL_LAMBDA_MIN, 0.0, SPECTRAL_LAMBDA_MAX - SPECTRAL_LAMBDA_MIN);
    int i = min(int(x), 469);
    vec4 a = texelFetch(sampler2D(spectralCie, spectralSampler), ivec2(i, 0), 0);
    vec4 b = texelFetch(sampler2D(spectralCie, spectralSampler), ivec2(i + 1, 0), 0);
    return mix(a, b, x - float(i));
}

// The table's scale nodes: smoothstep(smoothstep(k / (res - 1))), and its inverse.
float spectralScale(int k, int res)
{
    return smoothstep(0.0, 1.0, smoothstep(0.0, 1.0, float(k) / float(res - 1)));
}
float spectralSmoothstepInverse(float y)
{
    return 0.5 - sin(asin(1.0 - 2.0 * y) / 3.0);
}

// The coefficients (c0, c1, c2) of the spectrum of a color in 0..1 (clamped): the table
// interpolated trilinearly, as Spectral::Rgb2SpecTable::fetch() on the CPU; grays get the
// exact flat spectrum.
vec3 spectralCoefficients(vec3 rgb)
{
    rgb = clamp(rgb, 0.0, 1.0);
    if (rgb.r == rgb.g && rgb.g == rgb.b)
    {
        float g = clamp(rgb.r, 1e-4, 1.0 - 1e-4);
        return vec3(0.0, 0.0, (g - 0.5) / sqrt(g * (1.0 - g)));
    }
    int res = textureSize(sampler3D(spectralRgbTable, spectralSampler), 0).x;
    int l = rgb.r > rgb.g ? (rgb.r > rgb.b ? 0 : 2) : (rgb.g > rgb.b ? 1 : 2);
    float z = rgb[l];
    float x = rgb[(l + 1) % 3] * float(res - 1) / z;
    float y = rgb[(l + 2) % 3] * float(res - 1) / z;
    int xi = min(int(x), res - 2);
    int yi = min(int(y), res - 2);
    int zi = clamp(int(spectralSmoothstepInverse(spectralSmoothstepInverse(z)) * float(res - 1)), 0, res - 2);
    if (zi > 0 && z < spectralScale(zi, res)) zi -= 1;            // float rounding at a node
    if (zi < res - 2 && z >= spectralScale(zi + 1, res)) zi += 1;
    float z0 = spectralScale(zi, res);
    vec3 f = vec3(x - float(xi), y - float(yi), (z - z0) / (spectralScale(zi + 1, res) - z0));
    ivec3 p = ivec3(xi, yi, l * res + zi);
    vec3 c000 = texelFetch(sampler3D(spectralRgbTable, spectralSampler), p, 0).xyz;
    vec3 c100 = texelFetch(sampler3D(spectralRgbTable, spectralSampler), p + ivec3(1, 0, 0), 0).xyz;
    vec3 c010 = texelFetch(sampler3D(spectralRgbTable, spectralSampler), p + ivec3(0, 1, 0), 0).xyz;
    vec3 c110 = texelFetch(sampler3D(spectralRgbTable, spectralSampler), p + ivec3(1, 1, 0), 0).xyz;
    vec3 c001 = texelFetch(sampler3D(spectralRgbTable, spectralSampler), p + ivec3(0, 0, 1), 0).xyz;
    vec3 c101 = texelFetch(sampler3D(spectralRgbTable, spectralSampler), p + ivec3(1, 0, 1), 0).xyz;
    vec3 c011 = texelFetch(sampler3D(spectralRgbTable, spectralSampler), p + ivec3(0, 1, 1), 0).xyz;
    vec3 c111 = texelFetch(sampler3D(spectralRgbTable, spectralSampler), p + ivec3(1, 1, 1), 0).xyz;
    return mix(mix(mix(c000, c100, f.x), mix(c010, c110, f.x), f.y),
               mix(mix(c001, c101, f.x), mix(c011, c111, f.x), f.y), f.z);
}

// The spectrum with coefficients c at a wavelength in nm: 0..1.
float spectralEval(vec3 c, float lambda)
{
    float x = (c.x * lambda + c.y) * lambda + c.z;
    return 0.5 + 0.5 * x * inversesqrt(1.0 + x * x);
}

// ---------------------------------------------------------------------------
// One wavelength per path (the traced render's dispersion).
//
// A path that meets dispersive glass picks one wavelength, uniform over 360..830 nm, and from
// then on carries only it. Its RGB throughput is multiplied once by the wavelength's weight:
// the linear sRGB of that wavelength alone (lit by D65), divided by its pdf (1 / 470 nm),
//     w(lambda) = XYZ_TO_LINEAR_SRGB * (cie.xyz * cie.w) * 470
// so that the average over the wavelengths is white: E[w] = (1, 1, 1), and a path through
// glass without dispersion converges to the same color as with RGB. Single wavelengths are
// more saturated than sRGB: some channels of w are negative; they average out with the others.
// ---------------------------------------------------------------------------

// A wavelength in nm from a random number u in [0, 1): uniform over 360..830.
float spectralSampleWavelength(float u)
{
    return SPECTRAL_LAMBDA_MIN + u * (SPECTRAL_LAMBDA_MAX - SPECTRAL_LAMBDA_MIN);
}

// w(lambda) above: the RGB weight of a path that carries only wavelength `lambda` (nm), sampled
// with spectralSampleWavelength().
vec3 spectralWavelengthWeight(float lambda)
{
    vec4 k = spectralCieAt(lambda);
    return XYZ_TO_LINEAR_SRGB * (k.xyz * k.w) * (SPECTRAL_LAMBDA_MAX - SPECTRAL_LAMBDA_MIN);
}
