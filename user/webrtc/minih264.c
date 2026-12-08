/* The H.264 encoder: lieff/minih264 (CC0), fetched by tools/fetch-webrtc.sh.
   On arm64 it uses NEON. No threads of its own (H264E_MAX_THREADS 0). */
#define H264E_MAX_THREADS 0
#define H264E_SVC_API 0
#define MINIH264_IMPLEMENTATION
#include "minih264e.h"
