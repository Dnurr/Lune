"""Lune against Mitsuba 3: the same frame rendered by both, the difference and the error/time.

    tools/mitsuba/.venv/Scripts/python tools/compare_mitsuba.py scene.lune [options]

1. Lune exports the scene for Mitsuba (Lune.exe --export-mitsuba) and renders its linear
   radiance (Lune.exe --render out.pfm), printing its frame time.
2. Mitsuba renders the reference (a spectral variant; on the GPU when it can). Mitsuba's
   dielectric has no spectral ior, so dispersive glass is rendered in wavelength bands: each band
   a render whose sensor sees only that band and whose glass has the ior of the band's middle
   (Cauchy, as mesh.frag); the bands add up to the image.
3. Mitsuba renders again at fewer samples per pixel, timed: its error (relative MSE)
   against the reference over time, next to Lune's error and the GPU time of its frame.

Writes into --out (default: <scene folder>/compare/<scene name>):
    lune.png, mitsuba.png     both through the scene's tonemapper and exposure
    difference.png            |Lune - Mitsuba| (luminance, linear), false color
    compare.png               the three side by side
    error_vs_time.png         Mitsuba's error against the time it took, Lune's as a point
    report.json               the numbers
    lune.pfm, mitsuba.exr     the linear images; mitsuba/ the exported scene

Errors are on linear radiance, over the pixels the Mitsuba render covers (with the environment
hidden, Lune shows the editor sky there instead): RMSE and relative MSE (squared error over
reference^2 + 0.01) without the 0.1% of pixels with the largest errors (a point light's
highlight on glass can be thousands of times brighter than the rest and would be the whole
error: rmse_all keeps them), and the mean absolute error of the displayed (tonemapped, sRGB)
images.
"""

import argparse
import json
import os
import subprocess
import sys
import time

import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


# --- Images -------------------------------------------------------------------------------------

def read_pfm(path):
    with open(path, 'rb') as f:
        kind = f.readline().strip()
        if kind not in (b'PF', b'Pf'):
            raise ValueError(f'{path}: not a PFM file')
        width, height = map(int, f.readline().split())
        scale = float(f.readline())
        data = np.fromfile(f, dtype='<f4' if scale < 0 else '>f4')
    channels = 3 if kind == b'PF' else 1
    image = data.reshape(height, width, channels)[::-1]  # rows from the bottom
    return np.ascontiguousarray(image.astype(np.float32))


def luminance(rgb):
    return rgb[..., 0] * 0.2126 + rgb[..., 1] * 0.7152 + rgb[..., 2] * 0.0722


# display.frag's operators. GLSL's mat3(...) takes columns: v * M (ACES) is M^T applied, M * v
# (AgX) is the sum of the columns weighted by v.
def _aces(c):
    in_m = np.array([[0.59719, 0.35458, 0.04823], [0.07600, 0.90834, 0.01566], [0.02840, 0.13383, 0.83777]])
    out_m = np.array([[1.60475, -0.53108, -0.07367], [-0.10208, 1.10813, -0.00605], [-0.00327, -0.07276, 1.07602]])
    c = c @ in_m.T
    a = c * (c + 0.0245786) - 0.000090537
    b = c * (0.983729 * c + 0.4329510) + 0.238081
    return np.clip((a / b) @ out_m.T, 0.0, 1.0)


def _agx(c):
    agx_mat = np.array([[0.842479062253094, 0.0423282422610123, 0.0423756549057051],
                        [0.0784335999999992, 0.878468636469772, 0.0784336],
                        [0.0792237451477643, 0.0791661274605434, 0.879142973793104]])
    agx_inv = np.array([[1.19687900512017, -0.0528968517574562, -0.0529716355144438],
                        [-0.0980208811401368, 1.15190312990417, -0.0980434501171241],
                        [-0.0990297440797205, -0.0989611768448433, 1.15107367264116]])
    min_ev, max_ev = -12.47393, 4.026069
    c = c @ agx_mat
    c = np.clip(np.log2(np.maximum(c, 1e-10)), min_ev, max_ev)
    c = (c - min_ev) / (max_ev - min_ev)
    x2 = c * c
    x4 = x2 * x2
    c = 15.5 * x4 * x2 - 40.14 * x4 * c + 31.96 * x4 - 6.868 * x2 * c + 0.4298 * x2 + 0.1191 * c - 0.00232
    c = c @ agx_inv
    return np.power(np.maximum(c, 0.0), 2.2)


def display(rgb, exposure, tonemapper):
    c = np.maximum(rgb, 0.0) * 2.0 ** exposure
    if tonemapper == 'reinhard':
        c = c / (1.0 + c)
    elif tonemapper == 'aces':
        c = _aces(c)
    elif tonemapper == 'agx':
        c = _agx(c)
    c = np.clip(c, 0.0, 1.0)
    return np.where(c <= 0.0031308, c * 12.92, 1.055 * np.power(c, 1.0 / 2.4) - 0.055)


def save_png(path, srgb):
    import matplotlib.pyplot as plt
    plt.imsave(path, np.clip(srgb, 0.0, 1.0))


# --- Lune ---------------------------------------------------------------------------------------

def run_lune(lune, args, what):
    result = subprocess.run([lune] + args, capture_output=True, text=True)
    for line in result.stderr.splitlines():
        print(f'  Lune: {line}')
    if result.returncode != 0:
        sys.exit(f'Lune failed to {what} (exit code {result.returncode}).')
    return result.stdout


# --- Mitsuba ------------------------------------------------------------------------------------

def pick_variant(mi, wanted):
    for v in ([wanted] if wanted else ['cuda_ad_spectral', 'llvm_ad_spectral', 'scalar_spectral']):
        try:
            mi.set_variant(v)
            return v
        except Exception:
            continue
    sys.exit('No spectral Mitsuba variant could be set.')


class MitsubaScene:
    """The exported scene: one Mitsuba scene, or one per wavelength band with dispersion."""

    def __init__(self, mi, folder, bands):
        self.mi = mi
        info = json.load(open(os.path.join(folder, 'lune_mitsuba.json')))
        self.info = info
        xml = os.path.join(folder, 'scene.xml')
        dispersive = info.get('dispersive', [])
        if not dispersive:
            self.scenes = [mi.load_file(xml)]
            self.bands = []
            return
        lo, hi = 360.0, 830.0
        edges = np.linspace(lo, hi, bands + 1)
        self.bands = list(zip(edges[:-1], edges[1:]))
        self.scenes = []
        for a, b in self.bands:
            lam = 0.5 * (a + b) * 1e-3
            params = {'wmin': str(a), 'wmax': str(b)}
            for d in dispersive:
                params[d['parameter']] = str(d['a'] + d['b'] / (lam * lam))
            self.scenes.append(mi.load_file(xml, **params))

    def render(self, spp, seed=0):
        """RGBA (alpha in the last channel) and the seconds it took (kernels already compiled)."""
        dr = __import__('drjit')
        per = max(1, spp // len(self.scenes))
        start = time.perf_counter()
        total = None
        for i, scene in enumerate(self.scenes):
            img = self.mi.render(scene, spp=per, seed=seed * 1000 + i)
            dr.eval(img)
            dr.sync_thread()
            arr = np.array(img)
            total = arr if total is None else total + arr
        seconds = time.perf_counter() - start
        if len(self.scenes) > 1:
            total[..., 3] /= len(self.scenes)  # coverage, not a sum
        return total, seconds


# --- Comparison ---------------------------------------------------------------------------------

TRIM = 0.001  # the share of pixels with the largest errors left out (highlights of point lights)


def _trimmed_mean(per_pixel):
    """Mean without the TRIM largest values: a few pixels with huge radiance (a light's highlight
    on glass, thousands of times brighter than the rest) would otherwise be the whole error."""
    v = np.sort(per_pixel)
    keep = max(1, int(round(len(v) * (1.0 - TRIM))))
    return float(v[:keep].mean())


def errors(lune, ref, mask, exposure, tonemapper):
    d = (lune - ref)[mask]
    r = ref[mask]
    se = (d * d).mean(axis=-1)
    rel = ((d * d) / (r * r + 0.01)).mean(axis=-1)
    shown = np.abs(display(lune, exposure, tonemapper) - display(ref, exposure, tonemapper))[mask]
    return {
        'rmse': float(np.sqrt(_trimmed_mean(se))),
        'relmse': _trimmed_mean(rel),
        'rmse_all': float(np.sqrt(se.mean())),
        'display_mae': float(shown.mean()),
    }


def main():
    p = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    p.add_argument('scene', help='a .lune scene')
    p.add_argument('--out', help='output folder (default: <scene folder>/compare/<scene name>)')
    p.add_argument('--spp', type=int, default=1024, help='samples per pixel of the reference (default 1024)')
    p.add_argument('--bands', type=int, default=16, help='wavelength bands for dispersive glass (default 16)')
    p.add_argument('--lune', default=os.path.join(ROOT, 'build', 'Lune.exe'), help='Lune executable')
    p.add_argument('--variant', help='Mitsuba variant (default: cuda_ad_spectral, else llvm, else scalar)')
    p.add_argument('--no-series', action='store_true', help="skip the error/time series")
    args = p.parse_args()

    scene_path = os.path.abspath(args.scene)
    name = os.path.splitext(os.path.basename(scene_path))[0]
    out = os.path.abspath(args.out or os.path.join(os.path.dirname(scene_path), 'compare', name))
    os.makedirs(out, exist_ok=True)
    state = json.load(open(scene_path, encoding='utf-8')).get('editor', {})
    exposure = float(state.get('display', {}).get('exposure', 0.0))
    tonemapper = state.get('display', {}).get('tonemapper', 'none')

    print('Lune: export and render')
    folder = os.path.join(out, 'mitsuba')
    run_lune(args.lune, ['--export-mitsuba', scene_path, folder], 'export the scene')
    lune_pfm = os.path.join(out, 'lune.pfm')
    stdout = run_lune(args.lune, ['--render', scene_path, lune_pfm], 'render the scene')
    times = {l.split()[0]: float(l.split()[1]) for l in stdout.splitlines() if l.endswith(tuple('0123456789'))
             and l.split()[0] in ('frame_ms', 'gpu_ms')}
    frame_ms = times['frame_ms']
    lune_ms = times.get('gpu_ms', frame_ms)  # the GPU's time when the backend reports it
    lune = read_pfm(lune_pfm)
    print(f'  frame: {frame_ms:.3f} ms, GPU {times.get("gpu_ms", float("nan")):.3f} ms')

    import mitsuba as mi
    variant = pick_variant(mi, args.variant)
    print(f'Mitsuba {mi.__version__} ({variant}): loading')
    ms = MitsubaScene(mi, folder, args.bands)
    if ms.bands:
        print(f'  dispersive glass: {len(ms.bands)} wavelength bands')
    ms.render(len(ms.scenes))  # compiles the kernels

    print(f'Mitsuba: reference, {args.spp} spp')
    ref_rgba, ref_seconds = ms.render(args.spp, seed=1)
    ref = ref_rgba[..., :3]
    background = ms.info.get('background', False)
    mask = np.ones(ref.shape[:2], bool) if background else ref_rgba[..., 3] > 0.5
    print(f'  {ref_seconds:.2f} s')
    mi.Bitmap(ref_rgba).write(os.path.join(out, 'mitsuba.exr'))

    if lune.shape != ref.shape:
        sys.exit(f'Image sizes differ: Lune {lune.shape}, Mitsuba {ref.shape}.')
    lune_err = errors(lune, ref, mask, exposure, tonemapper)

    series = []
    if not args.no_series:
        print('Mitsuba: error over time')
        spp = max(1, len(ms.scenes))
        while spp <= args.spp // 4:
            img, seconds = ms.render(spp, seed=2 + len(series))
            e = errors(img[..., :3], ref, mask, exposure, tonemapper)
            series.append({'spp': spp, 'seconds': seconds, **e})
            print(f'  {spp:5d} spp  {seconds * 1000:9.1f} ms  relMSE {e["relmse"]:.4f}')
            spp *= 2

    # --- Images ---
    import matplotlib
    matplotlib.use('Agg')
    import matplotlib.pyplot as plt
    lune_shown = display(lune, exposure, tonemapper)
    ref_shown = display(ref, exposure, tonemapper)
    save_png(os.path.join(out, 'lune.png'), lune_shown)
    save_png(os.path.join(out, 'mitsuba.png'), ref_shown)
    diff = np.abs(luminance(lune) - luminance(ref)) * mask
    vmax = max(1e-6, float(np.percentile(diff[mask], 99.5))) if mask.any() else 1.0
    plt.imsave(os.path.join(out, 'difference.png'), diff, cmap='magma', vmin=0.0, vmax=vmax)

    h, w = ref.shape[:2]
    fig, axes = plt.subplots(1, 3, figsize=(18, 18 * h / w / 3 + 1.2))
    for ax, img, title in ((axes[0], lune_shown, f'Lune  {lune_ms:.2f} ms GPU'),
                           (axes[1], ref_shown, f'Mitsuba {args.spp} spp  {ref_seconds:.1f} s')):
        ax.imshow(np.clip(img, 0, 1))
        ax.set_title(title)
        ax.axis('off')
    im = axes[2].imshow(diff, cmap='magma', vmin=0.0, vmax=vmax)
    axes[2].set_title(f'|difference|, luminance  (relMSE {lune_err["relmse"]:.4f})')
    axes[2].axis('off')
    fig.colorbar(im, ax=axes[2], fraction=0.03)
    fig.tight_layout()
    fig.savefig(os.path.join(out, 'compare.png'), dpi=110)
    plt.close(fig)

    if series:
        fig, ax = plt.subplots(figsize=(7, 5))
        ax.loglog([s['seconds'] * 1000 for s in series], [s['relmse'] for s in series], 'o-', label='Mitsuba')
        for s in series:
            ax.annotate(f'{s["spp"]}', (s['seconds'] * 1000, s['relmse']), textcoords='offset points',
                        xytext=(4, 4), fontsize=8)
        ax.loglog([lune_ms], [lune_err['relmse']], 's', color='C3', markersize=9, label='Lune')
        ax.axhline(lune_err['relmse'], color='C3', lw=0.8, ls='--')
        ax.set_xlabel('time (ms; Lune: GPU time of a frame)')
        ax.set_ylabel(f'relative MSE against Mitsuba {args.spp} spp (0.1% outliers out)')
        ax.set_title(name)
        ax.grid(True, which='both', alpha=0.3)
        ax.legend()
        fig.tight_layout()
        fig.savefig(os.path.join(out, 'error_vs_time.png'), dpi=110)
        plt.close(fig)

    report = {
        'scene': scene_path,
        'size': [w, h],
        'tonemapper': tonemapper,
        'exposure': exposure,
        'lune': {'frame_ms': frame_ms, 'gpu_ms': times.get('gpu_ms'), **lune_err},
        'mitsuba': {'variant': variant, 'version': mi.__version__, 'spp': args.spp, 'seconds': ref_seconds,
                    'bands': len(ms.bands)},
        'series': series,
        'masked_background': not background,
        'export_warnings': ms.info.get('warnings', []),
    }
    json.dump(report, open(os.path.join(out, 'report.json'), 'w'), indent=2)
    print(f'Lune: RMSE {lune_err["rmse"]:.4f}, relative MSE {lune_err["relmse"]:.4f}, '
          f'displayed MAE {lune_err["display_mae"]:.4f}')
    print(out)


if __name__ == '__main__':
    main()
