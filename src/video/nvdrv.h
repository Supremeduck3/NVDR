/* SPDX-License-Identifier: Apache-2.0 */
/*
 * NVDRV — a sequence of NVDR frames.
 *
 * The still format already says "this level is a delta on the one before
 * it". A sequence says the same thing along time: frame N is a delta on
 * what the decoder is holding after frame N-1. Every frame is an ordinary
 * NVDR container; a predicted frame's has NVDR_FLAG_INTER and is decoded
 * against its motion-compensated prediction, each leaf taking the
 * prediction's pixels or predicting itself from its neighbours. (It used
 * to be the prediction error, biased to the middle of the range; an
 * album's predicted photo still is.)
 *
 * WHY NOT COPY
 * ------------
 * The obvious design is to mark regions that have not changed and copy
 * them. Measured, that is worth almost nothing: between two *identical*
 * frames only 38% of the area can be copied, because the reference is the
 * previous frame decoded, and at the rates this codec runs at that
 * reconstruction already differs from the source by more than the
 * tolerance across most of the picture. Under a 3 px pan it falls to 0.5%.
 * Coding the residual instead is worth 65 to 70%.
 *
 * MOTION IS NOT OPTIONAL
 * ----------------------
 * A co-located reference is worth 7% once the camera moves at all. One
 * global translation, the crudest model there is, takes the same sequence
 * to 61% and raises quality by 0.97 dB. Per-block vectors would do better
 * and are not here yet.
 *
 * WHAT THE RECONSTRUCTION LOOP IS FOR
 * -----------------------------------
 * The encoder predicts from its own decoded output, never from the source
 * frame, because that is all the decoder will have. Getting this wrong is
 * how a codec drifts: the two sides diverge a little per frame until the
 * picture is wrong. Measured over an eight-frame chain there is no drift —
 * quality climbs 1.89 dB while cost per frame falls to a fifth, because
 * each residual adds detail on top of what the last one left. A shot that
 * holds still gets better and cheaper the longer it runs.
 *
 * TRUNCATION, ON BOTH AXES
 * ------------------------
 * Frames are self-delimiting and carry no index. The last frame in a cut
 * file is handed to the still decoder as-is, which decodes as far as its
 * bytes reach. Frames are stored in coding order, each group's anchor
 * before the B frames shown ahead of it, so a prefix of the file is the
 * movie up to the last whole group, then the next anchor (possibly
 * partial) and whichever of that group's B frames arrived; the player
 * skips over the ones that did not.
 *
 * B FRAMES
 * --------
 * Every eighth frame by default is an anchor (an I or P frame); the seven
 * between are B frames, coded after it, halfway first, and predicted per
 * block from the nearest decoded frame before, the nearest after, or the
 * mean of both. See "B frames" in doc/NOTEBOOK.md.
 */
#ifndef NVDRV_H
#define NVDRV_H

#include "nvdr.h"

#define NVDRV_MAGIC        "NVDV"
/* 22: every group of pictures starts each class of frame, the intra
 * frame and the motion field from trained models (PRIORS in nvdrv.c);
 * 21 started them from even odds. */
#define NVDRV_VERSION      22
#define NVDRV_HEADER_SIZE  24
#define NVDRV_FRAME_HEADER 20   /* bytes after the header the fuzzer aims at; a frame header is 3 to 30 */

/*
 * SOUND
 * -----
 * A sequence's sound is somebody else's codec, carried whole after the
 * last frame: a file a browser's <audio> plays (Opus in WebM, AAC in
 * MP4), cut to the length of the frames.
 *
 *   [0xFF]  no frame header starts with it: where the frames end
 *   "NVAU"
 *   [mime length u8][mime type, ASCII]   "audio/webm", "audio/mp4"...
 *   [length u32 LE][the file]
 *
 * A decoder stops at the mark; a player hands the file to the platform
 * and keeps it in step with the frames it shows. A file cut short has
 * its frames first and loses the sound, which is the last thing in it.
 * Encoders before this one wrote none, and decoders before this one
 * report damage after the last frame of a file that has one.
 */
#define NVDRV_SOUND_MARK  0xff
#define NVDRV_SOUND_MAGIC "NVAU"

#define NVDRV_INTRA 0   /* the frame on its own */
#define NVDRV_PRED  1   /* the error against the frame before it */
#define NVDRV_BI    2   /* the error against the frames before and after it */
#define NVDRV_PRED2 3   /* the error against the two anchors before it */

/* The longest vector a sequence's field holds, in quarter pixels (96 px):
 * an anchor eight frames from its reference under a brisk pan. */
#define NVDRV_MV_MAX   384
/* Most B frames between two anchors, and so the most decoded frames a
 * decoder holds at once (both anchors, the frames between, and the one
 * last shown). */
#define NVDRV_MAX_B    15
#define NVDRV_MAX_DPB  (NVDRV_MAX_B + 4)   /* and the anchor before the last, see MORE REFERENCES */
#define NVDRV_MAX_LOOKAHEAD 32
#define NVDRV_MAX_TF   7

typedef struct {
    NvdrConfig frame;      /* how each frame's container is built */
    /*
     * Force an intra frame every N, so the stream can be joined partway
     * and a decode error cannot poison the rest of the movie. 0 means only
     * frame 0 is intra, which is smaller and unseekable.
     */
    int   gop;
    /*
     * Half-width of the global motion search, in pixels. 0 pins the
     * reference in place, which measured worthless under a 3 px pan.
     */
    int   search;
    /*
     * Mean absolute prediction error, in levels, above which a frame is
     * coded intra even if the GOP does not ask for it. The bias to 128
     * clips anything past +/-127, so a scene cut has to be caught rather
     * than coded badly.
     */
    float intra_threshold;
    /*
     * Block size for per-block motion, in pixels. 0 keeps one global
     * vector per frame. A block's vector is searched around the global one
     * and around zero, and sent as a delta against the global one, so a
     * shot with nothing moving against the camera costs almost nothing
     * extra for having it on.
     */
    int   block;
    /* Quantiser step for predicted frames; zero means 1.2 times the intra
     * frames' `frame.q`. */
    int   pred_q;
    /* What one bit of motion field is worth in sum of absolute differences
     * over a block, when the encoder chooses between a block's own vector
     * and the one its neighbours predict. 0 keeps the search's choice; -1
     * (the default) chooses by block size, 24 for 32 and up, 16 below. */
    int   mv_lambda;
    /* B frames between two anchors (I or P frames), 0 to NVDRV_MAX_B. The
     * anchor is coded first, then the frame halfway between the two
     * anchors, then the halves of each half: every B frame is predicted
     * from the nearest decoded frames on either side, per block from the
     * one before, the one after, or the mean of both. 0 codes every frame
     * as a P frame. */
    int   bframes;
    /* How much coarser each level of B frames is than the P frames: level
     * l (1 halfway, 2 the quarters, ...) takes pred_q * (1 + b_q_step * l). */
    float b_q_step;
    /* Frames the encoder looks ahead of each intra frame, 0 to
     * NVDRV_MAX_LOOKAHEAD, to measure how much of it the frames after will
     * reuse (see "Looking ahead" in nvdrv.c). */
    int   lookahead;
    /* How strongly that reuse refines the intra frame's step: x264's
     * macroblock-tree strength, in sixths of a doubling per doubling of
     * reuse. 0 codes the intra frame at `frame.q` whatever follows it. */
    float tpl_strength;
    /* The temporal filter (see "Filtering the anchors" in nvdrv.c): source
     * frames on each side, 0 to NVDRV_MAX_TF, blended into each anchor
     * before it is coded, and how far a match may differ from it, in units
     * of the frame's measured noise, before it stops counting. 0 turns
     * it off. */
    int   tf_radius;
    float tf_strength;
    /* B frames filtered too, by level: 1 the frame halfway between two
     * anchors, which the frames either side are predicted from. */
    int   tf_levels;
    /* Anchors a P frame may predict from, 1 or 2 (see MORE REFERENCES in
     * nvdrv.c); with 2 each P frame is coded both ways and the cheaper
     * kept. */
    int   refs;
    /* With refs 2, choose between a P frame's one anchor and two from
     * their predictions (squared error, and the field's bits) and code
     * only the one chosen, instead of coding the frame both ways: see
     * code_frame(). */
    int   refs_estimate;
    int   fps;             /* carried in the header, informational */
    /* A stretch of a longer sequence, coded on its own so that stretches
     * can be coded side by side (STRETCHES in nvdrv.c): the display
     * numbers of the intra frames it starts and ends with, multiples of
     * `gop`; 0 for the start and for the end of the sequence. */
    int   from, to;
} NvdrvConfig;

NvdrvConfig nvdrv_default_config(void);

/* ------------------------------------------------------------- encoder */

/*
 * Streaming, because a movie does not fit in memory. Frames go in one at
 * a time in display order; the encoder holds up to `bframes` of them
 * until the next anchor arrives, and writes frames in the order they are
 * coded.
 */
typedef struct NvdrvEncoder NvdrvEncoder;

/* What one coded frame cost, reported as it is written. */
typedef struct {
    int    display;        /* the frame's position in the movie */
    int    kind;           /* NVDRV_INTRA, _PRED or _BI */
    int    level;          /* 0 for an anchor, 1.. for B frames */
    int    q;              /* the container's quantiser step */
    size_t bytes;          /* frame header included */
    size_t field_bytes;    /* of which the motion field */
    int    dx, dy;         /* global vector toward the frame before */
    /* 0 for the intra frame a stretch starts with, which it codes and does
     * not write (STRETCHES in nvdrv.c); a hash of the frame's container,
     * the same for the same picture coded the same way. */
    int    written;
    uint32_t check;
} NvdrvFrameReport;
typedef void (*NvdrvReportFn)(void* user, const NvdrvFrameReport* r);

int  nvdrv_encode_open(NvdrvEncoder** out, const char* path,
                       int width, int height, const NvdrvConfig* cfg);
void nvdrv_encode_set_report(NvdrvEncoder* enc, NvdrvReportFn fn, void* user);
/* Returns 0 on success. The frame is copied; it may be coded now or when a
 * later frame, or the close, completes its group. */
int  nvdrv_encode_frame(NvdrvEncoder* enc, const NvdrImage* frame);
/* Codes whatever is still held, and finishes the file. */
int  nvdrv_encode_close(NvdrvEncoder* enc);
/* The source frames the stretch `cfg` names (from, to) reads, at this
 * size: nvdrv_encode_frame takes them in order from display *first
 * through *last, -1 meaning to the end of the sequence. -1 when from and
 * to are not a stretch. */
int  nvdrv_stretch_span(const NvdrvConfig* cfg, int width, int height, int* first, int* last);

/* ------------------------------------------------------------- decoder */

typedef struct {
    int width, height;
    int frame_count;     /* what the header claims; a cut file has fewer */
    int fps, gop;
} NvdrvInfo;

typedef struct NvdrvDecoder NvdrvDecoder;

int  nvdrv_decode_open(NvdrvDecoder** out, const char* path, NvdrvInfo* info);
/* The same from bytes in memory: `data` (malloc'd, `size` bytes) becomes
 * the decoder's, freed by nvdrv_decode_close(), or here on failure. What
 * the browser's decoder opens (web/wasm/api.c). */
int  nvdrv_decode_open_mem(NvdrvDecoder** out, uint8_t* data, size_t size, NvdrvInfo* info);

/*
 * Render the next frame, in display order, into `out`, which the caller
 * allocates at width*height*3. Returns 1 when a frame was produced, 0 at
 * the end of the stream, -1 on a container that does not make sense.
 *
 * A partial frame at the end of a cut file still produces a picture, at
 * whatever quality its bytes paid for. Frames a cut file never delivered
 * are skipped: the movie jumps over them rather than ending there.
 */
int  nvdrv_decode_next(NvdrvDecoder* dec, NvdrImage* out,
                       int* kind_out, int* partial_out);
/* The display number of the frame nvdrv_decode_next() last produced. */
int  nvdrv_decode_display(const NvdrvDecoder* dec);
void nvdrv_decode_close(NvdrvDecoder* dec);

/* ------------------------------------------------- one image from another */

/*
 * One image predicted from another of the same size, outside a sequence:
 * what an album uses for a photo that repeats the one before it. `recon`
 * (allocated) is what the decoder will show. `cfg->pred_q` > 0 sets the
 * residual's step, otherwise `cfg->frame.q`.
 */
int nvdrv_predict_encode(const NvdrImage* ref, const NvdrImage* cur, const NvdrvConfig* cfg,
                         uint8_t** out, size_t* out_len, NvdrImage* recon);

/*
 * The same in two steps, for an encoder that codes one prediction at
 * several steps: the motion search, which does not depend on the step and
 * is half the work, once; then the residual at any step. The residual
 * step returns 1, with nothing allocated, as soon as the payload is known
 * to reach `limit` bytes, before decoding it back.
 */
typedef struct {
    NvdrvConfig cfg;
    int         block, dx, dy;
    uint8_t*    field;       /* the packed motion field */
    size_t      field_len;
    NvdrImage   err;         /* current - prediction + 128 */
} NvdrvMotion;

int  nvdrv_motion_find(const NvdrImage* ref, const NvdrImage* cur, const NvdrvConfig* cfg,
                       NvdrvMotion* m);
int  nvdrv_motion_encode(const NvdrvMotion* m, const NvdrImage* ref, int q, size_t limit,
                         uint8_t** out, size_t* out_len, NvdrImage* recon);
void nvdrv_motion_free(NvdrvMotion* m);
int nvdrv_predict_decode(const NvdrImage* ref, const uint8_t* data, size_t len,
                         NvdrImage* out, int* partial);

#endif /* NVDRV_H */
