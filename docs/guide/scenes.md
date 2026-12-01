# Building a scene

A Lune scene is a list of **entities**. Each entity has a name, a transform (position,
rotation, scale) and **components** that say what it is: a Mesh, a Light, a Camera, a
Particle Emitter, a Fluid Volume and so on. The Inspector shows the selected entity's
components; its **Add Component** button adds the ones that fit.

## Adding objects

**Shift+A** over the viewport opens the **Add** menu at the cursor (also in the menu bar):

* **Empty**, **Cube**, **Sphere**, **Plane**;
* **Directional Light**, **Point Light**, **Environment**, **Camera**;
* **Particle Emitter**, **Curve**, **Fluid Volume**, **Fluid Source** and the **Forces**
  (Gravity, Wind, Turbulence, Attractor, Vortex): see [Simulations](simulations.md);
* **Import**, for a mesh file.

## Meshes

File > Import Mesh (**Ctrl+I**), a double-click in the Assets panel or a drag onto the
viewport adds a model:

* **glTF 2.0 / GLB:** meshes, UVs, normals and tangents (computed when missing), and materials
  (base color, metallic-roughness, occlusion, normal, emission), which become node graphs
  with their images, embedded ones included.
* **OBJ:** one mesh (its objects and groups merged) with its UVs and normals; its `.mtl`
  materials aren't read yet.

Large textures load in the background: the model shows at once with plain colors and its
images appear as they arrive.

## Materials

Every mesh has a material per slot. The Material component in the Inspector has the
quickest values (roughness, metallic). For everything else open the **Shading** workspace:
the material is a node graph (base color, roughness, metallic, normal, emission, alpha,
subsurface, refraction for glass and liquids). Changing a value or an image doesn't
recompile anything, so edits show at once. [Node materials](../materials.md) explains the
graph and how to write new nodes.

## Lights

| Property | Meaning |
|---|---|
| type | **directional** (the sun: parallel rays along the entity's -Y axis) or **point** (from the entity's position) |
| intensity | Directional: the light's radiance. Point: its radiance at 1 unit. |
| color | The light's color |
| size | Its physical size, which makes the shadows soft: a point light's radius, a directional light's angular diameter in degrees (the real sun is about 0.5) |
| softness | How much the shadow's edge is filtered |
| shadows | Whether it casts shadows |

Shadows are soft where the light is large and the shadow falls far from its caster.
Glass and other transparent materials tint the light that passes through them.

## The environment

An **Environment** entity lights the scene from all around:

* **image:** an HDR (`.hdr`) panorama. Dragging an `.hdr` onto the viewport sets it. Without
  one, a gradient from the **sky** color above to the **ground** color below.
* **intensity:** multiplies its brightness.
* **background:** whether it's seen behind the scene (otherwise the editor's sky); **blur**
  softens it. The viewport's **Sky** toggle hides it too, while it keeps lighting.

## Cameras

A **Camera** entity is what renders and videos look through: it looks along its -Z axis,
with a vertical **field of view** in degrees and **near** / **far** clipping distances. Only
the first enabled camera is used.

* **Numpad 0:** look through the camera. Orbiting, panning or zooming leaves it.
* **Ctrl+Alt+Numpad 0:** move the camera to the current view (adds one if there's none).
* While looking through it, the area outside the render's aspect ratio is darkened.

A **Post Process** component on the camera adds effects to its image: depth of field,
bloom, antialiasing (FXAA), chromatic aberration, vignette and film grain. Effects that are
off cost nothing.

## Saving

Scenes are saved as `.lune` files (**Ctrl+S**): readable JSON, with paths relative to the
scene's folder, so a folder with its scene, meshes and images can be moved or shared as a
whole. The [Scene file format](../scene-format.md) describes it.
