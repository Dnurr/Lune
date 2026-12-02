"""A small render farm for Lune: several GPUs, in one machine or several, share one render.

    python tools/render_farm.py frames scene.lune --job JOB --frames 1-120 [--gpus 0,1]
    python tools/render_farm.py image  scene.lune --job JOB --samples 1024 [--gpus 0,1]
    python tools/render_farm.py join   JOB [--gpus 0] [--lune PATH] [--scene PATH]
    python tools/render_farm.py status JOB

Two ways to split the work (docs/rendering.md, "Render farm"):

* frames: an animation, each GPU rendering chunks of frames (Lune.exe --render --frames a-b,
  PNGs as F5 writes them). The frames land in JOB/frames; when the last chunk is done, the MP4
  (with ffmpeg on the PATH) in JOB.
* image: one traced image, each GPU rendering a range of its samples (--sample-offset K
  --samples N --no-denoise, linear .pfm). The path tracer's samples are one low-discrepancy
  sequence, so the shares' average, weighed by their counts, is the image all the samples would
  have made on one GPU. When the last share is done: JOB/<scene>.pfm (merged), denoised with
  OIDN's oidnDenoise when it's found (JOB/<scene>_denoised.pfm), and a PNG preview (simple
  tonemapping: the scene's own look comes from Lune's renders, not from this preview).

The job folder is the whole protocol, so it can be a shared folder that every machine sees:
JOB/job.json says what to render; a worker claims a piece by creating JOB/claims/<piece>
(exclusive creation: one worker wins), renders it, writes JOB/done/<piece>; the worker that
finishes the last piece does the final step. Start the job on one machine (frames / image),
then `join` it from the others with their own GPUs; a slower GPU simply takes fewer pieces.

The scene and everything it uses (HDRs, textures, VDB and Alembic files) must be reachable from
every machine at the paths the scene holds: the same folders on each PC, or a shared drive with
the same letter. --scene in `join` points a machine to its own copy of the .lune.

If a worker dies mid-piece, its claim stays: `status` lists claims without a done file, and
deleting them gives the pieces back. Python 3.8+, standard library only (numpy speeds up the
merge when it's there).
"""

import argparse
import json
import math
import os
import shutil
import socket
import struct
import subprocess
import sys
import threading
import time
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_LUNE = ROOT / "build" / "Lune.exe"


# --- The job folder -------------------------------------------------------------------------------

def job_file(job: Path) -> Path:
    return job / "job.json"


def load_job(job: Path) -> dict:
    with open(job_file(job), encoding="utf-8") as f:
        return json.load(f)


def pieces(spec: dict) -> list:
    """The job's pieces, in the order workers take them: [{"name", ...}, ...]."""
    if spec["mode"] == "frames":
        first, last, chunk = spec["first"], spec["last"], spec["chunk"]
        return [{"name": f"frames_{a:05d}-{min(a + chunk - 1, last):05d}", "first": a, "last": min(a + chunk - 1, last)}
                for a in range(first, last + 1, chunk)]
    total, count = spec["samples"], spec["shares"]
    out, offset = [], 0
    for i in range(count):
        n = total // count + (1 if i < total % count else 0)
        if n > 0:
            out.append({"name": f"share_{offset:06d}_{n:06d}", "offset": offset, "samples": n})
        offset += n
    return out


def claim(job: Path, name: str, who: str) -> bool:
    """True if this worker got `name` (an exclusive create: works on shared folders too)."""
    path = job / "claims" / name
    try:
        fd = os.open(path, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
    except FileExistsError:
        return False
    with os.fdopen(fd, "w", encoding="utf-8") as f:
        f.write(f"{who} {time.strftime('%Y-%m-%d %H:%M:%S')}\n")
    return True


def release(job: Path, name: str) -> None:
    try:
        (job / "claims" / name).unlink()
    except FileNotFoundError:
        pass


def is_done(job: Path, name: str) -> bool:
    return (job / "done" / name).exists()


def mark_done(job: Path, name: str, who: str, seconds: float) -> None:
    (job / "done" / name).write_text(f"{who} {seconds:.1f} s\n", encoding="utf-8")


# --- Rendering a piece ----------------------------------------------------------------------------

def render_piece(spec: dict, piece: dict, job: Path, lune: Path, scene: Path, gpu: int, log) -> bool:
    args = [str(lune), "--render", str(scene)]
    if spec["mode"] == "frames":
        args += [str(job / "frames"), "--frames", f"{piece['first']}-{piece['last']}"]
        if spec.get("samples"):
            args += ["--samples", str(spec["samples"])]
    else:
        args += [str(job / "shares" / (piece["name"] + ".pfm")), "--samples", str(piece["samples"]),
                 "--sample-offset", str(piece["offset"]), "--no-denoise"]
        if spec.get("exact"):
            args += ["--exact"]
    if spec.get("size"):
        args += ["--size", spec["size"]]
    if gpu >= 0:
        args += ["--gpu", str(gpu)]
    result = subprocess.run(args, capture_output=True, text=True)
    if result.returncode != 0:
        log(f"failed {piece['name']} (exit {result.returncode}): {result.stderr.strip() or result.stdout.strip()}")
        return False
    return True


def worker(job: Path, lune: Path, scene: Path, gpu: int, log) -> None:
    spec = load_job(job)
    who = f"{socket.gethostname()}/gpu{gpu if gpu >= 0 else '-default'}"
    for piece in pieces(spec):
        name = piece["name"]
        if is_done(job, name) or not claim(job, name, who):
            continue
        start = time.monotonic()
        log(f"{who}: {name}...")
        if render_piece(spec, piece, job, lune, scene, gpu, lambda m: log(f"{who}: {m}")):
            seconds = time.monotonic() - start
            mark_done(job, name, who, seconds)
            log(f"{who}: {name} done in {seconds:.1f} s")
        else:
            release(job, name)  # another worker (or a later run) can try it again
            return
    finish(job, lune, log)


def run_workers(job: Path, lune: Path, scene: Path, gpus: list) -> None:
    lock = threading.Lock()

    def log(message: str) -> None:
        with lock:
            print(message, flush=True)

    threads = [threading.Thread(target=worker, args=(job, lune, scene, g, log)) for g in gpus]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    status(job)


# --- The final step -------------------------------------------------------------------------------

def finish(job: Path, lune: Path, log) -> None:
    """When every piece is done: the video, or the merged image. Once per job (its own claim)."""
    spec = load_job(job)
    if not all(is_done(job, p["name"]) for p in pieces(spec)):
        return
    if not claim(job, "finish", socket.gethostname()):
        return
    base = Path(spec["scene"]).stem
    if spec["mode"] == "frames":
        encode_video(job, spec, base, log)
    else:
        merge_image(job, spec, base, lune, log)


def encode_video(job: Path, spec: dict, base: str, log) -> None:
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        log("All frames done. Install ffmpeg (winget install ffmpeg) for the MP4.")
        return
    video = job / f"{base}.mp4"
    result = subprocess.run([ffmpeg, "-y", "-loglevel", "error", "-framerate", str(spec["fps"]),
                             "-start_number", str(spec["first"]), "-i", str(job / "frames" / f"{base}_frame%04d.png"),
                             "-frames:v", str(spec["last"] - spec["first"] + 1),
                             "-vf", "scale=trunc(iw/2)*2:trunc(ih/2)*2", "-c:v", "libx264", "-pix_fmt", "yuv420p",
                             "-crf", "18", str(video)], capture_output=True, text=True)
    log(f"Video: {video}" if result.returncode == 0 else f"ffmpeg failed: {result.stderr.strip()}")


def read_pfm(path: Path):
    with open(path, "rb") as f:
        data = f.read()
    header, offset = [], 0
    while len(header) < 3:  # "PF", "W H", scale: each on its line
        end = data.index(b"\n", offset)
        header.append(data[offset:end].decode("ascii").strip())
        offset = end + 1
    if header[0] != "PF":
        raise ValueError(f"{path}: not an RGB .pfm")
    width, height = map(int, header[1].split())
    if float(header[2]) >= 0:
        raise ValueError(f"{path}: big-endian .pfm")
    return width, height, data[offset:offset + width * height * 12]


def write_pfm(path: Path, width: int, height: int, floats: bytes) -> None:
    with open(path, "wb") as f:
        f.write(f"PF\n{width} {height}\n-1.0\n".encode("ascii"))
        f.write(floats)


def weighted_average(shares: list) -> bytes:
    """shares: [(samples, float bytes)]: the average of all their samples."""
    total = sum(n for n, _ in shares)
    try:
        import numpy as np
        acc = None
        for n, raw in shares:
            img = np.frombuffer(raw, dtype="<f4").astype(np.float64) * n
            acc = img if acc is None else acc + img
        return (acc / total).astype("<f4").tobytes()
    except ImportError:
        from array import array
        acc = None
        for n, raw in shares:
            img = array("f")
            img.frombytes(raw)
            if sys.byteorder != "little":
                img.byteswap()
            acc = [v * n for v in img] if acc is None else [a + v * n for a, v in zip(acc, img)]
        out = array("f", (a / total for a in acc))
        if sys.byteorder != "little":
            out.byteswap()
        return out.tobytes()


def find_oidn_denoise(lune: Path):
    for candidate in [lune.parent / "oidnDenoise.exe", *sorted((ROOT / "third_party").glob("oidn-*/bin/oidnDenoise.exe"))]:
        if candidate.exists():
            return candidate
    return shutil.which("oidnDenoise")


def write_preview(path: Path, width: int, height: int, floats: bytes) -> None:
    """A PNG of the linear image: Reinhard and sRGB, a quick look (not Lune's tonemapping)."""
    values = struct.unpack(f"<{width * height * 3}f", floats)

    def encode(v: float) -> int:
        v = max(v, 0.0) if math.isfinite(v) else 0.0
        v = v / (1.0 + v)
        v = 12.92 * v if v <= 0.0031308 else 1.055 * v ** (1 / 2.4) - 0.055
        return min(255, int(v * 255.0 + 0.5))

    rows = []
    for y in range(height - 1, -1, -1):  # .pfm rows go from the bottom
        start = y * width * 3
        rows.append(b"\0" + bytes(encode(v) for v in values[start:start + width * 3]))

    def chunk(kind: bytes, payload: bytes) -> bytes:
        return struct.pack(">I", len(payload)) + kind + payload + struct.pack(">I", zlib.crc32(kind + payload) & 0xFFFFFFFF)

    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n")
        f.write(chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)))
        f.write(chunk(b"IDAT", zlib.compress(b"".join(rows), 6)))
        f.write(chunk(b"IEND", b""))


def merge_image(job: Path, spec: dict, base: str, lune: Path, log) -> None:
    shares, size = [], None
    for piece in pieces(spec):
        width, height, raw = read_pfm(job / "shares" / (piece["name"] + ".pfm"))
        if size and size != (width, height):
            log(f"{piece['name']}: {width}x{height}, the others {size[0]}x{size[1]}: not merged")
            return
        size = (width, height)
        shares.append((piece["samples"], raw))
    merged = job / f"{base}.pfm"
    floats = weighted_average(shares)
    write_pfm(merged, *size, floats)
    log(f"Merged {sum(n for n, _ in shares)} samples: {merged}")
    shown = merged
    oidn = find_oidn_denoise(lune)
    if oidn and not spec.get("exact"):
        denoised = job / f"{base}_denoised.pfm"
        result = subprocess.run([str(oidn), "--hdr", str(merged), "-o", str(denoised)], capture_output=True, text=True)
        if result.returncode == 0 and denoised.exists():
            log(f"Denoised: {denoised}")
            shown = denoised
        else:
            log(f"oidnDenoise failed: {result.stderr.strip() or result.stdout.strip()}")
    width, height, raw = read_pfm(shown)
    preview = job / f"{base}_preview.png"
    write_preview(preview, width, height, raw)
    log(f"Preview: {preview}")


# --- Commands -------------------------------------------------------------------------------------

def parse_gpus(text: str) -> list:
    return [int(g) for g in text.split(",")] if text else [-1]


def create_job(args, spec: dict) -> Path:
    job = Path(args.job).resolve()
    for sub in ("claims", "done", "frames" if spec["mode"] == "frames" else "shares"):
        (job / sub).mkdir(parents=True, exist_ok=True)
    if job_file(job).exists():
        existing = load_job(job)
        if existing != spec:
            sys.exit(f"{job} already holds another job: use `join`, or another folder.")
    else:
        job_file(job).write_text(json.dumps(spec, indent=2) + "\n", encoding="utf-8")
    return job


def scene_timeline(scene: Path) -> dict:
    with open(scene, encoding="utf-8") as f:
        data = json.load(f)
    timeline = data.get("timeline", {})
    return {"start": int(timeline.get("start", 1)), "end": int(timeline.get("end", 1)), "fps": timeline.get("fps", 24)}


def command_frames(args) -> None:
    scene = Path(args.scene).resolve()
    timeline = scene_timeline(scene)
    first, last = timeline["start"], timeline["end"]
    if args.frames:
        first, last = map(int, args.frames.split("-"))
    spec = {"mode": "frames", "scene": str(scene), "first": first, "last": last, "chunk": max(1, args.chunk),
            "fps": timeline["fps"], "samples": args.samples or 0, "size": args.size or ""}
    job = create_job(args, spec)
    run_workers(job, Path(args.lune), scene, parse_gpus(args.gpus))


def command_image(args) -> None:
    scene = Path(args.scene).resolve()
    spec = {"mode": "image", "scene": str(scene), "samples": args.samples, "shares": max(1, args.shares),
            "size": args.size or "", "exact": bool(args.exact)}
    job = create_job(args, spec)
    run_workers(job, Path(args.lune), scene, parse_gpus(args.gpus))


def command_join(args) -> None:
    job = Path(args.job).resolve()
    if not job_file(job).exists():
        sys.exit(f"{job}: no job.json (start the job with `frames` or `image`).")
    spec = load_job(job)
    scene = Path(args.scene).resolve() if args.scene else Path(spec["scene"])
    if not scene.exists():
        sys.exit(f"{scene} isn't reachable from this machine: pass --scene with its path here.")
    run_workers(job, Path(args.lune), scene, parse_gpus(args.gpus))


def status(job: Path) -> None:
    spec = load_job(job)
    all_pieces = pieces(spec)
    done = [p for p in all_pieces if is_done(job, p["name"])]
    claimed = [p for p in all_pieces if not is_done(job, p["name"]) and (job / "claims" / p["name"]).exists()]
    print(f"{len(done)} of {len(all_pieces)} pieces done.")
    for p in claimed:
        holder = (job / "claims" / p["name"]).read_text(encoding="utf-8").strip()
        print(f"  {p['name']}: claimed by {holder}, not done (delete JOB/claims/{p['name']} if that worker is gone)")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = parser.add_subparsers(dest="command", required=True)

    def common(p):
        p.add_argument("--gpus", default="", help="GPUs of this machine, as Lune --list-gpus numbers them (e.g. 0,1)")
        p.add_argument("--lune", default=str(DEFAULT_LUNE), help="this machine's Lune.exe")

    p = sub.add_parser("frames", help="an animation, chunks of frames per GPU")
    p.add_argument("scene")
    p.add_argument("--job", required=True, help="the job folder (shared, for several machines)")
    p.add_argument("--frames", help="first-last (default: the scene's timeline)")
    p.add_argument("--chunk", type=int, default=8, help="frames per piece (default 8)")
    p.add_argument("--samples", type=int, help="traced, with this many samples per pixel")
    p.add_argument("--size", help="WxH instead of the Render Settings'")
    common(p)
    p.set_defaults(run=command_frames)

    p = sub.add_parser("image", help="one traced image, a range of samples per piece")
    p.add_argument("scene")
    p.add_argument("--job", required=True, help="the job folder (shared, for several machines)")
    p.add_argument("--samples", type=int, required=True, help="samples per pixel in all")
    p.add_argument("--shares", type=int, default=8, help="pieces the samples are split into (default 8)")
    p.add_argument("--size", help="WxH instead of the Render Settings'")
    p.add_argument("--exact", action="store_true", help="without the noise options (and no denoise)")
    common(p)
    p.set_defaults(run=command_image)

    p = sub.add_parser("join", help="add this machine's GPUs to a job")
    p.add_argument("job")
    p.add_argument("--scene", help="the .lune's path on this machine")
    common(p)
    p.set_defaults(run=command_join)

    p = sub.add_parser("status", help="what's done, what's claimed")
    p.add_argument("job")
    p.set_defaults(run=lambda a: status(Path(a.job).resolve()))

    args = parser.parse_args()
    args.run(args)


if __name__ == "__main__":
    main()
