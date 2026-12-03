# Simulations

Lune simulates particles, liquids and smoke on the GPU, tied to the timeline: frame 100 always
shows the same particles or smoke, whether you played up to it, scrubbed to it or rendered
it. Going back in time or editing a simulation runs it again from the first frame; while it
catches up, the viewport keeps drawing and fills in the frames as they're ready.

## Particles

Add a **Particle Emitter** (Shift+A). Its properties, by group:

| Group | Properties |
|---|---|
| emission | **rate** (particles per second), **lifetime** (seconds) and its **variation**, **max particles** (the oldest are replaced past it), **seed** |
| shape | Where they're born: **point**, **sphere**, **box** or **disc**, of the given **size** |
| velocity | **speed** and its **variation**, **spread** (the half angle, in degrees, of the cone around the emitter's +Y axis they leave in) |
| look | **start / end color**, **opacity** and **size** over their life, **intensity**, **softness** (they fade out this close to the surfaces behind them), blending (**additive** for sparks and fire, **alpha** for dust and smoke) |

### Forces

Forces are entities too (Add > Force), so they can be moved, animated, or attached to other
entities: a force on a mesh follows it. Without a particle graph, every force acts on every
emitter.

| Force | Effect |
|---|---|
| **Gravity** | Pulls along the entity's -Y axis |
| **Wind** | Pushes along its axis; **drag** sets how quickly particles take the wind's speed |
| **Turbulence** | Noise that swirls the particles (**frequency**, **speed**) |
| **Attractor** | Pulls toward the entity (negative strength pushes away) |
| **Vortex** | Spins around the entity's axis, with **pull** toward it, **lift** along it and local swirls (**amount**): hurricanes, smoke columns, whirlpools |

**strength** scales each force; **radius** and **falloff** (the *reach* group) limit it to a
sphere around the entity (around its axis for the vortex), fading out over the outer
**falloff** part of it. A radius of 0 reaches everywhere.

### Particle graphs

For more control, open the **Shading** workspace with an emitter selected: the Nodes panel
shows its particle graph, the forces as nodes chained into the Particle Output, including
nodes that follow other entities. The graph is compiled into the emitter's simulation shader.

### Colliders

A mesh with a **Collider** component stops particles: **on hit** they **bounce** (with
**bounce** and **friction**), **stick** or are **killed**. **thickness** pads the surface;
**resolution** is the detail of the shape the particles see.

## Liquids

A particle graph with a **To Liquid** node before its output draws the particles as one
smooth liquid surface instead of sprites, wearing a material of the scene: water, or glass,
or anything else, with refraction, absorption and dispersion in the Traced mode.
`demos/liquid_vortex.lune` and `demos/liquid_traced.lune` show it. The particles move with the
graph's forces; they don't push on each other yet.

## Smoke and fire

A **Fluid Volume** is a box where smoke is simulated on a 3D grid; **Fluid Source** entities
inside it emit smoke (**density**), heat (**temperature**) and **velocity** within their
**radius**. `demos/smoke_plume.lune` shows a plume.

| Group | Properties |
|---|---|
| grid | **size** of the box, **resolution** (voxels along its longest side: finer smoke, slower) |
| solver | **dissipation** (smoke fading), **cooling**, **buoyancy** (hot smoke rises), **weight** (dense smoke sinks), **vorticity** (keeps small swirls alive), **pressure iterations**, **advection** (**MacCormack** keeps it sharper than **semi-Lagrangian**) |
| look | smoke **color** and **extinction**, **density**, **emission** and its color (fire glows from the temperature), **fire** (**color**, or **blackbody**: the color of hot matter from the temperature, mapped to kelvin between **kelvin low** at temperature 0 and **kelvin high** at 1), **flame** (the brightness of the burning zone, with combustion), **anisotropy** (light scattered forward or back), **samples** (preview quality) |
| detail | A noise finer than the grid, carried by the smoke: **amount**, **scale**, **period** |
| combustion | Fire (in progress): **enabled**, **ignition temperature**, **burn rate**, **fuel inefficiency**, **temperature output**, **gas release** (how hard the fire pushes outward), **flame lifespan**, **smoke output**. Sources add **fuel**, which burns where the gas is hot enough |

The **mode** switches what fills the volume: **simulate** (the solver), **particles** (the
emitters' particles become the smoke) or **file** (an OpenVDB sequence from Houdini or any
other application, see [Houdini and Blender](pipeline.md)).

The Traced mode renders smoke with light scattering through it and its shadows; the other
modes draw it by ray marching.
