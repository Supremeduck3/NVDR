/* SPDX-License-Identifier: Apache-2.0 */
/*
 * <nvdr-img>: NVDR images on any page, the way <img> shows a JPEG.
 *
 *   <script type="module" src="nvdr-img.js"></script>
 *   <nvdr-img src="foto.nvdr" alt="..."></nvdr-img>
 *   <nvdr-img src="galeria.nvda#3" alt="..."></nvdr-img>   third photo of an album
 *   <nvdr-img src="galeria.nvda#praia.jpg"></nvdr-img>       or by the name it was packed with
 *
 * What it keeps from the format, in production:
 *
 * - A single image is painted while it downloads. Every prefix of the file
 *   past its first bytes is a picture, so the element redraws as chunks
 *   arrive: flat colour first, then coarse texture over the whole image,
 *   then detail, instead of a blank box until the last byte.
 * - An album photo costs its own bytes and its references', not the
 *   album's. The index at the front says where everything is, and range
 *   requests fetch the photo and the chain of earlier photos it was
 *   predicted from. A server that ignores ranges sends the whole album,
 *   which still works.
 *
 * - Decoding happens in workers (nvdr-decoder.js), so a page of large
 *   photos keeps scrolling while they decode. While a download streams,
 *   the worker decodes the longest prefix that has arrived each time it
 *   is free; the ones in between are skipped, not queued.
 *
 * - A PNG made by nvdr_png (nvdr-png.js) works as src too, an image or an
 *   album inside it: <nvdr-img src="foto.png">, <nvdr-img src="album.png#2">.
 *   The NVDR file starts at byte 41, so an image inside one still paints
 *   while it downloads; an album inside one is fetched whole, since range
 *   requests would need the PNG's layout.
 *
 * `throttle="bytes-per-second"` slows the download down, to watch the
 * progressive render on a fast connection. The element fires `load` with
 * { detail: { bytes } } when it is done and `error` when it cannot be
 * shown. Deploy nvdr-img.js with nvdr.js, nvdr-wasm.js, nvdr.wasm, nvda.js,
 * nvdrv.js, nvdr-png.js, nvdr-decoder.js, nvdr-worker.js, nvdr-tasks.js and
 * package.json (which says they are ES modules) next to it.
 */
import { paintFitted, shownWidth } from './nvdr.js';
import { decoderFor } from './nvdr-decoder.js';
import { isPng, nvdrInPngPrefix, nvdrFromPng, kindOf } from './nvdr-png.js';

class NvdrImg extends HTMLElement {
    static get observedAttributes() { return ['src']; }

    constructor() {
        super();
        const root = this.attachShadow({ mode: 'open' });
        root.innerHTML = `<style>
            :host { display: inline-block; }
            canvas { display: block; width: 100%; height: auto; }
        </style><canvas role="img"></canvas>`;
        this.canvas = root.querySelector('canvas');
        this.generation = 0;
    }

    connectedCallback() { this.load(); }
    attributeChangedCallback() { if (this.isConnected) this.load(); }

    /* At the size the element is shown, averaged down (see paintFitted):
     * a photo shrunk into a thumbnail keeps its grain as grain. */
    paint(rgb, width, height, fitted, alpha = null) {
        paintFitted(this.canvas, rgb, width, height, fitted, alpha);
    }

    async load() {
        const src = this.getAttribute('src');
        if (!src) return;
        const generation = ++this.generation;
        this.canvas.setAttribute('aria-label', this.getAttribute('alt') || '');
        const hash = src.indexOf('#');
        const url = hash >= 0 ? src.slice(0, hash) : src;
        const which = hash >= 0 ? decodeURIComponent(src.slice(hash + 1)) : null;
        try {
            let bytes;
            if (url.toLowerCase().endsWith('.nvda')) {
                // "#3" is the third photo; anything else is a name. One
                // worker per album URL, so the elements showing photos of
                // one album share the ranges it fetched.
                const key = /^\d+$/.test(which || '') ? Number(which) - 1 : (which || 0);
                const absolute = new URL(url, document.baseURI).href;
                const got = await decoderFor(absolute).run({ op: 'albumImage', url: absolute, which: key,
                                                             fit: shownWidth(this.canvas) });
                if (generation !== this.generation) return;
                if (!got.image) throw new Error('photo did not arrive');
                this.paint(got.image.rgb, got.image.width, got.image.height, got.image.fitted);
                bytes = got.fetched;
            } else {
                bytes = await this.stream(url, generation, which);
            }
            if (generation === this.generation)
                this.dispatchEvent(new CustomEvent('load', { detail: { bytes } }));
        } catch (err) {
            if (generation === this.generation)
                this.dispatchEvent(new CustomEvent('error', { detail: { message: err.message } }));
        }
    }

    /* Fetch a single image, painting prefixes as the worker keeps up; or a
     * PNG carrying an image (painted the same way) or an album (`which`
     * of its photos, once it has all arrived). */
    async stream(url, generation, which) {
        const res = await fetch(url);
        if (!res.ok || !res.body) throw new Error(`HTTP ${res.status}`);
        const total = Number(res.headers.get('Content-Length')) || 0;
        const rate = Number(this.getAttribute('throttle')) || 0;
        const decoder = decoderFor(new URL(url, document.baseURI).href);
        let buf = new Uint8Array(total || 65536), have = 0;
        let busy = null, painted = 0;
        // Where the NVDR is in what arrives: all of it, or inside a PNG.
        let lo = 0, hi = Infinity, png;
        // Decode what has arrived, unless a decode is running: then the
        // next one, when it ends, takes whatever has arrived by then.
        const repaint = () => {
            if (busy || have === painted || generation !== this.generation) return busy;
            if (png === undefined) {
                png = nvdrInPngPrefix(buf, have);
                if (png) { lo = png.start; hi = png.start + png.length; }
            }
            // A PNG laid out otherwise (an editor moved the chunk) waits
            // for its end, and so does an album.
            if (png === undefined || (png === null && isPng(buf.subarray(0, have)))) return busy;
            if (have <= lo + 4 || kindOf(buf.subarray(lo, lo + 4)) === 'NVDA') return busy;
            const upto = have;
            busy = decoder.run({ op: 'decode', bytes: buf.slice(lo, Math.min(upto, hi)), fit: shownWidth(this.canvas) }).then(r => {
                busy = null;
                if (generation !== this.generation) return;
                if (r) this.paint(r.rgb, r.header.width, r.header.height, r.fitted, r.alpha);
                painted = upto;
                return repaint();
            }, err => { busy = null; throw err; });
            return busy;
        };
        const reader = res.body.getReader();
        const t0 = performance.now();
        for (;;) {
            const { done, value } = await reader.read();
            if (done) break;
            if (generation !== this.generation) { reader.cancel(); return have; }
            // Feed large chunks through in slices when throttled, so the
            // progressive render is visible on a fast connection too.
            const step = rate ? Math.max(512, Math.floor(rate / 20)) : value.length;
            for (let off = 0; off < value.length; off += step) {
                const part = value.subarray(off, Math.min(value.length, off + step));
                if (have + part.length > buf.length) {
                    const grown = new Uint8Array(Math.max(buf.length * 2, have + part.length));
                    grown.set(buf.subarray(0, have));
                    buf = grown;
                }
                buf.set(part, have);
                have += part.length;
                if (rate) {
                    const wait = t0 + (have / rate) * 1000 - performance.now();
                    if (wait > 0) await new Promise(r => setTimeout(r, wait));
                }
                repaint();
            }
        }
        // The whole file, once whatever is running has finished.
        while (busy) await busy;
        const inner = isPng(buf.subarray(0, have)) ? nvdrFromPng(buf.subarray(0, have)) : null;
        if (isPng(buf.subarray(0, have)) && !inner) throw new Error('not a PNG carrying an NVDR file');
        if (inner && !png) { png = { start: inner.byteOffset, length: inner.length }; lo = png.start; hi = lo + png.length; painted = 0; }
        if (inner && kindOf(inner) === 'NVDA') {
            await decoder.run({ op: 'put', key: 'album', bytes: inner.slice() });
            const album = await decoder.run({ op: 'albumOpen', key: 'album' });
            const index = /^\d+$/.test(which || '') ? Number(which) - 1 : Math.max(0, album.names.indexOf(which));
            const img = await decoder.run({ op: 'albumDecode', key: 'album', index, fit: shownWidth(this.canvas) });
            if (!img) throw new Error('photo did not arrive');
            if (generation === this.generation) this.paint(img.rgb, img.width, img.height, img.fitted);
            return have;
        }
        await repaint();
        return have;
    }
}

if (!customElements.get('nvdr-img')) customElements.define('nvdr-img', NvdrImg);
