# Animation

## The timeline

The bar under everything is the timeline. A scene has a frame range (1 to 250 by default) and
a frame rate (24 by default, up to 240), saved with it.

* **Space** plays and pauses. Playback runs in real time at the scene's frame rate: when a
  frame takes too long, frames are skipped rather than slowed down, and at the end it loops.
* Press or drag on the ruler to scrub; **Left / Right** go one frame back or forward,
  **Shift+Left / Shift+Right** to the start or the end.
* The scene time reaches every shader and simulation, so a frame always looks the same
  however you got to it: playing, scrubbing, rendering an image or a video.

## Keyframes

Almost every property of the Inspector can be animated: numbers, vectors, colors, switches
and lists.

* Click the **diamond** at the end of a property's row to add a key at the current frame,
  click it again to remove it. The field of an animated property is tinted.
* Once a property is animated, changing it (in the Inspector or with the gizmo) keys it on the
  current frame.
* Right click the diamond to choose the interpolation, or **Clear Animation**.

Interpolations:

| Interpolation | Between this key and the next |
|---|---|
| **Constant** | Holds the value, then jumps |
| **Linear** | A straight line |
| **Bezier** | Eases in and out, shaped by the key's tangents (the default for new keys) |

Switches and lists always hold their value until the next key. Keys show on the timeline
and are saved with the scene; adding, moving and removing them can be undone.

## The curve editor

The **Curves** panel (at the bottom, next to Assets) shows the selected entity's curves: one
per number, with X / Y / Z for vectors and R / G / B / A for colors.

* Click, Shift+click or drag a box to select keys; drag them in time and value.
* Drag a key's tangent handles to shape a Bezier curve.
* Middle drag pans, the wheel zooms (Ctrl: time only, Shift: values only); **Home** frames
  every key.
* **Delete** removes the selected keys; right click sets their interpolation.

## Animated cameras and Alembic

A camera is animated like any entity, and renders follow it frame by frame. Objects and
cameras can also come animated from Houdini or Blender through Alembic files: see
[Houdini and Blender](pipeline.md).
