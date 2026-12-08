/* The test pattern video: user/webrtc/video.c */
#pragma once
#include <stdint.h>

/* w and h multiples of 16. 0, or -1 when out of memory. */
int video_init(int w, int h, int fps, int kbps);

/* The next frame as H.264 Annex B (start codes, SPS and PPS before each key
   frame); key: make it a key frame. Valid until the next call. */
const uint8_t *video_next(int *size, int key);
