// The ior per wavelength (Author), on its own so that every shader that refracts can include it:
// refraction.glsl (mesh.frag's glass and liquids), and the traced render's path_trace.comp and
// photon_trace.comp, which have none of mesh.frag's declarations. Nothing else may go here.
// Node materials compile mesh.frag again at runtime: Renderer expands this include too (the file
// is in the shadersrc resources).

// The ior at wavelength `lambda` (nm) of a material with ior `ior` at 587.6 nm (the d line) and
// `dispersion` = 20 / V, V its Abbe number (glTF's KHR_materials_dispersion): Cauchy's
// n = a + b / lambda^2 fitted to both.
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
