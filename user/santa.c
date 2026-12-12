/*
 * santa: skeleton (skeleton.c) with a red hat on every head it finds, and
 * no skeletons unless asked. For December.
 */
#ifdef __USAGE
%C - a Father Christmas hat on everybody in the pictures of a USB camera, shown in the terminal

%C [--model <file.tflite>] [--frames <n>] [--threshold <percent>] [--points <percent>] [--skeleton]
   [--text] [--threads <n>] [--cols <n>] [--camera <address>] [--port <n>] [--file <picture>]
    --model       the pose model (default /sd/posenet.tflite: PoseNet; or an Ultralytics pose model)
    --frames      stop after this many pictures (default: run until "slay santa")
    --threshold   the people the model is at least this sure of (default 25)
    --points      a hat needs both eyes, each at least this sure (default 40)
    --skeleton    draw the boxes and skeletons as well
    --text        no picture, only the lines of text
    --threads     compute in this many threads (default 4, one for each core)
    --cols        width of the picture in the terminal, in characters (default 64)
    --show        draw at most this many pictures a second (default 4; 0: all of them)
    --camera, --port   where the camera driver serves pictures (default 127.0.0.1, 5151)
    --file        one picture from a file instead: 640 x 480 raw, 8 bit grey or YUY2
Start the camera driver first: runio /proc/boot/devusb 0xfc880000 6  (see "use devusb").
The picture needs a terminal with the kitty graphics protocol (kitty, Ghostty, WezTerm).
#endif
#define PROGRAM "santa"
#define HATS 1
#include "skeleton.c"
