# Shading and rendering

## Shading modes

The dropdown at the top left of the viewport (also View > Shading) picks how the scene is
drawn. Image and video renders (F4, F5) give the Rendered image, or the Traced one when the
viewport is on Traced.

| Mode | What you see | Use it for |
|---|---|---|
| **Wireframe** | The meshes as see-through lines | Checking geometry and hidden objects |
| **Clay** | Every surface in one gray material, lit | Judging shapes and lighting without materials |
| **Unlit** | Base colors and textures, no lighting | Checking textures and UVs |
| **Preview** | Materials lit by the environment alone | Looking at materials without the scene's lights |
| **Rendered** | Everything, rasterized: lights, soft shadows, environment, subsurface scattering, post-processing | Working in real time |
| **Traced** | The path tracer: light bouncing through the scene, refraction, caustics, smoke | The final image |

## The Traced mode

Traced is a progressive path tracer: every frame adds a sample per pixel, so the image starts
noisy and gets cleaner the longer the view stays still. Moving the camera or editing the scene
starts it over. It's what gets you the effects the rasterized modes can only approximate:

* light reflected and refracted many times (glass, water, polished metal);
* **caustics**: light focused through glass or a liquid, from photons shot through it;
* **dispersion**: glass splitting white light into colors, rendered per wavelength;
* **smoke** lit and shadowed through its volume.

On a GPU with ray tracing hardware it runs on its RT cores. Image renders in Traced take the
number of samples set in the Render Settings and are then denoised.

## Rendering images and videos

| Key | Render | Output |
|---|---|---|
| **F4** | Render Image: the final image from the scene camera at the current frame | `<scene>_frame0001.png` in the render folder, shown in a window |
| **F5** | Render Video: every frame of the timeline | A new version folder per video: `renders/v1/<scene>.mp4` and its frames in `renders/v1/frames/` |
| **F6** | Render Passes: one image per pass chosen in the Render Settings (Rendered, Wireframe, Clay, Unlit, Preview by default; also Rendered + wireframe, Normals, Depth, Direct light only, Shadows only and other debug views) | `<scene>_frame0001_<pass>.png` |

The render folder is `renders` next to the scene file unless the Render Settings name
another. Each video gets its own `v1`, `v2`, ... folder, so a new render never mixes with an
earlier one. The MP4 needs **ffmpeg** on the `PATH`; without it you get the frames only.

Renders come from the scene's camera (see [Cameras](scenes.md#cameras)), without the editor's
overlays, and follow the viewport's Sky and Post toggles.

## Rendering on several GPUs

A long render can be shared by several GPUs, in one PC or several, with
`tools/render_farm.py` (Python 3, nothing to install):

```bat
Lune.exe --list-gpus
python tools/render_farm.py frames scene.lune --job D:\farm\shot1 --gpus 0,1
python tools/render_farm.py image scene.lune --job D:\farm\still --samples 1024 --gpus 0,1
```

* **frames** splits an animation into chunks of frames; the frames and the MP4 land in the job
  folder.
* **image** splits one Traced image into ranges of samples, then merges and denoises them: the
  result is the same image one GPU would make with all the samples.
* **Another PC:** make the job folder a shared folder, then on the other PC run
  `python tools/render_farm.py join \\PC\share\shot1 --gpus 0`. The scene and its files
  (HDRs, textures, VDB, Alembic) must be at the same paths on both PCs; `--scene` points to the
  other PC's copy of the `.lune`.

A faster GPU simply takes more pieces. `status` shows what's done; the details are in
[Rendering](../rendering.md#render-farm).

## Render Settings

Render > Render Settings, saved with the scene:

| Setting | Meaning |
|---|---|
| Size | The viewport's size, or a fixed width and height |
| Folder | Where images go: empty for `renders` next to the scene; relative to the scene's folder |
| Passes | Which passes F6 renders |
| Traced samples | Samples per pixel of a Traced image (more: less noise, longer) |
| Traced clamp | Caps the light a single path can bring after its first bounce, against bright speckles (fireflies). Off: the exact render. |
| Traced glossy filter | Makes surfaces count as a bit rougher after a diffuse bounce, against fireflies from mirrors. Off: the exact render. |
| Denoise traced images | Cleans the final Traced image with Intel Open Image Denoise |
| Caustic photons | Photons shot through glass per sample, for caustics. Off: caustics only from the paths, much noisier. |
| Photon radius | How far photons are gathered; Auto picks it from the glass's size |

## Exposure and tonemapping

The Display menu at the top right of the viewport sets the **exposure** (in stops) and the
**tonemapper** that turns the scene's light into screen colors: **AgX** (natural highlights
that fade to white), **ACES** (filmic, more contrast), **Reinhard** (simple) or **None**
(values above 1 are clipped). They're saved with the scene and used by every render.
