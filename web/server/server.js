/* SPDX-License-Identifier: Apache-2.0 */
const http = require('http');
const fs = require('fs');
const path = require('path');
const { execFile, spawn } = require('child_process');
const os = require('os');
const crypto = require('crypto');
const cluster = require('./cluster');

const PORT = 3000;
const MAX_UPLOAD_BYTES = 64 * 1024 * 1024;

// Whitelist of accepted file extensions. Any other value is rejected
// before reaching the file system — protects shell, sanitize path.
const ALLOWED_EXTS = new Set(['.jpg', '.jpeg', '.png', '.bmp', '.webp', '.gif', '.tga']);

// Video goes through GStreamer (gst-launch-1.0), or through ffmpeg when
// GStreamer is not installed. Both are looked up on PATH unless these say
// otherwise. They run on the machine serving the page, not in the browser.
const VIDEO_EXTS = new Set(['.mp4', '.webm', '.mov', '.mkv', '.avi', '.m4v']);
const MAX_VIDEO_BYTES = 512 * 1024 * 1024;
const GST_LAUNCH = process.env.NVDR_GST_LAUNCH || findGstLaunch();
const FFMPEG = process.env.NVDR_FFMPEG || 'ffmpeg';
const FFPROBE = process.env.NVDR_FFPROBE || 'ffprobe';

// What /png accepts: an NVDR image, album or video, to dress as a PNG.
const NVDR_EXTS = new Set(['.nvdr', '.nvda', '.nvdrv']);

const PUBLIC_DIR = path.join(__dirname, '..', 'public');
/* The tools `make` builds. */
const BIN_DIR = path.join(__dirname, '..', '..', 'build');
const STATIC_TYPES = {
    '.html': 'text/html; charset=utf-8',
    '.js': 'text/javascript; charset=utf-8',
    '.css': 'text/css; charset=utf-8',
    // Encoded media, so a page can use them the way it uses a JPEG.
    '.nvdr': 'application/octet-stream',
    '.nvda': 'application/octet-stream',
    '.nvdrv': 'application/octet-stream',
    // NVDR files dressed as PNGs (tools/nvdr_png.c): <nvdr-img> reads them too.
    '.png': 'image/png',
    // The decoder as WebAssembly (web/public/nvdr.wasm).
    '.wasm': 'application/wasm'
};

// Ensure output dir exists
const outDir = path.join(__dirname, '..', '..', 'data', 'output');
if (!fs.existsSync(outDir)) {
    fs.mkdirSync(outDir, { recursive: true });
}

// B1: extension passed by the client is validated against an allow-list
// to keep it from being interpreted as a shell fragment. Returns null
// on anything other than a known image extension.
function sanitizeExtension(raw, allowed = ALLOWED_EXTS) {
    if (typeof raw !== 'string') return null;
    const ext = raw.trim().toLowerCase();
    if (!allowed.has(ext)) return null;
    if (ext.includes('/') || ext.includes('\\') || ext.includes('\0')) return null;
    return ext;
}

// B2: best-effort cleanup helper. Each cleanup is fire-and-forget unlink;
// failures are logged but do not block the call site.
function safeUnlink(p) {
    fs.unlink(p, (err) => {
        if (err && err.code !== 'ENOENT') {
            console.warn(`Could not delete ${p}: ${err.message}`);
        }
    });
}

// Across platforms the built binaries differ by extension:
//   Windows (gcc/MinGW + `make`):  name.exe
//   Linux/macOS (gcc):              name
// Pick whichever exists. Returning null lets the caller answer with a
// clear 500 rather than an opaque ENOENT.
function findExecutable(dir, name) {
    for (const candidate of [path.join(dir, `${name}.exe`), path.join(dir, name)]) {
        try {
            if (fs.existsSync(candidate)) return candidate;
        } catch (e) { /* permission errors fall through */ }
    }
    return null;
}

/*
 * The Windows installer records where GStreamer went in
 * GSTREAMER_1_0_ROOT_MSVC_X86_64 (or _MINGW_X86_64) but leaves PATH alone,
 * and the macOS framework is off PATH too, so those places come first.
 */
function findGstLaunch() {
    const dirs = process.platform === 'win32'
        ? [...Object.keys(process.env).filter(k => /^GSTREAMER_1_0_ROOT_/i.test(k))
                                      .map(k => path.join(process.env[k], 'bin')),
           'C:\\Program Files\\gstreamer\\1.0\\msvc_x86_64\\bin',
           'C:\\gstreamer\\1.0\\msvc_x86_64\\bin',
           'C:\\gstreamer\\1.0\\mingw_x86_64\\bin']
        : ['/Library/Frameworks/GStreamer.framework/Versions/1.0/bin'];
    for (const dir of dirs) {
        const exe = findExecutable(dir, 'gst-launch-1.0');
        if (exe) return exe;
    }
    return 'gst-launch-1.0';
}

/*
 * Stream an upload to disk, then hand the path to `onReady`.
 *
 * The pipe at the bottom is load-bearing: without it the request body is
 * never consumed, 'finish' never fires, and the connection hangs until the
 * client times out.
 */
function receiveUpload(req, res, onReady,
                       { exts = ALLOWED_EXTS, limit = MAX_UPLOAD_BYTES } = {}) {
    const fileExtension = sanitizeExtension(req.headers['x-file-ext'], exts);
    if (!fileExtension) {
        res.writeHead(400, { 'Content-Type': 'text/plain' });
        res.end('Invalid or missing x-file-ext header');
        return;
    }

    const fileId = crypto.randomUUID();
    const inputPath = path.join(outDir, `temp_${fileId}${fileExtension}`);
    const writeStream = fs.createWriteStream(inputPath);
    let aborted = false;
    let received = 0;

    writeStream.on('error', (err) => {
        aborted = true;
        console.error('Failed to write upload file:', err);
        if (!res.writableEnded) {
            res.writeHead(500);
            res.end('Upload write failed');
        }
        safeUnlink(inputPath);
    });

    req.on('aborted', () => {
        aborted = true;
        writeStream.destroy();
        safeUnlink(inputPath);
    });

    // Guard against unbounded uploads filling the disk.
    req.on('data', (chunk) => {
        received += chunk.length;
        if (received > limit && !aborted) {
            aborted = true;
            writeStream.destroy();
            if (!res.writableEnded) {
                res.writeHead(413, { 'Content-Type': 'text/plain' });
                res.end(`Upload too large (limit ${limit} bytes)`);
            }
            req.destroy();
            safeUnlink(inputPath);
        }
    });

    writeStream.on('finish', () => {
        if (aborted || res.writableEnded) {
            safeUnlink(inputPath);
            return;
        }
        onReady(inputPath, fileId);
    });

    req.pipe(writeStream);
}

/*
 * Run a converter and return its output file as an octet-stream. Every
 * intermediate file is scheduled for deletion whichever way the call
 * goes.
 */
function runConverter(res, { exePath, args, resultPath, artifacts, label }) {
    const cleanupAll = () => setTimeout(() => artifacts.forEach(safeUnlink), 5000);

    execFile(exePath, args, (error, stdout, stderr) => {
        if (error) {
            console.error(`${label} failed:`, error);
            console.error('Stderr:', stderr);
            if (!res.writableEnded) {
                res.writeHead(500);
                res.end(`Conversion failed: ${stderr || error.message}`);
            }
            cleanupAll();
            return;
        }

        fs.readFile(resultPath, (err, data) => {
            if (err) {
                console.error(`Failed to read ${label} output:`, err);
                if (!res.writableEnded) {
                    res.writeHead(500);
                    res.end(`${label} produced no output`);
                }
                cleanupAll();
                return;
            }
            // No Content-Encoding here on purpose: the container already
            // carries each level deflated on its own, and wrapping the whole
            // response in one more stream would undo the property that makes
            // a prefix decodable.
            res.writeHead(200, {
                'Content-Type': 'application/octet-stream',
                'Content-Length': data.length,
                'X-Encoder-Report': Buffer.from(stdout || '', 'utf8').toString('base64')
            });
            res.end(data);
            console.log(`${label} completed. Sent ${data.length} bytes.`);
            cleanupAll();
        });
    });
}

function serveStatic(req, res) {
    const requested = req.url === '/' ? '/index.html' : req.url.split('?')[0];
    const resolved = path.join(PUBLIC_DIR, path.normalize(requested));

    // path.normalize collapses "..", but the containment check is what
    // actually keeps a crafted URL inside web/public/.
    if (!resolved.startsWith(PUBLIC_DIR + path.sep)) {
        res.writeHead(403);
        res.end('Forbidden');
        return;
    }

    const type = STATIC_TYPES[path.extname(resolved).toLowerCase()];
    if (!type) {
        res.writeHead(404);
        res.end('Not found');
        return;
    }

    fs.readFile(resolved, (err, data) => {
        if (err) {
            res.writeHead(404);
            res.end('Not found');
            return;
        }
        // Byte ranges, so a page showing one photo of an album fetches that
        // photo and its references rather than the album (see nvda.js). A
        // single range is all it asks for; anything else gets the file.
        const m = /^bytes=(\d+)-(\d*)$/.exec(req.headers.range || '');
        if (m) {
            const start = Number(m[1]);
            const end = m[2] === '' ? data.length - 1 : Math.min(Number(m[2]), data.length - 1);
            if (start >= data.length || end < start) {
                res.writeHead(416, { 'Content-Range': `bytes */${data.length}` });
                res.end();
                return;
            }
            res.writeHead(206, {
                'Content-Type': type,
                'Content-Range': `bytes ${start}-${end}/${data.length}`,
                'Content-Length': end - start + 1,
                'Accept-Ranges': 'bytes'
            });
            res.end(data.subarray(start, end + 1));
            return;
        }
        res.writeHead(200, { 'Content-Type': type, 'Accept-Ranges': 'bytes' });
        res.end(data);
    });
}

/* An integer header inside [lo, hi], or the default. Headers are untrusted
 * and these end up in argv. */
function intHeader(req, name, def, lo, hi) {
    const raw = req.headers[name];
    if (!/^\d{1,5}$/.test(raw || '')) return def;
    const v = Number(raw);
    return v < lo ? lo : (v > hi ? hi : v);
}

/*
 * The source's frame rate, so the player runs at the speed it was shot.
 * ffprobe prints it as a fraction — 24000/1001 for film on video. Not every
 * ffmpeg install ships ffprobe, so failing that, ffmpeg's own description
 * of the input ("25 fps") is read instead, and 24 is the last resort.
 */
function probeFps(input, done) {
    const accept = (v) => (v >= 1 && v <= 255 ? Math.round(v) : null);
    execFile(FFPROBE, ['-v', 'error', '-select_streams', 'v:0',
                       '-show_entries', 'stream=r_frame_rate', '-of', 'csv=p=0', input],
             { timeout: 30000 }, (err, stdout) => {
        const m = /^(\d+)(?:\/(\d+))?/.exec((stdout || '').trim());
        const fps = !err && m ? accept(Number(m[1]) / Number(m[2] || 1)) : null;
        if (fps) return done(fps);
        // Without an output, ffmpeg describes the input and exits nonzero.
        execFile(FFMPEG, ['-hide_banner', '-i', input], { timeout: 30000 }, (_e, _o, stderr) => {
            const f = /(\d+(?:\.\d+)?) fps/.exec(stderr || '');
            done((f && accept(Number(f[1]))) || 24);
        });
    });
}

function ffmpegFrames(input, framesDir, seconds, maxWidth, done) {
    probeFps(input, (fps) => {
        const args = ['-hide_banner', '-loglevel', 'error', '-i', input,
                      '-map', '0:v:0', '-t', String(seconds), '-frames:v', '900',
                      '-vf', `scale='min(${maxWidth},iw)':-2`,
                      '-compression_level', '1', '-f', 'image2', path.join(framesDir, 'f%04d.png')];
        execFile(FFMPEG, args, { timeout: 300000 }, (err, _out, stderr) => {
            if (err && err.code === 'ENOENT') return done(err);
            if (err) return done(new Error((stderr || err.message).trim()));
            done(null, fps);
        });
    });
}

/*
 * gst-launch-1.0 joins its arguments into one pipeline description and
 * parses that, so a path with a space or a '!' in it would break the
 * pipeline. Paths go in relative to the directory it runs in, where the
 * server names every file itself.
 *
 * There is no ffprobe to ask, so a first pipeline decodes one frame and
 * prints its caps (-v): size and rate are read from the last ones, which
 * come after videoflip has turned the picture the way a phone tagged it.
 */
function gstProbe(input, cwd, done) {
    execFile(GST_LAUNCH, ['-v', 'filesrc', `location=${input}`, '!', 'decodebin', '!',
                          'videoconvert', '!', 'videoflip', 'video-direction=auto', '!',
                          'identity', 'eos-after=1', '!', 'fakesink'],
             { cwd, timeout: 30000, maxBuffer: 4 * 1024 * 1024 }, (err, stdout, stderr) => {
        if (err && err.code === 'ENOENT') return done(err);
        const caps = (stdout || '').split('\n')
            .filter(l => l.includes('GstFakeSink:fakesink0.GstPad:sink: caps')).pop() || '';
        const w = /width=\(int\)(\d+)/.exec(caps), h = /height=\(int\)(\d+)/.exec(caps);
        if (!w || !h) return done(new Error((stderr || (err && err.message) || 'nenhum quadro de vídeo').trim()));
        const r = /framerate=\(fraction\)(\d+)\/(\d+)/.exec(caps);
        done(null, { width: Number(w[1]), height: Number(h[1]), rate: r && +r[2] ? r[1] / r[2] : 0 });
    });
}

/*
 * The same cut as ffmpeg's: the first video stream, frames as the source
 * has them, at most `seconds` of them and never wider than maxWidth, the
 * height following at an even number. A variable rate reads as 0/1 and
 * is taken as 24.
 *
 * identity's eos-after stops the decode, but its count lands a few frames
 * off either way depending on the decoder's threads, so it gets headroom
 * and the frames past the cap are deleted here.
 */
function gstFrames(input, framesDir, seconds, maxWidth, done) {
    const cwd = path.dirname(input);
    const rel = (p) => path.relative(cwd, p).split(path.sep).join('/');
    gstProbe(rel(input), cwd, (err, src) => {
        if (err) return done(err);
        const width = Math.min(maxWidth, src.width);
        const height = Math.max(2, Math.round(src.height * width / src.width / 2) * 2);
        const rate = src.rate >= 1 && src.rate <= 255 ? src.rate : 24;
        const cap = Math.min(900, Math.max(1, Math.round(seconds * rate)));
        const args = ['-q', 'filesrc', `location=${rel(input)}`, '!', 'decodebin', '!',
                      'videoconvert', '!', 'videoflip', 'video-direction=auto', '!',
                      'videoscale', '!', `video/x-raw,width=${width},height=${height}`, '!',
                      'identity', `eos-after=${cap + 8}`, '!',
                      'videoconvert', '!', 'video/x-raw,format=RGB', '!',
                      'pngenc', 'compression-level=1', '!',
                      'multifilesink', `location=${rel(framesDir)}/f%04d.png`];
        execFile(GST_LAUNCH, args, { cwd, timeout: 300000 }, (err2, _out, stderr) => {
            if (err2) return done(new Error((stderr || err2.message).trim()));
            for (const n of fs.readdirSync(framesDir).filter(n => n.endsWith('.png')).sort().slice(cap))
                fs.rmSync(path.join(framesDir, n), { force: true });
            done(null, Math.round(rate));
        });
    });
}

/*
 * GStreamer first. When it is missing, or lacks the plugin for this
 * format (H.264 and HEVC need gst-libav), ffmpeg gets a go if there is
 * one; with neither, GStreamer's own error is the one reported.
 */
function extractFrames(input, framesDir, seconds, maxWidth, done) {
    gstFrames(input, framesDir, seconds, maxWidth, (err, fps) => {
        if (!err) return done(null, fps, 'GStreamer');
        for (const n of fs.readdirSync(framesDir)) fs.rmSync(path.join(framesDir, n), { force: true });
        ffmpegFrames(input, framesDir, seconds, maxWidth, (err2, fps2) => {
            if (!err2) return done(null, fps2, 'ffmpeg');
            if (err2.code !== 'ENOENT') return done(err2, 0, 'ffmpeg');
            done(err, 0, 'GStreamer');
        });
    });
}

/*
 * Video in, sequence out: GStreamer (or ffmpeg) cuts the upload into
 * frames, nvdrv_encode codes them, and the container goes back to the page.
 *
 * Frames are taken as the source has them. Asking for a frame rate makes
 * the cutter duplicate or drop frames to hit it, and a duplicated frame is a
 * perfect prediction — it would make the codec look better than it is.
 * Duration and width are capped because encoding is the slow direction and
 * the frames sit on disk as PNG while it runs.
 */
/*
 * Several still images at once, packed into one .nvda album so each is
 * coded with what the codec learned on the ones before (src/album/nvda.h).
 *
 * The body frames the files itself, so no multipart parser is needed:
 *   u32 count, then per file: u16 name length, UTF-8 name, u32 size, bytes
 * all little-endian. Names reach the file system only as a sanitised
 * basename with a whitelisted extension, inside a directory of our own.
 */
const MAX_ALBUM_BYTES = 256 * 1024 * 1024;
const MAX_ALBUM_IMAGES = 200;

function safeImageName(raw, index, taken) {
    const base = String(raw).split(/[\\/]/).pop().replace(/[\u0000-\u001f:*?"<>|]/g, '_');
    const dot = base.lastIndexOf('.');
    const ext = sanitizeExtension(dot >= 0 ? base.slice(dot) : '');
    if (!ext) return null;
    let stem = base.slice(0, dot).replace(/^\.+/, '').slice(0, 100) || 'imagem';
    let name = stem + ext;
    if (taken.has(name.toLowerCase())) name = `${stem}_${index}${ext}`;
    taken.add(name.toLowerCase());
    return name;
}

function handleAlbum(req, res) {
    const chunks = [];
    let received = 0, aborted = false;
    const fail = (code, text) => {
        aborted = true;
        if (!res.writableEnded) { res.writeHead(code, { 'Content-Type': 'text/plain' }); res.end(text); }
    };
    req.on('data', (chunk) => {
        if (aborted) return;
        received += chunk.length;
        if (received > MAX_ALBUM_BYTES) { fail(413, `Upload too large (limit ${MAX_ALBUM_BYTES} bytes)`); return; }
        chunks.push(chunk);
    });
    req.on('aborted', () => { aborted = true; });
    req.on('end', () => {
        if (aborted) return;
        const body = Buffer.concat(chunks);
        if (body.length < 4) { fail(400, 'Empty album'); return; }
        const count = body.readUInt32LE(0);
        if (!count || count > MAX_ALBUM_IMAGES) { fail(400, `Between 1 and ${MAX_ALBUM_IMAGES} images`); return; }

        const exePath = findExecutable(BIN_DIR, 'nvdr_album');
        if (!exePath) { fail(500, `nvdr_album not found in ${BIN_DIR}. Build it with \`make\`.`); return; }

        const dir = fs.mkdtempSync(path.join(outDir, 'album_'));
        const cleanup = () => setTimeout(() => fs.rm(dir, { recursive: true, force: true }, () => {}), 5000);
        const files = [], taken = new Set();
        let at = 4;
        for (let i = 0; i < count; i++) {
            if (at + 2 > body.length) { cleanup(); fail(400, 'Truncated album upload'); return; }
            const nl = body.readUInt16LE(at); at += 2;
            if (nl > 1024 || at + nl + 4 > body.length) { cleanup(); fail(400, 'Truncated album upload'); return; }
            const name = safeImageName(body.toString('utf8', at, at + nl), i, taken); at += nl;
            const size = body.readUInt32LE(at); at += 4;
            if (at + size > body.length) { cleanup(); fail(400, 'Truncated album upload'); return; }
            if (!name) { cleanup(); fail(400, 'Unsupported image type in album'); return; }
            const file = path.join(dir, name);
            fs.writeFileSync(file, body.subarray(at, at + size));
            files.push(file);
            at += size;
        }
        const out = path.join(dir, 'album.nvda');
        const args = ['pack', out, ...files];
        const q = req.headers['x-q'];
        if (/^[1-9]\d{0,3}$/.test(q || '')) args.push('--q', q);
        console.log(`Album of ${count} images...`);
        runConverter(res, { exePath, args, resultPath: out, artifacts: [], label: 'Album' });
        // The directory goes once the answer is out, not on a timer that a
        // long encode could outrun.
        res.on('close', cleanup);
    });
}

/* The page's video options, as nvdrv_encode's arguments: B frames
 * between anchors (0 for a live-style stream of P frames), the anchors a
 * P frame may predict from, and --fast. Headers are untrusted, so each is
 * read as a bounded integer or a fixed word. */
function videoOptions(req) {
    const args = [];
    if (req.headers['x-bframes']) args.push('--bframes', String(intHeader(req, 'x-bframes', 7, 0, 15)));
    // "2e": two anchors, chosen from their predictions instead of by coding the frame both ways.
    if (req.headers['x-refs'] === '2e') args.push('--refs', '2', '--refs-estimate');
    else if (req.headers['x-refs']) args.push('--refs', String(intHeader(req, 'x-refs', 2, 1, 2)));
    if (req.headers['x-fast'] === '1') args.push('--fast');
    return args;
}

/*
 * The frames into a sequence: nvdrv_encode codes its GOPs on every core
 * here, or, with NVDR_WORKERS naming other machines running web/server/worker.js,
 * web/server/cluster.js shares them out (see "Vários computadores" in doc/GUIA.md).
 */
function encodeVideo(encoder, framesDir, outPath, args, done) {
    const alone = () => execFile(encoder, [framesDir, outPath, ...args],
                                 { timeout: 900000, maxBuffer: 8 * 1024 * 1024 }, done);
    // A target rate is found by probing the whole sequence: on this machine.
    if (args.includes('--kbps')) return alone();
    cluster.encodeShared(encoder, framesDir, outPath, args).then(
        (report) => (report === null ? alone() : done(null, report, '')),
        (err) => done(err, '', err.message));
}

/*
 * The upload's sound for the stretch that was coded, as Opus in WebM,
 * after the frames (SOUND in nvdrv.h). Only ffmpeg does this; without it,
 * or without a sound track in the upload, the sequence stays silent.
 */
/* The sound alone, into `${outPath}.webm` (null when there is none): it
 * runs while the frames are coded, and is appended after them. */
function soundOf(input, outPath, seconds, done) {
    const sound = `${outPath}.webm`;
    execFile(FFMPEG, ['-hide_banner', '-loglevel', 'error', '-y', '-i', input, '-t', String(seconds), '-vn',
                      '-c:a', 'libopus', '-b:a', '64k', '-f', 'webm', sound], { timeout: 120000 },
             (err) => done(err ? null : sound));
}

function appendSound(outPath, sound, done) {
    let added = false;
    try {
        const data = sound ? fs.readFileSync(sound) : null;
        if (data && data.length > 200) {
            const mime = Buffer.from('audio/webm'), len = Buffer.alloc(4);
            len.writeUInt32LE(data.length);
            fs.appendFileSync(outPath, Buffer.concat([Buffer.from([0xff]), Buffer.from('NVAU'),
                                                      Buffer.from([mime.length]), mime, len, data]));
            added = true;
        }
    } catch { /* silent */ }
    if (sound) safeUnlink(sound);
    done(added);
}

function handleVideo(req, res) {
    const seconds = intHeader(req, 'x-seconds', 5, 1, 30);
    const maxWidth = intHeader(req, 'x-max-width', 1280, 64, 3840);
    // The intra frames' step; P frames take 1.6 times it and each level of
    // B frames 1.65 times more (q_for() in nvdrv.c). 17 is
    // the page's "Alta": the encoder's own default of 24 left grass and
    // skin visibly soft on a 720p clip.
    const q = intHeader(req, 'x-q', 17, 4, 200);

    receiveUpload(req, res, (inputPath, fileId) => {
        const outPath = path.join(outDir, `temp_${fileId}.nvdrv`);
        const framesDir = fs.mkdtempSync(path.join(outDir, `frames_${fileId}_`));
        const cleanup = () => setTimeout(() => {
            safeUnlink(inputPath);
            safeUnlink(outPath);
            fs.rm(framesDir, { recursive: true, force: true }, () => {});
        }, 5000);
        const fail = (code, text) => {
            console.error(`Video: ${text}`);
            if (!res.writableEnded) {
                res.writeHead(code, { 'Content-Type': 'text/plain; charset=utf-8' });
                res.end(text);
            }
            cleanup();
        };

        const encoder = findExecutable(BIN_DIR, 'nvdrv_encode');
        if (!encoder) return fail(500, `nvdrv_encode não encontrado em ${BIN_DIR}. Rode \`make\`.`);

        console.log(`Video: extracting up to ${seconds}s at <=${maxWidth}px...`);
        extractFrames(inputPath, framesDir, seconds, maxWidth, (err, fps, tool) => {
            if (err && err.code === 'ENOENT') {
                return fail(501, 'Nem GStreamer nem ffmpeg encontrados no PATH do servidor. Instale o ' +
                                 'GStreamer (gst-launch-1.0) ou o ffmpeg, ou aponte NVDR_GST_LAUNCH ' +
                                 'ou NVDR_FFMPEG para o executável.');
            }
            if (err) return fail(422, `${tool} não conseguiu ler o vídeo: ${err.message}`);

            const frames = fs.readdirSync(framesDir).filter(n => n.endsWith('.png')).length;
            if (!frames) return fail(422, `${tool} não extraiu nenhum quadro.`);
            console.log(`Video: ${frames} frames at ${fps} fps via ${tool}, encoding...`);

            // A target rate, when the page asks for one, takes the quality's place.
            const kbps = /^[1-9]\d{1,5}$/.test(req.headers['x-kbps'] || '') ? ['--kbps', req.headers['x-kbps']] : [];
            // The sound is cut while the frames are coded, not after.
            const wantSound = req.headers['x-sound'] !== '0';
            let sound = undefined, soundWait = null;
            if (wantSound) soundOf(inputPath, outPath, seconds, (snd) => {
                sound = snd;
                if (soundWait) soundWait();
            });
            const soundReady = (cb) => (!wantSound || sound !== undefined) ? cb() : (soundWait = cb);
            encodeVideo(encoder, framesDir, outPath, ['--fps', String(fps), '--q', String(q), ...kbps, ...videoOptions(req)],
                        (err2, stdout, stderr2) => {
                if (err2) {
                    soundReady(() => { if (sound) safeUnlink(sound); });
                    return fail(500, `nvdrv_encode falhou: ${(stderr2 || err2.message).trim()}`);
                }
                const withSound = !wantSound ? (cb) => cb(false)
                                             : (cb) => soundReady(() => appendSound(outPath, sound, cb));
                withSound(() => fs.readFile(outPath, (err3, data) => {
                    if (err3) return fail(500, 'nvdrv_encode não produziu saída');
                    // The per-frame report runs a line per frame; keep
                    // its head and its summary so the header stays small.
                    let lines = (stdout || '').trim().split('\n');
                    if (lines.length > 60)
                        lines = [...lines.slice(0, 42), `  … ${lines.length - 50} quadros …`, ...lines.slice(-8)];
                    res.writeHead(200, {
                        'Content-Type': 'application/octet-stream',
                        'Content-Length': data.length,
                        'X-Encoder-Report': Buffer.from(lines.join('\n'), 'utf8').toString('base64'),
                        'X-Frames': String(frames),
                        'X-Fps': String(fps)
                    });
                    res.end(data);
                    console.log(`Video: sent ${data.length} bytes for ${frames} frames.`);
                    cleanup();
                }));
            });
        });
    }, { exts: VIDEO_EXTS, limit: MAX_VIDEO_BYTES });
}

/*
 * A whole folder, coded on this machine by nvdr_batch: the body is JSON,
 * { dir, out, recursive, as }, the coding options come as the image tab's
 * headers, and the answer is nvdr_batch's report, a line per image as it
 * finishes, which the page turns into a progress bar. It reads and writes
 * folders of the machine serving the page, so it answers only requests
 * from that machine. Closing the request stops the run; what was done
 * stays done, and a new run skips it.
 */
const LOOPBACK = new Set(['127.0.0.1', '::1', '::ffff:127.0.0.1']);
const LOCAL_NAMES = new Set(['localhost', '127.0.0.1', '[::1]']);

/*
 * Whether a request for /batch or /pick-folder really comes from this
 * server's own page. Coming from this machine is not enough: any site the
 * user has open sends its requests from here too. So also:
 *  - the Host is localhost, 127.0.0.1 or [::1], never a name an attacker's
 *    DNS points at 127.0.0.1 (DNS rebinding);
 *  - the Origin, when the browser sends one, is this server's;
 *  - it carries the header x-nvdr-local, which a page of another origin
 *    cannot send without asking first (CORS preflight), and this server
 *    never says yes.
 * Answers null when it does, or why not.
 */
function notFromOwnPage(req) {
    if (!LOOPBACK.has(req.socket.remoteAddress)) return 'só funciona com a página aberta na própria máquina (localhost).';
    const hostName = (h) => { try { return new URL(`http://${h}`).hostname; } catch { return null; } };
    if (!LOCAL_NAMES.has(hostName(req.headers.host || ''))) return 'pedido para outro endereço que não localhost.';
    const origin = req.headers.origin;
    if (origin !== undefined) {
        let o = null;
        try { o = new URL(origin); } catch { /* "null" and the like */ }
        if (!o || o.protocol !== 'http:' || o.host !== req.headers.host) return 'pedido vindo de outro site.';
    }
    if (req.headers['x-nvdr-local'] !== '1') return 'pedido sem a marca da página do NVDR.';
    return null;
}

/* Whether `p` is `dir` or inside it (case aside on Windows). */
function isInside(p, dir) {
    const norm = (x) => (process.platform === 'win32' ? x.toLowerCase() : x);
    const rel = path.relative(norm(dir), norm(p));
    return rel === '' || (!rel.startsWith('..') && !path.isAbsolute(rel));
}

function handleBatch(req, res) {
    const refuse = (code, text) => {
        if (!res.writableEnded) {
            res.writeHead(code, { 'Content-Type': 'text/plain; charset=utf-8' });
            res.end(text);
        }
    };
    const why = notFromOwnPage(req);
    if (why) return refuse(403, `Codificar uma pasta: ${why}`);
    let body = '';
    req.on('data', (c) => { body += c; if (body.length > 65536) req.destroy(); });
    req.on('end', () => {
        let job;
        try { job = JSON.parse(body); } catch { return refuse(400, 'Pedido inválido.'); }
        const home = (p) => typeof p === 'string' && p.trim()
            ? path.resolve(p.trim().replace(/^~(?=$|[\/\\])/, os.homedir())) : null;
        const dir = home(job.dir), out = home(job.out);
        if (!dir) return refuse(400, 'Indique o caminho da pasta.');
        let st;
        try { st = fs.statSync(dir); } catch { return refuse(400, `A pasta ${dir} não existe.`); }
        if (!st.isDirectory()) return refuse(400, `${dir} não é uma pasta.`);
        // Never into the folder this server publishes: what is written there
        // anyone who can reach the server could download.
        const real = (p) => { try { return fs.realpathSync(p); } catch { return p; } };
        const dest = real(out || path.join(dir, 'nvdr'));
        if (isInside(dest, real(PUBLIC_DIR))) {
            return refuse(400, `Não salvo em ${dest}: é a pasta que o servidor publica. Escolha outra em "Salvar em".`);
        }
        const exe = findExecutable(BIN_DIR, 'nvdr_batch');
        if (!exe) {
            return refuse(500, `nvdr_batch não encontrado em ${BIN_DIR}. Rode \`make\` na pasta do projeto, ` +
                               'veja se o nvdr_batch compilou sem erro e reinicie o servidor.');
        }

        const args = [dir];
        if (out) args.push(out);
        if (job.recursive) args.push('-r');
        if (['nvdr', 'png', 'both'].includes(job.as)) args.push('--as', job.as);
        if (req.headers['x-q']) args.push('--q', String(intHeader(req, 'x-q', 24, 1, 4095)));
        if (req.headers['x-mode'] === 'progressive') args.push('--progressive');
        else if (req.headers['x-fast'] === '1') args.push('--fast');
        // As the image tab: automatic, none (the smaller file) or every N rows of tiles.
        if (/^(auto|0|[1-9]\d{0,2})$/.test(req.headers['x-slices'] || '')) args.push('--slices', req.headers['x-slices']);
        if (['off', 'auto', 'on'].includes(req.headers['x-grain'])) args.push('--grain', req.headers['x-grain']);
        // The PNG's preview, as /png makes it: a fixed size holds (no budget).
        if (req.headers['x-preview']) {
            args.push('--preview', String(intHeader(req, 'x-preview', 640, 0, 4096)), '--budget', '0');
        }
        if (req.headers['x-dither']) args.push('--dither', String(intHeader(req, 'x-dither', 75, 0, 100)));

        console.log(`Batch: ${exe} ${args.join(' ')}`);
        const child = spawn(exe, args, { stdio: ['ignore', 'pipe', 'pipe'] });
        res.writeHead(200, { 'Content-Type': 'text/plain; charset=utf-8', 'Cache-Control': 'no-store' });
        child.stdout.on('data', (c) => res.write(c));
        child.stderr.on('data', (c) => res.write(c));
        child.on('error', (err) => res.end(`ERRO: ${err.message}\n`));
        child.on('close', (code) => res.end(code === 0 ? '' : `(nvdr_batch terminou com código ${code})\n`));
        // The page stopped it, or went away.
        res.on('close', () => { if (child.exitCode === null) child.kill(); });
    });
}

/*
 * The folder picker of the machine serving the page, for the folder mode's
 * paths: a browser can let a page read a folder but never tell it where the
 * folder is, so the server asks its own desktop. Answers { path } (empty
 * when cancelled) or { error }. Loopback only, like /batch.
 */
function pickFolderCommand(title, start) {
    if (process.platform === 'win32') {
        // A top-most owner window, or the dialog opens behind the browser.
        const ps = [
            'Add-Type -AssemblyName System.Windows.Forms',
            '[Console]::OutputEncoding = [Text.Encoding]::UTF8',
            '$f = New-Object System.Windows.Forms.FolderBrowserDialog',
            '$f.Description = $env:NVDR_PICK_TITLE',
            '$f.ShowNewFolderButton = $true',
            'if ($env:NVDR_PICK_START -and (Test-Path -LiteralPath $env:NVDR_PICK_START)) { $f.SelectedPath = $env:NVDR_PICK_START }',
            '$o = New-Object System.Windows.Forms.Form -Property @{ TopMost = $true; ShowInTaskbar = $false }',
            'if ($f.ShowDialog($o) -eq [System.Windows.Forms.DialogResult]::OK) { [Console]::Out.Write($f.SelectedPath) }',
        ].join('; ');
        return ['powershell.exe', ['-NoProfile', '-STA', '-NonInteractive', '-Command', ps]];
    }
    if (process.platform === 'darwin') {
        const script = 'set p to "" \n' +
            'try\n set p to POSIX path of (choose folder with prompt (system attribute "NVDR_PICK_TITLE"))\n' +
            'end try\n return p';
        return ['osascript', ['-e', script]];
    }
    for (const dir of (process.env.PATH || '').split(path.delimiter)) {
        if (dir && fs.existsSync(path.join(dir, 'zenity'))) {
            return ['zenity', ['--file-selection', '--directory', `--title=${title}`,
                               ...(start ? [`--filename=${start.replace(/\/?$/, '/')}`] : [])]];
        }
        if (dir && fs.existsSync(path.join(dir, 'kdialog'))) {
            return ['kdialog', ['--getexistingdirectory', start || os.homedir(), '--title', title]];
        }
    }
    return null;
}

function handlePickFolder(req, res) {
    const answer = (code, obj) => {
        if (!res.writableEnded) {
            res.writeHead(code, { 'Content-Type': 'application/json; charset=utf-8', 'Cache-Control': 'no-store' });
            res.end(JSON.stringify(obj));
        }
    };
    const why = notFromOwnPage(req);
    if (why) return answer(403, { error: `Escolher uma pasta: ${why}` });
    let body = '';
    req.on('data', (c) => { body += c; if (body.length > 8192) req.destroy(); });
    req.on('end', () => {
        let job = {};
        try { job = JSON.parse(body || '{}'); } catch { /* no title, no start */ }
        const title = typeof job.title === 'string' && job.title ? job.title.slice(0, 200) : 'Escolha uma pasta';
        let start = typeof job.start === 'string' ? job.start.trim().replace(/^~(?=$|[\/\\])/, os.homedir()) : '';
        if (start) { try { if (!fs.statSync(start).isDirectory()) start = ''; } catch { start = ''; } }
        const cmd = pickFolderCommand(title, start);
        if (!cmd) {
            return answer(501, { error: 'Nenhum seletor de pastas nesta máquina (instale o zenity ou o kdialog). Digite o caminho.' });
        }
        const env = { ...process.env, NVDR_PICK_TITLE: title, NVDR_PICK_START: start };
        execFile(cmd[0], cmd[1], { env, timeout: 10 * 60 * 1000, windowsHide: true, encoding: 'utf8' },
                 (err, stdout) => {
            let picked = (stdout || '').trim();
            // macOS ends a folder with '/'; a drive or the root keeps it.
            if (/.[\/\\]$/.test(picked) && !/^[A-Za-z]:\\$/.test(picked)) picked = picked.slice(0, -1);
            // zenity and kdialog say "cancelled" by exiting 1 with nothing printed.
            if (err && !picked && err.code !== 1) return answer(500, { error: `O seletor de pastas falhou: ${err.message}` });
            answer(200, { path: picked });
        });
    });
}

const server = http.createServer((req, res) => {
    if (req.method === 'GET') {
        serveStatic(req, res);
        return;
    }

    if (req.method !== 'POST') {
        res.writeHead(404);
        res.end('Not found');
        return;
    }

    if (req.url === '/album') {
        handleAlbum(req, res);
        return;
    }

    if (req.url === '/video') {
        handleVideo(req, res);
        return;
    }

    if (req.url === '/batch') {
        handleBatch(req, res);
        return;
    }

    if (req.url === '/pick-folder') {
        handlePickFolder(req, res);
        return;
    }

    if (req.url === '/png') {
        receiveUpload(req, res, (inputPath, fileId) => {
            const outPng = path.join(outDir, `temp_${fileId}.png`);
            const artifacts = [inputPath, outPng];
            const exePath = findExecutable(BIN_DIR, 'nvdr_png');
            if (!exePath) {
                if (!res.writableEnded) {
                    res.writeHead(500);
                    res.end(`nvdr_png not found in ${BIN_DIR}. Build it with \`make\`.`);
                }
                setTimeout(() => artifacts.forEach(safeUnlink), 5000);
                return;
            }
            const args = [inputPath, outPng];
            // nvdr_png sizes the preview to its budget unless told a size,
            // which then holds (no budget).
            if (req.headers['x-preview']) {
                args.push('--preview', String(intHeader(req, 'x-preview', 640, 0, 4096)), '--budget', '0');
            }
            if (req.headers['x-dither']) args.push('--dither', String(intHeader(req, 'x-dither', 75, 0, 100)));
            runConverter(res, { exePath, args, resultPath: outPng, artifacts, label: 'PNG' });
        }, { exts: NVDR_EXTS });
        return;
    }

    if (req.url === '/nvdr') {
        const quality = req.headers['x-q'];
        const grain = req.headers['x-grain'];

        receiveUpload(req, res, (inputPath, fileId) => {
            const outNvdr = path.join(outDir, `temp_${fileId}.nvdr`);
            const artifacts = [inputPath, outNvdr];

            const exePath = findExecutable(BIN_DIR, 'nvdr_encode');
            if (!exePath) {
                console.error('PRS encode failed: nvdr_encode not found');
                if (!res.writableEnded) {
                    res.writeHead(500);
                    res.end(`nvdr_encode not found in ${BIN_DIR}. Build it with \`make\`.`);
                }
                setTimeout(() => artifacts.forEach(safeUnlink), 5000);
                return;
            }

            const args = [inputPath, outNvdr];
            // Only forward options that match the encoder's own grammar —
            // a header is untrusted input, and these reach argv directly.
            if (/^[1-9]\d{0,3}$/.test(quality || '')) args.push('--q', quality);
            if (['off', 'auto', 'on'].includes(grain)) args.push('--grain', grain);
            // Directional prediction: the smaller file, shown whole rather
            // than built up layer by layer; --fast only means anything there.
            if (req.headers['x-mode'] === 'directional') {
                args.push('--directional');
                if (req.headers['x-fast'] === '1') args.push('--fast');
            }
            // Slices: restart points for links that lose packets, and what
            // lets the encoder use every core on one picture.
            if (/^(auto|[1-9]\d{0,2})$/.test(req.headers['x-slices'] || '')) args.push('--slices', req.headers['x-slices']);

            console.log(`PRS encode for ${inputPath}...`);
            runConverter(res, {
                exePath, args, resultPath: outNvdr, artifacts, label: 'PRS'
            });
        });
        return;
    }

    res.writeHead(404);
    res.end('Not found');
});

// This machine only, unless asked: the page encodes whatever it is sent
// and has no password. `node web/server/server.js --lan` (or NVDR_HOST=0.0.0.0)
// opens it to the network, for a phone or another computer.
const HOST = process.env.NVDR_HOST || (process.argv.includes('--lan') ? '0.0.0.0' : '127.0.0.1');
server.listen(PORT, HOST, () => {
    console.log(`\n==========================================`);
    console.log(`🚀 NVDR server running!`);
    console.log(`➡️  http://localhost:${PORT}/`);
    console.log(HOST === '127.0.0.1' ? `🔒 só nesta máquina (para abrir na rede: node web/server/server.js --lan)`
                                     : `🌐 aberto na rede em ${HOST}:${PORT}, sem senha`);
    console.log(`🎞️  vídeo: ${GST_LAUNCH} (ou ${FFMPEG})`);
    if (cluster.WORKERS.length) console.log(`🖥️  trechos de vídeo também em: ${cluster.WORKERS.join(', ')}`);
    console.log(`==========================================\n`);
});
