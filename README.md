# NVDR

A still-image and video codec written from scratch in C, with decoders
in the browser that are the same C compiled to WebAssembly, and produce
the same pixels to the bit.
No dependencies beyond libm, zlib and `stb_image.h`; nothing needs a GPU.

- **`.nvdr`** — a picture. A quadtree of leaves of 4 to 32 pixels, each
  predicted and corrected by an integer transform, arithmetic coded.
  Two modes: *progressive* (colour, then coarse texture, then fine: any
  prefix of the file is a whole picture) and *directional* (each leaf
  predicted from its decoded neighbours along 43 modes: the smaller
  file, shown whole).
  A drawn picture (a chart, a screenshot, code, a diagram) is coded
  losslessly when that is smaller: as a *palette* up to 256 colours
  (container 20), or *lossless* with any (container 21: copies of
  neighbours and of earlier runs, a colour cache, prediction), ahead of
  PNG and WebP on some pictures and close behind WebP on others.
  Tuned for the eye by default (`--tune perceptual`): coarser steps
  where a picture is busy, finer where it is smooth, steps that grow
  with frequency, and JPEG XL's XYB colour space (container 22): 20 to
  29% fewer bytes for the same SSIMULACRA2 or Butteraugli, level with
  JPEG XL and AV1 by both on thumbnails and with JPEG XL on camera
  photographs; `--tune psnr` gives the best PSNR instead (and files
  older decoders read).
- **`.nvda`** — an album: pictures in one file, each predicted from the
  one before where that pays.
- **`.nvdrv`** — a sequence: intra, P and B frames over a motion field,
  with an optional sound track.
- Any of them can ride inside an ordinary **PNG** that every viewer
  opens (`nvdr_png`).
- A picture keeps its transparency and its ICC colour profile, and a
  phone photo comes out the way up it was taken.

## Where it stands

Measured, not estimated; `doc/NOTEBOOK.md` has every table and how it was
made. BD-rate, negative meaning NVDR needs fewer bytes:

    stills, directional, six samples*         PSNR-Y   PSNR-RGB
        vs AV1 (libaom), colour halved         +11.3%    -7.9%
        vs AV1 (libaom), colour whole           -3.2%    +5.6%
        vs HEVC (x265), colour halved          -12.2%   -30.5%
        vs HEVC (x265), colour whole           -22.1%   -17.7%
    stills, progressive, five camera photos   vs JPEG          -37%
      (PSNR-Y)                                vs WebP          -20%
                                              vs JPEG XL       level
                                              vs AVIF          +39%
    video, two 48-frame clips at 960x540      vs AV1 (libaom)  +52% and +55%
      (PSNR-Y)                                vs HEVC (x265)   -14% and -18%
                                              vs H.264 (x264)  -40% and -44%

\* Six thumbnails since removed from the repository (their rights were
unknown), against libaom 3.8 at cpu-used 3. `bench/` now holds a
reproducible benchmark on public picture sets against current encoders;
its first results are less favourable (see bench/results/).

NVDR chooses per picture whether to halve the colour; the other codecs
are run both ways, which is why each line comes twice. A drawing, a
chart or a screenshot of up to 256 colours is coded losslessly as a
palette, where it often comes in under PNG.

What that does not say: the test set is small (six thumbnails, five
photographs, a handful of short clips), the encoder optimises PSNR (with
`--tune psnr`, as these were measured; the default spends up to 15% more
for the same PSNR to look better: doc/NOTEBOOK.md, "Perceptual quality" and
"Frequency steps") and
is judged by it, pictures are 8 bits a channel with no HDR, and a
sequence's sound is carried as somebody else's codec, not coded here.

Speed, on four cores: a 768x512 photograph encodes in 0.2 s progressive
and 3 s directional (in slices, one per core); the WebAssembly decoder
takes about 28 ms per megapixel, which is 38 frames a second at 720p
and 17 at 1080p.

Over a link that loses packets and cannot resend, a file in slices with
Reed-Solomon parity by layer arrives whole 80% of the time where a plain
one does 49% (5% loss in bursts), and the worst tenth of the draws show
28 dB instead of 23.

## Build and run

    make                 # the seven tools; needs gcc and zlib
    make wasm            # web/public/nvdr.wasm; needs clang and wasm-ld
    make check           # the regression gate
    make fuzz            # the decoders under ASan and UBSan

    build/nvdr_encode photo.jpg out.nvdr --directional     # in slices, one per core
    build/nvdr_decode out.nvdr out.png --compare photo.jpg
    build/nvdr_batch ~/Photos -r                 # a whole folder, one image per core
    build/nvdr_png out.nvdr share.png            # the same file, as a PNG
    build/nvdr_album pack album.nvda a.jpg b.jpg c.jpg
    build/nvdrv_encode frames/ out.nvdrv --fps 24 --kbps 600 --audio sound.webm
    build/nvdrv_decode out.nvdrv --out played/

    node web/server/server.js       # http://localhost:3000: encode, look, cut, play

Each tool prints its options when run without arguments.

## In a page

    <script type="module" src="nvdr-img.js"></script>
    <nvdr-img src="photo.nvdr"></nvdr-img>

`web/public/nvdr-img.js` decodes in a worker, with the C decoder compiled to
WebAssembly, and shows a progressive file as it arrives. `doc/GUIA.md` lists the files to copy.

## Over a bad link

    build/nvdr_encode photo.jpg out.nvdr --slices 2
    node tools/nvdr_recv.mjs /tmp/rx 5004                    # the receiver
    node tools/nvdr_send.mjs out.nvdr 192.168.0.20 5004      # the sender

Slices keep a lost packet's damage to one band of the picture, parity
(`web/public/nvdr-fec.js`) fills most holes in, and the decoders take the
ranges that never arrived (`nvdr_decode --missing`, `decode()`'s
`holes`) and show the rest.

## Layout

    src/          the codec, by part: common/ (the range coder, grain,
                  restoration, extras, PNG), image/ (stills: nvdr.c and
                  its nvdr_*.inc), video/ (sequences, motion), album/
    tools/        the command-line tools, and the UDP sender and receiver
    web/          public/ (the browser decoders, <nvdr-img>, the pages),
                  wasm/ (the C decoder built for the browser), server/
                  (the demo server)
    tests/        the regression gate, the C-against-WebAssembly
                  cross-checks, the fuzzer, and the test pictures
    bench/        the benchmark against AVIF, JPEG XL, WebP and JPEG, and
                  its results; the video benchmarks
    research/     the scripts behind the notebook's measurements
    doc/          the guide, the project, the flows, the notebook
    archive/      the v9 codec, kept so its numbers stay reproducible
    third_party/  stb_image
    build/        what `make` builds (not versioned)
    data/         photos, clips and sets fetched or made on demand (not
                  versioned; see data/README.md)

## Reading on

- `doc/PROJETO.md` — the project taken apart piece by piece, in plain
  Portuguese: the place to start.
- `doc/GUIA.md` — how to build, run and test everything, in Portuguese.
- `doc/FLUXOS.md` — the main paths through the code as sequence diagrams
  (encoding, decoding in the browser, video, the network), in Portuguese.
- `doc/NOTEBOOK.md` — the measurements, in the order they were made, with
  what was tried and left out. The formats are specified there and in
  the headers: `src/image/nvdr.h`, `src/video/nvdrv.h`, `src/album/nvda.h`.
- `.github/workflows/ci.yml` — what runs on every push: the build, the
  gate, the decoders against each other, a short fuzz.

## Credits

The techniques are other people's, and the notebook says where each
came from: the integer transforms and angular prediction of HEVC, the
smooth and recursive-filter modes, film grain synthesis, restoration
and overlapped motion compensation of AV1, VVC's adaptive loop filter,
LZMA's range coder, Reed-Solomon erasure codes as Rizzo applied them to
packets with Cauchy matrices (Blömer et al.), and Priority Encoding
Transmission (Albanese et al.). `third_party/stb_image.h` is Sean Barrett's.

## Licence

Apache License 2.0 (`LICENSE`): free for any use, commercial included,
with a patent licence from every contributor for what they contributed.
`NOTICE` lists the third-party code and what the licence does not cover
(the pictures in `samples/`). The licence covers this code; it says
nothing about patents others may hold on the techniques above, which a
product would need checked.
