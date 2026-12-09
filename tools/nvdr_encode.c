/* SPDX-License-Identifier: Apache-2.0 */
/*
 * nvdr_encode — build a v10 container and report what each layer costs
 * and buys.
 *
 * The report is read back from the file the way a consumer would see it,
 * not taken from the encoder's own state: layer 0 alone, then both.
 */
#include "nvdr.h"
#include "extras.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void usage(const char* argv0) {
    fprintf(stderr,
        "usage: %s <image> <out.nvdr> [options]\n"
        "  --q N            quantiser step, the quality knob (default 24;\n"
        "                   smaller is better and larger)\n"
        "  --chroma-q F     chroma step relative to luma (default 1.0)\n"
        "  --deadzone F     0..0.5, how readily small coefficients round to\n"
        "                   zero (default 0.1)\n"
        "  --lambda F       rate-distortion slope, times q^2 (default 0.12)\n"
        "  --max-block N    largest leaf, 4..32 (default 32)\n"
        "  --min-block N    smallest leaf, 4..max (default 4)\n"
        "  --no-deblock     leave the seams between leaves unfiltered\n"
        "  --no-restore     send no restoration filter\n"
        "  --band N         0..32, where texture splits between its low and high\n"
        "                   layers (default 8; 0 keeps it in one layer)\n"
        "  --chroma M       auto (default), 420 or 444: colour at half resolution\n"
        "                   each way or whole; auto halves it unless that costs\n"
        "                   more than it saves (graphics, hard colour edges)\n"
        "  --grain M        off (default), auto or on: take the sensor noise out,\n"
        "                   code the clean picture, and have the decoder lay the\n"
        "                   same kind of grain back (auto: only if noisy)\n"
        "  --quiet          write the file and skip the per-layer report, which\n"
        "                   decodes it three times\n"
        "  --directional    predict each leaf along a direction from its decoded\n"
        "                   neighbours; smaller, but not progressive (one texture\n"
        "                   layer, decoded together with the colours)\n"
        "  --no-adaptive-tx with --directional, keep every leaf on the DCT\n"
        "                   instead of choosing its transform per leaf\n"
        "  --no-halves      with --directional, never cut a node in two\n"
        "  --slices N       a restart point every N rows of tiles (32 px each): a lost\n"
        "                   packet then costs only the rest of its slice, and slices\n"
        "                   are encoded side by side, one per core (auto, the\n"
        "                   default: about sixteen slices by the picture's height,\n"
        "                   about 2x faster and 1%% larger; 0 for none)\n"
        "  --effort N       with --directional, how hard the leaves' modes and\n"
        "                   transform types are searched: 2 (the default) prunes\n"
        "                   where it costs nothing, 2.4x faster than 3, which tries\n"
        "                   everything (2 is 0.3 to 1%% smaller by SSIMULACRA2 and\n"
        "                   Butteraugli, 2%% bigger by PSNR); 1 cuts deeper, 1.4 to\n"
        "                   1.7x faster than 2, at up to 4 points of SSIMULACRA2\n"
        "  --fast           with --directional, also try the other transform types\n"
        "                   only on the two cheapest modes of a leaf\n"
        "  --tx-modes N     the same with N modes (0, the default: all of them)\n"
        "  --no-extras      leave out the source's transparency and colour profile,\n"
        "                   which otherwise go after the layers\n"
        "  --lossless       code the picture exactly (container 21, or the palette's\n"
        "                   when smaller); by default a picture that looks drawn is\n"
        "                   when that costs less than coding it with losses\n"
        "  --no-lossless    never code it exactly but by the palette\n"
        "  --no-palette     never code the picture as its colours and an index per\n"
        "                   pixel (container 20), which a picture of 256 colours or\n"
        "                   fewer otherwise is when that is smaller\n"
        "  --tune T         perceptual (the default): spend the bytes where the eye\n"
        "                   sees them, --aq 0.6 --hf 2 --fq 8 --xyb, with the step\n"
        "                   at 13/16 of q so a q gives about psnr's bytes (about 25%%\n"
        "                   fewer bytes for the same SSIMULACRA2 or Butteraugli,\n"
        "                   more for the same PSNR); psnr: --no-aq --hf 0 --fq 0\n"
        "                   --no-xyb, the best PSNR\n"
        "  --aq S           adaptive quantisation: coarser steps where the picture is\n"
        "                   busy and the eye misses the error, finer where it is\n"
        "                   smooth, S sixths of a doubling per doubling of a tile's\n"
        "                   variance (0 or --no-aq: the same step everywhere)\n"
        "  --hf K           weigh the error of fine detail by 1 / (1 + K f^2), f its\n"
        "                   frequency from 0 to 1 each way, so it goes first (0: all\n"
        "                   frequencies alike)\n"
        "  --fq L[,C]       steps that grow with frequency, 1 + L/4 f^2 times the\n"
        "                   leaf's for luma (C for colour, L if not given), 0 to 15:\n"
        "                   container 22, which decoders before it cannot read\n"
        "                   (0: flat steps, container 19)\n"
        "  --xyb            code the planes in XYB, JPEG XL's colour space, not\n"
        "                   YCbCr: the eye's cones, cube-rooted (container 22)\n"
        "  --no-xyb         YCbCr\n"
        "  --no-priors      start the models from even odds, as before container 18,\n"
        "                   instead of from the built-in priors (up to 3%% bigger)\n"
        "  --no-rdoq        round texture levels with the dead zone instead of\n"
        "                   choosing them by rate-distortion\n"
        "  --tile-q-test    give every tile a step offset from a fixed pattern,\n"
        "                   to exercise the decoders' per-tile steps\n",
        argv0);
}

static const char* layer_name(int k) { return k == 0 ? "COR" : k == 1 ? "TEX-BAIXA" : "TEX-ALTA"; }

int main(int argc, char** argv) {
    if (argc < 3) { usage(argv[0]); return 2; }
    const char* in_path  = argv[1];
    const char* out_path = argv[2];
    NvdrConfig cfg = nvdr_default_config();
    cfg.priors = 1;
    cfg.slices = NVDR_SLICES_AUTO;   /* one slice per core: see doc/NOTEBOOK.md, "Encoding video faster" */
    cfg.palette = 1;
    cfg.lossless = NVDR_LOSSLESS_AUTO;
    cfg.aq = NVDR_AQ_DEFAULT;   /* see doc/NOTEBOOK.md, "Perceptual quality" */
    cfg.hf_weight = NVDR_HF_DEFAULT;
    cfg.fq_luma = cfg.fq_chroma = NVDR_FQ_DEFAULT;
    cfg.xyb = 1;
    int quiet = 0, tile_q_test = 0, no_extras = 0;

    for (int i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "--q") && i + 1 < argc) cfg.q = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--chroma-q") && i + 1 < argc) cfg.chroma_q = (float)atof(argv[++i]);
        else if (!strcmp(argv[i], "--deadzone") && i + 1 < argc) cfg.deadzone = (float)atof(argv[++i]);
        else if (!strcmp(argv[i], "--lambda") && i + 1 < argc) cfg.lambda_k = (float)atof(argv[++i]);
        else if (!strcmp(argv[i], "--max-block") && i + 1 < argc) cfg.max_block = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--min-block") && i + 1 < argc) cfg.min_block = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--no-deblock")) cfg.deblock = 0;
        else if (!strcmp(argv[i], "--no-restore")) cfg.restore = 0;
        else if (!strcmp(argv[i], "--band") && i + 1 < argc) cfg.band = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--quiet")) quiet = 1;
        else if (!strcmp(argv[i], "--tile-q-test")) tile_q_test = 1;
        else if (!strcmp(argv[i], "--aq") && i + 1 < argc) cfg.aq = (float)atof(argv[++i]);
        else if (!strcmp(argv[i], "--no-aq")) cfg.aq = 0;
        else if (!strcmp(argv[i], "--hf") && i + 1 < argc) cfg.hf_weight = (float)atof(argv[++i]);
        else if (!strcmp(argv[i], "--xyb")) cfg.xyb = 1;
        else if (!strcmp(argv[i], "--no-xyb")) cfg.xyb = 0;
        else if (!strcmp(argv[i], "--fq") && i + 1 < argc) {
            const char* v = argv[++i];
            cfg.fq_luma = cfg.fq_chroma = atoi(v);
            const char* comma = strchr(v, ',');
            if (comma) cfg.fq_chroma = atoi(comma + 1);
        }
        else if (!strcmp(argv[i], "--tune") && i + 1 < argc) {
            const char* v = argv[++i];
            if (!strcmp(v, "psnr")) { cfg.aq = 0; cfg.hf_weight = 0; cfg.fq_luma = cfg.fq_chroma = 0; cfg.xyb = 0; }
            else if (!strcmp(v, "perceptual")) {
                cfg.aq = NVDR_AQ_DEFAULT; cfg.hf_weight = NVDR_HF_DEFAULT;
                cfg.fq_luma = cfg.fq_chroma = NVDR_FQ_DEFAULT; cfg.xyb = 1;
            }
            else { fprintf(stderr, "--tune takes psnr or perceptual\n"); return 2; }
        }
        else if (!strcmp(argv[i], "--no-rdoq")) cfg.rdoq = 0;
        else if (!strcmp(argv[i], "--no-priors")) cfg.priors = 0;
        else if (!strcmp(argv[i], "--no-palette")) cfg.palette = 0;
        else if (!strcmp(argv[i], "--lossless")) cfg.lossless = NVDR_LOSSLESS_ON;
        else if (!strcmp(argv[i], "--no-lossless")) cfg.lossless = 0;
        else if (!strcmp(argv[i], "--no-extras")) no_extras = 1;
        else if (!strcmp(argv[i], "--directional")) cfg.directional = 1;
        else if (!strcmp(argv[i], "--no-adaptive-tx")) cfg.adaptive_tx = 0;
        else if (!strcmp(argv[i], "--no-halves")) cfg.halves = 0;
        else if (!strcmp(argv[i], "--fast")) { cfg.tx_modes = 2; cfg.fast_rank = 1; }
        else if (!strcmp(argv[i], "--effort") && i + 1 < argc) cfg.effort = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--slices") && i + 1 < argc) {
            const char* v = argv[++i];
            cfg.slices = !strcmp(v, "auto") ? NVDR_SLICES_AUTO : atoi(v);
        }
        else if (!strcmp(argv[i], "--tx-modes") && i + 1 < argc) cfg.tx_modes = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--grain") && i + 1 < argc) {
            const char* v = argv[++i];
            if (!strcmp(v, "off")) cfg.grain = NVDR_GRAIN_OFF;
            else if (!strcmp(v, "auto")) cfg.grain = NVDR_GRAIN_AUTO;
            else if (!strcmp(v, "on")) cfg.grain = NVDR_GRAIN_ON;
            else { fprintf(stderr, "--grain takes off, auto or on\n"); return 2; }
        }
        else if (!strcmp(argv[i], "--chroma") && i + 1 < argc) {
            const char* v = argv[++i];
            if (!strcmp(v, "420")) cfg.chroma420 = NVDR_CHROMA_420;
            else if (!strcmp(v, "444")) cfg.chroma420 = NVDR_CHROMA_444;
            else if (!strcmp(v, "auto")) cfg.chroma420 = NVDR_CHROMA_AUTO;
            else { fprintf(stderr, "--chroma takes auto, 420 or 444\n"); return 2; }
        }
        else { fprintf(stderr, "unknown option '%s'\n", argv[i]); usage(argv[0]); return 2; }
    }

    NvdrImage source;
    /* With its transparency and its colour profile, when it has them:
     * they go after the layers (extras.h). */
    uint8_t* alpha = NULL;
    if (nvdr_image_load_alpha(&source, &alpha, in_path) != 0) {
        fprintf(stderr, "cannot read image '%s'\n", in_path);
        return 1;
    }
    size_t icc_len = 0;
    uint8_t* icc = no_extras ? NULL : nvdr_icc_read(in_path, &icc_len);
    if (no_extras) { free(alpha); alpha = NULL; }
    if (source.width > 65535 || source.height > 65535) {
        fprintf(stderr, "image exceeds the 65535px the container addresses\n");
        nvdr_image_free(&source);
        return 1;
    }

    /* Offsets from -12 to 12 in a pattern that changes every tile, so the
     * steps, the deblocking and the differences between tiles are all
     * exercised. */
    int8_t* tq = NULL;
    if (tile_q_test) {
        int tile = cfg.max_block;
        size_t tiles = (size_t)((source.width + tile - 1) / tile) * ((source.height + tile - 1) / tile);
        tq = (int8_t*)malloc(tiles);
        if (!tq) { nvdr_image_free(&source); return 1; }
        for (size_t t = 0; t < tiles; t++) tq[t] = (int8_t)((int)((t * 7) % 25) - 12);
        cfg.tile_q = tq;
    }

    NvdrHeader hdr;
    uint8_t* buf = NULL;
    size_t len = 0, picture = 0;
    int enc_rc = nvdr_encode_mem(&buf, &len, &source, &cfg, &hdr);
    picture = len;
    if (enc_rc == 0 && alpha) {
        NvdrConfig acfg = cfg;
        acfg.tile_q = NULL;
        enc_rc = nvdr_alpha_append(&buf, &len, alpha, source.width, source.height, &acfg);
    }
    size_t with_alpha = len;
    if (enc_rc == 0 && icc) enc_rc = nvdr_extra_append(&buf, &len, NVDR_EXTRA_ICC, icc, icc_len);
    if (enc_rc == 0) {
        FILE* f = fopen(out_path, "wb");
        enc_rc = f && fwrite(buf, 1, len, f) == len ? 0 : -1;
        if (f && fclose(f) != 0) enc_rc = -1;
    }
    free(buf);
    free(alpha);
    free(icc);
    free(tq);
    if (enc_rc != 0) {
        fprintf(stderr, "encode failed\n");
        nvdr_image_free(&source);
        return 1;
    }

    /* The report decodes the file once per layer: whoever only wants the
     * file skips it. */
    if (quiet) { nvdr_image_free(&source); return 0; }

    printf("%s  %dx%d  q %d/%d  blocks %d..%d  colour %s", in_path, source.width, source.height,
           hdr.q_luma, hdr.q_chroma, hdr.min_block, hdr.max_block,
           (hdr.flags & NVDR_FLAG_CHROMA420) ? "4:2:0" : "4:4:4");
    if (hdr.flags & NVDR_FLAG_DEBLOCK) printf("  deblock %d/%d", hdr.deblock[0], hdr.deblock[1]);
    printf("\n");
    if (with_alpha > picture) printf("  alpha: %zu bytes after the layers\n", with_alpha - picture);
    if (len > with_alpha) printf("  colour profile: %zu bytes after the layers\n", len - with_alpha);
    if (hdr.flags & NVDR_FLAG_GRAIN) {
        printf("  grain: kernel %d, colour %d/%d, luma sigma x8", hdr.grain.kernel, hdr.grain.cb, hdr.grain.cr);
        for (int k = 0; k < NVDR_GRAIN_POINTS; k++) printf(" %d", hdr.grain.sigma[k]);
        printf("\n");
    }
    printf("  layer       stored  cumulative     PSNR\n");
    /* One decode per layer, independent of each other: side by side. */
    double psnr[NVDR_LAYERS];
    int failed = 0;
    #pragma omp parallel for reduction(|:failed)
    for (int k = 0; k < NVDR_LAYERS; k++) {
        NvdrImage shown;
        if (nvdr_decode_file(out_path, k, &shown, NULL, NULL) != 0) { failed = 1; continue; }
        psnr[k] = nvdr_psnr(&source, &shown);
        nvdr_image_free(&shown);
    }
    if (failed) {
        fprintf(stderr, "wrote a container that does not read back\n");
        nvdr_image_free(&source);
        return 1;
    }
    size_t cumulative = NVDR_HEADER_SIZE + hdr.grain_len + hdr.restore_len;
    for (int k = 0; k < NVDR_LAYERS; k++) {
        cumulative += hdr.stored_bytes[k];
        printf("  %-8s %10u  %10zu   %6.2f dB\n", layer_name(k), hdr.stored_bytes[k],
               cumulative, psnr[k]);
    }
    printf("  leaves 4/8/16/32: %u/%u/%u/%u, %u with texture\n",
           hdr.leaves[0], hdr.leaves[1], hdr.leaves[2], hdr.leaves[3], hdr.textured);
    double planes = hdr.plane_bits[0] + hdr.plane_bits[1] + hdr.plane_bits[2];
    if (planes > 0)
        printf("  planes Y/Cb/Cr: %.1f%%/%.1f%%/%.1f%% of the leaves' bits\n",
               100 * hdr.plane_bits[0] / planes, 100 * hdr.plane_bits[1] / planes,
               100 * hdr.plane_bits[2] / planes);

    nvdr_image_free(&source);
    return 0;
}
