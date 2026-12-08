/*
 * A test pattern, encoded as H.264 (baseline, Annex B) with minih264.
 *
 * The picture, drawn straight into YUV 4:2:0:
 *   top two thirds   75% colour bars: white yellow cyan green magenta red blue
 *   bottom third     dark grey, a white box that sweeps across and back
 *                    every two seconds, and the frame number in large digits
 * so a viewer can see at a glance that colours, motion and timing are right.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "minih264e.h"
#include "video.h"

static struct {
    int w, h, fps, frame_bytes;
    uint8_t *y, *u, *v;
    H264E_persist_t *enc;
    H264E_scratch_t *scratch;
    uint32_t n;                         /* frames made */
} V;

struct yuv { uint8_t y, u, v; };

/* BT.601, limited range (what a decoder assumes without other signalling) */
static struct yuv rgb(int r, int g, int b)
{
    struct yuv c;
    c.y = (uint8_t)(16 + ((66 * r + 129 * g + 25 * b + 128) >> 8));
    c.u = (uint8_t)(128 + ((-38 * r - 74 * g + 112 * b + 128) >> 8));
    c.v = (uint8_t)(128 + ((112 * r - 94 * g - 18 * b + 128) >> 8));
    return c;
}

/* A rectangle; x, y, w, h even, so the chroma lines up */
static void fill(int x, int y, int w, int h, struct yuv c)
{
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > V.w) w = V.w - x;
    if (y + h > V.h) h = V.h - y;
    if (w <= 0 || h <= 0)
        return;
    for (int j = 0; j < h; j++)
        memset(V.y + (y + j) * V.w + x, c.y, (size_t)w);
    for (int j = 0; j < h / 2; j++) {
        memset(V.u + (y / 2 + j) * (V.w / 2) + x / 2, c.u, (size_t)w / 2);
        memset(V.v + (y / 2 + j) * (V.w / 2) + x / 2, c.v, (size_t)w / 2);
    }
}

/* Digits 3 wide and 5 high, one row per 3 bits */
static const uint16_t digit[10] = {
    0x7B6F, 0x2C97, 0x73E7, 0x73CF, 0x5BC9, 0x79CF, 0x79EF, 0x7249, 0x7BEF, 0x7BCF,
};

static void number(int x, int y, int px, uint32_t value, int places, struct yuv c)
{
    for (int i = places - 1; i >= 0; i--, value /= 10) {
        uint16_t g = digit[value % 10];
        int dx = x + i * 4 * px;
        for (int row = 0; row < 5; row++)
            for (int col = 0; col < 3; col++)
                if (g & (1 << (14 - row * 3 - col)))
                    fill(dx + col * px, y + row * px, px, px, c);
    }
}

static void draw(uint32_t n)
{
    static const uint8_t bars[7][3] = {
        { 191, 191, 191 }, { 191, 191, 0 }, { 0, 191, 191 }, { 0, 191, 0 },
        { 191, 0, 191 }, { 191, 0, 0 }, { 0, 0, 191 },
    };
    int top = (V.h * 2 / 3) & ~1;
    for (int i = 0; i < 7; i++) {
        int x0 = (V.w * i / 7) & ~1, x1 = (V.w * (i + 1) / 7) & ~1;
        fill(x0, 0, x1 - x0, top, rgb(bars[i][0], bars[i][1], bars[i][2]));
    }
    fill(0, top, V.w, V.h - top, rgb(40, 40, 40));

    /* the box: across and back every 2 s, whatever the frame rate */
    int box = (V.h - top) / 3 & ~1;
    int period = V.fps * 2, t = (int)(n % (uint32_t)period);
    int travel = V.w - box;
    int x = (t < period / 2 ? travel * t / (period / 2) : travel * (period - t) / (period / 2)) & ~1;
    fill(x, top + 4, box, box, rgb(235, 235, 235));

    /* the frame number, under the box */
    int px = ((V.h - top - box - 12) / 5) & ~1;
    if (px >= 2)
        number(8, top + box + 8, px, n, 6, rgb(235, 235, 0));
}

int video_init(int w, int h, int fps, int kbps)
{
    H264E_create_param_t par = { 0 };
    int persist_size, scratch_size;
    V.w = w;
    V.h = h;
    V.fps = fps;
    V.frame_bytes = kbps * 1000 / 8 / fps;
    par.width = w;
    par.height = h;
    par.gop = fps * 2;                  /* a key frame every 2 s, for late joiners */
    par.max_long_term_reference_frames = 0;
    par.const_input_flag = 0;           /* we draw every frame anew */
    par.enableNEON = 1;
    par.temporal_denoise_flag = 0;
    par.vbv_size_bytes = 0;
    if (H264E_sizeof(&par, &persist_size, &scratch_size) != H264E_STATUS_SUCCESS)
        return -1;
    V.enc = malloc((size_t)persist_size);
    V.scratch = malloc((size_t)scratch_size);
    V.y = malloc((size_t)(w * h * 3 / 2));
    if (!V.enc || !V.scratch || !V.y)
        return -1;
    V.u = V.y + w * h;
    V.v = V.u + w * h / 4;
    if (H264E_init(V.enc, &par) != H264E_STATUS_SUCCESS)
        return -1;
    printf("webrtc: video %dx%d at %d frames/s, %d kbit/s (encoder needs %d KiB)\n", w, h, fps, kbps,
           (persist_size + scratch_size + w * h * 3 / 2) / 1024);
    return 0;
}

const uint8_t *video_next(int *size, int key)
{
    H264E_run_param_t run = { 0 };
    H264E_io_yuv_t yuv;
    unsigned char *coded;
    draw(V.n++);
    run.frame_type = key ? H264E_FRAME_TYPE_KEY : H264E_FRAME_TYPE_DEFAULT;
    run.encode_speed = 8;               /* 0 best .. 10 fastest */
    run.desired_frame_bytes = V.frame_bytes;
    run.qp_min = 10;
    run.qp_max = 45;
    yuv.yuv[0] = V.y;
    yuv.yuv[1] = V.u;
    yuv.yuv[2] = V.v;
    yuv.stride[0] = V.w;
    yuv.stride[1] = V.w / 2;
    yuv.stride[2] = V.w / 2;
    if (H264E_encode(V.enc, V.scratch, &run, &yuv, &coded, size) != H264E_STATUS_SUCCESS)
        return 0;
    return coded;
}
