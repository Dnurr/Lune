# Roadmap

What is done, what comes next, and who writes it. Lune splits the work in two:

- **Author**: the rendering and VFX core (shading, lighting, post-processing, simulations).
  These parts are written by hand; Claude reviews them and explains the theory.
- **Claude**: the infrastructure around it (build, UI, file formats, GPU resource plumbing,
  undo, tests, docs). In shaders the author owns, Claude only adds declarations
  (uniform blocks, bindings) and comments.

Every item tagged **Claude** leaves the shader side to the author with the inputs ready:
buffers bound, textures loaded, a `// TODO` where the math goes.

Legend: `[x]` done, `[ ]` to do, `[~]` in progress.

## 1. Editor foundations ✓

- [x] Scene model, entities, component descriptors, automatic Inspector (Claude)
- [x] Selection, undo / redo with merged drags (Claude)
- [x] Glass panels, outliner, command palette, Add menu (Claude)
- [x] `.lune` scene files, OBJ and glTF import (Claude)
- [x] Picking, move / rotate / scale gizmo (Claude)
- [x] Stats overlay, automated tests, documentation (Claude)
- [x] Assets browser (folder tree + contents), resizable panels, Tab to hide them, layout saved between sessions (Claude)
- [x] Free camera (fly with right button + WASD) next to the orbit camera, mode bar in the viewport (Claude)

## 2. HDR and shading

### Done

- [x] 16-bit float scene target, display pass, exposure (Claude: plumbing, Author: shader)
- [x] Tonemapping: Reinhard, ACES, AgX (Author)
- [x] Undoable display settings (Claude)
- [x] Material component: roughness, metallic (Claude)
- [x] Cook-Torrance BRDF: GGX, Smith, Schlick (Author)
- [x] Light component, directional and point, lights buffer, viewport icons (Claude)
- [x] Light loop in `mesh.frag` (Author)

### Image-based lighting

- [x] Load equirectangular HDR images (`.hdr`) (Claude)
- [x] Environment component: HDRI, gradient fallback, rotation, intensity, saved in the scene (Claude)
- [x] Cubemap targets, mip chain, precompute passes run when the source changes (Claude)
- [x] Background pass and toggle, grid drawn over it (Claude)
- [x] Equirectangular to cubemap conversion, `equirect_to_cube.frag` (Author)
- [x] Diffuse irradiance convolution, `irradiance.frag` (Author)
- [x] Prefiltered specular cubemap, one roughness level per mip, `prefilter.frag` (Author)
- [x] BRDF integration LUT, `brdf_lut.frag` (Author)
- [x] Split-sum ambient in `mesh.frag`, replacing the constant ambient (Author)
- [x] Environment background with blur, `background.frag` (Author)
- [ ] `.exr` environment images (Claude, with the EXR writer of phase 6)
- [ ] Load large HDRIs off the render thread (Claude)

### Shadows

- [x] Shadow map render target and light-space depth pass, `shadows` / `softness` light properties (Claude)
- [x] Shadows from every light: directional and point (cube faces) atlases, raw depth bindings, `size` property (Claude)
- [x] Shadow sampling and PCF filtering, directional and point lights (Author)
- [x] Contact-hardening soft shadows (PCSS) from the light's size (Author)
- [x] Cascaded shadow maps: splits, per-cascade fitting, texel snapping (Claude)
- [x] Cascade selection in `mesh.frag`, dithered blending across cascade borders (Author)

### Materials

- [x] Node materials: graph model, node editor (Shading workspace), GLSL codegen and runtime compilation, scene library, undo (Claude)
- [x] `main()` in `mesh.frag` takes the surface from `materialSurface()` (Author)
- [x] UVs and tangents in meshes (primitives, OBJ, glTF), submeshes and material slots (Claude)
- [x] Texture loading and caching, sampler slots per material, Image Texture and Texture Coordinate nodes, image drops on the canvas (Claude)
- [x] glTF material import: base color, metallic-roughness, occlusion, normal, emissive as node graphs (Claude)
- [x] `main()` uses `surf.normal`, `surf.occlusion`, `surf.emission` (Author)
- [x] Normal Map node (`node_normal_map`, see docs/materials.md) (Author)
- [ ] Shading nodes in `material_nodes.glsl`: noise, fresnel, triplanar, layering... (Author)
- [x] Alpha modes (opaque, clip, blend) on materials, Material Output `alpha`, glTF alpha import, blended pipelines sorted far to near (Claude)
- [x] Clip materials cut their shadows; translucency map with the light blend materials let through (Claude)
- [x] `main()`: discard below the cutoff, premultiplied output for blend (Author)
- [x] Translucent shadows in `Shadow()` from `shadowTranslucency`, colored (Author)
- [x] Material Output `subsurface`, `subsurfaceColor`, `subsurfaceRadius` (Claude)
- [x] Front depth in the translucency map, for thickness (Claude)
- [x] Subsurface scattering in the light loop: wrap lighting, back light, thickness from the front depth (Author)
- [ ] OBJ materials (.mtl) to node graphs (Claude)

### Viewport shading and image renders

- [x] Shading menu: Wireframe, Clay, Unlit, Preview (environment only), Rendered; environment background toggle (Claude)
- [x] Render Image (F4) and Render Passes (F6) to PNG on their own QRhi, Render Settings, result window (Claude)
- [x] Debug views in `main()` from `lightCount.y`: unlit, normals, depth, direct light only, shadows only (Claude, on the Author's request)
- [x] Render Video (F5): the timeline's frames as PNG files, an MP4 through ffmpeg when installed (Claude)

### Color management

- [ ] Working and display color spaces in the Display menu (Claude)
- [ ] OpenColorIO integration, as an optional dependency (Claude)
- [ ] View transforms as shaders or a 3D LUT in the display pass (Author)

## 3. Post-processing

- [x] Post-process chain in the Renderer: ping-pong targets, ordered passes, settings UI (Claude)
- [x] Scene cameras: Camera component, Camera View with passepartout, renders from the camera (Claude)
- [x] Inspector scrolling: long components (Post Process) in short windows (Claude)
- [x] Bloom: 13-tap downsample with Karis average and threshold, tent upsample (Author)
- [x] Specular anti-aliasing in `mesh.frag` (normal variance added to the GGX roughness) (Author)
- [x] Depth of field: thin-lens circle of confusion, golden-angle gather (Author); half size with a depth-aware composite (Claude)
- [x] Vignette, chromatic aberration, film grain (Author)
- [x] FXAA, the first display effect: edge search along the luma gradient, subpixel blend (Author)
- [ ] Temporal anti-aliasing (Author)

## 4. Timeline

- [x] Timeline panel: play, pause, scrub, frame range, frame rate (Claude)
- [x] Keyframes on any animatable property, from the Inspector; edits of animated properties set keys (Claude)
- [x] Interpolation per key: constant, linear, bezier with auto tangents that don't overshoot (Claude)
- [x] Keyframes in the scene file, undo for every edit, keys of the selection on the timeline (Claude)
- [x] Curve editor: curves of the selection, moving keys in time and value, tangent handles, box select (Claude)
- [x] Panels fold into a strip with their title; Assets and Curves share the bottom like tabs (Claude)
- [x] Time uniform available to every shader: `viewport.w` (meshes), `camera.w` (post) (Claude)

## 5. GPU particles

- [x] Compute pipeline support in the Renderer: storage buffers, dispatch (QRhi orders the passes) (Claude)
- [x] Particle Emitter component: rate, lifetime, shape, velocity, colors, sizes, blend; Add menu, viewport icon (Claude)
- [x] Simulation driver in `particles.comp`: ring buffer, emission spread inside each step, aging, recycling (Claude)
- [x] Deterministic playback tied to the timeline: fixed steps, animated emitters evaluated per step, scrubbing back simulates again (Claude)
- [x] Particle count, emitters and steps in the stats overlay (Claude)
- [x] `emitParticle()` and `updateParticle()` in `particles.comp`: point / sphere / box / disc emission in a spread cone, speed and lifetime variation, gravity, color, opacity and size over life (Author)
- [x] Particle rendering in `particle.vert/.frag`: rotated camera-facing billboards, soft round falloff (Author)
- [x] Force components: gravity, wind, turbulence, attractor, vortex (axis spin, pull, lift, local swirl); on any entity, so they follow it; per-step buffer (Claude)
- [x] `forceAcceleration()` in `particles.comp`: each force type, curl noise for turbulence and the vortex's swirl, reach (Author)
- [x] Particle graphs: a node graph per emitter in the node editor, compiled into the simulation shader at runtime; Scene Forces and Object (follow an entity) built in; values edited without compiling again (Claude)
- [x] `updateParticle()` takes the acceleration from `graphAcceleration()`; force node functions in `particle_nodes.glsl` (Author)
- [ ] More graph outputs: color, size and opacity over life, emission (shape, velocity), kill and collision nodes (Claude: outputs and codegen, Author: nodes)
- [x] Collider components: mesh signed distance fields (`MeshSdf`, BVH nearest-triangle search, kept per mesh and resolution), per-step collider records with the motion, `colliderDistance()` / `colliderVelocity()` in `particles.comp` (Claude)
- [x] `collideParticle()` in `particles.comp`: bounce (restitution, friction, relative to a moving collider), stick, kill; catching fast particles crossing thin colliders (Author)
- [x] Curve component: control points (smooth centripetal Catmull-Rom or polyline, open or closed), Add menu, drawn in the viewport, points picked and moved with the gizmo, Ctrl+click adds, Delete removes, undoable, saved (Claude)
- [x] Curve node in particle graphs: per particle the nearest point, direction, how far along and how far away (`curveNearest()` over the curve's samples, following the entity's animation) (Claude)
- [x] Follow Curve node in `particle_nodes.glsl`: flow along the curve at a speed, pulled back into a tube around it (Author)
- [ ] Emission along a curve (Claude: emitter shape, Author: `emitParticle()`)
- [x] Soft particles: the scene's view depth for `particle.frag` (split scene pass, distance pass), per-emitter softness (Claude)
- [x] Soft particles: the fade near surfaces in `particle.frag` (Author)
- [x] Sorting for alpha-blended particles: GPU bitonic sort by view depth, drawn far to near from a sorted copy (Claude)
- [ ] Simulation cache: snapshots every N frames, so long scrubs don't start from the first frame (Claude)

## 6. Volumes and fluid simulation

Smoke, fire, dust and other gas simulations on a 3D grid (Eulerian), rendered by ray marching.

- [x] Fluid Volume component: a box with a grid resolution (cubic voxels), solver and look settings; Add menu, box drawn in the viewport (Claude)
- [x] 3D textures for the fields (velocity, smoke and temperature, pressure, divergence), ping-pong, a compute dispatch per pass and step; workarounds for Qt 6.8's Direct3D 11 3D storage views (Claude)
- [x] Simulation on the timeline: fixed steps, re-simulation on edits, catching up within a frame budget (Claude)
- [x] A cache of grid snapshots for scrubbing: exact copies every few steps within a memory budget, restored on jumps (Claude)
- [x] Every frame cached for drawing, sparse like VDB (8^3 bricks with smoke only, 16-bit quantized, a pool of pages); the budget in Preferences; cached frames on the timeline (Claude)
- [ ] The cache on disk, compressed, past the GPU budget (Claude)
- [x] Fluid Source component: spheres adding smoke, heat and velocity, in grid space per step (Claude)
- [ ] Sources from meshes (Claude: sampling and buffers, Author: the injection)
- [x] To Smoke node: particles into a Fluid Volume, as a source of its simulation (emitters stepped by the volume, in lockstep) or as the smoke itself (Particles mode); splat driver, accumulation buffer, resolve (Claude)
- [x] `splatWeight()` and `particleStrength()` in `fluid_particle_splat.comp`; `particleSourceAt()` read in `fluid_source.comp` (Author)
- [x] `fluid_source.comp`: the sources' injection (Author)
- [x] Solver passes: advection (semi-Lagrangian, RK2 back-trace), buoyancy and weight, vorticity confinement, divergence, pressure (Jacobi), projection with closed walls (Author)
- [x] Stratified air: the ambient lapse, buoyancy against the air's temperature (Claude: setting and uniforms, Author: the force)
- [x] MacCormack advection: predicted fields and a correction pass, clamped (Claude: setting, fields, pass; Author: the correction)
- [ ] Multigrid pressure (Author)
- [x] Detail: rest coordinates carried by the fluid (two half-resolution fields reset in turn), in snapshots and the cache (Claude)
- [x] Detail noise in the ray marching and the shadow, read at the rest coordinates: value noise fBm, two fields blended (Author)
- [ ] Forces of the particle graph applied to the velocity field: wind, turbulence, vortices (both)
- [x] Volume drawing: the box (36 vertices, front faces culled) over the scene before the particles, the main light, the scene's view depth (Claude)
- [x] `fluid_volume.frag`: ray marching, absorption and scattering, the self-shadow toward the light, emission for fire, stopping at the scene (Author)
- [x] Extinction per channel (colored transmittance), dual-source blending; OpenGL in two draws (Claude: setting and blending, Author: the march)
- [x] Volume shadows on the scene: each volume into the translucency map from every shadowed light (Claude: pass and pipeline, Author: `fluid_shadow.frag`)
- [x] Meshes' and glass shadows inside the smoke: the cascades and a glass-only copy of the translucency map in `fluid_volume.frag`, `sunShadow()` (Claude: bindings and lookup, Author: the march)
- [ ] Jitter of the march start against banding (Author)
- [x] Traced smoke: the volumes' fields, look and majorants in the path tracer, a majorant grid of 8^3 cells; RT cores too (Claude)
- [x] Delta tracking and ratio tracking through the majorant grid (DDA), scattering with next event estimation, Henyey-Greenstein phase, the smoke's shadows on surfaces (Author)
- [x] An anisotropy setting on the Fluid Volume for the phase function (Claude: setting and uniforms)
- [x] Detail noise in the traced smoke (both)
  - [x] The rest fields and detail values in the path tracer, majorants raised by the detail's bound, `fluid_noise.glsl` shared (Claude)
  - [x] The noise moved into `fluid_noise.glsl`, the factor in the tracking (Author)
- [ ] Deep shadow maps: the volumes' transmittance at several depths, for objects inside the smoke (both)
- [ ] Particles advected by the fluid's velocity field (both)
- [x] VDB export of the fields, and the liquid and meshes as Alembic: lune_pipeline.dll with OpenVDB and Alembic (vcpkg), File > Export, `--export-sim` (Claude)
- [ ] Atmospheric fog and light shafts: froxel grid fitted to the camera, the same scattering code (later)

## 7. Translucent materials and spectral rendering ✓

Glass, liquids and smoke rendered in real time without a path tracer, validated against one
(Mitsuba). Spectral only where it shows (refraction, absorption,
dispersion); the rest of the frame stays RGB.

- [x] Scene color behind transparent objects: a copy of the opaque scene with mips, back-face depth and normals of closed blend meshes, the scene's view depth (Claude)
- [x] Material Output `ior`, `transmission`, `attenuationColor`, `attenuationDistance`; glTF transmission, IOR and volume import (Claude)
- [x] Refraction through two interfaces (front and back faces), environment fallback off screen (Author)
- [x] Beer-Lambert absorption over the traversed thickness (Author)
- [x] Spectral tables: CIE matching functions and RGB-to-spectrum uplifting (Jakob-Hanika) as LUTs, Material Output `dispersion` and glTF dispersion import (Claude)
- [x] Spectral absorption and Cauchy dispersion, wavelengths integrated to RGB in the shader (Author)
- [x] Mitsuba export of a scene (meshes, glass, lights, camera) and a comparison script: difference image, error against time (Claude)
- [x] Liquids from particles: screen-space fluid rendering (depth splats, smoothing, thickness) shaded like glass (Claude: passes, Author: smoothing and shading)
- [x] Caustics from refractive objects: caustic maps from the light (both)
  - [x] Views fitted to the glass, glass and receiver maps from the light, photon splatting, the map in mesh.frag's bindings (Claude)
  - [x] The photon's path through the glass, and the map in the shading (Author)
- [x] Hybrid rendering: compute ray tracing against a BVH of the glass only, for the specular
      paths rasterization approximates (exact exits, internal bounces, glass behind glass):
      caustic photons first, then a shadow ray per pixel (exact glass shadow edges), then
      refraction from the camera. Compared on each scene: screen space vs traced vs Mitsuba,
      error against time. Two levels, so it can grow to the whole scene (a progressive final
      render): a BVH per mesh, built once; the instances (mesh, transform, material) every
      frame, picked by their material (glass: blend with transmission > 0 or linked)
  - [x] BVH per mesh (SAH, built on the CPU), instances per frame, storage buffers, the compute passes (Claude)
  - [x] BVH traversal, ray-triangle intersection, the paths (refraction, Fresnel, bounces) (Author)
  - [x] Shadow rays per pixel: positions from the camera, glass_shadow.comp, glassShadowMap in mesh.frag (Claude)
  - [x] The shadow ray and its use in the shading (Author)
- [x] Dispersive caustics: in the traced render's photons (`photon_trace.comp`), a photon picks
      one wavelength when it first refracts through a dispersive glass and keeps it, with its
      Cauchy ior and the attenuation at that wavelength, weighted for the CIE integration
      (docs/rendering.md, "Dispersion"; `demos/glass_dispersion.lune`) (Claude: the lookups,
      Author: the photon's path)

## 8. Output

- [x] Render settings: resolution, output folder, passes (Claude)
- [x] Render settings: frame range (the timeline's) (Claude)
- [x] Render settings: samples (Traced samples, 256 by default; `--samples` on the command line) (Claude)
- [x] Offline render off the viewport (its own QRhi) (Claude)
- [x] Progress and cancel for long renders (Render Video) (Claude)
- [ ] EXR writer for image sequences, 16 or 32-bit float, linear (Claude). For now the linear
      float image only as `.pfm`, from the command line (`Lune --render scene.lune out.pfm`)
- [x] PNG output with the display transform applied (Claude)
- [ ] JPEG output (Claude)
- [ ] Motion blur by sub-frame accumulation (Author)

## 9. Toward production

From the comparison with Houdini (Karma XPU, `tools/compare_houdini.py`): what Lune lacks to be a
renderer studios use next to Houdini, in order of impact. Lune stays a VFX renderer with two
tiers that talks to Houdini both ways; procedural geometry (SOPs) is out of scope. Every new
feature gets its scene in the comparisons with Mitsuba and Karma.

- [x] VDB import: render Houdini's simulations in Lune: the Fluid Volume's File mode, a
      sequence per frame, density and temperature, read in the background (Claude)
- [x] Alembic import: an entity per mesh and camera following its object in the file (world
      transforms, moving or deforming meshes, lenses) at every frame (Claude). Not yet:
      materials and face sets, curves and points, reading heavy meshes in the background
- [ ] Environment importance sampling in the traced render: the HDR's luminance as a 2D
      distribution, NEE towards the sky with MIS (Claude: the tables and buffers, done; Author: the
      sampling and the weights). The comparison's weak point: an HDR with a sun is noisy today
- [x] Render farm: several GPUs, in one machine or several, share an animation's frames or one
      traced image's samples (`--gpu`, `--frames`, `--sample-offset`, `tools/render_farm.py`)
      (Claude)
- [ ] Area, spot and emissive-mesh lights in the traced render, a light tree for many lights
      (Claude: light records and the tree, Author: sampling)
- [ ] Textures and node materials in the traced render: the material graph compiled into
      `path_trace.comp`, not only the Material Output's unlinked values (Claude: codegen and
      bindings, Author: the evaluation at a hit)
- [ ] FLIP / APIC liquid solver: particles carrying velocity, pressure on a grid, collisions,
      the surface rebuilt every frame (Author, Claude: grids, buffers, the cache)
- [ ] Pyro, in phases:
  - [x] 0. Solver basics: true RK2 back-trace in the advection and in the MacCormack
        correction (Author)
  - [x] 1. Combustion: fuel burnt above an ignition temperature into heat, flame and smoke,
        gas expansion feeding the divergence (Author; Claude: the fuel and flame channels, the
        pass, the parameters, the UI and scene IO)
  - [ ] 2. Fire look: blackbody emission from temperature, flame color ramp, exposure (Author;
        Claude: the ramp parameters and their upload)
  - [ ] 3. Detail: turbulence and disturbance forces, shredding, confinement by temperature
        (Author; Claude: the parameters)
  - [ ] 4. Multigrid pressure (V-cycle), optionally a MAC grid (Author; Claude: the level
        textures and the dispatches)
  - [ ] 5. Collisions with meshes: an SDF of the colliders, their velocity, the boundary in
        advection and pressure (Author; Claude: the SDF bake on the GPU)
  - [ ] 6. Cache and grids: flame and fuel in the brick cache, VDB fields, sparse grids past
        256 voxels a side (Claude; Author: sparse-aware stencils)
- [ ] Render passes (AOVs: direct, indirect, volume, emission, Cryptomatte) into multichannel EXR,
      with OCIO color management (Claude, Author: the passes' split in the integrator)
- [ ] Motion blur in both tiers (Author; see 8)
- [ ] Hydra render delegate (see the ideas below): Lune inside Solaris, Blender and other hosts,
      the way commercial renderers ship (Claude: delegate and adapter)
- [~] Ready for contributors (Claude):
  - [x] CONTRIBUTING.md: build, optional SDKs, the Author / Claude split, checking a change
  - [x] Issue forms (bug, feature) and a pull request template; the labels in `.github/labels.yml`
  - [x] Benchmark scenes: `tools/benchmark.py` with `tools/benchmarks.json`, ms per sample
  - [~] CI (`.github/workflows/ci.yml`): build (every shader compiled) and tests on Windows;
        written, runs once pushed to GitHub
  - [ ] The labels created on GitHub, first issues labeled `good first issue`

## Ideas, not scheduled

- Area lights with LTC (Author)
- Screen-space reflections and ambient occlusion (Author)
- USD import / export: scenes, meshes, cameras, lights, UsdPreviewSurface materials (Claude)
- Hydra render delegate, so Lune can render inside Houdini Solaris and other Hydra hosts;
  needs the renderer fed by an adapter instead of reading the editor's `Scene` directly
  (Claude: delegate and adapter, Author: anything the shading needs)
