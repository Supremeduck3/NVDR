/* SPDX-License-Identifier: Apache-2.0 */
/* nvdr.c, part: the lossless container (version 21). */

/*
 * LOSSLESS (container v21)
 * ------------------------
 * A screenshot, a chart with antialiased text, an illustration: content
 * whose every pixel matters and that a transform codes badly, with more
 * colours than the palette (PALETTE in nvdr_palette.inc) takes. The
 * picture is sent exactly:
 *
 * - the colours are turned into YCoCg-R, which is reversible in integers
 *   and takes most of what the three channels share;
 * - each pixel, in raster order, first answers the palette's questions,
 *   "the same as the one to the left?", then if the one above differs
 *   "the same as that one?", then the top-right likewise, in contexts
 *   from which neighbours agree and whether the last pixel was a copy:
 *   on flat areas and repeated patterns that is a small fraction of a
 *   bit a pixel;
 * - otherwise it may start a copy, as LZ77 has them: "the next n pixels
 *   are the ones d pixels back", the distance either the last copy's
 *   again or new, both in Elias-gamma bits with contexts by length:
 *   repeated letters, icons and rows of a screen cost a few bytes a run
 *   (the encoder finds copies with a hash of three pixels, at most 48
 *   candidates deep, and takes the longest, a copy from far needing to
 *   be longer than one from near);
 * - otherwise it may be one of 256 colours seen lately, WebP's colour
 *   cache: every pixel goes into the slot its colour hashes to, and a
 *   hit costs the slot's number, eight bits down a tree of contexts;
 * - any other pixel is coded channel by channel as its difference from
 *   JPEG-LS's median edge predictor, min or max of left and top across
 *   an edge and left + top - top-left otherwise; zero or not, sign, a
 *   magnitude in unary then Exp-Golomb, each in contexts by the channel
 *   and by how busy the neighbourhood is.
 *
 * The container is the palette's: the 32-byte header, version 21, no
 * flags, the whole picture in layer 0. A cut file decodes the rows that
 * arrived and goes on with the prediction alone, no copies and no
 * differences, which carries flat areas and ramps on. The encoder takes
 * it when asked (NvdrConfig.lossless 2), or (1) when a picture looks
 * drawn, a fifth of its pixels or more the same as the one to their left,
 * and it costs less than the quadtree's bytes and error together.
 */
#define NVDR_VERSION_LOSSLESS 21
#define LL_ACT 8         /* activity classes */
#define LL_UNARY 14

#define LL_GAMMA 26
typedef struct { NvdrProb nb[LL_GAMMA], hi[LL_GAMMA][8]; } LlGamma;
typedef struct {
    NvdrProb eq_l[16], eq_t[16], eq_tr[16];
    NvdrProb copy[4], rep[2], hit[4], slot[256];
    LlGamma dist, len;
    /* by channel, activity, and for the colour channels how far off luma was */
    NvdrProb zero[3][LL_ACT][3], sign[3][LL_ACT][3], mag[3][LL_ACT][3][LL_UNARY], esc[3][24];
} LosslessModels;

static void ll_models_init(LosslessModels* m) {
    NvdrProb* p = (NvdrProb*)m;
    for (size_t i = 0; i < sizeof(*m) / sizeof(NvdrProb); i++) p[i] = NVDR_PROB_INIT;
}

static int ll_floor2(int v) { return v >= 0 ? v / 2 : -((-v + 1) / 2); }   /* v >> 1, portably */

static void ll_forward(const unsigned char* p, int* y, int* co, int* cg) {
    int r = p[0], g = p[1], b = p[2];
    *co = r - b;
    int t = b + ll_floor2(*co);
    *cg = g - t;
    *y = t + ll_floor2(*cg);
}

static void ll_inverse(int y, int co, int cg, unsigned char* p) {
    int t = y - ll_floor2(cg), g = cg + t, b = t - ll_floor2(co), r = b + co;
    p[0] = (unsigned char)clamp_u8(r); p[1] = (unsigned char)clamp_u8(g); p[2] = (unsigned char)clamp_u8(b);
}

static int ll_act(int a) {
    return a == 0 ? 0 : a <= 2 ? 1 : a <= 4 ? 2 : a <= 8 ? 3 : a <= 16 ? 4 : a <= 32 ? 5 : a <= 64 ? 6 : 7;
}

static int ll_med(int l, int t, int tl) {
    int mx = l > t ? l : t, mn = l < t ? l : t;
    return tl >= mx ? mn : tl <= mn ? mx : l + t - tl;
}

/* The neighbours of (x, y) in plane P (w wide), as the palette has them. */
static inline void ll_nb(const int* P, int w, int x, int y, int* l, int* t, int* tl, int* tr) {
    const int* row = P + (size_t)y * w;
    if (y == 0) { *l = x ? row[x - 1] : 0; *t = *tl = *tr = *l; return; }
    const int* up = row - w;
    *t = up[x];
    *l = x ? row[x - 1] : *t;
    *tl = x ? up[x - 1] : *t;
    *tr = x + 1 < w ? up[x + 1] : *t;
}

/* Which whole-pixel neighbours agree, and whether the last pixel was a copy. */
static inline int ll_ctx(int* const P[3], int w, int x, int y, int last_copy, int* sl, int* st, int* str) {
    int el = 1, et = 1, eltl = 1, ltr = 1, ttr = 1;
    for (int c = 0; c < 3; c++) {
        int l, t, tl, tr;
        ll_nb(P[c], w, x, y, &l, &t, &tl, &tr);
        el &= l == t; et &= t == tr; eltl &= l == tl; ltr &= tr == l; ttr &= tr == t;
    }
    *sl = 1; *st = !el; *str = !ltr && !ttr;
    return el | et << 1 | eltl << 2 | last_copy << 3;
}

/* v >= 1 in Elias-gamma bits: the length unary, the three bits after the
 * leading one in contexts by length, the rest as they are. */
static void ll_put_gamma(NvdrEncoder* enc, LlGamma* g, uint32_t v) {
    int nb = 0;
    while ((v >> nb) > 1) nb++;
    for (int i = 0; i < nb; i++) nvdr_enc_bit(enc, &g->nb[i], 1);
    if (nb < LL_GAMMA - 1) nvdr_enc_bit(enc, &g->nb[nb], 0);
    int top = nb < 3 ? nb : 3, node = 1;
    for (int i = 0; i < top; i++) {
        int b = (v >> (nb - 1 - i)) & 1;
        nvdr_enc_bit(enc, &g->hi[nb][node], b);
        node = 2 * node + b;
    }
    if (nb > top) nvdr_enc_direct(enc, v & ((1u << (nb - top)) - 1), nb - top);
}

static uint32_t ll_get_gamma(NvdrDecoder* dec, LlGamma* g) {
    int nb = 0;
    while (nb < LL_GAMMA - 1 && nvdr_dec_bit(dec, &g->nb[nb])) nb++;
    uint32_t v = 1;
    int top = nb < 3 ? nb : 3, node = 1;
    for (int i = 0; i < top; i++) {
        int b = nvdr_dec_bit(dec, &g->hi[nb][node]);
        v = 2 * v + (uint32_t)b;
        node = 2 * node + b;
    }
    if (nb > top) v = (v << (nb - top)) | nvdr_dec_direct(dec, nb - top);
    return v;
}

/* WebP's colour cache: a colour's slot, by a multiplicative hash. */
static inline int ll_slot(int y, int co, int cg) {
    uint32_t v = (uint32_t)(y & 1023) | (uint32_t)(co & 1023) << 10 | (uint32_t)(cg & 1023) << 20;
    return (int)((v * 0x1E35A7BDu) >> 24);
}

#define LL_HASH_BITS 18
#define LL_DEPTH 48
#define LL_MAXLEN 65535

static inline int ll_same(int* const P[3], size_t a, size_t b) {
    return P[0][a] == P[0][b] && P[1][a] == P[1][b] && P[2][a] == P[2][b];
}
static inline uint32_t ll_hash(int* const P[3], size_t i) {
    uint32_t h = 0;
    for (int k = 0; k < 3; k++)
        h = (h * 0x9E3779B1u) ^ (uint32_t)((P[0][i + k] & 1023) | (P[1][i + k] & 1023) << 10 | (P[2][i + k] & 1023) << 20);
    return (h * 0x9E3779B1u) >> (32 - LL_HASH_BITS);
}

/* A literal's contexts: how busy the neighbourhood is, its gradients and
 * how far the prediction was off left of and above it (CALIC's error
 * energy), and for colour how far off luma was at this pixel. */
static inline int ll_lit_ctx(const uint16_t* E, int w, int x, int y, int l, int t, int tl, int tr) {
    int e = 0;
    if (x) e += E[(size_t)y * w + x - 1];
    if (y) e += E[(size_t)(y - 1) * w + x];
    return ll_act(abs(l - tl) + abs(t - tl) + abs(tr - t) + 2 * e);
}
static inline int ll_luma_ctx(int ey) { ey = ey < 0 ? -ey : ey; return ey == 0 ? 0 : ey <= 3 ? 1 : 2; }

/* What ll_put_value() would cost, in bits, at the models as they stand. */
static double ll_value_bits(const LosslessModels* m, int c, int k0, int j, int e) {
    const NvdrProb *zero = &m->zero[c][k0][j], *sign = &m->sign[c][k0][j], *mag = m->mag[c][k0][j];
    double b = bitcost[e != 0][nvdr_prob(*zero)];
    if (!e) return b;
    b += bitcost[e < 0][nvdr_prob(*sign)];
    int a = (e < 0 ? -e : e) - 1;
    for (int i = 0; i < LL_UNARY; i++) {
        b += bitcost[a > i][nvdr_prob(mag[i])];
        if (a <= i) return b;
    }
    int nb = 0;
    while (((unsigned)(a - LL_UNARY) + 1) >> nb > 1) nb++;
    return b + 2 * nb + 1;
}

static void ll_put_value(NvdrEncoder* enc, LosslessModels* m, int c, int k0, int j, int e) {
    NvdrProb *zero = &m->zero[c][k0][j], *sign = &m->sign[c][k0][j], *mag = m->mag[c][k0][j];
    nvdr_enc_bit(enc, zero, e != 0);
    if (!e) return;
    nvdr_enc_bit(enc, sign, e < 0);
    int a = (e < 0 ? -e : e) - 1;
    for (int i = 0; i < LL_UNARY; i++) {
        nvdr_enc_bit(enc, &mag[i], a > i);
        if (a <= i) return;
    }
    unsigned r = (unsigned)(a - LL_UNARY) + 1;
    int nb = 0;
    while ((r >> nb) > 1) nb++;
    for (int i = 0; i < nb; i++) nvdr_enc_bit(enc, &m->esc[c][i < 23 ? i : 23], 1);
    nvdr_enc_bit(enc, &m->esc[c][nb < 23 ? nb : 23], 0);
    if (nb) nvdr_enc_direct(enc, r & ((1u << nb) - 1), nb);
}

static int ll_get_value(NvdrDecoder* dec, LosslessModels* m, int c, int k0, int j) {
    if (!nvdr_dec_bit(dec, &m->zero[c][k0][j])) return 0;
    int neg = nvdr_dec_bit(dec, &m->sign[c][k0][j]);
    int a = 0;
    for (; a < LL_UNARY; a++)
        if (!nvdr_dec_bit(dec, &m->mag[c][k0][j][a])) break;
    if (a == LL_UNARY) {
        int nb = 0;
        while (nb < 20 && nvdr_dec_bit(dec, &m->esc[c][nb < 23 ? nb : 23])) nb++;
        unsigned r = (1u << nb) | (nb ? nvdr_dec_direct(dec, nb) : 0);
        a = LL_UNARY + (int)(r - 1);
    }
    a += 1;
    return neg ? -a : a;
}

/* The lossless container of `img`; -1 only on no memory. */
/* `budget`, when not 0, is a container size it is no use reaching: the
 * encode gives up (returns -1) once its bytes get there, which on a
 * photograph is a few rows in (nvdr_encode_mem_ctx()). */
static int lossless_encode(const NvdrImage* img, uint8_t** out_buf, size_t* out_len, NvdrHeader* hdr_out,
                           size_t budget) {
    *out_buf = NULL; *out_len = 0;
    tables_init();    /* bitcost, for the colour cache's choice */
    int w = img->width, h = img->height;
    if (w <= 0 || h <= 0 || w > 65535 || h > 65535 || (size_t)w * h > NVDR_MAX_PIXELS) return -1;
    size_t n = (size_t)w * h;
    int* P[3] = { (int*)malloc(n * sizeof(int)), (int*)malloc(n * sizeof(int)), (int*)malloc(n * sizeof(int)) };
    LosslessModels* m = (LosslessModels*)malloc(sizeof(LosslessModels));
    uint16_t* E[3] = { (uint16_t*)calloc(n, 2), (uint16_t*)calloc(n, 2), (uint16_t*)calloc(n, 2) };
    if (!E[0] || !E[1] || !E[2]) { free(E[0]); free(E[1]); free(E[2]); free(P[0]); free(P[1]); free(P[2]); free(m); return -1; }
    NvdrEncoder enc;
    if (!P[0] || !P[1] || !P[2] || !m || nvdr_enc_init(&enc, n + 64) != 0) {
        free(P[0]); free(P[1]); free(P[2]); free(m); return -1;
    }
    for (size_t i = 0; i < n; i++) ll_forward(img->pixels + 3 * i, &P[0][i], &P[1][i], &P[2][i]);
    ll_models_init(m);
    uint32_t* head = (uint32_t*)calloc((size_t)1 << LL_HASH_BITS, sizeof(uint32_t));
    uint32_t* chain = (uint32_t*)malloc(n * sizeof(uint32_t));
    if (!head || !chain) { free(head); free(chain); free(P[0]); free(P[1]); free(P[2]); free(m); nvdr_enc_free(&enc); return -1; }
    size_t hashed = 0;    /* positions entered in the hash so far */
    int last_copy = 0, last_lz = 0;
    uint32_t last_d = 0;
    size_t run_end = 0;   /* inside a copy up to here */
    int32_t cache[256];
    for (int k = 0; k < 256; k++) cache[k] = -1;
    int over = 0;
    for (int y = 0; y < h && !over; y++, over = budget && NVDR_HEADER_SIZE + enc.count >= budget)
        for (int x = 0; x < w; x++) {
            size_t i = (size_t)y * w + x;
            if (i) cache[ll_slot(P[0][i - 1], P[1][i - 1], P[2][i - 1])] = (int32_t)(i - 1);
            for (; hashed + 3 <= n && hashed < i; hashed++) {
                uint32_t hv = ll_hash(P, hashed);
                chain[hashed] = head[hv]; head[hv] = (uint32_t)hashed + 1;
            }
            if (i < run_end) continue;
            int nl[3], nt[3], ntl[3], ntr[3];
            for (int c = 0; c < 3; c++) ll_nb(P[c], w, x, y, &nl[c], &nt[c], &ntl[c], &ntr[c]);
            int sl, st, str, k = ll_ctx(P, w, x, y, last_copy, &sl, &st, &str);
            int is_l = 1, is_t = 1, is_tr = 1;
            for (int c = 0; c < 3; c++) { is_l &= P[c][i] == nl[c]; is_t &= P[c][i] == nt[c]; is_tr &= P[c][i] == ntr[c]; }
            last_copy = 1;
            nvdr_enc_bit(&enc, &m->eq_l[k], !is_l);
            if (is_l) continue;
            if (st) { nvdr_enc_bit(&enc, &m->eq_t[k], !is_t); if (is_t) continue; }
            if (str) { nvdr_enc_bit(&enc, &m->eq_tr[k], !is_tr); if (is_tr) continue; }
            /* A copy: the longest run from earlier, the last distance first. */
            size_t best = 0; uint32_t bd = 0;
            size_t maxl = n - i < LL_MAXLEN ? n - i : LL_MAXLEN;
            if (last_d && last_d <= i) {
                size_t L = 0;
                while (L < maxl && ll_same(P, i + L, i + L - last_d)) L++;
                if (L >= 2) { best = L; bd = last_d; }
            }
            if (i + 3 <= n) {
                uint32_t cand = head[ll_hash(P, i)];
                for (int d = 0; cand && d < LL_DEPTH; d++, cand = chain[cand - 1]) {
                    size_t j = cand - 1, L = 0;
                    while (L < maxl && ll_same(P, i + L, j + L)) L++;
                    /* a new distance has to pay for itself: longer from afar */
                    size_t need = i - j <= (size_t)2 * w ? 3 : i - j <= (size_t)64 * w ? 4 : 6;
                    if (L >= need && L > best + 1) { best = L; bd = (uint32_t)(i - j); }
                }
            }
            int cc = last_lz * 2 + (k & 1);
            nvdr_enc_bit(&enc, &m->copy[cc], best > 0);
            if (best) {
                nvdr_enc_bit(&enc, &m->rep[last_lz], bd != last_d);
                if (bd != last_d) ll_put_gamma(&enc, &m->dist, bd);
                ll_put_gamma(&enc, &m->len, (uint32_t)best - 1);
                last_d = bd; last_lz = 1; run_end = i + best;
                continue;
            }
            last_copy = 0; last_lz = 0;
            {
                int sl2 = ll_slot(P[0][i], P[1][i], P[2][i]);
                int hit = cache[sl2] >= 0 && ll_same(P, (size_t)cache[sl2], i);
                if (hit) {
                    /* the slot only where it is cheaper than the differences */
                    double bh = bitcost[1][nvdr_prob(m->hit[k & 3])], bl = bitcost[0][nvdr_prob(m->hit[k & 3])];
                    for (int b = 7, node = 1; b >= 0; b--) { int bit = (sl2 >> b) & 1; bh += bitcost[bit][nvdr_prob(m->slot[node])]; node = 2 * node + bit; }
                    int ey0 = 0;
                    for (int c = 0; c < 3; c++) {
                        int e = P[c][i] - ll_med(nl[c], nt[c], ntl[c]);
                        bl += ll_value_bits(m, c, ll_lit_ctx(E[c], w, x, y, nl[c], nt[c], ntl[c], ntr[c]), c ? ll_luma_ctx(ey0) : 0, e);
                        if (!c) ey0 = e;
                    }
                    hit = bh < bl;
                }
                nvdr_enc_bit(&enc, &m->hit[k & 3], hit);
                if (hit) {
                    int node = 1;
                    for (int b = 7; b >= 0; b--) { int bit = (sl2 >> b) & 1; nvdr_enc_bit(&enc, &m->slot[node], bit); node = 2 * node + bit; }
                    continue;
                }
            }
            int ey = 0;
            for (int c = 0; c < 3; c++) {
                int a = ll_lit_ctx(E[c], w, x, y, nl[c], nt[c], ntl[c], ntr[c]);
                int e = P[c][i] - ll_med(nl[c], nt[c], ntl[c]);
                ll_put_value(&enc, m, c, a, c ? ll_luma_ctx(ey) : 0, e);
                if (!c) ey = e;
                E[c][i] = (uint16_t)(e < 0 ? (-e > 1000 ? 1000 : -e) : (e > 1000 ? 1000 : e));
            }
        }
    free(head); free(chain);
    free(E[0]); free(E[1]); free(E[2]);
    free(P[0]); free(P[1]); free(P[2]); free(m);
    if (over || nvdr_enc_finish(&enc) != 0) { nvdr_enc_free(&enc); return -1; }
    uint8_t* buf = (uint8_t*)malloc(NVDR_HEADER_SIZE + enc.count);
    if (!buf) { nvdr_enc_free(&enc); return -1; }
    memset(buf, 0, NVDR_HEADER_SIZE);
    memcpy(buf, NVDR_MAGIC, 4);
    buf[4] = NVDR_VERSION_LOSSLESS;
    put_u16(buf + 6, (uint32_t)w); put_u16(buf + 8, (uint32_t)h);
    buf[10] = NVDR_MAX_BLOCK; buf[11] = NVDR_MIN_BLOCK;
    put_u16(buf + 12, 1); put_u16(buf + 14, 1);
    put_u32(buf + 16, (uint32_t)enc.count);
    memcpy(buf + NVDR_HEADER_SIZE, enc.bytes, enc.count);
    if (hdr_out) {
        memset(hdr_out, 0, sizeof(*hdr_out));
        hdr_out->version = NVDR_VERSION_LOSSLESS;
        hdr_out->width = (uint16_t)w; hdr_out->height = (uint16_t)h;
        hdr_out->max_block = NVDR_MAX_BLOCK; hdr_out->min_block = NVDR_MIN_BLOCK;
        hdr_out->q_luma = hdr_out->q_chroma = 1;
        hdr_out->stored_bytes[0] = (uint32_t)enc.count;
    }
    *out_buf = buf; *out_len = NVDR_HEADER_SIZE + enc.count;
    nvdr_enc_free(&enc);
    return 0;
}

/* Decodes the `avail` readable bytes of layer 0 into `out`. */
static int lossless_decode(const uint8_t* body, size_t avail, const NvdrHeader* h, NvdrImage* out,
                           NvdrDecodeInfo* info) {
    out->pixels = NULL; out->width = out->height = 0;
    int w = h->width, hh = h->height;
    size_t n = (size_t)w * hh, have = avail < h->stored_bytes[0] ? avail : h->stored_bytes[0];
    int* P[3] = { (int*)malloc(n * sizeof(int)), (int*)malloc(n * sizeof(int)), (int*)malloc(n * sizeof(int)) };
    LosslessModels* m = (LosslessModels*)malloc(sizeof(LosslessModels));
    unsigned char* px = (unsigned char*)malloc(n * 3);
    uint16_t* E[3] = { (uint16_t*)calloc(n, 2), (uint16_t*)calloc(n, 2), (uint16_t*)calloc(n, 2) };
    if (!P[0] || !P[1] || !P[2] || !m || !px || !E[0] || !E[1] || !E[2]) {
        free(P[0]); free(P[1]); free(P[2]); free(m); free(px); free(E[0]); free(E[1]); free(E[2]); return -1;
    }
    ll_models_init(m);
    NvdrDecoder dec;
    nvdr_dec_init(&dec, body, have);
    int last_copy = 0, rows = 0, fill = 0, last_lz = 0;
    uint32_t last_d = 0;
    size_t run_end = 0, run_d = 0;
    int32_t cache[256];
    for (int k = 0; k < 256; k++) cache[k] = -1;
    for (int y = 0; y < hh; y++) {
        for (int x = 0; x < w; x++) {
            size_t i = (size_t)y * w + x;
            if (i && !fill) cache[ll_slot(P[0][i - 1], P[1][i - 1], P[2][i - 1])] = (int32_t)(i - 1);
            if (!fill && i < run_end) { for (int c = 0; c < 3; c++) P[c][i] = P[c][i - run_d]; continue; }
            int nl[3], nt[3], ntl[3], ntr[3];
            for (int c = 0; c < 3; c++) ll_nb(P[c], w, x, y, &nl[c], &nt[c], &ntl[c], &ntr[c]);
            if (fill) {
                /* past the bytes that arrived: the prediction alone */
                for (int c = 0; c < 3; c++) P[c][i] = ll_med(nl[c], nt[c], ntl[c]);
                continue;
            }
            int sl, st, str, k = ll_ctx(P, w, x, y, last_copy, &sl, &st, &str);
            const int* src = NULL;
            last_copy = 1;
            if (!nvdr_dec_bit(&dec, &m->eq_l[k])) src = nl;
            else if (st && !nvdr_dec_bit(&dec, &m->eq_t[k])) src = nt;
            else if (str && !nvdr_dec_bit(&dec, &m->eq_tr[k])) src = ntr;
            if (src) { for (int c = 0; c < 3; c++) P[c][i] = src[c]; continue; }
            if (nvdr_dec_bit(&dec, &m->copy[last_lz * 2 + (k & 1)])) {
                uint32_t d = last_d;
                if (nvdr_dec_bit(&dec, &m->rep[last_lz])) d = ll_get_gamma(&dec, &m->dist);
                uint32_t len = ll_get_gamma(&dec, &m->len) + 1;
                /* a copy from before the picture, or past its end: damage */
                if (!d || d > i || len > n - i) { fill = 1; y--; break; }
                last_d = d; last_lz = 1;
                run_d = d; run_end = i + len;
                for (int c = 0; c < 3; c++) P[c][i] = P[c][i - d];
                continue;
            }
            last_copy = 0; last_lz = 0;
            if (nvdr_dec_bit(&dec, &m->hit[k & 3])) {
                int node = 1;
                for (int b = 0; b < 8; b++) node = 2 * node + nvdr_dec_bit(&dec, &m->slot[node]);
                int32_t at = cache[node - 256];
                /* a slot never filled: damage */
                if (at < 0) { fill = 1; y--; break; }
                for (int c = 0; c < 3; c++) P[c][i] = P[c][at];
                continue;
            }
            int ey = 0;
            for (int c = 0; c < 3; c++) {
                int a = ll_lit_ctx(E[c], w, x, y, nl[c], nt[c], ntl[c], ntr[c]);
                int e = ll_get_value(&dec, m, c, a, c ? ll_luma_ctx(ey) : 0);
                if (!c) ey = e;
                E[c][i] = (uint16_t)(e < 0 ? (-e > 1000 ? 1000 : -e) : (e > 1000 ? 1000 : e));
                int v = ll_med(nl[c], nt[c], ntl[c]) + e;
                /* a damaged stream can leave the channels' range */
                P[c][i] = v < -512 ? -512 : v > 512 ? 512 : v;
            }
        }
        if (!fill) {
            /* A row read past the bytes that arrived is not trusted: it
             * and the rows after it are predicted again from the last
             * whole one. */
            if (dec.overrun) { fill = 1; y--; continue; }
            rows = y + 1;
        }
    }
    for (size_t i = 0; i < n; i++) ll_inverse(P[0][i], P[1][i], P[2][i], px + 3 * i);
    free(P[0]); free(P[1]); free(P[2]); free(m); free(E[0]); free(E[1]); free(E[2]);
    out->pixels = px; out->width = w; out->height = hh;
    if (info) {
        int whole = rows == hh;
        info->tiles = 1;
        info->layers_present = whole ? NVDR_LAYERS : 1;
        for (int k = 0; k < NVDR_LAYERS; k++) info->tiles_complete[k] = whole;
    }
    return 0;
}
