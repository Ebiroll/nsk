#include "kernel.h"
#include "s31_accel.h"

/* CPU1 is the only S31 hart with PIE. A single pinned thread owns its
 * registers. Other threads and interrupt handlers never issue PIE ops. */
static int connection;

struct job {
    const void *input, *weights;
    int64_t *out;
    unsigned rows, columns, stride, width;
};

#ifndef ESP32SIM_RAW_PSRAM
extern int64_t rv_mac8(const void *, const void *, unsigned);
extern int64_t rv_mac16(const void *, const void *, unsigned);
#endif

static int64_t dot(const void *a, const void *b, unsigned n, unsigned width)
{
    int64_t sum = 0;
    unsigned i = 0;
#ifndef ESP32SIM_RAW_PSRAM
    if (!(((uintptr_t)a | (uintptr_t)b) & 15)) {
        /* XACC is signed 40-bit. Even (-32768 * -32768) must fit
         * for every lane. Reduce after at most 63 groups of 8.
         * For INT8, 4096 groups of 16 stay well within range. */
        unsigned lanes = width == 1 ? 16 : 8;
        unsigned limit = width == 1 ? 4096 : 63;
        while (n - i >= lanes) {
            unsigned groups = (n - i) / lanes;
            if (groups > limit) groups = limit;
            if (width == 1)
                sum += rv_mac8((const int8_t *)a+i, (const int8_t *)b+i, groups);
            else
                sum += rv_mac16((const int16_t *)a+i, (const int16_t *)b+i, groups);
            i += groups * lanes;
        }
    }
#endif
    if (width == 1) {
        const int8_t *x = a, *y = b;
        for (; i < n; ++i) sum += x[i] * y[i];
    } else {
        const int16_t *x = a, *y = b;
        for (; i < n; ++i) sum += x[i] * y[i];
    }
    return sum;
}

static int execute(const struct job *j)
{
    if (!j->out || !j->input || !j->weights || !j->rows ||
        j->rows > UINT32_MAX / sizeof(int64_t) ||
        ((uintptr_t)j->out & 7)) return -EINVAL;
    if (j->width == 2) {
        if (j->rows != 1 || j->columns > UINT32_MAX / 2 ||
            (((uintptr_t)j->input | (uintptr_t)j->weights) & 1)) return -EINVAL;
    } else if (j->width != 1 || j->stride < j->columns ||
               (j->stride && j->rows > UINT32_MAX / j->stride)) return -EINVAL;

    for (unsigned r = 0; r < j->rows; ++r) {
        const int8_t *w = (const int8_t *)j->weights + r * j->stride;
        j->out[r] = dot(j->input, w, j->columns, j->width);
    }
    return 0;
}

#ifdef NSK_TFLM
extern int run_digits(void);
extern int run_speech(const int16_t *pcm, unsigned count, uint8_t *scores);

int accel_digits(void)
{
    struct job j = { .width = 0 };
    return MsgSend(connection, &j, sizeof(j), 0, 0);
}

#ifdef MIC_DIN
int accel_speech(const int16_t *pcm, unsigned count, uint8_t scores[4])
{
    struct job j = { .input = pcm, .weights = scores, .rows = 1, .columns = count };
    return MsgSend(connection, &j, sizeof(j), 0, 0);
}
#endif
#endif

static void *worker(void *arg)
{
    int pinned = nsk_runmask(2) >= 0 && nsk_cpu() == 1;
    for (;;) {
        struct job j;
        struct _msg_info info;
        int id = MsgReceive((int)arg, &j, sizeof(j), &info);
        if (id <= 0) continue;
#ifdef NSK_TFLM
        if (pinned && info.srcmsglen == sizeof(j) && !j.width) {
            /* ESP-NN uses both XespV and hardware loops. No interrupt
             * handler or other thread may use either extension. */
            __asm__ volatile("csrwi 0x7f2,1; csrwi 0x7f1,1" ::: "memory");
            int status;
#ifdef MIC_DIN
            if (j.rows) status = run_speech(j.input, j.columns, (uint8_t *)j.weights);
            else
#endif
                status = run_digits();
            __asm__ volatile("csrwi 0x7f1,0; csrwi 0x7f2,0" ::: "memory");
            MsgReply(id, status, 0, 0);
            continue;
        }
#endif
        int rc = !pinned ? -ENODEV :
                 info.srcmsglen != sizeof(j) ? -EINVAL : execute(&j);
        MsgReply(id, rc, 0, 0);
    }
}

int accel_start(void)
{
    int ch = ChannelCreate(0);
    if (ch < 1) return ch;
    connection = ConnectAttach(0, 0, ch, 0, 0);
    if (connection < 1) {
        ChannelDestroy(ch);
        return connection;
    }
    struct _thread_attr attr = { .__stacksize = MIN_STACK };
#ifdef NSK_TFLM
    attr.__stacksize = 8192;
#endif
    int tid = ThreadCreate(0, worker, (void *)ch, &attr);
    if (tid < 1) {
        ConnectDetach(connection);
        connection = 0;
        ChannelDestroy(ch);
        return tid;
    }
    pthread_setname_np(tid, "accel");
    return 0;
}

int s31_dense_i8(const int8_t *input, const int8_t *weights, unsigned rows,
                 unsigned columns, unsigned stride, int64_t *out)
{
    struct job j = {input, weights, out, rows, columns, stride, 1};
    return MsgSend(connection, &j, sizeof(j), 0, 0);
}

int s31_dot_i8(const int8_t *a, const int8_t *b, unsigned n, int64_t *sum)
{
    return s31_dense_i8(a, b, 1, n, n, sum);
}

int s31_dot_i16(const int16_t *a, const int16_t *b, unsigned n, int64_t *sum)
{
    struct job j = {a, b, sum, 1, n, 0, 2};
    return MsgSend(connection, &j, sizeof(j), 0, 0);
}

int accel_test(void)
{
    _Alignas(16) int8_t input[48], weights[96];
    _Alignas(16) int16_t samples[513];
    int64_t result[2], expected[2] = {0};
    if (s31_dense_i8(input, weights, 2, 35, 34, result) != -EINVAL ||
        s31_dot_i8(input, weights, 0, result) || result[0]) return -EIO;
    for (int i = 0; i < 35; ++i) {
        input[i] = i - 16;
        weights[i] = 2*i - 64;
        weights[48+i] = 31 - 3*i;
        for (int r = 0; r < 2; ++r)
            expected[r] += input[i] * weights[48*r+i];
    }
    if (s31_dense_i8(input, weights, 2, 35, 48, result) ||
        result[0] != expected[0] || result[1] != expected[1]) return -EIO;
    if (s31_dot_i8(input+1, weights+1, 34, result) ||
        result[0] != expected[0] - input[0]*weights[0]) return -EIO;
    for (int i = 0; i < 513; ++i) samples[i] = -32768;
    if (s31_dot_i16(samples, samples, 513, result) ||
        result[0] != (513LL << 30)) return -EIO;
    samples[0] = 32767;
    for (int i = 1; i < 8; ++i) samples[i] = 0;
    if (s31_dot_i16(samples, samples+8, 8, result) ||
        result[0] != -32767 * 32768) return -EIO;
#ifdef ESP32SIM_RAW_PSRAM
    kprintf("CPU1 scalar fallback");
#else
    kprintf("CPU1 XespV");
#endif
    kprintf(" INT8 dense and INT16 DSP OK\n");
    return 0;
}
