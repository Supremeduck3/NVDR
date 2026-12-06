#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# python3 refcodecs.py <webp|jxl|av1> <out.json> [--images a,b]
# The same scores as percbd.py for WebP (libwebp, method 6), JPEG XL
# (libjxl, effort 7) and AV1 (libaom still picture, cpu-used 3, 4:2:0),
# through ffmpeg; compare with `percbd.py cmp`.
import json, os, subprocess, sys, tempfile, glob
import numpy as np
from concurrent.futures import ProcessPoolExecutor
from PIL import Image
here = os.path.dirname(os.path.abspath(__file__)); sys.path.insert(0, here)
from percbd import luma, ssim_y
TO_YUV = 'scale=out_range=full:out_color_matrix=bt601:flags=accurate_rnd+full_chroma_int'
TO_RGB = 'scale=in_range=full:in_color_matrix=bt601:flags=accurate_rnd+full_chroma_int'
KNOBS = {'webp': [30, 50, 65, 75, 85, 92], 'jxl': [0.6, 1.0, 1.6, 2.5, 4.0, 6.0], 'av1': [12, 20, 28, 36, 44, 52]}
def job(t):
    from ssimulacra2 import ssimulacra2 as s2
    from butter import butter
    codec, ref, k, tmp = t
    d = os.path.join(tmp, f'{k}.png'); ff = ['ffmpeg', '-loglevel', 'error', '-y']
    a = np.asarray(Image.open(ref).convert('RGB')); h, w, _ = a.shape
    if codec == 'webp':
        f = os.path.join(tmp, f'{k}.webp')
        subprocess.run(ff + ['-i', ref, '-c:v', 'libwebp', '-quality', str(k), '-compression_level', '6', f], check=True)
        n = os.path.getsize(f)
        subprocess.run(ff + ['-i', f, d], check=True)
    elif codec == 'jxl':
        f = os.path.join(tmp, f'{k}.jxl')
        subprocess.run(ff + ['-i', ref, '-c:v', 'libjxl', '-distance', str(k), '-effort', '7', f], check=True)
        n = os.path.getsize(f)
        subprocess.run(ff + ['-i', f, '-pix_fmt', 'rgb24', d], check=True)
    else:
        f = os.path.join(tmp, f'{k}.ivf')
        subprocess.run(ff + ['-i', ref, '-vf', 'pad=ceil(iw/2)*2:ceil(ih/2)*2,' + TO_YUV, '-pix_fmt', 'yuv420p', '-color_range', 'pc', '-frames:v', '1',
                             '-c:v', 'libaom-av1', '-still-picture', '1', '-cpu-used', '3', '-crf', str(k), '-b:v', '0', '-f', 'ivf', f], check=True)
        n = os.path.getsize(f) - 44
        subprocess.run(ff + ['-color_range', 'pc', '-i', f, '-vf', f'{TO_RGB},crop={w}:{h}:0:0', '-pix_fmt', 'rgb24', d], check=True)
    b = np.asarray(Image.open(d).convert('RGB'))
    e = (luma(a.astype(float)) - luma(b.astype(float))) ** 2
    return dict(q=k, bytes=n, y=float(10 * np.log10(65025 / max(e.mean(), 1e-9))), ssim=ssim_y(a, b), ba=butter(a, b)[1], s2=float(s2.compute_ssimulacra2(ref, d)))
if __name__ == '__main__':
    codec, out = sys.argv[1], sys.argv[2]
    imgs = sys.argv[sys.argv.index('--images') + 1].split(',') if '--images' in sys.argv else sorted(glob.glob(os.path.join(here, '..', '..', 'tests', 'images', '*.jpg')))
    work = tempfile.mkdtemp(); tasks = []
    for i in imgs:
        t = os.path.join(work, os.path.basename(i)); os.makedirs(t)
        png = os.path.join(t, 'ref.png')   # the encoder and the scores read the same pixels
        subprocess.run(['ffmpeg', '-loglevel', 'error', '-y', '-i', i, png], check=True); i = png
        tasks += [(codec, i, k, t) for k in KNOBS[codec]]
    with ProcessPoolExecutor(os.cpu_count()) as ex: rs = list(ex.map(job, tasks))
    res = {}
    for t, r in zip(tasks, rs): res.setdefault(os.path.basename(os.path.dirname(t[1])), []).append(r)
    subprocess.run(['rm', '-rf', work]); json.dump(res, open(out, 'w'))
