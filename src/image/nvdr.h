/* SPDX-License-Identifier: Apache-2.0 */
/*
 * NVDR — still images, format v10: the quadtree as the partition of a
 * transform.
 *
 * WHAT CHANGED FROM v9, AND WHY
 * -----------------------------
 * Up to v9 an image was a stack of flat rectangles, each level a finer
 * quadtree with a colour correction per rectangle. Measured against a
 * DCT at the same size it was 6 to 11 dB behind on every sample, and the
 * reason was structural: a flat rectangle cannot hold texture finer than
 * the smallest tile, so the finest level spent most of the file
 * subdividing into grain (see doc/NOTEBOOK.md, "A texture layer, measured"). v9
 * lives on in archive/nvdr_v9 so the numbers measured with it stay
 * reproducible.
 *
 * In v10 the quadtree keeps its job of deciding where detail is, and each
 * of its leaves carries two things:
 *
 *   - a colour, predicted from the neighbouring leaves and corrected by a
 *     small delta. A leaf with nothing else is exactly a v9 rectangle.
 *   - optionally, texture: the DCT of what the flat colour misses, at the
 *     leaf's own size (4, 8, 16 or 32 pixels square).
 *
 * The encoder chooses the tree by rate and distortion: a node splits only
 * when its four children, coded for real against the adaptive models,
 * cost less in error + lambda * bits than the node coded whole.
 *
 * THREE LAYERS, AND THE TRUNCATION GUARANTEE
 * ------------------------------------------
 * Layer 0 is the tree and every leaf's colour: a complete picture of flat
 * rectangles on its own. Layer 1 is every leaf's low-frequency texture,
 * layer 2 the rest (format v11; the split is `band`). Each is one
 * arithmetic stream, coded 32x32 tile by tile in raster order, and a
 * stream cut short decodes every tile that arrived whole. A tile of layer
 * 0 that did not arrive is painted neutral grey; a tile of a texture layer
 * that did not arrive shows what the layer before gave it. So any prefix
 * of the file past the header decodes, and every further byte adds to it,
 * and since the coarse texture of the whole picture comes before any of
 * its detail, a half-delivered file is sharp everywhere rather than at the
 * top.
 *
 * That guarantee costs one thing. A leaf's colour is predicted from the
 * flat colours around it, never from their texture, so that layer 0
 * decodes without layer 1. Predicting from the full reconstruction would
 * be slightly better and would make layer 0 depend on layer 1.
 *
 * EXACTNESS
 * ---------
 * The C decoder and the browser's must produce the same pixels, and a
 * video's predicted frames are added to what the decoder holds, so a
 * one-bit difference compounds. Everything the decoder computes is
 * integer: the inverse transform is HEVC's integer approximation of the
 * DCT with fixed shifts, the colour conversion is fixed point, and the
 * prediction is an integer mean. The forward transform only runs in the
 * encoder and is free to use floating point.
 */
#ifndef NVDR_H
#define NVDR_H

#include <stdint.h>
#include <stddef.h>

/* ---------------------------------------------------------------- image */

typedef struct {
    unsigned char* pixels;   /* RGB, row-major, 3 bytes per pixel */
    int width, height;
} NvdrImage;

int  nvdr_image_load(NvdrImage* img, const char* path);
/* The same pixels turned the way EXIF orientation `o` (1 to 8) says they
 * are seen; what nvdr_image_load() does with the file's own. */
int  nvdr_image_orient(NvdrImage* img, int o);
int  nvdr_exif_orientation(const char* path);
int  nvdr_image_write_ppm(const NvdrImage* img, const char* path);
int  nvdr_image_write_png(const NvdrImage* img, const char* path);
/* PNG when the path ends in .png, PPM otherwise. */
int  nvdr_image_write(const NvdrImage* img, const char* path);
void nvdr_image_free(NvdrImage* img);
double nvdr_psnr(const NvdrImage* a, const NvdrImage* b);

/* --------------------------------------------------------------- config */

#define NVDR_LAYERS      3
#define NVDR_MIN_BLOCK   4
#define NVDR_MAX_BLOCK   32

typedef struct {
    /* Quantiser step for luma, in orthonormal DCT units. It is the one
     * quality knob: halving it costs roughly twice the bytes and buys
     * about 5 dB. Tuned for the eye (aq, hf_weight, fq_*, xyb) the step
     * used is 13/16 of it, so a q gives about the bytes it gives tuned
     * for PSNR (nvdr_encode_mem_ctx()). */
    int   q;
    /* Chroma's step relative to luma's. */
    float chroma_q;
    /* How far below one half a coefficient must fall to round to zero.
     * 0 rounds to nearest; larger values trade small coefficients for
     * bytes. */
    float deadzone;
    /* Choose every texture level by rate-distortion against the models
     * (see rdoq() in nvdr.c) instead of rounding with `deadzone`. */
    int   rdoq;
    /* Predict each leaf from its neighbours' full reconstruction, along
     * one of NVDR_MODES modes chosen per leaf (see dir_predict() in
     * nvdr.c). The picture is then no longer progressive: colour and
     * texture are decoded together, leaf by leaf, in one texture layer
     * (band is forced to 0). For a sequence's intra frames, which are
     * never shown half-arrived. Flagged in the header. */
    int   directional;
    /* A picture this one is predicted from, the same size (RGB): a
     * sequence's motion-compensated prediction. Each leaf is then
     * predicted from it (mode INTER) or from its own decoded neighbours
     * along a direction, as `directional` does, which it implies. The
     * decoder needs the same picture: see nvdr_decode_mem_base(). */
    const NvdrImage* base;
    /* With directional prediction (or a base), let each leaf of 16 pixels
     * or less choose its transform: the DCT, a DST-VII along either axis
     * or both, or none (see TRANSFORM TYPES in nvdr.c). Flagged in the
     * header; it has no effect on progressive pictures. */
    int   adaptive_tx;
    int   halves;          /* with directional, try cutting nodes in two (default 1) */
    /* With adaptive_tx, how many of a leaf's modes, the cheapest with the
     * DCT, also try the other transform types; 0 (the default) tries them
     * on every mode tried. 2 encodes 2.7 times faster for 0.8% more bytes
     * (the samples, directional): what --fast sets. */
    int   tx_modes;
    /* Rank a leaf's modes and types on levels rounded with the dead zone
     * instead of chosen by RDOQ, which then runs only on the finalists
     * coded in full (try_modes()): 26% faster with --fast for 0.1% more
     * on PSNR-Y and 0.4% on PSNR-RGB, 35% faster without it for 0.5% and
     * 0.8%. --fast sets it. */
    int   fast_rank;
    /* How hard a picture coded on its own (a still, a sequence's intra
     * frame) searches its leaves' modes and transform types: 3 tries
     * them all as before; 2, the default, prunes where it costs nothing
     * (see SEARCH EFFORT in nvdr_encode.inc), about 2.4 times faster. */
    int   effort;
    /* lambda = lambda_k * q^2, the slope the split decision weighs bits
     * against squared error at. */
    float lambda_k;
    int   max_block;   /* 4..32, a power of two: the tile size */
    int   min_block;   /* 4..max_block */
    /* The image is a residual centred on 128, as a sequence's predicted
     * frames are. Every leaf's colour is then predicted as 128 rather than
     * from its neighbours: a residual's neighbours say nothing about it,
     * and on the clean clip predicting from them cost 13% more colour
     * bytes and 5% more texture bytes. Carried in the header's flags. */
    int   residual;
    /* Filter the seams between leaves after decoding (see deblock() in
     * nvdr.c). Carried in the header's flags. */
    int   deblock;
    /* Fit a restoration filter to the decoded picture and send it (see
     * restore.c): the decoder applies it after deblocking, so in a
     * sequence later frames predict from the restored picture. Kept per
     * component only where it pays for its bytes. Carried in the header's
     * flags; never on a residual. */
    int   restore;
    /* In a residual, how readily a leaf is left uncorrected, as a multiple
     * of lambda: its bits are weighed at skip_k * lambda against the error
     * it would remove. 0 codes every leaf. */
    float skip_k;
    /* Where texture splits between its two layers: low frequencies are
     * u + v <= max(1, n * band / 32) in an n x n leaf. 0 keeps all texture
     * in one layer (see band_split() in nvdr.c). */
    int   band;
    /* Colour at half resolution each way (4:2:0): Cb and Cr get their own
     * quadtree over a half-size canvas, tile by tile after luma's, and the
     * decoder scales them back up. Carried in the header's flags. Needs
     * max_block of 8 or more. NVDR_CHROMA_AUTO (the default) picks per
     * image: see nvdr_encode_mem_ctx(). */
    int   chroma420;
    /* Film grain synthesis (see grain.c): the encoder takes the sensor
     * noise out, codes the clean picture, and stores 22 bytes that let the
     * decoder lay statistically the same grain back over it. NVDR_GRAIN_OFF,
     * _AUTO (only when the picture is measurably noisy) or _ON. Carried in
     * the header's flags. */
    int   grain;
    /* A step offset per tile (max_block square, raster order), in sixths
     * of a doubling, -12 to 12; NULL for none. Carried in layer 0 at the
     * start of each tile, flagged in the header. */
    const int8_t* tile_q;
    /* Adaptive quantisation: with no tile_q given, set the tile offsets
     * from each tile's luma activity, `aq` sixths of a doubling of the
     * step per doubling of its variance against the picture's mean
     * (busy tiles coarser, smooth ones finer; see ADAPTIVE QUANTISATION
     * in nvdr_encode.inc). 0, the default here, leaves every tile at the
     * header's step; the still tools use NVDR_AQ_DEFAULT. Never on a
     * residual or a picture predicted from a base. */
    float aq;
    /* With rdoq, weigh a texture level's error by 1 / (1 + hf_weight
     * (u^2 + v^2)) at frequency (u, v), 0 to 1 each way: fine detail the
     * eye sees less of is the first to go (see rdoq() in
     * nvdr_encode.inc). Encoder only. 0, the default here, weighs every
     * frequency alike; the still tools use NVDR_HF_DEFAULT. Never on a
     * residual or a picture predicted from a base. */
    float hf_weight;
    /* Steps that grow with frequency, luma's and colour's strength, 0 to
     * 15 (FREQUENCY STEPS in nvdr_planes.inc): container v22 (v23 with
     * version 18's priors), which decoders before it refuse. 0, the
     * default, keeps every step flat. Pictures only: never a residual,
     * one predicted from a base, or a sequence's frame. */
    int   fq_luma, fq_chroma;
    /* Code the planes in XYB, JPEG XL's colour space, instead of YCbCr
     * (XYB in nvdr_transform.inc): container v22 or v23. 0, the default
     * here; the still tools turn it on. Pictures only, and never with
     * grain synthesis, which is measured in YCbCr. */
    int   xyb;
    /* Restart points: every `slices` rows of tiles start a slice, whose
     * part of each layer is a stream of its own, coded from the models as
     * they stood at the start of the picture, with colours predicted
     * from nothing above the slice's first row. A slice then decodes
     * without any other, so bytes lost in the middle of a layer cost the
     * rest of that slice's part of the layer and no more (see SLICES in
     * nvdr.c, and nvdr_decode_mem_lossy()). 0 (the default) codes each
     * layer as one stream. The encoder codes slices side by side, one
     * per core, which is what makes a directional picture quick to
     * encode: NVDR_SLICES_AUTO picks about sixteen slices of 4 to 16
     * rows by the picture's height (none under 8 rows). A residual, or a
     * picture predicted from a base, ignores it. Container v17. */
    int   slices;
    /* Start the models from what pictures in general teach instead of
     * from even odds (PRIORS in nvdr.c): container v19 (v18 held them
     * more loosely), which a picture
     * in slices always is. Under 1% smaller on photographs, about 3%
     * on small files, and what makes slices nearly free. Off by default here, since a sequence rebuilds its
     * frames' headers as version 16; the still tools turn it on. A
     * residual, or a picture predicted from a base, ignores it. */
    int   priors;
    /* Code a picture of 256 colours or fewer as its colours and an index
     * per pixel (PALETTE in nvdr_palette.inc, container v20) when that
     * costs less than the quadtree's picture; lossless. Off by default
     * here, since a sequence's frames are never one; the still tools
     * turn it on. Ignored with a residual, a base, a context or steps
     * per tile. */
    int   palette;
    /* Code the picture exactly (LOSSLESS in nvdr_lossless.inc, container
     * v21): 0 never (the default here), NVDR_LOSSLESS_AUTO when it looks
     * drawn and that costs less than the quadtree's picture, as the
     * palette is chosen (the still tools' default), NVDR_LOSSLESS_ON
     * always (or the palette, if that is smaller). Ignored where the
     * palette is. */
    int   lossless;
} NvdrConfig;

#define NVDR_LOSSLESS_AUTO 1
#define NVDR_LOSSLESS_ON   2
#define NVDR_AQ_DEFAULT 0.6f   /* the still tools' aq and hf_weight: */
#define NVDR_HF_DEFAULT 2.0f   /* see doc/NOTEBOOK.md, "Perceptual quality" */
#define NVDR_FQ_DEFAULT 8      /* and fq_luma, fq_chroma ("Frequency steps") */

#define NVDR_SLICES_AUTO (-1)

#define NVDR_GRAIN_OFF   0
#define NVDR_GRAIN_AUTO  1
#define NVDR_GRAIN_ON    2

/* The grain a decoder lays over the picture: see grain.c. */
#define NVDR_GRAIN_POINTS 16
#define NVDR_GRAIN_SIZE   22
typedef struct {
    uint16_t seed;
    uint8_t  kernel;                    /* how far a grain spreads, 0..NVDR_GRAIN_KERNELS-1 */
    uint8_t  cb, cr;                    /* colour grain, x32 of luma's */
    uint8_t  sigma[NVDR_GRAIN_POINTS];  /* luma grain x8 at Y = 17 k */
} NvdrGrain;

#define NVDR_CHROMA_444  0
#define NVDR_CHROMA_AUTO 1
#define NVDR_CHROMA_420  2

NvdrConfig nvdr_default_config(void);

/* ------------------------------------------------------------ container */

/* The largest canvas the decoders will allocate for: 134 Mpx, well past
 * any real image, well short of what a damaged header could ask for. */
#define NVDR_MAX_PIXELS  ((size_t)1 << 27)

#define NVDR_MAGIC       "NVDR"
/* What a container without slices is written as (sequences rebuild
 * their frames' headers with it), and one with them. */
#define NVDR_VERSION     16
#define NVDR_VERSION_SLICES 19          /* slices, priors or both; 18: the priors held more
                                           loosely, 17: slices from even odds */
/* 20 is a palette picture (PALETTE in nvdr_palette.inc), 21 a lossless
 * one (LOSSLESS in nvdr_lossless.inc). 22 is 19, and 23 is 18, with
 * steps that grow with frequency (FREQUENCY STEPS in nvdr_planes.inc),
 * their strengths in the top four bits of the two steps, and the planes
 * in XYB rather than YCbCr when bit 7 of byte 29 is set (XYB in
 * nvdr_transform.inc); one or the other. */
#define NVDR_VERSION_FQ       22
#define NVDR_VERSION_FQ_LOOSE 23
#define NVDR_HEADER_SIZE 32
#define NVDR_FLAG_RESIDUAL 0x01         /* colours predicted as 128 */
#define NVDR_FLAG_DEBLOCK  0x02         /* leaf seams filtered after decoding */
#define NVDR_FLAG_CHROMA420 0x04        /* colour in its own half-resolution tree */
#define NVDR_FLAG_GRAIN    0x08         /* grain parameters follow the header */
#define NVDR_FLAG_TILEQ    0x10         /* a step offset per tile, in layer 0 */
#define NVDR_FLAG_DIRPRED  0x20         /* directional prediction, not progressive */
#define NVDR_FLAG_INTER    0x40         /* predicted from a base picture as well */
#define NVDR_FLAG_TXSEL    0x80         /* a transform type per leaf, with DIRPRED */

typedef struct {
    uint16_t width, height;
    uint8_t  max_block, min_block;
    uint16_t q_luma, q_chroma;
    uint8_t  flags;                     /* NVDR_FLAG_* */
    uint8_t  version;                   /* 16, or 19 with slices or priors; 15 had no deblocking levels,
                                           14 no half nodes, 13 also fifteen intra modes */
    uint8_t  band;
    /* How hard leaf seams are deblocked, luma's and colour's: 8 is the
     * filter as tuned, 0 none, each step an eighth of its thresholds. A
     * directional picture's encoder chooses them (container 16); every
     * other picture has 8. */
    uint8_t  deblock[2];
    uint8_t  grain_len;                 /* bytes of grain parameters after the header */
    NvdrGrain grain;
    uint16_t restore_len;               /* bytes of restoration parameters after those */
    /* Container 17: rows of tiles per slice (0, the whole picture), and
     * the bytes of the slice table after the restoration parameters, the
     * byte that holds `slice_rows` included (0 before version 17). */
    uint8_t  slice_rows;
    uint32_t table_len;
    /* Container 22 and 23: how fast the step grows with frequency, luma's
     * and colour's, 0 to 15 (0 flat; see FREQUENCY STEPS). */
    uint8_t  fq[2];
    uint8_t  xyb;                       /* container 22 and 23: the planes are XYB */
    uint32_t stored_bytes[NVDR_LAYERS];
    /* Filled by the encoder only: leaves of 4, 8, 16 and 32 pixels, and
     * how many of them carry texture. */
    uint32_t leaves[4];
    uint32_t textured;
    /* and what the colours and textures of Y, Cb and Cr cost, in bits as
     * the models priced them (the tree's split flags are in none) */
    double   plane_bits[3];
} NvdrHeader;

int nvdr_encode_mem(uint8_t** out_buf, size_t* out_len, const NvdrImage* img,
                    const NvdrConfig* cfg, NvdrHeader* hdr_out);
int nvdr_encode_file(const char* out_path, const NvdrImage* img,
                     const NvdrConfig* cfg, NvdrHeader* hdr_out);

typedef struct {
    int layers_present;               /* 1 or 2: how far the bytes reached */
    int tiles;                        /* tiles in the image */
    int tiles_complete[NVDR_LAYERS];  /* how many of them each layer carried */
} NvdrDecodeInfo;

/*
 * Decode as far as the bytes reach, rendering layers up to `max_layer`
 * (-1 for all of them) into `out`, which the call allocates. Fewer bytes
 * than the container holds is the truncation case, not an error. Returns
 * -1 only when there is no picture at all: a header that is missing,
 * damaged, or asks for more than NVDR_MAX_PIXELS.
 */
int nvdr_decode_mem(const uint8_t* data, size_t size, int max_layer,
                    NvdrImage* out, NvdrHeader* hdr, NvdrDecodeInfo* info);
/* The bytes of the container at the start of `data`, by its header: the
 * header, the parameters after it and its three layers. 0 when there is
 * no header to say. What follows them is not the decoder's (extras.h). */
size_t nvdr_container_bytes(const uint8_t* data, size_t size);
int nvdr_decode_file(const char* path, int max_layer,
                     NvdrImage* out, NvdrHeader* hdr, NvdrDecodeInfo* info);

/*
 * Decode a file some of whose bytes never arrived: `missing` holds `n`
 * ranges of byte offsets, [missing[2i], missing[2i+1]), whose bytes are
 * not to be read (whatever `data` holds there), and everything from
 * `size` on is missing too. Each layer's part of each slice decodes up to
 * its first missing byte, so a file with slices loses only the slices a
 * hole falls in, and from the hole on; one without loses the rest of the
 * layer it falls in. The header, and the grain, restoration and slice
 * parameters after it, must have arrived. Returns -1 when there is no
 * picture: no header, or not one tile of colour.
 */
int nvdr_decode_mem_lossy(const uint8_t* data, size_t size, const size_t* missing, int n,
                          int max_layer, NvdrImage* out, NvdrHeader* hdr, NvdrDecodeInfo* info);

/*
 * The fluid context: the adaptive models one container leaves behind,
 * carried into the next so it does not start from even odds (see
 * nvdr.c). An empty or reset context behaves exactly like none. Encoder
 * and decoder must feed their contexts the same containers in the same
 * order, each decoded whole.
 */
typedef struct NvdrContext NvdrContext;
NvdrContext* nvdr_context_new(void);
void nvdr_context_free(NvdrContext* ctx);
void nvdr_context_reset(NvdrContext* ctx);
/* A context holding the priors (PRIORS in nvdr_models.inc) for
 * progressive pictures or directional ones, each probability taken as if
 * `seen` symbols had set it: what a run of containers can start from
 * instead of even odds. */
void nvdr_context_prior(NvdrContext* ctx, int directional, int seen);
/* The same from a table of nvdr_context_prior_count() probabilities in
 * 256ths, in the order the models are laid out (a sequence's, see
 * src/video/seqpriors.h). */
void nvdr_context_prior_table(NvdrContext* ctx, const uint8_t* table, int seen);
size_t nvdr_context_prior_count(void);
/* Bytes a context takes, for a caller that keeps its own storage (a
 * zeroed block that size is an empty context). */
size_t nvdr_context_size(void);
void nvdr_context_copy(NvdrContext* dst, const NvdrContext* src);
int  nvdr_context_equal(const NvdrContext* a, const NvdrContext* b);

int nvdr_encode_mem_ctx(uint8_t** out_buf, size_t* out_len, const NvdrImage* img,
                        const NvdrConfig* cfg, NvdrHeader* hdr_out, NvdrContext* ctx);
int nvdr_decode_mem_ctx(const uint8_t* data, size_t size, int max_layer, NvdrImage* out,
                        NvdrHeader* hdr, NvdrDecodeInfo* info, NvdrContext* ctx);

/* A container with NVDR_FLAG_INTER, decoded against the picture it was
 * predicted from (which must be its size). Containers without the flag
 * decode as nvdr_decode_mem() would. */
int nvdr_decode_mem_base(const uint8_t* data, size_t size, const NvdrImage* base,
                         NvdrImage* out, NvdrHeader* hdr, NvdrDecodeInfo* info, NvdrContext* ctx);

#endif /* NVDR_H */
