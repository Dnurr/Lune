"""Lune against Houdini (Karma): is it the same image, and who gets there first.

    tools/mitsuba/.venv/Scripts/python tools/compare_houdini.py scene.lune --karma folder [options]

Two questions, answered separately (docs/rendering.md, "Comparison with Houdini"):

1. The same image? Each renderer's converged reference (many samples, no denoise, linear):
   Lune's rendered here (--ref-samples), Karma's read from <folder>/reference.exr. Their
   difference shows whether the two compute the same light (scene set up alike: camera from
   the Alembic export, VDB density scale = look.density, colors, environment, lights).
2. Who is faster at the same quality? Each renderer at increasing samples, timed, its error
   measured against its OWN reference (that's its noise, not the look difference of 1): the
   error over time of both, one curve each. Samples aren't comparable between renderers, the
   time to reach a given error is.

Lune is rendered here (Lune.exe --render out.pfm --samples N --size WxH): the time is the
samples' (GPU, waited for), plus the denoise with --denoise (whose first run in a process also
starts OIDN's device: it's in the time, as a render would pay it once). Without --denoise, both
renderers raw: the fairest comparison of the integrators.

Karma's images go into <folder>: reference.exr and the series, any names, with their render
times in <folder>/times.json:

    { "karma_016.exr": { "samples": 16, "seconds": 3.1 },
      "karma_064.exr": { "samples": 64, "seconds": 11.8 } }

(Karma's render time: the Render Stats of the render, or the clock; the same resolution as
--size, Karma's denoiser off unless --denoise.) The EXRs' metadata entries with "time" in their
name are printed, in case Karma recorded its time there.

Writes into --out (default: <scene folder>/compare_houdini/<scene name>):
    references.png      Lune's and Karma's references through the scene's tonemapper, and
                        their difference (luminance, false color)
    error_vs_time.png   relative MSE against each one's own reference, over time
    report.json         the numbers
    lune/               Lune's renders (.pfm) and their times, reused by later runs (--redo)
"""

import argparse
import json
import os
import re
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from compare_mitsuba import ROOT, display, luminance, read_pfm, run_lune, save_png  # noqa: E402

TRIM = 0.001  # the share of pixels with the largest errors left out (a light's highlights)


def trimmed_mean(per_pixel):
    v = np.sort(per_pixel.ravel())
    keep = max(1, int(round(len(v) * (1.0 - TRIM))))
    return float(v[:keep].mean())


def errors(image, ref):
    """Linear RGB against a reference: RMSE and relative MSE (squared error over ref^2 + 0.01),
    both without the 0.1% largest pixel errors."""
    d = image - ref
    se = (d * d).mean(axis=-1)
    rel = ((d * d) / (ref * ref + 0.01)).mean(axis=-1)
    return {'rmse': float(np.sqrt(trimmed_mean(se))), 'relmse': trimmed_mean(rel)}


def read_exr(path):
    """An EXR's RGB as float32 (rows from the top), and its metadata entries about time."""
    import mitsuba as mi
    if not mi.variant():
        mi.set_variant('scalar_rgb')
    bitmap = mi.Bitmap(path)
    times = {}
    meta = bitmap.metadata()
    for key in (meta.keys() if hasattr(meta, 'keys') else meta.property_names()):
        if 'time' in key.lower():
            times[key] = str(meta[key])
    rgb = np.array(bitmap.convert(mi.Bitmap.PixelFormat.RGB, mi.Struct.Type.Float32, srgb_gamma=False))
    return np.ascontiguousarray(rgb[..., :3].astype(np.float32)), times


def lune_render(args, scene, size, samples, denoise, path, cache):
    """Lune at `samples`: the image and its time (ms), reused from the cache when there."""
    key = f'{os.path.basename(path)}|{size}|{samples}|{denoise}'
    if not args.redo and key in cache and os.path.exists(path):
        return read_pfm(path), cache[key]
    flags = ['--render', scene, path, '--samples', str(samples), '--size', size]
    if not denoise:
        flags.append('--no-denoise')
    stdout = run_lune(args.lune, flags, f'render {samples} samples')
    times = {l.split()[0]: float(l.split()[1]) for l in stdout.splitlines()
             if re.match(r'^traced_\w+ [0-9.]+$', l.strip())}
    if 'traced_sampling_ms' not in times:
        sys.exit('Lune printed no traced times: is this Lune build older than the script?')
    ms = times['traced_sampling_ms'] + (times.get('traced_denoise_ms', 0.0) if denoise else 0.0)
    cache[key] = ms
    return read_pfm(path), ms


def main():
    p = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    p.add_argument('scene', help='a .lune scene (the frame saved with it)')
    p.add_argument('--karma', required=True, help='folder with reference.exr, the series EXRs and times.json')
    p.add_argument('--size', default='1280x720', help="image size, as Karma's (default 1280x720, Apprentice's most)")
    p.add_argument('--samples', default='16,32,64,128,256', help="Lune's series (default 16,32,64,128,256)")
    p.add_argument('--ref-samples', type=int, default=4096, help="Lune's reference (default 4096, no denoise)")
    p.add_argument('--denoise', action='store_true', help="Lune's series denoised (Karma's should be too)")
    p.add_argument('--lune', default=os.path.join(ROOT, 'build', 'Lune.exe'), help='Lune executable')
    p.add_argument('--out', help='output folder (default: <scene folder>/compare_houdini/<scene name>)')
    p.add_argument('--redo', action='store_true', help="render Lune's images again instead of reusing them")
    args = p.parse_args()

    scene = os.path.abspath(args.scene)
    name = os.path.splitext(os.path.basename(scene))[0]
    out = os.path.abspath(args.out or os.path.join(os.path.dirname(scene), 'compare_houdini', name))
    lune_dir = os.path.join(out, 'lune')
    os.makedirs(lune_dir, exist_ok=True)
    state = json.load(open(scene, encoding='utf-8')).get('editor', {})
    exposure = float(state.get('display', {}).get('exposure', 0.0))
    tonemapper = state.get('display', {}).get('tonemapper', 'none')
    cache_path = os.path.join(lune_dir, 'times.json')
    cache = json.load(open(cache_path)) if os.path.exists(cache_path) else {}

    # --- Karma ---
    karma = os.path.abspath(args.karma)
    ref_path = os.path.join(karma, 'reference.exr')
    if not os.path.exists(ref_path):
        sys.exit(f'No {ref_path}: Karma\'s converged render (many samples, no denoise).')
    karma_ref, meta = read_exr(ref_path)
    if meta:
        print(f'Karma reference metadata: {meta}')
    times_path = os.path.join(karma, 'times.json')
    karma_times = json.load(open(times_path)) if os.path.exists(times_path) else {}
    w, h = (int(v) for v in args.size.split('x'))
    if karma_ref.shape[:2] != (h, w):
        sys.exit(f'Karma\'s reference is {karma_ref.shape[1]}x{karma_ref.shape[0]}, --size is {args.size}.')

    # --- Lune's reference ---
    print(f'Lune: reference, {args.ref_samples} samples')
    lune_ref, lune_ref_ms = lune_render(args, scene, args.size, args.ref_samples, False,
                                        os.path.join(lune_dir, f'reference_{args.ref_samples}.pfm'), cache)
    json.dump(cache, open(cache_path, 'w'), indent=2)
    print(f'  {lune_ref_ms / 1000:.1f} s')

    # --- 1. The same image? ---
    look = errors(lune_ref, karma_ref)
    print(f'References: Lune against Karma, RMSE {look["rmse"]:.4f}, relative MSE {look["relmse"]:.4f}')
    lum_l, lum_k = luminance(lune_ref), luminance(karma_ref)
    print(f'  mean luminance: Lune {lum_l.mean():.4f}, Karma {lum_k.mean():.4f} '
          f'(ratio {lum_l.mean() / max(lum_k.mean(), 1e-9):.3f})')

    # --- 2. Error over time ---
    lune_series = []
    for n in (int(v) for v in args.samples.split(',')):
        img, ms = lune_render(args, scene, args.size, n, args.denoise,
                              os.path.join(lune_dir, f'lune_{n:05d}{"_dn" if args.denoise else ""}.pfm'), cache)
        json.dump(cache, open(cache_path, 'w'), indent=2)
        e = errors(img, lune_ref)
        lune_series.append({'samples': n, 'seconds': ms / 1000.0, **e})
        print(f'  Lune  {n:5d} samples  {ms / 1000:8.2f} s  relMSE {e["relmse"]:.5f}')

    karma_series = []
    for file, info in sorted(karma_times.items(), key=lambda kv: kv[1].get('seconds', 0.0)):
        path = os.path.join(karma, file)
        if os.path.basename(path) == 'reference.exr' or not os.path.exists(path):
            if not os.path.exists(path):
                print(f'  Karma {file}: missing, skipped')
            continue
        img, meta = read_exr(path)
        if img.shape != karma_ref.shape:
            sys.exit(f'{file} is {img.shape[1]}x{img.shape[0]}, the reference {karma_ref.shape[1]}x{karma_ref.shape[0]}.')
        e = errors(img, karma_ref)
        karma_series.append({'file': file, 'samples': info.get('samples'), 'seconds': float(info['seconds']), **e})
        print(f'  Karma {str(info.get("samples", "?")):>5} samples  {float(info["seconds"]):8.2f} s  '
              f'relMSE {e["relmse"]:.5f}' + (f'  (metadata {meta})' if meta else ''))
    if not karma_series:
        print(f'  Karma: no series (list the EXRs and their times in {times_path})')

    # --- Images ---
    import matplotlib
    matplotlib.use('Agg')
    import matplotlib.pyplot as plt
    lune_shown = display(lune_ref, exposure, tonemapper)
    karma_shown = display(karma_ref, exposure, tonemapper)
    save_png(os.path.join(out, 'lune_reference.png'), lune_shown)
    save_png(os.path.join(out, 'karma_reference.png'), karma_shown)
    diff = np.abs(lum_l - lum_k)
    vmax = max(1e-6, float(np.percentile(diff, 99.5)))
    fig, axes = plt.subplots(1, 3, figsize=(18, 18 * h / w / 3 + 1.2))
    for ax, img, title in ((axes[0], lune_shown, f'Lune, {args.ref_samples} samples'),
                           (axes[1], karma_shown, 'Karma, reference.exr')):
        ax.imshow(np.clip(img, 0, 1))
        ax.set_title(title)
        ax.axis('off')
    im = axes[2].imshow(diff, cmap='magma', vmin=0.0, vmax=vmax)
    axes[2].set_title(f'|difference|, luminance  (relMSE {look["relmse"]:.4f})')
    axes[2].axis('off')
    fig.colorbar(im, ax=axes[2], fraction=0.03)
    fig.tight_layout()
    fig.savefig(os.path.join(out, 'references.png'), dpi=110)
    plt.close(fig)

    fig, ax = plt.subplots(figsize=(7, 5))
    for series, label, color in ((lune_series, 'Lune', 'C3'), (karma_series, 'Karma', 'C0')):
        if not series:
            continue
        ax.loglog([s['seconds'] for s in series], [s['relmse'] for s in series], 'o-', color=color, label=label)
        for s in series:
            ax.annotate(str(s['samples']), (s['seconds'], s['relmse']), textcoords='offset points',
                        xytext=(4, 4), fontsize=8, color=color)
    ax.set_xlabel('render time (s)')
    ax.set_ylabel("relative MSE against the renderer's own reference")
    ax.set_title(f'{name}, {args.size}' + (', denoised' if args.denoise else ', raw'))
    ax.grid(True, which='both', alpha=0.3)
    ax.legend()
    fig.tight_layout()
    fig.savefig(os.path.join(out, 'error_vs_time.png'), dpi=110)
    plt.close(fig)

    report = {
        'scene': scene,
        'size': [w, h],
        'tonemapper': tonemapper,
        'exposure': exposure,
        'denoise': args.denoise,
        'references': {'lune_samples': args.ref_samples, 'lune_seconds': lune_ref_ms / 1000.0, **look,
                       'mean_luminance_lune': float(lum_l.mean()), 'mean_luminance_karma': float(lum_k.mean())},
        'lune': lune_series,
        'karma': karma_series,
    }
    json.dump(report, open(os.path.join(out, 'report.json'), 'w'), indent=2)
    print(out)


if __name__ == '__main__':
    main()
