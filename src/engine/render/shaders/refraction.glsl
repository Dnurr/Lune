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
