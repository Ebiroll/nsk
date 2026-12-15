/*
 * radar_motion: is something moving in front of an Acconeer A121 radar
 * sensor, and how far away is the nearest movement? As a picture that
 * updates in place in a terminal with the kitty graphics protocol.
 *
 *   runio radar_motion [end of range in cm] [seconds]    (default 200 and 60)
 *
 * It runs Acconeer's presence detector, which gives two scores for every
 * distance it looks at: "fast" (changes between the 16 sweeps of one
 * frame, a hand waved) and "slow" (changes from frame to frame, somebody
 * breathing or walking slowly). A distance counts as moving when either
 * score is over its threshold (1.4 and 1.0, the detector's own for short
 * ranges). The nearest such distance is the answer; the detector's own
 * distance, where it sees the most movement, is shown beside it.
 *
 * The picture: the two scores against distance as bars, relative to their
 * thresholds, the nearest movement marked; under it the nearest movement
 * over the last minute. Needs "start spi" and Acconeer's library
 * (a121.mk, docs/A121.md).
 */
#ifdef __USAGE
%C - Acconeer A121 radar: movement and the distance to the nearest movement, with a live picture (kitty terminal)

runio %C [end of range in cm] [seconds]     (default 200 and 60; 50 to 700 cm)
Needs "start spi". Stop it early with slay.
#endif
#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <nsk.h>

#define CANVAS_W 640
#define CANVAS_H 336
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
#define SHOW_MS     450             /* a picture is 0.8 MB of terminal data: two a second */

static float history[HISTORY];      /* nearest movement in m, or -1, newest last */
static int nhistory;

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

static void draw(const acc_detector_presence_result_t *r, float start_m, float step_m, float end_m, float nearest)
{
    char t[96];
    const int L = 56, R = W - 16, PT = 50, PB = 186, HT = 222, HB = 300, n = (int)r->depthwise_presence_scores_length;
    const float top = 4.0f;                                             /* scores as multiples of the threshold */
#define X(m) (L + (int)(((m) / end_m) * (float)(R - L) + 0.5f))
#define Y(v) (PB - (int)((fminf((v), top) / top) * (float)(PB - PT) + 0.5f))
    rect(0, 0, W, H, BG);
    if (nearest > 0)
        snprintf(t, sizeof(t), "MOVEMENT at %.2f m", (double)nearest);
    else
        snprintf(t, sizeof(t), "no movement");
    text(L, 8, t, 3, nearest > 0 ? RED : GREY);
    for (int v = 0; v <= 4; v++) {
        rect(L, Y((float)v), R - L, 1, v == 1 ? INK : FAINT);
        snprintf(t, sizeof(t), "%dx", v);
        text(L - 30, Y((float)v) - 4, t, 1, GREY);
    }
    text(R - 8 * 9, Y(1.0f) - 11, "threshold", 1, INK);
    for (float m = 0; m <= end_m + 0.001f; m += end_m > 3 ? 1.0f : end_m > 1.2f ? 0.5f : 0.2f) {
        rect(X(m), PB, 1, 4, GREY);
        snprintf(t, sizeof(t), "%.1f", (double)m);
        text_mid(X(m), PB + 7, t, 1, GREY);
    }
    rect(L, PT, X(start_m) - L, PB - PT, FAINT);                        /* not looked at */
    const int bw = (int)(step_m / end_m * (float)(R - L)) / 2 - 1 > 2 ? (int)(step_m / end_m * (float)(R - L)) / 2 - 1 : 2;
    for (int i = 0; i < n; i++) {
        const float m = start_m + (float)i * step_m;
        const float fast = r->depthwise_intra_presence_scores[i] / INTRA_THR, slow = r->depthwise_inter_presence_scores[i] / INTER_THR;
        rect(X(m) - bw, Y(fast), bw, PB - Y(fast), BLUE);
        rect(X(m), Y(slow), bw, PB - Y(slow), ORANGE);
    }
    rect(L, PB, R - L, 1, GREY);
    rect(R - 330, PT - 14, 10, 8, BLUE);
    text(R - 316, PT - 14, "fast", 1, BLUE);
    rect(R - 270, PT - 14, 10, 8, ORANGE);
    text(R - 256, PT - 14, "slow movement, by distance (m)", 1, ORANGE);
    if (nearest > 0) {
        rect(X(nearest), PT, 2, PB - PT, RED);
        for (int k = 0; k < 7; k++)
            rect(X(nearest) - k, PT - 8 + k, 2 * k + 2, 1, RED);
    }
    /* the last minute: where the nearest movement was */
    text(L, HT - 13, "nearest movement, the last minute (now on the right):", 1, GREY);
    rect(L, HT, R - L, HB - HT, FAINT);
    rect(L, HB, R - L, 1, GREY);
    snprintf(t, sizeof(t), "%.1f", (double)end_m);
    text(L - 30, HT, t, 1, GREY);
    text(L - 30, HB - 8, "0 m", 1, GREY);
    for (int i = 0; i < nhistory; i++) {
        const int x = R - (nhistory - i) * (R - L) / HISTORY;
        if (history[i] > 0)
            rect(x, HB - (int)(history[i] / end_m * (float)(HB - HT)) - 1, 2, 3, RED);
    }
    snprintf(t, sizeof(t), "fast %.2f  slow %.2f  (most movement at %.2f m)", (double)r->intra_presence_score,
             (double)r->inter_presence_score, (double)r->presence_distance);
    text(L, HB + 14, r->presence_detected ? t : "the detector: nothing", 1, INK);
#undef X
#undef Y
    send_picture();
}

int a121_app_main(int argc, char *argv[]);
int a121_app_main(int argc, char *argv[])
{
    (void)argc;
    (void)argv;
    long end_cm = __nsk_arg[0] > 27 ? __nsk_arg[0] : 200, seconds = __nsk_arg[0] > 27 && __nsk_arg[1] > 0 ? __nsk_arg[1] : 60;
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
        printf("radar_motion: the detector did not take the configuration\n");
        return EXIT_FAILURE;
    }
    acc_hal_integration_sensor_supply_on(SENSOR_ID);
    acc_hal_integration_sensor_enable(SENSOR_ID);
    acc_sensor_t *sensor = acc_sensor_create(SENSOR_ID);
    acc_cal_result_t cal;
    if (!sensor || !calibrate(sensor, &cal, buffer, size) ||
        !acc_detector_presence_prepare(handle, config, sensor, &cal, buffer, size)) {
        printf("radar_motion: no sensor, or it did not take the calibration (start spi? wiring: spiprobe)\n");
        return EXIT_FAILURE;
    }

    const float step_m = meta.step_length_m > 0 ? meta.step_length_m :
                         (meta.end_m - meta.start_m) / (float)(meta.num_points > 1 ? meta.num_points - 1 : 1);
    const uint32_t t0 = acc_integration_get_time();
    uint32_t shown = 0, frames = 0, moving = 0, delayed = 0, failed = 0, next = 0, gap = SHOW_MS;
    float last = -1, nearest_ever = -1;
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
                printf("radar_motion: the measurement failed\n");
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
        float nearest = -1;
        for (uint32_t i = 0; i < r.depthwise_presence_scores_length && nearest < 0; i++)
            if (r.depthwise_intra_presence_scores[i] > INTRA_THR || r.depthwise_inter_presence_scores[i] > INTER_THR)
                nearest = meta.start_m + (float)i * step_m;
        if (nearest > 0) {
            moving++;
            if (nearest_ever < 0 || nearest < nearest_ever)
                nearest_ever = nearest;
        }
        if (nhistory == HISTORY)
            memmove(history, history + 1, sizeof(float) * (size_t)--nhistory);
        history[nhistory++] = nearest;

        const uint32_t now = acc_integration_get_time() - t0;
        const bool end = now >= (uint32_t)seconds * 1000;
        if (end || frames == 1 || now - shown >= gap || (nearest > 0) != (last > 0)) {
            shown = now;
            last = nearest;
            printf("\033[H");
            draw(&r, meta.start_m, step_m, meta.end_m, nearest);
            printf("radar_motion: %.2f to %.2f m, %d distances %.0f mm apart, profile %d, %" PRIu32 " s of %ld\033[K\n\033[J",
                   (double)meta.start_m, (double)meta.end_m, (int)r.depthwise_presence_scores_length, (double)step_m * 1000,
                   (int)meta.profile, now / 1000, seconds);
        }
        /* a slow terminal (ssh, a long way) takes the picture slowly, and the frames wait meanwhile: then show
         * fewer pictures, so that they take a quarter of the time at most */
        if (shown == now) {
            const uint32_t took = acc_integration_get_time() - t0 - now;
            gap = 4 * took > SHOW_MS ? 4 * took : SHOW_MS;
        }
        if (end) {
            printf("%" PRIu32 " frames in %ld s (%.1f a second), movement in %" PRIu32 " of them", frames, seconds,
                   (double)frames * 1000 / (double)now, moving);
            if (nearest_ever > 0)
                printf(", the nearest at %.2f m", (double)nearest_ever);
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
