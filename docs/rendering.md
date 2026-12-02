# Rendering

All rendering goes through **QRhi**, Qt's abstraction over Direct3D 11/12, Vulkan, Metal
and OpenGL. The default backend on Windows is Direct3D 11; another one can be chosen with
`Viewport::setApi()` before the window is shown.

`Renderer` (`engine/render/renderer.h`) needs only a `QRhi` and a render target, not a
widget: the editor viewport is one user, an offline renderer could be another.

```cpp
renderer.initialize(rhi, target);   // first frame, and whenever the target or QRhi changes
renderer.render(cb, target, camera, scene, selectedEntity);
renderer.release();                 // when the QRhi goes away
```

## The frame

```mermaid
flowchart LR
    subgraph P0["0 &middot; IBL maps (only when the environment changes)"]
        conv[Equirect to cube] --> irr[Irradiance] --> pre[Prefiltered specular]
    end
    subgraph PC["Particles (compute)"]
        sim[Every emitter: the steps due this frame]
    end
    subgraph PS["Shadow maps"]
        sdir[Directional atlas] --> spoint[Point atlas, 6 faces per light] --> strans[Translucency map]
    end
    subgraph P1["1 &middot; Scene (HDR, linear, color + depth)"]
        bg[Environment background] --> grid[World grid] --> meshes[Opaque meshes] --> refr[With blend meshes: scene distance,<br/>scene color copy with mips, back faces] --> blend[See-through meshes, far to near] --> parts[Particles] --> outline[Selection outline]
    end
    subgraph PP["Post, HDR (scene camera's Post Process)"]
        dof[Depth of field: half size, composite] --> bloom[Bloom: down / up pyramid, composite]
    end
    subgraph P2["2 &middot; Display (8 bit, sRGB)"]
        disp[Exposure, tonemapping, sRGB] --> lpost[FXAA, chromatic aberration,<br/>vignette, film grain] --> overlay[2D overlay: gizmo]
    end
    subgraph P3["3 &middot; Blur (reduced res)"]
        down[Downsample] --> h1[Blur H] --> v1[Blur V] --> h2[Blur H] --> v2[Blur V]
    end
    subgraph P4["4 &middot; Final (widget target)"]
        comp[Composite: display image, blurred copy inside glass rects]
    end
    P0 --> PC --> PS --> P1 --> PP --> P2 --> P3 --> P4
    P2 --> P4
```

| Pass | Target | Shaders | Notes |
|---|---|---|---|
| IBL maps | environment cubemaps, BRDF LUT | `cube.vert` + `equirect_to_cube.frag`, `irradiance.frag`, `prefilter.frag`; `fullscreen.vert` + `brdf_lut.frag` | Only when the environment's source changes (the LUT once): see [Image-based lighting](#image-based-lighting). |
| Shadow atlases | two depth atlases | `shadow.vert` + `shadow.frag`; `shadow_material.vert` + a material's shadow variant for clip materials | Every visible mesh's depth from each shadowed light, one tile (viewport) per view; see [Shadows](#shadows). Always cleared. |
| Translucency | translucency map (RGBA16F) | `shadow_material.vert` + a blend material's shadow variant; `shadow_front.vert` + `shadow_front.frag` | The light blend materials let through, and their nearest depth, per tile; see [Translucent shadows](#translucent-shadows). Then the front depth of every built-in caster in its own regions; see [Front depth](#front-depth). Always cleared. |
| Background | scene (RGBA16F) | `background.vert` + `background.frag` | Only when the Environment's `background` is on: the environment in each view ray's direction. |
| Grid | scene | `fullscreen.vert` + `grid.frag` | Fullscreen triangle; each pixel intersects its view ray with y = 0. No depth write: it's the background. Premultiplied alpha: opaque with its own sky, or only the lines over an environment background. Colors converted to linear on the CPU. |
| Meshes | scene | `mesh.vert` + `mesh.frag` | Depth tested, two-sided, Cook-Torrance (GGX) shading with the scene lights and the environment maps. One draw per submesh, each with its material slot's pipeline (node material or default) and binding set. Writes linear values (can exceed 1). Blend materials last, sorted far to near by entity, with premultiplied-alpha blending and no depth writes; closed meshes in two draws, back faces then front faces, so a glass cube's far side never blends over its near side. |
| Scene distance | R32F, scene size | `fullscreen.vert` + `scene_distance.frag` | With particles or blend meshes: the depth as view depth, for soft particles and refraction. With blend meshes it runs right after the opaque ones (they write no depth, so it's the same). |
| Scene color | a mipmapped copy of the scene (RGBA16F) | (a texture copy, mips generated) | With blend meshes, after the opaque ones: what they refract (`sceneColor` in `mesh.frag`). The scene pass then goes on, kept, with the blend meshes. See [Refraction](#refraction). |
| Back faces | RGBA16F, scene size, own depth | `mesh.vert` + `back_faces.frag` | With blend meshes: the far side of the closed ones, front faces culled, nearest per pixel; normal and view depth (`sceneBackFaces`). Cleared to 0. |
| Fluid volumes | scene (kept) | `fluid_volume.vert` + `fluid_volume.frag`, after `fluid_*.comp` | One draw per volume: its box, ray marched, premultiplied over the scene. See [Fluids](#fluids). |
| Particles | scene (kept: not cleared) | `particle.vert` + `particle.frag`, after `particles.comp` | One instanced draw per emitter, six vertices per particle slot, read from the simulation's buffer; depth tested, no depth writes, additive or premultiplied-alpha blending. See [Particles](#particles). |
| Outline | scene | `outline.vert` + `outline.frag` | Selected entity only. "Inverted hull": back faces pushed outwards in screen space, front faces culled. Its own binding set per entity (entity uniforms only): on Direct3D 11 a binding set's registers follow the first pipeline that used it, and `mesh.frag` puts the entity block in another register. |
| Post (HDR) | two HDR targets, a half-size depth of field target, bloom pyramid | `fullscreen.vert` + `post_dof.frag`, `post_dof_composite.frag`, `post_bloom_down/up/composite.frag` | Only the effects that are on; see [Post-processing](#post-processing). |
| Display | display (RGBA8) | `fullscreen.vert` + `display.frag` | Converts the linear HDR scene to sRGB for the screen. Exposure and tonemapping go here: `params.x` = exposure (EV), `params.y` = operator index (0 none, 1 Reinhard, 2 ACES, 3 AgX), set with `Renderer::setDisplayParams()` from the editor's `DisplaySettings`. |
| Post (display) | display, post LDR target | `post_fxaa.frag`, `post_chromatic.frag`, `post_vignette.frag`, `post_grain.frag` | Ping-pong; the last one writes the display image. |
| Overlay | display | `overlay.vert` + `overlay.frag` | Triangles in widget pixels with premultiplied alpha (the gizmo), in display colors: interface, so exposure/tonemapping never touch it; still blurred behind panels. |
| Downsample | blur A | `downsample.frag` | Average of 4 bilinear taps (16 texels) of the display image. |
| Blur ×4 | B, A, B, A | `blur.frag` | Separable 9-tap Gaussian with 5 bilinear fetches; two H+V iterations; `params.z` scales the sample spacing. |
| Composite | widget target | `composite.frag` | Display image everywhere; the blurred texture inside the glass rectangles (rounded-box SDF, anti-aliased edge). No color conversion. |

Color spaces: everything up to the display pass is **linear** (16-bit float, values above
1 allowed); from the display pass on it's **display sRGB** (8 bit, 0..1). Blurring after
the display conversion keeps the glass consistent with what's on screen and lets the blur
textures stay 8-bit.

Resources:

- Uniform buffers are `Dynamic` and rewritten every frame; each pass in a frame uses its
  own buffer (a dynamic buffer must not be updated twice in one frame).
- **Scene time**: the seconds of the frame shown in the Timeline (`Timeline::seconds()`,
  0 on the range's start frame), set with `Renderer::setTime()`. The mesh shaders read it
  as `viewport.w` of the entity block, the post shaders as `camera.w`; image renders use
  the frame shown when they start.
- Each entity with a mesh has a uniform buffer and binding set per material slot
  (submesh): the same matrices, its material's values and textures. Slot 0's buffer also
  serves the shadow and outline passes, which draw the whole mesh (shadows: unless a slot
  has a clip or blend material; then each slot casts on its own, those with their slot's
  buffer and textures). Meshes are cached by `Mesh*` and released when no entity uses
  them any more.
- Vertices (`MeshVertex`, 48 bytes): position, normal, uv, tangent (xyz + handedness).
  UV (0, 0) is the top-left of an image (glTF convention; OBJ's v is flipped on import).
- Material textures: bindings 11–18 (`materialTexture0..7`), from `TextureCache`
  (`engine/render/texturecache.h`): images decoded on a worker thread, uploaded as RGBA8
  with mipmaps generated on the GPU, an sRGB format for Color images; until ready, a 1x1
  fallback. Unused slots bind white. A slot's binding set is rebuilt only when its
  textures change.
- The scene lights go in one buffer per frame (binding 1 of every mesh binding set):
  up to `Renderer::MaxLights` (8) enabled lights, each as position + type, direction + size
  (`direction.w`: a point light's radius, a directional light's angular diameter in degrees,
  for every light, shadows or not) and linear color + intensity (see the `Light` block in
  `mesh.frag`). A scene with no enabled light gets one default sun, so older scenes and empty
  ones stay visible.
- The environment goes in one more buffer (binding 2: rotation and parameters) and three
  textures (bindings 3–5: irradiance, prefiltered, BRDF LUT), shared by every mesh.
- Shadows: binding 6 (matrices and parameters), 7–10 (both atlases, each with a
  comparison and a raw-depth sampler) and 19 (the translucency map). The shadow passes
  have their own binding sets (entity uniforms and the tile's view matrix, at a dynamic
  offset), since the scene's ones sample the textures they write. Clip and blend
  materials cast with all of `mesh.frag`'s bindings (their shader has its declarations),
  with 1x1 stand-ins for the shadow maps, plus the view at binding 20.
- Spectral tables: bindings 25–27, uploaded once (`SpectralTables`).
- Caustics: bindings 28 (the caustic map, an image read through the material sampler 24)
  and 29 (its views), from `CausticMaps`.
- Refraction: bindings 21–23 (scene color, back faces, scene distance) and the camera at
  the end of the lights block (`sceneViewProj`, `sceneInfo`). These textures are made once
  and resized in place, so the slots' binding sets keep pointing at them.
- Size-dependent textures are recreated on resize. Render pass descriptors are created
  once and reused, so the pipelines built with them stay valid.

The renderer reports per-frame numbers in `FrameStats` (draw calls, passes, triangles,
meshes), shown by the stats overlay (F12).

## Image-based lighting

`IblMaps` (`src/engine/render/iblmaps.h`) turns the environment into the maps the shaders
sample, on the GPU. The source is the first enabled `Environment` in the scene: its
equirectangular `.hdr` image (downscaled to at most 4096 pixels wide) or, without one, a
sky/ground gradient made on the CPU; a scene without an Environment uses the default
gradient, so the maps are always valid.

| Map | Size | Written by | Holds |
|---|---|---|---|
| environment | cube, 512, full mip chain | `equirect_to_cube.frag` | The source as a cubemap; mips generated for filtered sampling |
| irradiance | cube, 32 | `irradiance.frag` | Diffuse lighting per normal, cosine-weighted and divided by π |
| prefiltered | cube, 128, 5 mips | `prefilter.frag` | Specular reflection, roughness = mip / 4 |
| BRDF LUT | 2D, 256 | `brdf_lut.frag` | Split-sum scale and bias for F0, per (N·V, roughness) |

All are RGBA16F. The maps are recomputed only when the source changes (image path, or the
gradient colors when there's no image): 6 + 6 + 30 passes, plus the LUT once at startup.
Intensity, rotation and background blur are uniforms, so changing them costs nothing.

Each cube pass is a fullscreen triangle per face (and per mip) drawn with `cube.vert`,
which hands the fragment shader `v_dir`, the direction through the texel, in the
standard cubemap face order and orientation, so `texture(cube, dir)` later reads what was
written for `dir`. The equirectangular image has V = 0 at the top row (straight up, +Y)
and wraps around in U.

The Environment entity's rotation turns the environment: shaders sample the maps with
`mat3(envRotation) * dir` (`toEnvironment()` in `mesh.frag`), where `envRotation` is the
inverse of the entity's rotation. Its position doesn't matter.

## Shadows

`ShadowMaps` (`src/engine/render/shadowmaps.h`) renders the shadow maps of every light
with `shadows` on, up to 4 directional and 4 point lights in scene order (the others light
without shadows; a scene without lights gets the default sun, which casts them).

| Atlas | Size | Tiles | Projection |
|---|---|---|---|
| directional | 4096² | 4 cascades per light: one light gets 2 × 2 tiles of 2048², more lights a row of 4 tiles of 1024² each | orthographic along the light, one per slice of the camera's view (see below) |
| point | 3072 × 2048 | 6 × 4 of 512², one row per light, one cube face (+X −X +Y −Y +Z −Z) per column | perspective from the light, a little wider than 90° (24 border texels, `pointShadowRange.zw` gives tan(fov/2) and the face size), far plane at the farthest mesh |

- **Passes**: one per atlas, one viewport per tile; each mesh is drawn once per tile.
- **Cascades** (directional lights): the camera's view is cut into 4 slices by distance,
  from the near plane to the farthest mesh, with splits that blend logarithmic and uniform
  spacing (`CascadeSplitBlend` = 0.75). Each slice gets the tile that covers its bounding
  sphere, so the nearest cascade has the smallest texels, however large the scene. The
  sphere doesn't change size when the camera turns and its center is snapped to whole
  texels, so shadow edges don't shimmer while orbiting. The depth range starts at the mesh
  nearest to the light, so casters outside the slice still cast into it.
  `mesh.frag` picks the cascade from the distance along the camera's view
  (`cascadeSplits`, `cameraForward`); in the last 15% of a cascade, a per-pixel noise moves
  a growing share of pixels to the next one, so the change of resolution isn't a visible line.
- **Point lights**: views don't depend on the camera; the far plane reaches the farthest mesh.
- **Format**: `D32F` (or `D24`/`D16` where unsupported).
- **Closed meshes** (`Mesh::closed`, watertight: computed when a mesh is built or imported)
  write only their back faces, as seen from the light. Their depth is that of the object's
  far side, which near a contact (a cube on the floor) is close to the receiver's, so a
  blocker search (PCSS) gives a penumbra that shrinks to the contact instead of measuring
  from the top of the object. Open meshes (the plane) are drawn two-sided. A mirrored model
  matrix (negative scale) flips which faces are culled.
- **Bias**: slope-scaled depth bias in the shadow passes: pushed away from the light for
  open meshes (removes most acne), pulled toward it for back faces (so a back face touching
  the floor doesn't leak a line of light along the contact). The shader can add a normal
  offset on top.
- **Sampling** (`mesh.frag`): `lightShadow[i]` gives the slot of `lights[i]` (−1 = no
  shadows), its `size` and `softness`. Per slot (and cascade), a matrix turns a world position into
  `(uv, depth)` in the atlas on every backend (texture orientation, clip depth range and
  tile placement handled; point faces need the division by w), plus the tile's uv
  rectangle and what's needed to turn depth back into distance. Each atlas is bound twice:
  through a comparison sampler (`sampler2DShadow`: 1 = lit, 0 = in shadow, blended across
  4 texels) and as raw depth (`sampler2D`, nearest), for blocker searches like PCSS.
- **OpenGL**: the same texture bound with two samplers may not get both sampler states
  there; Direct3D 11 (the default), Vulkan and Metal are fine.
- **Clip materials** (alpha mode Clip) are drawn into the atlases by their own pipeline,
  two-sided, running the material to discard the pixels it cuts away: their shadows have
  the same holes.

### Translucent shadows

![A stained-glass pane's colored shadow, and subsurface scattering on the sphere](images/translucency.jpg)

Blend materials (glass, smoke) don't write the depth atlases. Their shadows go into the
**translucency map**: one RGBA16F texture at half the atlases' resolution
(`TranslucencyScale`): the directional atlas's region at the bottom (in QRhi's viewport
convention), the point atlas's above it, each with the same tiles as its atlas.
`translucencyDir` / `translucencyPoint` map an atlas uv to the map's uv. On their right,
two more regions hold the [front depth](#front-depth), so the texture is 3072 × 3072.

Cleared to 1 every frame, then every blend caster is drawn in every tile, two-sided, with
one blend state doing two things:

- **rgb** = dst × src: each layer multiplies the light by what it lets through
  (`shadow_material.glsl` writes 1 − alpha), so two alpha 0.5 panes let a quarter through,
  in any order.
- **a** = min(dst, src): the linear depth of the nearest translucent caster (directional:
  the atlas depth; point: distance along the face's axis / far), 1 where there's none.

A receiver uses rgb only where it's farther from the light than that depth, so the glass
doesn't shadow itself and what stands between it and the light isn't darkened. Clear
pixels (alpha below 1/255) are discarded, so they don't count as the nearest caster. Not
handled: a receiver between two translucent layers gets both.

### Front depth

Closed meshes write only their far side into the depth atlases (see above), so the
atlases say where light **leaves** a solid object, not where it enters. For thickness
(subsurface scattering) the translucency map has two more regions, at a quarter of the
atlases' resolution (`FrontDepthScale`), right of the translucency regions:
`frontDepthDir` / `frontDepthPoint` map an atlas uv there. In the same pass as the
translucency, every built-in caster is drawn again (`shadow_front.vert/.frag`) with the
opposite culling (closed meshes: front faces; open meshes: both), writing rgb = 1 (the
blend leaves it as it is) and the linear depth into a, which keeps the minimum: the
nearest surface to the light. Thickness at a receiver ≈ its distance along the light's
axis minus that depth (in world units after scaling by `dirShadowRange.x` or `far`).
Clip and blend materials are not drawn into it. Half-float precision: a step of about
1/2048 of the light's depth range.

Bindings: the map is binding 19 of the mesh binding set. With the 15 samplers before it,
`mesh.frag` uses 16, the most Direct3D 11 allows per shader stage: a new sampled texture in
`mesh.frag` needs another one removed or merged first.

### Sphere lights and wide penumbrae (Author)

A light's `size` is physical. A point light is a sphere of radius `size`, which is also what the
Mitsuba export makes of it, so both pieces below can be checked against the reference.

**Shading (the light loop in `mesh.frag`).** The sphere changes how the light looks on surfaces,
not only its shadows. The standard real-time approximation is Karis, *Real Shading in Unreal
Engine 4* (2013):

- **Specular:** instead of the direction to the center, take the point of the sphere closest
  to the reflected ray (the *representative point*). With `r = lights[i].direction.w`,
  `R = reflect(-V, N)` and `Lc` the vector to the light's center:
  - `centerToRay = dot(Lc, R) * R - Lc`;
  - `closest = Lc + centerToRay * clamp(r / length(centerToRay), 0, 1)`;
  - the specular uses `normalize(closest)` as its light direction.

  A bigger sphere gives a bigger, softer highlight. To keep its energy, widen the GGX
  roughness `a` (alpha = roughness^2) to `a' = clamp(a + r / (2 * distance), 0, 1)` and
  multiply the specular by `(a / a')^2`.
- **Diffuse:** the center's direction is close enough. Clamp the distance to at least `r`
  (`dist2 = max(dist2, r * r)`): inside or right next to the sphere the 1/d^2 falloff would
  grow without limit.
- **Far away nothing changes:** the same intensity gives the same light.

**Point shadows (`Shadow()`).** PCSS at full resolution, as for the sun: a 16-sample blocker
search, then a 16-sample filter through the comparison sampler, both with the receiver plane's
depth (`dzduv`). The light's size sets the penumbra, `2 * size * (dReceiver - dBlocker) /
dBlocker`, and both radii stay within 16 texels, inside the faces' border (24 texels), so the
samples never leave the face. Wider penumbrae were tried two ways and dropped: mips of the raw
depth (averaged depths across a silhouette are depths that don't exist: grain, cut shadows) and
variance shadow maps from mipmapped moments (box-shaped filtering, shadows shortened and
wobbly). Penumbrae as wide as a big sphere light casts will come from traced shadows (rays to
the light's disk against a BVH of the opaque meshes too), which are exact.

## Refraction

Blend materials can refract what's behind them (`transmission`, `ior` and the attenuation
inputs of the Material Output, see [materials.md](materials.md#refraction)). Rasterized,
without a path tracer: the screen-space approach of Wyman (2005, *An approximate
image-space approach for interactive refraction*), two interfaces.

When a frame has blend surfaces, the scene pass stops after the opaque meshes, and three
screen-sized maps are filled before it goes on with the blend ones:

| Map | Holds | Made by |
|---|---|---|
| `sceneColor` | the opaque scene (background, grid, opaque meshes), with mips | a copy of the scene target, mips generated |
| `sceneBackFaces` | xyz: the normal of the nearest back face of a closed blend mesh (world, pointing out); w: its view depth, 0 where none | `back_faces.frag`, front faces culled, own depth buffer |
| `sceneDistance` | the opaque scene's view depth | the distance pass (`scene_distance.frag`) |

`sceneUv(world)` in `mesh.frag` gives a point's texture coordinates in them and its view
depth, on every backend. A ray entering the front face at view depth `d` and refracted
travels about `sceneBackFaces.w - d` inside before the back face, where it is refracted
again. From there it marches along the new direction (growing steps, then a bisection)
until it passes behind `sceneDistance`, and reads `sceneColor` at that point (off screen:
from the environment). The mip is the larger of the roughness blur and the ray's
footprint (screen derivatives of where it reads), so the rim of a sphere, which squeezes
a wide view into a few pixels, doesn't alias.

Limits: one refractive layer (blend surfaces see the opaque scene only, not each other,
nor particles or fluid volumes, which come later); the back faces are the nearest of all
closed blend meshes, so overlapping ones share them; open meshes (a pane) have no back
face and are treated as thin; the copy costs a full-screen copy and its mips per frame,
only when blend surfaces are drawn; the march only knows the nearest opaque surface per
pixel, so a ray grazing a surface can flicker between hitting it and passing behind.

## Spectral tables

Refraction and absorption can be computed per wavelength (dispersion, the colors of thick
glass), and the rest of the frame stays RGB. Two tables make the round trip, bound to
every mesh (`SpectralTables`, `src/engine/spectral/`):

| Binding | Table | Holds |
|---|---|---|
| 25 `spectralCie` | 2D, 471 x 1, RGBA32F | texel i = 360 + i nm: the CIE 1931 colour-matching functions (2 degree observer) in rgb, D65 in a, divided by the integral of y bar x D65 so white integrates to Y = 1 |
| 26 `spectralRgbTable` | 3D, 64 x 64 x 192, RGBA32F | the Jakob-Hanika coefficients: a color in 0..1 becomes the smooth spectrum `sigmoid(c0 l^2 + c1 l + c2)` (l in nm), 0..1, whose color under D65 is that color |
| 27 `spectralSampler` | nearest, clamped | both are read with `texelFetch`; the lookups interpolate in full float |

`mesh.frag` reads them with `spectralCieAt(lambda)`, `spectralCoefficients(rgb)` and
`spectralEval(c, lambda)`, and has `XYZ_TO_LINEAR_SRGB`; its comment shows the integral
back to RGB. Lune's working space is linear sRGB (Rec.709 primaries, D65 white), the
space of Mitsuba's and pbrt's sRGB tables, which the table reproduces (same method, same
resolution), so spectra match the path tracer's.

- The CIE data are the CIE's own data sets at 1 nm (`ciedata.cpp`, generated, with their
  DOIs), D65 included.
- The coefficient table (Jakob and Hanika 2019, *A Low-Dimensional Function Space for
  Efficient Spectral Upsampling*) is optimized at build time by `lune_rgb2spec`
  (`tools/rgb2spec.cpp`, ~10 s): Gauss-Newton in CIELAB for each of 3 x 64^3 colors,
  each row walked from the middle outward from the previous solution. It's embedded at
  `:/spectral/rgb2spec_srgb.bin` (9 MB). Over a 13^3 grid of the RGB cube, the colors come
  back from their spectra within 0.0005 (`tst_spectral`); on the GPU within ~0.0002.
- Grays skip the table: the flat spectrum, exact.

## Caustics

Glass bends the light that goes through it: behind it the light is missing (its shadow)
except where it lands focused (the bright spot of a glass ball). `CausticMaps`
(`causticmaps.h`) computes both together for up to 2 lights (the first ones with shadows on
that see the glass from outside its bounds), from closed blend meshes whose material has
transmission (> 0, or linked).

Per light, one view fitted to the glass:

- point lights: a perspective view from the light;
- directional lights: an orthographic one along the light.

The view is fitted to the corners of the glass's bounds as the light sees them (an
asymmetric frustum, or an orthographic box across the light), made `Margin` (1.3) times
wider so that light bent outward still lands in it, and it reaches as far as the scene does.
Resolution 1024 x 1024 (`Resolution`). Two views share atlases 2048 x 1024, one region each.
On an RTX 4070 Super, `demos/glass_caustics.lune` at 1920 x 1080 takes 1.85 ms of GPU per frame
with caustics, against 0.92 ms without: about 0.9 ms per light (0.26 ms at 512, with steps on
the shadow's edge twice as large under a low light).

The passes, after the shadow maps, all in the views' space:

| Pass | Target | What |
|---|---|---|
| 1. receivers | `receiverMap`, RGBA32F | opaque surfaces (`caustic_receiver.frag`): world position, axis depth |
| 2. back | `glassBack`, RGBA32F | the glass's far side, front faces culled (`caustic_back.frag`): normal (out), axis depth |
| 3. front | `glassFront0..3` (MRT) | the glass's near side through its material (`caustic_material.glsl`, built like the shadow variant): position, axis depth / normal, ior / attenuationColor, transmission / attenuationDistance, dispersion, roughness |
| 4. trace | `hitMap0` RGBA32F, `hitMap1` RGBA16F (storage images) | `caustic_trace.comp`, a compute shader, 8 x 8 per workgroup: one photon per texel; where it sees glass, `tracePhoton()` follows the light through to a receiver (through the maps, or the glass's triangles: [Ray tracing](#ray-tracing)): where it lands (w 1; 0 lost), its weight |
| 5. beams | accumulation, RGBA16F, twice the resolution | `caustic_beam.vert/.frag`: one instance per cell of 2 x 2 neighboring photons; the cell's light (their average weight, one texel's worth) spread over the quad their 4 landing points span, so the receivers are covered without gaps; a cell under 0.5 texels^2 (the focus) becomes a Gaussian (sigma 0.75 texels) with the same light, and a cell over 24 texels on a side (across a discontinuity) is dropped; added up |
| 6. resolve | `causticMap`, RGBA16F | rgb = the beams, averaged 2 x 2, a = the glass's front axis depth (0: no glass) |

The geometry passes use `shadow_material.vert`. Its view block (binding 20, a dynamic offset
per view) starts with the clip matrix and `(forward, dot(eye, forward))`, from which a
fragment gets its **axis depth**: the distance along the view's axis, the same measure for
both kinds of view. The trace and beam passes see the whole view block: `viewToUv` (world to atlas uv,
divided by w), the eye, the region.

Normalization: without glass every cell would land on its own texel with weight 1, and
each texel would collect 1. The beams conserve the light: on `demos/glass_caustics.lune` the
map adds up to the landed photons' weights within 1%. The accumulation map is twice the
resolution because a quad lights the pixels whose centers it covers: one of a couple of
texels gets one texel too many or too few, a fine grid that the 2 x 2 average removes. So `causticMap.rgb` is the light through glass relative to the
unblocked light, in any view: a texel covers the same solid angle (point lights) or area
(directional ones) wherever it lands. With the placeholder photon (straight through, weight
= transmission) the map is 0.999 behind clear glass on `demos/glass_caustics.lune`, on both
Direct3D 11 and OpenGL.

`mesh.frag` reads it with `causticLookup(i, p)` (the caustics block): the light through glass
at p, the glass's front axis depth and p's own, and how much of p is in each case (no glass,
behind it, in front of it), asked of the 4 nearest texels and blended bilinearly like a
filtered shadow test. With a low light the shadow is stretched over the floor, each texel
of the view a long strip there: one test per texel would show its steps.

What the photons do (the path through the glass, the weight) and how `mesh.frag` uses the map
are the Author's (see "Caustics" in [materials.md](materials.md#caustics-author)).

Debugging: `LUNE_NO_CAUSTICS=1` turns them off (to compare, or to time them). With
`LUNE_DUMP_CAUSTICS=<folder>` set, the first frame with caustics writes its
maps there as `.pfm`: `map`, `receivers`, `back`, `front0`, `front1`, `hits` and `weights`
(the photons'), `positions` and `glass_shadow` (the traced shadows, screen-sized), each in two
files, rgb and `_alpha`.

Limits:

- 2 lights, 1024^2 photons each;
- glass doesn't receive caustics, and glass behind glass isn't seen (one front, one back per
  texel);
- RGB only: no dispersion in caustics yet.

Direct3D 11 leaves a pass's render targets bound into a following compute pass, and a texture
still bound as one reads as zeros there (the glass's front maps did). So an empty pass on the
map comes before the trace.

## Ray tracing

The first piece of hybrid rendering: rays traced in compute shaders against the glass's own
triangles, where the maps from the light or the camera only approximate them (exact exits,
internal bounces, glass behind glass). `RayScene` (`rayscene.h`) holds them in two levels:

- **Bottom:** a BVH per mesh range (a submesh), in the mesh's own space (`Bvh::build()`,
  `bvh.h`: binned surface area heuristic, 16 bins, up to 4 triangles per leaf). It's built
  the first frame the range is glass and kept while it is: 250 000 triangles take a fraction
  of a second (`tst_bvh`). All the trees share three storage buffers (nodes, vertices,
  triangles), their indices made global when they're put together.
- **Top:** the instances of the frame, uploaded every frame. For each one: which tree, its
  matrices (`worldToObject`, `objectToWorld`), its world bounds, its material's values (the
  Material Output's unlinked values: attenuation, ior, transmission, distance, dispersion,
  roughness, base color, metallic, emission; a slot without a node material gets its entity's
  color, roughness and metallic). Up to `maxInstances()`, set per ray scene.

Which instances go in is the Renderer's choice. It keeps two ray scenes:

- **`m_rays`, the glass** (up to 64): the glass slots, the same ones that draw into the caustic
  maps (closed blend meshes with transmission > 0 or linked), for the caustics and the traced
  glass shadows.
- **`m_sceneRays`, the whole scene** (up to 1024): every visible mesh slot, for the traced
  render. It's updated only while something traces it, so it costs nothing otherwise; its
  trees are built the first time a mesh range goes in (CPU, cached per range).

The top level is a plain list: a ray tests every instance's world bounds, then descends into
the trees whose bounds it crosses. Fine for tens of instances; a tree over the instances is
the next step for scenes with many objects.

`TraceAlbedo` (`tracealbedo.*`, `trace_albedo.comp`) checks the whole-scene ray scene: with
`LUNE_TRACE_ALBEDO=<file.png>` (or `.pfm` for linear values) the first frame with a scene shoots
one ray per pixel from the camera (`traceGlass()`, against every instance) and writes the
nearest hit's base color, lit plainly from the eye, plus its emission. On `glass_caustics`,
`materials` and the monkey it matches the rasterized frame's shapes and colors.
Changing a material only changes the instance list. The trees are rebuilt only for mesh ranges
that weren't glass before, and then the buffers are uploaded again: `generation()` changes,
and the binding sets that use them are rebuilt (`CausticMaps::updateTraceBindings()`).

The layout, as `caustic_trace.comp` declares it (std430, every member a vec4, uvec4 or mat4):

| Buffer | Per entry |
|---|---|
| `bvhNodes` (binding 8) | `vec4 lo, hi`: the box; `lo.w` the first child (interior: the children are adjacent) or the first triangle (leaf), `hi.w` the triangle count, 0 for interior (int bits) |
| `bvhVertices` (9) | `vec4 position, normal`, object space |
| `bvhTriangles` (10) | `uvec4`: three vertex indices |
| `rayInstances` (11) | a `uvec4` header (count), then `mat4 worldToObject, objectToWorld; vec4 lo, hi, material0, material1, material2, material3; uvec4 info` (root node, depth, first triangle, count). `material0` attenuation color + ior, `material1` transmission, attenuation distance, dispersion, roughness, `material2` base color + metallic, `material3` emission |

The shader has the lookups: `nodeFirst()`, `nodeCount()`, `triangleAt()`, `toObject()`, which
leaves the direction unnormalized so a distance t is the same in both spaces, and
`normalToWorld()`. The traversal and the intersections are the Author's (`intersectBox()`,
`intersectTriangle()`, `traceGlass()`, placeholders that hit nothing until then): see "Ray
tracing the glass" in [materials.md](materials.md#ray-tracing-the-glass-author).

Checked with a brute-force probe over the triangles (a temporary shader, not kept): a ray from
the light to each texel's glass entry point hits the glass exactly there, with the same normal,
on the sphere and on the 250 000-triangle monkey.

The traversal (`intersectBox()`, `intersectTriangle()`, `traceGlass()`) lives in
`raytrace.glsl`, with the buffers and lookups, and every compute shader that traces rays
includes it (`#include`, with `GL_GOOGLE_include_directive`: `qsb` resolves it, and its
dependency files rebuild the shaders when it changes).

### Glass shadows, traced

The caustic map decides whether a surface is behind the glass in the light's view. With a low
light every texel of that view is a long strip on the floor, so the shadow's edge shows steps.
Two passes at the end of `CausticMaps::render()` decide it per pixel of the screen instead:

1. **Positions:** the opaque surfaces from the camera (`caustic_receiver.frag` again, through
   one more view entry, the camera's), into a screen-sized RGBA32F map: world position, and
   distance along the camera's axis (0: nothing).
2. **Shadows:** `glass_shadow.comp`, one invocation per pixel. For each light with caustics,
   `ShadowSamples` (8) rays from the pixel's surface toward the light's disk (`lightRay()`: a
   point light is a sphere of radius `size`, a directional light a cone of `size` degrees; a
   Vogel spiral turned per pixel by `pixelNoise()`), against the glass (`glassTransmittance()`,
   the Author's, with `traceGlass()`). It writes `glassShadowMap` (RGBA16F, `UsedWithLoadStore`,
   twice the screen's width: view k's half at x + k * width): rgb the light the glass lets
   through along the rays that cross it (Fresnel at each surface, Beer-Lambert per wavelength
   with the spectral tables of `spectral.glsl`), a the fraction of the rays that cross it.

The rays run at half the screen's resolution (`CausticMaps::ShadowScale`: one pixel in 2 x 2,
the top-left one, into a smaller map), then `glass_shadow_upsample.comp` brings them back to the
screen's size: each pixel takes the 4 x 4 nearest traced ones, weighted by a tent 1.5 traced
pixels wide (which also smooths the 8 rays' noise) and by how close their surfaces are to its
own (distance from its plane, rebuilt from the positions map, relative to its distance from the
camera), so the shadows don't bleed across the edges of objects. This is a pass of its own on
purpose: done in `mesh.frag`, the same reconstruction made every mesh 8 ms slower on the monkey
even with the toggle off (the shader's registers grow whether the branch runs or not).

`mesh.frag` reads the result with `glassShadowLookup(i, coverage, through)` at its own pixel
(binding 30, through the material sampler), one texel. It answers only for opaque surfaces,
since the rays start from the camera's view of those. Both maps are made by
`CausticMaps::resize()`, in place, so the mesh binding sets keep pointing at them.

**The "Traced shadows" toggle** (`ViewSettings::tracedShadows`: the viewport's Shading bar,
"Rays", and View > Shading > Traced Glass Shadows; saved with the scene, used by F4 and
`--render`) switches between the two ways, for side-by-side comparisons:

- **on:** pass 2 runs; the photons leave out the glass's absorption (`viewOptions.x` = 0 in
  `caustic_trace.comp`), so `causticMap.rgb` says only where the light goes (focused, spread),
  and the color comes from the rays, per pixel and per wavelength; `causticInfo.w` = 1;
- **off:** pass 2 doesn't run, the photons take the absorption themselves (`viewOptions.x` = 1)
  and `glassShadowLookup()` answers false: the caustic map alone, as before the rays.

The spectral tables are in `spectral.glsl`, included by `mesh.frag` and `glass_shadow.comp`
(bindings 25..27). Node materials compile `mesh.frag` again at runtime from its source, where
`#include` has no file to resolve against: `Renderer` replaces the include line with
`:/shadersrc/spectral.glsl` when it reads the source.

Cost on the RTX 4070 Super at 1080p, monkey scene (250 000 triangles; GPU 14.0 ms with the
toggle off): 8 rays per pixel with every surface found by tracing again from the last hit
+57 ms; with one traversal collecting every hit (`traceGlassAll()`, the Author's: the optical
depth and the Fresnel product don't depend on the order of the hits) +23 ms; at half resolution
with the upsampling pass +8 ms. The first version (one ray toward the light's center, full
resolution) cost +1.1 ms.

## Traced render

The second tier next to the rasterized preview: a progressive path tracer against the whole
scene (`m_sceneRays`, see [Ray tracing](#ray-tracing)), the **Traced** shading
(`Shading::Traced`: the viewport's shading menu, View > Shading > Traced; saved with the scene as
`"traced"`). `PathTracer` (`pathtracer.*`):

- **One sample per pixel per dispatch:** `path_trace.comp` shoots a camera ray through a random
  point of each pixel (antialiasing), asks `radiance(ray, rng)` (the Author's integrator) and
  adds the result to the accumulation image (RGBA32F: the sum, and the count in a). Bad samples
  (NaN, infinity) count as black.
- **Samples per frame:** the viewport adds one a frame (it stays responsive); image renders
  (`Renderer::setInteractive(false)`) add up to `PathTracer::MaxSamplesPerFrame` (8), so the
  frame's own work (the raster passes, the composite, waiting for the GPU) is shared by them.
  Each sample of a frame has its own block of the trace uniforms (binding 0: its index) and of
  the photon map's (binding 13: its radius), picked with a dynamic offset
  (`uniformBufferWithDynamicOffset`; on the RT cores `VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC`),
  and its own photon passes before its dispatch. The image is the same as one sample a frame.
  In `demos/liquid_traced.lune` (1080p) the 256 samples went from 505 to 341 ms (the GPU busy
  95% of it instead of 75%).
- **Shown:** `trace_resolve.frag`, fullscreen in the scene pass instead of the background, grid
  and meshes: the average. Exposure, tonemapping and the camera's post effects follow as for
  the rasterized scene. The selection outline is still drawn over it.
- **Starting over:** when the camera, the image size or the scene change: a hash of the
  instances (meshes, matrices, material values), the lights block and the environment block and
  image, computed by the Renderer as it prepares the frame.
- **Stopping:** at `ViewSettings::tracedSamples` (1024 in the viewport). While it accumulates,
  `Renderer::needsAnotherFrame()` is true, so the viewport keeps asking for frames, and an image
  render waits for the samples (without the 30-second cap that texture loading has).
- **Image renders:** with the viewport's shading on Traced, the final image of F4 and the frames
  of F5 are the traced render, with Render Settings > Traced samples (`RenderSettings::
  tracedSamples`, 256) samples per pixel. The other passes of F6 stay rasterized.
- **The command line:** `Lune --render scene.lune out.pfm --samples N` renders the traced image
  with N samples per pixel (`.pfm`: linear radiance, for the comparisons with Mitsuba; `.png`:
  with the scene's exposure and tonemapping). Without `--samples`, a scene saved with the Traced
  shading renders traced with its Render Settings' samples, as F4 would.
- **Against fireflies:** Render Settings > Traced clamp (`tracedClamp`, 10) and Traced glossy
  filter (`tracedFilterGlossy`, 0.3), saved with the scene and followed by the viewport and the
  images (`RenderSettings::applyTraced` into `ViewSettings`; changing them starts over). The
  clamp caps the light one path brings after its first bounce; the glossy filter makes surfaces
  at least that rough after a diffuse bounce (the light mirrors reflect onto diffuse surfaces:
  caustics that neither light sampling nor BRDF sampling finds well). Both trade a little
  accuracy for less noise; 0 turns them off, and `--exact` turns both off for one command-line
  render (the comparisons with Mitsuba). `path_trace.comp` reads them as `options.xy`.

`path_trace.comp` gets the whole-scene ray scene (bindings 8..11, `raytrace.glsl`), mesh.frag's
lights and environment blocks (2, 3), the sky's cube (4) and its importance sampling tables
(22), the spectral tables (25..27, `spectral.glsl`), and the lookups: `hashU32()`, `random(rng)`,
`randomFree(rng)`, `environment(dir)` and `envTable(x, y)`. The rasterized passes before it (shadow maps, caustic maps) still run in this
mode; leaving them out is an optimization for later.

**Random numbers.** `random()` is low discrepancy: a scrambled Sobol sequence (Burley 2020,
"Practical Hash-based Owen Scrambling"). Each call is the next *dimension* of the pixel's sample
`frame.x`; dimensions go in pairs, each pair the first two Sobol dimensions (a (0,2)-sequence)
with its own shuffle of the sample numbers and an Owen scramble per pixel, so pairs don't
correlate and every power-of-two count of samples covers each pair's square evenly. It pays
where a dimension means the same draw in every sample: `main()` takes dimensions 0-1 (the pixel
jitter), each bounce starts at `2 + 32 * bounce` (`sampleBounce()`, the first line of the
integrator's loop), and the volumes' free flights, whose number of draws varies from path to
path, draw from `randomFree()` (PCG, each pixel and sample its own sequence) so they don't shift
the others. `#define LOW_DISCREPANCY 0` puts PCG back everywhere. `liquid_vortex.lune` (smoke
and a plane under the environment, 1280 x 720, against an independent PCG reference): the same
mean (ratio 1.000), about 10x less error at the same samples (relative MSE 0.0007 instead of
0.006 at 64, 0.00015 instead of 0.0015 at 256), each sample about 25% dearer: ~8x faster to a
given error.

**The sky's importance sampling tables.** An HDR with a small bright sun lights the scene mostly
through a few texels that a BRDF sample rarely hits. `EnvironmentDistribution`
(`envdistribution.*`) turns the environment's source image into the tables that pick a direction
with a probability proportional to the light it sends: the image resampled onto a fixed 2048 x
1024 equirectangular grid (averaged where it's larger, as the cube's half floats clamp it),
each texel weighed by its luminance times the sine of its polar angle (the solid angle of an
equirectangular texel), then each row's CDF over its columns and the CDF over the rows (the
rows' sums). `IblMaps` builds them on the CPU with the cube, when the source changes, and
uploads them into one R32F texture of 2048 x 1025 texels that lives as long as the maps (only its
contents change, so the path tracer's bindings stay): rows 0..1023 the rows' CDFs, row 1024 the
CDF over the rows in its first 1024 columns. The CDFs are inclusive (no leading 0; the last
value is exactly 1), and a row without light gets a uniform one, so every texel stays reachable.
`path_trace.comp` reads them at binding 22 with `envTable(x, y)`, a `texelFetch` through the
spectral tables' nearest sampler: a texture and no new sampler, because the shader already has
Direct3D 11's 8 storage resources. The grid is `equirect_to_cube.frag`'s, in the environment's
own space (`mat3(envRotation) * dir`). `tst_hdrimage` checks the tables (rising, ending at 1, the
rows weighed by solid angle, a sun found by the search, a black sky uniform). The sampling, its
pdf and the MIS weights are the integrator's: see "Environment importance sampling" in
[materials.md](materials.md).

### Hardware ray tracing (RT cores)

The traced shading traces on the GPU's RT cores when it has Vulkan ray queries: image renders
(F4, F5, `--render`) whatever backend the viewport uses, and the viewport itself on the Vulkan
backend. Elsewhere (the viewport on D3D11, D3D12 or OpenGL, a GPU without ray queries, a build
without the Vulkan SDK) the compute BVH traces as before.

- **The device:** `ImageRenderSession::preferHardwareRayTracing()` (set when a view is traced)
  makes `begin()` create a Vulkan device with the acceleration structure and ray query features
  (`VkRayTracing::createDevice`, `vkraytracing.*`) and import it into the QRhi, which QRhi
  can't do for its own devices. `VkRayTracing::isRayTracingDevice()` tells the PathTracer.
- **The viewport:** `QRhiWidget`'s device is created inside Qt, which enables extensions but never
  their feature structs and can't import a device. `VK_LAYER_LUNE_ray_tracing`
  (`src/vklayer/lune_vk_layer.cpp`, `lune_vk_layer.dll` and its manifest next to `Lune.exe`) is
  a Vulkan layer that adds them in `vkCreateDevice` when the GPU supports them: the ray tracing
  extensions, `accelerationStructure`, `rayQuery`, `bufferDeviceAddress` (in Qt's Vulkan 1.2
  features struct when it has one). Valid Vulkan, unlike enabling the extensions alone. `main()`
  enables it for Lune's process only (`VkRayTracing::enableViewportLayer`: `VK_ADD_LAYER_PATH`,
  and first in `VK_INSTANCE_LAYERS` so that layers below, validation among them, see the device
  as created); `isRayTracingDevice()` asks it which devices it changed
  (`luneLayerIsRayTracingDevice`). Instances older than API 1.2 are left alone.
- **The shader:** `path_trace.comp` itself, built a second time by glslangValidator with
  `#version 460`, `GL_EXT_ray_query` and `LUNE_RAY_QUERY` (`cmake/rayquery_variant.cmake`, into
  `:/shaders/path_trace_rq.spv`). With `LUNE_RAY_QUERY`, `raytrace.glsl`'s `traceGlass()` is a
  ray query against a TLAS (binding 12) with the same `Hit` out: the integrator doesn't change.
- **Acceleration structures** (`RtPathTracer`, `rtpathtracer.*`): a BLAS per ray scene tree from
  the tree's own vertices and triangles (so a ray query's primitive index is the tree's triangle
  index and the normals come from the ray scene's buffers, as on the compute path), built once
  and kept while the ray scene places it (`RayScene::placed()`); a TLAS of the placed instances
  every frame, one per frame in flight (custom index = `rayInstances[]` index, both faces).
- **The dispatch:** a native Vulkan compute pipeline (QRhi can't bind an acceleration
  structure), recorded between `beginExternal()` and `endExternal()` in place of the QRhi
  dispatch. Its descriptor sets come from the QRhi resources' native handles (`nativeBuffer()`,
  which also applies a dynamic buffer's pending writes; image views of `nativeTexture()`, whose
  layouts are moved and handed back with `setNativeLayout()`).
- **Checking it:** `--software-rays` (or `LUNE_SOFTWARE_RAYS=1`) renders with the compute BVH:
  the same random numbers, so the two images agree to the noise (`demos/materials.lune`, 256
  samples: the same mean, half the pixels bit-identical, 0.06% mean difference). RTX 4070
  SUPER, 1080p image renders: 1.6 ms a sample instead of 15.5 (`materials.lune`), 3.4 instead
  of 15.7 (`glass_caustics.lune`).

### Photon caustics

Paths find the light glass focuses only by chance (a diffuse bounce that happens to reach a light
through the glass), so caustics are the traced render's noisiest part, and the clamp removes them
altogether. A caustic photon map does them instead: progressive photon mapping in the form of
Knaus and Zwicker (2011), which fits the accumulation as it is. `PhotonMap` (`photonmap.*`, owned
by the PathTracer), before each sample:

1. `photon_clear.comp` empties the hash grid and the count of stored photons;
2. `photon_trace.comp` shoots Render Settings > Caustic photons (`tracedPhotons`, 262144) photons
   from the lights toward a sphere around every transmissive instance (`photonTarget`, worked out
   by the Renderer from their world bounds), through the glass, and stores the ones that reach a
   diffuse surface after it (`tracePhoton()`, the Author's);
3. `photon_grid.comp` files the stored photons in a hash grid (2^20 cells as wide as the radius;
   each cell a chain of photons, made with `atomicExchange`).

`path_trace.comp` then gathers, at its diffuse hits, the photons within this sample's radius (the
Author's). The radius shrinks from sample to sample, `r_{i+1}^2 = r_i^2 (i + alpha) / (i + 1)`
with alpha 0.7, starting from Render Settings > Photon radius (`tracedPhotonRadius`; Auto: 2% of
the glass sphere's radius): each sample's estimate is biased by its radius, and the average over
the samples converges to the caustic (the bias and the noise both vanish).

- **Buffers** (`photons.glsl`, bindings 13 and 14): the uniforms (`photonGrid`, `photonCounts`,
  `photonTarget`) and one storage buffer with a header (the count), then 32-bit words: each grid
  cell's first photon, each photon's next in its cell, and 12 words per photon (position, power,
  direction). One buffer because D3D11 gives a compute shader 8 buffer and image slots, and
  `path_trace.comp` already uses 7 (the ray scene's 4, the accumulation and the two guides): the
  gather side declares it readonly (`PHOTONS_READ_ONLY`). Lookups: `photonsOn()`,
  `photonRadius()`, `photonCell()`, `photonFirst()`, `photonAfter()`, `photonAt()`,
  `storePhoton()`.
- **Backends:** QRhi compute everywhere, the photons traced with the compute BVH. On a device
  with RT cores RtPathTracer traces them too: `photon_trace.comp` is built a second time with
  ray queries (`photon_trace_rq.spv`, like `path_trace_rq.spv`); its bindings are a subset of
  the path tracer's, so it shares the pipeline layout and the frame's descriptor set. A sample is
  then the map's clear pass (QRhi), `RtPathTracer::begin()` (the acceleration structures, the
  set), `tracePhotons()`, the grid pass (QRhi), `trace()`. Without `photon_trace_rq.spv` the
  photons stay on the compute BVH. In `demos/liquid_traced.lune` (1080p, 262144 photons, RTX
  4070 SUPER) a sample went from 4.2 to 2.0 ms (1.4 ms without photons), the image the same as
  the compute render's.
- **Command line:** `--no-photons` renders without the photon map (caustics from the paths alone:
  the reference to compare the photons against, with `--exact`). `--timings` prints where the
  time went (`ImageRenderSession::timings()`): making the device, until the first sample (the
  particles, the liquid's mesh, the BVHs, the pipelines), the samples (and the milliseconds per
  sample), and the denoise (readback, OIDN with its device made the first time, upload).
- **Starting over:** changing the photon settings or the glass restarts the accumulation (and the
  radius). With no transmissive instance, or Caustic photons at 0, the passes don't run and
  `photonsOn()` is false.
- An image render that stops getting samples (a pipeline that couldn't be made) gives up after 30
  seconds instead of waiting forever ("The traced render stopped adding samples.").

### Dispersion

The traced render splits light by wavelength only where it has to: a path (or a photon) stays
RGB until it refracts through a glass with `dispersion` > 0, then picks one wavelength for the
rest of its way (the Author's, "Spectral glass (Author)" in materials.md). The lookups are in
`spectral.glsl` (`spectralSampleWavelength()`, `spectralWavelengthWeight()`, next to the CIE and
RGB-to-spectrum tables, bindings 25..27, which `path_trace.comp`, its ray query variant and
`photon_trace.comp` all bind) and the ior per wavelength in `dispersion.glsl` (`Cauchy()`, moved
out of `refraction.glsl`, which includes it, so the compute shaders can have it without
mesh.frag's declarations). `demos/glass_dispersion.lune` is the caustics scene with a strongly
dispersive sphere, saved with the Traced shading.

### Denoising

Image renders of the traced shading are denoised once they have their samples (Render Settings
> Denoise traced images, `RenderSettings::tracedDenoise` / `ViewSettings::tracedDenoise`, on by
default; `--no-denoise`, and `--exact`, turn it off for one command-line render). The viewport
is denoised progressively with the same setting.

- **The guides:** `path_trace.comp`'s `main()` also follows each camera ray to its first surface
  (`firstSurface()`, no random numbers: the paths don't change) and sums its albedo (the base
  color; 1 for glass and liquids; the sky's color, at most 1, where nothing is hit) and world
  normal into two more images like the accumulation (`PathTracer::albedoGuide()`,
  `normalGuide()`, bindings 5 and 6; RtPathTracer binds them too).
- **The step:** `ImageRenderSession::render()`, after the last sample: the three images are read
  back, turned into averages and given to `Denoiser::denoise()` (Intel Open Image Denoise, the
  "RT" filter, HDR, high quality, albedo and normal guides). The result goes back into the
  accumulation as a sum with its count, so the resolve, exposure, tonemapping and post effects
  that follow treat it as any traced image.
- **The library:** OIDN (Apache 2.0) is unpacked into `third_party/oidn-<version>` (not in git;
  `git`-ignored); CMake takes its headers and copies its DLLs next to `Lune.exe` (the core, the
  CPU device with TBB, the CUDA device). `denoiser.cpp` loads `OpenImageDenoise.dll` at run time,
  so Lune builds and runs without it (no denoising then). Its device is the fastest OIDN finds
  (CUDA on NVIDIA), made once per process. The last denoise's filter and device buffers are
  kept for the next image of the same size and guides (made again when they change, or after a
  failure): a video's frames skip the filter's commit (its weights and kernels) and the
  allocations. At 1080p on an RTX 4070 SUPER the filter takes about 600 ms the first time
  (starting CUDA), then 145 ms with a new filter each time, 34 ms with the kept one.
- **The viewport** (`PathTracer::setProgressiveDenoise`, on where the Renderer is interactive:
  `Renderer::setInteractive(false)` for image renders): while it accumulates, at 16, 64, 256, ...
  samples and once more at the target, the three images are read back (QRhi fills them a frame
  or two later) and denoised on a thread of their own (`std::async`); the result is uploaded to
  a texture of its own (averages, alpha 1) and the resolve shows it until the image starts over
  (camera, scene, size). Accumulating goes on meanwhile; `PathTracer::busy()` keeps the viewport
  asking for frames until the last denoise is picked up. The first one waits for CUDA to start
  (about a hundred samples on the RT cores), the next ones arrive some 25 samples after their
  readback.
- **When it can't** (the DLLs missing, OIDN failing, or a Lune built while `third_party/oidn-*`
  had no headers: `__has_include` then leaves OIDN out, and ninja won't recompile `denoiser.cpp`
  when they come back, so touch it), the image stays noisy and the user is told:
  `ImageRenderSession::warnings()`, shown after Render Image (a warning over the result) and
  Render Video (in the summary) and printed by the command line ("Warning: ..."); in the
  viewport, `PathTracer::denoiseError()`, which `Viewport::warning()` reports once in a message
  box.
- `demos/materials.lune`, 32 samples: the RMS difference from a 1024-sample render falls from
  0.017 to 0.005; about 0.7 s for the denoise at 1080p, starting CUDA included.

## Viewport shading

`Renderer::setViewSettings()` (the shading bar at the top left of the viewport: a dropdown of modes, then the Sky and Post toggles; View >
Shading, and every pass of an image render):

| Shading | What the Renderer does |
|---|---|
| Wireframe | Meshes as lines (`wireframe.vert/.frag`, polygon mode Line), see-through, light gray. Where lines aren't supported (OpenGL ES): like Clay. |
| Clay | Every slot with the default pipeline and one gray color (roughness 0.6, metallic 0): node materials are still compiled, so their errors show. |
| Unlit | `lightCount.y = 1` for `mesh.frag` (below). |
| Preview | No scene lights (`lightCount.x = 0`, not even the default sun) and no shadow views: the environment alone. |
| Rendered | Everything. |

`skybox` off (or the Environment's `background` off) hides the environment background: the
grid's plain sky instead; in Traced, black, where a camera ray leaves the scene (bounce 0,
`backgroundShown()` in `path_trace.comp`, from the environment block's `envParams.w`), while
the environment still lights everything (Mitsuba's `hide_emitters`). And
`wireOverlay` draws dark, half-transparent edges over the shaded meshes (depth tested,
with a negative depth bias so they don't fight their own triangles).

**Debug views**: `lightCount.y` in the lights block tells `mesh.frag`'s `main()` what to
write instead of the shaded color (`DebugView` in `renderer.h`):

| View | `main()` writes |
|---|---|
| 1 Unlit | the base color, right after the surface (no lighting) |
| 2 Normals | the shading normal (normal maps, two-sided flip included) as 0.5 + 0.5 * N |
| 3 Depth | distance along the camera's view, 0 at the camera, 1 at the farthest mesh (`lightCount.z`, float bits, computed by the Renderer from the meshes' bounds) |
| 4 Direct | the light loop only: no environment, no emission |
| 5 Shadows | the lights' shadow factors averaged (translucent shadows keep their color), white = lit |

Views 1, 2, 3 and 5 are data: the Renderer sets exposure 0 and no tonemapping for them,
and `main()` writes each value through `debugValue()` (the inverse of the display's sRGB
encoding), so the 8-bit image holds the value itself (a normal pass reads back as the
normal). They are drawn on black: no environment background, no sky (an HDR sky without
tonemapping would just clip). View 4 is an image and keeps the Display settings. Blend materials keep their
alpha in every view.

## Post-processing

The effects of the scene camera's **Post Process** component (`PostProcess` in
`entity.h`), run by `PostProcessor` (`engine/render/postprocess.h`) in Rendered shading
when the shading bar's **Post** toggle is on (`ViewSettings::post`). The order is fixed:

| Stage | Effect | Shader | Reads |
|---|---|---|---|
| HDR, before tonemapping | depth of field | `post_dof.frag` (half size), `post_dof_composite.frag` | the scene, its depth; the half-size result |
| | bloom | `post_bloom_down.frag` ×6, `post_bloom_up.frag` ×5, `post_bloom_composite.frag` | the scene; the pyramid |
| display, after tonemapping | FXAA | `post_fxaa.frag` | the image |
| | chromatic aberration | `post_chromatic.frag` | the image |
| | vignette | `post_vignette.frag` | the image |
| | film grain | `post_grain.frag` | the image |

- An effect that is off has no pass. HDR effects ping-pong between two full-size HDR
  targets, and the display pass reads whichever holds the result. Display effects
  ping-pong between the display image and one more RGBA8 target, arranged so that the
  last one writes the display image (the overlay is drawn in that pass).
- Depth of field gathers at half size, where it costs about a sixteenth (half the radius in
  pixels, a quarter of the pixels): `inputSize` and the radius limit (`params0.z`) are the
  half size's, `texA` and the depth are read by uv. The pass is shifted by a quarter of a
  pixel, so each of its pixels is computed at the center of the full-size pixel (2i, 2j)
  rather than between four of them. Its alpha holds the blur that nearer objects spread
  onto the pixel. The composite, at full size, takes each pixel's own circle of confusion
  from the full-size depth, reads the half-size image only where its pixels lie at that
  depth (bilinear weights times a depth weight), and keeps the sharp scene below about one
  pixel of blur: in-focus outlines stay exactly as sharp as without the effect.
- Bloom's pyramid: `down[0]` is half the image, each next level half again (6 levels);
  then `up[i]` is made from the level below (`texA`) and `down[i]` (`texB`), and the
  composite adds `up[0]` (`texB`) to the scene (`texA`).
- Every post shader has the same bindings: the `PostBuf` block at 0 (`inputSize`,
  `outputSize`, `camera` = near, far, depth convention, scene time, then `params0`,
  `params1`), `texA` at 1, `texB` at 2 (linear, clamped) and the scene's depth at 3
  (nearest). Each shader's header lists what its `params0` holds. Pixel sizes in the
  settings are for a 1080-pixel-tall image and arrive scaled, so the look doesn't depend
  on the resolution.
- The depth is the scene pass's depth buffer, a `D32F` texture where the backend can
  sample it (`camera.z = 1`); otherwise a render buffer, and `camera.z = -1` with a white
  stand-in. Its values are 0..1 on every backend (the projection is OpenGL's, remapped by
  `clipSpaceCorrMatrix()`): the distance along the view is `2nf / (f + n - (2d - 1)(f - n))`.
- The shaders start as plain copies (bloom's composite returns the scene): the effects
  themselves are the author's to write.

## Particles

Entities with a **Particle Emitter** component (`ParticleEmitter` in `entity.h`), run by
`ParticleSystem` (`engine/render/particles.h`) in Rendered, Preview, Clay and Unlit shading.

- **Buffers.** Each emitter has a ring buffer of `max particles` slots of 64 bytes
  (`Particle` in `particles.comp`: position and age, velocity and lifetime, color, size /
  rotation / random). The same buffer is the compute shader's storage buffer and the draw's
  instance vertex buffer; QRhi orders the compute pass before the draw.
- **Time.** The simulation advances in fixed steps of one timeline frame from the start
  frame: frame `start + k` shows the particles after `k` steps. For each step due, the CPU
  evaluates the emitter at that frame (its animated transform, rate, shape, velocity and
  look) into a `Step` of the steps buffer, and counts the particles born by its end (the sum
  of `rate x dt`, as a double). One dispatch per frame then runs all of them: each thread
  takes its slot through every step, since particles don't interact. Going back in time, or
  any change to the emitter (its values at the first frame, its transform or its keys),
  clears the buffer and simulates again from the first step; more than 2400 steps continue
  on the next frames (`Renderer::needsAnotherFrame()`). So a frame looks the same whether it
  was played, scrubbed to, or rendered (F4, F5, `--render`).
- **Emission.** Particle `n` (counted from the start) goes to slot `n % max particles`,
  replacing whatever was there, and is born at a time spread evenly inside its step, then
  simulated for the rest of that step: streams stay smooth at any rate. `random(index,
  channel)` gives each particle its own repeatable random numbers (with the emitter's seed).
- **Forces.** Entities with a **Force** component (`ParticleForce` in `entity.h`: gravity,
  wind, turbulence, attractor, vortex) act on every emitter. Any entity can carry one, so a
  force on a mesh or an emitter follows it; its axis is the entity's local +Y. Each step
  lists the forces as they are at that frame in a forces buffer (`Force` in
  `particles.comp`: transform, type and settings), and `Step.forces` gives its range; editing
  a force simulates again like editing the emitter. What each type does is
  `forceAcceleration()`, the author's.
- **Colliders.** Meshes with a **Collider** component (`ParticleCollider` in `entity.h`:
  bounce, friction, thickness, on hit = bounce / stick / kill, resolution) act on every
  emitter, graph or not. `MeshSdf` (`engine/render/meshsdf.h`) turns the mesh into a signed
  distance field in its own space: `resolution` grid points along its longest side plus 4
  all around, each the distance to the nearest triangle (a BVH searched nearest first), with
  the sign of that triangle's facing (where several are about as near, the one faced most
  squarely decides). It's made on the CPU on every core the first time a mesh and
  resolution are needed (a primitive at 64: well under a second; a big mesh at 256 can
  take seconds, once) and kept while the mesh exists. The fields go one after another
  into one storage buffer shared by the emitters (`Sdf`, binding 5); each step lists its
  colliders in the emitter's colliders buffer (`Collider` in `particles.comp`: world to
  mesh space at the step's end, mesh to world at its end and start, the grid, the settings;
  `Step.colliders` gives the range), placed where the collider is at the frame that shows
  the step's result. After each step `collide()` gives every live particle to
  `collideParticle()` (the author's) once per collider, with where the step started.
  `colliderDistance()` reads the field (trilinear, the gradient by central differences
  turned into a world normal, the distance scaled to world units; `FAR_FROM_COLLIDER`
  outside the grid) and `colliderVelocity()` how fast the collider's surface moves there.
  Open meshes (a plane) are solid behind their faces, within the grid. Editing a collider,
  or its mesh, simulates again.
- **Curves.** Entities with a **Curve** component (`Curve` in `entity.h`: control points in
  the entity's space, smooth or polyline, open or closed; edited in the viewport, see
  `CurveOverlay`) are read by a graph's **Curve** nodes. `CurveMath::sample()`
  (`engine/scene/curve.h`) turns a curve into a polyline (16 samples per segment of a
  smooth curve: centripetal Catmull-Rom, so no loops or cusps), each sample with the
  distance along the curve; the samples of the graph's curves go to the emitter's
  `CurveSamples` buffer (binding 6), and each step puts where each curve is (its transform,
  and which samples are its) in the forces buffer after the graph's objects, from
  `Step.objects.z`. `curveNearest()` in `particles.comp` walks a curve's samples in world
  space and gives the node's outputs: the nearest point, the unit direction along the curve
  there, how far along (0..1) and how far away. The control points aren't animated, the
  entity's transform is. A graph's step costs more with long curves (`CurveSampleCost` per
  sample, in the frame budget). Editing a curve simulates again.
- **Graphs.** An emitter can have a node graph (`ParticleEmitter::graph`, edited in the node
  editor with the emitter selected) that decides what acts on its particles: force nodes
  chained into a **Particle Output** (the acceleration). `ParticleGraph`
  (`engine/material/particlegraph.h`) generates `graphAcceleration()` from it, with the node
  functions of `particle_nodes.glsl`, and `ParticleSystem` compiles particles.comp with it at
  runtime (cached by code). Built-in nodes: **Scene Forces** (every Force component; an
  emitter without a graph behaves like the default graph, which has just this) and
  **Object** (an entity's position and axes at each step, from the forces buffer after the
  step's forces, `Step.objects`), so a force can follow a moving entity. Unlinked values go to
  `SimBuf.graphParams` and editing them compiles nothing; a graph that doesn't compile leaves
  the emitter on the default shader, with the reason in the node editor.
- **Shaders.** `particles.comp`'s `main()` is the driver (which particle a slot gets, aging,
  dead slots); `emitParticle()` and `updateParticle()` are the author's, and start as stubs
  (every particle standing still at the emitter). `particle.vert` / `particle.frag` start
  as a few-pixel dot per live particle. A particle is dead when its age reaches its lifetime.
- **Soft particles.** With emitters in the scene, the scene pass ends before the particles:
  a distance pass (`scene_distance.frag`) turns the depth buffer into view depth (an R32F
  texture, pixel for pixel), then the scene's targets are drawn into again without clearing
  them (`PreserveColorContents | PreserveDepthStencilContents`), with the particles. In
  `particle.frag`, `texelFetch(sceneDistance, ivec2(gl_FragCoord.xy), 0).r` is how far the
  scene behind is, and `1.0 / gl_FragCoord.w` the particle's own view depth: the emitter's
  `softness` (DrawBuf.soft.y, one uniform buffer per emitter) says over what distance it fades
  out against surfaces. Where the depth can't be sampled, a stand-in is bound and soft.x is 0.
- **Sorting.** Alpha-blended emitters are drawn far to near: after the simulation,
  `particle_sort.comp` writes a key per slot (view depth; dead slots and the padding to a power
  of two go last), sorts the keys with a bitonic network (one dispatch per step, each with its
  own uniforms through a dynamic offset) and gathers the particles in that order into a copy,
  which the draw reads as its instance buffer. Additive emitters need no order and aren't
  sorted.
- **Stats.** The overlay shows the particles alive (estimated from the emission: born within
  a lifetime, at most the buffer), the emitters and the steps simulated in the last frame.

## Liquids

A particle graph with a **To Liquid** node in its chain (between the forces and the Particle
Output, like Houdini's particles into a FLIP fluid) draws its particles as a liquid instead of
sprites: one smooth surface of drops with a **material** of the scene on it, as a mesh would
have. Water and glass are the same material with other values (ior 1.33 or 1.5, the attenuation
color and distance), so a liquid can wear any material, refraction, absorption and dispersion
included, with the same code as the meshes. `demos/liquid_vortex.lune` is the vortex of
`particle_nodes.glsl` turned into water (its "Water" material). The particles still don't
interact (each follows the forces on its own), so the motion is the graph's, not a fluid
solver's; the node is where one would plug in.

**The node** (`toLiquidNode()` in `nodelibrary.cpp`, compiled by `ParticleGraph`): the
acceleration passes through unchanged; its settings are fixed values, not inputs, kept on the
CPU in `ParticleGraph::Liquid`: `material` (a `PortType::Material`, chosen from the scene's
materials in the node's properties; none: plain water, `waterGraph()` in `renderer.cpp`),
`radius` (the drops', world units; 0 = half each particle's size) and `smoothing` (the
smoothing filter's width in drop radii): the surface's shape. Editing them never simulates
again (`sameSimulation()` ignores them). A graph that doesn't compile runs on the default shader
and draws as sprites.

**The passes** (`LiquidRenderer`, `engine/render/liquids.*`; screen-space fluid rendering),
after the scene pass and the distance pass, before the particles:

| Pass | Target | Shaders | What |
|---|---|---|---|
| Depth | `liquidDepth` R32F + its own depth buffer | `liquid_sphere.vert` + `liquid_depth.frag` | Every particle a sphere, a camera-facing quad whose fragments find its surface (impostors): the nearest sphere's view depth (0: no liquid), dropped behind the meshes (`sceneDistance`), `gl_FragDepth` from `windowDepth()`. |
| Thickness | `liquidThickness` R16F, added (one / one) | `liquid_sphere.vert` + `liquid_thickness.frag` | Each sphere's chord along the view ray, `2 r sqrt(1 - c^2)`: how much liquid the ray crosses. |
| Smoothing | two R32F maps, ping-pong | `fullscreen.vert` + `liquid_smooth.frag` (Author) | `SmoothPasses` (4) passes alternating horizontal and vertical (`smoothDir`, one `SmoothBuf` entry per pass through a dynamic offset): the spheres melt into one surface. |
| (copy) | `sceneColor` with mips | | The scene so far, see-through meshes included: what the liquid refracts. |
| Material | the scene (kept), first in the particle pass | `fullscreen.vert` + the material's liquid variant | Where the smoothed depth isn't 0, the material's color on the surface replaces the scene's. |

**The material variant** (`Renderer::liquidPipeline()`): as for the caustics' glass fronts, a
fragment shader per material, compiled at runtime and cached with the material's other
variants: mesh.frag's declarations (above its material marker), the material's generated code,
then `liquid_material.glsl` (`MaterialCompiler::liquidSource()`). In it, mesh.frag's inputs
(`layout(location = N) in ...`) become plain variables: `main()` rebuilds the surface at its
pixel (view position from the smoothed depth, normal from its neighbors with
`liquidNormal()`), fills `v_world`, `v_normal`, `v_uv`, `v_tangent` and calls
`materialSurface()`, so the material sees the liquid as it would see a mesh. Its binding set is
the mesh one (`meshBindings()`: the entity block with an identity model and the material's
values and textures, lights, environment, `sceneColor`, `sceneDistance`, spectral tables...)
plus `LiquidRenderer::shadeBindings()`: `LiquidBuf` (31), the smoothed depth (32) and the
thickness (33), images read through `materialSampler`. Those two are `MipMapped` (only level 0
used): on OpenGL a texture without mips read through a mipmapping sampler is incomplete and
reads as 0. A variant that doesn't compile shows under the material, prefixed "Liquid: ".

`liquid.glsl` holds the block every pass shares (`LiquidBuf`: camera, projection, screen size,
the node's settings; at binding `LIQUID_BINDING`, 0 for the surface passes, 31 in the variant;
the eye is `eyePos`, since mesh.frag has a `cameraPos`) and the lookups between pixels and view
space: `viewPosition(pixel, depth)`, `pixelOf(viewPos)`, `windowDepth(viewPos)`. All the liquid
emitters share one surface with the first one's settings.

Cost on the RTX 4070 Super at 1080p: the whole `liquid_vortex.lune` frame, 7860 particles a
second living 1 s, about 5 to 7 ms of GPU with the stand-ins.

### Traced liquids

The traced render can't use the screen-space surface (it's a picture from the camera, not
geometry), so the liquids become a mesh (`LiquidMesher`, `liquidmesher.*`) that goes into the
scene's RayScene as one more instance, with the liquid's material (the To Liquid node's, or
plain water) at an identity model: the path tracer refracts, absorbs, disperses and casts
caustics through it with the glass's code, and the photons aim at it too.

1. **Readback:** in the Traced shading, after `ParticleSystem::simulate()`, the liquid emitters'
   particle buffers are read back (`readBackBuffer`, a batch of their own right after the
   compute pass), when the particles (`ParticleSystem::changeCount()`), the scene time or the
   liquid settings changed since the last one, and only one at a time.
2. **Drops:** the living particles, each with the screen-space liquid's radius
   (`liquid_sphere.vert`: the node's radius or half the particle's size, grown in over the
   first 10% of its life and shrunk away over the last 15%). The first emitter's settings and
   material go for all of them, as on screen. The same drops as the current mesh's: nothing to
   do.
3. **Meshing**, on a thread of its own (`std::async`): a grid whose cell is half the largest
   drop radius (`CellPerRadius`; wider when the liquid would need more than `MaxGridPoints`, 256,
   along an axis), over the drops' reach plus two cells. Only the points some drop reaches
   ask `LiquidSurface::field()` (the Author's, `liquidsurface.*`; the drops within reach of the
   point found through buckets as wide as the largest reach; the slices spread over every core);
   the rest are outside. Then **surface nets**: a vertex in each cell the field changes sign in,
   at the average of its edges' zero crossings, its normal the trilinear field's gradient
   (pointing out); a quad (split along its shorter diagonal) across each grid edge with a sign
   change, wound to face out (and every triangle turned if the enclosed volume came out
   negative). Surface nets can leave non-manifold edges where two blobs touch at a corner, so
   the mesh isn't always `closed`; the path tracer doesn't need it (it reads which side it hits
   from the normals).
4. **Holding:** every readback is tagged with its scene time; `LiquidMesher::upToDate(seconds)`
   is true when the mesh is the liquid at that time. Until then the Renderer holds the path
   tracer (`PathTracer::setHold()`: no samples, `busy()` stays true, so an image render waits
   for the mesh); a new mesh is a new instance, so the accumulation starts over.
5. **RT cores:** RtPathTracer remembers which tree each BLAS was built from and builds it again
   when the tree at its key changes (a new mesh at a freed one's address).

6. **The cache:** every mesh made is kept in system memory, by its drops and smoothing, for
   every LiquidMesher in the process (the viewport's and each image render's, so a video
   rendered again after a change to the materials, lights or camera finds its frames there).
   Before meshing, drops the same as a kept mesh's (compared in full, not only by their hash)
   take that mesh and the job is skipped. Keyed by the drops themselves, it can't go stale: an
   edit that moves the particles makes other drops, and new `LiquidSurface` code means a new
   process. The budget is Edit > Preferences > Liquid cache (1024 MB; 0 turns it off,
   `LiquidMesher::setCacheBudget()`); past it the least recently used meshes go first.

The stats overlay shows the last mesh (drops, grid, triangles, milliseconds, "cached" when it
came from the cache) and what the cache holds. With the Author's metaball field,
`demos/liquid_traced.lune` (the vortex at frame 90, Traced): 6858 drops, a 79 x 115 x 78 grid,
48844 triangles in about 75 ms; the first sample comes about 270 ms after the frame starts, and
about 130 ms when the mesh comes from the cache (the rest is the particles simulated up to the
frame and read back).

## Fluids

Entities with a **Fluid Volume** component (`FluidVolume` in `entity.h`) hold a box of gas
simulated on a grid, fed by entities with a **Fluid Source** (`FluidSource`); `FluidSystem`
(`engine/render/fluids.h`) runs them in every shading but Wireframe; Traced reads them
themselves (see [Traced smoke](#traced-smoke)).

- **Grid.** Cubic voxels, `resolution` of them along the box's longest side. The fields are 3D
  textures: velocity (voxels / s, along the box's axes) and density (x = smoke, y =
  temperature) as RGBA16F pairs, pressure as an R32F pair, divergence as one R32F. Each pass
  reads its inputs as sampled textures (linear filtering) and writes the other texture of a
  pair as a storage image; then the pair swaps.
- **A step** (one timeline frame) runs `fluid_source`, `fluid_advect`, `fluid_forces`,
  `fluid_divergence`, `fluid_pressure` (x pressure iterations) and `fluid_project`, all
  reading the step's `FluidBuf` (dt, time, solver settings, world up and up to 8 sources in
  grid space, as they are at that frame) through a dynamic offset. Like the particles, frame
  `start + k` shows the fields after `k` steps from cleared fields (`fluid_clear.comp`), edits
  simulate again, and catching up is spread over frames within a budget of voxel passes.
- **Direct3D 11.** Each dispatch is a compute pass of its own: QRhi unbinds the storage images
  only when a pass begins, and a texture still bound for writing can't be read (the runtime
  drops the read, which returns zeros). Qt 6.8 also makes a 3D texture's storage view with a
  depth range of zero slices; `FluidSystem` makes that view itself, over every slice, where
  QRhi looks for it first.
- **Drawing.** The box (`fluid_volume.vert`, 36 vertices, front faces culled so the inside
  shows when the camera is in it), over the scene with premultiplied alpha in the particles'
  pass, before them, without depth testing: `fluid_volume.frag` marches through the density
  and stops at the scene's view depth. It gets the main light (the first directional one).
- **Smoke from particles.** A particle graph's **To Smoke** node names a Fluid Volume and
  says how much smoke and heat each particle gives, how much of its velocity, and how far it
  reaches. Its particles aren't drawn as sprites; each live one adds to the voxels around it
  (`fluid_particle_splat.comp`: the driver finds the voxels within its radius, at most
  `SmokeRadiusCap`, and sums smoke, heat, a weight and velocity × weight with `atomicAdd`,
  fixed point, into the volume's accumulation buffer, `fluid_particle_accum.glsl`; how the
  smoke spreads, `splatWeight()`, and how much a particle gives over its life,
  `particleStrength()`, are the author's). The volume's `mode` says what that's for:
  - *simulate*: a source. The volume steps its To Smoke emitters itself, one step at a time
    between its own passes (`ParticleSystem::stepDriven()`: the emitter's steps go to the
    simulation shader one dispatch each, `SimBuf.counts.w` saying which step), so the
    particles and the gas stay in lockstep; before each step's source pass the buffer is
    cleared and splatted, and `fluid_source.comp` reads it with `particleSourceAt()`
    (`fluid_particles.glsl`, binding 7; `FluidBuf.solver2.w` = 1). An emitter that isn't at
    the volume's step (it was edited, the volume went back) starts both over; such a volume
    keeps no snapshots (the particles have none), its cached frames work as usual.
  - *particles*: no simulation. Each frame the particles as they are are splatted and
    `fluid_particle_resolve.comp` turns the sums into the density field (smoke, heat), clearing
    the buffer: smoke exactly where the particles are, shaped by their forces, curves and
    colliders. No detail (no rest coordinates without a simulation).

  Up to `MaxSmokeEmitters` (4) emitters per volume; the buffer is 24 bytes a voxel, made when
  particles first feed the volume.
- **Shaders.** The solver passes and the march are the author's; they start as copies (the
  fields don't change) and a transparent march.

### Traced smoke

The Fluid Volumes simulate in the Traced shading too (`FluidSystem::simulate()` runs in every
shading but Wireframe); the path tracer reads their fields directly, without a mesh:

- **What it gets:** after the simulation, `FluidSystem::tracedVolumes(PathTracer::MaxVolumes)`
  (the volumes with fields this frame, by entity id, at most 4) goes to
  `PathTracer::setVolumes()`: each one's density texture (the simulation's current one, or the
  cached frame unpacked), its box, grid and look (density, colors linear, emission).
- **In `path_trace.comp`** (`trace_volumes.glsl`, bindings 15..21 and 28..36): a block with the volumes'
  matrices and look (15), their fields (16..19, one `sampler3D` each, linear: separate bindings
  because a path picks its volume per pixel; a 1x1x1 texture of zeros for the unused ones) and
  their largest smoke (20). Lookups: `volumeCount()`, `volumeRange(i, ray, tMin, tMax, t0, t1)`
  (the box's slab test, in world t), `volumeFields(i, world)` (smoke, temperature),
  `volumeMaxSmoke(i)`, `volumeSigmaT(i, smoke)`, and the majorant grid's `volumeBrickCount(i)`,
  `volumeBrickMax(i, cell)`, `volumeGridRay(i, ray, o, d)`. The integration, `volumeScatter()` and
  `volumeTransmittance()`, is the Author's (materials.md, "Smoke in the traced render").
- **The majorant:** delta tracking needs the largest extinction along a ray; the largest smoke
  of each grid is found on the GPU when the fields change, before the samples:
  `trace_volume_columns.comp` (the largest along each column of voxels into an R32F image the
  grid's x by y) and `trace_volume_max.comp` (one group reduces it into the volume's texel of a
  4 x 1 R32F texture). A texture rather than an atomic buffer: `path_trace.comp` already has 8
  storage images and buffers, Direct3D 11's limit for a compute shader (`tst_material`'s
  `pathTraceFitsDirect3D11` checks it).
- **The majorant grid:** one majorant for the whole box makes every ray pay for the densest
  voxel, wherever it goes: in `demos/liquid_vortex.lune` the smoke's peak grew from 0.1 to 2.2
  over the first 60 frames and the samples' GPU time with it, though most of the box stays thin.
  `trace_volume_bricks.comp` (in the same passes) also keeps the largest smoke of each cell of
  `PathTracer::BrickSize`^3 = 8^3 voxels, counting the voxel around it (what linear filtering
  reads from inside the cell), in an R32F atlas (binding 21): a volume's cells x * y along a row,
  one row per z, 32 rows per volume (256 voxels a side at most). A DDA through the cells
  (the Author's) tracks each with its own majorant. The same scene at frame 60 (grid 256, 64
  samples at 1080p): 1270 ms of GPU per frame with the global majorant, 154 ms with the cells
  (a check implementation), the image the same.
- **Starting over:** on a hash of the block and each volume's texture, step and
  `revision` (FluidSystem bumps it whenever a pass writes the fields; in Particles mode, which
  splats every frame, only when the time, the emitters or their steps changed). `setVolumes()`
  comes after `prepare()` in the frame, so it starts over and writes the sample blocks again
  itself. While the simulation catches up (`FluidSystem::pending()`) the frame adds no samples,
  as with the liquid's mesh.
- **RT cores:** RtPathTracer binds the same resources natively (the volume textures as
  combined image samplers with its linear sampler, the maxima with its nearest one, the rest
  fields as sampled images with the linear one).
- **Detail:** each volume's two rest fields (the current pair, or the cached frame's) at
  bindings 28..35, `texture3D`s with one linear sampler (36): with a combined sampler each,
  `path_trace.comp` would need 16 samplers, Direct3D 11's whole budget (`pathTraceFitsDirect3D11`
  checks it). The block carries fluid_volume.frag's detail values (amount, A's weight, noise
  cycles per axis); lookups `volumeHasDetail(i)`, `volumeDetailAmount(i)`, `volumeRestWeight(i)`,
  `volumeRest(i, world, a, b)` (the noise coordinates). A detail factor `max(0, 1 + amount *
  noise)` can raise the smoke by up to `1 + |amount|`: `volumeMaxSmoke()` and `volumeBrickMax()`
  include that bound, so the majorants still hold. The noise itself is in `fluid_noise.glsl`,
  included by `trace_volumes.glsl` and meant for fluid_volume.frag and fluid_shadow.frag too (its
  OpenGL rebuild expands includes from `:/shadersrc`); the factor in the tracking is the
  Author's (materials.md, "Smoke in the traced render", 4).

## Scene cameras

An entity with a **Camera** component (field of view, near, far) looks along its local
−Z axis with +Y up; the first enabled one is the scene camera (`Scene::sceneCamera()`).
`OrbitCamera::fromSceneCamera()` turns it into a view (with `roll`, the turn around the
view direction; the pitch is limited to ±89° like every OrbitCamera), and
`sceneCameraRotation()` goes back (Align Camera to View, Add > Camera).

**Camera View** (Numpad 0): the viewport follows the scene camera every frame, without
the panels' lens shift. When the render size isn't the viewport's, the parts outside the
image are darkened (passepartout) and the vertical field of view is widened so the
frame shows exactly the camera's. Orbiting, panning, zooming or flying leaves it. Cameras
are drawn as frustums in the overlay and selected by clicking their lines.

## Image renders

Render > Render Image (F4) and Render Passes (F6) draw the scene from the scene camera
(or, when the scene has none, from the viewport's camera with its lens shift dropped) through
`renderImages()` (`imagerender.h`):

1. A new QRhi of the viewport's backend, its own `Renderer`, and an RGBA8 texture target
   of the requested size. Nothing is shared with the viewport, so its size, overlays and
   glass panels never reach the image, and its GPU state isn't touched.
2. Per pass, offscreen frames (`beginOffscreenFrame`): each pass is its own frame, since
   uniform buffers are rewritten every frame. Frames repeat while textures are still
   loading (at most 30 s), then the last one is read back: 8-bit, after exposure and
   tonemapping, without grid lines, overlay or outline.
3. Everything is released; the editor writes the PNG files and opens the result window.

Passes (`imagePasses()`): rendered, wireframe, clay, unlit, preview, rendered + wireframe,
normals, depth, direct light only, shadows only. Files:
`<folder>/<scene>_frame0001.png` (F4), `<scene>_frame0001_<pass>.png` (F6), numbered with
the frame shown in the Timeline. The settings
(size, folder, passes) are saved in the scene's editor state; the background and the
post-processing follow the viewport's Sky and Post toggles. The rendered pass gets the
camera's Post Process.

**Render Video** (F5) keeps one `ImageRenderSession` (device, target, Renderer) for every
frame of the timeline, so textures, environment maps and pipelines are made once. A copy of
the scene goes through the frames (`Scene::setFrame()`, `Animation::apply()`): the editor's
scene doesn't move, and the scene camera is read at each frame, so it can be animated.
Each video gets a version folder of its own in the render folder, one more than the highest
there (`RenderSettings::nextVersionFolder()`: `v1`, `v2`, ...), so a render never mixes with an
earlier one. Frames go to `<folder>/v3/frames/<scene>_frame0001.png` and so on, with progress
and Cancel (a cancelled render keeps its version); when `ffmpeg` is on the PATH they're then
encoded into `<folder>/v3/<scene>.mp4` (H.264, yuv420p, CRF 18, sizes rounded down to even,
exactly the timeline's frame count).

**From the command line**, `Lune.exe --render scene.lune [image.png]` renders the final
image without opening the editor (`frontend/core/batchrender.h`): the frame saved with the
scene, from its scene camera (or the saved viewport camera), at the size of its Render
Settings (1920 x 1080 when they follow the viewport), with its exposure, tonemapper and Sky
and Post toggles. Without a file name it goes where F4 would put it. The exit code is 0
when the image was written.

With a `.pfm` file name it writes the linear radiance instead: the renderer's linear output
(`Renderer::setLinearOutput()`, set before `initialize()`) keeps the display textures float
and makes `display.frag` pass the HDR scene through, with no exposure, tonemapping, sRGB or
effects, into an RGBA32F target read back as is. It also prints `frame_ms` (the average of 30
frames, each waited for) and `gpu_ms` (the GPU's part, from timestamps).

## Render farm

Several GPUs share one render, in one machine or several (`tools/render_farm.py`,
`GpuSelect`, the command line's farm options in `batchrender.cpp`).

- **Choosing the GPU:** `Lune --list-gpus` numbers the GPUs and `--render ... --gpu N` renders
  on one. A GPU is named by its LUID, the identifier Windows gives an adapter and that DXGI,
  Vulkan (`VkPhysicalDeviceIDProperties::deviceLUID`) and OIDN (`oidnNewDeviceByLUID`) all
  report, so the QRhi device (Direct3D through `QRhiD3D11/12NativeHandles::adapterLuid*`,
  Vulkan through an imported physical device), the Vulkan device with ray queries
  (`VkRayTracing::createDevice`) and the denoiser all land on that card. The list comes from
  Vulkan (discrete and integrated GPUs): DXGI can show a card twice, once more under the LUID a
  virtual display driver (an IddCx monitor) gives it. Without `--gpu`, each device picks as it
  always did.
- **Frames:** `--render scene.lune folder --frames a-b` renders those frames as F5 would, in one
  session, printing each file. A chunk that starts mid-timeline simulates from the start before
  its first frame, so its frames are the same as a continuous render's (checked on
  `smoke_plume.lune`: frame 32 as the first of a chunk and inside a sequence, identical).
- **One image's samples:** `--render out.pfm --samples N --sample-offset K --no-denoise` traces
  samples K .. K+N-1 of the pixel's sequence (`PathTracer::setSampleOffset`: `frame.x` starts at
  K, and the photon map follows the index). `path_trace.comp` starts its sums over at index 0
  only, so from an offset the accumulation and the guides are zeroed by an upload. The
  sequence is one scrambled Sobol sequence, so the shares' averages weighed by their counts are
  the image all the samples make: `materials.lune`, 64 samples in four shares against 64 in
  one render, mean ratio 1.000001 and a mean difference of 0.016%, where two independent
  64-sample renders differ by 3.1%.
- **The farm:** `tools/render_farm.py` (standard library only). A job folder holds
  `job.json` (what to render), `claims/` and `done/`. A worker per GPU takes the next piece by
  creating its claim file exclusively (`O_EXCL`, which holds on a shared folder too), renders
  it with `Lune.exe`, writes its done file; the worker that sees every piece done takes the
  `finish` claim and makes the MP4 (ffmpeg) or merges the shares (`<scene>.pfm`), denoises the
  merge with OIDN's `oidnDenoise` (color only: the shares carry no guides) and writes a PNG
  preview (Reinhard and sRGB, not the scene's tonemapper). Other machines `join` the same
  folder with their GPUs. A dead worker's claim stays until deleted (`status` lists them).

## Simulation export

Lune's simulations in the formats the rest of a pipeline reads (Houdini, Blender, Nuke,
renderers): File > Export > **Fluids as OpenVDB...** and **Liquid and Meshes as Alembic...**,
over the timeline, or from the command line:

```
Lune.exe --export-sim scene.lune [--vdb folder] [--abc file.abc] [--frames first-last]
```

(both at once in one pass; without `--frames`, the whole timeline). It prints the libraries'
versions, a line per frame and the files written; exit code 0 when everything was written.

- **VDB:** every enabled Fluid Volume, one file per volume per frame,
  `<folder>/<volume>.<frame>.vdb` (`Smoke.0001.vdb`: Houdini's `$F4`, Blender's image
  sequence numbering). Each file holds `density` (the smoke) and, when the volume has any
  heat, `temperature`, both fog volumes, and `vel`, a vector grid in world units per second
  along the world's axes (the solver's voxels per second along the box's axes, times the
  voxel's size, turned by the box). Sparse: densities at or below 1e-4 stay inactive, and
  velocities under 1 cm/s (the pressure solve leaves tiny motions everywhere in the box);
  Blosc-compressed, active mask. A 38 x 64 x 38 plume is about 0.5 MB a frame. Each grid's transform puts voxel (i, j, k)'s center where
  Lune has it, `model * ((i + 0.5) / nx - 0.5, ...)`: the box's position and rotation, and a
  voxel size per axis (`size / n`, the counts being rounded: within a fraction of a percent
  of cubic). The box's scale is ignored, as in the simulation. A frame that came from the
  fluid cache has no velocity (the cache keeps only the densities), so no `vel` (a warning
  says so); an export from the start of the timeline simulates every frame and never hits it.
- **Alembic:** one Ogawa `.abc` for the range, sampled at the scene's frame rate, frame f at
  time (f - 1) / fps (Houdini's convention: its Alembic SOP shows Lune's frame numbers).
  Blender reads the times at its own scene frame rate (24 by default): set it to the scene's
  first, and Lune's frame f is then Blender's f - 1.
  The scene camera (the first enabled one, named as its entity): its transform at every
  frame (scale left out) and its lens, a film back 2.4 cm high, `aspect` times as wide (the
  render's size: Render Settings, 1920 x 1080 when they follow the viewport from the command
  line), and the focal length that gives Lune's vertical field of view; the clipping planes.
  Blender and Houdini frame exactly as Lune when their image has the same aspect.
  `Liquid` (scenes with a To Liquid node): the traced render's liquid mesh (`LiquidMesher`, world
  space), a new mesh at every frame (its topology changes; empty at frames without liquid), with
  point normals.
  Then every visible mesh entity: its mesh once (object space) and its transform at every
  frame, so animated objects move. Triangles go in clockwise (Alembic's front faces); names
  are the entities' (made unique, `[A-Za-z0-9_-]`).

**How** (`engine/io/simexport.*`): a copy of the scene goes through the frames on an
`ImageRenderSession` of its own, at 64 x 64 pixels nobody sees, exactly like Render Video:
the fluids and particles simulate from the timeline's start as in the editor. For the
Alembic the session renders traced with one sample, no denoise and no photons, only so that
the `LiquidMesher` meshes the liquid (and `render()` waits until the mesh is the liquid at
that frame). After each frame `ImageRenderSession::readFluidFields()` reads every volume's
current density and velocity textures back (`FluidSystem::shownFields()`: RGBA16F 3D
textures, a slice per readback, half floats to floats), and `liquidMesh()` hands over the
mesh.

**The libraries:** OpenVDB (12, with TBB, Blosc, Boost, Imath) and Alembic (1.8) are C++
libraries with heavy dependencies, so Lune doesn't link them. `lune_pipeline.dll`
(`src/pipeline/lunepipeline.*`) does, behind a small C interface (a version number, a
`.vdb` writer taking dense grids, an Alembic archive with objects, meshes and transforms),
and Lune loads it at run time with `QLibrary`, like the denoiser loads OIDN. The DLL and every
library it needs go into `build/pipeline/`, so they don't crowd `Lune.exe`'s folder; Windows
looks for a DLL's dependencies in its own folder only when asked, so `simexport.cpp` loads it
first with `LoadLibraryEx(LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS)`
and `QLibrary` then finds it loaded. Without the DLL
(or one of another version) the menu entries are greyed out with the reason in their tooltip
and `--export-sim` prints it.

Getting them (once, about 30 minutes of building): with vcpkg,

```
vcpkg install openvdb alembic --triplet x64-windows --x-install-root=<Lune>\third_party\vcpkg-pipeline --overlay-ports=<Lune>\cmake\vcpkg-ports
```

The overlay (`cmake/vcpkg-ports/openvdb`) is vcpkg's own OpenVDB port moved to 13.2.0 (its
`fix_cmake.patch` redone for that release): OpenVDB 13 is the first to know file version 225
(half grids), which Houdini 21 writes; 12 reads such files with a warning and can't read their
half grids. The reader turns half grids into float ones. Updating an install made with 12:
`vcpkg remove openvdb` with the same `--x-install-root`, then the install above; CMake warns
when it finds an older OpenVDB.

That leaves `third_party/vcpkg-pipeline/x64-windows` (not in git). CMake looks for it there
(`LUNE_THIRD_PARTY_DIR`, which a worktree can point at the main checkout's `third_party`),
finds OpenVDB and Alembic through their CMake packages, builds `lune_pipeline` and copies
`bin/*.dll` next to it (not `tbbmalloc_proxy.dll`, which would replace `malloc`); without
the folder it says "no simulation export" and builds Lune without it. OIDN and OpenVDB both
need `tbb12.dll`: when OIDN is there its copy (the newer, next to `Lune.exe`) serves both and
vcpkg's isn't copied, so the process has one TBB (oneTBB keeps the `tbb12` interface across
releases). The vcpkg libraries are release builds: the DLL is for the Release configuration.

**Checking the files:** Blender (Add > Volume > Import OpenVDB, File > Import > Alembic; its
Python has the `openvdb` module, a reader independent of Lune's), Houdini (File SOP,
Alembic SOP; `abcinfo` and `abcecho` in its `bin`). Checked on `demos/smoke_plume.lune` (a
box turned 30 degrees: voxel (0, 0, 0)'s center, the plume's bounds and its `vel`, the
source's world velocity, read back as Lune has them; `--frames 20-24` gives the same frame 24
as the whole range) and `demos/liquid_vortex.lune` (the liquid's mesh growing frame by frame,
front faces outward, the cubes static).

## Simulation import

Another application's simulations, read through the same `lune_pipeline.dll` as the export
(`engine/io/pipelinelibrary.*` loads it once for both; without it the imports are greyed out
with the reason).

### VDB import

A Fluid Volume in **File** mode (`FluidVolume::File`) draws an OpenVDB sequence instead of
simulating: a Pyro simulation from Houdini, or any `.vdb` per frame. File > Import OpenVDB, or a
`.vdb` dropped on the viewport, makes one (named after the sequence).

- **The sequence:** `file` is any file of it; the digits right before `.vdb` are the frame
  number (`VdbSequence::frameFile()`: `pyro.0001.vdb` -> `pyro.0042.vdb`, the padding kept).
  Timeline frame F reads number F + `frame offset`. A name without digits is one file for every
  frame. A missing file is an empty frame (and a warning on the console).
- **The grids** (`lune_vdb_read()`): the smoke is the float grid named `density`, else the first
  fog volume, else the first float grid; the temperature (`emission` draws it) is `temperature`,
  else `heat`, else `flame`. Both go into one dense grid over the smoke grid's active voxels,
  as the volume's density texture (RGBA16F: x smoke, y temperature). A grid with a frustum
  transform is refused. A temperature grid with another transform than the smoke's is sampled
  (trilinear) at the smoke's voxels.
- **The resolution:** the file's own (`resolution` isn't used: an upres from Houdini comes in
  with its detail), up to `FluidVolume::MaxFileAxis` (512) voxels along the longest axis, what
  the traced render's majorant atlas holds (`PathTracer::MaxBrickAxis`): a larger file is
  averaged down by a whole number of voxels per axis (`step`), so its smoke's mass stays. GPU
  memory: 8 bytes a voxel (one RGBA16F texture; the second density a simulation ping-pongs
  with is 1x1x1 here), about 210 MB for 330 x 300 x 260 voxels.
- **Placement:** the grid's own transform puts it in the world (where the other application
  had it); the entity's position and rotation move it from there. `size` isn't used.
- **Reading** (`VdbCache`, `engine/io/vdbsequence.*`): on two worker threads, three frames ahead
  of the one drawn, kept within 2 GB for the process (the least recently used dropped first).
  Until a frame is read, the last one stays on screen and `FluidSystem::pending()` is true, so
  image renders wait for it.
- **In FluidSystem:** like Particles mode, no simulation, no snapshots or cached frames, no
  detail (no rest coordinates); the textures are the file's grid rounded up to multiples of 8
  voxels (fewer remakes as a simulation's box grows; the padding is empty), the velocity,
  pressure and divergence only 1x1x1. A new frame is uploaded as a slice per upload entry and
  bumps `revision`, so the traced render starts over. The look (density, colors, emission,
  anisotropy), the rasterized and traced renders, the shadows and the VDB export work as for a
  simulated volume.
- **Checked:** `liquid_vortex.lune`'s smoke exported to VDB and read back in File mode renders
  the same traced image as the simulation (frame 251, 256 samples: mean radiance equal to 1e-5).

### Alembic import

File > Import Alembic, or an `.abc` dropped on the viewport, makes an entity per mesh and camera
of the archive. Each keeps an **Alembic** component (`AlembicLink`: the file, the object's path in
the archive, a frame offset) and follows its object: the file stays the source, so an archive
exported again from Houdini shows in the scene as it is.

- **Every frame** (`AlembicSource::apply()`, called at the end of `Animation::apply()`, so the
  editor, image renders, the command line and the export all see it): the object's world
  transform (its transforms and their parents', multiplied in the archive) becomes the
  entity's position, rotation and scale (`AlembicSource::decompose()`; a shear is lost); a
  camera gets its lens too (vertical field of view from the film back and focal length, the
  clipping planes); a mesh gets the mesh at that time. Timeline frame F reads the archive at
  (F + frame offset - 1) / fps seconds, Houdini's convention (frame 1 at 0 s), which Lune's own
  export follows. The editor also reads an entity again when its link changes or it's added
  (pasted, loaded), and every entity when the frame rate changes.
- **Meshes** (`lune_abc_read_mesh()`): polygon meshes and subdivision meshes (their cage),
  triangulated as fans, a vertex per face corner so split normals and UV seams stay; the file's
  normals (per corner, per point or per face), else smooth ones from the faces; UVs flipped to
  Lune's convention (Alembic's v grows up). A mesh that doesn't move is read once; one whose
  points move (a deformation, a liquid) is read at each time, kept within 1 GB for the process
  (the least recently used dropped first). Meshes aren't saved in the scene file: the link
  brings them back when it's loaded.
- **Archives** stay open, one reader each (a mutex each), opened again when the file on disk is
  newer. An object or file that can't be read is reported once on the console and left as it was.
- **Not yet:** materials and face sets (every mesh gets the default surface), curves and points,
  transforms evaluated between frames for the simulations (a collider following an Alembic
  object moves once a frame), reading in the background (a heavy deforming mesh is read on the
  frame's thread).
- **Checked:** an archive written by Blender 5.1 (a cube moving and turning, a grid deformed by a
  wave modifier, a camera dollying in), frames 1 and 48; and `liquid_vortex.lune`'s camera and
  plane exported to Alembic and read back frame the same image as the scene's own camera (the
  horizon on the same row, no pixel 10 levels apart).

## Comparison with Mitsuba

The validation of glass, absorption and dispersion: the same frame rendered by Lune and by
Mitsuba 3, a spectral path tracer.

`Lune.exe --export-mitsuba scene.lune folder` writes the scene for Mitsuba
(`engine/io/mitsubaexport.h`, which lists what maps to what): `scene.xml`, the meshes in world
space as PLY, the environment as `environment.hdr`, and `lune_mitsuba.json`. In short:

- Camera, lights (and Lune's default sun when there's none), the environment with its
  rotation and intensity, hidden from the camera when Lune doesn't show it.
- Point lights become spheres of their `size` with the same intensity: a path tracer can't
  reach a point light through glass, so its shadow would be black and have no caustics.
- Opaque surfaces: `principled` (base color, roughness, metallic, F0 0.04). Its diffuse is
  Disney's, not Lambert, so it differs a little at grazing angles.
- Glass (blend, transmission): `dielectric` with the ior, and attenuation as an absorbing
  interior medium. Its `sigma_t` is the spectrum `mesh.frag` uses: the Jakob-Hanika spectrum
  of `attenuationColor`, -log of it over `attenuationDistance`, every 5 nm.
- Dispersion: Mitsuba's dielectric has no spectral ior. The glass's ior is a scene parameter
  (`$ior_<n>`), and the sensor's spectral response is a band (`$wmin`..`$wmax`).

`tools/compare_mitsuba.py` (run with the venv's Python, see below) does the rest:

    tools\mitsuba\.venv\Scripts\python tools\compare_mitsuba.py scene.lune [--spp 1024] [--bands 16]

1. Lune exports the scene and renders `lune.pfm`, with its GPU time.
2. Mitsuba (`cuda_ad_spectral`, else LLVM, else scalar) renders the reference. Dispersive
   glass is rendered in 16 wavelength bands. In each band the sensor sees only that band, and
   the glass has the ior of the band's middle (Cauchy, from `ior` and `dispersion` as in
   `mesh.frag`). The bands add up to the image: on a test scene, 8 bands summed to the full
   render within noise.
3. Mitsuba renders at 16, 32, ... samples per pixel, timed, for the error against the
   reference over time.

**Light through glass.** A path tracer reaches a light by aiming a shadow ray at it, and
the shadow ray stops at any surface, glass included. It finds light that comes through glass
only by chance: a bounce off the floor has to hit the light itself. For a small sphere that
converges very slowly (at 2048 spp the shadow of clear glass is still nearly black); for a
point or a sun it never happens. So by default the reference is a hybrid, chosen per pixel by
what the camera sees first (`MitsubaScene` in the script):

- glass, transparent surfaces and the background: the path tracer, with every light;
- any other surface: the path tracer with only the environment, plus Mitsuba's particle
  tracer (`ptracer`) with the other lights. The particle tracer follows light from the
  lights, so it finds the light that comes through glass, shadows and caustics included.

The exporter marks the environment and the lights in `scene.xml`
(`<!-- lune:environment begin -->`, `<!-- lune:lights begin -->`) so the script can render
them apart. The split has three reasons:

- the particle tracer can't see glass from the camera;
- its environment light is several times too bright (Mitsuba 3.9);
- with the other lights it matches the path tracer exactly (checked on the lit floor).

Its limits, which the script prints and `report.json` lists:

- it ignores media, so the shadow of absorbing glass is too bright: validate caustics with
  clear glass (`demos/glass_caustics.lune`);
- it ignores the sensor's band, so it runs once, with glass at its base ior, and caustics have
  no dispersion.

`--no-hybrid` renders with the path tracer only.

It writes `lune.png` and `mitsuba.png` through the scene's own tonemapper and exposure,
`difference.png`, `compare.png` (the three side by side), `error_vs_time.png`, `report.json`
and the linear images. The errors are measured on linear radiance, over the pixels Mitsuba
covers (with the environment hidden, Lune shows the editor sky there):

- relative MSE, the curve: squared error over reference^2 + 0.01;
- RMSE;
- the mean absolute error of the displayed images.

The first two leave out the 0.1% of pixels with the largest errors. A point light's highlight
on glass is thousands of times brighter than the rest, and the reference's caustics have
fireflies, so those pixels would otherwise be the whole error. `rmse_all` keeps them.

The Python side: Mitsuba 3.9.1, numpy and matplotlib, in a venv that git ignores. Create it
with:

    py -3.12 -m venv tools\mitsuba\.venv
    tools\mitsuba\.venv\Scripts\python -m pip install -r tools\mitsuba\requirements.txt

Mitsuba has no wheels for Python 3.14 yet. The CUDA variant needs an NVIDIA GPU, and the LLVM
variant needs LLVM installed.

Times: Lune's is the GPU time of one frame. Mitsuba's is wall time after its kernels are
compiled, for every render the reference needs (hybrid: three). In banded renders this
includes about 0.2 s of overhead per band, which is why its curve then starts at about 3 s.

## Comparison with Houdini

Lune's traced render against Karma, on a scene exported with the simulation export (VDB, and
the Alembic for the camera and the meshes). Samples mean different work in two renderers (a
Lune sample is one path per pixel, Karma adds light and volume samples to each pixel sample;
a denoiser changes everything again), so they aren't compared: the time to reach the same
quality is. `tools/compare_houdini.py` answers two questions, separately:

1. **The same image?** Each renderer's converged reference (many samples, no denoise, linear)
   and their difference. Until they match, a speed comparison compares different pictures.
2. **Who gets there first?** Each renderer at increasing samples, timed, its error (relative
   MSE) against its *own* reference: its noise, whatever small look difference 1 leaves. One
   curve of error over time each; at a chosen error (clean to the eye), read off the times.

```
tools\mitsuba\.venv\Scripts\python tools\compare_houdini.py demos\liquid_vortex.lune --karma demos\renders\karma
```

Lune is rendered by the script at Karma's size (`Lune.exe --render out.pfm --samples N --size
WxH`, the traced times printed as `traced_sampling_ms` and `traced_denoise_ms`; its renders are
kept in `lune/` and reused). Karma's go into the `--karma` folder: `reference.exr` and the
series under any names. Each EXR's samples and render time come from husk's metadata (the XPU
render time, without the scene's loading); `times.json` (`{"file.exr": {"samples": N,
"seconds": S}}`) gives them where the metadata doesn't. Without `reference.exr` the run is
rough: Karma's most sampled image and Lune's at the same samples stand in for the references.
Apprentice's watermark corner is left out of every error. Raw (no denoiser on either side)
is the fairest test of the integrators; `--denoise` compares the denoised pipelines (Karma's
OIDN on too). Outputs: `references.png` (both references and their difference),
`error_vs_time.png`, `report.json`.

**Setting Karma up like Lune** (Solaris, Houdini 22): the VDB through a SOP Import; a Karma
Pyro material with Density Scale = the volume's `look.density`, the scattering color =
`look.color` in linear, the phase = `look.anisotropy`, fire off without emission; the camera
and meshes from the Alembic (Sublayer or Reference); the environment as a Dome Light with the
`environment.hdr` that `--export-mitsuba` writes; Karma Render Settings with the same
resolution (Apprentice renders 1280 x 720 at most), **Volume Limit** raised (its default, 0,
is single scattering: Lune's paths scatter up to 8 times), the denoiser off for a raw series.

## Glass panels

Every direct child widget of the viewport with the dynamic property `glass = true` (the
floating panels, the command palette, the stats overlay) is a *glass rectangle*. Each
frame the viewport collects their geometry (in device pixels) and hands it to the
renderer with `setGlassRects()`; the composite pass shows the blurred display image inside them,
with corners of radius `glassRadius` (default 12). The widget itself is then drawn by Qt
on top, with a translucent background from the stylesheet.

The viewport redraws when a glass widget moves, resizes, shows or hides, so the blur
follows drags and animations. Up to 16 rectangles are supported (`MaxGlassRects`, which
must match `MAX_RECTS` in `composite.frag`).

## Coordinate conventions

QRhi backends disagree on two things, and the renderer handles both:

1. **Clip space Y**: up in OpenGL, Direct3D and Metal; down in Vulkan
   (`QRhi::isYUpInNDC()`).
2. **Framebuffer / texture Y**: origin at the bottom in OpenGL, at the top elsewhere
   (`QRhi::isYUpInFramebuffer()`).

Rules used in Lune:

- **Matrices** are built in the OpenGL convention (`QMatrix4x4::perspective`, `lookAt`).
  Mesh shaders multiply by `QRhi::clipSpaceCorrMatrix()`, which adapts them to the
  backend.
- **Fullscreen passes** use `fullscreen.vert`, or `fullscreen_flipped.vert` when
  `isYUpInNDC() != isYUpInFramebuffer()` (Direct3D, Metal), so that texture coordinate
  (0, 0) is the same corner on every backend and every pass samples what the previous
  one wrote.
- **The grid** unprojects pixels with the inverse view-projection; the NDC y sign is
  passed as a uniform for Vulkan.
- **Screen positions** (gizmo, glass rectangles, overlay) are in widget pixels with the
  origin at the top left, like Qt. `OrbitCamera::project()` and `screenRay()` convert
  between world and screen with the same convention.

## Shaders

GLSL 440 sources in `src/engine/render/shaders/`, compiled at build time by `qsb` (Qt
Shader Tools) into `.qsb` files with SPIR-V, GLSL 300 es/330, HLSL 5.0 and MSL 1.2, and
embedded as resources at `:/shaders/<name>.qsb`. The list is in `qt6_add_shaders()` in
the root `CMakeLists.txt`.

Uniform blocks use `std140`, binding 0; textures start at binding 1. Meshes use binding 1
for the lights block, 2 for the environment block, 3–5 for the environment maps, 6 for
the shadow block, 7–10 for the shadow atlases, 11–18 for the material textures, 19 for
the translucency map (20: the shadow view of `shadow_material.vert`) and 21–23 for
refraction, 24 for the material textures' shared sampler, 25–27 for the spectral tables
(two images, one sampler), 28–29 for the caustics (an image, a block). The material textures are images without samplers
(`texture2D`), so `mesh.frag` uses 13 sampler slots: Direct3D 11 has 16 per shader stage. A block shared by
several shaders must be declared identically in each (see `mesh.vert`, `mesh.frag`,
`outline.vert`, `outline.frag`, `shadow.vert`, `shadow_material.vert`; `mesh.frag` and
`background.frag` for the environment block).

## Limits (current)

- No anti-aliasing on mesh edges (no MSAA yet).
- The grid doesn't hide the parts of meshes below the ground plane.
- The outline is designed for convex meshes centered on their origin.
- The selection outline is drawn in the HDR scene, so it will follow exposure.
- GPU timings aren't available: `QRhiWidget` doesn't expose the flag that enables GPU
  timestamps on its `QRhi`.
- The traced render takes at most 4 Fluid Volumes (`PathTracer::MaxVolumes`), without detail.
