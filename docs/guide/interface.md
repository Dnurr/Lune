# The editor

The viewport fills the window. The panels float over it as translucent glass: they blur the
scene behind them, snap to the window's edges and stay out of the way.

![The Shading workspace: a glTF material as a node graph next to the viewport](../images/shading.jpg)

## The viewport

* **Top left:** the shading bar. A dropdown picks the shading mode (Wireframe, Clay, Unlit,
  Preview, Rendered, Traced; see [Shading and rendering](rendering.md)), then the toggles:
  **Sky** shows or hides the environment background, **Post** turns the camera's
  post-processing on or off, **Rays** traces the colored shadows of glass in the preview.
* **Top:** the camera bar, to switch between the orbit and the free camera.
* **Top right:** the Display menu, with the exposure (drag the word "exposure" to scrub it) and
  the tonemapper (Reinhard, ACES, AgX).
* **F12** shows the stats overlay: the graphics backend, frames per second and frame time,
  draw calls and triangles, and the particles, fluid voxels and liquid drops being simulated.
* **Shift+Alt+Z** hides the editor's overlays (grid, light icons, gizmo, selection outline)
  for clean screenshots.

## The panels

| Panel | What it does |
|---|---|
| **Outliner** | Every entity of the scene. Click to select, F2 or double-click to rename. |
| **Inspector** | The selected entity's components and their properties. Drag a property's label to scrub its value (Shift fine, Ctrl coarse); the diamond at the end of a row adds a keyframe. |
| **Assets** | The files of the scene's folder: meshes, images, HDR environments, scenes. Double-click to add or open, drag onto the viewport to place. |
| **Curves** | The animation curves of the selected entity (see [Animation](animation.md)). It shares the bottom of the window with Assets, like a tab. |
| **Nodes** | The selected material, or particle emitter, as a node graph (Shading workspace). |
| **Timeline** | The bar under everything: play, scrub, the frame range and rate. |

Every panel can be moved (drag its title), folded into a strip with its title (click the
title), resized (drag its inner edge) or hidden with all the others (**Tab**, with the mouse
over the viewport).

## Workspaces

The tabs at the top switch between workspaces, each remembering its own panels:

* **Layout:** building and arranging the scene.
* **Shading:** the node editor next to the viewport, for materials and particle graphs.

## Command palette

**Ctrl+K** opens a search over every action of the editor, menus included, with fuzzy
matching: type a few letters ("rend vid", "add sph") and press Enter. Each result shows its
shortcut.

## Undo

Every edit can be undone (**Ctrl+Z**) and redone (**Ctrl+Y** or Ctrl+Shift+Z), including
drags of the gizmo or of a value, which count as one step each.
