#pragma once

#include <QStringList>

// Rendering from the command line, without the editor window:
//
//   Lune.exe --render scene.lune [image.png | image.pfm]
//   Lune.exe --export-mitsuba scene.lune folder
//   Lune.exe --export-sim scene.lune [--vdb folder] [--abc file.abc] [--frames first-last]
//
// The scene's final image (what F4 writes) at the frame saved with the scene: from its scene
// camera (the saved viewport camera without one), at the size of its Render Settings (1920 x
// 1080 when they follow the viewport), with its exposure, tonemapper and the viewport's Sky
// and Post toggles. Without a file name it goes where F4 would put it.
//
// A .pfm file gets the linear radiance instead (float, no exposure, tonemapping or effects:
// for comparisons with a path tracer), and stdout gets "frame_ms <ms>", the average time of a
// frame (30 frames, each waited for), and "gpu_ms <ms>", the GPU's part (where the backend has
// timestamps). Traced (--samples, or a scene saved in Traced): "traced_samples",
// "traced_sampling_ms" (the samples, GPU waited for) and "traced_denoise_ms" (when denoised;
// the first denoise of a process also starts OIDN's device) instead (tools/compare_houdini.py).
// --size WxH renders at that size instead of the Render Settings'.
//
// A render farm (several GPUs, in one machine or several: tools/render_farm.py) adds:
//   --gpu N              render on GPU N of --list-gpus (GpuSelect: the device, the ray query
//                        device and the denoiser on that card)
//   --frames first-last  those frames as PNGs into a folder (the second argument; without it, a
//                        new version folder's "frames", as F5), in one session, each file
//                        printed as it's written
//   --sample-offset K    a traced .pfm of samples K .. K+N-1 (--samples N): one share of an image
//                        whose samples are split between GPUs, merged by the farm
//
// `args`: what follows "--render". Returns the process exit code (0: written).
int renderFromCommandLine(const QStringList &args);

// "Lune.exe --list-gpus": the GPUs --gpu can pick, one per line ("0: NVIDIA ... (12.0 GB)").
int listGpusFromCommandLine();

// The scene as a Mitsuba 3 scene in `folder` (MitsubaExport), from the camera and at the size
// --render uses. `args`: what follows "--export-mitsuba".
int exportMitsubaFromCommandLine(const QStringList &args);

// The scene's simulations (SimExport): every fluid volume as OpenVDB files into the --vdb
// folder (one per volume per frame), the liquid and the meshes as one Alembic --abc file, over
// the timeline or --frames. Prints the files written. `args`: what follows "--export-sim".
int exportSimulationFromCommandLine(const QStringList &args);
