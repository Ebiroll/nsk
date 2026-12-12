/*
 * santa_rknn: santa (skeleton.c, pose.h) with the pose model computed on the
 * NPU by Rockchip's RKNN runtime, where santa computes it on the CPU with
 * user/nn. The same camera, the same PoseNet (converted to a .rknn file),
 * the same decoder and the same hat: what differs is the part of pose.h
 * between the "---- RKNN ----" lines, and the time the model takes. An
 * example of inference with the RKNN API in a program that does something;
 * the smallest one is rknn_demo.c. See docs/RKNN.md.
 */
#ifdef __USAGE
%C - santa on the NPU: a Father Christmas hat on everybody the camera sees, the model run by Rockchip's RKNN runtime

runio %C [--model <file.rknn>] [--cores <n>] [--frames <n>] [--threshold <percent>] [--points <percent>]
   [--skeleton] [--text] [--cols <n>] [--camera <address>] [--port <n>] [--file <picture>]
    --model       PoseNet as a .rknn file (default /sd/rknn/posenet.rknn; docs/RKNN.md says how it is made)
    --cores       NPU cores to compute on, 1 to 3 (default 3)
    --frames      stop after this many pictures (default: run until "slay santa_rknn")
    --threshold   the people the model is at least this sure of (default 25)
    --points      a hat needs both eyes, each at least this sure (default 40)
    --skeleton    draw the boxes and skeletons as well
    --text        no picture, only the lines of text
    --cols        width of the picture in the terminal, in characters (default 64)
    --show        draw at most this many pictures a second (default 4; 0: all of them)
    --camera, --port   where the camera driver serves pictures (default 127.0.0.1, 5151)
    --file        one picture from a file instead: 640 x 480 raw, 8 bit grey or YUY2
Needs the NPU's driver for the runtime in place of devrocket: "slay devrocket", "runio devrknpu",
and the runtime's files in /sd/rknn. Start the camera driver first, as for santa ("use santa").
At the end it prints the time for a picture and for the model, to compare with santa's.
#endif
#define PROGRAM "santa_rknn"
#define HATS 1
#define POSE_RKNN 1
#include "skeleton.c"
