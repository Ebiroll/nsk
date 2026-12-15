/*
 * radar_presence: is somebody there? Acconeer's presence detector on an
 * A121 radar sensor, as a picture that updates in place in a terminal with
 * the kitty graphics protocol.
 *
 *   runio radar_presence [end of range in cm] [seconds]    (default 250 and 60)
 *
 * The detector gives a verdict for each frame, 5 a second, from two scores:
 * "fast" (changes between the 16 sweeps of one frame: a hand, a step) and
 * "slow" (changes from frame to frame: somebody sitting still and
 * breathing). Presence is either score over its threshold (1.4 and 1.0),
 * and the detector holds it for a while after the slow score falls. It
 * also gives the distance where it sees the most movement.
 *
 * The picture: the verdict in large letters with the distance, and the
 * last minute of the fast score, the slow score and the distance, each
 * against time with its threshold. Where radar_motion asks "where is the
 * nearest thing that moves", this one asks "is the room empty".
 * Needs "start spi" and Acconeer's library (a121.mk, docs/A121.md).
 */
#ifdef __USAGE
%C - Acconeer A121 radar: is somebody there, with a live picture of the last minute (kitty terminal)

runio %C [end of range in cm] [seconds]     (default 250 and 60; 50 to 700 cm)
Needs "start spi". Stop it early with slay.
#endif
#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <nsk.h>

#define CANVAS_W 640
#define CANVAS_H 360
#include "canvas.h"

#include "acc_definitions_a121.h"
#include "acc_detector_presence.h"
#include "acc_hal_definitions_a121.h"
#include "acc_hal_integration_a121.h"
#include "acc_integration.h"
#include "acc_rss_a121.h"
#include "acc_sensor.h"

#define SENSOR_ID   1u
#define TIMEOUT_MS  2000u
#define FRAME_RATE  5.0f
#define INTRA_THR   1.4f
#define INTER_THR   1.0f
#define HISTORY     300             /* a minute of frames */
#define SHOW_MS     450             /* a picture is 0.9 MB of terminal data: two a second */

static struct { float fast, slow, dist; bool there; } hist[HISTORY];    /* newest last */
static int nhist;

static bool calibrate(acc_sensor_t *sensor, acc_cal_result_t *cal, void *buffer, uint32_t size)
{
    bool ok = false, done = false;
    /* after a failed frame the sensor needs more than the usual 2 ms off before it takes a calibration: seen as
     * "calibration step 1 failed" and "not ready for running a new program" on the first tries */
    for (int i = 0; !ok && i < 6; i++) {
        acc_hal_integration_sensor_disable(SENSOR_ID);
        acc_integration_sleep_ms(i ? 20 : 0);
        acc_hal_integration_sensor_enable(SENSOR_ID);
        acc_integration_sleep_ms(i ? 20 : 0);
        do {
            ok = acc_sensor_calibrate(sensor, &done, cal, buffer, size);
            if (ok && !done)
                ok = acc_hal_integration_wait_for_sensor_interrupt(SENSOR_ID, TIMEOUT_MS);
        } while (ok && !done);
    }
    if (ok) {
        acc_hal_integration_sensor_disable(SENSOR_ID);
        acc_hal_integration_sensor_enable(SENSOR_ID);
    }
    return ok;
}

/* One strip: a value against time, the newest on the right; over the threshold in colour. */
static void strip(int top, int bottom, const char *name, int which, float full, float threshold, const uint8_t *c)
{
    char t[48];
    const int L = 56, R = W - 16;
    rect(L, top, R - L, bottom - top, FAINT);
    rect(L, bottom, R - L, 1, GREY);
    text(L, top - 11, name, 1, c);
    snprintf(t, sizeof(t), which == 2 ? "%.1f m" : "%.1f", (double)full);
    text(L - 8 * (int)strlen(t) - 4, top, t, 1, GREY);
    text(L - 12, bottom - 8, "0", 1, GREY);
    if (threshold > 0) {
        const int y = bottom - (int)(threshold / full * (float)(bottom - top));
        rect(L, y, R - L, 1, INK);
    }
    int px0 = -1, py0 = 0;
    for (int i = 0; i < nhist; i++) {
        const int x = R - 2 - (nhist - 1 - i) * (R - L - 2) / HISTORY;
        const float v = which == 0 ? hist[i].fast : which == 1 ? hist[i].slow : hist[i].dist;
        if (which == 2) {
            if (hist[i].there)
                rect(x, bottom - (int)(fminf(v, full) / full * (float)(bottom - top)) - 1, 2, 3, c);
            continue;
        }
        const int y = bottom - (int)(fminf(v, full) / full * (float)(bottom - top));
        if (px0 >= 0)
            line(px0, py0, x, y - 1, v > threshold ? c : GREY);
        px0 = x;
        py0 = y - 1;
    }
}

static void draw(const acc_detector_presence_result_t *r, float end_m, uint32_t there_frames, uint32_t frames)
{
    char t[96];
    rect(0, 0, W, H, BG);
    if (r->presence_detected)
        snprintf(t, sizeof(t), "SOMEBODY at %.2f m", (double)r->presence_distance);
    else
        snprintf(t, sizeof(t), "nobody");
    rect(16, 8, 28, 28, r->presence_detected ? RED : FAINT);
    text(56, 10, t, 3, r->presence_detected ? RED : GREY);
    strip(64, 124, "fast movement (hand, step); line: threshold 1.4", 0, 4 * INTRA_THR, INTRA_THR, BLUE);
    strip(148, 208, "slow movement (breathing); line: threshold 1.0", 1, 4 * INTER_THR, INTER_THR, ORANGE);
    strip(232, 304, "distance to the movement, while somebody is there", 2, end_m, 0, RED);
    text(56, 310, "a minute ago", 1, GREY);
    text(W - 16 - 8 * 3, 310, "now", 1, GREY);
    snprintf(t, sizeof(t), "fast %.2f  slow %.2f   somebody there %u %% of the time", (double)r->intra_presence_score,
             (double)r->inter_presence_score, frames ? (unsigned)(100 * there_frames / frames) : 0);
    text(56, 332, t, 1, INK);
    send_picture();
}

int a121_app_main(int argc, char *argv[]);
int a121_app_main(int argc, char *argv[])
{
    (void)argc;
    (void)argv;
    long end_cm = __nsk_arg[0] > 27 ? __nsk_arg[0] : 250, seconds = __nsk_arg[0] > 27 && __nsk_arg[1] > 0 ? __nsk_arg[1] : 60;
    if (end_cm < 50) end_cm = 50;
    if (end_cm > 700) end_cm = 700;

    acc_rss_set_log_level(ACC_LOG_LEVEL_ERROR);
    if (!acc_rss_hal_register(acc_hal_rss_integration_get_implementation()))
        return EXIT_FAILURE;
    acc_detector_presence_config_t *config = acc_detector_presence_config_create();
    if (!config)
        return EXIT_FAILURE;
    acc_detector_presence_config_start_set(config, end_cm <= 100 ? 0.06f : 0.15f);
    acc_detector_presence_config_end_set(config, (float)end_cm / 100);
    acc_detector_presence_config_automatic_subsweeps_set(config, false);      /* one sweep, evenly spaced distances */
    acc_detector_presence_config_auto_profile_set(config, true);
    acc_detector_presence_config_auto_step_length_set(config, true);
    acc_detector_presence_config_signal_quality_set(config, end_cm <= 100 ? 30.0f : 20.0f);
    acc_detector_presence_config_inter_frame_idle_state_set(config, ACC_CONFIG_IDLE_STATE_DEEP_SLEEP);
    acc_detector_presence_config_sweeps_per_frame_set(config, 16);
    acc_detector_presence_config_frame_rate_set(config, FRAME_RATE);
    /* this program starts each frame, 5 a second: with the sensor's own timer, a frame that begins while a picture
     * is being written to a slow terminal ends in "interrupt already cleared" */
    acc_detector_presence_config_frame_rate_app_driven_set(config, true);
    acc_detector_presence_config_reset_filters_on_prepare_set(config, true);
    acc_detector_presence_config_intra_detection_set(config, true);
    acc_detector_presence_config_intra_detection_threshold_set(config, INTRA_THR);
    acc_detector_presence_config_intra_frame_time_const_set(config, 0.15f);
    acc_detector_presence_config_intra_output_time_const_set(config, 0.3f);
    acc_detector_presence_config_inter_detection_set(config, true);
    acc_detector_presence_config_inter_detection_threshold_set(config, INTER_THR);
    acc_detector_presence_config_inter_frame_deviation_time_const_set(config, 0.5f);
    acc_detector_presence_config_inter_frame_fast_cutoff_set(config, FRAME_RATE / 2);
    acc_detector_presence_config_inter_frame_slow_cutoff_set(config, 0.20f);
    acc_detector_presence_config_inter_output_time_const_set(config, 2.0f);
    acc_detector_presence_config_inter_frame_presence_timeout_set(config, 3);

    acc_detector_presence_metadata_t meta;
    acc_detector_presence_handle_t *handle = acc_detector_presence_create(config, &meta);
    uint32_t size = 0;
    void *buffer = handle && acc_detector_presence_get_buffer_size(handle, &size) ? acc_integration_mem_alloc(size) : 0;
    if (!buffer) {
        printf("radar_presence: the detector did not take the configuration\n");
        return EXIT_FAILURE;
    }
    acc_hal_integration_sensor_supply_on(SENSOR_ID);
    acc_hal_integration_sensor_enable(SENSOR_ID);
    acc_sensor_t *sensor = acc_sensor_create(SENSOR_ID);
    acc_cal_result_t cal;
    if (!sensor || !calibrate(sensor, &cal, buffer, size) ||
        !acc_detector_presence_prepare(handle, config, sensor, &cal, buffer, size)) {
        printf("radar_presence: no sensor, or it did not take the calibration (start spi? wiring: spiprobe)\n");
        return EXIT_FAILURE;
    }

    const uint32_t t0 = acc_integration_get_time();
    uint32_t shown = 0, frames = 0, moving = 0, delayed = 0, failed = 0, next = 0, gap = SHOW_MS;
    bool last = false;
    uint32_t arrivals = 0;
    printf("\033[2J");
    for (;;) {
        acc_detector_presence_result_t r;
        const uint32_t before = acc_integration_get_time() - t0;
        if (before < next)
            acc_integration_sleep_ms(next - before);
        next = (before > next ? before : next) + (uint32_t)(1000 / FRAME_RATE);
        if (!acc_sensor_measure(sensor) || !acc_hal_integration_wait_for_sensor_interrupt(SENSOR_ID, TIMEOUT_MS) ||
            !acc_sensor_read(sensor, buffer, size) || !acc_detector_presence_process(handle, buffer, &r)) {
            /* start over, a few times: the sensor and the program can get out of step */
            if (++failed > 20 || !calibrate(sensor, &cal, buffer, size) ||
                !acc_detector_presence_prepare(handle, config, sensor, &cal, buffer, size)) {
                printf("radar_presence: the measurement failed\n");
                return EXIT_FAILURE;
            }
            continue;
        }
        if (r.processing_result.calibration_needed) {
            if (!calibrate(sensor, &cal, buffer, size) || !acc_detector_presence_prepare(handle, config, sensor, &cal, buffer, size))
                return EXIT_FAILURE;
            continue;
        }
        frames++;
        delayed += r.processing_result.frame_delayed;
        if (r.presence_detected) {
            moving++;
            arrivals += !last && frames > 1;
        }
        if (nhist == HISTORY)
            memmove(hist, hist + 1, sizeof(hist[0]) * (size_t)--nhist);
        hist[nhist].fast = r.intra_presence_score;
        hist[nhist].slow = r.inter_presence_score;
        hist[nhist].dist = r.presence_distance;
        hist[nhist++].there = r.presence_detected;

        const uint32_t now = acc_integration_get_time() - t0;
        const bool end = now >= (uint32_t)seconds * 1000;
        const bool changed = r.presence_detected != last;
        last = r.presence_detected;
        if (end || frames == 1 || now - shown >= gap || changed) {
            shown = now;
            printf("\033[H");
            draw(&r, meta.end_m, moving, frames);
            printf("radar_presence: %.2f to %.2f m, %" PRIu32 " s of %ld\033[K\n\033[J", (double)meta.start_m, (double)meta.end_m,
                   now / 1000, seconds);
        }
        /* a slow terminal (ssh, a long way) takes the picture slowly, and the frames wait meanwhile: then show
         * fewer pictures, so that they take a quarter of the time at most */
        if (shown == now) {
            const uint32_t took = acc_integration_get_time() - t0 - now;
            gap = 4 * took > SHOW_MS ? 4 * took : SHOW_MS;
        }
        if (end) {
            printf("%" PRIu32 " frames in %ld s (%.1f a second), somebody there in %" PRIu32 " of them, %" PRIu32 " arrivals",
                   frames, seconds, (double)frames * 1000 / (double)now, moving, arrivals);
            if (delayed)
                printf("; %" PRIu32 " frames came late", delayed);
            if (failed)
                printf("; started over %" PRIu32 " times", failed);
            printf("\n");
            break;
        }
    }
    acc_hal_integration_sensor_disable(SENSOR_ID);
    return EXIT_SUCCESS;
}
