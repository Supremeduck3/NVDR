/* SPDX-License-Identifier: Apache-2.0 */
// node scripts/analysis/av1tools.mjs <frames-dir> [--crfs 36,42,48,54] [--only name,name]
//
// What each of AV1's tools is worth on a clip: libaom as
// bench_video_offline.mjs runs it (cpu-used 3, GOP 48, the same I420
// in and the same scoring), then again with one tool turned off at a
// time, and the BD-rate of each run against the whole encoder on PSNR-Y
// and PSNR-RGB. A positive number is what libaom loses without the
// tool: what a codec lacking it is up against.
import { execFileSync } from 'node:child_process';
import { mkdtempSync, rmSync, writeFileSync, readFileSync, statSync } from 'node:fs';
import { join } from 'node:path';
import { tmpdir } from 'node:os';
import { loadFrames, toI420, scoreI420 } from '../video_bench_lib.mjs';

const args = process.argv.slice(2);
const opt = (k, d) => { const i = args.indexOf(k); return i >= 0 ? args[i + 1] : d; };
const dir = args[0];
if (!dir) { console.error('usage: node scripts/analysis/av1tools.mjs <frames-dir> [--crfs 36,42,48,54] [--only a,b]'); process.exit(2); }
const FFMPEG = process.env.NVDR_FFMPEG || 'ffmpeg';
const crfs = opt('--crfs', '36,42,48,54').split(',').map(Number);
const gop = 48, fps = 24;

/* Name, what it is, and how it is turned off. */
const TOOLS = [
    ['alt-ref frames', 'hidden, filtered references ahead (ARF)', ['-auto-alt-ref', '0']],
    ['ARF filtering', 'the temporal filter that builds them', ['-arnr-strength', '0']],
    ['key frame filtering', 'the same filter on the key frame', ['-aom-params', 'enable-keyframe-filtering=0']],
    ['TPL model', 'quality where later frames reuse it', ['-aom-params', 'enable-tpl-model=0']],
    ['seven references', 'down to three', ['-aom-params', 'max-reference-frames=3']],
    ['reference set', 'the reduced set of single and compound refs', ['-enable-reduced-reference-set', '1']],
    ['temporal MVs', "the co-located frame's vectors as candidates", ['-enable-ref-frame-mvs', '0']],
    ['global motion', 'a warp for the whole frame', ['-enable-global-motion', '0']],
    ['warped motion', 'a warp per block from its neighbours', ['-aom-params', 'enable-warped-motion=0']],
    ['OBMC', 'overlapped block motion compensation', ['-enable-obmc', '0']],
    ['dual filter', 'interpolation filter per block and axis', ['-enable-dual-filter', '0']],
    ['distance-weighted compound', 'two references weighted by distance', ['-enable-dist-wtd-comp', '0']],
    ['difference-weighted compound', 'mask from where the two differ', ['-enable-diff-wtd-comp', '0']],
    ['wedge compound', 'two references split by a wedge', ['-enable-interinter-wedge', '0']],
    ['masked compound', 'both masks above', ['-enable-masked-comp', '0']],
    ['one-sided compound', 'two references from the same side', ['-enable-onesided-comp', '0']],
    ['inter-intra', 'inter prediction blended with intra', ['-enable-interintra-comp', '0']],
    ['CDEF', 'directional deringing filter', ['-enable-cdef', '0']],
    ['loop restoration', 'Wiener and self-guided filters', ['-enable-restoration', '0']],
    ['rectangular partitions', '2:1 blocks', ['-enable-rect-partitions', '0']],
    ['AB partitions', 'three-way splits', ['-enable-ab-partitions', '0']],
    ['1:4 partitions', '4:1 blocks', ['-enable-1to4-partitions', '0']],
    ['inter transform types', 'DCT only for inter blocks', ['-use-inter-dct-only', '1']],
    ['64-point transform', 'tx64', ['-enable-tx64', '0']],
    ['intra tools', 'CfL, smooth, Paeth, filter intra, angle delta, palette',
        ['-enable-cfl-intra', '0', '-enable-smooth-intra', '0', '-enable-paeth-intra', '0',
         '-enable-filter-intra', '0', '-enable-angle-delta', '0', '-enable-palette', '0']],
];

const frames = loadFrames(dir);
const { width, height } = frames[0];
const seconds = frames.length / fps;
const tmp = mkdtempSync(join(tmpdir(), 'av1tools-'));
const input = join(tmp, 'in.yuv');
writeFileSync(input, Buffer.concat(frames.map(f => Buffer.from(toI420(f)))));
const frameBytes = width * height + 2 * (width >> 1) * (height >> 1);

function run(crf, extra) {
    const out = join(tmp, 'out.ivf'), back = join(tmp, 'back.yuv');
    rmSync(out, { force: true }); rmSync(back, { force: true });
    execFileSync(FFMPEG, ['-hide_banner', '-loglevel', 'error', '-y', '-f', 'rawvideo', '-pix_fmt', 'yuv420p',
                          '-s', `${width}x${height}`, '-r', String(fps), '-i', input,
                          '-c:v', 'libaom-av1', '-crf', String(crf), '-b:v', '0', '-cpu-used', '3', '-row-mt', '1',
                          '-g', String(gop), '-keyint_min', String(gop), ...extra, '-f', 'ivf', out]);
    execFileSync(FFMPEG, ['-hide_banner', '-loglevel', 'error', '-y', '-i', out, '-f', 'rawvideo', '-pix_fmt', 'yuv420p', back]);
    const raw = readFileSync(back);
    const planes = [];
    for (let k = 0; k < frames.length; k++) planes.push(new Uint8Array(raw.buffer, raw.byteOffset + k * frameBytes, frameBytes));
    const bytes = statSync(out).size - 32 - 12 * frames.length;
    return { bytes, kbps: bytes * 8 / seconds / 1000, ...scoreI420(frames, planes) };
}

/* BD-rate of b against a on one metric (cubic in log rate, as everywhere here). */
function fit(xs, ys) {
    const m = 4, A = Array.from({ length: m }, () => new Array(m + 1).fill(0));
    for (let k = 0; k < xs.length; k++) {
        const p = [1, xs[k], xs[k] ** 2, xs[k] ** 3];
        for (let i = 0; i < m; i++) { for (let j = 0; j < m; j++) A[i][j] += p[i] * p[j]; A[i][m] += p[i] * ys[k]; }
    }
    for (let i = 0; i < m; i++) {
        let pv = i;
        for (let r = i + 1; r < m; r++) if (Math.abs(A[r][i]) > Math.abs(A[pv][i])) pv = r;
        [A[i], A[pv]] = [A[pv], A[i]];
        for (let r = 0; r < m; r++) { if (r === i) continue; const f = A[r][i] / A[i][i]; for (let c = i; c <= m; c++) A[r][c] -= f * A[i][c]; }
    }
    return A.map((r, i) => r[m] / r[i]);
}
const integral = (c, a, b) => { const F = x => c[0] * x + c[1] * x * x / 2 + c[2] * x ** 3 / 3 + c[3] * x ** 4 / 4; return F(b) - F(a); };
function bd(a, b, key) {
    const lo = Math.max(Math.min(...a.map(p => p[key])), Math.min(...b.map(p => p[key])));
    const hi = Math.min(Math.max(...a.map(p => p[key])), Math.max(...b.map(p => p[key])));
    const ca = fit(a.map(p => p[key]), a.map(p => Math.log(p.bytes))), cb = fit(b.map(p => p[key]), b.map(p => Math.log(p.bytes)));
    return (Math.exp((integral(cb, lo, hi) - integral(ca, lo, hi)) / (hi - lo)) - 1) * 100;
}

const only = opt('--only', '') ? opt('--only', '').split(',') : null;
const whole = crfs.map(c => run(c, []));
console.log(`${frames.length} frames ${width}x${height}; libaom whole: ` +
            whole.map(p => `${p.kbps.toFixed(0)} kbit/s ${p.psnrY.toFixed(2)} dB`).join(', '));
for (const [name, what, extra] of TOOLS) {
    if (only && !only.some(o => name.includes(o))) continue;
    try {
        const pts = crfs.map(c => run(c, extra));
        const y = bd(whole, pts, 'psnrY'), rgb = bd(whole, pts, 'psnrRGB');
        console.log(`${name.padEnd(30)} ${(y >= 0 ? '+' : '') + y.toFixed(1)}% / ${(rgb >= 0 ? '+' : '') + rgb.toFixed(1)}%   ${what}`);
    } catch (e) { console.log(`${name.padEnd(30)} failed: ${e.message.split('\n')[0]}`); }
}
rmSync(tmp, { recursive: true, force: true });
