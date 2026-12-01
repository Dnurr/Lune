# Getting started

## Installing

A prebuilt Windows build (64-bit, Windows 10 / 11) is on the
[Releases](https://github.com/Dnurr/Lune/releases) page. Unzip it anywhere and run
`Lune.exe`: Qt and the MSVC runtime are in the zip, nothing else needs installing.

Optional extras:

* **ffmpeg** on the `PATH` (for example `winget install ffmpeg`): video renders are encoded to
  MP4 as well as saved as frames.
* **A GPU with ray tracing** (NVIDIA RTX, AMD RX 6000 or later): the Traced shading runs on
  its RT cores. Without them it uses a slower compute path.

To build from source instead, see [Building](https://github.com/Dnurr/Lune#building) in the
README.

## The demo scenes

The `demos` folder holds scenes that show what Lune does. Open one with File > Open
(Ctrl+O), or double-click it in the Assets panel.

| Scene | What it shows |
|---|---|
| `materials.lune` | A chart of roughness and metallic values under an HDR environment, a sun and a point light |
| `glass_caustics.lune` | Light focused through glass, in the Traced shading |
| `glass_dispersion.lune` | A prism splitting white light into colors (spectral rendering) |
| `liquid_vortex.lune` | Particles in a vortex drawn as water |
| `liquid_traced.lune` | The same liquid in the Traced shading |
| `smoke_plume.lune` | A smoke simulation on a 3D grid |

Press **Space** to play a scene's timeline and **F4** to render its image.

## A first scene

1. **File > New** (Ctrl+N) starts from a default scene: a cube resting on the grid and a sun.
2. **Shift+A** over the viewport opens the Add menu: add a Sphere.
3. With the sphere selected, press **W** and drag the gizmo's arrows to move it; **E** rotates,
   **R** scales.
4. In the **Inspector**, change its Material's roughness and metallic, or open the
   **Shading** workspace to edit its material as a node graph.
5. Drag an `.hdr` image from your file manager onto the viewport: it becomes the
   environment that lights the scene.
6. **Ctrl+Alt+Numpad 0** places a camera at the current view; **F4** renders the image from
   it into the `renders` folder next to the scene.
7. **Ctrl+S** saves the scene as a `.lune` file.

The next pages go through each part: [the editor](interface.md), its
[controls](controls.md), [building a scene](scenes.md) and
[rendering](rendering.md).

## From the command line

Lune renders a scene without opening the editor:

```bat
Lune.exe --render scene.lune [image.png]
```

The image comes from the scene's camera at the frame and size saved with the scene. Options:
`--size WxH` for another size, `--samples N` for the Traced shading's samples,
`--no-denoise` to skip the denoiser, `--timings` to print how long each part took. The exit
code is 0 when the image was written.
