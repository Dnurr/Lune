# Houdini and Blender

Lune reads and writes the two formats VFX pipelines exchange: **OpenVDB** for volumes and
**Alembic** for animated geometry and cameras. Both go through `pipeline/lune_pipeline.dll`
next to `Lune.exe`; without it the menu entries are greyed out, with the reason in their
tooltip.

## Importing

### OpenVDB sequences (smoke, fire)

File > Import OpenVDB, or drop a `.vdb` on the viewport. Lune makes a **Fluid Volume** in
**file** mode that plays the sequence instead of simulating:

* Pick any file of the sequence: the digits before `.vdb` are the frame number
  (`pyro.0001.vdb`, `pyro.0002.vdb`, ...). **frame offset** shifts which file a frame reads.
* The smoke is the `density` grid (else the first fog volume or float grid); the heat that
  drives emission is `temperature`, `heat` or `flame`.
* The file's own resolution is kept, up to 512 voxels along its longest side: a Pyro
  simulation with an upres comes in with all its detail.
* The grid stays where the other application had it; move the entity to move it.
* Files are read in the background, a few frames ahead, so playback doesn't wait on the disk.

From Houdini: put a **File Cache** at the end of the Pyro chain with a `.vdb` file name, save
it to disk, then import any of the files in Lune.

### Alembic archives (meshes, cameras)

File > Import Alembic, or drop an `.abc` on the viewport. Every mesh and camera of the
archive becomes an entity that **follows its object in the file** frame by frame: its
transform, its shape when it deforms, a camera's lens. The file stays the source: export it
again from Houdini or Blender and the scene shows the new version.

* Timeline frame 1 reads the archive at 0 seconds, as Houdini writes it; **frame offset**
  in the entity's Alembic component shifts it.
* Normals and UVs come from the file (smooth normals are made when it has none).
* Not read yet: materials (every mesh gets the default one), curves and points.

## Exporting

File > Export:

* **Fluids as OpenVDB:** every Fluid Volume, one file per frame (`Smoke.0001.vdb`, ...), with
  the `density`, `temperature` and `vel` grids, ready for Houdini's or Blender's volume
  import.
* **Liquid and Meshes as Alembic:** one `.abc` with the scene camera (transform and lens), the
  liquid surface at every frame and every visible mesh with its animation.

The export simulates the timeline from its start, exactly as the editor would, so what you
get is what Lune shows. From the command line:

```bat
Lune.exe --export-sim scene.lune --vdb folder --abc file.abc --frames 1-120
```

### Frame numbers in Blender

Lune and Houdini put frame 1 at 0 seconds. Blender reads Alembic times at its own scene frame
rate: set it to Lune's first, then Lune's frame f is Blender's frame f - 1.
