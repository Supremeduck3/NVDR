/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The C decoder as the tools run it and as the browser runs it, compiled
 * to WebAssembly (web/wasm/), have to agree on every byte: the same source
 * through two compilers, two libcs and two word sizes. This decodes the
 * same container both ways — each layer, cuts that land inside either
 * layer, copies with a few bits flipped, and copies with holes (packets
 * that never arrived, filled with noise the decoders must not read:
 * nvdr_decode --missing, decode()'s `holes`) — and reports the first
 * pixel where they differ. Needs `make` and `make wasm`.
 */
import { mkdtempSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { readFileSync, writeFileSync } from 'node:fs';
import { execFileSync } from 'node:child_process';
import { decode, readHeader, sliceParts } from '../web/public/nvdr.js';
import { loadWasmBytes } from '../web/public/nvdr-wasm.js';
const TMP = mkdtempSync(join(tmpdir(), 'nvdr-cc-'));   /* not /tmp: Windows has none */
process.on('exit', () => rmSync(TMP, { recursive: true, force: true }));

await loadWasmBytes(readFileSync(new URL('../web/public/nvdr.wasm', import.meta.url)));

const [, , container] = process.argv;
if (!container) {
    console.error('usage: node tests/crosscheck.mjs <file.nvdr>');
    process.exit(2);
}

function readPPM(path) {
    const buf = readFileSync(path);
    // P6\n<w> <h>\n255\n
    let at = 0;
    const fields = [];
    while (fields.length < 4) {
        while (buf[at] === 0x20 || buf[at] === 0x0a || buf[at] === 0x09) at++;
        const start = at;
        while (at < buf.length && buf[at] !== 0x20 && buf[at] !== 0x0a && buf[at] !== 0x09) at++;
        fields.push(buf.toString('ascii', start, at));
    }
    at++;
    return { width: +fields[1], height: +fields[2], pixels: buf.subarray(at) };
}

const decoder = fileURLToPath(new URL('../build/nvdr_decode', import.meta.url)) + (process.platform === 'win32' ? '.exe' : '');
let failures = 0;

function check(label, file, layer, holes = null) {
    const bytes = readFileSync(file);
    let cDecoded = true;
    const missing = holes ? ['--missing', holes.map(([a, b]) => `${a}-${b}`).join(',')] : [];
    try {
        execFileSync(decoder, [file, join(TMP, 'cc.ppm'), '--layer', String(layer), ...missing], { stdio: 'ignore' });
    } catch {
        cDecoded = false;
    }
    const result = decode(new Uint8Array(bytes), layer, false, null, false, null, holes);
    const wDecoded = !!result;
    if (!cDecoded || !wDecoded) {
        if (cDecoded !== wDecoded) {
            console.log(`${label}: C ${cDecoded ? 'decoded' : 'refused'}, ` +
                        `WebAssembly ${wDecoded ? 'decoded' : 'refused'}`);
            failures++;
        } else {
            console.log(`${label}: both refuse (no colour layer yet)`);
        }
        return;
    }
    const ref = readPPM(join(TMP, 'cc.ppm'));
    const got = result.rgb;
    for (let i = 0; i < got.length; i++)
        if (got[i] !== ref.pixels[i]) {
            console.log(`${label}: differ at pixel ${Math.floor(i / 3)} channel ${i % 3}: ` +
                        `WebAssembly ${got[i]} vs C ${ref.pixels[i]}`);
            failures++;
            return;
        }
    console.log(`${label}: identical (C, WebAssembly) (${result.header.width}x${result.header.height}, ` +
                `tiles ${result.tilesComplete.join('/')} of ${result.tiles})`);
}

const size = readFileSync(container).length;
for (const layer of [0, 1, 2]) check(`whole layer=${layer}`, container, layer);
for (const pct of [3, 8, 17, 34, 52, 71, 88, 96]) {
    const cut = `${TMP}/cc_${pct}.nvdr`;
    execFileSync('bash', ['-c', `head -c ${Math.floor(size * pct / 100)} ${container} > ${cut}`]);
    check(`cut ${pct}%`, cut, 2);
    check(`cut ${pct}% layer=1`, cut, 1);
}
// Damage at full length: a deterministic handful of flipped bits past
// the header, so the layers read to their end and stop mid-tile.
const whole = readFileSync(container);
let seed = 12345;
const rnd = () => (seed = (Math.imul(seed, 1103515245) + 12345) >>> 0) / 4294967296;
for (let k = 0; k < 12; k++) {
    const b = Buffer.from(whole);
    for (let j = 0, flips = 1 + Math.floor(rnd() * 4); j < flips; j++)
        b[32 + Math.floor(rnd() * (b.length - 32))] ^= 1 << Math.floor(rnd() * 8);
    const damaged = `${TMP}/cc_damaged_${k}.nvdr`;
    writeFileSync(damaged, b);
    check(`damaged ${k}`, damaged, 2);
}
// Holes: one to three lost packets of 1200 bytes past what precedes the
// first layer, their bytes replaced with noise.
const hdr = readHeader(new Uint8Array(whole));
const first = hdr ? sliceParts(hdr)[0].at : 32;
for (let k = 0; k < 8 && whole.length > first + 64; k++) {
    const b = Buffer.from(whole), holes = [];
    for (let j = 0, n = 1 + Math.floor(rnd() * 3); j < n; j++) {
        const a = first + Math.floor(rnd() * (b.length - first));
        holes.push([a, Math.min(b.length, a + 1200)]);
    }
    holes.sort((x, y) => x[0] - y[0]);
    for (const [a, e] of holes) for (let i = a; i < e; i++) b[i] = Math.floor(rnd() * 256);
    const holed = `${TMP}/cc_holes_${k}.nvdr`;
    writeFileSync(holed, b);
    const label = `holes ${k} (${holes.map(([a, e]) => `${a}-${e}`).join(',')})`;
    check(label, holed, 2, holes);
    // What lies in a hole must make no difference: noise against zeros.
    for (const [a, e] of holes) b.fill(0, a, e);
    writeFileSync(holed + '0', b);
    const js = decode(new Uint8Array(b), 2, false, null, false, null, holes);
    const ref = readPPM(join(TMP, 'cc.ppm'));
    if (js && js.rgb.some((v, i) => v !== ref.pixels[i])) {
        console.log(`${label}: the bytes in a hole change the picture`);
        failures++;
    }
}
process.exit(failures ? 1 : 0);
