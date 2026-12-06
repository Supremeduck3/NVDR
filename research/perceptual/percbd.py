#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Perceptual BD-rate of NVDR (doc/NOTEBOOK.md, "Perceptual quality").
#
#   python3 percbd.py run <out.json> <bin_dir> [--qs 10,14,20,28,40,56] [--images a,b] [-- encoder args]
#   python3 percbd.py cmp <a.json> <b.json>
#
# Encodes each image (the samples by default) at several q with the
# nvdr_encode in bin_dir, decodes, and scores PSNR-Y, SSIM-Y, SSIMULACRA2
# (the `ssimulacra2` package from PyPI) and Butteraugli's 3-norm (libjxl
# 0.7's, see butter.py); cmp gives the BD-rate of b against a on each,
# + where b needs more bytes. Needs numpy, scipy, pillow, ssimulacra2.
import json, os, subprocess, sys, tempfile, glob
import numpy as np
from concurrent.futures import ProcessPoolExecutor
from scipy.ndimage import gaussian_filter
from PIL import Image

def luma(a):
    return .299 * a[..., 0] + .587 * a[..., 1] + .114 * a[..., 2]

def ssim_y(a, b):
    x, y = luma(a.astype(np.float64)), luma(b.astype(np.float64))
    g = lambda m: gaussian_filter(m, 1.5, truncate=3.5)
    mx, my = g(x), g(y)
    sxx, syy, sxy = g(x * x) - mx * mx, g(y * y) - my * my, g(x * y) - mx * my
    c1, c2 = (0.01 * 255) ** 2, (0.03 * 255) ** 2
    m = ((2 * mx * my + c1) * (2 * sxy + c2)) / ((mx * mx + my * my + c1) * (sxx + syy + c2))
    return float(m.mean())

def job(t):
    from ssimulacra2 import ssimulacra2 as s2
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); from butter import butter
    bindir, ref, q, extra, tmp = t
    f, d = os.path.join(tmp, f'{q}.nvdr'), os.path.join(tmp, f'{q}.png')
    subprocess.run([os.path.join(bindir, 'nvdr_encode'), ref, f, '--q', str(q), '--quiet', *extra], check=True)
    subprocess.run([os.path.join(bindir, 'nvdr_decode'), f, d], check=True, capture_output=True)
    a = np.asarray(Image.open(ref).convert('RGB')); b = np.asarray(Image.open(d).convert('RGB'))
    e = (luma(a.astype(float)) - luma(b.astype(float))) ** 2
    return dict(q=q, bytes=os.path.getsize(f), y=float(10 * np.log10(65025 / max(e.mean(), 1e-9))),
                ssim=ssim_y(a, b), ba=butter(a, b)[1], s2=float(s2.compute_ssimulacra2(ref, d)))

def fit(xs, ys):
    return np.polyfit(xs, ys, 3)

def bd(a, b, k):
    xa, xb = [p[k] for p in a], [p[k] for p in b]
    lo, hi = max(min(xa), min(xb)), min(max(xa), max(xb))
    if hi <= lo: return float('nan')
    pa, pb = np.polyint(fit(xa, np.log([p['bytes'] for p in a]))), np.polyint(fit(xb, np.log([p['bytes'] for p in b])))
    d = (np.polyval(pb, hi) - np.polyval(pb, lo) - np.polyval(pa, hi) + np.polyval(pa, lo)) / (hi - lo)
    return (np.exp(d) - 1) * 100

if __name__ == "__main__" and sys.argv[1] == "cmp":
    A, B = json.load(open(sys.argv[2])), json.load(open(sys.argv[3]))
    keys = ['y', 'ssim', 's2', 'ba']; tot = {k: [] for k in keys}
    for n in A:
        if n not in B: continue
        r = {k: bd(A[n], B[n], k) for k in keys}
        for k in keys: tot[k].append(r[k])
        print(f'{n[:26]:26} PSNR-Y {r["y"]:+6.1f}%  SSIM-Y {r["ssim"]:+6.1f}%  SSIMULACRA2 {r["s2"]:+6.1f}%  Butteraugli {r["ba"]:+6.1f}%')
    print(f'{"mean":26} PSNR-Y {np.nanmean(tot["y"]):+6.1f}%  SSIM-Y {np.nanmean(tot["ssim"]):+6.1f}%  SSIMULACRA2 {np.nanmean(tot["s2"]):+6.1f}%  Butteraugli {np.nanmean(tot["ba"]):+6.1f}%')
    sys.exit(0)

if __name__ == "__main__":
    out, bindir = sys.argv[2], sys.argv[3]
    argv = sys.argv[4:]
    end = argv.index('--') if '--' in argv else len(argv)
    opt = lambda k, d: argv[argv.index(k) + 1] if k in argv[:end] else d
    qs = [int(x) for x in opt('--qs', '10,14,20,28,40,56').split(',')]
    extra = argv[end + 1:]
    here = os.path.dirname(os.path.abspath(__file__))
    imgs = opt('--images', '')
    imgs = imgs.split(',') if imgs else sorted(glob.glob(os.path.join(here, '..', '..', 'tests', 'images', '*.jpg')))
    work = tempfile.mkdtemp()
    tasks = []
    for i in imgs:
        t = os.path.join(work, os.path.basename(i)); os.makedirs(t)
        png = os.path.join(t, 'ref.png')   # the encoder and the scores read the same pixels
        subprocess.run(['ffmpeg', '-loglevel', 'error', '-y', '-i', i, png], check=True); i = png
        tasks += [(bindir, i, q, extra, t) for q in qs]
    with ProcessPoolExecutor(os.cpu_count()) as ex:
        rs = list(ex.map(job, tasks))
    res = {}
    for t, r in zip(tasks, rs): res.setdefault(os.path.basename(os.path.dirname(t[1])), []).append(r)
    subprocess.run(['rm', '-rf', work])
    json.dump(res, open(out, 'w'))
    for n, v in res.items(): print(n, ' '.join(f'{p["bytes"]}:{p["s2"]:.1f}' for p in v))
