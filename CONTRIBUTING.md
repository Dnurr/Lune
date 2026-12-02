# Contributing to Lune

Thanks for looking at Lune. It is a VFX renderer with two tiers (a real-time rasterized preview
and a progressive path tracer), simulations on the GPU (particles, liquids, smoke) and an editor
around them, built in C++20 on Qt 6 and QRhi. This guide is what you need to make a first
change: how to build, how the code is divided, how a change is checked, and how it lands.

Where help is most wanted is [the roadmap](docs/roadmap.md), phase 9 "Toward production":
importing VDB and Alembic, more lights and environment importance sampling in the path tracer,
node materials in the traced render, render passes into EXR with OpenColorIO, a Hydra render
delegate. Issues labeled `good first issue` are small and self-contained.

## Before you start

- **Open an issue first** for anything bigger than a fix of a few lines: say what you want to
  change and why. A short discussion saves a pull request that goes the wrong way.
- **Bugs:** the bug report form asks for the scene, the backend and the GPU; a `.lune` file that
  shows the problem is worth more than any description.
- **Questions:** open an issue with the `question` label.

## Building

The requirements and the commands are in the [README, "Building"](README.md#building): Windows
10/11, Visual Studio 2022 (C++ workload), Qt 6.8.1 `msvc2022_64` with Qt Shader Tools.

```bat
run.bat          :: configure, build, start Lune
test.bat         :: build and run every test
```

Three SDKs are **optional**; without them Lune builds and runs, with a feature less. CMake says
which ones it found when it configures. They go into `third_party/` (not in git):

| SDK | What it turns on | Where |
|---|---|---|
| Vulkan SDK (`glslangValidator`) | The traced render on the GPU's RT cores (ray queries) | Installed system-wide; CMake finds it |
| Intel Open Image Denoise 2.x | Denoising of traced images | Unpack the Windows release into `third_party/oidn-<version>` |
| OpenVDB + Alembic (vcpkg) | Simulation export (`.vdb`, `.abc`) | `vcpkg install openvdb alembic --triplet x64-windows --x-install-root=third_party/vcpkg-pipeline --overlay-ports=cmake/vcpkg-ports`, about 30 minutes (docs/rendering.md, "Simulation export") |

When something fails to build, [docs/troubleshooting.md](docs/troubleshooting.md) has the
common cases.

## How the code is divided

```
src/engine/      scene, file formats, rendering, simulations: no widgets (tests and the
                 command line use it)
src/frontend/    the editor: window, panels, viewport, palette
src/pipeline/    lune_pipeline.dll: OpenVDB and Alembic behind a C interface
tests/           Qt Test suites, one executable per tst_*.cpp
tools/           comparison and benchmark scripts (Python)
docs/            the documentation: architecture, rendering, materials, scene format
```

Start with [docs/architecture.md](docs/architecture.md) (the layers, the scene, how an edit
flows through the undo stack) and [docs/rendering.md](docs/rendering.md) (the frame, the passes,
the path tracer). [docs/extending.md](docs/extending.md) shows the common changes step by step:
a component, an action, a shader or a render pass, a third-party library, a test.

### Who owns what

Lune is split on purpose, and the split holds for contributions too:

- **The rendering and simulation math is the author's:** shading, BRDFs, lighting, shadows, the
  path tracer's integrator, the volumes' tracking, the fluid and liquid solvers. In the shaders
  these sections are marked `(Author)`. Changes there start with an issue and are reviewed by
  the author; a proposal with the theory and a comparison image is the best way in.
- **Everything around it is open:** the editor, file formats, importers and exporters, GPU
  resource plumbing (buffers, bindings, passes), the lookups the math calls (sections marked
  `(Claude)`), tools, tests, docs, build and packaging, other platforms.

Every roadmap item says who writes it; items marked Claude are open to contributors.

## Making a change

1. **Branch** from `main`, one topic per branch.
2. **Write the code** the way the code around it is written:
   - C++20, Qt types and containers where the surrounding code uses them; members `m_name`,
     functions and variables `camelCase`, types `PascalCase`; includes relative to `src/`.
   - Comments are full sentences that say why, not what; a function's header comment says
     what it gives and when.
   - Shaders are GLSL 4.50, compiled at build time for every backend (`qsb`). Direct3D 11 sets
     the tightest limits: a compute shader has at most 8 storage images and buffers and 16
     samplers. `tst_material` checks the path tracer against them.
   - Every edit the user makes goes through a command on the undo stack (architecture.md,
     "How an edit flows"); panels never change the scene directly.
3. **Test it:** `test.bat` must pass. New logic that doesn't need a GPU gets a test
   (docs/extending.md, "Add a test"). The build itself compiles every shader, so a shader that
   doesn't compile fails the build.
4. **Check the image** when the change touches rendering (below).
5. **Update the docs** in the same change: the docs describe the code as it is, so a pass, a
   binding, a file format field or a limit that changes is changed in docs/ too. To see the
   website as it will be published: `pip install -r docs/requirements.txt`, then
   `zensical serve` (http://localhost:8000). A new page goes in both `zensical.toml` (`nav`)
   and `docs/SUMMARY.md` (GitBook).
6. **Commit messages:** `Area: what changed`, the area as the docs name it (`Traced`,
   `Fluids`, `Simulation export`, `Editor`, `Docs`...), then a body that says why and what was
   measured. Look at `git log` for examples.
7. **Open the pull request** with the template filled in. CI builds Lune and runs the tests on
   every push and pull request.

## Checking a rendering change

Rendering changes are judged on images and numbers, not on looks alone:

- **Against Mitsuba 3** (a spectral reference path tracer): `tools/compare_mitsuba.py` exports
  the scene, renders both and reports the difference. The validation of glass, absorption and
  dispersion (docs/rendering.md, "Comparison with Mitsuba").
- **Against Houdini's Karma:** `tools/compare_houdini.py` compares the converged images and the
  error over time (docs/rendering.md, "Comparison with Houdini").
- **Speed:** `tools/benchmark.py` renders the benchmark scenes (`tools/benchmarks.json`) at a
  fixed size and sample count and prints the milliseconds per sample. Run it before and after a
  change that could cost time, and put both tables in the pull request.

A path tracer change keeps the image the same unless it means to change it: render the same
scene before and after (`Lune --render scene.lune out.pfm --samples N --no-denoise`) and compare
the means.

## Labels

| Label | For |
|---|---|
| `bug`, `enhancement`, `question`, `docs` | the kind of issue |
| `good first issue` | small, self-contained, a good way in |
| `help wanted` | open to anyone; the roadmap's Claude items |
| `area: editor`, `area: raster`, `area: traced`, `area: simulation`, `area: pipeline`, `area: build` | where the change lives |
| `author` | the rendering and simulation math: discussed with the author first |

The labels are listed in [.github/labels.yml](.github/labels.yml).

## License

Lune is under the [Apache License 2.0](LICENSE). As its section 5 says, a contribution you
submit (a pull request, a patch) is under the same license, patent grant included, unless you
state otherwise; no separate agreement is needed. Only submit code you have the right to
license this way. Code taken from elsewhere keeps its own license: say where it comes from in
the pull request, and add it to "Third-party" in the README.
