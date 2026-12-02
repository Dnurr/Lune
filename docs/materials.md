# Node materials

Materials are node graphs, edited in the **Shading** workspace (tab at the right end of the
menu bar). A material lives in the scene's library and any number of entities can use it;
an entity without one keeps its own color, roughness and metallic.

An entity has one **material slot** per submesh of its mesh: a glTF file gets a submesh
per material, an OBJ one per `usemtl`, primitives have one. When there are several, a
slot chooser appears under the material combo box in the Nodes panel.

## Using them

1. Switch to **Shading**: the node editor takes the right side, the scene stays centered on
   the left, the assets stay at the bottom.
2. Select a mesh (click it in the viewport) and press **+** in the Nodes panel: it gets a new
   material, starting from its current look. The combo box assigns any existing material
   to the selected entity, or **None**.
3. Edit the graph:

| Action | How |
|---|---|
| Add a node | Right click on the canvas, or Shift+A |
| Link | Drag from an output to an input (or the other way) |
| Unlink / relink | Drag a linked input away: drop it on another input, or in the void |
| Edit values | Select a node: its unlinked inputs appear under the canvas (drag the label to scrub) |
| Move, select | Drag nodes; drag on empty space for a rubber band |
| Delete | Delete or X (the Material Output stays) |
| Pan, zoom, frame | Middle drag, wheel, F |
| Add an image | Drop image files from Assets (or the file manager) on the canvas: an Image Texture node each; dropped on a node with an image input, it becomes that node's image |

Everything is undoable. Errors (a graph without output, a shader that doesn't compile, an
image that can't be loaded) show in red at the top of the panel; meanwhile the entities
fall back to their own values.

### Textures

The **Image Texture** node samples an image at the mesh's UVs (or at its `uv` input when
linked, e.g. from **Texture Coordinate**). With the node selected, the panel shows its
image: click it to choose another, **x** removes it, and **Color / Data** says how to
read it:

- **Color**: an sRGB image (base color, emission). Sampled through an sRGB texture
  format, so the shader gets linear values.
- **Data**: values used as they are (normal, roughness, metallic, occlusion maps). Images
  whose file name says so (`normal`, `rough`, `metal`, `orm`, `_ao`...) start as Data.

Images load in the background: the material is drawn at once with a plain fallback
(white, or what the node declares), and the texture appears when it's ready. Supported:
what Qt reads (PNG, JPEG, BMP...), up to 8192 pixels (larger ones are scaled down). A
material can use up to 8 images. Paths are saved relative to the scene file.

### Alpha

The Material Output's **alpha** input (0..1) is used as the material's **alpha mode**
says, chosen in the row under the material combo box:

| Mode | Surface | Shadow |
|---|---|---|
| Opaque | alpha is ignored | solid |
| Clip | pixels with alpha below the **cutoff** are cut away, the rest is opaque (leaves, fences, chain links) | the same holes |
| Blend | see-through by its alpha (glass, smoke, decals): drawn after the opaque meshes, far to near, blended over them | translucent: lets 1 − alpha of the light through (alpha 0.5: half of it), layers multiply |

Link an Image Texture's `alpha` output (the image's alpha channel) into it, or type a
value. For blend materials, **absorption** (0..1, default 0) is the share of light a fully
opaque surface absorbs instead of letting through: it shapes the translucent shadow
(`shadow_material.glsl` decides how), so a clear white glass can still cast a faint one.

Blend surfaces don't write depth, so they never hide each other; they are sorted per
entity, not per triangle, so two crossing glass panes can show in the wrong order. Closed
meshes (a glass cube or ball) draw their far side first, then their near side.

### Subsurface

**subsurface** (0..1, default 0) is the share of the diffuse light that scatters inside the
surface instead of bouncing off it (skin, wax, leaves, marble, milk), **subsurfaceColor** the
tint it picks up, **subsurfaceRadius** how far it travels inside, in world units. They take
effect once `mesh.frag`'s light loop uses them (see "Subsurface in mesh.frag" below).

### Refraction

For blend materials, glass and liquids that bend what's behind them:

- **ior**: index of refraction (default 1.5; 1.33 water, 1.5 glass, 2.42 diamond).
- **transmission** (0..1, default 0): the share of the light that goes through the
  surface, refracted, instead of being diffused by it.
- **attenuationColor** and **attenuationDistance**: the color white light has after
  traveling that far (world units) inside, like glTF's volume extension. Thick parts get
  darker and more saturated than thin ones (Beer-Lambert).

- **dispersion** (default 0): how much the ior changes with the wavelength, splitting
  white light into colors; glTF's convention, 20 divided by the Abbe number (about 0.33
  for crown glass, 0.36 diamond, 1 for dense flint).

They take effect once `mesh.frag` uses them (see "Refraction in mesh.frag" below). The
renderer side is in [rendering.md](rendering.md#refraction).

### Importing glTF materials

Importing a glTF file (File > Import, double click or drag from Assets) adds its materials
to the scene as node graphs and puts them in the new entity's slots, in one undo step:

| glTF | Graph |
|---|---|
| base color texture x factor | Image Texture (Color) x Multiply Color, into Base Color |
| metallic-roughness texture | Image Texture (Data) -> Separate RGB: G x roughness factor, B x metallic factor |
| occlusion texture | R of its Image Texture (packed ORM images share one node) |
| normal texture | Image Texture (Data) -> Normal Map node, into Normal (left unlinked while there is no Normal Map node, see below) |
| emissive texture x factor | Image Texture (Color) x Multiply Color, into Emission |
| `alphaMode` MASK / BLEND, `alphaCutoff` | alpha mode Clip / Blend and its cutoff; base color texture's alpha x base color factor's alpha, into Alpha (OPAQUE leaves alpha unlinked) |
| `KHR_materials_transmission` | transmission factor (x R of its texture) into Transmission; the material becomes Blend |
| `KHR_materials_ior`, `KHR_materials_volume` | IOR; attenuation color and distance (the thickness factor is not read: the renderer measures the thickness) |
| `KHR_materials_dispersion` | dispersion |

Factors of 1 add no Multiply node; without a texture the factor is the output's value.
Images inside the file (`.glb`, data URIs) are referenced as `model.glb#image<N>`.
Not imported: texture transforms, second UV sets. Materials imported before alpha was
supported stay opaque: set their mode by hand, or import the file again.

## How it works

```mermaid
flowchart LR
    G["NodeGraph<br/>(scene material)"] --> C["MaterialCompiler<br/>GLSL materialSurface()"]
    L["material_nodes.glsl<br/>node_* functions"] --> N["NodeLibrary<br/>node types"]
    N --> C
    C --> I["insertInto(mesh.frag)<br/>between the markers"]
    I --> B["QShaderBaker<br/>(runtime, current backend)"]
    B --> P["pipeline per shader<br/>(cached by code)"]
    C --> S["shadowSource()<br/>mesh.frag declarations +<br/>shadow_material.glsl"]
    S --> B
    G -. "unlinked input values" .-> U["materialParams[]<br/>entity uniforms"]
```

- The compiler walks back from the Material Output, writes one call per node in dependency
  order, and assigns the output's inputs to a `Surface`.
- **Values are not in the code**: each unlinked input gets a slot of `materialParams[]`
  (a vec4 in the entity's uniform buffer, up to 32). Scrubbing a value only updates the
  buffer; the shader is compiled again only when nodes or links change, and compiled
  shaders are cached by their code.
- **Images are not in the code either**: each image input is a sampler slot,
  `materialTexture0..7` (bindings 11–18 of the entity's binding set), so picking another
  image only binds another texture. Textures are cached by (image, Color/Data) and shared.
- Unlinked inputs declared with `expr(...)` get that GLSL expression (the Image Texture's
  `uv` is `v_uv`; the output's `normal` is `normalize(v_normal)`).
- Ports of different types are converted when linked: a float fills a vec2 or vec3; a
  vec3 gives a float as its luminance and a vec2 as `.xy`; a vec2 gives a float as `.x`
  and a vec3 as `(x, y, 0)`.
- Colors are sRGB in the editor and arrive linear in the shader.
- Clip and blend materials also get a **shadow variant**: the declarations of `mesh.frag`
  (everything above the begin marker), the same generated code, and the `main()` of
  `shadow_material.glsl`, which discards what the material cuts away and, for blend,
  writes the light let through and the depth. Compiled only for materials that need it.
- The Renderer sets the pipelines from the alpha mode: blend materials draw with
  blending and without depth writes, after the others, sorted far to near.

## Writing nodes (Author)

A node type is a GLSL function in `src/engine/render/shaders/material_nodes.glsl`; no C++
needed. Its parameters are the ports (plain = inputs, `out` = outputs; `float`, `vec2` or
`vec3`, and `texture2D` for image inputs; the signature on one line), and `// @` comments
right above it describe it:

```glsl
// @node Fresnel Mix (Color)              title (category in the Add menu)
// @param a 0.8 0.8 0.8 color             default; `color`: a vec3 shown as a color
// @param b 0.1 color                     one number fills all three
// @param power 5 range(0.5, 10)          slider limits for the value editor
// @param result color
void node_fresnel_mix(vec3 a, vec3 b, float power, out vec3 result)
{
    vec3 N = normalize(v_normal);
    vec3 V = normalize(cameraPos.xyz - v_world);
    result = mix(a, b, pow(1.0 - max(dot(N, V), 0.0), power));
}
```

- `fixed` makes an input a setting on the node (no socket), like the Value node's number.
- `expr(<glsl>)`: unlinked, the input is that expression (no value to edit), e.g.
  `// @param uv expr(v_uv)`.
- `texture2D` inputs are images picked on the node (never linked), sampled with
  `texture(sampler2D(image, materialSampler), uv)`: the material textures share one sampler
  (Direct3D 11 allows 16 per shader). Their `@param` takes the
  fallback sampled without an image, `white` (default), `black`, `gray` or `normal`, and
  `linear` to default to Data (`normal` implies it):

```glsl
// @node Triplanar (Texture)
// @param image gray linear
// @param scale 1
void node_triplanar(texture2D image, float scale, out vec3 color) { ... }
```

- The functions are pasted above `materialSurface()` in `mesh.frag`, so they can use what
  `mesh.frag` declares before the material markers: `v_world`, `v_normal`, `v_uv`,
  `v_tangent`, the uniforms, the environment and shadow maps, `PI`.
- A malformed node is skipped and its error shows in the Nodes panel; `tst_material`
  checks that the shipped library has no errors and that a graph using it compiles with the
  real `mesh.frag`.

### Hooking mesh.frag up

`mesh.frag` declares `struct Surface`, `materialParams[]`, and a default
`materialSurface()` between `//@material-begin` and `//@material-end` (keep the markers).
`main()` must take the surface from it, instead of the entity values:

```glsl
Surface surf = materialSurface();
vec3 albedo = surf.baseColor;
float roughness = max(surf.roughness, 0.045);
float metallic = surf.metallic;
```

`Surface` also carries `normal` (world space, normalized: what normal maps bend; default
the interpolated vertex normal), `occlusion` (0..1, 1 = none) and `emission` (linear), plus
`alpha`, `absorption` and the subsurface fields (sections below).
Until `main()` uses them they have no effect: `N` from `surf.normal` (keeping the
two-sided flip), the ambient terms times `surf.occlusion`, `surf.emission` added to the
result.

New surface fields are added to `Surface`, to the default `materialSurface()`, and as
inputs of the Material Output node (`outputNode()` in `nodelibrary.cpp`).

### Alpha in mesh.frag

`surf.alpha` arrives with the mode in the entity uniforms: `material.z` is the cutoff
(clip materials only, 0 otherwise), `material.w` the mode (0 opaque, 1 clip, 2 blend).
Until `main()` uses them, clip materials look opaque (their shadows already have the
holes) and blend ones look opaque too:

- **Clip**: `if (surf.alpha < material.z) discard;` near the top of `main()` (harmless
  for the other modes, whose `z` is 0).
- **Blend**: the pipeline blends premultiplied color, `result = src.rgb + (1 - src.a) *
  dst.rgb`, so write `vec4(color * alpha, alpha)` for blend and alpha 1 otherwise. Which
  terms to scale is a shading choice: light a clear surface still reflects (specular,
  the environment's reflection) can stay unscaled, so glass keeps its highlights.
- **Translucent shadows**: blend materials don't write the depth atlases, so `Shadow()`
  doesn't see them yet. They are in `shadowTranslucency` (see the comment above it in
  `mesh.frag` and [rendering.md](rendering.md#translucent-shadows)): where the receiver is
  farther from the light than the stored depth, multiply its light by the stored rgb.

### Subsurface in mesh.frag

`surf.subsurface`, `surf.subsurfaceColor` and `surf.subsurfaceRadius` are meant for the
light loop in `main()`, where each light's direction, radiance and shadow are at hand (node
functions can read `lights[]`, but not `Shadow()`, which is declared after the material
block). Cheap raster approximations, which combine:

- **Wrap lighting**: diffuse from `(dot(N, L) + w) / (1 + w)` instead of `NdotL`, tinted by
  the subsurface color past the terminator.
- **Back light**: light coming through the object toward the viewer,
  `pow(max(dot(V, -(L + N * distortion)), 0), power)`.
- **Thickness**: the distance light traveled inside, attenuating the back light as
  `exp(-thickness / subsurfaceRadius)`. Not `dReceiver - dBlocker`: closed meshes put
  only their far side in the depth atlases, so for a solid that is about 0. The front
  depth in `shadowTranslucency` has the side facing the light (see the comment above it in
  `mesh.frag` and [rendering.md](rendering.md#front-depth)).

### Refraction in mesh.frag

`surf.ior`, `surf.transmission`, `surf.attenuationColor` and `surf.attenuationDistance`,
with the maps declared above `materialSurface()` (`sceneColor`, `sceneBackFaces`,
`sceneDistance`, read at `sceneUv()`; valid in blend materials when `sceneInfo.y` is 1).
A `TODO` at the end of `main()` marks the place. The steps of a two-interface refraction:

1. **Front**: `T1 = refract(-V, N, 1.0 / ior)` at the surface.
2. **Back**: the back face's view depth minus this fragment's (`sceneUv(v_world).z`) is
   how far along the view the ray travels inside; scale it along `T1` to get the exit
   point. No back face (w = 0: a pane): thin, the ray leaves right away, parallel to `-V`.
3. **Exit**: refract again with the back face's normal (pointing out, so flip it):
   `T2 = refract(T1, -Nback, ior)`; zero means total internal reflection (reflect instead,
   or fall back to the environment).
4. **Read**: march along `T2` until a point is behind `sceneDistance` (its `sceneUv().z`
   larger than the map at its uv), refine it with a bisection, and sample `sceneColor`
   there; the lod from the roughness blurs it (mips up to `sceneInfo.w`), the lod from the
   screen derivatives of the read position keeps it from aliasing. Off screen or
   behind the camera: `prefilteredMap` in direction `T2`.
5. **Absorb**: Beer-Lambert over the distance inside, `exp(-sigma * d)` with
   `sigma = -log(attenuationColor) / attenuationDistance`.
6. **Combine**: Fresnel decides how much is reflected (the specular and environment terms
   already there) and how much goes through; the transmitted light replaces the diffuse
   share by `transmission`. Write alpha 1: the scene behind is already in the color.

### Spectral refraction in mesh.frag

With the spectral tables (declared under `sceneUv()`, see
[rendering.md](rendering.md#spectral-tables)) steps 3–5 can run per wavelength, for N
wavelengths spread over 360..830 nm (jittered per pixel, so few are enough):

1. **Dispersion**: the ior at each wavelength from `surf.ior` (at 587.6 nm) and
   `surf.dispersion` (20 / Abbe number), e.g. Cauchy's `n = A + B / lambda^2` fitted to
   the Abbe number's definition (the comment on `surf.dispersion` has it). Each
   wavelength refracts its own way and reads `sceneColor` at its own point.
2. **Absorption**: `attenuationColor` as a spectrum,
   `spectralEval(spectralCoefficients(c), lambda)`, gives `sigma(lambda)` the same way as
   in RGB.
3. **Back to RGB**: the light read for each wavelength, uplifted (it can be brighter than
   1: see the comment in `mesh.frag`), times the absorption, weighted with
   `spectralCieAt()` and summed; `XYZ_TO_LINEAR_SRGB` turns the sum into the color.

### Caustics (Author)

The renderer side is in [rendering.md](rendering.md#caustics). Two pieces are yours:
the photon's path in `caustic_trace.frag` (`tracePhoton()`), and what a surface does with
the map in `mesh.frag`. Check each with `demos/glass_caustics.lune`: a clear glass sphere
(ior 1.5) lit from the side by a point light. Mitsuba (the hybrid reference) shows a dark
ring with a bright spot in the middle:

    tools\mitsuba\.venv\Scripts\python tools\compare_mitsuba.py demos\glass_caustics.lune

#### 1. The photon's path (`tracePhoton()` in `caustic_trace.frag`)

Each photon is one texel of the view from the light where the light meets the glass. What it
gets:

- `P`: the world point where the light enters the glass;
- `N`: the normal there, already turned toward the light;
- `ior`;
- `front2`: rgb `attenuationColor`, a `transmission`;
- `front3`: x `attenuationDistance`, y `dispersion`, z `roughness`.

What it returns:

- `hit`: the world point where its light lands;
- `weight`: how much of its light gets there, per channel, between 0 and 1 (1 = all of it);
- false if it gets nowhere.

The placeholder sends it straight onto the surface behind its own texel. That's why nothing
changes yet.

The helpers above it do the lookups:

- `viewUv(p)` gives `(atlas uv, axis depth)` of a point;
- `fetchAt(map, uv)` reads a map there (the nearest texel, kept inside the view);
- `inView(p)` tells whether a point is still in the view;
- `lightDirection(p)` gives the direction the light travels at p.

All the depths in the maps are axis depths, so `viewUv(q).z` compares with them directly. The
steps, in order:

1. **Incoming direction**: `vec3 I = lightDirection(P);`
2. **Entering, Fresnel**: Schlick with `f0 = ((ior - 1) / (ior + 1))^2` and the cosine on the
   air side, `cosI = -dot(I, N)`:
   `F_in = f0 + (1 - f0) * pow(1 - cosI, 5)`. What goes in is `1 - F_in`. The reflected
   part is lost here: it lights nothing behind the glass.
3. **Refract in**: `vec3 t1 = refract(I, N, 1.0 / ior);`
4. **Where it leaves: the march inside**. Same idea as your `ExitDistance()` in `mesh.frag`,
   with the light's maps instead of the camera's:
   - **First guess of the thickness**: the back's axis depth at P's texel minus P's own,
     `fetchAt(glassBack, viewUv(P).xy).w - viewUv(P).z`.
   - **Steps**: start at guess / 8 and grow ×1.15, about 16 of them. At each, `q = P + t1 * s`
     and `v = viewUv(q)`. The point has left the glass when `b = fetchAt(glassBack, v.xy)` has
     `b.w <= 0.0` (off the glass's silhouette) or `v.z > b.w` (beyond the far side). Keep
     `sFront` (last inside) and `sBack` (first outside), then bisect 5 times between them.
   - **The normal there**: `Nb` = `fetchAt(glassBack, viewUv(P + t1 * sFront).xy).xyz`, read
     at the last point inside (just outside the silhouette the map is empty). It points out
     of the glass.
   - **Length inside**: `L = sBack`.
5. **Refract out**: `vec3 t2 = refract(t1, -Nb, ior);`. Total internal reflection
   (`dot(t2, t2) < 1e-6`): return false, the photon is lost. That's a fine first version;
   later you can follow `reflect(t1, -Nb)` with one more march inside.
6. **Leaving, Fresnel**: the same Schlick with `cosT = dot(t2, Nb)` (air side again).
   `T_out = 1 - F_out`.
7. **Absorption**: `vec3 sigma = -log(max(front2.rgb, vec3(1e-4))) / front3.x;` and
   `exp(-sigma * L)`. Same Beer-Lambert as refraction.
8. **Where it lands: the march outside**. As your `SceneAlong()`, against `receiverMap`. From
   `P1 = P + t1 * L` along `t2`:
   - start at 0.05 and grow ×1.2, about 24 steps;
   - `v = viewUv(P1 + t2 * s)`;
   - stop if `!inView(...)` (it left the view: return false);
   - a step is behind the receiver when `r = fetchAt(receiverMap, v.xy)` has `r.w > 0.0` and
     `v.z > r.w`;
   - bisect 5 times, and `hit` is the point you end on.
9. **Weight**: `weight = front2.a * (1 - F_in) * (1 - F_out) * exp(-sigma * L);` (`front2.a`
   is the transmission). Return true.

To check it, run with `LUNE_DUMP_CAUSTICS=<folder>` and look at `map.pfm`:

- behind the sphere the map should go to 0 at the rim (the dark ring) and well above 1 in the
  middle (the focus);
- the total over the region (`map.sum()`) can't exceed the placeholder's (energy only gets
  lost), and with clear glass it stays a bit below it: the two Fresnel losses, larger toward the
  sphere's rim, where the light grazes it.

#### 2. Using the map in `mesh.frag`

In the light loop, for each light `i` the surface asks:

```glsl
CausticSample cs;
if (causticLookup(i, v_world, cs)) { ... }
```

Inside the `if`:

1. **Behind the glass?** `bool behind = cs.glassDepth > 0.0 && cs.axisDepth > cs.glassDepth + bias;`
   A bias of a few hundredths of a unit keeps the glass's own surface, and the receiver
   touching it, out.
2. **The light that arrives**, three cases (each with its share of p, `cs.clear`, `cs.behind`
   and `cs.front`, which add up to 1):
   - no glass in that texel (`cs.glassDepth == 0`): the straight light, plus whatever was
     bent onto it (light bent outward can land on lit floor): `1 + cs.light`;
   - behind the glass: none comes straight, only what came through: `cs.light`;
   - in front of the glass, or the glass itself (`cs.axisDepth` not beyond `glassDepth`): the
     straight light, `1`. The photons landed farther along that texel, not here, so
     `cs.light` doesn't belong to this point.

   `cs.light` is 0 wherever no photon landed, so outside the caustics the factor is 1 (or 0
   in the glass's shadow).

   Blend them by those shares:
   `vec3 causticFactor = cs.clear * (vec3(1.0) + cs.light) + cs.behind * cs.light + cs.front * vec3(1.0);`.
   `causticLookup` asks the question of the 4 nearest texels and weights the answers
   bilinearly (with `CAUSTIC_BIAS`, 0.02, as the bias), so the shadow's edge is smooth
   instead of stepped: one decision per texel (comparing `cs.axisDepth` with
   `cs.glassDepth` yourself) shows the texels, which a low light stretches into long strips
   on the floor.
3. **Into the light**: multiply it into the light's shadow, the one `diffuse` and
   `specular` use: `shadow *= causticFactor;`. The opaque shadow still comes from the
   atlases.

   The translucent shadow (`shadowTranslucency`) also has the glass in it, as
   `baseColor * (1 - absorption)`. For clear glass (base color white, absorption 0) that's 1,
   so nothing counts twice; for a tinted glass you can skip it when `causticLookup` says the
   point is behind the glass.

Limits of the approximation, good to know when comparing:

- the light from a caustic arrives from a slightly different direction than the light's, but
  the shading uses `L`;
- linear filtering mixes the glass depth with 0 at the glass's silhouette, so its edges may
  show a thin line.

### Ray tracing the glass (Author)

The renderer side is in [rendering.md](rendering.md#ray-tracing). The glass is also there as
triangles: a BVH per object (in its own space) and a list of objects (`rayInstances`), with the
lookups ready, in `raytrace.glsl`, which every compute shader that traces rays includes
(`caustic_trace.comp`, `glass_shadow.comp`). Three functions are yours, in that file. Then
`tracePhoton()` uses them instead of the marches.

**The ray.** `Ray { origin, dir }`. In the world keep `dir` unit, so `t` is a distance in world
units. `toObject(i, r)` takes a ray into object `i`'s space. It doesn't normalize the
direction, on purpose: a hit at `t` there is the same point as `t` along the world ray, so
the distances of different objects compare directly.

#### 1. `intersectBox()`: the slab test
A box is three pairs of parallel planes (slabs). For each axis, the ray crosses that slab
between
`t0 = (lo - o) * invDir` and `t1 = (hi - o) * invDir`, per component, swapped if
`t0 > t1`. It is inside the box where it is inside all three slabs at once:

- `tNear = max` of the three entries (and of 0);
- `tFar = min` of the three exits (and of `tMax`);
- it hits if `tNear <= tFar`.

`invDir = 1.0 / dir`, computed once per ray: a zero component gives an infinity, which these
formulas handle as they should (in GLSL, `1.0 / 0.0` is +inf). Vectorized it's four lines with
`min`, `max` and `vec3`.

#### 2. `intersectTriangle()`: Moller-Trumbore
It solves `o + t·dir = p0 + u·(p1 - p0) + v·(p2 - p0)` for t, u, v with Cramer's rule:

1. `e1 = p1 - p0`, `e2 = p2 - p0`, `pv = cross(dir, e2)`, `det = dot(e1, pv)`. If
   `abs(det)` is about 0, the ray is parallel to the triangle: no hit.
2. `inv = 1 / det`, `tv = o - p0`, `u = dot(tv, pv) * inv`: outside [0, 1], no hit.
3. `qv = cross(tv, e1)`, `v = dot(dir, qv) * inv`: if `v < 0` or `u + v > 1`, no hit.
4. `t = dot(e2, qv) * inv`: a hit if `tMin < t < tMax`. `uv = vec2(u, v)`.

Don't cull back faces (`det < 0`): inside the glass the ray hits the surfaces from behind,
and those are exactly the exits.

#### 3. `traceGlass()`: the traversal
The nearest hit among all objects:

1. `best = tMax`. For each `i < rayInstanceCount.x`: test the object's world box
   (`rayInstances[i].lo/hi`) with the world ray; if it misses, or enters beyond `best`,
   skip it.
2. Otherwise take the ray into its space (`toObject`), `invDir` of that direction, and walk
   its tree with a stack (`int stack[BVH_STACK]`), starting from the root
   `int(rayInstances[i].info.x)`:
   - pop a node; if its box (`intersectBox` with tMax = `best`) misses, continue;
   - leaf (`nodeCount(n) > 0`): test its triangles (`triangleAt(nodeFirst(n) + k, ...)`); for
     the nearest so far keep `best = t`, the object, and the normal
     `(1 - u - v)·n0 + u·n1 + v·n2`;
   - interior: push both children (`nodeFirst(n)` and `nodeFirst(n) + 1`). Faster: test both
     boxes and push the farther one first, so the nearer one is popped first. Its hits shrink
     `best`, and the far one's box is then often skipped.
3. Fill `hit`:
   - `t = best`, `position = r.origin + r.dir * best`;
   - `normal = normalToWorld(i, normal)`;
   - `entering = dot(r.dir, normal) < 0` (the vertex normals point out of the mesh);
   - `instance = i`.

   Return whether something was hit.

`tMin` (e.g. 1e-4) keeps a ray that starts on a surface from hitting that same surface at t
= 0.

#### 4. `tracePhoton()` with rays
The structure stays the same: entry, inside, exit, toward the receiver. The marches in the
glass become rays:

1. **Entry:** P and N as now (from the light's view, already exact); `I`, Fresnel and `t1` as
   you do.
2. **Inside:** `traceGlass(Ray(P, t1), 1e-4, 1e30, h)`. The hit is the exit: `h.entering` is
   false, `h.normal` points out, `L = h.t` is the exact length for Beer-Lambert (attenuation
   of the object `h.instance`: `rayInstances[h.instance].material0/1`, or `front2`/`front3`
   as now).
3. **Exit:** `refract(t1, -h.normal, ior)`. With total internal reflection the photon no longer
   has to be lost: `t1 = reflect(t1, -h.normal)` and trace again from `h.position`. A loop of a
   few events (say 4 to 8) covers multiple internal bounces.
4. **Out of the glass:** before marching toward the receiver, `traceGlass` from the exit along
   `t2`. If it hits more glass before the receiver (another object, or the same one where it's
   concave, like the monkey's ear), the light enters again: refract in and go back to step 2.
   That's glass behind glass, which the maps couldn't see.
5. **The receiver:** the march against `receiverMap` as now (the opaque surfaces aren't in the
   BVH yet).

To check it, use the dump (`LUNE_DUMP_CAUSTICS`) and `compare_mitsuba.py` on
`demos/glass_caustics.lune`:

- the share of photons that land should rise, since none are lost to total internal
  reflection;
- the grain from the map lookups should go;
- the error in the shadow should drop below the screen-space version's: relMSE 0.0081 with
  the Mitsuba noise averaged out over 8 x 8 blocks.

### Glass shadows, traced (Author)

The renderer side is in [rendering.md](rendering.md#glass-shadows-traced). Two short pieces.

#### 1. The ray (`glassBlocks()` in `glass_shadow.comp`)
`p` is the world position of an opaque surface (one pixel of the screen), `k` the caustic view.
`shadowLight[k]`:

- point light: `xyz` = its position, `w` = 1;
- directional light: `xyz` = the direction its light travels, `w` = 0.

Glass is in the way if a ray from `p` toward the light hits it before reaching the light:

- the direction toward the light: for a point light `shadowLight[k].xyz - p` (and the distance
  to it, its length), for a directional one `-shadowLight[k].xyz` (any distance);
- `traceGlass(Ray(p, normalize(direction)), tMin, distance, h)` and return what it returns;
- `tMin` small but not 0 (1e-3): a surface touching the glass (the floor under the sphere)
  would otherwise hit it at t = 0.

The floor isn't in the BVH (only the glass is), so the ray can't hit the surface it starts from.

#### 2. In `mesh.frag`
In the caustics block of the light loop, ask before using the map's own classification:

```glsl
float blocked;
if (glassShadowLookup(i, blocked)) {
    // exact: behind the glass, only what came through; elsewhere the straight light, plus the
    // caustic light where the map's texel has no glass in it (cs.clear)
    causticFactor = blocked * cs.light + (1.0 - blocked) * (vec3(1.0) + cs.clear * cs.light);
} else {
    // as now: cs.clear / cs.behind / cs.front
}
```

`cs.light` (the light that came through the glass) still comes from the map, so it's as soft as
the map. The edge between light and shadow comes from the rays, at the pixel. Where the lookup
doesn't answer (the glass's own surface, other blend surfaces) the map's classification stays.

To check it, render `spectral.lune`: the monkey's shadow should have no steps, however low the
light. Then run `compare_mitsuba.py` on `demos/glass_caustics.lune`: the error along the shadow's
edge (the line in the difference image) should go.

### Glass shadows, soft and spectral (Author)

The renderer side is in [rendering.md](rendering.md#glass-shadows-traced): the "Traced shadows"
toggle, `lightRay()`, the twice-as-wide `glassShadowMap`. Three pieces.

#### 1. `glassTransmittance(p, k, pixel)` in `glass_shadow.comp`
It replaces the stand-in (which calls `glassBlocks()`). It returns `vec4(through, coverage)`:

- `n = int(shadowLightSize[k].y)` rays, `rotation = 6.2831853 * pixelNoise(pixel)`;
- ray `s`: `lightRay(p, k, s, n, rotation, dir, tMax)`;
- follow it through the glass, hit after hit, up to a few surfaces (8): from `o = p`, with
  `remaining = tMax`, `traceGlass(Ray(o, dir), 1e-3, remaining, h)`; no hit: done with this ray;
  a hit: the ray crosses glass (count it once), then `o = h.position`, `remaining -= h.t`;
- at each surface, Fresnel: `f0 = ((ior - 1) / (ior + 1))^2` with
  `ior = rayInstances[h.instance].material0.a`, `cos = abs(dot(dir, h.normal))`,
  `F = f0 + (1 - f0) * (1 - cos)^5`; the ray keeps `(1 - F)` (straight on: the shadow ray doesn't
  bend, which is the approximation);
- inside: the segment that ends at an exiting hit (`!h.entering`) has length `h.t` and belongs
  to the medium the ray leaves, `h.instance` (so a liquid inside a glass gets its own color);
  its optical depth per wavelength is `sigma(lambda) * h.t`, with
  `c = spectralCoefficients(rayInstances[i].material0.rgb)` (attenuationColor),
  `d = rayInstances[i].material1.y` (attenuationDistance) and
  `sigma(lambda) = -log(max(spectralEval(c, lambda), 1e-4)) / d`;
- wavelengths: 4 per ray, stratified and shifted per ray,
  `lambda_j = 360 + 470 * (j + fract(pixelNoise(pixel) + 0.618 * s)) / 4`; keep `tau[j]`, the
  summed optical depth, then `T_j = fresnelProduct * exp(-tau[j])`;
- to RGB, over every ray that crossed glass and its wavelengths:
  `vec4 cie = spectralCieAt(lambda_j); xyz += cie.xyz * cie.w * T_j; white += cie.xyz * cie.w;`
  then `through = (XYZ_TO_LINEAR_SRGB * xyz) / (XYZ_TO_LINEAR_SRGB * white)` per channel (1 where
  nothing absorbs);
- `coverage = crossed / n`; no ray crossed: `through = vec3(1.0)`.

A ray from the floor under the sphere starts touching the glass: `tMin` 1e-3 keeps it from hitting
it at t = 0, as in `glassBlocks()`.

#### 2. The photons (`tracePhoton()` in `caustic_trace.comp`)
Where a photon takes the glass's absorption (`absorbed = exp(-sigma * L)`), take it only when
`viewOptions.x > 0.5` (traced shadows off). On, the rays bring the color, and the photons would
count it twice.

#### 3. In `mesh.frag`
In the light loop's caustics block, the traced branch with the new lookup:

```glsl
float coverage;
vec3 through;
if (glassShadowLookup(i, coverage, through)) {
    // behind the glass (coverage): where the light goes from the photons, its color from the rays
    causticFactor = coverage * cs.light * through + (1.0 - coverage) * (vec3(1.0) + cs.clear * cs.light);
} else {
    // traced shadows off (or the glass itself): as now, cs.clear / cs.behind / cs.front
}
```

To check it, flip "Rays" in the viewport on `spectral.lune` and `demos/glass_caustics.lune`: on,
the shadow's edge widens with the light's `size` and a colored glass (attenuationColor) tints
its shadow, deeper where the glass is thicker; off, the old shadow. Then
`compare_mitsuba.py` on `demos/glass_caustics.lune` with each.

### Liquids (Author)

The renderer side is in [rendering.md](rendering.md#liquids). Three pieces: the smoothing
filter, which turns the spheres into one surface; moving mesh.frag's refraction where the
liquid can use it too; and the liquid's `shadeLiquid()`, which then calls it.

#### 1. `smoothDepth(pixel)` in `liquid_smooth.frag`
A bilateral filter along `smoothDir` (one pixel, horizontal or vertical: the passes alternate,
so two of them make a 2D filter). Per pixel:

- `d0 = texelFetch(depthIn, pixel, 0).r`; 0 means no liquid: return 0 (the silhouette must not
  grow into the background);
- the filter's radius in pixels: `smoothing` drop radii at this depth. One world unit at view
  depth `d0` spans `screen.y / (2 * d0 * projInfo.y)` pixels, so
  `R = liquid.y * radius * screen.y / (2.0 * d0 * projInfo.y)`, clamped to about 24 pixels
  (`radius` = `liquid.x`, or a typical particle size when it's 0);
- for `k` from `-R` to `R`: `dk = texelFetch(depthIn, pixel + ivec2(smoothDir.xy) * k, 0).r`,
  skipped if 0; weight `exp(-k^2 / (2 sigma^2))` (spatial, `sigma = R / 2`) times
  `exp(-(dk - d0)^2 / (2 sigmaR^2))` (range: neighbors much nearer or farther are another part
  of the liquid; `sigmaR` about two drop radii);
- return `sum(w * dk) / sum(w)`.

The range weight keeps separate streams from merging into each other. A known refinement is
the *narrow-range filter* (Truong and Yuksel 2018): instead of only weighting far neighbors
down, clamp `dk` to `d0 +- threshold` first, which keeps the surface from shrinking at its
edges.

#### 2. One refraction for glass and water: `refraction.glsl`
The liquid's variant contains what mesh.frag declares **above** its material marker (and the
material's code). `Cauchy()`, `ExitDistance()`, `SceneAlong()`, `RefractedLight()` and the
spectral absorption in `main()` are below it, so the liquid can't call them. Move what doesn't
depend on the mesh into a new `src/engine/render/shaders/refraction.glsl` and include it in
mesh.frag above the marker (right after `#include "spectral.glsl"` is a good place; add the file
to the `shadersrc` list in CMakeLists.txt, next to `spectral.glsl`, so the runtime compile finds
it):

- **move:** `Cauchy()`; `SceneAlong()` (the scene along a refracted ray: it needs only the
  point, the direction, the roughness and the distance travelled); the spectral absorption,
  today inline in `main()` (`cAtt`, `sigma`, the loop over wavelengths with `spectralCieAt()` and
  `white`), as a function of its own, e.g.
  `vec3 spectralTransmission(vec3 behind, vec3 attenuationColor, float attenuationDistance, float pathLength, ...)`
  (whatever its loop needs as parameters), which `main()` then calls;
- **leave in mesh.frag:** `ExitDistance()` (it marches the glass's back faces: a mesh thing; the
  liquid has its thickness instead) and the parts of `RefractedLight()` that use it; the
  refraction's setup in `main()` (it reads `surf.transmission`, the blend, the back faces).

Functions moved above the marker also land in the shadow and caustic variants; that's fine,
unused functions cost nothing. The glass must render exactly as before: compare
`spectral.lune` before and after the move (I can do the comparison).

#### 3. `shadeLiquid(surf, P, N, V, thickness, pixel)` in `liquid_material.glsl`
`surf` is the material at the liquid's surface (ior, attenuation, dispersion, roughness...),
`P` its world position, `N` its normal (the material's), `V` toward the eye, `thickness` the
liquid the view ray crosses. The stand-in has no refraction and absorbs in RGB. With
`refraction.glsl`:

- **refraction:** `T = refract(-V, N, 1.0 / surf.ior)`, and the scene along it with
  `SceneAlong(P, T, surf.roughness, thickness)`, starting where the ray leaves the liquid
  (roughly `P + T * thickness`: the thickness replaces mesh.frag's exit distance);
- **absorption per wavelength:** `spectralTransmission(...)` over `thickness` with the
  material's `attenuationColor` and `attenuationDistance`, exactly as the glass;
- **dispersion:** with `surf.dispersion > 0`, the same per-wavelength ior as the glass
  (`Cauchy()`), each wavelength refracted on its own;
- **Fresnel and reflection:** as the stand-in (Schlick with `surf.ior`, the environment at
  `surf.roughness`), or mesh.frag's own if you move it too; optionally a GGX highlight from
  `lights[]`.

To check it, render `demos/liquid_vortex.lune` (or play it): after the smoothing the drops are
one surface with soft bumps; after the refraction the cubes behind the vortex bend and swirl
with it, deeper blue where it's thicker. Give its Water material another attenuation color or
some dispersion: the liquid follows, like the glass would.

### The traced render (Author)

The renderer side is in [rendering.md](rendering.md#traced-render). One function:
`radiance(ray, rng)` in `path_trace.comp`, the light arriving along a camera ray. The stand-in
returns the nearest hit's base color; the real one follows the path through the scene, bounce
after bounce. The pieces you already have: `traceGlass()` (the nearest hit against every
instance), Fresnel, refraction, Beer-Lambert, the light sampling of the glass shadows
(`lightRay()` is in `glass_shadow.comp`: copy what you need).

#### 1. The loop
An iterative path tracer keeps two things along the path: `L`, the light found so far, and
`throughput`, how much of the light found from here on reaches the camera (it starts at 1 and
is multiplied at each bounce by what the surface lets through, divided by the probability of the
direction chosen).

```glsl
vec3 radiance(Ray ray, inout uint rng)
{
    vec3 L = vec3(0.0), throughput = vec3(1.0);
    for (int bounce = 0; bounce < frame.w; ++bounce)
    {
        Hit h;
        if (!traceGlass(ray, 1e-4, 1e30, h)) { L += throughput * environment(ray.dir); break; }
        RayInstance inst = rayInstances[h.instance];
        // the material: inst.material2.rgb base color, .a metallic; material1.w roughness,
        // .x transmission, .y attenuation distance, .z dispersion; material0.rgb attenuation
        // color, .a ior; material3.rgb emission
        L += throughput * inst.material3.rgb;
        // ... the surface: 2 (transmissive) or 3 (opaque), which sets throughput and the next ray
        // ... Russian roulette: 4
    }
    return L;
}
```

The next ray starts at `h.position` and the 1e-4 `tMin` keeps it from hitting the surface it
leaves; `h.normal` points out of the mesh, `h.entering` says which side the ray came from.

#### 2. Transmissive surfaces (glass, liquids: transmission > 0)
- **Which way:** with `eta = h.entering ? 1.0 / ior : ior` and the normal facing the ray
  (`n = h.entering ? h.normal : -h.normal`), the Fresnel reflectance `F` (Schlick, or the exact
  dielectric one). Pick one: reflect with probability `F`, refract otherwise
  (`refract(ray.dir, n, eta)`; total internal reflection when it returns zero: reflect).
  Choosing with the same probability as the weight keeps `throughput` unchanged.
- **Absorption:** a ray that leaves the medium (`!h.entering`) travelled `h.t` inside it:
  `throughput *= exp(-sigma * h.t)`, `sigma = -log(attenuationColor) / attenuationDistance`, as
  in the glass shadows.
- **Roughness:** for frosted glass, bend `n` around the microfacet normal (GGX sample) before
  choosing; leave it for later and use the smooth surface first.
- **Dispersion:** see "Spectral glass (Author)" below: one wavelength per path, from the first
  dispersive surface on. Without dispersion RGB paths are fine.

#### 3. Opaque surfaces
- **Direct light (next event estimation):** for each of `lightCount.x` lights, a point on it
  (a point light is a sphere of radius `direction.w`: a random point of the disk facing the
  surface, as `lightRay()`; a directional light, a direction inside its cone), a shadow ray
  `traceGlass(Ray(P, dir), 1e-4, distance, hit)`; unblocked: `L += throughput * f * radiance *
  max(dot(N, dir), 0)` with `radiance = color.rgb * color.w` (and `/ distance^2` for a point
  light), `f` the surface's BRDF for that direction: `baseColor / PI * (1 - metallic)` for the
  diffuse part, plus the GGX specular (the same as mesh.frag's) for the rest.
- **The bounce:** a new direction from the BRDF. Diffuse: a cosine-weighted direction around `N`
  (with `u1 = random(rng)`, `u2 = random(rng)`: `r = sqrt(u1)`, `phi = 2 PI u2`, the point
  `(r cos phi, r sin phi, sqrt(1 - u1))` in a basis around `N`); its pdf is `cos / PI`, so
  `throughput *= baseColor` (the cosine and PI cancel). Metallic and glossy: a GGX sample, chosen
  with a probability (e.g. by metallic and the Fresnel at normal incidence), the weight divided
  by it.
- The environment is found by the bounces that escape (step 1): with direct light from the lights
  only, the sky's light comes in through the BRDF samples, which is noisier but unbiased.

#### 4. Russian roulette
After 3 bounces, continue with probability `p = clamp(max(throughput.r, max(throughput.g,
throughput.b)), 0.05, 1.0)`: stop if `random(rng) > p`, else `throughput /= p`. Dark paths end
early, bright ones go on, and the average stays the same.

#### 5. Against fireflies (clamp, glossy filter)
The renderer passes two values in `TraceBuf` after `frame`: `vec4 options;`, x the clamp and y
the glossy filter, both 0 when off (Render Settings, `--exact`).
- **Glossy filter:** remember whether the path has bounced off a diffuse surface (a `bool`, set
  in the diffuse branch). After that, an opaque surface's roughness is at least `options.y`:
  `if (diffused) roughness = max(roughness, options.y);` right where the roughness is read, so
  NEE, the BRDF sample and `brdfPdf` all see the same value.
- **Clamp:** every addition to `L` after the first bounce (`bounce > 0`): the light the path
  brings, `c = throughput * ...`, is scaled down when its brightest channel exceeds
  `options.x`: `float m = max(c.r, max(c.g, c.b)); if (options.x > 0.0 && m > options.x) c *=
  options.x / m;` then `L += c`. The direct view (bounce 0) stays exact.

#### To check it
- `Lune --render demos/materials.lune out.png --samples 64`: lit spheres with soft shadows and
  reflections, noise falling as samples grow (try 16, 64, 256).
- A white furnace: a white diffuse sphere under a uniform white environment (no lights) must
  disappear into it (same brightness): the energy is right.
- `demos/glass_caustics.lune`: the glass refracts the scene, and its shadow fills with the
  caustic light (noisy: path tracing finds caustics only by chance, which is why the photon map
  exists).
- Then `compare_mitsuba.py` against the `.pfm` (phase 4).

### Photon caustics (Author)

The renderer side is in [rendering.md](rendering.md#photon-caustics). Two functions: the photon's
path in `photon_trace.comp` (`tracePhoton()`), and the gather in `path_trace.comp`'s
`radiance()`. Until they're written the photon map is empty and nothing changes.

#### 1. Shooting a photon (`tracePhoton(index, rng)`)
A photon carries **flux** (power): the light's power divided among the photons. The rule is the
same as for the paths: `power = what the light emits in the chosen direction / (pdf of choosing it
* photons shot)`.

- **Which light:** with several, pick one (`int i = min(int(random(rng) * lightCount.x),
  lightCount.x - 1)`) and multiply the power by `lightCount.x` (the pdf of the choice is `1 /
  lightCount.x`).
- **Aim at the glass:** only photons that go through glass matter (the rest is the direct light
  the paths already do well). `photonTarget` is a sphere (center `xyz`, radius `w`) around every
  transmissive instance.
  - **Point light** (`I = color.rgb * color.w`, intensity: power per steradian): the cone from the
    light around the sphere, `cosMax = sqrt(1 - R^2 / d^2)` with `d` the distance to the center;
    a direction uniform in it (as in the MIS's light sampling: `cosT = 1 - u1 (1 - cosMax)`, `phi
    = 2 PI u2`, in a basis around the axis). Its pdf is `1 / Omega` with `Omega = 2 PI (1 -
    cosMax)`, so `power = I * Omega / photonGrid.z`. The photon starts at the light's position (or
    at a point of its sphere, for soft caustics: later).
  - **Directional light** (`I` = irradiance on a surface facing it): a disk of radius `R` facing
    the light, centered on the sphere's center, moved back along `-direction` (by `2 R` or more,
    to start outside everything); a point uniform on the disk (`r = R sqrt(u1)`, `phi = 2 PI u2`).
    The power through the disk is `I * PI R^2`, so `power = I * PI R^2 / photonGrid.z`. The
    direction is the light's (or a direction in its cone, for soft caustics).
- **Through the glass:** the same loop as `radiance()`'s transmissive branch: `traceGlass()`, at a
  transmissive surface Fresnel decides reflect or refract (with the same probability: the power
  stays), Beer-Lambert on leaving (`power *= exp(-sigma * h.t)`), and remember that the photon has
  been through glass (`bool specular`).
- **Where it stops:** at the first opaque surface. If it went through glass on the way,
  `storePhoton(h.position, power, ray.dir)`; either way the photon ends there (one diffuse hit:
  caustics are light *focused* by glass onto a surface; light bounced further is the paths'
  indirect light). A photon that escapes, or that reaches the opaque surface without glass, is
  simply dropped. Russian roulette after a few bounces inside the glass, as in the paths.

#### 2. The gather (in `radiance()`, at an opaque surface)
The photons within radius `r = photonRadius()` of `P` are the flux arriving on a disk of area `PI
r^2` around it: the irradiance is `sum(power) / (PI r^2)`, and the light reflected toward the
camera is that times the diffuse BRDF:

```
L_caustic = throughput * (1 - metallic) * baseColor / PI * sum(power) / (PI r^2)
```

- **Finding them:** the grid's cells are `r` wide, so every photon within `r` is in one of the 27
  cells around `photonCell(P)`. For each: `for (uint i = photonFirst(cell); i != PHOTON_NONE; i =
  photonAfter(i))`, `Photon ph = photonAt(i)`, and count it if `|ph.position.xyz - P| < r` and it
  arrived on this side of the surface (`dot(ph.direction.xyz, N) < 0`).
- **Where:** only where the paths would miss it: the first diffuse surface the camera sees, or the
  first one after glass (the caustic seen through a glass or in a mirror). Deeper in the path (after
  a diffuse bounce) the caustic's light is part of the indirect light and is small: skip it there
  (`!diffused`), which also keeps the gather cheap.
- **Not twice:** the paths find caustics too (a diffuse bounce that reaches a light through glass:
  the BRDF strategy of the MIS, with `prevPdf < 0` after the glass). With the photon map on, that
  light belongs to the photons: when a ray that went diffuse -> glass ... -> light hits the light
  (in the block at the top of the loop: `diffused` and the last bounce was glass), add nothing if
  `photonsOn()`. The clamp shouldn't touch the gather either (it's not a firefly: it's an average
  over many photons).

#### To check it
- `demos/glass_caustics.lune`, 64 samples, `--no-denoise`: a bright, focused spot inside the
  sphere's shadow, blurry at first (the first radius) and sharpening as the samples grow.
- Against the paths alone: `--exact --no-photons` (clamp off, no photon map; in the editor,
  Caustic photons 0 and Traced clamp Off), many samples: the same caustic, much noisier. The
  average brightness of the caustic spot should match.
- Photon radius: larger is smoother but blurrier at the start; with enough samples both converge
  to the same image.

### Spectral glass (Author)

Dispersion in the traced render: the light a dispersive glass splits (`dispersion` > 0), in the
glass itself and in its caustics. A path or a photon that meets such a glass picks one
wavelength and carries only it from then on; everything else stays RGB.

- **The wavelength:** at the first refraction through a dispersive surface, `lambda =
  spectralSampleWavelength(random(rng))` (uniform over 360..830 nm), and once: the throughput (or
  the photon's power) times `spectralWavelengthWeight(lambda)`, the RGB of that wavelength
  divided by its pdf, which averages to white (`spectral.glsl` has the derivation). Later
  dispersive surfaces keep the same `lambda`.
- **The ior:** `Cauchy(ior, dispersion, lambda)` (`dispersion.glsl`, included by
  `refraction.glsl` and to be included by `path_trace.comp` and `photon_trace.comp`) instead of
  `material0.a`, for the refraction and the Fresnel term.
- **Absorption:** once a wavelength is chosen, the attenuation color's transmittance at it:
  `spectralEval(spectralCoefficients(attenuationColor), lambda)`, a number, in place of the RGB
  `sigma` (all channels the same).
- **Photons:** the same in `tracePhoton()`; the gather doesn't change (the photons' power is
  already the wavelength's RGB).

To check it: `demos/glass_dispersion.lune` (the caustics scene, dispersion 2: about five times a
dense flint) shows a caustic with colored fringes and color at the sphere's edges; with
dispersion 0 the image is the same as before.

### Traced liquids (Author)

The traced render meshes the liquids itself (rendering.md, "Traced liquids"); what decides the
surface's shape is the field, in `liquidsurface.cpp`: the 3D counterpart of
`liquid_smooth.frag`.

- `LiquidSurface::reach(radius, smoothing)`: how far from its center a drop changes the field.
  The mesher hands `field()` exactly the drops within their reach of the point, and treats a
  point no drop reaches as outside, so the reach must cover everywhere the field is not yet
  clearly negative.
- `LiquidSurface::field(x, near, count, smoothing)`: > 0 inside, < 0 outside, 0 on the surface;
  `count` may be 0 (then < 0). Only its sign and its zero crossings matter (the mesher
  interpolates between grid points), and its gradient gives the normals: smooth fields, smooth
  surfaces.
- Stand-in: a union of spheres (the distance inside the nearest drop). The usual liquid
  surface is a sum of smooth kernels (metaballs; Zhu and Bridson 2005 for a version that keeps
  a lone drop's radius): the drops melt into each other where they're close, and `smoothing`
  (the To Liquid node's, in drop radii) sets how far.

To check it: `demos/liquid_traced.lune` with the stats overlay on (the liquid mesh's line), and
against the rasterized liquid (Rendered shading) at the same frame: the same shapes, now with
refraction and caustics from the path tracer.

### Environment importance sampling (Author)

The tables are ready ([rendering.md](rendering.md#traced-render), "The sky's importance sampling
tables"): `envTable(x, y)` reads binding 22, rows 0..`ENV_H`-1 each row's inclusive CDF over its
`ENV_W` columns, row `ENV_H` the CDF over the rows. Today the sky reaches a surface only when a
BRDF sample happens to leave the scene towards it; with these tables the sky becomes a light like
the others: next event estimation towards it, and MIS against the BRDF's (or the phase's) pdf.

1. **`envSearch(y, count, u)`:** a binary search for the first index of row `y` whose value is
   above `u` (the CDFs are inclusive: the texel whose interval [cdf(i-1), cdf(i)) holds `u`).
2. **`sampleEnvironment(u1, u2, out pdf)`:** the row from the CDF over the rows (`u1`), the
   column from that row's CDF (`u2`); a point inside the texel from where `u` falls in its
   interval, `(u - cdf(i-1)) / p(i)`; the texel's (u, v) to a direction (polar angle v * pi from
   +Y, longitude (u - 0.5) * 2 pi, as `equirect_to_cube.frag`), then to the world with
   `transpose(mat3(envRotation))`. The pdf per solid angle: p(row) * ENV_H * p(column) * ENV_W
   (the density over the unit square) divided by 2 pi^2 sin(polar angle) (the square's area
   element on the sphere: d(omega) = 2 pi^2 sin(theta) du dv).
3. **`environmentPdf(dir)`:** the same pdf for a given world direction, for the MIS weight of a
   BRDF sample that leaves the scene.
4. **NEE at an opaque surface**, after the lights: one sample, a shadow ray to infinity,
   `f * environment(dir) * NdotL * Tr / pdf` weighed by the power heuristic against `brdfPdf()`.
5. **NEE in a volume**, after the lights: the same with the phase function.
6. **The escape:** the sky a path finds after a BRDF or phase sample is weighed by
   `prevPdf^2 / (prevPdf^2 + environmentPdf(dir)^2)`; camera rays and glass (`prevPdf < 0`)
   keep it all.

Check: the comparison with Mitsuba on a scene lit by an HDR with a sun (the same mean, ratio
1.000; much less noise at the same samples).

### Smoke in the traced render (Author)

The renderer side is in rendering.md, "Traced smoke": `path_trace.comp` sees the Fluid Volumes
through `trace_volumes.glsl`. Two stubs in its "Volumes (Author)" section, then two places in
`radiance()` to use them.

The medium: at a point with smoke `s`, the extinction is `sigmaT = volumeSigmaT(i, s)` (per
channel: `s * density * extinction`), of which the fraction `volumes[i].color.rgb` scatters
(the albedo) and the rest is absorbed; temperature `y` emits `volumes[i].emissionColor.rgb *
volumes[i].look.y * y` per unit length, as in `fluid_volume.frag`.

#### 1. `volumeScatter(ray, tMax, rng, t, volume, weight, emitted)`: delta tracking
For each volume `i` the ray crosses before `t` (`volumeRange(i, ray, 1e-4, t, t0, t1)`), with
a majorant `maj = volumeMaxSmoke(i) * look.x * max(extinction)` (no point of the volume has more):

```glsl
float tt = t0;
for (;;) {
    tt -= log(1.0 - random(rng)) / maj;            // the next tentative collision
    if (tt >= t1) break;                            // through this volume
    vec2 f = volumeFields(i, ray.origin + ray.dir * tt);
    vec3 sigma = volumeSigmaT(i, f.x);
    // emission: f.y * look.y * emissionColor / maj is what this collision collects
    if (random(rng) < avg(sigma) / maj) {           // a real collision: scatter here
        t = tt; volume = i; weight = albedo-ish term; return true (after the other volumes)
    }                                               // else a null collision: keep going
}
```

With several volumes, keep the nearest real collision (pass the current `t` as the next one's
`tMax`). With a grey extinction (`extinction` white) the weight at a scattering event is just
the albedo `color.rgb`; for a colored one either track one channel and weight the others
(spectral tracking), or use the average as the probability and `sigma / avg(sigma)` in the
weight. A cap on the iterations (a few hundred) keeps a dense volume from stalling the GPU.

#### 1b. The majorant grid: a DDA through the cells
One majorant for the whole box makes every ray pay for the densest voxel. `volumeBrickMax(i, c)`
is the majorant of cell `c` alone (cells of `VOLUME_BRICK`^3 = 8^3 voxels): walk the cells the
ray crosses (Amanatides-Woo) and track each with its own, from its entry to its exit.
Exponential free flights are memoryless, so restarting at each cell boundary is exact.

```glsl
vec3 o, d; volumeGridRay(i, ray, o, d);    // grid coordinates, the same t as the world ray
float B = float(VOLUME_BRICK);
vec3 p  = o + d * t0;
ivec3 c = clamp(ivec3(floor(p / B)), ivec3(0), volumeBrickCount(i) - 1);
ivec3 st = ivec3(sign(d));
bvec3 still = equal(d, vec3(0.0));        // a ray along a plane never crosses that axis
vec3 tN = mix(vec3(t0) + ((vec3(c) + step(vec3(0.0), d)) * B - p) / d, vec3(1e30), still);
vec3 tD = mix(B / abs(d), vec3(1e30), still);
float tt = t0;
for (int n = 0; n < 128; ++n) {
    float tc  = min(min(min(tN.x, tN.y), tN.z), t1);          // where this cell ends
    float maj = volumeBrickMax(i, c) * look.x * max(extinction);
    if (maj > 0.0) {
        for (;;) {                                           // as before, inside the cell
            tt -= log(1.0 - random(rng)) / maj;
            if (tt >= tc) break;
            // ... collision with this maj ...
        }
    }
    tt = tc;                                                 // empty cell: skipped at once
    if (tc >= t1) break;
    vec3 mk = vec3(lessThanEqual(tN, min(tN.yzx, tN.zxy))); // the axis crossed first
    c += ivec3(mk) * st; tN += mk * tD;
    if (any(lessThan(c, ivec3(0))) || any(greaterThanEqual(c, volumeBrickCount(i)))) break;
}
```

The same walk for both functions (a helper returning the next cell keeps it in one place).
Write it with vector operations, as here: fxc (Direct3D) refuses loops that index vectors with a
variable (`tN[k]`) when it has to unroll them, and `flat` is a GLSL keyword.

#### 2. `volumeTransmittance(ray, tMax, rng)`: ratio tracking
The same collisions, but never stopping: `T *= 1.0 - sigma / maj` at each one (per channel),
until past `t1`; the product over the volumes. Unbiased, and smooth where delta tracking would
give 0 or 1. Russian roulette when `T` gets small saves time.

#### 3. In `radiance()`
- **Right after `traceGlass()`** (with `tHit = hit ? h.t : 1e30`): `volumeScatter(ray, tHit,
  ...)`. Add `throughput * emitted` to `L` first. When it scatters, the surface hit doesn't
  matter this bounce: at `P = ray.origin + ray.dir * t`, `throughput *= weight`, then
  - next event estimation: for each light, a direction toward it (as for surfaces), blocked by
    meshes (`traceGlass`) or not, `L += throughput * phase(cosTheta) * Le * volumeTransmittance(
    Ray(P, dir), dist, rng)` (with the light's pdf, and MIS against the phase sampling if you
    like, as for the BRDF);
  - the next direction from the phase function: isotropic (`1 / 4PI`, a uniform direction on the
    sphere) to start; Henyey-Greenstein with an anisotropy `g` (forward scattering, `g` around
    0.6, is what makes smoke glow against the sun) later. Sampling exactly the phase function
    leaves `throughput` unchanged;
  - `prevPdf` = the phase pdf (for the lights' MIS when the next ray hits one), and `continue`
    to the next bounce.
- **Every shadow ray** of the surfaces' next event estimation crosses the smoke too:
  multiply the light by `volumeTransmittance(Ray(P, lDir), dist, rng)` (the smoke's shadows on
  the ground; without it the ground under the smoke stays lit).

`firstSurface()` (the denoiser's guides) can stay as it is: smoke is what the denoiser smooths.

#### 4. Detail noise
The raster's `detailFactor()`, read with the traced lookups, multiplying the smoke wherever
the tracking reads it (delta and ratio tracking alike, so the shadows match the smoke):

```glsl
float volumeDetail(int i, vec3 world)
{
    if (!volumeHasDetail(i)) return 1.0;
    vec3 a, b; volumeRest(i, world, a, b);    // rest coordinates * detailFrequency
    float n = mix(FBM(b, 4), FBM(a, 4), volumeRestWeight(i)) * 2.0 - 1.0;
    return max(0.0, 1.0 + volumeDetailAmount(i) * n);
}
// in the tracking: float smoke = volumeFields(i, x).x * volumeDetail(i, x);
```

`FBM()` comes from `fluid_noise.glsl` (included by `trace_volumes.glsl`): a stub returning 0.5
until the noise moves there from fluid_volume.frag (`PCG3D`, `Hash31`, `ValueNoise3D`, `FBM`);
then fluid_volume.frag and fluid_shadow.frag include it instead of keeping their copies, so
the three shaders can't drift apart. The majorants already allow for the factor (up to
`1 + |amount|`), so nothing else changes; the cost is the noise at each collision, and more
null collisions with a large amount. The raster's shadow march uses 1 octave to save time; in
the traced render every collision is a sample of the same medium, so keep one octave count for
both functions.

#### To check it
- The scene of rendering.md's Fluids, in Traced, with a directional light: with only point lights
  the rasterized smoke is black (it takes the first directional light), the traced one isn't.
- Grey smoke of albedo 1 and a white sky: it should almost disappear into the sky (energy
  conserved); albedo 0: black smoke, its silhouette exactly the rasterized one's.
- A thin volume against the Rendered shading: the same shape and about the same darkness (the
  raster marches single scattering only, so the traced one is brighter inside dense smoke:
  multiple scattering).

### Normal maps

Meshes carry a tangent per vertex (from the glTF file, or computed from the UVs), and
`mesh.frag` receives it as `v_tangent`: `xyz` along +u in world space, `w` the handedness,
so `bitangent = cross(v_normal, v_tangent.xyz) * v_tangent.w` (glTF convention, OpenGL-style
green-up normal maps). The glTF importer links normal maps through a node with this
signature, when the library has it:

```glsl
// color: the normal map texel (0..1, Data); strength: glTF's scale
// normal: world space, normalized, for Material Output's normal
void node_normal_map(vec3 color, float strength, out vec3 normal)
```
