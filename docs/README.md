# Lune

Lune is a real-time renderer and editor for visual effects, built from scratch in C++20 with
Qt 6 and QRhi. It has two rendering tiers: a rasterized preview that redraws at interactive
rates, and a progressive path tracer for the final image (hardware ray tracing, denoising,
photon caustics, spectral dispersion, smoke). Around them, GPU simulations of particles,
liquids and smoke run on a timeline, and VDB and Alembic files go to and come from Houdini
and Blender.

![Sponza in Lune: textured PBR materials, image-based lighting, soft shadows](images/sponza.jpg)

## Where to start

* **Using Lune:** the [User guide](guide/getting-started.md) goes from installing it to
  rendering a video: the editor, building a scene, shading modes, animation, simulations
  and the exchange with Houdini.
* **How it works:** the [Technical reference](architecture.md) explains the architecture,
  every rendering pass, the node material system and the scene format.
* **Contributing:** the source is on [GitHub](https://github.com/Dnurr/Lune); the
  [contributing guide](https://github.com/Dnurr/Lune/blob/main/CONTRIBUTING.md) covers the
  build, how the work is divided and how a rendering change is checked.

## Status

Lune is in active development. The [Roadmap](roadmap.md) lists what's done, what's next and
who writes each part. It runs on Windows 10 and 11; the code itself is portable.

Lune is released under the [Apache License 2.0](https://github.com/Dnurr/Lune/blob/main/LICENSE).
