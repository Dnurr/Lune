// The surface reflection shared by the rasterized scene and the traced render (Author): included
// by mesh.frag above its material begin marker (so every variant of a material sees it) and by
// path_trace.comp, so both shade surfaces with the same Cook-Torrance BRDF. Needs nothing but
// GLSL; node materials compile mesh.frag again at runtime: Renderer expands this include itself
// (the file is in the shadersrc resources).
//
// What belongs here: PI, the GGX distribution (DistGGX), Smith's geometry term (GeomShlickGGX,
// GeomSmith), Schlick's Fresnel (Fresnel, FresnelRoughness), and a function evaluating the whole
// BRDF for one light direction. See "The traced render (Author)" in docs/materials.md.
