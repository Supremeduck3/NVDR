#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""NVDR's still-image benchmark: reproducible, against current encoders.

    python3 bench/bench.py fetch kodak|clic|photos
    python3 bench/bench.py run <set> [--codecs a,b] [--jobs N] [--limit N]
    python3 bench/bench.py report [results/*.json] [--anchor avif]

fetch downloads a set from where its owners publish it into
data/bench/<set>/ (PNG) and writes manifest.json with each picture's
SHA-256; run reads that set, encodes every picture with every codec at
eight qualities, decodes, scores, and writes bench/results/<set>.json
with the versions of everything involved; report prints, per set and
metric, each codec's BD-rate against the anchor over a fixed quality
interval, and the bits per pixel it needs to reach given qualities.

Every encoder and decoder runs on one thread (NVDR with
OMP_NUM_THREADS=1), pictures side by side, so the times compare.
Codecs, all from PyPI's imagecodecs (pinned in requirements.txt) but
NVDR, which is build/nvdr_encode and build/nvdr_decode from this tree:

    nvdr       NVDR as it ships (--tune perceptual: XYB, frequency
               steps, adaptive quantisation; progressive)
    nvdr-dir   the same, --directional (smaller, not progressive)
    nvdr-psnr  --tune psnr --directional (tuned for PSNR)
    avif       libavif + libaom, speed 4, 4:4:4 (imagecodecs' default)
    avif420    the same, 4:2:0
    jxl        libjxl, effort 7
    webp       libwebp, method 6
    jpeg       libjpeg-turbo, 4:2:0, optimised Huffman tables

Metrics: PSNR-Y (BT.601 luma of the RGB) and PSNR-RGB; SSIMULACRA2 (the
`ssimulacra2` package, a Python port of libjxl's); Butteraugli's 3-norm
and maximum (libjxl's own, through its C API, from the system's libjxl
0.7: see butter.py). The reference SSIMULACRA2 and Butteraugli of a
current libjxl would be better; see bench/results/README.md.

Needs: python3 -m pip install -r bench/requirements.txt, ffmpeg
(to read the sets' pictures), libjxl 0.7 (Ubuntu: libjxl0.7), and NVDR
built (make).
"""
import argparse
import hashlib
import json
import os
import platform
import subprocess
import sys
import tempfile
import time
import urllib.request
import zipfile
from concurrent.futures import ProcessPoolExecutor

import numpy as np
from PIL import Image

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..'))
DATA = os.path.join(ROOT, 'data/bench')
RESULTS = os.path.join(ROOT, 'bench/results')
sys.path.insert(0, os.path.join(ROOT, 'research', 'perceptual'))

# ---------------------------------------------------------------- sets

SETS = {
    # Eastman Kodak's 24 PhotoCD pictures, 768 x 512, released for
    # unrestricted use; the set every image codec reports on.
    'kodak': {'urls': [f'http://r0k.us/graphics/kodak/kodak/kodim{i:02d}.png' for i in range(1, 25)]},
    # CLIC 2020's professional validation set: 41 photographs of about
    # 2 megapixels, from Unsplash (free to use), the learned-compression
    # challenge's test pictures.
    'clic': {'zip': 'https://data.vision.ee.ethz.ch/cvl/clic/professional_valid_2020.zip'},
    # The five camera photographs of bench/fetch_photos.py (four raw
    # files from rawpy's tests, developed; libjxl's flower), each cut to
    # its central 1536 x 1024 so the scores stay quick at a camera's scale.
    'photos': {'script': 'bench/fetch_photos.py', 'crop': (1536, 1024)},
}


def sha256(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for chunk in iter(lambda: f.read(1 << 20), b''):
            h.update(chunk)
    return h.hexdigest()


def fetch(name):
    d = os.path.join(DATA, name)
    os.makedirs(d, exist_ok=True)
    spec = SETS[name]
    if 'urls' in spec:
        for u in spec['urls']:
            p = os.path.join(d, os.path.basename(u))
            if not os.path.exists(p):
                print('  ' + u)
                urllib.request.urlretrieve(u, p + '.part')
                os.replace(p + '.part', p)
    elif 'zip' in spec:
        z = os.path.join(d, 'set.zip')
        if not os.path.exists(z):
            print('  ' + spec['zip'])
            urllib.request.urlretrieve(spec['zip'], z + '.part')
            os.replace(z + '.part', z)
        with zipfile.ZipFile(z) as f:
            for m in f.namelist():
                if m.lower().endswith('.png') and not os.path.basename(m).startswith('.'):
                    out = os.path.join(d, os.path.basename(m))
                    if not os.path.exists(out):
                        with f.open(m) as src, open(out, 'wb') as dst:
                            dst.write(src.read())
        os.remove(z)
    else:
        subprocess.run([sys.executable, os.path.join(ROOT, spec['script'])], check=True)
        src = os.path.join(ROOT, 'data', 'photos')
        cw, ch = spec['crop']
        for f in sorted(os.listdir(src)):
            if not f.endswith('.png'):
                continue
            out = os.path.join(d, f)
            if not os.path.exists(out):
                im = Image.open(os.path.join(src, f)).convert('RGB')
                x, y = (im.width - cw) // 2, (im.height - ch) // 2
                im.crop((x, y, x + cw, y + ch)).save(out)
    pics = sorted(f for f in os.listdir(d) if f.endswith('.png'))
    man = {f: sha256(os.path.join(d, f)) for f in pics}
    with open(os.path.join(d, 'manifest.json'), 'w') as f:
        json.dump({'set': name, 'source': spec, 'pictures': man}, f, indent=1)
    print(f'{name}: {len(pics)} pictures in {d}')

# -------------------------------------------------------------- codecs

NVDR_QS = [5, 7, 9, 12, 16, 22, 30, 42]
CODECS = {
    'nvdr': ('nvdr', NVDR_QS, []),
    'nvdr-dir': ('nvdr', NVDR_QS, ['--directional']),
    'nvdr-psnr': ('nvdr', NVDR_QS, ['--tune', 'psnr', '--directional']),
    'avif': ('avif', [15, 25, 35, 45, 55, 65, 75, 85], {'pixelformat': 'yuv444'}),
    'avif420': ('avif', [15, 25, 35, 45, 55, 65, 75, 85], {'pixelformat': 'yuv420'}),
    'jxl': ('jxl', [12.0, 8.0, 5.5, 3.8, 2.6, 1.8, 1.2, 0.8], {}),
    'webp': ('webp', [10, 25, 40, 55, 68, 78, 86, 92], {}),
    'jpeg': ('jpeg', [15, 30, 45, 60, 72, 82, 90, 95], {}),
}
DEFAULT_CODECS = ['nvdr', 'nvdr-dir', 'nvdr-psnr', 'avif', 'avif420', 'jxl', 'webp', 'jpeg']


def encode_decode(kind, knob, extra, rgb, src_png, tmp):
    """Bytes, decoded RGB, encode and decode seconds."""
    import imagecodecs as ic
    if kind == 'nvdr':
        f, d = os.path.join(tmp, 'p.nvdr'), os.path.join(tmp, 'p.ppm')
        env = dict(os.environ, OMP_NUM_THREADS='1')
        t0 = time.perf_counter()
        subprocess.run([os.path.join(ROOT, 'build', 'nvdr_encode'), src_png, f, '--q', str(knob), '--quiet', *extra],
                       check=True, env=env)
        t1 = time.perf_counter()
        subprocess.run([os.path.join(ROOT, 'build', 'nvdr_decode'), f, d], check=True, env=env, capture_output=True)
        t2 = time.perf_counter()
        return os.path.getsize(f), np.asarray(Image.open(d).convert('RGB')), t1 - t0, t2 - t1
    t0 = time.perf_counter()
    if kind == 'avif':
        b = ic.avif_encode(rgb, level=knob, speed=4, numthreads=1, **extra)
    elif kind == 'jxl':
        b = ic.jpegxl_encode(rgb, distance=knob, effort=7, numthreads=1)
    elif kind == 'webp':
        b = ic.webp_encode(rgb, level=knob, method=6, lossless=False, numthreads=1)
    else:
        b = ic.jpeg8_encode(rgb, level=knob, optimize=True)
    t1 = time.perf_counter()
    dec = {'avif': lambda: ic.avif_decode(b, numthreads=1), 'jxl': lambda: ic.jpegxl_decode(b, numthreads=1),
           'webp': lambda: ic.webp_decode(b), 'jpeg': lambda: ic.jpeg8_decode(b)}[kind]()
    t2 = time.perf_counter()
    return len(b), np.ascontiguousarray(dec[..., :3]), t1 - t0, t2 - t1

# ------------------------------------------------------------- metrics


def luma(a):
    return .299 * a[..., 0] + .587 * a[..., 1] + .114 * a[..., 2]


def scores(a, b, a_png, tmp):
    from ssimulacra2 import ssimulacra2 as s2
    from butter import butter
    af, bf = a.astype(np.float64), b.astype(np.float64)
    ey = float(((luma(af) - luma(bf)) ** 2).mean())
    er = float(((af - bf) ** 2).mean())
    p = os.path.join(tmp, 'd.png')
    Image.fromarray(b).save(p)
    bmax, b3 = butter(a, b)
    return {'psnr_y': 10 * np.log10(65025 / max(ey, 1e-6)), 'psnr_rgb': 10 * np.log10(65025 / max(er, 1e-6)),
            'ssimulacra2': float(s2.compute_ssimulacra2(a_png, p)), 'butteraugli': b3, 'butteraugli_max': bmax}


def job(t):
    set_dir, pic, codec = t
    kind, knobs, extra = CODECS[codec]
    src = os.path.join(set_dir, pic)
    rgb = np.asarray(Image.open(src).convert('RGB'))
    out = []
    with tempfile.TemporaryDirectory() as tmp:
        for k in knobs:
            n, dec, te, td = encode_decode(kind, k, extra, rgb, src, tmp)
            if dec.shape != rgb.shape:
                raise RuntimeError(f'{codec} {pic}: decoded {dec.shape}, source {rgb.shape}')
            r = {'knob': k, 'bytes': n, 'bpp': 8.0 * n / (rgb.shape[0] * rgb.shape[1]),
                 'encode_s': te, 'decode_s': td}
            r.update(scores(rgb, dec, src, tmp))
            out.append(r)
    return pic, codec, out


def versions():
    import imagecodecs
    v = imagecodecs.version(dict)
    git = subprocess.run(['git', '-C', ROOT, 'rev-parse', 'HEAD'], capture_output=True, text=True).stdout.strip()
    dirty = bool(subprocess.run(['git', '-C', ROOT, 'status', '--porcelain', '--', 'src', 'tools'],
                                capture_output=True, text=True).stdout.strip())
    import ssimulacra2
    return {'nvdr_commit': git + ('+dirty' if dirty else ''), 'imagecodecs': v.get('imagecodecs'),
            'libavif': v.get('libavif'), 'libjxl': v.get('libjxl'), 'libwebp': v.get('libwebp'),
            'libjpeg_turbo': v.get('libjpeg_turbo'), 'ssimulacra2_py': getattr(ssimulacra2, '__version__', '?'),
            'butteraugli': 'libjxl 0.7 (system)', 'python': platform.python_version(),
            'machine': platform.machine(), 'cpus': os.cpu_count()}


def run(args):
    set_dir = os.path.join(DATA, args.set)
    man = json.load(open(os.path.join(set_dir, 'manifest.json')))
    pics = sorted(man['pictures'])[:args.limit or None]
    for p in pics:
        if sha256(os.path.join(set_dir, p)) != man['pictures'][p]:
            sys.exit(f'{p}: not the picture the manifest recorded')
    codecs = args.codecs.split(',') if args.codecs else DEFAULT_CODECS
    tasks = [(set_dir, p, c) for p in pics for c in codecs]
    res = {'set': args.set, 'pictures': {p: man['pictures'][p] for p in pics}, 'versions': versions(),
           'codecs': {c: {'knobs': CODECS[c][1], 'options': CODECS[c][2]} for c in codecs},
           'results': {}}
    done = 0
    with ProcessPoolExecutor(args.jobs) as ex:
        for pic, codec, out in ex.map(job, tasks):
            res['results'].setdefault(codec, {})[pic] = out
            done += 1
            print(f'\r  {done}/{len(tasks)}', end='', flush=True)
    print()
    os.makedirs(RESULTS, exist_ok=True)
    path = os.path.join(RESULTS, f'{args.set}.json')
    with open(path, 'w') as f:
        json.dump(res, f)
    print(path)

# -------------------------------------------------------------- report

# Where each metric is compared: the range a web picture lives in,
# fixed so every codec is measured over the same span.
INTERVALS = {'ssimulacra2': (50.0, 85.0), 'butteraugli': (0.8, 3.0), 'psnr_y': (30.0, 42.0)}
TARGETS = {'ssimulacra2': [60, 70, 80], 'butteraugli': [2.5, 1.5, 1.0]}


def curve(points, metric):
    """log(bytes) as a function of the metric, piecewise linear, the
    points sorted by the metric and kept monotone (a codec's curve can
    wiggle at the ends)."""
    xs = np.array([p[metric] for p in points]); ys = np.log([p['bytes'] for p in points])
    o = np.argsort(xs)
    return xs[o], ys[o]


def log_rate_at(points, metric, v):
    xs, ys = curve(points, metric)
    if v < xs[0] or v > xs[-1]:
        return None
    return float(np.interp(v, xs, ys))


def bd_rate(a, b, metric, lo, hi):
    """Mean log-rate difference of b against a over [lo, hi] of the
    metric, by the trapezoid rule on the piecewise-linear curves; None
    where either curve does not span the interval."""
    xa, ya = curve(a, metric); xb, yb = curve(b, metric)
    lo2, hi2 = max(lo, xa[0], xb[0]), min(hi, xa[-1], xb[-1])
    if hi2 - lo2 < 0.5 * (hi - lo):
        return None
    grid = np.linspace(lo2, hi2, 200)
    d = np.interp(grid, xb, yb) - np.interp(grid, xa, ya)
    return float((np.exp(d.mean()) - 1) * 100)


def report(args):
    files = args.files or sorted(os.path.join(RESULTS, f) for f in os.listdir(RESULTS) if f.endswith('.json'))
    out = []
    for path in files:
        r = json.load(open(path))
        R = r['results']; anchor = args.anchor
        pics = sorted(r['pictures'])
        v = r['versions']
        out.append(f"## {r['set']} ({len(pics)} pictures)\n")
        out.append(f"NVDR {v['nvdr_commit'][:12]}, libavif {v['libavif']}, libjxl {v['libjxl']}, "
                   f"libwebp {v['libwebp']}, libjpeg-turbo {v['libjpeg_turbo']}; one thread each.\n")
        for metric, (lo, hi) in INTERVALS.items():
            out.append(f"\n**BD-rate against {anchor}, {metric} {lo:g} to {hi:g}** "
                       f"(mean over pictures; median; pictures where it needs fewer bytes)\n")
            out.append('| codec | mean | median | fewer bytes |\n|---|---|---|---|')
            for c in R:
                if c == anchor:
                    continue
                ds = [bd_rate(R[anchor][p], R[c][p], metric, lo, hi) for p in pics if p in R[c] and p in R[anchor]]
                ds = [d for d in ds if d is not None]
                if not ds:
                    out.append(f'| {c} | n/a | n/a | n/a |'); continue
                out.append(f'| {c} | {np.mean(ds):+.1f}% | {np.median(ds):+.1f}% | {sum(d < 0 for d in ds)}/{len(ds)} |')
        for metric, targets in TARGETS.items():
            out.append(f'\n**Bits per pixel to reach {metric} ' + ', '.join(f'{t:g}' for t in targets) +
                       '** (geometric mean over the pictures every codec reaches it on; their number in '
                       'brackets, so columns over different pictures do not compare)\n')
            ncommon = [sum(all(p in R[k] and log_rate_at(R[k][p], metric, t) is not None for k in R) for p in pics)
                       for t in targets]
            out.append('| codec | ' + ' | '.join(f'{t:g} ({n})' for t, n in zip(targets, ncommon)) + ' |\n|---|' + '---|' * len(targets))
            for c in R:
                cells = []
                for t in targets:
                    common = [p for p in pics if all(p in R[k] and log_rate_at(R[k][p], metric, t) is not None for k in R)]
                    if not common:
                        cells.append('n/a'); continue
                    lr = [log_rate_at(R[c][p], metric, t) for p in common]
                    px = [R[c][p][0]['bytes'] * 8 / R[c][p][0]['bpp'] for p in common]
                    cells.append(f'{np.exp(np.mean([l + np.log(8) - np.log(n) for l, n in zip(lr, px)])):.3f}')
                out.append(f'| {c} | ' + ' | '.join(cells) + ' |')
        out.append('\n**Seconds per megapixel, one thread** (median over pictures and qualities)\n')
        out.append('| codec | encode | decode |\n|---|---|---|')
        for c in R:
            e = [p['encode_s'] / (p['bytes'] * 8 / p['bpp'] / 1e6) for q in R[c].values() for p in q]
            d = [p['decode_s'] / (p['bytes'] * 8 / p['bpp'] / 1e6) for q in R[c].values() for p in q]
            out.append(f'| {c} | {np.median(e):.2f} | {np.median(d):.3f} |')
        out.append('')
    print('\n'.join(out))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)
    f = sub.add_parser('fetch'); f.add_argument('set', choices=sorted(SETS))
    r = sub.add_parser('run'); r.add_argument('set'); r.add_argument('--codecs'); r.add_argument('--jobs', type=int, default=os.cpu_count())
    r.add_argument('--limit', type=int, default=0)
    p = sub.add_parser('report'); p.add_argument('files', nargs='*'); p.add_argument('--anchor', default='avif')
    a = ap.parse_args()
    {'fetch': lambda: fetch(a.set), 'run': lambda: run(a), 'report': lambda: report(a)}[a.cmd]()


if __name__ == '__main__':
    main()
