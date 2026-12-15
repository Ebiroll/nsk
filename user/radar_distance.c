/*
 * radar_distance: what is in front of an Acconeer A121 radar sensor, as
 * numbers and as a picture in a terminal with the kitty graphics protocol:
 * the distance to an object (a paper box), how thick it is, and the wall
 * behind it.
 *
 *   runio radar_distance [end of range in cm] [runs]    (default 80 and 10)
 *
 * It measures with the shortest pulse (profile 1), 16 sweeps a frame, adds
 * 8 frames for one run, and looks for the echoes in the amplitude against
 * range:
 *   - the nearest echo is the object's front,
 *   - the farthest strong echo is the wall,
 *   - the object's back: paper lets most of a 60 GHz pulse through, so a
 *     box gives an echo from each side. The pulse is about 4 cm long, so
 *     the back of a thin box is no peak of its own, only a shoulder on the
 *     front's echo. It is found by fitting two pulses to the complex
 *     profile from the front to the wall: the second pulse's place is the
 *     back, and the thickness is the distance between the two.
 * An echo at the sum of two nearer echoes' distances, and weaker than
 * both, is left out: the pulse went back and forth twice.
 * Every run is judged by itself and drawn, the picture changing in place;
 * the last picture and the lines under it are for all runs together: the
 * sum of the profiles, and the median and the spread of the runs' numbers.
 * These are rules of thumb: the second pulse may as well be something
 * inside or beside the box, and the fit takes the pulse for a Gaussian
 * 4 cm wide at half its height. Distances are from the raw IQ data,
 * without the offset calibration of Acconeer's distance detector: good to
 * about a centimetre. Nearer than 6 cm the sensor hears its own pulse.
 *
 * The picture: the amplitude against range with the echoes marked, and
 * under it a drawing to scale, sensor on the left. Needs "start spi" and
 * Acconeer's library (a121.mk, docs/A121.md).
 */
#ifdef __USAGE
%C - Acconeer A121 radar: distance to an object, its thickness and the wall, with a picture (kitty terminal)

runio %C [end of range in cm] [runs]     (default 80 and 10; 30 to 200 cm, 1 to 200 runs)
Draws each run in place, then all runs together with the median of their numbers.
Needs "start spi". Echoes nearer than 6 cm are the sensor's own pulse.
#endif
#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <nsk.h>

#include "acc_config.h"
#include "acc_definitions_a121.h"
#include "acc_hal_definitions_a121.h"
#include "acc_hal_integration_a121.h"
#include "acc_integration.h"
#include "acc_processing.h"
#include "acc_rss_a121.h"
#include "acc_sensor.h"
#include "acc_version.h"

#define SENSOR_ID   1u
#define TIMEOUT_MS  1000u
#define SWEEPS      16
#define FRAMES      8
#define MAX_POINTS  250
#define NEAR_M      0.06f           /* the sensor's own pulse before that */
#define MAX_ECHOES  8
#define MAX_RUNS    200
#define PULSE_FWHM  0.040f          /* profile 1's echo of one surface, measured on the rising side */

#define CANVAS_W 720
#define CANVAS_H 424
#include "canvas.h"

/* ---- the echoes ---------------------------------------------------------------------------- */
struct echo { float m, amp; };

static int by_float(const void *a, const void *b)
{
    const float x = *(const float *)a, y = *(const float *)b;
    return x < y ? -1 : x > y;
}

/* Maxima of the profile that stand out of the 4 cm on either side and of the noise; nearest first. */
static int find_echoes(const float *amp, int n, float start_m, float step_m, float *floor_out, struct echo *e)
{
    static float sorted[MAX_POINTS], smooth[MAX_POINTS];
    for (int i = 0; i < n; i++)
        smooth[i] = (amp[i > 0 ? i - 1 : i] + amp[i] + amp[i < n - 1 ? i + 1 : i]) / 3;
    memcpy(sorted, amp, (size_t)n * sizeof(float));
    qsort(sorted, (size_t)n, sizeof(float), by_float);
    const float floor = sorted[n / 5] > 1 ? sorted[n / 5] : 1;          /* the quietest fifth */
    float top = 0;
    for (int i = 0; i < n; i++)
        if (start_m + (float)i * step_m >= NEAR_M && smooth[i] > top)
            top = smooth[i];
    const float need = fmaxf(3 * floor, top / 40);                      /* and not 32 dB under the strongest */
    const int w = (int)(0.04f / step_m + 0.5f) > 2 ? (int)(0.04f / step_m + 0.5f) : 2;
    int count = 0;
    for (int i = 1; i < n - 1 && count < MAX_ECHOES; i++) {
        if (start_m + (float)i * step_m < NEAR_M || smooth[i] < need)
            continue;
        float lo = smooth[i];
        bool peak = true;
        for (int k = i - w; k <= i + w; k++) {
            if (k < 0 || k >= n)
                continue;
            if (smooth[k] > smooth[i] || (smooth[k] == smooth[i] && k < i))
                peak = false;
            if (smooth[k] < lo)
                lo = smooth[k];
        }
        if (!peak || smooth[i] < 1.25f * lo)
            continue;
        const float a = smooth[i - 1], b = smooth[i], c = smooth[i + 1], d = a - 2 * b + c;
        e[count].m = start_m + ((float)i + (d != 0 ? 0.5f * (a - c) / d : 0)) * step_m;    /* a parabola: finer than a bin */
        e[count].amp = amp[i];
        count++;
    }
    /* an echo that went twice between the sensor's board and an object, or by way of two objects: at the sum of
     * two nearer echoes' distances, and weaker than both */
    int kept = 0;
    for (int i = 0; i < count; i++) {
        bool ghost = false;
        for (int a = 0; a < i && !ghost; a++)
            for (int b = a; b < i && !ghost; b++)
                ghost = fabsf(e[a].m + e[b].m - e[i].m) < 0.015f && e[i].amp < e[a].amp && e[i].amp < e[b].amp;
        if (!ghost)
            e[kept++] = e[i];
    }
    *floor_out = floor;
    return kept;
}

struct scene {
    int front, wall;                /* indexes into the echoes; -1: not there */
    float front_m, back_m, back_amp;    /* back_m < 0: no echo from the back */
};

/*
 * Two pulses fitted to the complex profile between lo and hi: z(r) = a1 g(r - r1) + a2 g(r - r2), g a Gaussian of
 * the pulse's width. r1 is looked for within a centimetre of the front's peak and r2 anywhere behind it, both on
 * a 2.5 mm grid; a1 and a2 are the least squares answer for each pair. Across one surface's echo the phase hardly
 * changes, which is what makes one complex factor a pulse enough.
 */
static void two_pulses(const float *re, const float *im, int n, float start_m, float step_m, float peak_m, float hi_m,
                       float *r1_out, float *r2_out, float *a1_out, float *a2_out)
{
    static float g1[MAX_POINTS], g2[MAX_POINTS];
    const float sg = PULSE_FWHM / 2.355f, lo_m = peak_m - 0.05f;
    int i0 = (int)ceilf((lo_m - start_m) / step_m), i1 = (int)floorf((hi_m - start_m) / step_m);
    if (i0 < 0) i0 = 0;
    if (i1 > n - 1) i1 = n - 1;
    float best = -1;
    *r2_out = -1;
    *a2_out = 0;
    for (float r1 = peak_m - 0.01f; r1 <= peak_m + 0.0101f; r1 += 0.0025f) {
        float s11 = 0, b1r = 0, b1i = 0;
        for (int i = i0; i <= i1; i++) {
            const float d = (start_m + (float)i * step_m - r1) / sg;
            g1[i] = expf(-0.5f * d * d);
            s11 += g1[i] * g1[i];
            b1r += g1[i] * re[i];
            b1i += g1[i] * im[i];
        }
        for (float r2 = r1 + 0.02f; r2 <= hi_m - 0.005f; r2 += 0.0025f) {
            float s22 = 0, s12 = 0, b2r = 0, b2i = 0;
            for (int i = i0; i <= i1; i++) {
                const float d = (start_m + (float)i * step_m - r2) / sg;
                g2[i] = expf(-0.5f * d * d);
                s22 += g2[i] * g2[i];
                s12 += g1[i] * g2[i];
                b2r += g2[i] * re[i];
                b2i += g2[i] * im[i];
            }
            const float det = s11 * s22 - s12 * s12;
            if (det < 1e-6f * s11 * s22)
                continue;
            const float a1r = (s22 * b1r - s12 * b2r) / det, a1i = (s22 * b1i - s12 * b2i) / det;
            const float a2r = (s11 * b2r - s12 * b1r) / det, a2i = (s11 * b2i - s12 * b1i) / det;
            const float got = a1r * b1r + a1i * b1i + a2r * b2r + a2i * b2i;    /* what the two pulses explain */
            if (got > best) {
                best = got;
                *r1_out = r1;
                *r2_out = r2;
                *a1_out = sqrtf(a1r * a1r + a1i * a1i);
                *a2_out = sqrtf(a2r * a2r + a2i * a2i);
            }
        }
    }
}

static struct scene interpret(const struct echo *e, int n, const float *re, const float *im, int points, float start_m,
                              float step_m, float floor)
{
    struct scene s = { -1, -1, -1, -1, 0 };
    if (n == 0)
        return s;
    s.front = 0;
    s.front_m = e[0].m;
    if (n > 1)
        s.wall = n - 1;
    /* the object's back: the second of two pulses fitted from the front up to 4 cm short of the wall. It counts
     * if it is an eighth of the front's and clear of the noise: a pulse that is not quite a Gaussian leaves less */
    const float hi = s.wall >= 0 ? e[s.wall].m - 0.04f : start_m + (float)(points - 1) * step_m;
    if (hi - e[0].m < 0.03f)
        return s;
    float r1 = e[0].m, r2 = -1, a1 = 0, a2 = 0;
    two_pulses(re, im, points, start_m, step_m, e[0].m, hi, &r1, &r2, &a1, &a2);
    if (r2 > 0 && a2 >= 0.125f * a1 && a2 >= 4 * floor) {
        s.front_m = r1;
        s.back_m = r2;
        s.back_amp = a2;
    }
    return s;
}

static void draw(const float *amp, int n, float start_m, float step_m, float floor, const struct echo *e, int ne,
                 struct scene s)
{
    char t[96];
    const float end_m = start_m + (float)(n - 1) * step_m;
    const int L = 56, R = W - 16, PT = 40, PB = 220;                    /* the plot's frame */
    for (size_t i = 0; i < sizeof(px); i += 3)
        memcpy(px + i, BG, 3);
    text(L, 10, "Acconeer A121 radar on NSK: echo amplitude against distance", 1, INK);

    float top = floor * 10;
    for (int i = 0; i < n; i++)
        if (amp[i] > top)
            top = amp[i];
    const float db_lo = 20 * log10f(floor) - 6, db_hi = 20 * log10f(top) + 6;
#define X(m)  (L + (int)(((m) - 0.0f) / end_m * (float)(R - L)))
#define Y(db) (PB - (int)(((db) - db_lo) / (db_hi - db_lo) * (float)(PB - PT)))
    for (float m = 0; m <= end_m + 0.001f; m += end_m > 1.2f ? 0.2f : 0.1f) {
        rect(X(m), PT, 1, PB - PT, FAINT);
        snprintf(t, sizeof(t), "%.1f", (double)m);
        text_mid(X(m), PB + 6, t, 1, GREY);
    }
    text(R - 8, PB + 6, "m", 1, GREY);
    for (float db = ceilf(db_lo / 10) * 10; db < db_hi; db += 10) {
        rect(L, Y(db), R - L, 1, FAINT);
        snprintf(t, sizeof(t), "%3.0f dB", (double)db);
        text(2, Y(db) - 4, t, 1, GREY);
    }
    rect(L, PT, 1, PB - PT, GREY);
    rect(L, PB, R - L, 1, GREY);
    rect(X(0), PT, X(NEAR_M) - X(0), PB - PT, FAINT);                   /* the sensor's own pulse */
    for (int i = 1; i < n; i++)
        line(X(start_m + (float)(i - 1) * step_m), Y(20 * log10f(fmaxf(amp[i - 1], 1))),
             X(start_m + (float)i * step_m), Y(20 * log10f(fmaxf(amp[i], 1))), BLUE);
    for (int i = 0; i < ne; i++) {
        const uint8_t *c = i == s.wall ? WALL : i == s.front ? RED : GREY;
        const int x = X(e[i].m), y = Y(20 * log10f(fmaxf(e[i].amp, 1)));
        rect(x, y, 1, PB - y, c);
        rect(x - 3, y - 3, 7, 7, c);
        snprintf(t, sizeof(t), "%.3f", (double)e[i].m);
        text_mid(x, y - 14 < PT - 10 ? PT - 10 : y - 14, t, 1, c);
    }

    if (s.back_m > 0) {                                                 /* the fitted back: no peak of its own */
        const int x = X(s.back_m), y = Y(20 * log10f(fmaxf(s.back_amp, 1)));
        for (int j = y; j < PB; j += 4)
            rect(x, j, 1, 2, RED);
        rect(x - 3, y - 3, 7, 7, RED);
        text_mid(x, y - 14 < PT - 10 ? PT - 10 : y - 14, "back", 1, RED);
    }

    /* the drawing to scale: the sensor, the object, the wall */
    const int SY = 266, SH = 70;
    text(L, SY - 18, "to scale:", 1, GREY);
    rect(X(0) - 10, SY + SH / 2 - 14, 10, 28, GREEN);
    text(X(0) - 52, SY + SH / 2 - 4, "radar", 1, GREEN);
    for (int k = 0; k < 3; k++)                                         /* waves leaving the sensor */
        for (int j = -10 - 5 * k; j <= 10 + 5 * k; j++)
            dot(X(0) + 8 + 9 * k - abs(j) / 4, SY + SH / 2 + j, GREEN);
    rect(L, SY + SH, R - L, 1, GREY);
    if (s.wall >= 0) {
        const int x = X(e[s.wall].m);
        rect(x, SY - 4, 10, SH + 4, WALL);
        for (int j = 0; j < SH; j += 8)
            line(x + 10, SY + j, x + 18, SY + j - 6, WALL);
        snprintf(t, sizeof(t), "wall %.1f cm", (double)e[s.wall].m * 100);
        text_mid(x, s.back_m > 0 ? SY + SH + 64 : SY + SH + 40, t, 2, WALL);
    }
    if (s.front >= 0) {
        const int x0 = X(s.front_m), x1 = s.back_m > 0 ? X(s.back_m) : x0 + 4;
        rect(x0, SY + 14, x1 - x0 > 4 ? x1 - x0 : 4, SH - 14, BOX);
        rect(x0, SY + 14, 2, SH - 14, RED);
        if (s.back_m > 0)
            rect(x1 - 2, SY + 14, 2, SH - 14, RED);
        rect(X(0), SY + 6, x0 - X(0), 1, INK);                          /* the distance arrow */
        rect(x0 - 1, SY + 2, 1, 9, INK);
        rect(X(0), SY + 2, 1, 9, INK);
        snprintf(t, sizeof(t), s.wall >= 0 || s.back_m > 0 ? "object %.1f cm" : "echo %.1f cm", (double)s.front_m * 100);
        text_mid((X(0) + x0) / 2, SY + SH + 12, t, 2, RED);
        if (s.back_m > 0) {
            snprintf(t, sizeof(t), "%.1f cm thick", (double)(s.back_m - s.front_m) * 100);
            text_mid((x0 + x1) / 2, SY + SH + 40, t, 2, INK);
        }
    } else {
        text(L + 40, SY + SH / 2 - 8, "no echo above the noise", 2, GREY);
    }
#undef X
#undef Y
    send_picture();
}

static bool calibrate_and_prepare(acc_sensor_t *sensor, acc_config_t *config, void *buffer, uint32_t size)
{
    bool ok = false, done = false;
    acc_cal_result_t cal;
    for (int i = 0; !ok && i < 2; i++) {
        acc_hal_integration_sensor_disable(SENSOR_ID);
        acc_hal_integration_sensor_enable(SENSOR_ID);
        do {
            ok = acc_sensor_calibrate(sensor, &done, &cal, buffer, size);
            if (ok && !done)
                ok = acc_hal_integration_wait_for_sensor_interrupt(SENSOR_ID, TIMEOUT_MS);
        } while (ok && !done);
    }
    if (ok) {
        acc_hal_integration_sensor_disable(SENSOR_ID);
        acc_hal_integration_sensor_enable(SENSOR_ID);
        ok = acc_sensor_prepare(sensor, config, &cal, buffer, size);
    }
    return ok;
}

int a121_app_main(int argc, char *argv[]);
int a121_app_main(int argc, char *argv[])
{
    (void)argc;
    (void)argv;
    long end_cm = __nsk_arg[0] > 27 ? __nsk_arg[0] : 80, runs = __nsk_arg[0] > 27 && __nsk_arg[1] > 0 ? __nsk_arg[1] : 10;
    if (runs > MAX_RUNS) runs = MAX_RUNS;
    if (end_cm < 30) end_cm = 30;
    if (end_cm > 200) end_cm = 200;
    static const int steps[] = { 1, 2, 3, 4, 6, 8, 12, 24 };
    const int start_point = 12, span = (int)end_cm * 4 - start_point;      /* from 3 cm */
    int step = 24;
    for (unsigned i = 0; i < sizeof(steps) / sizeof(steps[0]); i++)
        if (span / steps[i] + 1 <= MAX_POINTS) {
            step = steps[i];
            break;
        }
    const int points = span / step + 1;
    const float start_m = (float)start_point * 0.0025f, step_m = (float)step * 0.0025f;

    acc_rss_set_log_level(ACC_LOG_LEVEL_ERROR);
    if (!acc_rss_hal_register(acc_hal_rss_integration_get_implementation()))
        return EXIT_FAILURE;
    acc_config_t *config = acc_config_create();
    if (!config)
        return EXIT_FAILURE;
    acc_config_start_point_set(config, start_point);
    acc_config_num_points_set(config, (uint16_t)points);
    acc_config_step_length_set(config, (uint16_t)step);
    acc_config_sweeps_per_frame_set(config, SWEEPS);
    acc_config_profile_set(config, ACC_CONFIG_PROFILE_1);       /* the shortest pulse: two faces 3 cm apart stay apart */
    acc_config_hwaas_set(config, 32);
    acc_config_phase_enhancement_set(config, true);

    acc_processing_metadata_t meta;
    acc_processing_result_t result;
    acc_processing_t *processing = acc_processing_create(config, &meta);
    uint32_t buffer_size = 0;
    void *buffer = processing && acc_rss_get_buffer_size(config, &buffer_size) ? acc_integration_mem_alloc(buffer_size) : 0;
    if (!buffer) {
        printf("radar_distance: the configuration was not accepted\n");
        return EXIT_FAILURE;
    }
    acc_hal_integration_sensor_supply_on(SENSOR_ID);
    acc_hal_integration_sensor_enable(SENSOR_ID);
    acc_sensor_t *sensor = acc_sensor_create(SENSOR_ID);
    if (!sensor || !calibrate_and_prepare(sensor, config, buffer, buffer_size)) {
        printf("radar_distance: no sensor, or it did not take the calibration (start spi? wiring: spiprobe)\n");
        return EXIT_FAILURE;
    }

    static float re[MAX_POINTS], im[MAX_POINTS], amp[MAX_POINTS], all_re[MAX_POINTS], all_im[MAX_POINTS];
    static float fronts[MAX_RUNS], thick[MAX_RUNS], walls[MAX_RUNS];
    int nf = 0, nt = 0, nw = 0;
    struct echo e[MAX_ECHOES];
    float floor;
    for (long u = 0; u < runs; u++) {
        memset(re, 0, sizeof(re));
        memset(im, 0, sizeof(im));
        for (int f = 0; f < FRAMES; f++) {
            if (!acc_sensor_measure(sensor) || !acc_hal_integration_wait_for_sensor_interrupt(SENSOR_ID, TIMEOUT_MS) ||
                !acc_sensor_read(sensor, buffer, buffer_size)) {
                printf("radar_distance: the measurement failed\n");
                return EXIT_FAILURE;
            }
            acc_processing_execute(processing, buffer, &result);
            if (result.calibration_needed) {
                if (!calibrate_and_prepare(sensor, config, buffer, buffer_size))
                    return EXIT_FAILURE;
                f--;
                continue;
            }
            for (int s = 0; s < SWEEPS; s++)                    /* a still scene: the sweeps add up, the noise does not */
                for (int p = 0; p < points; p++) {
                    re[p] += (float)result.frame[s * points + p].real;
                    im[p] += (float)result.frame[s * points + p].imag;
                }
        }
        for (int p = 0; p < points; p++) {
            re[p] /= SWEEPS * FRAMES;
            im[p] /= SWEEPS * FRAMES;
            all_re[p] += re[p];
            all_im[p] += im[p];
            amp[p] = sqrtf(re[p] * re[p] + im[p] * im[p]);
        }
        const int ne = find_echoes(amp, points, start_m, step_m, &floor, e);
        const struct scene s = interpret(e, ne, re, im, points, start_m, step_m, floor);
        printf(u ? "\033[H" : "\033[2J\033[H");                           /* the picture of this run, in place */
        draw(amp, points, start_m, step_m, floor, e, ne, s);
        printf("run %ld of %ld:", u + 1, runs);
        if (s.front >= 0) {
            printf(" front %5.1f cm", (double)s.front_m * 100);
            fronts[nf++] = s.front_m;
        } else {
            printf(" no echo");
        }
        if (s.back_m > 0) {
            printf(", back %5.1f cm, thick %4.1f cm", (double)s.back_m * 100, (double)(s.back_m - s.front_m) * 100);
            thick[nt++] = s.back_m - s.front_m;
        } else if (s.front >= 0) {
            printf(", no echo from the back");
        }
        if (s.wall >= 0) {
            printf(", wall %5.1f cm", (double)e[s.wall].m * 100);
            walls[nw++] = e[s.wall].m;
        }
        printf("\033[K\n\033[J");
    }

    /* all runs together: the picture from the sum of the profiles, the numbers as median and spread */
    for (int p = 0; p < points; p++) {
        all_re[p] /= (float)runs;
        all_im[p] /= (float)runs;
        amp[p] = sqrtf(all_re[p] * all_re[p] + all_im[p] * all_im[p]);
    }
    const int ne = find_echoes(amp, points, start_m, step_m, &floor, e);
    struct scene s = interpret(e, ne, all_re, all_im, points, start_m, step_m, floor);
    qsort(fronts, (size_t)nf, sizeof(float), by_float);
    qsort(thick, (size_t)nt, sizeof(float), by_float);
    qsort(walls, (size_t)nw, sizeof(float), by_float);
    printf("\033[H");
    draw(amp, points, start_m, step_m, floor, e, ne, s);
    printf("\033[Jall %ld runs together, noise floor %.0f:\n", runs, (double)floor);
    for (int i = 0; i < ne; i++)
        printf("  echo at %6.1f cm, amplitude %6.0f%s\n", (double)e[i].m * 100, (double)e[i].amp,
               i == s.front ? "  the object's front" : i == s.wall ? "  the wall" : "");
    if (s.back_m > 0)
        printf("  two pulses fitted: front %.1f cm, back %.1f cm (amplitude %.0f): %.1f cm thick\n",
               (double)s.front_m * 100, (double)s.back_m * 100, (double)s.back_amp, (double)(s.back_m - s.front_m) * 100);
    printf("median of the runs (lowest to highest):\n");
    if (nf)
        printf("  object at %5.1f cm (%.1f to %.1f), in %d runs\n", (double)fronts[nf / 2] * 100, (double)fronts[0] * 100,
               (double)fronts[nf - 1] * 100, nf);
    else
        printf("  no echo above the noise\n");
    if (nt)
        printf("  thick     %5.1f cm (%.1f to %.1f), in %d runs\n", (double)thick[nt / 2] * 100, (double)thick[0] * 100,
               (double)thick[nt - 1] * 100, nt);
    else if (nf)
        printf("  no echo from the object's back\n");
    if (nw)
        printf("  wall at   %5.1f cm (%.1f to %.1f), in %d runs\n", (double)walls[nw / 2] * 100, (double)walls[0] * 100,
               (double)walls[nw - 1] * 100, nw);
    acc_hal_integration_sensor_disable(SENSOR_ID);
    return EXIT_SUCCESS;
}
