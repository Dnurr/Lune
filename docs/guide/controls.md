# Controls

Every action of the editor is also in the command palette (**Ctrl+K**), with its shortcut next to it.

## Mouse

| Action | Input |
|---|---|
| Select | Left click on an object (empty space deselects) |
| Move / rotate / scale | Left drag on a gizmo handle; right click while dragging cancels |
| Move in the view plane / uniform scale | Left drag on the gizmo's center |
| Orbit | Right drag |
| Pan | Middle drag |
| Zoom | Wheel |
| Orbit / free camera | Bar at the top of the viewport, or View > Free Camera |
| Free camera: look / fly | Hold right button + move the mouse; W A S D, Q / E down / up, Shift faster |
| Free camera: speed / move | Wheel while holding the right button / wheel alone moves forward and back |
| Scrub the timeline | Press or drag on its ruler |
| Insert / delete a key | Click the diamond at the end of a property's row; right click for interpolation and Clear Animation |
| Scrub a value | Drag a property's label (Shift = fine, Ctrl = coarse) |
| Move a panel | Drag its title; it snaps to the nearest edge |
| Fold / unfold a panel | Click its title (Assets and Curves: opening one folds the other) |
| Curve editor | Click / Shift+click / box-drag to select keys, drag them or their handles; middle drag pans, wheel zooms (Ctrl: time, Shift: values); Delete, Home to frame all, right click for interpolation |
| Resize a panel | Drag its inner edge (the one facing the viewport) |
| Add a mesh / open a scene | Double-click it in the Assets panel |
| Place a mesh / set the environment | Drag a mesh or an `.hdr` from the Assets panel (or the file manager) onto the viewport |
| Exposure / tonemapping | Display menu, top-right corner of the viewport (drag "exposure" to scrub) |

## Keyboard

| Shortcut | Action |
|---|---|
| Ctrl+K | Command palette |
| Tab | Hide / show the panels and the viewport's bars (mouse over the viewport) |
| Shift+A | Add menu at the cursor (empty, cube, sphere, plane, lights, environment, camera, import) |
| W / E / R | Move / rotate / scale gizmo |
| T | Gizmo axes: global / local (scale always uses the entity's axes) |
| Delete | Delete the selection |
| Ctrl+C / Ctrl+V | Copy / paste entities, also between scenes and Lune windows |
| Ctrl+D | Duplicate the selection |
| F2 / double click | Rename in the outliner |
| Ctrl+Z / Ctrl+Y | Undo / redo (also Ctrl+Shift+Z) |
| Ctrl+N / Ctrl+O / Ctrl+S / Ctrl+Shift+S | New / open / save / save as |
| Ctrl+I | Import mesh (OBJ, glTF, GLB) |
| Shift+Alt+Z | Editor overlays on / off: grid lines, light icons, gizmo, selection outline (View > Overlays), for clean screenshots |
| Numpad 0 | Camera View: look through the scene camera (orbiting, panning or zooming leaves it) |
| Ctrl+Alt+Numpad 0 | Align Camera to View: move the scene camera to the current view (adds one if there's none) |
| Space | Play / pause the timeline |
| Left / Right | Previous / next frame (Shift: go to the start / end) |
| F4 | Render the image from the scene camera (PNG in `renders/` next to the scene) |
| F5 | Render the timeline's frames (PNG files, and an MP4 when ffmpeg is installed) |
| F6 | Render the passes chosen in Render > Render Settings, one PNG each |
| F12 | Stats overlay |
