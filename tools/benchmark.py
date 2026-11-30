"""Lune's benchmark: the traced render's cost per sample on fixed scenes.

    python tools/benchmark.py [--cases tools/benchmarks.json] [--only name,...] [--runs 2] [--json out.json]

Each case of tools/benchmarks.json is a demo scene at a fixed size and sample count, rendered
traced without denoising (Lune.exe --render out.pfm --samples N --size WxH --no-denoise); its
overrides change the scene's saved state for the run only (a copy next to the scene, removed
afterwards, so relative paths still resolve). The time is Lune's own `traced_sampling_ms`: the
samples on the GPU, waited for, without the start-up or the simulation catching up to the frame.
Each case runs --runs times and keeps the fastest.

Prints a table (milliseconds per sample and per frame) with the GPU, the commit and whether a
scene has changes not committed (then the numbers aren't the committed scene's). Run it before
and after a change that could cost time and compare the tables (CONTRIBUTING.md).
"""

import argparse
import datetime
import json
import os
import re
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def git(*args):
    try:
        return subprocess.run(['git', *args], cwd=ROOT, capture_output=True, text=True, check=False).stdout.strip()
    except OSError:
        return ''


def gpu_names():
    """The display adapters' names (Windows), for the report."""
    try:
        out = subprocess.run(['powershell', '-NoProfile', '-Command',
                              '(Get-CimInstance Win32_VideoController).Name'],
                             capture_output=True, text=True, timeout=30).stdout
        return [l.strip() for l in out.splitlines() if l.strip()]
    except (OSError, subprocess.TimeoutExpired):
        return []


def apply_overrides(scene, overrides):
    """The scene's JSON with the case's overrides set (KeyError when a path doesn't exist)."""
    for path, value in (overrides or {}).items():
        if path.startswith('editor.'):
            keys = path.split('.')[1:]
            node = scene.setdefault('editor', {})
            for k in keys[:-1]:
                node = node.setdefault(k, {})
            node[keys[-1]] = value
        elif path.startswith('entity:'):
            name, component, prop = path[len('entity:'):].split('/', 2)
            matches = [e for e in scene.get('entities', []) if e.get('name') == name]
            if not matches:
                raise KeyError(f'no entity named "{name}"')
            components = matches[0].get('components', {})
            if component not in components:
                raise KeyError(f'"{name}" has no {component} component')
            components[component][prop] = value
        else:
            raise KeyError(f'override "{path}": use editor.<path> or entity:<name>/<component>/<property>')
    return scene


def run_case(lune, case, size, out_dir):
    """One render of a case: (samples, sampling ms)."""
    scene_path = os.path.join(ROOT, case['scene'])
    scene = json.load(open(scene_path, encoding='utf-8'))
    apply_overrides(scene, case.get('overrides'))
    folder = os.path.dirname(scene_path)
    fd, tmp = tempfile.mkstemp(prefix='.benchmark_', suffix='.lune', dir=folder)
    try:
        with os.fdopen(fd, 'w', encoding='utf-8') as f:
            json.dump(scene, f, indent=4)
        image = os.path.join(out_dir, case['name'] + '.pfm')
        cmd = [lune, '--render', tmp, image, '--samples', str(case['samples']), '--size', size, '--no-denoise']
        p = subprocess.run(cmd, capture_output=True, text=True)
        if p.returncode != 0:
            sys.exit(f'{case["name"]}: Lune failed ({p.returncode}):\n{p.stderr or p.stdout}')
        times = dict(re.findall(r'^(traced_\w+) ([0-9.]+)$', p.stdout, re.M))
        if 'traced_sampling_ms' not in times:
            sys.exit(f'{case["name"]}: Lune printed no traced times (a build older than this script?)')
        return int(float(times.get('traced_samples', case['samples']))), float(times['traced_sampling_ms'])
    finally:
        os.remove(tmp)


def main():
    p = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    p.add_argument('--cases', default=os.path.join(ROOT, 'tools', 'benchmarks.json'))
    p.add_argument('--only', help='comma-separated case names')
    p.add_argument('--runs', type=int, default=2, help='renders per case, the fastest kept (default 2)')
    p.add_argument('--lune', default=os.path.join(ROOT, 'build', 'Lune.exe'))
    p.add_argument('--json', help='also write the results to this file')
    args = p.parse_args()

    if not os.path.exists(args.lune):
        sys.exit(f'No {args.lune}: build Lune first (run.bat or cmake --build build).')
    spec = json.load(open(args.cases, encoding='utf-8'))
    size = spec.get('size', '1280x720')
    cases = spec['cases']
    if args.only:
        wanted = set(args.only.split(','))
        cases = [c for c in cases if c['name'] in wanted]
        if not cases:
            sys.exit(f'No case named {args.only}.')

    commit = git('rev-parse', '--short', 'HEAD') or '?'
    gpus = gpu_names()
    print(f'Lune {commit}, {size}, traced, no denoise, fastest of {args.runs}')
    print(f'GPU: {", ".join(gpus) if gpus else "unknown"}')
    print()
    print(f'{"case":<18} {"samples":>7} {"ms/sample":>10} {"ms":>9}  scene')
    results = []
    with tempfile.TemporaryDirectory() as out_dir:
        for case in cases:
            best = None
            for _ in range(max(1, args.runs)):
                n, ms = run_case(args.lune, case, size, out_dir)
                best = ms if best is None else min(best, ms)
            modified = bool(git('status', '--porcelain', '--', case['scene']))
            per = best / n
            note = case['scene'] + ('  (uncommitted changes)' if modified else '')
            print(f'{case["name"]:<18} {n:>7} {per:>10.3f} {best:>9.1f}  {note}')
            results.append({'name': case['name'], 'scene': case['scene'], 'samples': n, 'ms': best,
                            'ms_per_sample': per, 'scene_modified': modified})
    if args.json:
        json.dump({'date': datetime.datetime.now().isoformat(timespec='seconds'), 'commit': commit,
                   'gpu': gpus, 'size': size, 'runs': args.runs, 'results': results},
                  open(args.json, 'w', encoding='utf-8'), indent=2)


if __name__ == '__main__':
    main()
