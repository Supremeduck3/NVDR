/* SPDX-License-Identifier: Apache-2.0 */
#include "nvdrv.h"
#include "seqpriors.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "entropy.h"
#include "mc.h"

/* ---------------------------------------------------------------- bytes */

static void put_u16v(uint8_t* p, uint16_t v) { p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); }
static void put_u32v(uint8_t* p, uint32_t v) {
    p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); p[2]=(uint8_t)(v>>16); p[3]=(uint8_t)(v>>24);
}
static uint16_t get_u16v(const uint8_t* p) { return (uint16_t)(p[0] | (p[1]<<8)); }
static uint32_t get_u32v(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1]<<8) | ((uint32_t)p[2]<<16) | ((uint32_t)p[3]<<24);
}
static inline int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }
static int clamp255v(int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }

/*
 * COMPACT FRAMES (sequence format 15, predicted in 16)
 * ----------------------------------------------------
 * A B frame of a clean pan came to 250 bytes, and 56 of them were
 * headers: 20 for the frame, 4 for its field's length and 32 for its
 * container's, which repeats the magic, the version and the size of every
 * frame of the sequence. AV1 codes such a frame in 5 to 100 bytes. Frames
 * carry only what varies, as variable-length integers (7 bits a byte, low
 * first, the high bit saying more follow; signed values zigzagged):
 *
 *   [kind | flags << 2 | has field << 5 | changed << 6]
 *   [display, as the change from the frame coded before]
 *   with `changed`, [which: a byte of HDR_ bits] and each of these it
 *   names, in this order:
 *     HDR_BLOCK   [block u8]                    (only with a field)
 *     HDR_GLOBAL  [dx][dy], and for a B frame [dx1][dy1]
 *     HDR_FLAGS   [container flags u8]
 *     HDR_BLOCKS  [max block u8][min block u8]
 *     HDR_QL      [luma step]
 *     HDR_QC      [colour step]
 *     HDR_BAND    [band u8][grain bytes u8]
 *   [body length], then the body:
 *   [field length][field] (with a field)
 *   [layer 1 length][layer 2 length][restoration bytes]
 *   and the container after its 32-byte header; layer 0 is what is left.
 *
 * Whatever a header leaves out is as the last frame of the same class had
 * it: intra frames, P frames, and B frames by the gap between their
 * references (frame_class()), which is what keeps their steps and global
 * vectors alike. Every class starts unknown again in each group of
 * pictures, as the models do (GROUPS OF PICTURES), so a stream can still
 * be joined at an intra frame; a frame that leaves out what its class has
 * no value for is damage.
 *
 * The decoder puts the 32-byte header back from these and the sequence's
 * size before handing the container to the still decoder, which is
 * unchanged. The 56 bytes became 15 to 20 in format 15, and about 8 for
 * a B frame now.
 */
static int put_varint(uint8_t* p, uint32_t v) {
    int n = 0;
    while (v >= 0x80) { p[n++] = (uint8_t)(v | 0x80); v >>= 7; }
    p[n++] = (uint8_t)v;
    return n;
}

/* Bytes used, 0 when `avail` ends first, -1 when longer than 5 bytes. */
static int get_varint(const uint8_t* p, size_t avail, uint32_t* v) {
    uint32_t r = 0;
    for (int i = 0; i < 5; i++) {
        if ((size_t)i >= avail) return 0;
        r |= (uint32_t)(p[i] & 0x7f) << (7 * i);
        if (!(p[i] & 0x80)) { *v = r; return i + 1; }
    }
    return -1;
}

static uint32_t zigzag(int v) { return v >= 0 ? 2u * (uint32_t)v : 2u * (uint32_t)(-(long)v) - 1u; }
static int unzigzag(uint32_t u) { return (u & 1) ? -(int)((u >> 1) + 1) : (int)(u >> 1); }

#define HDR_BLOCK   0x01
#define HDR_GLOBAL  0x02
#define HDR_FLAGS   0x04
#define HDR_BLOCKS  0x08
#define HDR_QL      0x10
#define HDR_QC      0x20
#define HDR_BAND    0x40
#define HDR_ALL     0x7f
#define HDR_CLASSES 5       /* intra, then frame_class() + 1 */

/* A class's last header: what its next frame may leave out. */
typedef struct {
    unsigned known;          /* HDR_ bits holding a value */
    int block, g[4];         /* g: dx, dy, dx1, dy1 */
    uint32_t ql, qc;
    uint8_t flags, max_block, min_block, band, grain;
} HdrState;

/*
 * GROUPS OF PICTURES (sequence format 21)
 * ---------------------------------------
 * A frame belongs to the group of the latest intra frame shown at or
 * before it. The B frames shown just before an intra frame are coded after
 * it, since they predict from it, but they belong to the group before:
 * they carry on that group's models and headers, and the frames shown
 * after the intra frame start both fresh. Up to format 20 everything
 * started fresh at the intra frame itself, so those B frames handed what
 * they had learned to the next group, and a group could not be coded
 * until the one before it had been. Now nothing in a group depends on a
 * frame shown before its intra frame, and the encoder codes groups side
 * by side (STRETCHES).
 *
 * Both sides keep the display numbers of the latest intra frames, and a
 * class's models and header start over when the frame about to use them
 * belongs to another group than the frame that left them.
 */
#define GOP_HELD 32         /* more than a group of B frames can hold */
typedef struct { int display[GOP_HELD]; int next, held; } Gops;

static void gops_add(Gops* g, int display) {
    g->display[g->next] = display;
    g->next = (g->next + 1) % GOP_HELD;
    if (g->held < GOP_HELD) g->held++;
}

/* The display number of the intra frame that `display` belongs to, -1
 * before any. */
static int gop_of(const Gops* g, int display) {
    int best = -1;
    for (int i = 0; i < g->held; i++)
        if (g->display[i] <= display && g->display[i] > best) best = g->display[i];
    return best;
}

/* The container `c` (len bytes, its 32-byte header first) in compact form
 * into `out`, which has room for len + 16 bytes; returns its length, 0
 * when layer 0 is not what the rest leaves. The fixed part of its header
 * goes in the frame's (write_frame()). */
static size_t compact_container(const uint8_t* c, size_t len, uint8_t* out) {
    size_t n = 0;
    uint32_t l0 = get_u32v(c + 16), l1 = get_u32v(c + 20), l2 = get_u32v(c + 24);
    if ((size_t)c[29] + get_u16v(c + 30) + (size_t)l0 + l1 + l2 != len - 32) return 0;
    n += (size_t)put_varint(out + n, l1);
    n += (size_t)put_varint(out + n, l2);
    n += (size_t)put_varint(out + n, get_u16v(c + 30));
    memcpy(out + n, c + 32, len - 32);
    return n + len - 32;
}

/* The container back from its compact form (the first `avail` bytes of
 * it, `declared` in the frame's header) and its class's header: allocated,
 * its length in *out_len. NULL when its header did not all arrive
 * (*damaged 0) or makes no sense (*damaged 1). */
static uint8_t* expand_container(const uint8_t* p, size_t avail, size_t declared, const HdrState* st,
                                 int width, int height, size_t* out_len, int* damaged) {
    uint8_t h[32];
    size_t at = 0;
    uint32_t v[3];
    *damaged = 0;
    for (int k = 0; k < 3; k++) {
        int n = get_varint(p + at, avail - at, &v[k]);
        if (n == 0) return NULL;
        if (n < 0) { *damaged = 1; return NULL; }
        at += (size_t)n;
    }
    /* Layer 0 is what the others leave of the declared length. */
    if (at > declared) { *damaged = 1; return NULL; }
    size_t rest = declared - at, fixed = (size_t)st->grain + v[2] + (size_t)v[0] + v[1];
    if (v[2] > 0xffff || v[0] > 0x7fffffffu || v[1] > 0x7fffffffu || fixed > rest || rest - fixed > 0x7fffffffu) {
        *damaged = 1; return NULL;
    }
    memcpy(h, NVDR_MAGIC, 4);
    h[4] = NVDR_VERSION;
    h[5] = st->flags;
    put_u16v(h + 6, (uint16_t)width);
    put_u16v(h + 8, (uint16_t)height);
    h[10] = st->max_block; h[11] = st->min_block;
    put_u16v(h + 12, (uint16_t)st->ql);
    put_u16v(h + 14, (uint16_t)st->qc);
    put_u32v(h + 16, (uint32_t)(rest - fixed)); put_u32v(h + 20, v[0]); put_u32v(h + 24, v[1]);
    h[28] = st->band; h[29] = st->grain;
    put_u16v(h + 30, (uint16_t)v[2]);
    uint8_t* out = (uint8_t*)malloc(32 + (avail - at));
    if (!out) { *damaged = 1; return NULL; }
    memcpy(out, h, 32);
    memcpy(out + 32, p + at, avail - at);
    *out_len = 32 + (avail - at);
    return out;
}

NvdrvConfig nvdrv_default_config(void) {
    NvdrvConfig c;
    c.frame = nvdr_default_config();
    c.from = c.to = 0;
    /* Every frame's texture in one layer: nobody watches a video frame
     * arrive, and the split costs bytes. */
    c.frame.band = 0;
    /* Intra frames predicted along directions from their own decoded
     * pixels: a frame is shown whole, so it gives up nothing. The
     * residuals of P and B frames ignore it. */
    c.frame.directional = 1;
    /* Two seconds at 24fps. Short enough to join a stream quickly, long
     * enough that the intra frames — four times the size of a predicted
     * one — do not dominate the bitrate. */
    c.gop = 48;
    /* Wide enough for a brisk handheld pan at this resolution. The search
     * is global, so its cost is one pass per candidate over a lattice, not
     * per block. */
    c.search = 12;
    c.intra_threshold = 24.0f;
    /* Per-block motion on, in quarter pixels, with the block size chosen
     * by resolution (-1). With whole-pixel vectors 8x8 won everywhere,
     * because the finer grid made up for the coarse precision. With
     * quarter pixels, 16x16 wins on the 960x540 clean clip: 591 bytes a
     * frame of field against 2386, for 0.16 dB of the 3 dB quarter pixels
     * bought. On the 128x128 sequence in the regression gate, where the
     * moving object is 30 px, 8x8 wins both ways: 7189 bytes against 8626
     * and 0.3 dB more by the last frame. So 16 from 0.2 Mpx up, 8 below.
     * Since blocks split in two (format 9) and are predicted in time, 32
     * splitting into 16 does better still on the 960x540 clips: -4.9 to
     * -6.5% against 16 into 8, the field shrinking far more than the
     * coarser motion costs; 64 into 32 gained more on pans but lost 2.3%
     * on the clip with three objects. So 32 from 0.2 Mpx up. */
    c.block = -1;
    c.pred_q = 0;
    /* In SAD per bit of field. With quarter-pixel deltas a vector costs
     * more bits than it did, so the weight that balances them rose from 8
     * to 16; with blocks of 32 predicted in time, 24 does better on all
     * five 960x540 test clips (-0.4 to -1.0 points against 16), while the
     * regression gate's 128x128 clip, on blocks of 8, lost 0.15 dB with
     * it. So -1: 24 with blocks of 32 and up, 16 below. */
    c.mv_lambda = -1;
    c.bframes = 7;
    c.b_q_step = 0.65f;   /* see q_for() */
    c.lookahead = 16;
    c.tpl_strength = 1.0f;
    c.tf_radius = 7;
    c.tf_strength = 4.0f;
    c.tf_levels = 0;
    /* P frames coded from one anchor and from two, keeping the cheaper
     * (MORE REFERENCES): -0.5 to -0.8% on the clip with three objects,
     * -0.2 to -0.5% on the long one, nothing either way on the pans, for
     * 6.5% more encoding time. */
    c.refs = 2;
    c.refs_estimate = 0;
    c.fps = 24;
    return c;
}

/* ------------------------------------------------------- motion search */

/*
 * One translation for the whole frame, minimising mean absolute
 * difference. Coarse pass on a stride-4 lattice over the full range, then
 * a fine pass over the neighbourhood of the winner — a full search at
 * every offset costs more than the vector is worth at this stage.
 */
static double shift_cost(const NvdrImage* cur, const NvdrImage* ref,
                         int dx, int dy, int step, double give_up) {
    double acc = 0.0; long n = 0;
    int m = 8;
    for (int y = m; y < cur->height - m; y += step) {
        const unsigned char* a = cur->pixels + ((size_t)y * cur->width) * 3;
        int sy = y + dy;
        if (sy < 0) sy = 0;
        if (sy >= ref->height) sy = ref->height - 1;
        const unsigned char* b = ref->pixels + ((size_t)sy * ref->width) * 3;
        for (int x = m; x < cur->width - m; x += step) {
            int sx = x + dx;
            if (sx < 0) sx = 0;
            if (sx >= ref->width) sx = ref->width - 1;
            const unsigned char* pa = a + (size_t)x * 3;
            const unsigned char* pb = b + (size_t)sx * 3;
            for (int c = 0; c < 3; c++) { int d = pa[c]-pb[c]; acc += d < 0 ? -d : d; }
            n++;
        }
        if (n > 4096 && acc / n > give_up) return acc / n;   /* already lost */
    }
    return n ? acc / n : 1e30;
}

/* Around (cx, cy) instead of zero: a reference several frames away is
 * searched around the motion the frames in between add up to. */
static void find_shift_at(const NvdrImage* cur, const NvdrImage* ref, int cx0, int cy0, int range,
                          int* bdx, int* bdy) {
    *bdx = cx0; *bdy = cy0;
    if (range <= 0) return;
    double best = shift_cost(cur, ref, cx0, cy0, 4, 1e30);
    for (int dy = cy0 - range; dy <= cy0 + range; dy += 2)
        for (int dx = cx0 - range; dx <= cx0 + range; dx += 2) {
            double c = shift_cost(cur, ref, dx, dy, 4, best);
            if (c < best) { best = c; *bdx = dx; *bdy = dy; }
        }
    int cx = *bdx, cy = *bdy;
    best = shift_cost(cur, ref, cx, cy, 2, 1e30);
    for (int dy = cy - 2; dy <= cy + 2; dy++)
        for (int dx = cx - 2; dx <= cx + 2; dx++) {
            double c = shift_cost(cur, ref, dx, dy, 2, best);
            if (c < best) { best = c; *bdx = dx; *bdy = dy; }
        }
}

static void find_shift(const NvdrImage* cur, const NvdrImage* ref, int range,
                       int* bdx, int* bdy) {
    find_shift_at(cur, ref, 0, 0, range, bdx, bdy);
}

/* The reference translated by (dx, dy), edges held rather than wrapped. */
static void shift_into(const NvdrImage* src, NvdrImage* dst, int dx, int dy) {
    for (int y = 0; y < dst->height; y++) {
        int sy = y + dy;
        if (sy < 0) sy = 0;
        if (sy >= src->height) sy = src->height - 1;
        for (int x = 0; x < dst->width; x++) {
            int sx = x + dx;
            if (sx < 0) sx = 0;
            if (sx >= src->width) sx = src->width - 1;
            memcpy(dst->pixels + ((size_t)y*dst->width + x)*3,
                   src->pixels + ((size_t)sy*src->width + sx)*3, 3);
        }
    }
}

/* -------------------------------------------------------- block motion */

/*
 * One vector per block instead of one per frame.
 *
 * A single translation describes a camera pan and nothing else. The moment
 * something in the shot moves differently from the camera — a person
 * walking across a pan, a car against a still street — the global vector
 * is right for one of them and wrong for the other, and the wrong part
 * shows up as residual the frame has to pay for.
 *
 * Each block is searched in two windows: around the global vector, which
 * is where most blocks are, and around zero, because the thing moving
 * against a pan is very often something holding still relative to the
 * camera, or the reverse. Blocks are independent, so the search threads
 * without the order of anything depending on scheduling.
 *
 * A block only leaves the global vector when doing so buys more than a
 * level per pixel of absolute difference. Below that, the gain is noise
 * the residual would have absorbed anyway, and every block that agrees
 * with its neighbours costs about a bit once the field is coded (see
 * pack_field).
 */
#define NVDRV_LOCAL_RANGE 4

static int block_sad(const NvdrImage* cur, const NvdrImage* ref,
                     int x0, int y0, int bw, int bh, int dx, int dy, int limit) {
    int acc = 0;
    for (int y = y0; y < y0 + bh; y++) {
        int sy = y + dy;
        if (sy < 0) sy = 0;
        if (sy >= ref->height) sy = ref->height - 1;
        const unsigned char* a = cur->pixels + ((size_t)y * cur->width + x0) * 3;
        const unsigned char* row = ref->pixels + (size_t)sy * ref->width * 3;
        if (x0 + dx >= 0 && x0 + bw + dx <= ref->width) {
            /* no column to clamp: one run, which the compiler vectorises */
            const unsigned char* b = row + (size_t)(x0 + dx) * 3;
            int s = 0;
            for (int i = 0; i < 3 * bw; i++) s += abs(a[i] - b[i]);
            acc += s;
            if (acc >= limit) return acc;
            continue;
        }
        for (int x = x0; x < x0 + bw; x++, a += 3) {
            int sx = x + dx;
            if (sx < 0) sx = 0;
            if (sx >= ref->width) sx = ref->width - 1;
            const unsigned char* b = row + (size_t)sx * 3;
            int d0 = a[0] - b[0], d1 = a[1] - b[1], d2 = a[2] - b[2];
            acc += (d0 < 0 ? -d0 : d0) + (d1 < 0 ? -d1 : d1) + (d2 < 0 ? -d2 : d2);
        }
        if (acc >= limit) return acc;    /* already lost */
    }
    return acc;
}

/*
 * A reference several frames away puts what moves against the camera
 * well outside those windows: an object crossing at 5 px a frame is 40 px
 * off by an anchor eight frames on. So when the distance is more than one
 * frame, every block also searches a coarse copy of both frames, averaged
 * 4x4 (2x2 for small blocks) and summed over the three channels, over a
 * range that grows with the distance, and the full-resolution search then
 * looks around the coarse winner too. Averaging before searching is what
 * keeps a textured block from matching an alias of itself.
 */
typedef struct { int w, h, f; int* p; } Coarse;

static int coarse_build(Coarse* c, const NvdrImage* img, int f) {
    c->f = f; c->w = img->width / f; c->h = img->height / f;
    c->p = (int*)malloc(sizeof(int) * (size_t)(c->w > 0 ? c->w : 1) * (c->h > 0 ? c->h : 1));
    if (!c->p) return -1;
    for (int y = 0; y < c->h; y++)
        for (int x = 0; x < c->w; x++) {
            int acc = 0;
            for (int j = 0; j < f; j++) {
                const unsigned char* r = img->pixels + ((size_t)(y * f + j) * img->width + (size_t)x * f) * 3;
                for (int i = 0; i < 3 * f; i++) acc += r[i];
            }
            c->p[y * c->w + x] = acc;
        }
    return 0;
}

static int coarse_sad(const Coarse* a, const Coarse* b, int x0, int y0, int n, int dx, int dy, int limit) {
    int acc = 0;
    for (int y = y0; y < y0 + n && y < a->h; y++) {
        int sy = clampi(y + dy, 0, b->h - 1);
        for (int x = x0; x < x0 + n && x < a->w; x++) {
            int d = a->p[y * a->w + x] - b->p[sy * b->w + clampi(x + dx, 0, b->w - 1)];
            acc += d < 0 ? -d : d;
        }
        if (acc >= limit) return acc;
    }
    return acc;
}

static void block_search(const NvdrImage* cur, const NvdrImage* ref, int block, int dist,
                         int gdx, int gdy, int16_t* vx, int16_t* vy) {
    int nbx = (cur->width + block - 1) / block;
    int nby = (cur->height + block - 1) / block;
    int nb = nbx * nby;
    int f = block >= 16 ? 4 : 2;
    Coarse ca, cb;
    ca.p = cb.p = NULL;
    int coarse = dist > 1 && cur->width >= 4 * f && cur->height >= 4 * f &&
                 coarse_build(&ca, cur, f) == 0 && coarse_build(&cb, ref, f) == 0;
    /* 8 px a frame, and no further than a vector can reach. */
    int range = (8 * dist < NVDRV_MV_MAX / 4 - 16 ? 8 * dist : NVDRV_MV_MAX / 4 - 16) / f;
#ifdef _OPENMP
#pragma omp parallel for schedule(dynamic, 8)
#endif
    for (int b = 0; b < nb; b++) {
        int x0 = (b % nbx) * block, y0 = (b / nbx) * block;
        int bw = cur->width - x0 < block ? cur->width - x0 : block;
        int bh = cur->height - y0 < block ? cur->height - y0 : block;
        int bias = bw * bh;
        int bdx = gdx, bdy = gdy;
        int best = block_sad(cur, ref, x0, y0, bw, bh, gdx, gdy, INT_MAX);
        int centres = 2, cxs[3] = { gdx, 0, 0 }, cys[3] = { gdy, 0, 0 };
        if (coarse) {
            int n = block / f, gx = gdx / f, gy = gdy / f;
            int cbest = INT_MAX, kx = gx, ky = gy;
            for (int dy = gy - range; dy <= gy + range; dy++)
                for (int dx = gx - range; dx <= gx + range; dx++) {
                    int c = coarse_sad(&ca, &cb, x0 / f, y0 / f, n, dx, dy, cbest);
                    if (c < cbest) { cbest = c; kx = dx; ky = dy; }
                }
            cxs[2] = kx * f; cys[2] = ky * f; centres = 3;
        }
        for (int pass = 0; pass < centres; pass++) {
            int cx = cxs[pass], cy = cys[pass];
            for (int dy = cy - NVDRV_LOCAL_RANGE; dy <= cy + NVDRV_LOCAL_RANGE; dy++)
                for (int dx = cx - NVDRV_LOCAL_RANGE; dx <= cx + NVDRV_LOCAL_RANGE; dx++) {
                    if (dx == gdx && dy == gdy) continue;
                    int limit = best - bias;
                    if (limit <= 0) continue;
                    int c = block_sad(cur, ref, x0, y0, bw, bh, dx, dy, limit);
                    if (c + bias < best) { best = c + bias; bdx = dx; bdy = dy; }
                }
        }
        vx[b] = (int16_t)bdx;
        vy[b] = (int16_t)bdy;
    }
    free(ca.p); free(cb.p);
}

/*
 * QUARTER-PIXEL MOTION
 * --------------------
 * Block vectors are in quarter pixels. A whole-pixel vector cannot follow
 * a pan of 1.12 px a frame or a slow zoom, and with a transform coding the
 * residual, the misalignment it leaves is texture over the whole frame,
 * which is the most expensive thing to code. Measured on two frames of the
 * clean clip against the source (scripts/analysis/subpel), quarter pixels
 * cut the residual's bytes by 65% and raised PSNR by 3 dB.
 *
 * Between whole pixels the reference is interpolated the way H.264 does
 * luma, in integers, identically in nvdrv.js. With p the reference, edges
 * held:
 *
 *   B  half pixel across:  clip((p[-2] - 5p[-1] + 20p[0] + 20p[1] - 5p[2] + p[3] + 16) >> 5)
 *   H  half pixel down:    the same filter vertically
 *   J  the centre:         the same filter down a column of the unrounded
 *                          horizontal sums, clip((sum + 512) >> 10)
 *
 * and every quarter position the rounded mean of its two nearest whole or
 * half samples. Bilinear was what this started with; the 6-tap filter
 * keeps the detail bilinear blurs away, measured 5 to 7% less residual on
 * the source frames. Albums still interpolate this way.
 *
 * Sequences (format 16) interpolate as HEVC does luma: every quarter
 * position straight from the whole pixels with its own 8-tap filter
 * (DCTIF below, the half position's [-1 4 -11 40 40 -11 4 -1]), across
 * first, the sums kept unrounded, then down:
 *
 *   across only:  clip((sum across + 32) >> 6)
 *   down only:    clip((sum down + 32) >> 6)
 *   both:         clip((sum down of the sums across + 2048) >> 12)
 *
 * H.264's quarter positions average two samples each rounded to 8 bits,
 * which blurs and adds a rounding error to every sample of a
 * quarter-pixel vector, the most common kind. On the clean pan at q 24
 * the predicted frames came out 10% smaller and the clip 0.2 dB better.
 *
 * The planes are built once per reference, over the frame and a margin
 * wide enough for any vector the field can hold (NVDRV_MV_MAX quarter
 * pixels) plus the filter's reach: H.264's three half-pixel planes, or
 * all sixteen phases. The global vector stays in whole pixels; the field
 * is predicted from it multiplied by four.
 */

#define SP_PAD (NVDRV_MV_MAX / 4 + 8)

typedef struct {
    int w, h, sw, sh;            /* frame, and padded plane size */
    uint8_t* F;                  /* whole pixels */
    uint8_t* B;                  /* half pixel to the right */
    uint8_t* H;                  /* half pixel below */
    uint8_t* J;                  /* half pixel right and below */
    uint8_t* Q[16];              /* a sequence's: every phase, (fy & 3) << 2 | (fx & 3); Q[0] is F */
} Subpel;

static inline size_t sp_at(const Subpel* s, int x, int y) {
    return ((size_t)(y + SP_PAD) * s->sw + (size_t)(x + SP_PAD)) * 3;
}

static inline int clip8i(int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }

static void subpel_free(Subpel* s) {
    free(s->F); free(s->B); free(s->H); free(s->J);
    for (int k = 1; k < 16; k++) free(s->Q[k]);
    memset(s, 0, sizeof(*s));
}

static int subpel_build(Subpel* s, const NvdrImage* ref) {
    memset(s, 0, sizeof(*s));
    s->w = ref->width; s->h = ref->height;
    s->sw = s->w + 2 * SP_PAD; s->sh = s->h + 2 * SP_PAD;
    size_t n = (size_t)s->sw * s->sh * 3;
    s->F = (uint8_t*)malloc(n); s->B = (uint8_t*)malloc(n);
    s->H = (uint8_t*)malloc(n); s->J = (uint8_t*)malloc(n);
    /* The unrounded horizontal sums, three rows beyond the plane either
     * way for the centre's vertical taps. */
    int rows = s->sh + 5;
    int* b1 = (int*)malloc(sizeof(int) * (size_t)s->sw * rows * 3);
    if (!s->F || !s->B || !s->H || !s->J || !b1) { free(b1); subpel_free(s); return -1; }
    const unsigned char* p = ref->pixels;
    int W = s->w, Hh = s->h;
#define P(X, Y, C) p[((size_t)clampi((Y), 0, Hh - 1) * W + clampi((X), 0, W - 1)) * 3 + (C)]
    for (int r = 0; r < rows; r++) {
        int y = r - SP_PAD - 2;
        for (int x = -SP_PAD; x < W + SP_PAD; x++)
            for (int c = 0; c < 3; c++)
                b1[((size_t)r * s->sw + (x + SP_PAD)) * 3 + c] =
                    P(x - 2, y, c) - 5 * P(x - 1, y, c) + 20 * P(x, y, c) +
                    20 * P(x + 1, y, c) - 5 * P(x + 2, y, c) + P(x + 3, y, c);
    }
    for (int y = -SP_PAD; y < Hh + SP_PAD; y++)
        for (int x = -SP_PAD; x < W + SP_PAD; x++)
            for (int c = 0; c < 3; c++) {
                size_t at = sp_at(s, x, y) + c;
                s->F[at] = (uint8_t)P(x, y, c);
                int r = y + SP_PAD + 2;
                const int* col = b1 + ((size_t)r * s->sw + (x + SP_PAD)) * 3 + c;
                size_t rs = (size_t)s->sw * 3;
                s->B[at] = (uint8_t)clip8i((col[0] + 16) >> 5);
                int h1 = P(x, y - 2, c) - 5 * P(x, y - 1, c) + 20 * P(x, y, c) +
                         20 * P(x, y + 1, c) - 5 * P(x, y + 2, c) + P(x, y + 3, c);
                s->H[at] = (uint8_t)clip8i((h1 + 16) >> 5);
                int j1 = col[-2 * (long)rs] - 5 * col[-(long)rs] + 20 * col[0] +
                         20 * col[rs] - 5 * col[2 * rs] + col[3 * rs];
                s->J[at] = (uint8_t)clip8i((j1 + 512) >> 10);
            }
#undef P
    free(b1);
    return 0;
}

/* HEVC's luma filters, by quarter position; taps at -3 to +4. */
static const int DCTIF[4][8] = {
    { 0, 0, 0, 64, 0, 0, 0, 0 },
    { -1, 4, -10, 58, 17, -5, 1, 0 },
    { -1, 4, -11, 40, 40, -11, 4, -1 },
    { 0, 1, -5, 17, 58, -10, 4, -1 },
};

/* A sequence's reference: all sixteen phases. */
static int subpel_build_seq(Subpel* s, const NvdrImage* ref) {
    memset(s, 0, sizeof(*s));
    s->w = ref->width; s->h = ref->height;
    s->sw = s->w + 2 * SP_PAD; s->sh = s->h + 2 * SP_PAD;
    size_t n = (size_t)s->sw * s->sh * 3;
    s->F = (uint8_t*)malloc(n);
    for (int k = 1; k < 16; k++) s->Q[k] = (uint8_t*)malloc(n);
    /* The sums across of each phase, unrounded (-6120 to 22440), over the
     * plane and the three rows above and four below it the taps down reach. */
    int rows = s->sh + 7;
    size_t plane = (size_t)s->sw * rows * 3;
    int16_t* hs = (int16_t*)malloc(sizeof(int16_t) * plane * 4);
    int ok = s->F && hs;
    for (int k = 1; k < 16; k++) ok = ok && s->Q[k];
    if (!ok) { free(hs); subpel_free(s); return -1; }
    s->Q[0] = s->F;
    const unsigned char* p = ref->pixels;
    int W = s->w, Hh = s->h;
    long rs = (long)s->sw * 3;
    /* Rows are independent in both passes, so they are shared among the
     * threads: the planes are a sixth of encoding a sequence and were
     * built on one core while the motion search used all of them. Each
     * row is first laid out with its edges repeated as far as the taps
     * reach, so every filter below is a straight run over a row, which
     * the compiler vectorises; the sums are the ones the taps always
     * gave, so the planes are the same to the byte. */
#ifdef _OPENMP
#pragma omp parallel
#endif
    {
        uint8_t* line = (uint8_t*)malloc((size_t)(s->sw + 8) * 3);
#ifdef _OPENMP
#pragma omp for schedule(static)
#endif
        for (int r = 0; r < rows; r++) {
            if (!line) continue;
            int y = clampi(r - SP_PAD - 3, 0, Hh - 1);
            const unsigned char* src = p + (size_t)y * W * 3;
            /* line[(x + SP_PAD + 3) * 3 + c] is pixel x, for x from -SP_PAD - 3 on */
            for (int x = -SP_PAD - 3; x < W + SP_PAD + 5; x++) {
                const unsigned char* q = src + (size_t)clampi(x, 0, W - 1) * 3;
                uint8_t* o = line + (size_t)(x + SP_PAD + 3) * 3;
                o[0] = q[0]; o[1] = q[1]; o[2] = q[2];
            }
            int16_t* h0 = hs + (size_t)r * rs;
            for (long i = 0; i < rs; i++) h0[i] = (int16_t)(64 * line[i + 9]);
            for (int fx = 1; fx < 4; fx++) {
                const int* D = DCTIF[fx];
                int16_t* o = hs + fx * plane + (size_t)r * rs;
                for (long i = 0; i < rs; i++)
                    o[i] = (int16_t)(D[0] * line[i] + D[1] * line[i + 3] + D[2] * line[i + 6] + D[3] * line[i + 9] +
                                     D[4] * line[i + 12] + D[5] * line[i + 15] + D[6] * line[i + 18] + D[7] * line[i + 21]);
            }
        }
        free(line);
    }
#ifdef _OPENMP
#pragma omp parallel for schedule(static)
#endif
    for (int y = -SP_PAD; y < Hh + SP_PAD; y++) {
        size_t at = sp_at(s, -SP_PAD, y);
        for (int fx = 0; fx < 4; fx++) {
            const int16_t* col = hs + fx * plane + (size_t)(y + SP_PAD + 3) * rs;
            uint8_t* q0 = s->Q[fx] + at;
            for (long i = 0; i < rs; i++) q0[i] = (uint8_t)clip8i((col[i] + 32) >> 6);    /* Q[0]: 64p, so p */
            for (int fy = 1; fy < 4; fy++) {
                const int* D = DCTIF[fy];
                uint8_t* q = s->Q[fy * 4 + fx] + at;
                /* Down a column of whole pixels the sums are 64p:
                 * (64a + 2048) >> 12 is (a + 32) >> 6. */
                for (long i = 0; i < rs; i++) {
                    int a = D[0] * col[i - 3 * rs] + D[1] * col[i - 2 * rs] + D[2] * col[i - rs] + D[3] * col[i] +
                            D[4] * col[i + rs] + D[5] * col[i + 2 * rs] + D[6] * col[i + 3 * rs] + D[7] * col[i + 4 * rs];
                    q[i] = (uint8_t)clip8i((a + 2048) >> 12);
                }
            }
        }
    }
    free(hs);
    return 0;
}

/* One channel of the reference at (x + fx/4, y + fy/4). */
static inline int qsample(const Subpel* s, int x, int y, int fx, int fy, int c) {
    int X = x + (fx >> 2), Y = y + (fy >> 2);
    size_t at = sp_at(s, X, Y) + c;
    if (s->Q[1]) return s->Q[((fy & 3) << 2) | (fx & 3)][at];
    size_t right = at + 3, down = at + (size_t)s->sw * 3;
    switch (((fy & 3) << 2) | (fx & 3)) {
    case 0:  return s->F[at];
    case 1:  return (s->F[at] + s->B[at] + 1) >> 1;
    case 2:  return s->B[at];
    case 3:  return (s->B[at] + s->F[right] + 1) >> 1;
    case 4:  return (s->F[at] + s->H[at] + 1) >> 1;
    case 5:  return (s->B[at] + s->H[at] + 1) >> 1;
    case 6:  return (s->B[at] + s->J[at] + 1) >> 1;
    case 7:  return (s->B[at] + s->H[right] + 1) >> 1;
    case 8:  return s->H[at];
    case 9:  return (s->H[at] + s->J[at] + 1) >> 1;
    case 10: return s->J[at];
    case 11: return (s->J[at] + s->H[right] + 1) >> 1;
    case 12: return (s->H[at] + s->F[down] + 1) >> 1;
    case 13: return (s->H[at] + s->B[down] + 1) >> 1;
    case 14: return (s->J[at] + s->B[down] + 1) >> 1;
    default: return (s->H[right] + s->B[down] + 1) >> 1;
    }
}

/* n pixels of one row from (x, y) under one vector, three channels each:
 * what qsample() gives them one at a time. A sequence's planes hold every
 * phase, so the row is a run of one plane. */
static inline void qrow(const Subpel* s, int x, int y, int fx, int fy, int n, int* out) {
    if (s->Q[1]) {
        const uint8_t* p = s->Q[((fy & 3) << 2) | (fx & 3)] + sp_at(s, x + (fx >> 2), y + (fy >> 2));
        for (int i = 0; i < 3 * n; i++) out[i] = p[i];
        return;
    }
    for (int i = 0; i < n; i++)
        for (int c = 0; c < 3; c++) out[3 * i + c] = qsample(s, x + i, y, fx, fy, c);
}

#define ROW_MAX (3 * 256)    /* a row of a block or unit, 128 px at most, with room */

static int block_sad_q(const NvdrImage* cur, const Subpel* ref,
                       int x0, int y0, int bw, int bh, int fx, int fy, int limit) {
    int acc = 0, row[ROW_MAX];
    for (int y = y0; y < y0 + bh; y++) {
        const unsigned char* a = cur->pixels + ((size_t)y * cur->width + x0) * 3;
        qrow(ref, x0, y, fx, fy, bw, row);
        for (int i = 0; i < 3 * bw; i++) {
            int d = a[i] - row[i];
            acc += d < 0 ? -d : d;
        }
        if (acc >= limit) return acc;
    }
    return acc;
}

/* The whole-pixel vectors from block_search, refined to half and then to
 * quarter pixels around themselves. Blocks are independent. */
static void block_refine(const NvdrImage* cur, const Subpel* ref, int block, int lim,
                         int16_t* vx, int16_t* vy) {
    int nbx = (cur->width + block - 1) / block;
    int nby = (cur->height + block - 1) / block;
    int nb = nbx * nby;
#ifdef _OPENMP
#pragma omp parallel for schedule(dynamic, 8)
#endif
    for (int b = 0; b < nb; b++) {
        int x0 = (b % nbx) * block, y0 = (b / nbx) * block;
        int bw = cur->width - x0 < block ? cur->width - x0 : block;
        int bh = cur->height - y0 < block ? cur->height - y0 : block;
        int fx = clampi(vx[b] * 4, -lim, lim), fy = clampi(vy[b] * 4, -lim, lim);
        int best = block_sad_q(cur, ref, x0, y0, bw, bh, fx, fy, INT_MAX);
        for (int step = 2; step >= 1; step--) {
            int cx = fx, cy = fy;
            for (int dy = -step; dy <= step; dy += step)
                for (int dx = -step; dx <= step; dx += step) {
                    if (!dx && !dy) continue;
                    int tx = cx + dx, ty = cy + dy;
                    if (tx < -lim || tx > lim || ty < -lim || ty > lim) continue;
                    int c = block_sad_q(cur, ref, x0, y0, bw, bh, tx, ty, best);
                    if (c < best) { best = c; fx = tx; fy = ty; }
                }
        }
        vx[b] = (int16_t)fx;
        vy[b] = (int16_t)fy;
    }
}

/* The reference assembled block by block, each block from its own
 * quarter-pixel vector. Encoder and decoder both build it here. */
static void block_predict(const Subpel* src, NvdrImage* dst, int block,
                          const int16_t* vx, const int16_t* vy) {
    int nbx = (dst->width + block - 1) / block;
#ifdef _OPENMP
#pragma omp parallel for schedule(static)
#endif
    for (int y = 0; y < dst->height; y++) {
        const int16_t* rvx = vx + (size_t)(y / block) * nbx;
        const int16_t* rvy = vy + (size_t)(y / block) * nbx;
        unsigned char* out = dst->pixels + (size_t)y * dst->width * 3;
        int row[ROW_MAX];
        for (int x = 0; x < dst->width; x += block) {
            int b = x / block, n = dst->width - x < block ? dst->width - x : block;
            qrow(src, x, y, rvx[b], rvy[b], n, row);
            for (int i = 0; i < 3 * n; i++) out[(size_t)x * 3 + i] = (unsigned char)row[i];
        }
    }
}

/*
 * THE FIELD
 * ---------
 * Neighbouring blocks nearly always move together, so each vector is
 * coded against a prediction from the blocks already coded: the
 * component-wise median of the left, top and top-right neighbours, the
 * rule H.264 uses. A neighbour off the frame is replaced by the global
 * vector. On the top row there is only the left neighbour, which is then
 * the prediction on its own.
 *
 * A block whose vector equals its prediction costs one adaptive bit,
 * conditioned on whether its left and top neighbours were the same. On
 * a pan or a smooth zoom that bit is most of the field. Any other block
 * codes its difference from the prediction, x and then y, each as a zero
 * flag, a sign and an adaptive unary magnitude that escapes to eight direct
 * bits. When x is zero, y cannot be, since the block would have been a
 * match, so y skips its zero flag.
 *
 * This replaces two planes of deltas against the global vector, deflated.
 * Deflate sees runs; it cannot see that the vector above is the likeliest
 * value, and on the clean benchmark clip the field had become most of a
 * predicted frame.
 */
#define MV_MAG_CTX 6

typedef struct {
    NvdrProb same[9];            /* by neighbours, times the temporal agreement */
    NvdrProb zero[2];
    NvdrProb sign[2];
    NvdrProb mag[2][MV_MAG_CTX];
    NvdrProb temporal;           /* a sequence's vector is its temporal prediction */
} MvModels;

static void mv_models_init(MvModels* m) {
    NvdrProb* p = (NvdrProb*)m;
    for (size_t i = 0; i < sizeof(*m) / sizeof(NvdrProb); i++) p[i] = NVDR_PROB_INIT;
}

/*
 * PRIORS
 * ------
 * Up to format 21 every group of pictures started each class of frame
 * (frame_class()) from even odds, every intra frame too, and every
 * frame's motion field: each paid, in its first symbols, to learn again
 * what every clip teaches. From format 22 they start from trained models
 * instead, as a still's slices do (PRIORS in nvdr_models.inc): the
 * predicted frames from seqpriors.h's table for their class, the intra
 * frame from the stills' directional table, the field from seqpriors.h's
 * table for P or B frames. scripts/analysis/seqpriors.c makes
 * seqpriors.h from what the encoder's runs ended with (NVDRV_DUMP).
 * Each probability is taken as if SEQ_PRIOR_SEEN symbols had set it.
 */
#ifndef SEQ_PRIOR_SEEN
#define SEQ_PRIOR_SEEN 48
#endif

/* A motion field's models, P or B (pack_vfield()). */
typedef struct {
    MvModels m0, m1;
    NvdrProb split_m[3], not_bi[3], bwd[3], direct_m[3];
} FieldModels;
_Static_assert(sizeof(FieldModels) / sizeof(NvdrProb) == NVDRV_FIELD_PRIOR_COUNT,
               "seqpriors.h was made for other models: run scripts/analysis/seqpriors.c again");
/* The class tables are as long as a still's models: checked where an
 * encoder or decoder opens (nvdr_context_prior_count()). */

/* Even odds, or the prior of a B field (`two`) or a P one. */
static void field_models_init(FieldModels* m, int priors, int two) {
    NvdrProb* p = (NvdrProb*)m;
    const uint8_t* t = NVDRV_FIELD_PRIORS[two ? 1 : 0];
    for (size_t i = 0; i < sizeof(*m) / sizeof(NvdrProb); i++)
        p[i] = priors ? ((NvdrProb)t[i] << 7 | 64) | (NvdrProb)SEQ_PRIOR_SEEN << 16 : NVDR_PROB_INIT;
}

/* Training (scripts/analysis/seqpriors.c): with NVDRV_DUMP set, the
 * encoder appends what each run of models ended with, as a tag (a frame
 * class, 0 to 3, then a context; 4 or 5, a P or B field's models) and
 * the bytes. It then writes format 21, from even odds, so that what it
 * dumps is what the clips teach and not the tables it would replace:
 * a model taken from a prior moves away from it slowly. */
#ifndef NVDR_WASM
static void prior_dump(int tag, const void* p, size_t n) {
    const char* path = getenv("NVDRV_DUMP");
    if (!path) return;
    FILE* f = fopen(path, "ab");
    if (!f) return;
    fwrite(&tag, sizeof(int), 1, f);
    fwrite(p, n, 1, f);
    fclose(f);
}
#else
#define prior_dump(tag, p, n) ((void)0)
#endif

static int median3(int a, int b, int c) {
    if (a > b) { int t = a; a = b; b = t; }
    return c < a ? a : (c > b ? b : c);
}

/*
 * The prediction is made relative to the frame's motion model (see "The
 * motion model" below): `mx`, `my` hold the model's vector at each block,
 * and the neighbours contribute how far they stray from the model there.
 * A block that follows the model under neighbours that do costs one
 * cheap bit, whether the model is a pan, a zoom or a rotation. With a
 * model that is one translation this is exactly the median of the
 * neighbours' vectors, a neighbour off the frame counting as the global
 * vector, which is what albums use.
 */
static void mv_predict(const int16_t* vx, const int16_t* vy, const int16_t* mx, const int16_t* my,
                       int nbx, int b, int* px, int* py) {
    int x = b % nbx, y = b / nbx;
    if (y == 0) {
        if (x > 0) { *px = mx[b] + vx[b - 1] - mx[b - 1]; *py = my[b] + vy[b - 1] - my[b - 1]; }
        else       { *px = mx[b];                         *py = my[b]; }
        return;
    }
    int t = b - nbx;
    int lx = x > 0 ? vx[b - 1] - mx[b - 1] : 0, ly = x > 0 ? vy[b - 1] - my[b - 1] : 0;
    int rx = x + 1 < nbx ? vx[t + 1] - mx[t + 1] : 0, ry = x + 1 < nbx ? vy[t + 1] - my[t + 1] : 0;
    *px = mx[b] + median3(lx, vx[t] - mx[t], rx);
    *py = my[b] + median3(ly, vy[t] - my[t], ry);
}

/* The context of the match bit: how many of left and top matched. */
static int mv_same_ctx(const uint8_t* same, int nbx, int b) {
    int x = b % nbx, y = b / nbx;
    return (x > 0 && same[b - 1]) + (y > 0 && same[b - nbx]);
}

/* How many direct bits a magnitude past the adaptive ones escapes to: 8
 * in an album, whose vectors fit int8, and 10 in a sequence, whose
 * anchors sit several frames apart (see NVDRV_MV_MAX). */
#define MV_ESC_ALBUM 8
#define MV_ESC_SEQ   10

static void mv_enc_component(NvdrEncoder* enc, MvModels* m, int c, int v, int can_be_zero, int esc) {
    if (can_be_zero) {
        nvdr_enc_bit(enc, &m->zero[c], v != 0);
        if (!v) return;
    }
    nvdr_enc_bit(enc, &m->sign[c], v < 0);
    int remaining = (v < 0 ? -v : v) - 1;
    for (int i = 0; i < MV_MAG_CTX; i++) {
        int more = remaining > i;
        nvdr_enc_bit(enc, &m->mag[c][i], more);
        if (!more) return;
    }
    nvdr_enc_direct(enc, (uint32_t)(remaining - MV_MAG_CTX), esc);
}

static int mv_dec_component(NvdrDecoder* dec, MvModels* m, int c, int can_be_zero, int esc) {
    if (can_be_zero && !nvdr_dec_bit(dec, &m->zero[c])) return 0;
    int negative = nvdr_dec_bit(dec, &m->sign[c]);
    int remaining = 0, i = 0;
    for (; i < MV_MAG_CTX; i++) {
        if (!nvdr_dec_bit(dec, &m->mag[c][i])) break;
        remaining = i + 1;
    }
    if (i == MV_MAG_CTX) remaining = MV_MAG_CTX + (int)nvdr_dec_direct(dec, esc);
    return negative ? -(remaining + 1) : remaining + 1;
}

/* Roughly what a difference costs under the binarisation above, for the
 * search to weigh against the prediction error it saves. */
static int mv_component_bits(int v, int can_be_zero) {
    int bits = can_be_zero;
    if (!v) return bits;
    int a = v < 0 ? -v : v;
    return bits + 1 + (a <= MV_MAG_CTX ? a : MV_MAG_CTX + 8);
}

static int mv_bits(int dx, int dy) {
    if (!dx && !dy) return 1;
    return 1 + mv_component_bits(dx, 1) + mv_component_bits(dy, dx != 0);
}

/* One block's vector against its prediction; `same` holds, per block,
 * whether it matched. */
static void enc_vector(NvdrEncoder* enc, MvModels* m, uint8_t* same, const int16_t* vx,
                       const int16_t* vy, const int16_t* mx, const int16_t* my, int nbx, int b, int esc) {
    int px, py;
    mv_predict(vx, vy, mx, my, nbx, b, &px, &py);
    int ex = vx[b] - px, ey = vy[b] - py;
    same[b] = !ex && !ey;
    nvdr_enc_bit(enc, &m->same[mv_same_ctx(same, nbx, b)], !same[b]);
    if (same[b]) return;
    mv_enc_component(enc, m, 0, ex, 1, esc);
    mv_enc_component(enc, m, 1, ey, ex != 0, esc);
}

/* The decoder's side; -1 for a vector outside -lim-1 .. lim quarter
 * pixels (int8 for lim 127), which is damage, not motion. */
static int dec_vector(NvdrDecoder* dec, MvModels* m, uint8_t* same, int16_t* vx, int16_t* vy,
                      const int16_t* mx, const int16_t* my, int nbx, int b, int esc, int lim) {
    int px, py;
    mv_predict(vx, vy, mx, my, nbx, b, &px, &py);
    same[b] = !nvdr_dec_bit(dec, &m->same[mv_same_ctx(same, nbx, b)]);
    int ex = 0, ey = 0;
    if (!same[b]) {
        ex = mv_dec_component(dec, m, 0, 1, esc);
        ey = mv_dec_component(dec, m, 1, ex != 0, esc);
    }
    int x = px + ex, y = py + ey;
    if (x < -lim - 1 || x > lim || y < -lim - 1 || y > lim) return -1;
    vx[b] = (int16_t)x;
    vy[b] = (int16_t)y;
    return 0;
}

static uint8_t* pack_field(const int16_t* vx, const int16_t* vy, const int16_t* mx, const int16_t* my,
                           int nbx, int nby, int esc, size_t* out_len) {
    int nb = nbx * nby;
    uint8_t* same = (uint8_t*)malloc((size_t)nb);
    if (!same) return NULL;
    MvModels m;
    mv_models_init(&m);
    NvdrEncoder enc;
    if (nvdr_enc_init(&enc, (size_t)nb / 2 + 64) != 0) { free(same); return NULL; }
    for (int b = 0; b < nb; b++) enc_vector(&enc, &m, same, vx, vy, mx, my, nbx, b, esc);
    free(same);
    if (nvdr_enc_finish(&enc) != 0) { nvdr_enc_free(&enc); return NULL; }
    *out_len = enc.count;
    return enc.bytes;      /* ownership passes to the caller */
}

static int unpack_field(const uint8_t* packed, size_t len, int nbx, int nby, const int16_t* mx,
                        const int16_t* my, int esc, int lim, int16_t* vx, int16_t* vy) {
    int nb = nbx * nby;
    if (nb <= 0) return -1;
    uint8_t* same = (uint8_t*)malloc((size_t)nb);
    if (!same) return -1;
    MvModels m;
    mv_models_init(&m);
    NvdrDecoder dec;
    nvdr_dec_init(&dec, packed, len);
    for (int b = 0; b < nb; b++)
        if (dec_vector(&dec, &m, same, vx, vy, mx, my, nbx, b, esc, lim) != 0) {
            free(same); return -1;
        }
    free(same);
    return 0;
}

/*
 * The search above picks each block's vector by prediction error alone.
 * This pass revisits the blocks in coding order, when the prediction each
 * one will be coded against is known, and trades error against the bits
 * the vector costs: a block keeps its own vector only if that beats the
 * predicted one, or a neighbour's, by more than the difference is worth.
 * It has to run in order, since every choice moves the prediction of the
 * blocks after it; it only evaluates a handful of candidates per block.
 */
static void field_rd(const NvdrImage* cur, const Subpel* ref, int block, int lim,
                     const int16_t* mx, const int16_t* my, int lambda, int16_t* vx, int16_t* vy) {
    int nbx = (cur->width + block - 1) / block;
    int nby = (cur->height + block - 1) / block;
    for (int b = 0; b < nbx * nby; b++) {
        int x0 = (b % nbx) * block, y0 = (b / nbx) * block;
        int bw = cur->width - x0 < block ? cur->width - x0 : block;
        int bh = cur->height - y0 < block ? cur->height - y0 : block;
        int px, py;
        mv_predict(vx, vy, mx, my, nbx, b, &px, &py);
        int cand[9][2] = {
            { px, py }, { vx[b], vy[b] }, { mx[b], my[b] },
            { b % nbx ? vx[b - 1] : mx[b], b % nbx ? vy[b - 1] : my[b] },
            { b >= nbx ? vx[b - nbx] : mx[b], b >= nbx ? vy[b - nbx] : my[b] },
            { px - 1, py }, { px + 1, py }, { px, py - 1 }, { px, py + 1 },
        };
        int best = INT_MAX, bx = px, by = py;
        for (int c = 0; c < 9; c++) {
            int cx = cand[c][0], cy = cand[c][1];
            int dup = 0;
            for (int k = 0; k < c; k++) dup |= cand[k][0] == cx && cand[k][1] == cy;
            if (dup) continue;
            int rate = lambda * mv_bits(cx - px, cy - py);
            if (rate >= best) continue;
            if (cx < -lim || cx > lim || cy < -lim || cy > lim) continue;
            int cost = block_sad_q(cur, ref, x0, y0, bw, bh, cx, cy, best - rate) + rate;
            if (cost < best) { best = cost; bx = cx; by = cy; }
        }
        vx[b] = (int16_t)bx;
        vy[b] = (int16_t)by;
    }
}


/* --------------------------------------------------- the motion model */

/*
 * THE MOTION MODEL
 * ----------------
 * A camera that zooms or turns moves every block by a slightly different
 * vector, varying smoothly across the frame, and a median of neighbours
 * pays for each step of that gradient: on a slow zoom the field was two
 * thirds of every predicted frame. So each field in a sequence carries an
 * affine model of the frame's motion,
 *
 *     mx = a0 + (a1 * cx + a2 * cy + 32768) >> 16
 *     my = b0 + (b1 * cx + b2 * cy + 32768) >> 16
 *
 * in quarter pixels at the block's centre (cx, cy), with a0 and b0 in
 * quarter pixels and the four slopes in 65536ths of a quarter pixel per
 * pixel, each an int16 ahead of the field (12 bytes a list; a list whose
 * model is the frame header's global vector, a plain translation, is
 * flagged in the header instead and costs nothing). Vectors are
 * then predicted as the model plus how far the neighbours stray from it
 * (see mv_predict). The encoder fits the model to its searched vectors by
 * least squares, twice more on the blocks that agree with the last fit,
 * so a moving object does not drag the camera's motion with it.
 */
#define MODEL_BYTES 12
/* Frame header byte 18: which lists carry an affine model. */
#define FRAME_MODEL0 1
#define FRAME_MODEL1 2
#define FRAME_OBMC   4   /* the prediction's blocks overlap (format 11) */

typedef struct { int a0, a1, a2, b0, b1, b2; } Model;

static void model_fill(const Model* m, int w, int h, int block, int16_t* mx, int16_t* my) {
    int nbx = (w + block - 1) / block, nby = (h + block - 1) / block;
    for (int by = 0; by < nby; by++)
        for (int bx = 0; bx < nbx; bx++) {
            int cx = bx * block + block / 2, cy = by * block + block / 2;
            int b = by * nbx + bx;
            /* In 64 bits: a slope times a coordinate overflows 32 on a
             * frame 65535 wide, and a damaged file can say that. */
            int64_t sx = ((int64_t)m->a1 * cx + (int64_t)m->a2 * cy + 32768) >> 16;
            int64_t sy = ((int64_t)m->b1 * cx + (int64_t)m->b2 * cy + 32768) >> 16;
            int64_t vx = m->a0 + sx, vy = m->b0 + sy;
            mx[b] = (int16_t)(vx < -NVDRV_MV_MAX ? -NVDRV_MV_MAX : vx > NVDRV_MV_MAX ? NVDRV_MV_MAX : vx);
            my[b] = (int16_t)(vy < -NVDRV_MV_MAX ? -NVDRV_MV_MAX : vy > NVDRV_MV_MAX ? NVDRV_MV_MAX : vy);
        }
}

static void model_put(const Model* m, uint8_t* p) {
    const int v[6] = { m->a0, m->a1, m->a2, m->b0, m->b1, m->b2 };
    for (int i = 0; i < 6; i++) put_u16v(p + 2 * i, (uint16_t)(int16_t)v[i]);
}

static void model_get(Model* m, const uint8_t* p) {
    m->a0 = (int16_t)get_u16v(p);     m->a1 = (int16_t)get_u16v(p + 2);
    m->a2 = (int16_t)get_u16v(p + 4); m->b0 = (int16_t)get_u16v(p + 6);
    m->b1 = (int16_t)get_u16v(p + 8); m->b2 = (int16_t)get_u16v(p + 10);
}

/* Least squares of v = c0 + c1 x + c2 y over the blocks in `use`. */
static int fit_plane(const int16_t* v, const uint8_t* use, int nbx, int nby, int block, double c[3]) {
    double A[3][4] = { { 0 } };
    int n = 0;
    for (int b = 0; b < nbx * nby; b++) {
        if (!use[b]) continue;
        double p[3] = { 1.0, (b % nbx) * block + block / 2, (b / nbx) * block + block / 2 };
        for (int i = 0; i < 3; i++) {
            for (int j = 0; j < 3; j++) A[i][j] += p[i] * p[j];
            A[i][3] += p[i] * v[b];
        }
        n++;
    }
    if (n < 6) return -1;
    for (int i = 0; i < 3; i++) {
        int piv = i;
        for (int r = i + 1; r < 3; r++) if (fabs(A[r][i]) > fabs(A[piv][i])) piv = r;
        for (int k = 0; k < 4; k++) { double t = A[i][k]; A[i][k] = A[piv][k]; A[piv][k] = t; }
        if (fabs(A[i][i]) < 1e-9) return -1;
        for (int r = 0; r < 3; r++) {
            if (r == i) continue;
            double f = A[r][i] / A[i][i];
            for (int k = i; k < 4; k++) A[r][k] -= f * A[i][k];
        }
    }
    for (int i = 0; i < 3; i++) c[i] = A[i][3] / A[i][i];
    return 0;
}

static int round_clamp(double v, int lim) {
    long r = lrint(v);
    return (int)(r < -lim ? -lim : (r > lim ? lim : r));
}

/* The model of a searched field; one translation by (gx, gy) quarter
 * pixels when the fit fails. */
static int model_fit(const int16_t* vx, const int16_t* vy, int w, int h, int block,
                     int gx, int gy, Model* m) {
    int nbx = (w + block - 1) / block, nby = (h + block - 1) / block, nb = nbx * nby;
    m->a0 = gx; m->b0 = gy; m->a1 = m->a2 = m->b1 = m->b2 = 0;
    uint8_t* use = (uint8_t*)malloc((size_t)nb);
    int* dev = (int*)malloc(sizeof(int) * (size_t)nb);
    int affine = 0;
    if (!use || !dev) { free(use); free(dev); return 0; }
    memset(use, 1, (size_t)nb);
    double cx[3], cy[3];
    int ok = 0;
    for (int pass = 0; pass < 3; pass++) {
        if (fit_plane(vx, use, nbx, nby, block, cx) != 0 || fit_plane(vy, use, nbx, nby, block, cy) != 0) break;
        ok = 1;
        /* Keep the blocks within 2.5 times the median deviation, and never
         * reject a block within one pixel. */
        for (int b = 0; b < nb; b++) {
            double px = (b % nbx) * block + block / 2, py = (b / nbx) * block + block / 2;
            double ex = vx[b] - (cx[0] + cx[1] * px + cx[2] * py);
            double ey = vy[b] - (cy[0] + cy[1] * px + cy[2] * py);
            dev[b] = (int)(fabs(ex) + fabs(ey));
        }
        int hist[64] = { 0 }, med = 0, acc = 0;
        for (int b = 0; b < nb; b++) hist[dev[b] < 63 ? dev[b] : 63]++;
        while (med < 63 && (acc += hist[med]) < nb / 2) med++;
        int keep = med * 5 / 2 > 4 ? med * 5 / 2 : 4;
        for (int b = 0; b < nb; b++) use[b] = dev[b] <= keep;
    }
    if (ok) {
        Model a;
        a.a1 = round_clamp(cx[1] * 65536.0, 32767); a.a2 = round_clamp(cx[2] * 65536.0, 32767);
        a.b1 = round_clamp(cy[1] * 65536.0, 32767); a.b2 = round_clamp(cy[2] * 65536.0, 32767);
        a.a0 = round_clamp(cx[0], 32767); a.b0 = round_clamp(cy[0], 32767);
        /* A field of noise (flat or periodic texture, where every offset
         * matches about as well) fits slopes that are not there, and a
         * wrong model costs every block. So the model has to predict
         * clearly more blocks to within a quarter pixel than the global
         * translation does. */
        int16_t* mx = (int16_t*)malloc(sizeof(int16_t) * (size_t)nb * 2);
        if (mx) {
            model_fill(&a, w, h, block, mx, mx + nb);
            int hit_model = 0, hit_trans = 0;
            for (int b = 0; b < nb; b++) {
                hit_model += abs(vx[b] - mx[b]) + abs(vy[b] - mx[nb + b]) <= 1;
                hit_trans += abs(vx[b] - gx) + abs(vy[b] - gy) <= 1;
            }
            if (hit_model > hit_trans + hit_trans / 8 + nb / 64) { *m = a; affine = 1; }
            free(mx);
        }
    }
    free(use); free(dev);
    return affine;
}

/* ------------------------------------------------------- B frames */

/*
 * BI-PREDICTION
 * -------------
 * A B frame sits between two decoded frames and each of its blocks is
 * predicted from the one before (forward), the one after (backward), or
 * the rounded mean of both. The mean is what makes B frames cheap: two
 * independent guesses at the same content average their noise and their
 * interpolation error down, and what one reference cannot see (the
 * background a moving object uncovers) the other usually can.
 *
 * The field codes, per block, the mode, then the vector of each list the
 * block uses against that list's own median prediction. A list the block
 * does not use takes its prediction as the vector, for free, so the
 * predictions of the blocks after it stay continuous. The mode is two
 * adaptive bits, "not the mean" and then "backward", each conditioned on
 * how many of the left and top neighbours had the same answer.
 */
#define MODE_BI  0
#define MODE_FWD 1
#define MODE_BWD 2


static void block_predict_bi(const Subpel* r0, const Subpel* r1, NvdrImage* dst, int block,
                             const int16_t* v0x, const int16_t* v0y,
                             const int16_t* v1x, const int16_t* v1y, const uint8_t* mode) {
    int nbx = (dst->width + block - 1) / block;
#ifdef _OPENMP
#pragma omp parallel for schedule(static)
#endif
    for (int y = 0; y < dst->height; y++) {
        size_t row = (size_t)(y / block) * nbx;
        unsigned char* out = dst->pixels + (size_t)y * dst->width * 3;
        int pa[ROW_MAX], pb[ROW_MAX];
        for (int x = 0; x < dst->width; x += block) {
            size_t b = row + (size_t)(x / block);
            int n = dst->width - x < block ? dst->width - x : block;
            if (mode[b] != MODE_BWD) qrow(r0, x, y, v0x[b], v0y[b], n, pa);
            if (mode[b] != MODE_FWD) qrow(r1, x, y, v1x[b], v1y[b], n, pb);
            for (int i = 0; i < 3 * n; i++)
                out[(size_t)x * 3 + i] = (unsigned char)(mode[b] == MODE_FWD ? pa[i] : mode[b] == MODE_BWD ? pb[i]
                                                         : (pa[i] + pb[i] + 1) >> 1);
        }
    }
}

/* ------------------------------------------------ variable block size */

/*
 * VARIABLE BLOCKS (sequence format 9)
 * -----------------------------------
 * A field of 16x16 blocks follows the camera cheaply and an object's edge
 * badly: the block that straddles it takes one vector for two motions.
 * Each block of a sequence's field may now split into four halves, each
 * with its own vector (and in a B frame its own mode). The field lives on
 * the half-size grid: every cell holds its vector, a whole block writes
 * the same one into its cells.
 *
 * Per block, in raster order: a split bit, conditioned on whether the
 * left and upper blocks split; then its units, the block itself or its
 * four halves in z-order, each coded as a block of the old field was: a
 * P frame's vector, a B frame's mode and the vectors of the lists it
 * uses. A unit's vector is predicted as the motion model at its centre
 * plus the median of how far three neighbouring cells stray from the
 * model: left of its top-left cell, above it, and above-right of the
 * unit, or above-left when that is not coded yet (the lower-right half
 * of a split block, whose above-right lies in the next block), as H.264
 * does. On the top row only the left neighbour counts.
 */
typedef struct { int g, nfx, nfy, block, nbx, nby, w, h; } Grid;

static void grid_init(Grid* G, int w, int h, int block) {
    G->block = block; G->g = block / 2; G->w = w; G->h = h;
    G->nfx = (w + G->g - 1) / G->g; G->nfy = (h + G->g - 1) / G->g;
    G->nbx = (w + block - 1) / block; G->nby = (h + block - 1) / block;
}

/*
 * OVERLAPPED BLOCKS (sequence format 11)
 * --------------------------------------
 * A block's vector is right for the middle of the block and less so at
 * its edges, where the next block's motion starts: the prediction steps
 * at every edge between two vectors, and the step is texture the frame
 * has to code. So, as H.263 and AV1 do, each cell of the field is then
 * blended near its edges with the prediction its neighbours' motion
 * makes of the same pixels: first the rows toward the cells above and
 * below, then the columns toward the cells left and right, each over half
 * the cell, with AV1's masks (the cell's own weight, in 64ths, from the
 * edge in). A neighbour moving exactly as the cell does changes nothing
 * and is skipped, so only the seams between different motions are
 * touched; there are none inside an unsplit block. All integer, the same
 * in nvdrv.js. A frame header flag (FRAME_OBMC) says whether a frame's
 * blocks overlap: the encoder keeps whichever prediction is nearer the
 * source, because on the regression gate's 128x128 clip, whose 4x4 cells
 * put nearly half the pixels next to an edge and whose object has sharp
 * edges, overlapping every frame cost 27% more bytes.
 *
 * Measured against format 10, BD-rate on PSNR-Y over 25 frames: -2.1 to
 * -2.2% on the two pans and the clip with three objects, -0.7% with the
 * camera still, +0.2% on the whole-pixel pan over a photo. Overlapping a
 * quarter of the cell or all of it did worse (-0.8/-1.5% and +2.9% on
 * the photo pan), and so did leaving out neighbours whose vectors differ
 * by a quarter pixel or two: small differences are where the blend
 * smooths the most.
 */
static const uint8_t OBMC_M1[1] = { 64 };
static const uint8_t OBMC_M2[2] = { 45, 64 };
static const uint8_t OBMC_M4[4] = { 39, 50, 59, 64 };
static const uint8_t OBMC_M8[8] = { 36, 42, 48, 53, 57, 61, 64, 64 };
static const uint8_t OBMC_M16[16] = { 34, 37, 40, 43, 46, 49, 52, 54, 56, 58, 60, 61, 64, 64, 64, 64 };
static const uint8_t OBMC_M32[32] = { 33, 35, 36, 38, 40, 41, 43, 44, 45, 47, 48, 50, 51, 52, 53, 55,
                                      56, 57, 58, 59, 60, 60, 61, 62, 64, 64, 64, 64, 64, 64, 64, 64 };

static const uint8_t* obmc_mask(int len) {
    return len >= 32 ? OBMC_M32 : len >= 16 ? OBMC_M16 : len >= 8 ? OBMC_M8
         : len >= 4 ? OBMC_M4 : len >= 2 ? OBMC_M2 : OBMC_M1;
}

typedef struct {
    const Subpel *r0, *r1;
    const int16_t *v0x, *v0y, *v1x, *v1y;
    const uint8_t* mode;         /* NULL in a P frame */
} Motion;

/* One channel of the prediction cell b's motion makes at (x, y). */
static inline int motion_sample(const Motion* M, int b, int x, int y, int c) {
    int md = M->mode ? M->mode[b] : MODE_FWD;
    if (md == MODE_FWD) return qsample(M->r0, x, y, M->v0x[b], M->v0y[b], c);
    if (md == MODE_BWD) return qsample(M->r1, x, y, M->v1x[b], M->v1y[b], c);
    return (qsample(M->r0, x, y, M->v0x[b], M->v0y[b], c) +
            qsample(M->r1, x, y, M->v1x[b], M->v1y[b], c) + 1) >> 1;
}

static int motion_same(const Motion* M, int a, int b) {
    int ma = M->mode ? M->mode[a] : MODE_FWD, mb = M->mode ? M->mode[b] : MODE_FWD;
    if (ma != mb) return 0;
    if (ma != MODE_BWD && (M->v0x[a] != M->v0x[b] || M->v0y[a] != M->v0y[b])) return 0;
    if (ma != MODE_FWD && (M->v1x[a] != M->v1x[b] || M->v1y[a] != M->v1y[b])) return 0;
    return 1;
}

static void obmc_apply(const Grid* G, const Motion* M, NvdrImage* dst) {
    int g = G->g, L = g / 2 > 0 ? g / 2 : 1, w = dst->width, h = dst->height;
    const uint8_t* mask = obmc_mask(L);
#ifdef _OPENMP
#pragma omp parallel for schedule(dynamic, 1)
#endif
    for (int fy = 0; fy < G->nfy; fy++)
        for (int fx = 0; fx < G->nfx; fx++) {
            int b = fy * G->nfx + fx, x0 = fx * g, y0 = fy * g;
            int bw = w - x0 < g ? w - x0 : g, bh = h - y0 < g ? h - y0 : g;
            /* Rows toward the cells above and below, then columns toward
             * the cells left and right. */
            for (int side = 0; side < 4; side++) {
                int n;
                if (side == 0) { if (fy == 0) continue; n = b - G->nfx; }
                else if (side == 1) { if (fy + 1 >= G->nfy) continue; n = b + G->nfx; }
                else if (side == 2) { if (fx == 0) continue; n = b - 1; }
                else { if (fx + 1 >= G->nfx) continue; n = b + 1; }
                if (motion_same(M, b, n)) continue;
                int vertical = side < 2, extent = vertical ? bh : bw;
                int len = L < extent ? L : extent;
                for (int d = 0; d < len; d++) {
                    int m = mask[d];
                    if (m == 64) continue;
                    /* d pixels in from the shared edge. */
                    int line = side == 0 ? d : side == 1 ? bh - 1 - d : side == 2 ? d : bw - 1 - d;
                    int count = vertical ? bw : bh;
                    for (int k = 0; k < count; k++) {
                        int x = vertical ? x0 + k : x0 + line, y = vertical ? y0 + line : y0 + k;
                        unsigned char* o = dst->pixels + ((size_t)y * w + x) * 3;
                        for (int c = 0; c < 3; c++)
                            o[c] = (unsigned char)((m * o[c] + (64 - m) * motion_sample(M, n, x, y, c) + 32) >> 6);
                    }
                }
            }
        }
}

/* Absolute error of the overlapped prediction against `cur` over a
 * rectangle, stopping once past `limit`. */
/* A row of cells' own predictions, n pixels from (x, y): motion_sample()
 * a run at a time, one run per cell. */
static void motion_row(const Grid* G, const Motion* M, int x, int y, int n, int* out) {
    int pa[ROW_MAX], pb[ROW_MAX];
    for (int i = 0; i < n;) {
        int xx = x + i, b = (y / G->g) * G->nfx + xx / G->g;
        int run = G->g - xx % G->g;
        if (run > n - i) run = n - i;
        int md = M->mode ? M->mode[b] : MODE_FWD;
        if (md != MODE_BWD) qrow(M->r0, xx, y, M->v0x[b], M->v0y[b], run, pa);
        if (md != MODE_FWD) qrow(M->r1, xx, y, M->v1x[b], M->v1y[b], run, pb);
        for (int k = 0; k < 3 * run; k++)
            out[3 * i + k] = md == MODE_FWD ? pa[k] : md == MODE_BWD ? pb[k] : (pa[k] + pb[k] + 1) >> 1;
        i += run;
    }
}

/* Cell n's own prediction for n pixels of row y from x: motion_sample()
 * a run at a time. */
static void cell_run(const Motion* M, int n, int x, int y, int len, int* out) {
    int pa[ROW_MAX], pb[ROW_MAX];
    int md = M->mode ? M->mode[n] : MODE_FWD;
    if (md != MODE_BWD) qrow(M->r0, x, y, M->v0x[n], M->v0y[n], len, pa);
    if (md != MODE_FWD) qrow(M->r1, x, y, M->v1x[n], M->v1y[n], len, pb);
    for (int k = 0; k < 3 * len; k++)
        out[k] = md == MODE_FWD ? pa[k] : md == MODE_BWD ? pb[k] : (pa[k] + pb[k] + 1) >> 1;
}

/* What obmc_blend() gives every pixel, a row at a time: for each cell the
 * row crosses, which of its sides blend is decided once, and the
 * neighbours' predictions are read as runs. The sides are applied in
 * obmc_blend()'s order, above, below, left, right, so every pixel comes
 * out the same. */
static int obmc_sad(const Grid* G, const Motion* M, const NvdrImage* cur,
                    int x0, int y0, int x1, int y1, int limit) {
    int L = G->g / 2 > 0 ? G->g / 2 : 1, acc = 0, g = G->g;
    const uint8_t* mask = obmc_mask(L);
    int own[ROW_MAX], nb[ROW_MAX];
    for (int y = y0; y < y1; y++) {
        const unsigned char* a = cur->pixels + ((size_t)y * cur->width + x0) * 3;
        motion_row(G, M, x0, y, x1 - x0, own);
        int fy = y / g, cy0 = fy * g, bh = G->h - cy0 < g ? G->h - cy0 : g;
        for (int fx = x0 / g; fx * g < x1; fx++) {
            int b = fy * G->nfx + fx, cx0 = fx * g, bw = G->w - cx0 < g ? G->w - cx0 : g;
            int xs = cx0 > x0 ? cx0 : x0, xe = cx0 + bw < x1 ? cx0 + bw : x1;
            int* o = own + 3 * (xs - x0);
            /* above and below: every pixel of the row in this cell, or none */
            for (int side = 0; side < 2; side++) {
                int n, d;
                if (side == 0) { if (fy == 0) continue; n = b - G->nfx; d = y - cy0; }
                else { if (fy + 1 >= G->nfy) continue; n = b + G->nfx; d = cy0 + bh - 1 - y; }
                if (d >= (L < bh ? L : bh) || mask[d] == 64 || motion_same(M, b, n)) continue;
                int m = mask[d];
                cell_run(M, n, xs, y, xe - xs, nb);
                for (int k = 0; k < 3 * (xe - xs); k++) o[k] = (m * o[k] + (64 - m) * nb[k] + 32) >> 6;
            }
            /* left and right: the pixels within L of that edge */
            int lim = L < bw ? L : bw;
            if (fx > 0 && !motion_same(M, b, b - 1)) {
                int e = cx0 + lim < xe ? cx0 + lim : xe;
                if (e > xs) {
                    cell_run(M, b - 1, xs, y, e - xs, nb);
                    for (int x = xs; x < e; x++) {
                        int m = mask[x - cx0];
                        if (m == 64) continue;
                        for (int c = 0; c < 3; c++) {
                            int* q = own + 3 * (x - x0) + c;
                            *q = (m * *q + (64 - m) * nb[3 * (x - xs) + c] + 32) >> 6;
                        }
                    }
                }
            }
            if (fx + 1 < G->nfx && !motion_same(M, b, b + 1)) {
                int s0 = cx0 + bw - lim > xs ? cx0 + bw - lim : xs;
                if (xe > s0) {
                    cell_run(M, b + 1, s0, y, xe - s0, nb);
                    for (int x = s0; x < xe; x++) {
                        int m = mask[cx0 + bw - 1 - x];
                        if (m == 64) continue;
                        for (int c = 0; c < 3; c++) {
                            int* q = own + 3 * (x - x0) + c;
                            *q = (m * *q + (64 - m) * nb[3 * (x - s0) + c] + 32) >> 6;
                        }
                    }
                }
            }
        }
        for (int k = 0; k < 3 * (x1 - x0); k++) { int d = a[k] - own[k]; acc += d < 0 ? -d : d; }
        if (acc >= limit) return acc;
    }
    return acc;
}

static int16_t model_point(const Model* m, int px, int py, int x_or_y) {
    int64_t s = x_or_y ? ((int64_t)m->b1 * px + (int64_t)m->b2 * py + 32768) >> 16
                       : ((int64_t)m->a1 * px + (int64_t)m->a2 * py + 32768) >> 16;
    int64_t v = (x_or_y ? m->b0 : m->a0) + s;
    return (int16_t)(v < -NVDRV_MV_MAX ? -NVDRV_MV_MAX : v > NVDRV_MV_MAX ? NVDRV_MV_MAX : v);
}

static void unit_model(const Grid* G, const Model* M, int fx, int fy, int w, int* ux, int* uy) {
    int cx = fx * G->g + w * G->g / 2, cy = fy * G->g + w * G->g / 2;
    *ux = model_point(M, cx, cy, 0); *uy = model_point(M, cx, cy, 1);
}

/* dx, dy hold each coded cell's deviation from the model at its unit's
 * centre, so a field that follows the model is predicted exactly. */
static void vf_pred(const Grid* G, const Model* M, const int16_t* dx, const int16_t* dy,
                    int fx, int fy, int w, int* px, int* py) {
    int ux, uy;
    unit_model(G, M, fx, fy, w, &ux, &uy);
    int n = G->nfx, c = fy * n + fx;
    if (fy == 0) {
        *px = ux + (fx > 0 ? dx[c - 1] : 0);
        *py = uy + (fx > 0 ? dy[c - 1] : 0);
        return;
    }
    int t = c - n;
    int lx = fx > 0 ? dx[c - 1] : 0, ly = fx > 0 ? dy[c - 1] : 0;
    /* Above-right is coded unless it is in this block row and the next
     * block: fy odd means this block row. */
    int trx = fx + w, tr_ok = trx < G->nfx && (!(fy & 1) || trx / 2 == fx / 2);
    int rx, ry;
    if (tr_ok) { rx = dx[t + w]; ry = dy[t + w]; }
    else if (fx > 0) { rx = dx[t - 1]; ry = dy[t - 1]; }
    else { rx = ry = 0; }
    *px = ux + median3(lx, dx[t], rx);
    *py = uy + median3(ly, dy[t], ry);
}

/* The cells of a unit that exist. */
static void vf_fill16(const Grid* G, int16_t* a, int fx, int fy, int w, int v) {
    for (int j = fy; j < fy + w && j < G->nfy; j++)
        for (int i = fx; i < fx + w && i < G->nfx; i++) a[j * G->nfx + i] = (int16_t)v;
}
static void vf_fill8(const Grid* G, uint8_t* a, int fx, int fy, int w, int v) {
    for (int j = fy; j < fy + w && j < G->nfy; j++)
        for (int i = fx; i < fx + w && i < G->nfx; i++) a[j * G->nfx + i] = (uint8_t)v;
}

static int vf_same_ctx(const Grid* G, const uint8_t* same, int fx, int fy) {
    int c = fy * G->nfx + fx;
    return (fx > 0 && same[c - 1]) + (fy > 0 && same[c - G->nfx]);
}


static int vf_mode_ctx(const Grid* G, const uint8_t* mode, int fx, int fy, int which) {
    int c = fy * G->nfx + fx, n = 0;
    if (fx > 0) n += which ? mode[c - 1] == MODE_BWD : mode[c - 1] != MODE_BI;
    if (fy > 0) n += which ? mode[c - G->nfx] == MODE_BWD : mode[c - G->nfx] != MODE_BI;
    return n;
}

static int vf_split_ctx(const Grid* G, const uint8_t* split, int bx, int by) {
    return (bx > 0 && split[by * G->nbx + bx - 1]) + (by > 0 && split[(by - 1) * G->nbx + bx]);
}

/* Whether a block has more than one cell to split into. */
static int vf_can_split(const Grid* G, int bx, int by) {
    return 2 * bx + 1 < G->nfx || 2 * by + 1 < G->nfy;
}

/* The units of block (bx, by): itself, or its halves that exist. */
static int vf_units(const Grid* G, int bx, int by, int split, int u[4][3]) {
    int k = 0;
    if (!split) { u[0][0] = 2 * bx; u[0][1] = 2 * by; u[0][2] = 2; return 1; }
    for (int s = 0; s < 4; s++) {
        int fx = 2 * bx + (s & 1), fy = 2 * by + (s >> 1);
        if (fx >= G->nfx || fy >= G->nfy) continue;
        u[k][0] = fx; u[k][1] = fy; u[k][2] = 1; k++;
    }
    return k;
}

typedef struct {
    const Grid* G;
    const Model* M;
    int16_t *vx, *vy;
    int16_t *dx, *dy;       /* per cell, its unit's vector minus the model at the unit's centre */
    uint8_t* same;
    MvModels* mm;
    /* Per cell, the vector the motion of a frame already decoded predicts
     * for this list (see TEMPORAL PREDICTION), where tok is set; tok NULL
     * when there is none for the frame. */
    const int16_t *tx, *ty;
    const uint8_t* tok;
} VfList;

/* Whether a unit at cell c has a temporal prediction worth a flag: one,
 * and not the spatial prediction (px, py) already. */
static int vf_has_temporal(const VfList* L, int c, int px, int py) {
    return L->tok && L->tok[c] && (L->tx[c] != px || L->ty[c] != py);
}

/* The "same as predicted" flag's context in a sequence: the neighbours'
 * flags, and whether the temporal prediction agrees with the spatial one
 * (0 none, 1 agrees, 2 differs). Half the vectors of a B frame strayed
 * from the spatial prediction and the flag cost nearly a bit; where both
 * predictions agree it is almost always kept, where they differ much
 * less often. */
static int vf_same_ctx_t(const VfList* L, int fx, int fy, int px, int py) {
    int c = fy * L->G->nfx + fx;
    int t = !L->tok || !L->tok[c] ? 0 : L->tx[c] == px && L->ty[c] == py ? 1 : 2;
    return vf_same_ctx(L->G, L->same, fx, fy) + 3 * t;
}

/* Roughly the bits a unit's vector costs, for the encoder's choices. */
static int vf_bits(const VfList* L, int c, int vx, int vy, int px, int py) {
    if (vx == px && vy == py) return 1;
    int t = vf_has_temporal(L, c, px, py);
    if (t && vx == L->tx[c] && vy == L->ty[c]) return 2;
    return mv_bits(vx - px, vy - py) + t;
}

static void vf_set(VfList* L, int fx, int fy, int w, int vx, int vy);

static void vf_set(VfList* L, int fx, int fy, int w, int vx, int vy) {
    int ux, uy;
    unit_model(L->G, L->M, fx, fy, w, &ux, &uy);
    vf_fill16(L->G, L->vx, fx, fy, w, vx);
    vf_fill16(L->G, L->vy, fx, fy, w, vy);
    vf_fill16(L->G, L->dx, fx, fy, w, vx - ux);
    vf_fill16(L->G, L->dy, fx, fy, w, vy - uy);
}

static void vf_enc_vector(NvdrEncoder* enc, VfList* L, int fx, int fy, int w) {
    int px, py;
    vf_pred(L->G, L->M, L->dx, L->dy, fx, fy, w, &px, &py);
    int c = fy * L->G->nfx + fx;
    int ex = L->vx[c] - px, ey = L->vy[c] - py;
    int same = !ex && !ey;
    nvdr_enc_bit(enc, &L->mm->same[vf_same_ctx_t(L, fx, fy, px, py)], !same);
    vf_fill8(L->G, L->same, fx, fy, w, same);
    vf_set(L, fx, fy, w, L->vx[c], L->vy[c]);
    if (same) return;
    if (vf_has_temporal(L, c, px, py)) {
        int t = L->vx[c] == L->tx[c] && L->vy[c] == L->ty[c];
        nvdr_enc_bit(enc, &L->mm->temporal, t);
        if (t) return;
    }
    mv_enc_component(enc, L->mm, 0, ex, 1, MV_ESC_SEQ);
    mv_enc_component(enc, L->mm, 1, ey, ex != 0, MV_ESC_SEQ);
}

static int vf_dec_vector(NvdrDecoder* dec, VfList* L, int fx, int fy, int w) {
    int px, py;
    vf_pred(L->G, L->M, L->dx, L->dy, fx, fy, w, &px, &py);
    int same = !nvdr_dec_bit(dec, &L->mm->same[vf_same_ctx_t(L, fx, fy, px, py)]);
    int ex = 0, ey = 0, c = fy * L->G->nfx + fx;
    if (!same && vf_has_temporal(L, c, px, py) && nvdr_dec_bit(dec, &L->mm->temporal)) {
        ex = L->tx[c] - px; ey = L->ty[c] - py;
    } else if (!same) {
        ex = mv_dec_component(dec, L->mm, 0, 1, MV_ESC_SEQ);
        ey = mv_dec_component(dec, L->mm, 1, ex != 0, MV_ESC_SEQ);
    }
    int x = px + ex, y = py + ey;
    if (x < -NVDRV_MV_MAX - 1 || x > NVDRV_MV_MAX || y < -NVDRV_MV_MAX - 1 || y > NVDRV_MV_MAX) return -1;
    vf_fill8(L->G, L->same, fx, fy, w, same);
    vf_set(L, fx, fy, w, x, y);
    return 0;
}

static void vf_inherit(VfList* L, int fx, int fy, int w) {
    int px, py;
    vf_pred(L->G, L->M, L->dx, L->dy, fx, fy, w, &px, &py);
    vf_set(L, fx, fy, w, px, py);
    vf_fill8(L->G, L->same, fx, fy, w, 1);
}

/*
 * DIRECT UNITS (sequence format 16). In a B frame, a unit both of whose
 * lists have a temporal prediction can take both, averaged, for one flag:
 * no mode, no vector. The flag comes first, its context the left and
 * upper units' flags. In a clean pan 85 to 90% of a B frame's units come
 * out direct and the field of the finest B frames halves: BD-rate -2.6
 * to -3.9% on the three test clips.
 */
static int vf_direct_ok(const VfList* l0, const VfList* l1, int c) {
    return l1 && l0->tok && l0->tok[c] && l1->tok && l1->tok[c];
}

static int vf_is_direct(const VfList* l0, const VfList* l1, int c) {
    return l0->vx[c] == l0->tx[c] && l0->vy[c] == l0->ty[c] && l1->vx[c] == l1->tx[c] && l1->vy[c] == l1->ty[c];
}

static void vf_direct(VfList* l0, VfList* l1, int fx, int fy, int w) {
    int c = fy * l0->G->nfx + fx;
    vf_set(l0, fx, fy, w, l0->tx[c], l0->ty[c]);
    vf_set(l1, fx, fy, w, l1->tx[c], l1->ty[c]);
    vf_fill8(l0->G, l0->same, fx, fy, w, 1);
    vf_fill8(l1->G, l1->same, fx, fy, w, 1);
}

/* P frames: l1 NULL, mode NULL. B frames: both lists and the modes. The
 * vectors of lists a unit does not use are overwritten with their
 * predictions, as the decoder will see them. */
static uint8_t* pack_vfield(const Grid* G, const uint8_t* split, const uint8_t* mode,
                            VfList* l0, VfList* l1, int priors, size_t* out_len) {
    size_t nf = (size_t)G->nfx * G->nfy;
    uint8_t* same = (uint8_t*)calloc(nf * 2, 1);
    if (!same) return NULL;
    FieldModels fm;
    field_models_init(&fm, priors, mode != NULL);
    NvdrProb *split_m = fm.split_m, *not_bi = fm.not_bi, *bwd = fm.bwd, *direct_m = fm.direct_m;
    l0->same = same; l0->mm = &fm.m0;
    if (l1) { l1->same = same + nf; l1->mm = &fm.m1; }
    uint8_t* dmode = mode ? (uint8_t*)calloc(nf * 2, 1) : NULL;    /* as decoded so far, for contexts */
    uint8_t* direct = dmode ? dmode + nf : NULL;                    /* per cell, whether direct */
    NvdrEncoder enc;
    if ((mode && !dmode) || nvdr_enc_init(&enc, nf + 64) != 0) { free(same); free(dmode); return NULL; }
    for (int by = 0; by < G->nby; by++)
        for (int bx = 0; bx < G->nbx; bx++) {
            int sp = split[by * G->nbx + bx];
            if (vf_can_split(G, bx, by))
                nvdr_enc_bit(&enc, &split_m[vf_split_ctx(G, split, bx, by)], sp);
            int u[4][3], nu = vf_units(G, bx, by, sp, u);
            for (int k = 0; k < nu; k++) {
                int fx = u[k][0], fy = u[k][1], w = u[k][2], c = fy * G->nfx + fx;
                int md = mode ? mode[c] : MODE_FWD;
                if (mode && vf_direct_ok(l0, l1, c)) {
                    int d = md == MODE_BI && vf_is_direct(l0, l1, c);
                    nvdr_enc_bit(&enc, &direct_m[vf_same_ctx(G, direct, fx, fy)], d);
                    vf_fill8(G, direct, fx, fy, w, d);
                    if (d) { vf_fill8(G, dmode, fx, fy, w, MODE_BI); vf_direct(l0, l1, fx, fy, w); continue; }
                }
                if (mode) {
                    nvdr_enc_bit(&enc, &not_bi[vf_mode_ctx(G, dmode, fx, fy, 0)], md != MODE_BI);
                    if (md != MODE_BI) nvdr_enc_bit(&enc, &bwd[vf_mode_ctx(G, dmode, fx, fy, 1)], md == MODE_BWD);
                    vf_fill8(G, dmode, fx, fy, w, md);
                }
                if (md != MODE_BWD) vf_enc_vector(&enc, l0, fx, fy, w); else vf_inherit(l0, fx, fy, w);
                if (l1) { if (md != MODE_FWD) vf_enc_vector(&enc, l1, fx, fy, w); else vf_inherit(l1, fx, fy, w); }
            }
        }
    free(same); free(dmode);
    prior_dump(mode ? 5 : 4, &fm, sizeof(fm));
    if (nvdr_enc_finish(&enc) != 0) { nvdr_enc_free(&enc); return NULL; }
    *out_len = enc.count;
    return enc.bytes;
}

/* `priors`: the field starts from them (format 22), not from even odds. */
static int unpack_vfield(const uint8_t* packed, size_t len, const Grid* G, uint8_t* split, uint8_t* mode,
                         VfList* l0, VfList* l1, int priors) {
    size_t nf = (size_t)G->nfx * G->nfy;
    uint8_t* same = (uint8_t*)calloc(nf * 3, 1);    /* list 0's flags, list 1's, the direct flags */
    if (!same) return -1;
    FieldModels fm;
    field_models_init(&fm, priors, mode != NULL);
    NvdrProb *split_m = fm.split_m, *not_bi = fm.not_bi, *bwd = fm.bwd, *direct_m = fm.direct_m;
    uint8_t* direct = same + 2 * nf;
    l0->same = same; l0->mm = &fm.m0;
    if (l1) { l1->same = same + nf; l1->mm = &fm.m1; }
    if (mode) memset(mode, 0, nf);
    NvdrDecoder dec;
    nvdr_dec_init(&dec, packed, len);
    int rc = 0;
    for (int by = 0; by < G->nby && !rc; by++)
        for (int bx = 0; bx < G->nbx && !rc; bx++) {
            int sp = vf_can_split(G, bx, by) ? nvdr_dec_bit(&dec, &split_m[vf_split_ctx(G, split, bx, by)]) : 0;
            split[by * G->nbx + bx] = (uint8_t)sp;
            int u[4][3], nu = vf_units(G, bx, by, sp, u);
            for (int k = 0; k < nu && !rc; k++) {
                int fx = u[k][0], fy = u[k][1], w = u[k][2], c = fy * G->nfx + fx;
                int md = MODE_FWD;
                if (mode && vf_direct_ok(l0, l1, c)) {
                    int d = nvdr_dec_bit(&dec, &direct_m[vf_same_ctx(G, direct, fx, fy)]);
                    vf_fill8(G, direct, fx, fy, w, d);
                    if (d) { vf_fill8(G, mode, fx, fy, w, MODE_BI); vf_direct(l0, l1, fx, fy, w); continue; }
                }
                if (mode) {
                    md = MODE_BI;
                    if (nvdr_dec_bit(&dec, &not_bi[vf_mode_ctx(G, mode, fx, fy, 0)]))
                        md = nvdr_dec_bit(&dec, &bwd[vf_mode_ctx(G, mode, fx, fy, 1)]) ? MODE_BWD : MODE_FWD;
                    vf_fill8(G, mode, fx, fy, w, md);
                }
                if (md != MODE_BWD) rc = vf_dec_vector(&dec, l0, fx, fy, w); else vf_inherit(l0, fx, fy, w);
                if (!rc && l1) { if (md != MODE_FWD) rc = vf_dec_vector(&dec, l1, fx, fy, w); else vf_inherit(l1, fx, fy, w); }
            }
        }
    free(same);
    return rc;
}

/*
 * Choosing the field. The searches give every block a vector at both
 * sizes; this pass walks the blocks in coding order, when each unit's
 * prediction is known, and codes each block whole or split, whichever
 * costs less error plus lambda times the bits its vectors (and modes)
 * cost, a unit's candidates being the searched vectors, the prediction
 * and its four neighbours at a quarter pixel, the model and the left and
 * upper vectors.
 */
/* Bits a split is charged beyond its flag: 0, 3 and 8 measured within a
 * tenth of a point of each other; 3 is marginally ahead. */
#define VF_SPLIT_BITS 3

typedef struct {
    const NvdrImage* cur;
    const Subpel *r0, *r1;          /* r1 NULL for a P frame */
    const Grid* G;
    VfList *l0, *l1;
    uint8_t* mode;                  /* per cell, B frames */
    int lambda;
    int ndirect, neligible;         /* units decided so far that could be direct, and were */
} VfDecide;

/* The direct flag's cost in eighths of a bit, `bit` set or not, as often
 * as the units decided so far set it: a fixed bit for the flag either
 * way overpriced it fourfold in the large frames, where nine units in
 * ten are direct, and underpriced it in small ones. */
static int direct_bits8(const VfDecide* D, int bit) {
    double p = (bit ? D->ndirect + 1.0 : D->neligible - D->ndirect + 1.0) / (D->neligible + 2.0);
    return (int)(-8.0 * log2(p) + 0.5);
}

/*
 * A candidate's error as the decoder will see it with overlapped blocks:
 * the unit's own prediction, blended toward the cells above and to the
 * left, whose motion is decided already, as obmc_apply() will blend it.
 * The cells below and to the right are not decided yet and are left out,
 * as AV1's encoder leaves them out. Stops once past `limit`.
 */
static inline int cand_sample(const VfDecide* D, int md, int v0x, int v0y, int v1x, int v1y,
                              int x, int y, int c) {
    if (md == MODE_FWD) return qsample(D->r0, x, y, v0x, v0y, c);
    if (md == MODE_BWD) return qsample(D->r1, x, y, v1x, v1y, c);
    return (qsample(D->r0, x, y, v0x, v0y, c) + qsample(D->r1, x, y, v1x, v1y, c) + 1) >> 1;
}

static int cell_sample(const VfDecide* D, int b, int x, int y, int c) {
    int md = D->mode ? D->mode[b] : MODE_FWD;
    return cand_sample(D, md, D->l0->vx[b], D->l0->vy[b], D->l1 ? D->l1->vx[b] : 0, D->l1 ? D->l1->vy[b] : 0,
                       x, y, c);
}

static int cell_same(const VfDecide* D, int b, int md, int v0x, int v0y, int v1x, int v1y) {
    int mb = D->mode ? D->mode[b] : MODE_FWD;
    if (mb != md) return 0;
    if (md != MODE_BWD && (D->l0->vx[b] != v0x || D->l0->vy[b] != v0y)) return 0;
    if (md != MODE_FWD && (D->l1->vx[b] != v1x || D->l1->vy[b] != v1y)) return 0;
    return 1;
}

static int unit_sad(const VfDecide* D, int fx, int fy, int x0, int y0, int bw, int bh,
                    int md, int v0x, int v0y, int v1x, int v1y, int limit) {
    const Grid* G = D->G;
    int g = G->g, L = g / 2 > 0 ? g / 2 : 1, acc = 0;
    const uint8_t* mask = obmc_mask(L);
    int pa[ROW_MAX], pb[ROW_MAX];
    for (int j = 0; j < bh; j++) {
        int y = y0 + j, cy = fy + j / g, jj = j % g;
        const unsigned char* a = D->cur->pixels + ((size_t)y * D->cur->width + x0) * 3;
        /* the candidate's own prediction of the row, as cand_sample() makes it */
        if (md != MODE_BWD) qrow(D->r0, x0, y, v0x, v0y, bw, pa);
        if (md != MODE_FWD) qrow(D->r1, x0, y, v1x, v1y, bw, pb);
        for (int i = 0; i < bw; i++, a += 3) {
            int x = x0 + i, cx = fx + i / g, ii = i % g;
            /* The neighbours this pixel blends with: above if it is in the
             * unit's top cells, left if in its left cells. */
            int up = -1, lf = -1;
            if (j < g && jj < L && fy > 0 && mask[jj] < 64) {
                int b = (fy - 1) * G->nfx + cx;
                if (!cell_same(D, b, md, v0x, v0y, v1x, v1y)) up = b;
            }
            if (i < g && ii < L && fx > 0 && mask[ii] < 64) {
                int b = cy * G->nfx + fx - 1;
                if (!cell_same(D, b, md, v0x, v0y, v1x, v1y)) lf = b;
            }
            for (int c = 0; c < 3; c++) {
                int k = 3 * i + c;
                int p = md == MODE_FWD ? pa[k] : md == MODE_BWD ? pb[k] : (pa[k] + pb[k] + 1) >> 1;
                if (up >= 0) p = (mask[jj] * p + (64 - mask[jj]) * cell_sample(D, up, x, y, c) + 32) >> 6;
                if (lf >= 0) p = (mask[ii] * p + (64 - mask[ii]) * cell_sample(D, lf, x, y, c) + 32) >> 6;
                int d = a[c] - p;
                acc += d < 0 ? -d : d;
            }
        }
        if (acc >= limit) return acc;
    }
    return acc;
}

/* The best candidate for one unit, written into its cells; returns its
 * cost. `o0`, `o1` are the unit's searched vectors. */
static int vf_unit(VfDecide* D, int fx, int fy, int w, int o0x, int o0y, int o1x, int o1y, int alt0x, int alt0y,
                   int alt1x, int alt1y) {
    const Grid* G = D->G;
    int x0 = fx * G->g, y0 = fy * G->g;
    int bw = G->w - x0 < w * G->g ? G->w - x0 : w * G->g;
    int bh = G->h - y0 < w * G->g ? G->h - y0 : w * G->g;
    int c = fy * G->nfx + fx;
    int p0x, p0y, p1x = 0, p1y = 0;
    vf_pred(G, D->l0->M, D->l0->dx, D->l0->dy, fx, fy, w, &p0x, &p0y);
    int m0x, m0y;
    unit_model(G, D->l0->M, fx, fy, w, &m0x, &m0y);
    int l0x = fx > 0 ? D->l0->vx[c - 1] : m0x, l0y = fx > 0 ? D->l0->vy[c - 1] : m0y;
    int t0x = fy > 0 ? D->l0->vx[c - G->nfx] : m0x, t0y = fy > 0 ? D->l0->vy[c - G->nfx] : m0y;
    int lim = NVDRV_MV_MAX;
    if (!D->r1) {
        int cand[11][2] = { { p0x, p0y }, { o0x, o0y }, { alt0x, alt0y }, { m0x, m0y }, { l0x, l0y }, { t0x, t0y },
                            { p0x - 1, p0y }, { p0x + 1, p0y }, { p0x, p0y - 1 }, { p0x, p0y + 1 }, { p0x, p0y } };
        int nc = 10;
        if (D->l0->tok && D->l0->tok[c]) { cand[nc][0] = D->l0->tx[c]; cand[nc][1] = D->l0->ty[c]; nc++; }
        int best = INT_MAX, bx = p0x, by = p0y;
        for (int k = 0; k < nc; k++) {
            int vx = cand[k][0], vy = cand[k][1], dup = 0;
            for (int j = 0; j < k; j++) dup |= cand[j][0] == vx && cand[j][1] == vy;
            if (dup || vx < -lim || vx > lim || vy < -lim || vy > lim) continue;
            int rate = D->lambda * vf_bits(D->l0, c, vx, vy, p0x, p0y);
            if (rate >= best) continue;
            int cost = unit_sad(D, fx, fy, x0, y0, bw, bh, MODE_FWD, vx, vy, 0, 0, best - rate) + rate;
            if (cost < best) { best = cost; bx = vx; by = vy; }
        }
        vf_set(D->l0, fx, fy, w, bx, by);
        return best;
    }
    vf_pred(G, D->l1->M, D->l1->dx, D->l1->dy, fx, fy, w, &p1x, &p1y);
    /* mode, then list 0's vector, then list 1's */
    int cand[13][5] = {
        { MODE_BI,  o0x, o0y, o1x, o1y },
        { MODE_BI,  p0x, p0y, p1x, p1y },
        { MODE_BI,  o0x, o0y, p1x, p1y },
        { MODE_BI,  p0x, p0y, o1x, o1y },
        { MODE_BI,  alt0x, alt0y, alt1x, alt1y },
        { MODE_FWD, o0x, o0y, p1x, p1y },
        { MODE_FWD, p0x, p0y, p1x, p1y },
        { MODE_FWD, alt0x, alt0y, p1x, p1y },
        { MODE_BWD, p0x, p0y, o1x, o1y },
        { MODE_BWD, p0x, p0y, alt1x, alt1y },
    };
    int nc = 10;
    /* The temporal predictions: both together, and each alone. */
    int tk0 = D->l0->tok && D->l0->tok[c], tk1 = D->l1->tok && D->l1->tok[c];
    int tp0x = tk0 ? D->l0->tx[c] : p0x, tp0y = tk0 ? D->l0->ty[c] : p0y;
    int tp1x = tk1 ? D->l1->tx[c] : p1x, tp1y = tk1 ? D->l1->ty[c] : p1y;
    if (tk0 || tk1) {
        int add[3][5] = { { MODE_BI, tp0x, tp0y, tp1x, tp1y }, { MODE_FWD, tp0x, tp0y, p1x, p1y },
                          { MODE_BWD, p0x, p0y, tp1x, tp1y } };
        for (int a = 0; a < 3; a++) for (int i = 0; i < 5; i++) cand[nc + a][i] = add[a][i];
        nc += 3;
    }
    /* A direct unit costs its flag; any other one the flag unset more. */
    int dok = vf_direct_ok(D->l0, D->l1, c);
    int on8 = dok ? direct_bits8(D, 1) : 0, off8 = dok ? direct_bits8(D, 0) : 0;
    int best = INT_MAX, bi = 1;
    for (int k = 0; k < nc; k++) {
        int md = cand[k][0];
        if (cand[k][1] < -lim || cand[k][1] > lim || cand[k][2] < -lim || cand[k][2] > lim ||
            cand[k][3] < -lim || cand[k][3] > lim || cand[k][4] < -lim || cand[k][4] > lim) continue;
        int rate;
        if (dok && md == MODE_BI && cand[k][1] == tp0x && cand[k][2] == tp0y && cand[k][3] == tp1x &&
            cand[k][4] == tp1y) rate = (D->lambda * on8 + 4) >> 3;
        else {
            int bits = 1 + 4 * ((fx > 0 && D->mode[c - 1] != md) + (fy > 0 && D->mode[c - G->nfx] != md));
            if (md != MODE_BWD) bits += vf_bits(D->l0, c, cand[k][1], cand[k][2], p0x, p0y);
            if (md != MODE_FWD) bits += vf_bits(D->l1, c, cand[k][3], cand[k][4], p1x, p1y);
            rate = D->lambda * bits + ((D->lambda * off8 + 4) >> 3);
        }
        if (rate >= best) continue;
        int cost = rate + unit_sad(D, fx, fy, x0, y0, bw, bh, md, cand[k][1], cand[k][2],
                                   cand[k][3], cand[k][4], best - rate);
        if (cost < best) { best = cost; bi = k; }
    }
    int md = cand[bi][0];
    vf_fill8(G, D->mode, fx, fy, w, md);
    vf_set(D->l0, fx, fy, w, md == MODE_BWD ? p0x : cand[bi][1], md == MODE_BWD ? p0y : cand[bi][2]);
    vf_set(D->l1, fx, fy, w, md == MODE_FWD ? p1x : cand[bi][3], md == MODE_FWD ? p1y : cand[bi][4]);
    return best;
}

/* Counts block (bx, by)'s units, as decided, into direct_bits8()'s odds. */
static void vf_count_direct(VfDecide* D, int bx, int by, int split) {
    if (!D->l1) return;
    int u[4][3], nu = vf_units(D->G, bx, by, split, u);
    for (int k = 0; k < nu; k++) {
        int c = u[k][1] * D->G->nfx + u[k][0];
        if (!vf_direct_ok(D->l0, D->l1, c)) continue;
        D->neligible++;
        D->ndirect += D->mode[c] == MODE_BI && vf_is_direct(D->l0, D->l1, c);
    }
}

/* `s0x`.. are the searches at block size (coarse grid), `h0x`.. at half
 * size (fine grid). Fills the lists' vectors, the modes and `split`. */
static void vf_decide(VfDecide* D, const int16_t* s0x, const int16_t* s0y, const int16_t* s1x, const int16_t* s1y,
                      const int16_t* h0x, const int16_t* h0y, const int16_t* h1x, const int16_t* h1y,
                      uint8_t* split, int split_bits) {
    const Grid* G = D->G;
    int nf = G->nfx;
    int16_t save[4][8];
    uint8_t save_m[4];
    for (int by = 0; by < G->nby; by++)
        for (int bx = 0; bx < G->nbx; bx++) {
            int b = by * G->nbx + bx;
            int o1x = s1x ? s1x[b] : 0, o1y = s1y ? s1y[b] : 0;
            int whole = vf_unit(D, 2 * bx, 2 * by, 2, s0x[b], s0y[b], o1x, o1y, s0x[b], s0y[b], o1x, o1y) + D->lambda;
            split[b] = 0;
            if (!vf_can_split(G, bx, by)) { vf_count_direct(D, bx, by, 0); continue; }
            /* Keep the whole choice to put back if splitting loses. */
            int u[4][3], nu = vf_units(G, bx, by, 1, u);
            for (int k = 0; k < nu; k++) {
                int c = u[k][1] * nf + u[k][0];
                save[k][0] = D->l0->vx[c]; save[k][1] = D->l0->vy[c];
                save[k][2] = D->l1 ? D->l1->vx[c] : 0; save[k][3] = D->l1 ? D->l1->vy[c] : 0;
                save[k][4] = D->l0->dx[c]; save[k][5] = D->l0->dy[c];
                save[k][6] = D->l1 ? D->l1->dx[c] : 0; save[k][7] = D->l1 ? D->l1->dy[c] : 0;
                save_m[k] = D->mode ? D->mode[c] : 0;
            }
            int parts = D->lambda * (1 + split_bits);
            for (int k = 0; k < nu && parts < whole; k++) {
                int c = u[k][1] * nf + u[k][0];
                parts += vf_unit(D, u[k][0], u[k][1], 1, h0x[c], h0y[c], h1x ? h1x[c] : 0, h1y ? h1y[c] : 0,
                                 s0x[b], s0y[b], o1x, o1y);
            }
            if (parts < whole) { split[b] = 1; vf_count_direct(D, bx, by, 1); continue; }
            for (int k = 0; k < nu; k++) {
                int c = u[k][1] * nf + u[k][0];
                D->l0->vx[c] = save[k][0]; D->l0->vy[c] = save[k][1];
                D->l0->dx[c] = save[k][4]; D->l0->dy[c] = save[k][5];
                if (D->l1) {
                    D->l1->vx[c] = save[k][2]; D->l1->vy[c] = save[k][3];
                    D->l1->dx[c] = save[k][6]; D->l1->dy[c] = save[k][7];
                }
                if (D->mode) D->mode[c] = save_m[k];
            }
            vf_count_direct(D, bx, by, 0);
        }
}

/*
 * Choosing vectors knowing the blend. vf_decide scores each unit's
 * vectors on its own block, as if blocks did not overlap; the decoder
 * then blends every cell's edges with its neighbours' motion, so the
 * vector that was best alone is not the one that is best blended. This
 * pass revisits the units in coding order with every other vector fixed
 * and scores a unit's candidates on what the decoder will show: the
 * overlapped prediction over the unit and the half cell around it that
 * its motion reaches into, plus lambda times the vector's bits. The
 * candidates are the unit's vector, its four neighbours at a quarter
 * pixel (walked while they keep winning), its prediction and the vectors
 * of the cells either side; in a B frame each list the unit's mode uses,
 * one after the other. Splits and modes stay as vf_decide chose them.
 */
#define OBMC_REFINE_STEPS 4

/* In eighths of a bit. A direct unit's vectors are its temporal
 * predictions, for its one flag; leaving them costs a list's vector, the
 * mode, the other list's vector and the flag unset instead of set. */
static int refine_bits8(const VfDecide* D, const VfList* L, int c, int vx, int vy, int px, int py, int direct) {
    if (!direct) return 8 * vf_bits(L, c, vx, vy, px, py);
    if (vx == L->tx[c] && vy == L->ty[c]) return direct_bits8(D, 1);
    return 8 * (vf_bits(L, c, vx, vy, px, py) + 3) + direct_bits8(D, 0);
}

static void obmc_refine_list(VfDecide* D, const Motion* M, VfList* L, int fx, int fy, int w, int direct) {
    const Grid* G = D->G;
    int c = fy * G->nfx + fx, lim = NVDRV_MV_MAX, h = G->g / 2 > 0 ? G->g / 2 : 1;
    int x0 = fx * G->g - h, y0 = fy * G->g - h;
    int x1 = (fx + w) * G->g + h, y1 = (fy + w) * G->g + h;
    x0 = x0 < 0 ? 0 : x0; y0 = y0 < 0 ? 0 : y0;
    x1 = x1 > G->w ? G->w : x1; y1 = y1 > G->h ? G->h : y1;
    int px, py;
    vf_pred(G, L->M, L->dx, L->dy, fx, fy, w, &px, &py);
    int bx = L->vx[c], by = L->vy[c];
    int best = obmc_sad(G, M, D->cur, x0, y0, x1, y1, INT_MAX) +
               ((D->lambda * refine_bits8(D, L, c, bx, by, px, py, direct) + 4) >> 3);
    int cand[8][2], nc = 0;
    cand[nc][0] = px; cand[nc][1] = py; nc++;
    if (L->tok && L->tok[c]) { cand[nc][0] = L->tx[c]; cand[nc][1] = L->ty[c]; nc++; }
    if (fx > 0) { cand[nc][0] = L->vx[c - 1]; cand[nc][1] = L->vy[c - 1]; nc++; }
    if (fy > 0) { cand[nc][0] = L->vx[c - G->nfx]; cand[nc][1] = L->vy[c - G->nfx]; nc++; }
    if (fx + w < G->nfx) { cand[nc][0] = L->vx[c + w]; cand[nc][1] = L->vy[c + w]; nc++; }
    if (fy + w < G->nfy) { cand[nc][0] = L->vx[c + w * G->nfx]; cand[nc][1] = L->vy[c + w * G->nfx]; nc++; }
    for (int step = 0; step <= OBMC_REFINE_STEPS; step++) {
        int ox = bx, oy = by, moved = 0;
        if (step > 0) {
            nc = 0;
            cand[nc][0] = ox - 1; cand[nc][1] = oy; nc++;
            cand[nc][0] = ox + 1; cand[nc][1] = oy; nc++;
            cand[nc][0] = ox; cand[nc][1] = oy - 1; nc++;
            cand[nc][0] = ox; cand[nc][1] = oy + 1; nc++;
        }
        for (int k = 0; k < nc; k++) {
            int vx = cand[k][0], vy = cand[k][1];
            if ((vx == bx && vy == by) || vx < -lim || vx > lim || vy < -lim || vy > lim) continue;
            int rate = (D->lambda * refine_bits8(D, L, c, vx, vy, px, py, direct) + 4) >> 3;
            if (rate >= best) continue;
            vf_set(L, fx, fy, w, vx, vy);
            int cost = obmc_sad(G, M, D->cur, x0, y0, x1, y1, best - rate) + rate;
            if (cost < best) { best = cost; bx = vx; by = vy; moved = 1; }
        }
        vf_set(L, fx, fy, w, bx, by);
        if (step > 0 && !moved) break;
    }
}

static void obmc_refine(VfDecide* D, const Motion* M, const uint8_t* split) {
    const Grid* G = D->G;
    for (int by = 0; by < G->nby; by++)
        for (int bx = 0; bx < G->nbx; bx++) {
            int u[4][3], nu = vf_units(G, bx, by, split[by * G->nbx + bx], u);
            for (int k = 0; k < nu; k++) {
                int fx = u[k][0], fy = u[k][1], w = u[k][2];
                int c = fy * G->nfx + fx, md = D->mode ? D->mode[c] : MODE_FWD;
                int direct = md == MODE_BI && vf_direct_ok(D->l0, D->l1, c) && vf_is_direct(D->l0, D->l1, c);
                if (md != MODE_BWD) obmc_refine_list(D, M, D->l0, fx, fy, w, direct);
                if (md != MODE_FWD) obmc_refine_list(D, M, D->l1, fx, fy, w,
                                                     direct && vf_is_direct(D->l0, D->l1, c));
            }
        }
}

/* ------------------------------------------------------------ encoder */

/*
 * FRAME ORDER
 * -----------
 * Frames arrive in display order and are written in coding order. Every
 * frame carries its display number, and nothing names a reference: a P
 * frame predicts from the decoded frame nearest before it in display
 * order, a B frame from the nearest before and the nearest after. The
 * encoder codes each group of pictures so that this rule picks the frames
 * it means: the anchor at the group's end first (from the anchor before
 * it), then the frame halfway between the two anchors, then recursively
 * the frame halfway through each half. Decoders keep the decoded frames
 * from the one last shown onward, and show a frame as soon as every frame
 * before it has been shown.
 */
typedef struct {
    int       display;
    int       kind;
    int       partial;
    NvdrImage img;
    /* Its motion, for the frames after it (see TEMPORAL PREDICTION): per
     * cell of its field's grid, a vector and how many frames away the
     * reference it points at is, back positive, ahead negative, 0 where it
     * has none. NULL for a frame without a field. */
    int16_t  *fvx, *fvy;
    int8_t   *fd;
    int       fnfx, fnfy;
    /* Its subpixel planes, built the first time a frame predicts from it
     * and kept while it is a reference: a group's B frames all predict
     * from the same few, and building them was a tenth of the encoding. */
    Subpel    sp;
    int       sp_ok;
} Slot;

static void slot_free(Slot* s) {
    nvdr_image_free(&s->img);
    free(s->fvx); free(s->fvy); free(s->fd);
    s->fvx = s->fvy = NULL; s->fd = NULL;
    if (s->sp_ok) subpel_free(&s->sp);
    s->sp_ok = 0;
}

/* The slot's planes, as a shallow copy the caller must not free. */
static int slot_subpel(Slot* s, Subpel* out) {
    if (!s->sp_ok) {
        if (subpel_build_seq(&s->sp, &s->img) != 0) return -1;
        s->sp_ok = 1;
    }
    *out = s->sp;
    return 0;
}

/*
 * TEMPORAL PREDICTION
 * -------------------
 * Most of a B frame's bytes were its motion field: in a pan with one
 * object, 320 of 410. Its vectors were predicted from the motion model and
 * their neighbours, and the one in six that strayed from that paid for
 * itself in full. But a frame decoded already has moved the same things:
 * the frame after a B frame (or, for a P frame and where that has none,
 * the frame before) carries a field of its own, and a vector divided by
 * the frames it spans is a velocity. Scaled by the frames between this
 * frame and each of its references, the velocity of the cell in the same
 * place predicts this frame's vectors there, as H.264's temporal direct
 * mode and AV1's projected motion do.
 *
 * Coded: a vector that is not its spatial prediction gets one more flag,
 * "it is the temporal one", where that differs from the spatial one; then
 * it costs nothing more. The encoder offers the temporal vectors as
 * candidates, and both sides store every frame's field as it was coded:
 * per cell its list 0 vector, or list 1's where the cell used only that.
 *
 * Measured, BD-rate on PSNR-Y over 25 frames with blocks of 16: -3.6 and
 * -3.1% on the two pans, -1.7% on the photo pan, -5.0% with the camera
 * still and noise, -8.1% on the clip with three objects. Projecting each
 * source cell along its own motion to where its content is in this frame
 * (AV1's way) instead of taking the cell in the same place gave 0.4 to
 * 0.9 points more on the objects and 0.1 to 0.5 less on the pans: the
 * same on the whole, for more code.
 */
static int slot_store_field(Slot* s, const Grid* G, const uint8_t* mode,
                            const int16_t* v0x, const int16_t* v0y, int d0,
                            const int16_t* v1x, const int16_t* v1y, int d1) {
    size_t nf = (size_t)G->nfx * G->nfy;
    s->fvx = (int16_t*)malloc(nf * sizeof(int16_t));
    s->fvy = (int16_t*)malloc(nf * sizeof(int16_t));
    s->fd = (int8_t*)malloc(nf);
    if (!s->fvx || !s->fvy || !s->fd) { free(s->fvx); free(s->fvy); free(s->fd); s->fvx = s->fvy = NULL; s->fd = NULL; return -1; }
    s->fnfx = G->nfx; s->fnfy = G->nfy;
    for (size_t c = 0; c < nf; c++) {
        int b = mode && mode[c] == MODE_BWD;
        s->fvx[c] = b ? v1x[c] : v0x[c];
        s->fvy[c] = b ? v1y[c] : v0y[c];
        s->fd[c] = (int8_t)(b ? d1 : d0);
    }
    return 0;
}

/* v * num / den, rounded half away from zero. */
static int scale_round(int v, int num, int den) {
    long a = (long)v * num, b = den;
    int neg = (a < 0) != (b < 0);
    if (a < 0) a = -a;
    if (b < 0) b = -b;
    long r = (2 * a + b) / (2 * b);
    return (int)(neg ? -r : r);
}

/* The frame whose field predicts this one's. */
static const Slot* temporal_source(const Slot* dpb, int before, int after) {
    if (after >= 0 && dpb[after].fd) return &dpb[after];
    if (before >= 0 && dpb[before].fd) return &dpb[before];
    return NULL;
}

/* Per cell, the vector toward a reference `dist` frames back (negative:
 * ahead) that `src`'s motion predicts. Returns 0, with nothing set, when
 * there is no such motion on this grid. */
static int temporal_pred(const Grid* G, const Slot* src, int dist, int16_t* tx, int16_t* ty, uint8_t* tok) {
    if (!src || !src->fd || src->fnfx != G->nfx || src->fnfy != G->nfy || !dist) return 0;
    size_t nf = (size_t)G->nfx * G->nfy;
    for (size_t c = 0; c < nf; c++) {
        int d = src->fd[c];
        tok[c] = d != 0;
        if (!d) { tx[c] = ty[c] = 0; continue; }
        tx[c] = (int16_t)clampi(scale_round(src->fvx[c], dist, d), -NVDRV_MV_MAX, NVDRV_MV_MAX);
        ty[c] = (int16_t)clampi(scale_round(src->fvy[c], dist, d), -NVDRV_MV_MAX, NVDRV_MV_MAX);
    }
    return 1;
}

#define QCAP (NVDRV_MAX_B + 2 + NVDRV_MAX_LOOKAHEAD)

struct NvdrvEncoder {
    FILE*       f;
    NvdrvConfig cfg;
    int         width, height;
    uint32_t    count;       /* frames received */
    uint32_t    coded;       /* frames written */
    int         quiet;       /* the frame being coded is not written (STRETCHES) */
    int         chroma420;   /* the last intra frame halved its colour */
    /* What the decoder holds: the encoder predicts from these and never
     * from the source, because they are all the decoder will have;
     * predicting from the source is how a codec drifts. */
    Slot        dpb[NVDRV_MAX_DPB];
    int         ndpb;
    /* Source frames after the last anchor, displays anchor + 1 on: the
     * next group, and the frames an intra frame looks ahead to. With them
     * the global motion from each source frame to the one before it,
     * summed from the last anchor: cum[i] for display anchor + i. */
    NvdrImage   pend[QCAP];
    int         npend;
    int         cumx[QCAP + 1], cumy[QCAP + 1];
    float       intra_scale; /* the next intra frame's step, as a fraction of frame.q */
    int8_t*     tile_q;      /* the next intra frame's tile offsets */
    int         use_tile_q;
    NvdrImage   last_src;
    int         anchor;      /* display number of the last anchor, -1 before any */
    int         last_display;   /* of the frame last written, see COMPACT FRAMES */
    HdrState    hs[HDR_CLASSES];
    /* The latest intra frames, and the group each class's header and
     * models were left in (GROUPS OF PICTURES). */
    Gops        gops;
    int         hs_gop[HDR_CLASSES], ctx_gop[4];
    NvdrImage   pred, error;
    NvdrImage   tf;          /* the anchor, filtered */
    /* The models the frames leave, carried from one to the next in coding
     * order (see code_frame()): the encoder's, and the decoder's as
     * reconstruct() rebuilds them. */
    NvdrContext *ctx[4], *dctx[4];
    NvdrContext *tctx[2], *tdctx[2];   /* scratch, when two ways are compared (code_frame()) */
    NvdrContext *ictx, *idctx;         /* an intra frame's, from the priors each time */
    int         priors;                /* format 22; 21 when training (NVDRV_DUMP) */
    /* Searched vectors at block size (s) and half size (h), the chosen
     * field (v), the models' vectors (m) and modes on the half-size grid,
     * and which blocks split. */
    int16_t     *s0x, *s0y, *s1x, *s1y, *h0x, *h0y, *h1x, *h1y;
    int16_t     *v0x, *v0y, *v1x, *v1y, *m0x, *m0y, *m1x, *m1y;
    uint8_t*    mode;
    uint8_t*    split;
    int16_t     *t0x, *t0y, *t1x, *t1y;   /* the temporal predictions, per cell */
    uint8_t     *t0ok, *t1ok;
    NvdrvReportFn report;
    void*       user;
};

static int alloc_image(NvdrImage* img, int w, int h) {
    img->width = w; img->height = h;
    img->pixels = (unsigned char*)calloc((size_t)w * h * 3, 1);
    return img->pixels ? 0 : -1;
}

/* Which models a frame carries on (see code_frame()): -1 for an intra
 * frame, which starts fresh; 0 for a P frame; for a B frame 1 to 3 by the
 * gap between its references, which is its level in the group. */
static int frame_class(int kind, int before, int after) {
    if (kind == NVDRV_INTRA) return -1;
    if (kind == NVDRV_PRED || kind == NVDRV_PRED2) return 0;
    int gap = after - before;
    return gap >= 8 ? 1 : gap >= 4 ? 2 : 3;
}

/* Decode a frame's container at full quality, which is what later frames
 * predict from, starting from the models `ctx` holds and leaving it with
 * the frame's (NULL: fresh models). */
static int reconstruct(const uint8_t* blob, size_t len, const NvdrImage* base, NvdrImage* out,
                       NvdrContext* ctx) {
    NvdrImage img;
    NvdrHeader hdr;
    if (nvdr_decode_mem_base(blob, len, base, &img, &hdr, NULL, ctx) != 0) return -1;
    /* A frame's container has to be the size of the sequence it sits in,
     * or it is not a frame of this sequence. */
    if (hdr.width != out->width || hdr.height != out->height) {
        nvdr_image_free(&img);
        return -1;
    }
    memcpy(out->pixels, img.pixels, (size_t)out->width * out->height * 3);
    nvdr_image_free(&img);
    return 0;
}

/* The references the rule above picks, among `n` decoded frames. */
static void find_refs(const Slot* dpb, int n, int display, int* before, int* after) {
    *before = *after = -1;
    for (int i = 0; i < n; i++) {
        if (dpb[i].display < display && (*before < 0 || dpb[i].display > dpb[*before].display))
            *before = i;
        if (dpb[i].display > display && (*after < 0 || dpb[i].display < dpb[*after].display))
            *after = i;
    }
}

/*
 * MORE REFERENCES
 * ---------------
 * A P frame predicted from one anchor sees only what that anchor shows.
 * A PRED2 frame has two: the anchor before it, as a P frame, and the
 * anchor before that, and per unit takes either or the mean of both, the
 * way a B frame takes the frames on either side of it (multihypothesis
 * prediction: Flierl, Wiegand and Girod, "Rate-constrained multihypothesis
 * prediction for motion-compensated video compression", IEEE Trans.
 * CSVT, 2002; H.264 and AV1 keep several references for the same end).
 * The mean of two predictions of the same content has about half the
 * noise of either, and the older anchor still shows what the newer one
 * had covered.
 *
 * Both sides hold, besides the frames still to be shown, the two latest
 * anchors (intra and P frames), so the older one is there when the next
 * anchor is coded. A PRED2 frame's second reference is the latest frame
 * held before its first, and it is never across an intra frame, so a
 * stream can still be joined at any intra frame.
 */

/* The frame held just before dpb[before], -1 when there is none. */
static int find_older(const Slot* dpb, int n, int before) {
    int k = -1;
    for (int i = 0; i < n; i++)
        if (dpb[i].display < dpb[before].display && (k < 0 || dpb[i].display > dpb[k].display)) k = i;
    return k;
}

/* Whether dpb[i] is still held once everything before display `from` has
 * been shown: anything from there on, and the two latest anchors. */
static int still_held(const Slot* dpb, int n, int i, int from) {
    if (dpb[i].display >= from) return 1;
    if (dpb[i].kind == NVDRV_BI) return 0;
    int later = 0;
    for (int j = 0; j < n; j++)
        if (dpb[j].kind != NVDRV_BI && dpb[j].display > dpb[i].display) later++;
    return later < 2;
}

/*
 * STRETCHES
 * ---------
 * A sequence can be coded in stretches, side by side, each from one of
 * the intra frames the GOP places to the next, and the files joined
 * (tools/nvdrv_encode.c does). The joined file is the one a single
 * encoder writes, to the byte, because a stretch is coded from what the
 * single encoder would hold at the same point:
 *
 *   - a stretch that ends at intra frame `to` codes it and the B frames
 *     shown before it (which predict from it), reading the source frames
 *     after it that its look-ahead and temporal filter read;
 *   - the next stretch starts from the anchor before that intra frame,
 *     as a source frame only, codes the intra frame again without writing
 *     it, so the frames after it predict from the same picture, and skips
 *     the B frames before it.
 *
 * Nothing after an intra frame depends on a frame shown before it: the
 * models and headers start over in its group (GROUPS OF PICTURES), and a
 * P frame never predicts across it (MORE REFERENCES). What the joiner has
 * to mend is the first display number a stretch writes, which is a change
 * from the frame written before it, and the frame count.
 */

/* The settings as the encoder uses them, for a sequence of this size. */
static void normalize_config(NvdrvConfig* c, int width, int height) {
    if (c->block < 0) c->block = (long)width * height >= 200000 ? 32 : 8;
    if (c->block > 128) c->block = 0;
    if (c->mv_lambda < 0) c->mv_lambda = c->block >= 32 ? 24 : 16;
    if (c->bframes < 0) c->bframes = 0;
    if (c->bframes > NVDRV_MAX_B) c->bframes = NVDRV_MAX_B;
    if (c->lookahead < 0) c->lookahead = 0;
    if (c->lookahead > NVDRV_MAX_LOOKAHEAD) c->lookahead = NVDRV_MAX_LOOKAHEAD;
    if (c->tf_radius < 0 || c->tf_strength <= 0) c->tf_radius = 0;
    if (c->tf_radius > NVDRV_MAX_TF) c->tf_radius = NVDRV_MAX_TF;
    /* B frames need per-block vectors; a GOP shorter than a group bounds
     * the group anyway. */
    if (c->block == 0) c->bframes = 0;
}

/* A stretch starts and ends on intra frames the GOP places. */
static int stretch_valid(const NvdrvConfig* c) {
    if (c->from < 0 || c->to < 0) return 0;
    if (!c->from && !c->to) return 1;
    return c->gop > 0 && c->from % c->gop == 0 && c->to % c->gop == 0 && (!c->to || c->to > c->from);
}

/* The anchor just before the intra frame the GOP places at `display`:
 * groups run from each such intra frame in steps of bframes + 1, the last
 * cut short by the next one (group_end()). */
static int anchor_before(const NvdrvConfig* c, int display) {
    int p = display - c->gop, step = c->bframes + 1;
    return p + (display - 1 - p) / step * step;
}

int nvdrv_encode_open(NvdrvEncoder** out, const char* path,
                      int width, int height, const NvdrvConfig* cfg) {
    *out = NULL;
    NvdrvEncoder* e = (NvdrvEncoder*)calloc(1, sizeof(*e));
    if (!e) return -1;
    e->cfg = cfg ? *cfg : nvdrv_default_config();
    e->width = width; e->height = height;
    e->anchor = -1;
    for (int i = 0; i < HDR_CLASSES; i++) e->hs_gop[i] = -1;
    for (int i = 0; i < 4; i++) e->ctx_gop[i] = -1;
    e->intra_scale = 1.0f;
    normalize_config(&e->cfg, width, height);
    if (!stretch_valid(&e->cfg)) { free(e); return -1; }
    if (e->cfg.from > 0) e->count = (uint32_t)anchor_before(&e->cfg, e->cfg.from);
    if (alloc_image(&e->pred, width, height) != 0 ||
        alloc_image(&e->error, width, height) != 0 ||
        alloc_image(&e->last_src, width, height) != 0 ||
        !(e->ctx[0] = nvdr_context_new()) || !(e->ctx[1] = nvdr_context_new()) ||
        !(e->ctx[2] = nvdr_context_new()) || !(e->ctx[3] = nvdr_context_new()) ||
        !(e->dctx[0] = nvdr_context_new()) || !(e->dctx[1] = nvdr_context_new()) ||
        !(e->dctx[2] = nvdr_context_new()) || !(e->dctx[3] = nvdr_context_new()) ||
        !(e->tctx[0] = nvdr_context_new()) || !(e->tctx[1] = nvdr_context_new()) ||
        !(e->tdctx[0] = nvdr_context_new()) || !(e->tdctx[1] = nvdr_context_new()) ||
        !(e->ictx = nvdr_context_new()) || !(e->idctx = nvdr_context_new()) ||
        nvdr_context_prior_count() != NVDRV_CLASS_PRIOR_COUNT) {
        nvdrv_encode_close(e); return -1;
    }
    if (e->cfg.block > 0) {
        /* Blocks split into halves, so a block is at least 8 and even. */
        if (e->cfg.block < 8) e->cfg.block = 8;
        e->cfg.block &= ~1;
        Grid G;
        grid_init(&G, width, height, e->cfg.block);
        size_t nf = (size_t)G.nfx * G.nfy;
        int16_t** v[20] = { &e->s0x, &e->s0y, &e->s1x, &e->s1y, &e->h0x, &e->h0y, &e->h1x, &e->h1y,
                            &e->v0x, &e->v0y, &e->v1x, &e->v1y, &e->m0x, &e->m0y, &e->m1x, &e->m1y,
                            &e->t0x, &e->t0y, &e->t1x, &e->t1y };
        for (int i = 0; i < 20; i++)
            if (!(*v[i] = (int16_t*)malloc(nf * sizeof(int16_t)))) { nvdrv_encode_close(e); return -1; }
        if (!(e->mode = (uint8_t*)calloc(nf, 1)) || !(e->split = (uint8_t*)calloc(nf, 1)) ||
            !(e->t0ok = (uint8_t*)calloc(nf, 1)) || !(e->t1ok = (uint8_t*)calloc(nf, 1))) {
            nvdrv_encode_close(e); return -1;
        }
    }

    e->f = fopen(path, "wb");
    if (!e->f) { nvdrv_encode_close(e); return -1; }
#ifndef NVDR_WASM
    e->priors = !getenv("NVDRV_DUMP");
#endif

    uint8_t h[NVDRV_HEADER_SIZE];
    memset(h, 0, sizeof(h));
    memcpy(h, NVDRV_MAGIC, 4);
    h[4] = (uint8_t)(e->priors ? NVDRV_VERSION : 21);
    put_u16v(h + 6, (uint16_t)width);
    put_u16v(h + 8, (uint16_t)height);
    /* Frame count is patched on close; a stream that never closes still
     * decodes, since frames are self-delimiting. */
    put_u32v(h + 10, 0);
    h[14] = (uint8_t)(e->cfg.fps > 0 && e->cfg.fps < 256 ? e->cfg.fps : 24);
    h[15] = (uint8_t)(e->cfg.gop > 255 ? 255 : e->cfg.gop);
    h[16] = (uint8_t)e->cfg.bframes;      /* informational */
    if (fwrite(h, 1, sizeof(h), e->f) != sizeof(h)) { nvdrv_encode_close(e); return -1; }

    *out = e;
    return 0;
}

void nvdrv_encode_set_report(NvdrvEncoder* e, NvdrvReportFn fn, void* user) {
    e->report = fn; e->user = user;
}

/* The frames ahead of an intra frame its group waits for (group_ready()). */
static int intra_ahead(const NvdrvConfig* c) {
    int ahead = c->tpl_strength > 0 ? c->lookahead : 0;
    return ahead < c->tf_radius ? c->tf_radius : ahead;
}

int nvdrv_stretch_span(const NvdrvConfig* cfg, int width, int height, int* first, int* last) {
    NvdrvConfig c = *cfg;
    normalize_config(&c, width, height);
    if (!stretch_valid(&c)) return -1;
    *first = c.from > 0 ? anchor_before(&c, c.from) : 0;
    *last = c.to > 0 ? c.to + intra_ahead(&c) : -1;
    return 0;
}

/*
 * One frame, in the compact form described under COMPACT FRAMES: dx, dy
 * is the global vector toward the frame before, dx1, dy1 (B frames) the
 * one toward the frame after, both in whole pixels. A sequence's field
 * starts with the affine model of each list whose flag is set (bit 0 the
 * list before, bit 1 the list after), 12 bytes each; a list without one
 * takes its global vector as a plain translation. Returns the bytes
 * written, 0 on failure.
 */
static size_t write_frame(NvdrvEncoder* e, int kind, int hc, int display, int block, int flags,
                          int dx, int dy, int dx1, int dy1,
                          const uint8_t* field, size_t field_len,
                          const uint8_t* payload, size_t len) {
    uint8_t h[64], fl[8];
    uint8_t* c = (uint8_t*)malloc(len + 16);
    if (!c || len < NVDR_HEADER_SIZE) { free(c); return 0; }
    size_t clen = compact_container(payload, len, c);
    if (!clen) { free(c); return 0; }
    int fn = block ? put_varint(fl, (uint32_t)field_len) : 0;
    size_t body = clen + (block ? (size_t)fn + field_len : 0);
    /* What differs from the last frame of this class (COMPACT FRAMES), in
     * this group (GROUPS OF PICTURES); an intra frame never leaves
     * anything out. */
    if (kind == NVDRV_INTRA) e->hs[0].known = 0;
    else {
        int g = gop_of(&e->gops, display);
        if (e->hs_gop[hc] != g) { e->hs[hc].known = 0; e->hs_gop[hc] = g; }
    }
    HdrState* st = &e->hs[hc];
    int ng = kind == NVDRV_BI || kind == NVDRV_PRED2 ? 4 : 2, g[4] = { dx, dy, dx1, dy1 };
    unsigned which = (st->known ^ HDR_ALL) & ~(block ? 0u : (unsigned)HDR_BLOCK);
    if (block && st->block != block) which |= HDR_BLOCK;
    for (int k = 0; k < ng; k++) if (st->g[k] != g[k]) which |= HDR_GLOBAL;
    if (st->flags != payload[5]) which |= HDR_FLAGS;
    if (st->max_block != payload[10] || st->min_block != payload[11]) which |= HDR_BLOCKS;
    if (st->ql != get_u16v(payload + 12)) which |= HDR_QL;
    if (st->qc != get_u16v(payload + 14)) which |= HDR_QC;
    if (st->band != payload[28] || st->grain != payload[29]) which |= HDR_BAND;
    size_t n = 0;
    h[n++] = (uint8_t)(kind | flags << 2 | (block ? 1 : 0) << 5 | (which ? 1 : 0) << 6);
    n += (size_t)put_varint(h + n, zigzag(display - e->last_display));
    if (which) h[n++] = (uint8_t)which;
    if (which & HDR_BLOCK) h[n++] = (uint8_t)block;
    if (which & HDR_GLOBAL) for (int k = 0; k < ng; k++) n += (size_t)put_varint(h + n, zigzag(g[k]));
    if (which & HDR_FLAGS) h[n++] = payload[5];
    if (which & HDR_BLOCKS) { h[n++] = payload[10]; h[n++] = payload[11]; }
    if (which & HDR_QL) n += (size_t)put_varint(h + n, get_u16v(payload + 12));
    if (which & HDR_QC) n += (size_t)put_varint(h + n, get_u16v(payload + 14));
    if (which & HDR_BAND) { h[n++] = payload[28]; h[n++] = payload[29]; }
    n += (size_t)put_varint(h + n, (uint32_t)body);
    st->known |= HDR_ALL & ~(block ? 0u : (unsigned)HDR_BLOCK);
    if (block) st->block = block;
    for (int k = 0; k < ng; k++) st->g[k] = g[k];
    st->flags = payload[5]; st->max_block = payload[10]; st->min_block = payload[11];
    st->ql = get_u16v(payload + 12); st->qc = get_u16v(payload + 14);
    st->band = payload[28]; st->grain = payload[29];
    e->last_display = display;
    int ok = fwrite(h, 1, n, e->f) == n &&
             (!block || (fwrite(fl, 1, (size_t)fn, e->f) == (size_t)fn &&
                         fwrite(field, 1, field_len, e->f) == field_len)) &&
             fwrite(c, 1, clen, e->f) == clen;
    free(c);
    return ok ? n + body : 0;
}

/* One list's searches: the global vector around `c`, then every block
 * around it and around zero at block size and at half size, refined to
 * quarter pixels; the model fitted to the block-size vectors, and its
 * vectors on the half-size grid. */
static int motion_list(NvdrvEncoder* e, const NvdrImage* cur, Slot* rs, int dist, int lambda,
                       int cx, int cy, int* gdx, int* gdy, int16_t* sx, int16_t* sy,
                       int16_t* hx, int16_t* hy, Model* model, int* affine,
                       int16_t* mx, int16_t* my, Subpel* sp) {
    const NvdrImage* ref = &rs->img;
    int block = e->cfg.block, lim = NVDRV_MV_MAX / 4 - 8;
    cx = clampi(cx, -lim, lim); cy = clampi(cy, -lim, lim);
    /* Next to its reference the whole search range, as a P frame always
     * searched; further away a smaller one around the summed motion. */
    find_shift_at(cur, ref, cx, cy, (cx || cy) ? 4 : e->cfg.search, gdx, gdy);
    *gdx = clampi(*gdx, -lim, lim); *gdy = clampi(*gdy, -lim, lim);
    block_search(cur, ref, block, dist, *gdx, *gdy, sx, sy);
    block_search(cur, ref, block / 2, dist, *gdx, *gdy, hx, hy);
    if (slot_subpel(rs, sp) != 0) return -1;
    block_refine(cur, sp, block, NVDRV_MV_MAX, sx, sy);
    block_refine(cur, sp, block / 2, NVDRV_MV_MAX, hx, hy);
    *affine = model_fit(sx, sy, cur->width, cur->height, block, *gdx * 4, *gdy * 4, model);
    /* The block-size field smoothed against its bits, as before blocks
     * could split: its vectors are every unit's first candidates. */
    if (lambda > 0) {
        size_t nb = (size_t)((cur->width + block - 1) / block) * ((cur->height + block - 1) / block);
        int16_t* tm = (int16_t*)malloc(nb * 2 * sizeof(int16_t));
        if (!tm) return -1;
        model_fill(model, cur->width, cur->height, block, tm, tm + nb);
        field_rd(cur, sp, block, NVDRV_MV_MAX, tm, tm + nb, lambda, sx, sy);
        free(tm);
        {
            int h = block / 2;
            size_t nh = (size_t)((cur->width + h - 1) / h) * ((cur->height + h - 1) / h);
            int16_t* th = (int16_t*)malloc(nh * 2 * sizeof(int16_t));
            if (!th) return -1;
            model_fill(model, cur->width, cur->height, h, th, th + nh);
            field_rd(cur, sp, h, NVDRV_MV_MAX, th, th + nh, lambda, hx, hy);
            free(th);
        }
    }
    (void)mx; (void)my;
    return 0;
}

/* The affine models ahead of the field's coded bytes (NULL for a list
 * whose model is its global vector). */
static uint8_t* with_models(const Model* m0, const Model* m1, uint8_t* coded, size_t* len) {
    if (!coded) return NULL;
    size_t head = MODEL_BYTES * ((m0 != NULL) + (m1 != NULL));
    uint8_t* out = (uint8_t*)malloc(head + *len);
    if (out) {
        uint8_t* p = out;
        if (m0) { model_put(m0, p); p += MODEL_BYTES; }
        if (m1) { model_put(m1, p); p += MODEL_BYTES; }
        memcpy(p, coded, *len);
        *len += head;
    }
    free(coded);
    return out;
}

/* Summed source motion from display d to display r, both within the
 * current group. */
static void group_motion(const NvdrvEncoder* e, int d, int r, int* x, int* y) {
    int i = d - e->anchor, j = r - e->anchor;
    *x = e->cumx[i] - e->cumx[j];
    *y = e->cumy[i] - e->cumy[j];
}

static int q_for(const NvdrvEncoder* e, int kind, int level) {
    int q = e->cfg.frame.q;
    if (kind == NVDRV_INTRA) {
        int qi = (int)(q * e->intra_scale + 0.5f);
        return qi < 1 ? 1 : qi;
    }
    /* P frames coarser than the intra frames unless told otherwise: by
     * 1.2 when every frame is a P frame (on the clean clip that was 0.1 dB
     * better at equal rate across q 16-40), by 1.6 between B frames, and
     * each level of B frames 1.65 times coarser than the one above
     * (b_q_step 0.65). Measured again with sequence format 22: against 1.4
     * and 1.5, 0.9 to 1.8% smaller on the four bench clips; 1.8 and 1.8
     * went too far on the clean one. Quality falls down a group of
     * pictures more than AV1's does, and that is right for NVDRV: its
     * prediction is weaker, so the intra frame and the anchors it is
     * built from are worth more (NOTEBOOK.md, "Is the intra frame the
     * gap?"). */
    int pq = e->cfg.pred_q > 0 ? e->cfg.pred_q
           : e->cfg.bframes > 0 ? (q * 8 + 2) / 5 : (q * 6 + 2) / 5;
    if (kind == NVDRV_PRED || kind == NVDRV_PRED2) return pq;
    return (int)(pq * (1.0f + e->cfg.b_q_step * (float)level) + 0.5f);
}

/* The prediction in e->pred with its blocks overlapped or not, whichever
 * is nearer the source in squared error; 1 when overlapped. Overlapped,
 * the field is the one obmc_refine chose knowing the blend; not, the
 * field vf_decide chose, which e->pred was built from. */
static int obmc_choose(NvdrvEncoder* e, VfDecide* D, const Motion* M, const NvdrImage* src) {
    const Grid* G = D->G;
    size_t npx = (size_t)e->width * e->height * 3, nf = (size_t)G->nfx * G->nfy;
    int lists = D->l1 ? 2 : 1;
    int16_t* save = (int16_t*)malloc(nf * 4 * lists * sizeof(int16_t));
    if (!save) return 0;
    for (int l = 0; l < lists; l++) {
        VfList* L = l ? D->l1 : D->l0;
        int16_t* s = save + nf * 4 * l;
        memcpy(s, L->vx, nf * 2); memcpy(s + nf, L->vy, nf * 2);
        memcpy(s + 2 * nf, L->dx, nf * 2); memcpy(s + 3 * nf, L->dy, nf * 2);
    }
    obmc_refine(D, M, e->split);
    if (D->l1) block_predict_bi(M->r0, M->r1, &e->error, G->g, M->v0x, M->v0y, M->v1x, M->v1y, M->mode);
    else block_predict(M->r0, &e->error, G->g, M->v0x, M->v0y);
    obmc_apply(G, M, &e->error);
    double plain = 0.0, over = 0.0;
    for (size_t i = 0; i < npx; i++) {
        int a = src->pixels[i] - e->pred.pixels[i], b = src->pixels[i] - e->error.pixels[i];
        plain += a * a; over += b * b;
    }
    int use = over < plain;
    if (use) {
        unsigned char* t = e->pred.pixels; e->pred.pixels = e->error.pixels; e->error.pixels = t;
    } else {
        for (int l = 0; l < lists; l++) {
            VfList* L = l ? D->l1 : D->l0;
            const int16_t* s = save + nf * 4 * l;
            memcpy(L->vx, s, nf * 2); memcpy(L->vy, s + nf, nf * 2);
            memcpy(L->dx, s + 2 * nf, nf * 2); memcpy(L->dy, s + 3 * nf, nf * 2);
        }
    }
    free(save);
    return use;
}

/* A frame coded one way, not yet written: what code_frame() writes and
 * keeps when it is the way chosen. */
typedef struct {
    int kind, after, block, flags, dx, dy, dx1, dy1, fc, q;
    uint8_t* field;
    size_t field_len;
    uint8_t* blob;
    size_t len;
    Slot slot;               /* the frame as the decoder will hold it, and its field */
    /* When ways are compared, the models each leaves, so the one not
     * chosen leaves none: the encoder's and the decoder's for class fc. */
    NvdrContext *ctx, *dctx;
    double cost;             /* squared error and bits, see code_frame() */
    int estimate;            /* stop at the prediction, and cost that */
} Coded;

static void coded_free(Coded* c) {
    free(c->field); free(c->blob);
    c->field = c->blob = NULL;
    slot_free(&c->slot);
}

/* Codes `src` as `kind` (`after` its second reference, -1 for none) into
 * `out`. Returns 1, coding nothing, when a predicted frame would go intra
 * while ways are being compared (out->ctx set). */
static int code_as(NvdrvEncoder* e, const NvdrImage* src, int display, int kind, int before, int after,
                   int level, Coded* out) {
    size_t npx = (size_t)e->width * e->height * 3;
    int two = kind == NVDRV_BI || kind == NVDRV_PRED2;
    int block = 0, dx = 0, dy = 0, dx1 = 0, dy1 = 0, obmc = 0;
    uint8_t* field = NULL;
    size_t field_len = 0;
    Grid G;
    grid_init(&G, e->width, e->height, e->cfg.block ? e->cfg.block : 8);
    const NvdrImage* ref = NULL;
    Model model0, model1;
    int aff0 = 0, aff1 = 0;
    /* A bit of field is worth more error the coarser the residual that
     * would have to correct it: mv_lambda is set at the default q of 24. */
    int lambda = e->cfg.mv_lambda;
    if (kind != NVDRV_INTRA) lambda = (e->cfg.mv_lambda * q_for(e, kind, level) + 12) / 24;
    /* Each list's temporal prediction, see TEMPORAL PREDICTION. */
    const uint8_t *t0ok = NULL, *t1ok = NULL;
    if (kind != NVDRV_INTRA && e->cfg.block > 0) {
        const Slot* ts = temporal_source(e->dpb, before, kind == NVDRV_BI ? after : -1);
        if (temporal_pred(&G, ts, display - e->dpb[before].display, e->t0x, e->t0y, e->t0ok)) t0ok = e->t0ok;
        if (two && temporal_pred(&G, ts, display - e->dpb[after].display, e->t1x, e->t1y, e->t1ok)) t1ok = e->t1ok;
    }

    if (kind == NVDRV_PRED) {
        const NvdrImage* r0 = &e->dpb[before].img;
        int cx, cy;
        group_motion(e, display, e->dpb[before].display, &cx, &cy);
        if (e->cfg.block > 0) {
            block = e->cfg.block;
            Subpel sp;
            if (motion_list(e, src, &e->dpb[before], display - e->dpb[before].display, lambda, cx, cy, &dx, &dy,
                            e->s0x, e->s0y, e->h0x, e->h0y, &model0, &aff0, e->m0x, e->m0y, &sp) != 0) return -1;
            VfList l0 = { &G, &model0, e->v0x, e->v0y, e->m0x, e->m0y, NULL, NULL, e->t0x, e->t0y, t0ok };
            VfDecide D = { src, &sp, NULL, &G, &l0, NULL, NULL, lambda, 0, 0 };
            vf_decide(&D, e->s0x, e->s0y, NULL, NULL, e->h0x, e->h0y, NULL, NULL, e->split, VF_SPLIT_BITS);
            block_predict(&sp, &e->pred, G.g, e->v0x, e->v0y);
            Motion M = { &sp, NULL, e->v0x, e->v0y, NULL, NULL, NULL };
            obmc = obmc_choose(e, &D, &M, src);
            ref = &e->pred;
        } else {
            find_shift_at(src, r0, cx, cy, (cx || cy) ? 4 : e->cfg.search, &dx, &dy);
            if (dx || dy) { shift_into(r0, &e->pred, dx, dy); ref = &e->pred; }
            else ref = r0;
        }
    } else if (two) {
        block = e->cfg.block;
        Slot* a = &e->dpb[before];
        Slot* c = &e->dpb[after];
        int c0x, c0y, c1x, c1y;
        group_motion(e, display, a->display, &c0x, &c0y);
        Subpel sp0, sp1;
        memset(&sp1, 0, sizeof(sp1));
        if (motion_list(e, src, a, display - a->display, lambda, c0x, c0y, &dx, &dy,
                        e->s0x, e->s0y, e->h0x, e->h0y, &model0, &aff0, e->m0x, e->m0y, &sp0) != 0) return -1;
        if (kind == NVDRV_BI) group_motion(e, display, c->display, &c1x, &c1y);
        else {
            /* The older anchor is outside the group the summed motion
             * covers: the newer one's global motion, carried on as far. */
            c1x = scale_round(dx, display - c->display, display - a->display);
            c1y = scale_round(dy, display - c->display, display - a->display);
        }
        int dist1 = c->display > display ? c->display - display : display - c->display;
        if (motion_list(e, src, c, dist1, lambda, c1x, c1y, &dx1, &dy1,
                        e->s1x, e->s1y, e->h1x, e->h1y, &model1, &aff1, e->m1x, e->m1y, &sp1) != 0) return -1;
        VfList l0 = { &G, &model0, e->v0x, e->v0y, e->m0x, e->m0y, NULL, NULL, e->t0x, e->t0y, t0ok };
        VfList l1 = { &G, &model1, e->v1x, e->v1y, e->m1x, e->m1y, NULL, NULL, e->t1x, e->t1y, t1ok };
        VfDecide D = { src, &sp0, &sp1, &G, &l0, &l1, e->mode, lambda, 0, 0 };
        vf_decide(&D, e->s0x, e->s0y, e->s1x, e->s1y, e->h0x, e->h0y, e->h1x, e->h1y, e->split, VF_SPLIT_BITS);
        block_predict_bi(&sp0, &sp1, &e->pred, G.g, e->v0x, e->v0y, e->v1x, e->v1y, e->mode);
        Motion M = { &sp0, &sp1, e->v0x, e->v0y, e->v1x, e->v1y, e->mode };
        obmc = obmc_choose(e, &D, &M, src);
        ref = &e->pred;
    }
    if (kind == NVDRV_PRED || kind == NVDRV_PRED2) {
        /* A cut, or anything else the bias to 128 would clip, goes intra. */
        double acc = 0.0;
        for (size_t i = 0; i < npx; i++) {
            int d = (int)src->pixels[i] - (int)ref->pixels[i];
            acc += d < 0 ? -d : d;
        }
        if (acc / (double)npx > e->cfg.intra_threshold) {
            if (out->ctx) return 1;
            kind = NVDRV_INTRA; two = 0; block = 0; dx = dy = dx1 = dy1 = 0; aff0 = aff1 = 0;
        }
    }

    if (kind != NVDRV_INTRA) {
        if (kind == NVDRV_PRED && block) {
            VfList l0 = { &G, &model0, e->v0x, e->v0y, e->m0x, e->m0y, NULL, NULL, e->t0x, e->t0y, t0ok };
            field = with_models(aff0 ? &model0 : NULL, NULL,
                                pack_vfield(&G, e->split, NULL, &l0, NULL, e->priors, &field_len), &field_len);
        } else if (two) {
            VfList l0 = { &G, &model0, e->v0x, e->v0y, e->m0x, e->m0y, NULL, NULL, e->t0x, e->t0y, t0ok };
            VfList l1 = { &G, &model1, e->v1x, e->v1y, e->m1x, e->m1y, NULL, NULL, e->t1x, e->t1y, t1ok };
            field = with_models(aff0 ? &model0 : NULL, aff1 ? &model1 : NULL,
                                pack_vfield(&G, e->split, e->mode, &l0, &l1, e->priors, &field_len), &field_len);
        }
        if (block && !field) return -1;
    }

    NvdrConfig fcfg = e->cfg.frame;
    fcfg.q = q_for(e, kind, level);
    if (out->estimate) {
        /* What the prediction leaves, which the picture then pays for in
         * bits or keeps as error, and what the field costs to send. */
        double sse = 0.0;
        for (size_t i = 0; i < npx; i++) {
            int d = (int)src->pixels[i] - (int)ref->pixels[i];
            sse += d * d;
        }
        out->cost = sse / 3.0 + e->cfg.frame.lambda_k * (double)fcfg.q * fcfg.q * 8.0 * (double)field_len;
        free(field);
        return 0;
    }
    fcfg.tile_q = kind == NVDRV_INTRA && e->use_tile_q ? e->tile_q : NULL;
    if (kind != NVDRV_INTRA) {
        /*
         * A predicted frame is the source frame itself, coded as a
         * picture against its motion-compensated prediction as the
         * container's base (NVDR_FLAG_INTER): each leaf takes the base
         * under it (INTER) and corrects it, or, where the motion does not
         * explain the frame (what an object uncovers, what comes in at
         * the edge), is predicted from its own decoded neighbours along a
         * direction, as intra frames are. It replaces coding the
         * difference as a picture of its own, biased to 128 and clipped
         * wherever it passed 127, and puts the deblocking filter on the
         * picture that is shown and predicted from.
         *
         * When the intra frame halved its colour, as it does for anything
         * photographic, these do too; a sequence whose intra frame keeps
         * its colour whole (a drawing, a screen) keeps it whole.
         */
        fcfg.base = ref;
        fcfg.directional = 1;
        int photo = e->chroma420 && e->cfg.frame.chroma420 == NVDR_CHROMA_AUTO;
        fcfg.chroma420 = photo ? NVDR_CHROMA_420 : (e->cfg.frame.chroma420 == NVDR_CHROMA_AUTO
                                                    ? NVDR_CHROMA_444 : e->cfg.frame.chroma420);
    }

    NvdrHeader fh;
    /*
     * The models carry over from frame to frame in coding order, as an
     * album's do, and start fresh in every group of pictures (GROUPS OF
     * PICTURES) so the stream can still be joined at an intra frame. Every
     * frame used to start from even odds, and a 960x540 frame codes too
     * few bits for its thousand-odd contexts to learn much before it ends.
     * A frame inherits from the last frame of its own class
     * (frame_class()): carried across every frame, the B frames gained 10
     * to 30% and the P frames lost 15%, taking over the statistics of the
     * intra frame or of the finest B frames. An intra frame starts from
     * even odds itself.
     */
    int fc = frame_class(kind, before >= 0 ? e->dpb[before].display : 0, after >= 0 ? e->dpb[after].display : 0);
    if (fc >= 0) {
        int g = gop_of(&e->gops, display);
        if (e->ctx_gop[fc] != g) {
            if (e->ctx_gop[fc] >= 0) prior_dump(fc, e->ctx[fc], nvdr_context_size());
            if (e->priors) {
                nvdr_context_prior_table(e->ctx[fc], NVDRV_CLASS_PRIORS[fc], SEQ_PRIOR_SEEN);
                nvdr_context_prior_table(e->dctx[fc], NVDRV_CLASS_PRIORS[fc], SEQ_PRIOR_SEEN);
            } else {
                nvdr_context_reset(e->ctx[fc]); nvdr_context_reset(e->dctx[fc]);
            }
            e->ctx_gop[fc] = g;
        }
    } else if (e->priors) {
        nvdr_context_prior(e->ictx, 1, SEQ_PRIOR_SEEN);
        nvdr_context_prior(e->idctx, 1, SEQ_PRIOR_SEEN);
    }
    NvdrContext *ectx = fc >= 0 ? e->ctx[fc] : e->priors ? e->ictx : NULL;
    NvdrContext *dctx = fc >= 0 ? e->dctx[fc] : e->priors ? e->idctx : NULL;
    if (out->ctx && fc >= 0) {
        nvdr_context_copy(out->ctx, ectx); ectx = out->ctx;
        nvdr_context_copy(out->dctx, dctx); dctx = out->dctx;
    }
    out->field = field;
    out->field_len = field_len;
    out->blob = NULL;
    if (nvdr_encode_mem_ctx(&out->blob, &out->len, src, &fcfg, &fh, ectx) != 0) return -1;
    if (kind == NVDRV_INTRA) e->chroma420 = (fh.flags & NVDR_FLAG_CHROMA420) != 0;

    /* What the decoder will hold, decoded from the bytes, so the two sides
     * hold the same from here on. */
    Slot* s = &out->slot;
    memset(s, 0, sizeof(*s));
    if (alloc_image(&s->img, e->width, e->height) != 0) return -1;
    if (reconstruct(out->blob, out->len, kind == NVDRV_INTRA ? NULL : ref, &s->img, dctx) != 0) return -1;
    s->display = display;
    s->kind = kind;
    if (block && slot_store_field(s, &G, two ? e->mode : NULL, e->v0x, e->v0y,
                                  display - e->dpb[before].display, e->v1x, e->v1y,
                                  two ? display - e->dpb[after].display : 0) != 0) return -1;
    out->kind = kind; out->after = after; out->block = block;
    out->flags = kind == NVDRV_INTRA ? 0 : (aff0 ? FRAME_MODEL0 : 0) | (two && aff1 ? FRAME_MODEL1 : 0) |
                 (block && obmc ? FRAME_OBMC : 0);
    out->dx = dx; out->dy = dy; out->dx1 = dx1; out->dy1 = dy1;
    out->fc = fc; out->q = fcfg.q;
    if (out->ctx) {
        double sse = 0.0;
        for (size_t i = 0; i < npx; i++) {
            int d = (int)src->pixels[i] - (int)s->img.pixels[i];
            sse += d * d;
        }
        /* lambda per bit on the error of a sample, as nvdr.c weighs its
         * own choices (lambda_k q^2), on the mean of the three colours. */
        out->cost = sse / 3.0 + e->cfg.frame.lambda_k * (double)fcfg.q * fcfg.q * 8.0 * (double)(out->len + field_len);
    }
    return 0;
}

/* Code the source frame `src`, shown at `display`, and keep what the
 * decoder will hold. */
static int code_frame(NvdrvEncoder* e, const NvdrImage* src, int display, int force_intra, int level) {
    int before, after;
    find_refs(e->dpb, e->ndpb, display, &before, &after);
    int kind = force_intra || before < 0 ? NVDRV_INTRA
             : (after >= 0 && e->cfg.block > 0 ? NVDRV_BI : NVDRV_PRED);
    if (e->ndpb >= NVDRV_MAX_DPB) return -1;
    /* With a second anchor held and not across an intra frame, a P frame
     * is coded both as itself and as a PRED2 frame (MORE REFERENCES), and
     * whichever costs less in squared error and bits is kept. */
    int older = -1;
    if (kind == NVDRV_PRED && e->cfg.refs > 1 && e->cfg.block > 0 && e->dpb[before].kind != NVDRV_INTRA)
        older = find_older(e->dpb, e->ndpb, before);
    Coded c[2];
    memset(c, 0, sizeof(c));
    int pick = 0, rc;
    if (older >= 0 && e->cfg.refs_estimate) {
        /* The two ways as far as their predictions, and only the one that
         * leaves less coded, where the frame was otherwise coded both
         * ways: it keeps most of what two anchors gain on one clip and two
         * thirds on another, and saves almost no time, the search being
         * where the time is (NOTEBOOK.md, "P frames from two anchors"). */
        Coded t[2];
        memset(t, 0, sizeof(t));
        t[0].estimate = t[1].estimate = 1;
        t[0].ctx = e->tctx[0]; t[1].ctx = e->tctx[1];   /* so that a cut reports itself */
        rc = code_as(e, src, display, NVDRV_PRED2, before, older, level, &t[1]);
        if (rc == 0) rc = code_as(e, src, display, NVDRV_PRED, before, -1, level, &t[0]);
        if (rc < 0) return -1;
        if (rc == 0 && t[1].cost < t[0].cost) { kind = NVDRV_PRED2; after = older; }
        older = -1;
    }
    if (older >= 0) {
        c[0].ctx = e->tctx[0]; c[0].dctx = e->tdctx[0];
        c[1].ctx = e->tctx[1]; c[1].dctx = e->tdctx[1];
        rc = code_as(e, src, display, NVDRV_PRED2, before, older, level, &c[1]);
        if (rc == 0) rc = code_as(e, src, display, NVDRV_PRED, before, -1, level, &c[0]);
        if (rc < 0) { coded_free(&c[0]); coded_free(&c[1]); return -1; }
        if (rc == 0) pick = c[1].cost < c[0].cost;
        else {
            /* Either way it would go intra: coded once, as a P frame. */
            coded_free(&c[0]); coded_free(&c[1]);
            memset(c, 0, sizeof(c));
            older = -1;
        }
    }
    if (older < 0 && code_as(e, src, display, kind, before, after, level, &c[0]) != 0) {
        coded_free(&c[0]); return -1;
    }
    Coded* w = &c[pick];
    if (older >= 0) {
        nvdr_context_copy(e->ctx[w->fc], w->ctx);
        nvdr_context_copy(e->dctx[w->fc], w->dctx);
        coded_free(&c[!pick]);
    }
    size_t written = e->quiet ? 1 : write_frame(e, w->kind, w->fc + 1, display, w->block, w->flags, w->dx, w->dy,
                                                w->dx1, w->dy1, w->field, w->field_len, w->blob, w->len);
    if (!written) { coded_free(w); return -1; }
    e->dpb[e->ndpb++] = w->slot;
    if (!e->quiet) e->coded++;
    if (w->kind == NVDRV_INTRA) gops_add(&e->gops, display);

    if (e->report) {
        NvdrvFrameReport r;
        r.display = display; r.kind = w->kind; r.level = w->kind == NVDRV_BI ? level : 0;
        r.q = w->q; r.dx = w->dx; r.dy = w->dy;
        r.written = !e->quiet;
        r.bytes = e->quiet ? 0 : written;
        r.field_bytes = w->field_len;
        /* FNV-1a of the container, which says whether two encoders coded
         * the same picture. */
        uint32_t h = 2166136261u;
        for (size_t i = 0; i < w->len; i++) h = (h ^ w->blob[i]) * 16777619u;
        r.check = h;
        e->report(e->user, &r);
    }
    free(w->field); free(w->blob);
    return 0;
}


/*
 * LOOKING AHEAD
 * -------------
 * An intra frame is coded as if nothing came after it, but the frames
 * that follow copy it: a background that stays on screen for the whole
 * group is paid for once here and inherited forty times, and every level
 * of quality it gets here is quality they do not have to pay for again.
 * So before an intra frame is coded, the encoder looks at up to
 * `lookahead` source frames after it and estimates how much of it they
 * reuse, the way x264's macroblock tree and AV1's temporal dependency
 * model do.
 *
 * Every 16x16 luma block of every frame gets an intra cost (the Hadamard
 * sum of its detail, what coding it from nothing would take) and an inter
 * cost (the Hadamard sum of its error against the best match in the frame
 * before, whole pixels, searched around the global motion). Walking back
 * from the last frame, each block passes on to the blocks it came from
 *
 *     (intra + inherited) * (1 - inter / intra)
 *
 * that is, the share of its information that was prediction and not new,
 * spread over the blocks its match overlaps. What reaches the intra frame
 * says, per block, how many times over it is reused; the step is refined
 * by `tpl_strength` sixths of a doubling for each doubling of
 * (intra + inherited) / intra, weighted over the frame by intra cost.
 */
#define TPL_B 16

static void to_luma(const NvdrImage* img, uint8_t* y) {
    size_t n = (size_t)img->width * img->height;
    for (size_t i = 0; i < n; i++) {
        const unsigned char* p = img->pixels + i * 3;
        y[i] = (uint8_t)((77 * p[0] + 150 * p[1] + 29 * p[2] + 128) >> 8);
    }
}

/* Sum of absolute 8x8 Hadamard coefficients of d, the DC left out when
 * `ac` is set. */
static int hadamard8(int d[64], int ac) {
    for (int r = 0; r < 8; r++) {
        int* v = d + 8 * r;
        for (int len = 1; len < 8; len <<= 1)
            for (int i = 0; i < 8; i += 2 * len)
                for (int j = i; j < i + len; j++) {
                    int a = v[j], b = v[j + len];
                    v[j] = a + b; v[j + len] = a - b;
                }
    }
    for (int c = 0; c < 8; c++)
        for (int len = 1; len < 8; len <<= 1)
            for (int i = 0; i < 8; i += 2 * len)
                for (int j = i; j < i + len; j++) {
                    int a = d[8 * j + c], b = d[8 * (j + len) + c];
                    d[8 * j + c] = a + b; d[8 * (j + len) + c] = a - b;
                }
    int acc = 0;
    for (int i = ac ? 1 : 0; i < 64; i++) acc += d[i] < 0 ? -d[i] : d[i];
    return acc;
}

/* Hadamard cost of block (x0, y0) of `cur` against `ref` moved by (dx,
 * dy), or of its own detail when ref is NULL. */
static int tpl_cost(const uint8_t* cur, const uint8_t* ref, int w, int h, int x0, int y0, int dx, int dy) {
    int acc = 0, d[64];
    for (int sy = 0; sy < TPL_B; sy += 8)
        for (int sx = 0; sx < TPL_B; sx += 8) {
            for (int j = 0; j < 8; j++)
                for (int i = 0; i < 8; i++) {
                    int x = x0 + sx + i, y = y0 + sy + j;
                    int c = cur[(size_t)y * w + x];
                    int r = ref ? ref[(size_t)clampi(y + dy, 0, h - 1) * w + clampi(x + dx, 0, w - 1)] : 0;
                    d[8 * j + i] = c - r;
                }
            acc += hadamard8(d, ref == NULL);
        }
    return acc;
}

static int tpl_sad(const uint8_t* cur, const uint8_t* ref, int w, int h, int x0, int y0, int dx, int dy, int limit) {
    int acc = 0;
    for (int y = y0; y < y0 + TPL_B; y++) {
        const uint8_t* a = cur + (size_t)y * w;
        const uint8_t* b = ref + (size_t)clampi(y + dy, 0, h - 1) * w;
        for (int x = x0; x < x0 + TPL_B; x++) {
            int v = a[x] - b[clampi(x + dx, 0, w - 1)];
            acc += v < 0 ? -v : v;
        }
        if (acc >= limit) return acc;
    }
    return acc;
}

/* The intra frame pend[first]'s step, as a fraction of frame.q, from the
 * `count` frames held from it on; with `tile_q`, per tile instead (the
 * frame's scale is then 1). */
static float tpl_scale(const NvdrvEncoder* e, int first, int count, int8_t* tile_q) {
    int w = e->width, h = e->height;
    int nbx = w / TPL_B, nby = h / TPL_B, nb = nbx * nby;
    int frames = count - 1 < e->cfg.lookahead ? count - 1 : e->cfg.lookahead;
    if (frames < 1 || nb < 1) return 1.0f;
    size_t npx = (size_t)w * h;
    uint8_t* luma = (uint8_t*)malloc(npx * (size_t)(frames + 1));
    float* intra = (float*)malloc(sizeof(float) * (size_t)nb * (frames + 1));
    float* prop = (float*)calloc((size_t)nb * (frames + 1), sizeof(float));
    int* mvx = (int*)malloc(sizeof(int) * (size_t)nb);
    int* mvy = (int*)malloc(sizeof(int) * (size_t)nb);
    float* inter = (float*)malloc(sizeof(float) * (size_t)nb);
    float scale = 1.0f;
    if (!luma || !intra || !prop || !mvx || !mvy || !inter) goto done;
    for (int k = 0; k <= frames; k++) {
        to_luma(&e->pend[first + k], luma + npx * k);
#ifdef _OPENMP
#pragma omp parallel for schedule(dynamic, 16)
#endif
        for (int b = 0; b < nb; b++)
            intra[(size_t)k * nb + b] = (float)tpl_cost(luma + npx * k, NULL, w, h,
                                                        (b % nbx) * TPL_B, (b / nbx) * TPL_B, 0, 0);
    }
    /* Back from the last frame: each passes on what it predicted. */
    for (int k = frames; k >= 1; k--) {
        const uint8_t* cur = luma + npx * k;
        const uint8_t* ref = luma + npx * (k - 1);
        int j = first + k + 1;                   /* cum index of this frame */
        int gx = e->cumx[j] - e->cumx[j - 1], gy = e->cumy[j] - e->cumy[j - 1];
#ifdef _OPENMP
#pragma omp parallel for schedule(dynamic, 16)
#endif
        for (int b = 0; b < nb; b++) {
            int x0 = (b % nbx) * TPL_B, y0 = (b / nbx) * TPL_B;
            int best = INT_MAX, bx = 0, by = 0;
            for (int pass = 0; pass < 2; pass++) {
                int cx = pass ? 0 : gx, cy = pass ? 0 : gy;
                if (pass && !gx && !gy) break;
                for (int dy = cy - NVDRV_LOCAL_RANGE; dy <= cy + NVDRV_LOCAL_RANGE; dy++)
                    for (int dx = cx - NVDRV_LOCAL_RANGE; dx <= cx + NVDRV_LOCAL_RANGE; dx++) {
                        int c = tpl_sad(cur, ref, w, h, x0, y0, dx, dy, best);
                        if (c < best) { best = c; bx = dx; by = dy; }
                    }
            }
            mvx[b] = bx; mvy[b] = by;
            inter[b] = (float)tpl_cost(cur, ref, w, h, x0, y0, bx, by);
        }
        const float* in = intra + (size_t)k * nb;
        const float* pr = prop + (size_t)k * nb;
        float* back = prop + (size_t)(k - 1) * nb;
        for (int b = 0; b < nb; b++) {
            if (in[b] <= 0.0f) continue;
            float ratio = inter[b] < in[b] ? inter[b] / in[b] : 1.0f;
            float amount = (in[b] + pr[b]) * (1.0f - ratio);
            if (amount <= 0.0f) continue;
            /* Spread over the up to four blocks the match overlaps. */
            int px = (b % nbx) * TPL_B + mvx[b], py = (b / nbx) * TPL_B + mvy[b];
            int bx0 = px >= 0 ? px / TPL_B : -1 - (-px - 1) / TPL_B;
            int by0 = py >= 0 ? py / TPL_B : -1 - (-py - 1) / TPL_B;
            int fx = px - bx0 * TPL_B, fy = py - by0 * TPL_B;
            for (int t = 0; t < 4; t++) {
                int tx = bx0 + (t & 1), ty = by0 + (t >> 1);
                if (tx < 0 || ty < 0 || tx >= nbx || ty >= nby) continue;
                int ow = (t & 1) ? fx : TPL_B - fx, oh = (t >> 1) ? fy : TPL_B - fy;
                back[ty * nbx + tx] += amount * (float)(ow * oh) / (float)(TPL_B * TPL_B);
            }
        }
    }
    if (tile_q) {
        /* Per tile, the same average over the blocks it holds. */
        int tile = e->cfg.frame.max_block, per = tile / TPL_B;
        int tx_n = (w + tile - 1) / tile, ty_n = (h + tile - 1) / tile;
        for (int t = 0; t < tx_n * ty_n; t++) {
            double ws = 0.0, ls = 0.0;
            for (int j = 0; j < per; j++)
                for (int i = 0; i < per; i++) {
                    int bx = (t % tx_n) * per + i, by = (t / tx_n) * per + j;
                    if (bx >= nbx || by >= nby) continue;
                    double in = intra[by * nbx + bx] + 1.0;
                    ws += in;
                    ls += in * log2((in + prop[by * nbx + bx]) / in);
                }
            int d = ws > 0.0 ? (int)lrint(-e->cfg.tpl_strength * ls / ws) : 0;
            tile_q[t] = (int8_t)(d < -12 ? -12 : d > 0 ? 0 : d);
        }
        goto done;
    }
    /* The intra frame's reuse, per block as a doubling count, averaged
     * over the frame by what each block costs. */
    double wsum = 0.0, lsum = 0.0;
    for (int b = 0; b < nb; b++) {
        double in = intra[b] + 1.0;
        wsum += in;
        lsum += in * log2((in + prop[b]) / in);
    }
    if (wsum > 0.0) {
        double offset = e->cfg.tpl_strength * lsum / wsum;       /* sixths of a doubling */
        scale = (float)pow(2.0, -offset / 6.0);
        if (scale < 0.35f) scale = 0.35f;
    }
done:
    free(luma); free(intra); free(prop); free(mvx); free(mvy); free(inter);
    return scale;
}

static int temporal_filter(NvdrvEncoder* e, int idx, NvdrImage* out);

/* The frames strictly between displays lo and hi, halfway first. */
static int code_between(NvdrvEncoder* e, int lo, int hi, int level) {
    /* pend[i] is display anchor + 1 + i, and the anchor is still lo. */
    if (hi - lo < 2) return 0;
    int mid = (lo + hi) / 2, idx = mid - e->anchor - 1;
    const NvdrImage* src = &e->pend[idx];
    if (level <= e->cfg.tf_levels && e->cfg.tf_radius > 0 && temporal_filter(e, idx, &e->tf) == 0) src = &e->tf;
    if (code_frame(e, src, mid, 0, level) != 0) return -1;
    if (code_between(e, lo, mid, level + 1) != 0) return -1;
    return code_between(e, mid, hi, level + 1);
}

static void drop_before(NvdrvEncoder* e, int display) {
    int k = 0, keep[NVDRV_MAX_DPB];
    for (int i = 0; i < e->ndpb; i++) keep[i] = still_held(e->dpb, e->ndpb, i, display);
    for (int i = 0; i < e->ndpb; i++) {
        if (!keep[i]) slot_free(&e->dpb[i]);
        else e->dpb[k++] = e->dpb[i];
    }
    e->ndpb = k;
}

/* Whether a stretch has coded the intra frame it ends with. */
static int stretch_done(const NvdrvEncoder* e) {
    return e->cfg.to > 0 && e->anchor >= e->cfg.to;
}

static int is_intra_slot(const NvdrvEncoder* e, int display) {
    return display == 0 || (e->cfg.gop > 0 && display % e->cfg.gop == 0);
}

/* The display number of the anchor that ends the next group. */
static int group_end(const NvdrvEncoder* e) {
    int a = e->anchor;
    if (a < 0) return 0;
    int g = a + e->cfg.bframes + 1;
    if (e->cfg.gop > 0) {
        int next_intra = (a / e->cfg.gop + 1) * e->cfg.gop;
        if (next_intra < g) g = next_intra;
    }
    return g;
}

/* Whether the next group can be coded: its frames have arrived, and so
 * have the frames an intra anchor looks ahead to, unless the stream is
 * closing. */
static int group_ready(const NvdrvEncoder* e, int closing) {
    if (e->npend == 0 || stretch_done(e)) return 0;
    if (closing) return 1;
    int g = group_end(e), last = e->anchor + e->npend;
    int ahead = is_intra_slot(e, g) && e->cfg.tpl_strength > 0 ? e->cfg.lookahead : 0;
    if (ahead < e->cfg.tf_radius) ahead = e->cfg.tf_radius;
    return last >= g + ahead;
}

static float tpl_scale(const NvdrvEncoder* e, int first, int count, int8_t* tile_q);

/*
 * FILTERING THE ANCHORS
 * ---------------------
 * An anchor is what the frames around it are predicted from, and sensor
 * noise is the one thing in it they cannot use: it is new in every frame.
 * Coded as it is, the anchor pays for noise, and its neighbours pay again
 * to replace that noise with their own. So, as libaom does for its
 * alternate reference frames, the anchor is first averaged along the
 * motion with the `tf_radius` source frames on either side.
 *
 * Each neighbour is matched to the anchor block by block (16x16, whole
 * pixels around the summed global motion and then quarter pixels, the
 * searches the sequence already has) and assembled into a picture that
 * lines up with it. Each pixel then blends the anchor with every aligned
 * neighbour, weighted by how well they agree: d, the mean of the squared
 * difference (summed over the channels) over the 3x3 around the pixel
 * and over its block, against what noise alone makes it,
 *
 *     w = exp(-d / (tf_strength * noise))
 *
 * so at the default strength of 4 a neighbour that differs by no more
 * than noise counts for three quarters of the anchor, and one that
 * differs by an edge, something moving or a failed match, not at all.
 * (Measured on the noisy clip: strength 0.5, 1, 2, 4 and 8 gave -9.7,
 * -16.4, -18.5, -19.2 and -19.2%; 2, 3, 5 and 7 frames a side -14.1,
 * -16.4, -18.6 and -19.6%, together -21.3% for 8% more encoding time.
 * Filtering the B frames at level 1 or 2 as well was worth nothing.) `noise` is measured in time, not space:
 * the median block's squared difference against the nearest neighbour,
 * which two independent draws of the noise make 2 sigma^2 a channel. (A
 * spatial estimate, Immerkaer's, was tried first and could not tell the
 * noisy clip from a clean one: sensor noise is a little blurred, and the
 * clean clip's detail looks like noise to it.) A clean clip's median is
 * the interpolation's small mismatch, so at strength 4 its neighbours
 * counted only where they agreed almost exactly, which changed almost
 * nothing (-0.5%).
 *
 * A clean clip wants a far larger allowance than its small noise gives,
 * and a noisy one no more than its own (libaom without its filtered
 * alternate references is 4.9% bigger on the clean pan). The threshold
 * is now tf_strength times the noise, raised to TF_CLEAN times the
 * noise but no further than TF_CAP. Against strength 4 alone, BD-rate on
 * PSNR-Y over 25 frames: the clean pan (noise 8) did best near 270
 * (-1.0, -1.3 and -0.8% at 100, 270 and 500), the three objects (47)
 * anywhere past 560 (-1.4, -1.8 and -1.8% at 500, 560 and 1500), and the
 * noisy pan (97) lost past 500 (0.0, +0.2 and +1.5% at 500, 1170 and
 * 3100).
 */
#define TF_B 16
#define TF_CLEAN 32.0
#define TF_CAP 600.0

static int cmp_float(const void* a, const void* b) {
    float x = *(const float*)a, y = *(const float*)b;
    return x < y ? -1 : x > y;
}

static int temporal_filter(NvdrvEncoder* e, int idx, NvdrImage* out) {
    int w = e->width, h = e->height, R = e->cfg.tf_radius;
    const NvdrImage* cur = &e->pend[idx];
    size_t npx = (size_t)w * h * 3;
    int nbx = (w + TF_B - 1) / TF_B, nby = (h + TF_B - 1) / TF_B, nb = nbx * nby;
    int lim = NVDRV_MV_MAX / 4 - 8, rc = -1, nn = 0;
    NvdrImage al[2 * NVDRV_MAX_TF];
    int dist[2 * NVDRV_MAX_TF];
    float* bmse = (float*)malloc(sizeof(float) * (size_t)nb * 2 * R);
    float* tmp = (float*)malloc(sizeof(float) * (size_t)nb);
    int16_t* vx = (int16_t*)malloc(sizeof(int16_t) * (size_t)nb);
    int16_t* vy = (int16_t*)malloc(sizeof(int16_t) * (size_t)nb);
    float* acc = (float*)malloc(sizeof(float) * npx);
    float* wsum = (float*)malloc(sizeof(float) * (size_t)w * h);
    if (!bmse || !tmp || !vx || !vy || !acc || !wsum) goto done;
    if (!out->pixels && alloc_image(out, w, h) != 0) goto done;
    /* Every neighbour aligned to the anchor, with its blocks' error. */
    for (int k = idx - R; k <= idx + R; k++) {
        if (k == idx || k < 0 || k >= e->npend) continue;
        const NvdrImage* src = &e->pend[k];
        int cx = clampi(e->cumx[idx + 1] - e->cumx[k + 1], -lim, lim);
        int cy = clampi(e->cumy[idx + 1] - e->cumy[k + 1], -lim, lim);
        Subpel sp;
        dist[nn] = k < idx ? idx - k : k - idx;
        if (alloc_image(&al[nn], w, h) != 0) goto done;
        nn++;
        block_search(cur, src, TF_B, dist[nn - 1], cx, cy, vx, vy);
        if (subpel_build_seq(&sp, src) != 0) goto done;
        block_refine(cur, &sp, TF_B, NVDRV_MV_MAX, vx, vy);
        block_predict(&sp, &al[nn - 1], TF_B, vx, vy);
        subpel_free(&sp);
        float* bm = bmse + (size_t)(nn - 1) * nb;
        for (int b = 0; b < nb; b++) {
            int x0 = (b % nbx) * TF_B, y0 = (b / nbx) * TF_B;
            int x1 = x0 + TF_B < w ? x0 + TF_B : w, y1 = y0 + TF_B < h ? y0 + TF_B : h;
            double s = 0.0;
            for (int y = y0; y < y1; y++) {
                const unsigned char* a = cur->pixels + ((size_t)y * w + x0) * 3;
                const unsigned char* c = al[nn - 1].pixels + ((size_t)y * w + x0) * 3;
                for (int i = 0; i < (x1 - x0) * 3; i++) { int d = a[i] - c[i]; s += d * d; }
            }
            bm[b] = (float)(s / ((x1 - x0) * (y1 - y0)));
        }
    }
    if (!nn) goto done;
    /* What noise alone makes of a block: the nearest neighbours' median. */
    double noise = 1e30;
    for (int n = 0; n < nn; n++) {
        if (dist[n] != 1) continue;
        memcpy(tmp, bmse + (size_t)n * nb, sizeof(float) * (size_t)nb);
        qsort(tmp, (size_t)nb, sizeof(float), cmp_float);
        if (tmp[nb / 2] < noise) noise = tmp[nb / 2];
    }
    if (noise > 1e29) goto done;
    if (noise < 1.0) noise = 1.0;
    double thr = e->cfg.tf_strength * noise, clean = TF_CLEAN * noise < TF_CAP ? TF_CLEAN * noise : TF_CAP;
    if (thr < clean) thr = clean;
    double inv = 1.0 / thr;
    for (size_t i = 0; i < npx; i++) acc[i] = cur->pixels[i];
    for (size_t i = 0; i < (size_t)w * h; i++) wsum[i] = 1.0f;
    for (int n = 0; n < nn; n++) {
        const unsigned char* A = al[n].pixels;
        const float* bm = bmse + (size_t)n * nb;
#ifdef _OPENMP
#pragma omp parallel for schedule(static)
#endif
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                double s = 0.0;
                int cnt = 0;
                for (int j = y - 1; j <= y + 1; j++) {
                    if (j < 0 || j >= h) continue;
                    for (int i = x - 1; i <= x + 1; i++) {
                        if (i < 0 || i >= w) continue;
                        size_t at = ((size_t)j * w + i) * 3;
                        for (int ch = 0; ch < 3; ch++) { int d = cur->pixels[at + ch] - A[at + ch]; s += d * d; }
                        cnt++;
                    }
                }
                double d = 0.5 * s / cnt + 0.5 * bm[(y / TF_B) * nbx + x / TF_B];
                float wt = (float)exp(-d * inv);
                size_t at = (size_t)y * w + x;
                wsum[at] += wt;
                for (int ch = 0; ch < 3; ch++) acc[at * 3 + ch] += wt * A[at * 3 + ch];
            }
    }
    for (size_t i = 0; i < npx; i++)
        out->pixels[i] = (unsigned char)clamp255v((int)lrintf(acc[i] / wsum[i / 3]));
    rc = 0;
done:
    for (int n = 0; n < nn; n++) free(al[n].pixels);
    free(bmse); free(tmp); free(vx); free(vy); free(acc); free(wsum);
    return rc;
}

/* Code the next group: its anchor, then the B frames before it. */
static int flush_group(NvdrvEncoder* e, int closing) {
    int a = e->anchor, g = group_end(e);
    if (closing && g > a + e->npend) g = a + e->npend;
    int intra = is_intra_slot(e, g);
    int idx = g - a - 1;
    e->intra_scale = 1.0f;
    int tiles_on = e->cfg.frame.max_block >= 2 * TPL_B;
    if (intra && e->cfg.tpl_strength > 0) {
        if (tiles_on && !e->tile_q) {
            int tile = e->cfg.frame.max_block;
            e->tile_q = (int8_t*)calloc((size_t)((e->width + tile - 1) / tile) * ((e->height + tile - 1) / tile), 1);
        }
        e->intra_scale = tpl_scale(e, idx, e->npend - idx, tiles_on ? e->tile_q : NULL);
    }
    int use_tiles = intra && tiles_on && e->tile_q && e->cfg.tpl_strength > 0;
    e->use_tile_q = use_tiles;
    /* The anchor coded is its filtered copy; the frames stay as they
     * arrived, for the B frames and for filtering the next anchor. */
    const NvdrImage* anchor_src = &e->pend[idx];
    if (e->cfg.tf_radius > 0 && temporal_filter(e, idx, &e->tf) == 0) anchor_src = &e->tf;
    /* A stretch's first intra frame ends the stretch before it, which
     * writes it, and the frames shown before it are that stretch's: here
     * it is coded only for what the frames after it predict from. */
    int first = e->cfg.from > 0 && g == e->cfg.from;
    e->quiet = first;
    int rc = code_frame(e, anchor_src, g, intra, 0);
    e->quiet = 0;
    if (rc != 0) return -1;
    e->use_tile_q = 0;
    e->intra_scale = 1.0f;
    if (a >= 0 && !first && code_between(e, a, g, 1) != 0) return -1;
    /* Frames before the new anchor are never a reference again. */
    drop_before(e, g);
    /* The frames after the anchor move to the front, their buffers with
     * them, and the summed motion is measured from the new anchor. */
    int shift = g - a;
    NvdrImage keep[QCAP];
    for (int i = 0; i < e->npend; i++) keep[i] = e->pend[i];
    for (int i = 0; i < e->npend; i++) e->pend[i] = keep[(i + shift) % e->npend];
    /* The new anchor's sum is read before the loop reaches it: it used to
     * be read after, once more frames were held than the group shifted
     * by, which made every later frame's motion the wrong sum. */
    int bx = e->cumx[shift], by = e->cumy[shift];
    for (int i = 0; i + shift <= e->npend; i++) {
        e->cumx[i] = e->cumx[i + shift] - bx;
        e->cumy[i] = e->cumy[i + shift] - by;
    }
    e->npend -= shift;
    e->anchor = g;
    return 0;
}

int nvdrv_encode_frame(NvdrvEncoder* e, const NvdrImage* frame) {
    if (frame->width != e->width || frame->height != e->height) return -1;
    size_t npx = (size_t)e->width * e->height * 3;
    int display = (int)e->count;
    if (e->cfg.from > 0 && e->anchor < 0) {
        /* The anchor before a stretch, coded with the stretch before it:
         * only the motion to the next frame is measured from it. */
        memcpy(e->last_src.pixels, frame->pixels, npx);
        e->anchor = display;
        e->count++;
        return 0;
    }
    if (stretch_done(e)) return 0;   /* only looked ahead to */
    int i = display - e->anchor;
    if (e->npend >= QCAP || i > QCAP) return -1;

    /* Global motion from the frame before, measured on the sources: it
     * only centres the searches against the decoded references, and the
     * look ahead. */
    int sx = 0, sy = 0;
    if (display > 0 && (e->cfg.bframes > 0 || e->cfg.tpl_strength > 0 || e->cfg.tf_radius > 0))
        find_shift(frame, &e->last_src, e->cfg.search, &sx, &sy);
    if (i == 1) e->cumx[0] = e->cumy[0] = 0;
    e->cumx[i] = e->cumx[i - 1] + sx;
    e->cumy[i] = e->cumy[i - 1] + sy;
    NvdrImage* p = &e->pend[e->npend];
    if (!p->pixels && alloc_image(p, e->width, e->height) != 0) return -1;
    memcpy(p->pixels, frame->pixels, npx);
    e->npend++;
    memcpy(e->last_src.pixels, frame->pixels, npx);
    e->count++;
    while (group_ready(e, 0))
        if (flush_group(e, 0) != 0) return -1;
    return 0;
}

int nvdrv_encode_close(NvdrvEncoder* e) {
    int rc = 0;
    if (!e) return 0;
    if (e->f) {
        while (rc == 0 && e->npend > 0 && !stretch_done(e))
            if (flush_group(e, 1) != 0) rc = -1;
        if (fseek(e->f, 10, SEEK_SET) == 0) {
            uint8_t n[4];
            put_u32v(n, e->coded);
            if (fwrite(n, 1, 4, e->f) != 4) rc = -1;
        }
        if (fclose(e->f) != 0) rc = -1;
    }
    for (int i = 0; i < e->ndpb; i++) slot_free(&e->dpb[i]);
    for (int i = 0; i < QCAP; i++) free(e->pend[i].pixels);
    free(e->pred.pixels); free(e->error.pixels); free(e->last_src.pixels); free(e->tf.pixels);
    free(e->s0x); free(e->s0y); free(e->s1x); free(e->s1y);
    free(e->v0x); free(e->v0y); free(e->v1x); free(e->v1y);
    free(e->m0x); free(e->m0y); free(e->m1x); free(e->m1y);
    free(e->h0x); free(e->h0y); free(e->h1x); free(e->h1y);
    free(e->mode); free(e->split);
    free(e->t0x); free(e->t0y); free(e->t1x); free(e->t1y); free(e->t0ok); free(e->t1ok);
    free(e->tile_q);
    for (int i = 0; i < 4; i++) if (e->ctx[i] && e->ctx_gop[i] >= 0) prior_dump(i, e->ctx[i], nvdr_context_size());
    for (int i = 0; i < 4; i++) { nvdr_context_free(e->ctx[i]); nvdr_context_free(e->dctx[i]); }
    for (int i = 0; i < 2; i++) { nvdr_context_free(e->tctx[i]); nvdr_context_free(e->tdctx[i]); }
    nvdr_context_free(e->ictx); nvdr_context_free(e->idctx);
    free(e);
    return rc;
}

/* ------------------------------------------------------------ decoder */

struct NvdrvDecoder {
    uint8_t*  data;
    size_t    size, pos;
    int       width, height;
    Slot      dpb[NVDRV_MAX_DPB];
    int       ndpb;
    int       next_out;      /* display number of the next frame to show */
    int       shown;         /* display number of the frame last shown */
    int       last_display;  /* of the frame last read, see COMPACT FRAMES */
    HdrState  hs[HDR_CLASSES];
    int       version;
    Gops      gops;          /* see GROUPS OF PICTURES */
    int       hs_gop[HDR_CLASSES], ctx_gop[4];
    int       ended;
    NvdrImage pred, err;
    NvdrContext* ctx[4];     /* the models frames left, per class: see code_frame() */
    NvdrContext* ictx;       /* an intra frame's (format 22) */
};

#ifndef NVDR_WASM
int nvdrv_decode_open(NvdrvDecoder** out, const char* path, NvdrvInfo* info) {
    *out = NULL;
    FILE* f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size < NVDRV_HEADER_SIZE) { fclose(f); return -1; }

    uint8_t* data = (uint8_t*)malloc((size_t)size);
    if (!data) { fclose(f); return -1; }
    size_t got = fread(data, 1, (size_t)size, f);
    fclose(f);
    return nvdrv_decode_open_mem(out, data, got, info);
}
#endif

int nvdrv_decode_open_mem(NvdrvDecoder** out, uint8_t* data, size_t got, NvdrvInfo* info) {
    *out = NULL;
    if (!data) return -1;
    if (got < NVDRV_HEADER_SIZE ||
        memcmp(data, NVDRV_MAGIC, 4) != 0 || data[4] < 20 || data[4] > NVDRV_VERSION) {
        free(data); return -1;
    }

    NvdrvDecoder* d = (NvdrvDecoder*)calloc(1, sizeof(*d));
    if (!d) { free(data); return -1; }
    d->data = data; d->size = got; d->pos = NVDRV_HEADER_SIZE;
    d->version = data[4];
    for (int i = 0; i < HDR_CLASSES; i++) d->hs_gop[i] = -1;
    for (int i = 0; i < 4; i++) d->ctx_gop[i] = -1;
    d->width = get_u16v(data + 6);
    d->height = get_u16v(data + 8);
    d->shown = -1;
    /* The working buffers are allocated at this size before a single frame
     * is read, so a damaged header gets refused here rather than trusted. */
    if (d->width <= 0 || d->height <= 0 ||
        (size_t)d->width * d->height > NVDR_MAX_PIXELS ||
        alloc_image(&d->pred, d->width, d->height) != 0 ||
        alloc_image(&d->err, d->width, d->height) != 0 ||
        !(d->ctx[0] = nvdr_context_new()) || !(d->ctx[1] = nvdr_context_new()) ||
        !(d->ctx[2] = nvdr_context_new()) || !(d->ctx[3] = nvdr_context_new()) ||
        !(d->ictx = nvdr_context_new()) || nvdr_context_prior_count() != NVDRV_CLASS_PRIOR_COUNT) {
        nvdrv_decode_close(d); return -1;
    }
    if (info) {
        info->width = d->width;
        info->height = d->height;
        info->frame_count = (int)get_u32v(data + 10);
        info->fps = data[14];
        info->gop = data[15];
    }
    *out = d;
    return 0;
}

/* The next frame in coding order into the held frames: 1 when one was
 * decoded, 0 at the end of the stream, -1 on damage. */
static int decode_one(NvdrvDecoder* d) {
    if (d->pos >= d->size) return 0;
    const uint8_t* h = d->data + d->pos;
    size_t avail = d->size - d->pos, at = 0;
    int a = h[at++];
    int kind = a & 3, flags = (a >> 2) & 7, has_field = (a >> 5) & 1, changed = (a >> 6) & 1;
    /* The frames end where a sound track begins (SOUND in nvdrv.h). */
    if (a == NVDRV_SOUND_MARK) return 0;
    if (a >> 7) return -1;
    /* A header cut short ends the stream; one that makes no sense is damage. */
    uint32_t u;
    int n = get_varint(h + at, avail - at, &u);
    if (n == 0) return 0;
    if (n < 0) return -1;
    at += (size_t)n;
    long display_l = (long)d->last_display + unzigzag(u);
    int two = kind == NVDRV_BI || kind == NVDRV_PRED2;
    if (kind == NVDRV_INTRA && has_field) return -1;
    if (flags && (!has_field || (!two && (flags & FRAME_MODEL1)))) return -1;
    if (two && !has_field) return -1;
    if (display_l < 0 || display_l > INT_MAX / 2) return -1;
    int display = (int)display_l;
    d->last_display = display;
    /* A frame shown already, or twice, or more held frames than any
     * encoder makes, is damage. */
    if (display < d->next_out || d->ndpb >= NVDRV_MAX_DPB) return -1;
    for (int i = 0; i < d->ndpb; i++) if (d->dpb[i].display == display) return -1;
    int before, after;
    find_refs(d->dpb, d->ndpb, display, &before, &after);
    if (kind != NVDRV_INTRA && before < 0) return -1;
    if (kind == NVDRV_BI && after < 0) return -1;
    /* A PRED2 frame's second reference: the frame held before its first
     * (MORE REFERENCES). */
    if (kind == NVDRV_PRED2 && (after = find_older(d->dpb, d->ndpb, before)) < 0) return -1;
    int fc = frame_class(kind, before >= 0 ? d->dpb[before].display : 0, after >= 0 ? d->dpb[after].display : 0);

    /* What differs from the last frame of this class (COMPACT FRAMES), in
     * this group (GROUPS OF PICTURES); format 20 started every class over
     * at an intra frame. */
    if (kind == NVDRV_INTRA)
        for (int i = 0; i < (d->version < 21 ? HDR_CLASSES : 1); i++) d->hs[i].known = 0;
    else if (d->version >= 21) {
        int g = gop_of(&d->gops, display);
        if (d->hs_gop[fc + 1] != g) { d->hs[fc + 1].known = 0; d->hs_gop[fc + 1] = g; }
    }
    HdrState* st = &d->hs[fc + 1];
    unsigned which = 0;
    if (changed) {
        if (at >= avail) return 0;
        which = h[at++];
        if (!which || (which & ~(unsigned)HDR_ALL) || ((which & HDR_BLOCK) && !has_field)) return -1;
    }
    int ng = two ? 4 : 2;
    if (which & HDR_BLOCK) {
        if (at >= avail) return 0;
        st->block = h[at++];
    }
    if (which & HDR_GLOBAL)
        for (int k = 0; k < ng; k++) {
            n = get_varint(h + at, avail - at, &u);
            if (n == 0) return 0;
            if (n < 0) return -1;
            at += (size_t)n;
            int g = unzigzag(u);
            if (g < -32768 || g > 32767) return -1;
            st->g[k] = g;
        }
    if (which & HDR_FLAGS) {
        if (at >= avail) return 0;
        st->flags = h[at++];
    }
    if (which & HDR_BLOCKS) {
        if (avail - at < 2) return 0;
        st->max_block = h[at++]; st->min_block = h[at++];
    }
    for (int k = 0; k < 2; k++) {
        if (!(which & (k ? HDR_QC : HDR_QL))) continue;
        n = get_varint(h + at, avail - at, &u);
        if (n == 0) return 0;
        if (n < 0 || u > 0xffff) return -1;
        at += (size_t)n;
        if (k) st->qc = u; else st->ql = u;
    }
    if (which & HDR_BAND) {
        if (avail - at < 2) return 0;
        st->band = h[at++]; st->grain = h[at++];
    }
    st->known |= which;
    unsigned need = (HDR_ALL & ~(unsigned)HDR_BLOCK) | (has_field ? HDR_BLOCK : 0);
    if ((st->known & need) != need) return -1;
    int block = has_field ? st->block : 0;
    int dx = st->g[0], dy = st->g[1], dx1 = two ? st->g[2] : 0, dy1 = two ? st->g[3] : 0;
    n = get_varint(h + at, avail - at, &u);
    if (n == 0) return 0;
    if (n < 0) return -1;
    at += (size_t)n;
    size_t len = u;
    /* A field's blocks split into halves: 8 to 128, even. */
    if (block && (block < 8 || block > 128 || (block & 1))) return -1;
    d->pos += at;

    const NvdrImage* ref = kind == NVDRV_INTRA ? NULL : &d->dpb[before].img;
    Slot field;      /* holds this frame's field until the frame is held */
    field.fvx = field.fvy = NULL; field.fd = NULL;
    field.img.pixels = NULL;
    field.sp_ok = 0;

    if (block) {
        /* The field has to arrive whole: without it there is no reference
         * to add the residual to, so a cut inside it ends the stream. */
        uint32_t fl32;
        int fk = get_varint(d->data + d->pos, d->size - d->pos < len ? d->size - d->pos : len, &fl32);
        if (fk == 0) return 0;
        if (fk < 0) return -1;
        size_t field_len = fl32;
        if (field_len > len - (size_t)fk || d->pos + (size_t)fk + field_len > d->size) return 0;
        Grid G;
        grid_init(&G, d->width, d->height, block);
        size_t nb = (size_t)G.nfx * G.nfy;
        /* On the half-size grid: vectors of both lists, then their
         * deviations from the models; the modes; which blocks split. */
        int16_t* v = (int16_t*)malloc(nb * 12 * sizeof(int16_t));
        int16_t* mv = v + 4 * nb;
        int16_t* tv = v + 8 * nb;      /* the temporal predictions, both lists */
        uint8_t* mode = (uint8_t*)malloc(nb * 4);
        uint8_t* split = mode + nb;
        uint8_t* tok = mode + 2 * nb;
        int rc = -1;
        const uint8_t* fp = d->data + d->pos + fk;
        size_t head = MODEL_BYTES * (!!(flags & FRAME_MODEL0) + !!(flags & FRAME_MODEL1));
        if (v && mode && field_len >= head) {
            Model m0 = { dx * 4, 0, 0, dy * 4, 0, 0 }, m1 = { dx1 * 4, 0, 0, dy1 * 4, 0, 0 };
            const uint8_t* mp = fp;
            if (flags & FRAME_MODEL0) { model_get(&m0, mp); mp += MODEL_BYTES; }
            if (flags & FRAME_MODEL1) model_get(&m1, mp);
            const Slot* ts = temporal_source(d->dpb, before, kind == NVDRV_BI ? after : -1);
            int dist0 = display - d->dpb[before].display, dist1 = after >= 0 ? display - d->dpb[after].display : 0;
            const uint8_t* t0ok = temporal_pred(&G, ts, dist0, tv, tv + nb, tok) ? tok : NULL;
            const uint8_t* t1ok = two && temporal_pred(&G, ts, dist1, tv + 2 * nb, tv + 3 * nb, tok + nb)
                                ? tok + nb : NULL;
            VfList l0 = { &G, &m0, v, v + nb, mv, mv + nb, NULL, NULL, tv, tv + nb, t0ok };
            VfList l1 = { &G, &m1, v + 2 * nb, v + 3 * nb, mv + 2 * nb, mv + 3 * nb, NULL, NULL,
                          tv + 2 * nb, tv + 3 * nb, t1ok };
            /* The prediction block by block from the references (mc.c),
             * not from their subpixel planes as the encoder makes it:
             * the same pixels, for a fraction of the work. */
            if (kind == NVDRV_PRED) {
                if (unpack_vfield(fp + head, field_len - head, &G, split, NULL, &l0, NULL, d->version >= 22) == 0) {
                    mc_predict_frame(d->dpb[before].img.pixels, NULL, d->pred.pixels, NULL, d->width, d->height,
                                     G.g, G.nfx, G.nfy, v, v + nb, NULL, NULL, NULL, (flags & FRAME_OBMC) != 0);
                    rc = 0;
                }
            } else if (unpack_vfield(fp + head, field_len - head, &G, split, mode, &l0, &l1, d->version >= 22) == 0) {
                mc_predict_frame(d->dpb[before].img.pixels, d->dpb[after].img.pixels, d->pred.pixels, d->err.pixels,
                                 d->width, d->height, G.g, G.nfx, G.nfy, v, v + nb, v + 2 * nb, v + 3 * nb, mode,
                                 (flags & FRAME_OBMC) != 0);
                rc = 0;
            }
        }
        /* The field as decoded, for the frames after this one. */
        if (rc == 0 && slot_store_field(&field, &G, two ? mode : NULL, v, v + nb,
                                        display - d->dpb[before].display, v + 2 * nb, v + 3 * nb,
                                        two ? display - d->dpb[after].display : 0) != 0) rc = -1;
        free(v); free(mode);
        if (rc != 0) return -1;
        ref = &d->pred;
        d->pos += (size_t)fk + field_len;
        len -= (size_t)fk + field_len;
    } else if (kind == NVDRV_PRED && (dx || dy)) {
        shift_into(ref, &d->pred, dx, dy);
        ref = &d->pred;
    }

    /* A cut file ends mid-frame. The still decoder reads as far as the
     * bytes reach, so the last frame is shown at whatever quality arrived
     * instead of being dropped. */
    size_t have = d->size - d->pos, declared = len;
    int partial = 0;
    if (len > have) { len = have; partial = 1; }
    if (len == 0) { slot_free(&field); return 0; }

    Slot* s = &d->dpb[d->ndpb];
    s->sp_ok = 0;
    s->fvx = field.fvx; s->fvy = field.fvy; s->fd = field.fd; s->fnfx = field.fnfx; s->fnfy = field.fnfy;
    if (alloc_image(&s->img, d->width, d->height) != 0) { slot_free(s); return -1; }
    /* A frame cut before its colour layer has no picture yet: the stream
     * ends there, it is not damaged. */
    NvdrContext* fctx = fc >= 0 ? d->ctx[fc] : NULL;
    if (kind == NVDRV_INTRA) {
        if (d->version < 21) for (int i = 0; i < 4; i++) nvdr_context_reset(d->ctx[i]);
        gops_add(&d->gops, display);
        if (d->version >= 22) { nvdr_context_prior(d->ictx, 1, SEQ_PRIOR_SEEN); fctx = d->ictx; }
    } else if (d->version >= 21) {
        int g = gop_of(&d->gops, display);
        if (d->ctx_gop[fc] != g) {
            if (d->version >= 22) nvdr_context_prior_table(d->ctx[fc], NVDRV_CLASS_PRIORS[fc], SEQ_PRIOR_SEEN);
            else nvdr_context_reset(d->ctx[fc]);
            d->ctx_gop[fc] = g;
        }
    }
    size_t clen = 0;
    int damaged = 0;
    uint8_t* cont = expand_container(d->data + d->pos, len, declared, st, d->width, d->height, &clen, &damaged);
    if (!cont) {
        slot_free(s);
        return partial && !damaged ? 0 : -1;
    }
    int rc = reconstruct(cont, clen, kind == NVDRV_INTRA ? NULL : ref, &s->img, fctx);
    free(cont);
    if (rc != 0) {
        slot_free(s);
        return partial ? 0 : -1;
    }
    s->display = display;
    s->kind = kind;
    s->partial = partial;
    d->ndpb++;
    d->pos += len;
    return 1;
}

int nvdrv_decode_next(NvdrvDecoder* d, NvdrImage* out, int* kind_out, int* partial_out) {
    if (partial_out) *partial_out = 0;
    for (;;) {
        for (int i = 0; i < d->ndpb; i++) {
            if (d->dpb[i].display != d->next_out) continue;
            memcpy(out->pixels, d->dpb[i].img.pixels, (size_t)d->width * d->height * 3);
            if (kind_out) *kind_out = d->dpb[i].kind;
            if (partial_out) *partial_out = d->dpb[i].partial;
            d->shown = d->next_out++;
            /* Every frame still to come is shown after this one, so it
             * predicts from this one or something later, or from the
             * anchor before the last (MORE REFERENCES). */
            int k = 0, keep[NVDRV_MAX_DPB];
            for (int j = 0; j < d->ndpb; j++) keep[j] = still_held(d->dpb, d->ndpb, j, d->shown);
            for (int j = 0; j < d->ndpb; j++) {
                if (!keep[j]) slot_free(&d->dpb[j]);
                else d->dpb[k++] = d->dpb[j];
            }
            d->ndpb = k;
            return 1;
        }
        if (!d->ended) {
            int rc = decode_one(d);
            if (rc < 0) return -1;
            if (rc == 0) d->ended = 1;
            continue;
        }
        /* The stream ended with frames missing (a cut file): skip to the
         * next one that did arrive. */
        int next = -1;
        for (int i = 0; i < d->ndpb; i++)
            if (d->dpb[i].display > d->next_out && (next < 0 || d->dpb[i].display < next))
                next = d->dpb[i].display;
        if (next < 0) return 0;
        d->next_out = next;
    }
}

int nvdrv_decode_display(const NvdrvDecoder* d) { return d->shown; }

void nvdrv_decode_close(NvdrvDecoder* d) {
    if (!d) return;
    free(d->data);
    for (int i = 0; i < d->ndpb; i++) slot_free(&d->dpb[i]);
    free(d->pred.pixels);
    free(d->err.pixels);
    for (int i = 0; i < 4; i++) nvdr_context_free(d->ctx[i]);
    nvdr_context_free(d->ictx);
    free(d);
}

/* ------------------------------------------------- one image from another */

/*
 * A predicted image outside any sequence: an album's photo coded against
 * the one before it. The same tools as a predicted frame — block motion in
 * quarter pixels, the residual as a v11 container with its colours
 * predicted as 128 and blocks that need nothing left alone — packed as
 *
 *   [block u8][global dx i16][global dy i16][field length u32][field][container]
 */
static int auto_block(int w, int h, int block) {
    if (block > 0 && block <= 128) return block;
    return (long)w * h >= 200000 ? 16 : 8;
}

int nvdrv_motion_find(const NvdrImage* ref, const NvdrImage* cur, const NvdrvConfig* cfg_in,
                      NvdrvMotion* m) {
    memset(m, 0, sizeof(*m));
    if (ref->width != cur->width || ref->height != cur->height) return -1;
    m->cfg = cfg_in ? *cfg_in : nvdrv_default_config();
    int w = cur->width, h = cur->height, block = auto_block(w, h, m->cfg.block);
    size_t npx = (size_t)w * h * 3;
    int nbx = (w + block - 1) / block, nby = (h + block - 1) / block;
    int rc = -1;
    int16_t* vx = (int16_t*)malloc((size_t)nbx * nby * sizeof(int16_t));
    int16_t* vy = (int16_t*)malloc((size_t)nbx * nby * sizeof(int16_t));
    int16_t* tx = (int16_t*)malloc((size_t)nbx * nby * sizeof(int16_t));
    int16_t* ty = (int16_t*)malloc((size_t)nbx * nby * sizeof(int16_t));
    NvdrImage pred = { NULL, w, h };
    Subpel sp;
    memset(&sp, 0, sizeof(sp));
    m->block = block;
    m->err.width = w; m->err.height = h;
    if (!vx || !vy || !tx || !ty || alloc_image(&pred, w, h) || alloc_image(&m->err, w, h)) goto done;

    find_shift(cur, ref, m->cfg.search, &m->dx, &m->dy);
    block_search(cur, ref, block, 1, m->dx, m->dy, vx, vy);
    if (subpel_build(&sp, ref) != 0) goto done;
    block_refine(cur, &sp, block, 127, vx, vy);
    /* An album's field is predicted from one translation, the global
     * vector, and carries no model. */
    for (int b = 0; b < nbx * nby; b++) { tx[b] = (int16_t)(m->dx * 4); ty[b] = (int16_t)(m->dy * 4); }
    int mvl = m->cfg.mv_lambda < 0 ? 16 : m->cfg.mv_lambda;
    if (mvl > 0) field_rd(cur, &sp, block, 127, tx, ty, mvl, vx, vy);
    block_predict(&sp, &pred, block, vx, vy);
    for (size_t i = 0; i < npx; i++)
        m->err.pixels[i] = (unsigned char)clamp255v((int)cur->pixels[i] - (int)pred.pixels[i] + 128);
    m->field = pack_field(vx, vy, tx, ty, nbx, nby, MV_ESC_ALBUM, &m->field_len);
    if (m->field) rc = 0;

done:
    subpel_free(&sp);
    free(vx); free(vy); free(tx); free(ty); free(pred.pixels);
    if (rc != 0) nvdrv_motion_free(m);
    return rc;
}

void nvdrv_motion_free(NvdrvMotion* m) {
    free(m->field); free(m->err.pixels);
    m->field = NULL; m->err.pixels = NULL;
}

int nvdrv_motion_encode(const NvdrvMotion* m, const NvdrImage* ref, int q, size_t limit,
                        uint8_t** out, size_t* out_len, NvdrImage* recon) {
    *out = NULL; *out_len = 0; recon->pixels = NULL;
    NvdrConfig fcfg = m->cfg.frame;
    fcfg.residual = 1;
    fcfg.deblock = 0;
    fcfg.band = 0;
    if (q > 0) fcfg.q = q;
    uint8_t* blob = NULL; size_t len = 0;
    if (nvdr_encode_mem(&blob, &len, &m->err, &fcfg, NULL) != 0) return -1;

    size_t total = 9 + m->field_len + len;
    if (total >= limit) { free(blob); return 1; }
    uint8_t* p = (uint8_t*)malloc(total);
    if (!p) { free(blob); return -1; }
    p[0] = (uint8_t)m->block;
    put_u16v(p + 1, (uint16_t)(int16_t)m->dx);
    put_u16v(p + 3, (uint16_t)(int16_t)m->dy);
    put_u32v(p + 5, (uint32_t)m->field_len);
    memcpy(p + 9, m->field, m->field_len);
    memcpy(p + 9 + m->field_len, blob, len);
    free(blob);

    /* What the decoder will show, from the bytes just written. */
    if (nvdrv_predict_decode(ref, p, total, recon, NULL) != 0) { free(p); return -1; }
    *out = p; *out_len = total;
    return 0;
}

int nvdrv_predict_encode(const NvdrImage* ref, const NvdrImage* cur, const NvdrvConfig* cfg_in,
                         uint8_t** out, size_t* out_len, NvdrImage* recon) {
    *out = NULL; *out_len = 0; recon->pixels = NULL;
    NvdrvMotion m;
    if (nvdrv_motion_find(ref, cur, cfg_in, &m) != 0) return -1;
    int rc = nvdrv_motion_encode(&m, ref, m.cfg.pred_q, (size_t)-1, out, out_len, recon);
    nvdrv_motion_free(&m);
    return rc == 0 ? 0 : -1;
}

int nvdrv_predict_decode(const NvdrImage* ref, const uint8_t* data, size_t len,
                         NvdrImage* out, int* partial_out) {
    out->pixels = NULL;
    if (partial_out) *partial_out = 0;
    if (len < 9) return -1;
    int w = ref->width, h = ref->height;
    int block = data[0];
    if (block < 4 || block > 128) return -1;
    int dx = (int16_t)get_u16v(data + 1), dy = (int16_t)get_u16v(data + 3);
    size_t field_len = get_u32v(data + 5);
    /* Without the whole field there is no reference to add a residual to. */
    if (field_len > len - 9) return -1;
    int nbx = (w + block - 1) / block, nby = (h + block - 1) / block;
    size_t npx = (size_t)w * h * 3;
    int rc = -1;
    int16_t* vx = (int16_t*)malloc((size_t)nbx * nby * sizeof(int16_t));
    int16_t* vy = (int16_t*)malloc((size_t)nbx * nby * sizeof(int16_t));
    int16_t* tx = (int16_t*)malloc((size_t)nbx * nby * sizeof(int16_t));
    int16_t* ty = (int16_t*)malloc((size_t)nbx * nby * sizeof(int16_t));
    NvdrImage pred = { NULL, w, h }, err = { NULL, w, h };
    Subpel sp;
    memset(&sp, 0, sizeof(sp));
    if (!vx || !vy || !tx || !ty || alloc_image(&pred, w, h) || alloc_image(&err, w, h)) goto done;
    for (int b = 0; b < nbx * nby; b++) { tx[b] = (int16_t)(dx * 4); ty[b] = (int16_t)(dy * 4); }
    if (unpack_field(data + 9, field_len, nbx, nby, tx, ty, MV_ESC_ALBUM, 127, vx, vy) != 0) goto done;
    if (subpel_build(&sp, ref) != 0) goto done;
    block_predict(&sp, &pred, block, vx, vy);
    if (reconstruct(data + 9 + field_len, len - 9 - field_len, NULL, &err, NULL) != 0) goto done;
    for (size_t i = 0; i < npx; i++)
        pred.pixels[i] = (unsigned char)clamp255v((int)err.pixels[i] - 128 + (int)pred.pixels[i]);
    *out = pred;
    pred.pixels = NULL;
    rc = 0;
done:
    subpel_free(&sp);
    free(vx); free(vy); free(tx); free(ty); free(pred.pixels); free(err.pixels);
    return rc;
}
