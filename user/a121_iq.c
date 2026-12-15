/*
 * a121_iq: sparse IQ frames from an Acconeer A121 radar sensor, streamed
 * over TCP. The NSK counterpart of an ESP32-S3 firmware that streams the
 * same frames over USB: the 32 byte header and the payload are the same,
 * so the same viewers read it (tools/a121view.py; docs/A121.md).
 *
 *   runio a121_iq [end of range in cm] [start in cm]      (default 200 and 10)
 *
 * It listens on TCP port 5121 for one client at a time and measures
 * whether one is there or not; once a second it prints the strongest
 * reflection of the last frame. Needs "start spi" and Acconeer's library
 * (a121.mk). The pulse is short (profile 1) for a range up to 0.6 m,
 * profile 2 up to 1.2 m and profile 3 beyond. Each frame is 16 sweeps of
 * up to 250 points:
 *
 *   header (32 bytes, little endian): magic 0xA121F00D, version u16,
 *     header length u16, frame number u32, time in us u32, sweeps per
 *     frame u16, points per sweep u16, start point u16, step length u16,
 *     payload bytes u32, sweep rate in Hz u32
 *   payload: sweeps x points samples, each int16 real, int16 imaginary
 *
 * A point is 2.5 mm: sample i of a sweep is at (start + i * step) * 2.5 mm.
 * The sweep rate is pinned, so the sweeps of a frame can be used for
 * Doppler: +-lambda * rate / 4, 0.31 m/s at 250 Hz.
 */
#ifdef __USAGE
%C - Acconeer A121 radar: sparse IQ frames over TCP port 5121

runio %C [end of range in cm] [start in cm]     (default 200 and 10; up to 1200)
Needs "start spi". On the PC: python3 tools/a121view.py <board> (docs/A121.md)
#endif
#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <nsk.h>

#include "acc_config.h"
#include "acc_definitions_a121.h"
#include "acc_definitions_common.h"
#include "acc_hal_definitions_a121.h"
#include "acc_hal_integration_a121.h"
#include "acc_integration.h"
#include "acc_processing.h"
#include "acc_rss_a121.h"
#include "acc_sensor.h"
#include "acc_version.h"

#define SENSOR_ID       1u
#define TIMEOUT_MS      1000u
#define PORT            5121
#define MAGIC           0xA121F00Du
#define SWEEPS          16          /* a power of two, for a Doppler FFT */
#define MAX_POINTS      250         /* sweeps x points must fit the sensor's buffer of 4095 samples */
#define HWAAS           16
#define FRAME_RATE      10

struct __attribute__((packed)) frame_header {
    uint32_t magic;
    uint16_t version, header_len;
    uint32_t frame_index, timestamp_us;
    uint16_t sweeps_per_frame, num_points, start_point, step_length;
    uint32_t payload_bytes, sweep_rate_hz;
};
_Static_assert(sizeof(struct frame_header) == 32, "the frame header is 32 bytes");

static int client = -1;
static pthread_mutex_t client_lock = PTHREAD_MUTEX_INITIALIZER;

static void *acceptor(void *arg)
{
    struct sockaddr_in any = { .sin_family = AF_INET, .sin_port = htons(PORT) };
    int l = socket(AF_INET, SOCK_STREAM, 0);
    (void)arg;
    if (l < 0 || bind(l, (struct sockaddr *)&any, sizeof(any)) < 0 || listen(l, 1) < 0) {
        printf("a121_iq: cannot listen on port %d\n", PORT);
        return 0;
    }
    for (;;) {
        int c = accept(l, 0, 0);
        if (c < 0)
            continue;
        pthread_mutex_lock(&client_lock);
        if (client >= 0)
            close(client);                  /* the newest caller gets the frames */
        client = c;
        pthread_mutex_unlock(&client_lock);
        printf("a121_iq: a client on port %d\n", PORT);
    }
}

static int send_all(int fd, const void *data, size_t n)
{
    const uint8_t *p = data;
    while (n) {
        long k = send(fd, p, n, 0);
        if (k <= 0)
            return -1;
        p += k;
        n -= (size_t)k;
    }
    return 0;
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
    /* the range asked for, as points of 2.5 mm and a step that keeps a sweep within MAX_POINTS */
    long end_cm = __nsk_arg[0] > 27 ? __nsk_arg[0] : 200, start_cm = __nsk_arg[0] > 27 && __nsk_arg[1] > 0 ? __nsk_arg[1] : 10;
    if (end_cm > 1200) end_cm = 1200;
    if (start_cm >= end_cm) start_cm = 10;
    static const int steps[] = { 1, 2, 3, 4, 6, 8, 12, 24, 48 };     /* a divisor or a multiple of 24 */
    const int start_point = (int)(start_cm * 4), span = (int)((end_cm - start_cm) * 4);
    int step = 48;
    for (unsigned i = 0; i < sizeof(steps) / sizeof(steps[0]); i++)
        if (span / steps[i] + 1 <= MAX_POINTS) {
            step = steps[i];
            break;
        }
    const int points = span / step + 1;
    /* the pulse rate must leave time for the farthest echo; a sweep takes longer with more points and a lower rate */
    const acc_config_prf_t prf = end_cm <= 500 ? ACC_CONFIG_PRF_15_6_MHZ : end_cm <= 690 ? ACC_CONFIG_PRF_13_0_MHZ
                                                                                        : ACC_CONFIG_PRF_8_7_MHZ;
    const float prf_mhz = end_cm <= 500 ? 15.6f : end_cm <= 690 ? 13.0f : 8.7f;
    int sweep_rate = (int)(250.0f * (prf_mhz / 15.6f) * (points > 190 ? 190.0f / (float)points : 1.0f) * 0.9f / 10.0f) * 10;
    if (points <= 190 && end_cm <= 500)
        sweep_rate = 250;

    printf("Acconeer software version %s\n", acc_version_get());
    if (!acc_rss_hal_register(acc_hal_rss_integration_get_implementation()))
        return EXIT_FAILURE;
    acc_config_t *config = acc_config_create();
    if (!config)
        return EXIT_FAILURE;
    acc_config_start_point_set(config, start_point);
    acc_config_num_points_set(config, (uint16_t)points);
    acc_config_step_length_set(config, (uint16_t)step);
    acc_config_sweeps_per_frame_set(config, SWEEPS);
    acc_config_sweep_rate_set(config, (float)sweep_rate);       /* pinned: Doppler needs a known sweep spacing */
    acc_config_frame_rate_set(config, FRAME_RATE);
    acc_config_inter_sweep_idle_state_set(config, ACC_CONFIG_IDLE_STATE_READY);
    acc_config_inter_frame_idle_state_set(config, ACC_CONFIG_IDLE_STATE_DEEP_SLEEP);
    /* a short pulse for a short range: it resolves closer and leaks less into the first centimetres */
    const acc_config_profile_t profile = end_cm <= 60 ? ACC_CONFIG_PROFILE_1 : end_cm <= 120 ? ACC_CONFIG_PROFILE_2
                                                                                             : ACC_CONFIG_PROFILE_3;
    const int near_point = end_cm <= 60 ? 24 : end_cm <= 120 ? 60 : 240;    /* 6, 15, 60 cm: the pulse itself before that */
    acc_config_profile_set(config, profile);
    acc_config_prf_set(config, prf);
    acc_config_hwaas_set(config, HWAAS);
    acc_config_phase_enhancement_set(config, true);             /* phase coherent across range bins */

    acc_processing_metadata_t meta;
    acc_processing_result_t result;
    acc_processing_t *processing = acc_processing_create(config, &meta);
    /* too fast for this many points and this pulse: the library says its limit as an error; go down until it agrees */
    float frame_rate = FRAME_RATE;
    while (!processing && sweep_rate > 40) {
        sweep_rate = sweep_rate * 3 / 40 * 10;                  /* three quarters, in tens */
        if ((float)sweep_rate / SWEEPS < frame_rate)
            frame_rate = (float)(sweep_rate / SWEEPS);          /* a frame must hold all its sweeps */
        printf("a121_iq: trying %d sweeps a second\n", sweep_rate);
        acc_config_sweep_rate_set(config, (float)sweep_rate);
        acc_config_frame_rate_set(config, frame_rate);
        processing = acc_processing_create(config, &meta);
    }
    uint32_t buffer_size = 0;
    void *buffer = processing && acc_rss_get_buffer_size(config, &buffer_size) ? acc_integration_mem_alloc(buffer_size) : 0;
    if (!buffer) {
        printf("a121_iq: the configuration was not accepted\n");
        return EXIT_FAILURE;
    }
    acc_hal_integration_sensor_supply_on(SENSOR_ID);
    acc_hal_integration_sensor_enable(SENSOR_ID);
    acc_sensor_t *sensor = acc_sensor_create(SENSOR_ID);
    if (!sensor || !calibrate_and_prepare(sensor, config, buffer, buffer_size)) {
        printf("a121_iq: no sensor, or it took neither calibration nor this configuration (start spi? wiring: spiprobe)\n");
        return EXIT_FAILURE;
    }
    printf("a121_iq: profile %d, %.2f to %.2f m in %d points of %.1f mm, %d sweeps a frame at %d Hz, %.0f frames/s, TCP port %d\n",
           (int)profile,
           (double)start_point * 0.0025, (double)(start_point + (points - 1) * step) * 0.0025, points,
           (double)step * 2.5, SWEEPS, sweep_rate, (double)frame_rate, PORT);
    pthread_t t;
    pthread_create(&t, 0, acceptor, 0);

    uint32_t frame = 0, sent = 0;
    uint64_t said = ClockTime();
    for (;;) {
        if (!acc_sensor_measure(sensor) || !acc_hal_integration_wait_for_sensor_interrupt(SENSOR_ID, TIMEOUT_MS) ||
            !acc_sensor_read(sensor, buffer, buffer_size)) {
            printf("a121_iq: the measurement failed\n");
            acc_sensor_status(sensor);
            return EXIT_FAILURE;
        }
        acc_processing_execute(processing, buffer, &result);
        if (result.calibration_needed) {
            printf("a121_iq: temperature drift: calibrating again\n");
            if (!calibrate_and_prepare(sensor, config, buffer, buffer_size))
                return EXIT_FAILURE;
            continue;
        }
        const acc_int16_complex_t *iq = result.frame;
        struct frame_header h = { MAGIC, 1, sizeof(h), frame, (uint32_t)(ClockTime() / 1000), SWEEPS, (uint16_t)points,
                                  (uint16_t)start_point, (uint16_t)step,
                                  (uint32_t)meta.frame_data_length * (uint32_t)sizeof(iq[0]), (uint32_t)sweep_rate };
        pthread_mutex_lock(&client_lock);
        if (client >= 0) {
            if (send_all(client, &h, sizeof(h)) || send_all(client, iq, h.payload_bytes)) {
                close(client);
                client = -1;
                printf("a121_iq: the client is gone\n");
            } else {
                sent++;
            }
        }
        pthread_mutex_unlock(&client_lock);
        frame++;

        if (ClockTime() - said >= 1000000000ull) {          /* the strongest reflection: sweeps added coherently */
            float best = 0;
            int at = 0;
            for (int p = 0; p < points; p++) {
                float re = 0, im = 0;
                if (start_point + p * step < near_point)
                    continue;               /* that near, the sensor mostly hears its own pulse */
                for (int s = 0; s < SWEEPS; s++) {
                    re += (float)iq[s * points + p].real;
                    im += (float)iq[s * points + p].imag;
                }
                const float a = sqrtf(re * re + im * im) / SWEEPS;
                if (a > best) {
                    best = a;
                    at = p;
                }
            }
            printf("frame %" PRIu32 ": strongest reflection beyond %.2f m at %.3f m, amplitude %.0f; %" PRIu32 " frames sent\n", frame,
                   (double)near_point * 0.0025,
                   (double)(start_point + at * step) * 0.0025, (double)best, sent);
            said = ClockTime();
        }
    }
}
