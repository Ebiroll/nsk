#include "kernel.h"
#include "s31_accel.h"
#define CLOCK_MONOTONIC 2

#define CHECK(expr) do { \
    if (!(expr)) { \
        kprintf("FAIL line %d: %s\n", __LINE__, #expr); \
        for (;;) __asm__ volatile("wfi"); \
    } \
} while (0)

static unsigned ram_bytes;
static volatile unsigned *shared;
static int channel;
static volatile unsigned progress;
static __thread volatile int local = 17;
static __thread volatile int zero;
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;

static void *contender(void *arg)
{
    CHECK(pthread_mutex_lock(&mutex) == 0);
    CHECK(pthread_mutex_unlock(&mutex) == 0);
    return 0;
}

static void test_sync(void)
{
    struct _thread_attr attr = { .__param.sched_priority = 25 };
    CHECK(pthread_mutex_lock(&mutex) == 0);
    int tid = ThreadCreate(0, contender, 0, &attr);
    CHECK(tid > 0);
    struct sched_param param;
    CHECK(SchedGet(0, 0, &param) == SCHED_RR);
    CHECK(param.sched_curpriority == 25);
    CHECK(pthread_mutex_unlock(&mutex) == 0);
    CHECK(ThreadJoin(tid, 0) == 0);
    CHECK(SchedGet(0, 0, &param) == SCHED_RR);
    CHECK(param.sched_curpriority == 10);
}

static void test_timers(int coid)
{
    struct sigevent ev;
    struct _pulse pulse;
    SIGEV_PULSE_INIT(&ev, coid, 10, 12, 456);
    int id = TimerCreate(CLOCK_MONOTONIC, &ev);
    CHECK(id > 0);
    struct _itimer delay = { .nsec = 2000000 };
    CHECK(TimerSettime(id, 0, &delay, 0) == 0);
    CHECK(MsgReceive(channel, &pulse, sizeof(pulse), 0) == 0);
    CHECK(pulse.code == 12 && pulse.value.sival_int == 456);
    CHECK(TimerDestroy(id) == 0);
    CHECK(TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, 0, &delay.nsec, 0) == 0);
    CHECK(MsgReceive(channel, &pulse, sizeof(pulse), 0) == -ETIMEDOUT);

    uint64_t time = 9000000000ULL, now;
    CHECK(nsk_clock_realtime(&time, 0) == 0);
    CHECK(nsk_clock_realtime(0, &now) == 0 && now >= time && now - time < 10000000);

    /* Exercise a second comparator through the driver's interrupt API. */
    SIGEV_PULSE_INIT(&ev, coid, 10, 13, 789);
    int irq = InterruptAttachEvent(32 + 34, &ev, NSK_INTR_FLAGS_EDGE);
    CHECK(irq == 66);
    rv_test_alarm(1);
    for (int i = 0; i < 2; i++) {
        uint64_t start = ClockTime();
        CHECK(MsgReceive(channel, &pulse, sizeof(pulse), 0) == 0);
        CHECK(ClockTime() - start >= 1000000);
        CHECK(pulse.code == 13 && pulse.value.sival_int == 789);
        rv_test_alarm(0);
        if (!i) {
            CHECK(nsk_runmask(2) == 1);    /* driver migrates between interrupts */
            CHECK(InterruptUnmask(irq, irq) == 0);
            rv_test_alarm(1);
        }
    }
    CHECK(InterruptDetach(irq) == 0);
    CHECK(nsk_runmask(1) == 2);
}

static void *worker(void *arg)
{
    CHECK(local == 17 && !zero);
    local = zero = 23;
    int request;
    int id = MsgReceive(channel, &request, sizeof(request), 0);
    CHECK(id > 0 && request == 42);
    int reply = request + 1;
    CHECK(MsgReply(id, 7, &reply, sizeof(reply)) == 0);
    struct _pulse pulse;
    CHECK(MsgReceive(channel, &pulse, sizeof(pulse), 0) == 0);
    CHECK(pulse.code == 9 && pulse.value.sival_int == 123);
    progress = 1;
    while (progress == 1) {}
    CHECK(local == 23 && zero == 23);
    return arg;
}

#define LINE 128
#define HISTORY 8
static char history[HISTORY][LINE];
static unsigned saved;                  /* commands stored so far */

static void remember(const char *line)
{
    if (saved && !strcmp(history[(saved - 1) % HISTORY], line)) return;
    memcpy(history[saved++ % HISTORY], line, strlen(line) + 1);
}

/* Replace the line on the terminal and in the buffer. */
static unsigned recall(char *line, unsigned n, const char *text)
{
    while (n--) kprintf("\b \b");
    kprintf("%s", text);
    n = strlen(text);
    memcpy(line, text, n + 1);
    return n;
}

/* /etc/init.sh of the image, the kit's own (boards/s31/<kit>.init.sh), as
 * on the other boards: one console command a line, and # at the start of
 * a line or after a space begins a comment, unless it is in quotes. */
static void run_script(const char *path)
{
    struct ifs_entry e;
    if (ifs_lookup(path, &e) || !S_ISREG(e.mode)) return;
    const char *s = (const char *)e.data, *end = s + e.size;
    while (s < end) {
        char line[LINE];
        unsigned n = 0, quoted = 0, comment = 0;
        for (; s < end && *s != '\n'; ++s) {
            if (*s == '"') quoted = !quoted;
            if (*s == '#' && !quoted && (!n || line[n-1] == ' ')) comment = 1;
            if (!comment && *s != '\r' && n < LINE - 1 && (n || *s != ' ')) line[n++] = *s;
        }
        if (s < end) ++s;
        while (n && line[n-1] == ' ') --n;
        line[n] = 0;
        if (!n) continue;
        kprintf("%s: %s\n", path, line);         /* a screen without a keyboard shows how far it came */
        shell_command(line);
    }
}

/* A small UART monitor, using the same IRQ-to-pulse path as a driver. */
static void monitor(void)
{
    struct sigevent ev;
    int chid = ChannelCreate(0);
    int coid = ConnectAttach(0, 0, chid, 0, 0);
    SIGEV_PULSE_INIT(&ev, coid, 10, 1, 0);
    int irq = InterruptAttachEvent(32 + 9, &ev, 0);
    CHECK(irq > 0);
    int serial = io_open("/dev/ser1");
    CHECK(serial > 0);
    rv_uart_rx_enable();
    char line[LINE];
    unsigned n = 0, back = 0, escape = 0;   /* back: 1 is the last command */
    kprintf("nsk> ");
    for (;;) {
        struct _pulse pulse;
        CHECK(MsgReceive(chid, &pulse, sizeof(pulse), 0) == 0);
        char input[128];
        int count;
        while ((count = io_read(serial, input, sizeof(input))) > 0) for (int i = 0; i < count; ++i) {
            unsigned c = (uint8_t)input[i];
            /* Arrow keys send ESC [ A or ESC O A. Swallow other sequences. */
            if (c == 27) {
                escape = 1;
            } else if (escape == 1) {
                escape = c == '[' || c == 'O' ? 2 : 0;
            } else if (escape == 2) {
                if (c < 0x40 || c > 0x7e) continue;
                escape = 0;
                unsigned kept = saved < HISTORY ? saved : HISTORY;
                if (c == 'A' && back < kept) back++;
                else if (c == 'B' && back) back--;
                else continue;
                n = recall(line, n, back ? history[(saved - back) % HISTORY] : "");
            } else if (c == '\r' || c == '\n') {
                if (!n)
                    continue;
                line[n] = 0;
                kprintf("\n");
                remember(line);         /* shell_command() cuts the line up */
                shell_command(line);
                n = back = 0;
                kprintf("nsk> ");
            } else if ((c == 8 || c == 127) && n) {
                n--;
                kprintf("\b \b");
            } else if (c >= 32 && c < 127 && n < sizeof(line) - 1) {
                line[n++] = c;
                uart_putc(c);
            }
        }
        if (count < 0)                  /* the console must survive its server saying no */
            kprintf("monitor: reading /dev/ser1 failed (%d)\n", count);
        CHECK(InterruptUnmask(irq, irq) == 0);
    }
}

/* Both cores must make progress. Check memory visibility in both directions
 * with the synchronization flags in internal SRAM, outside the cache. */
static unsigned request_seq, response_seq;

static void *peer(void *arg)
{
    CHECK(nsk_runmask(2) == 1);
    CHECK(nsk_cpu() == 1);
    for (unsigned i = 1; i <= 256; i++) {
        while (__atomic_load_n(&request_seq, __ATOMIC_ACQUIRE) != i) {}
        CHECK(*shared == i);
        *shared = ~i;
        __atomic_store_n(&response_seq, i, __ATOMIC_RELEASE);
    }
    for (int n = 0; n < 32; ++n) {
        int value;
        int id = MsgReceive(channel, &value, sizeof(value), 0);
        CHECK(id > 0 && value == n);
        CHECK(MsgReply(id, 100 + n, 0, 0) == 0);
    }
    return arg;
}

static void *external_stack(void *arg)
{
    volatile unsigned marker = 0x12345678;
    CHECK((uintptr_t)&marker >= PSRAM_BASE);
    CHECK(nsk_runmask(2) == 1);
    CHECK(marker == 0x12345678 && local == 17);
    return 0;
}

static void test_smp(void)
{
    unsigned internal;
    if (!ram_bytes)
        shared = &internal;
    channel = ChannelCreate(0);
    int coid = ConnectAttach(0, 0, channel, 0, 0);
    CHECK(coid > 0);
    int tid = ThreadCreate(0, peer, 0, 0);
    CHECK(tid > 0);
    for (unsigned i = 1; i <= 256; i++) {
        *shared = i;
        __atomic_store_n(&request_seq, i, __ATOMIC_RELEASE);
        while (__atomic_load_n(&response_seq, __ATOMIC_ACQUIRE) != i) {}
        CHECK(*shared == ~i);
    }
    for (int n = 0; n < 32; ++n)
        CHECK(MsgSend(coid, &n, sizeof(n), 0, 0) == 100 + n);
    CHECK(ThreadJoin(tid, 0) == 0);
    CHECK(ConnectDetach(coid) == 0);
    CHECK(ChannelDestroy(channel) == 0);
    if (ram_bytes) {
        uint64_t flags = irq_save();
        kernel_lock();
        kfree((void *)shared);
        size_t available = kheap_free();
        kernel_unlock();
        irq_restore(flags);
        CHECK(available >= ram_bytes);

        /* Larger than the internal SRAM heap. Exercise the normal stack
         * allocator, TLS, migration and reclamation in external memory. */
        struct _thread_attr attr = { .__stacksize = 512 * 1024 };
        tid = ThreadCreate(0, external_stack, 0, &attr);
        CHECK(tid > 0 && ThreadJoin(tid, 0) == 0);
        kprintf("PSRAM stack OK\n");
    }
    shared = 0;
    kprintf("2 CPUs online, shared memory OK\n");
}

/* Submit distinct jobs from each hart to the same worker. When available,
 * put CPU1's client buffers and reply on its external stack. */
static void *accel_client(void *arg)
{
    unsigned hart = (uintptr_t)arg;
    CHECK(nsk_runmask(1u << hart) >= 0);
    _Alignas(16) int8_t samples[256];
    if (hart && ram_bytes) CHECK((uintptr_t)samples >= PSRAM_BASE);
    for (int i = 1; i <= 8; ++i) {
        int value = hart ? -2*i : i;
        memset(samples, value, sizeof(samples));
        int64_t result;
        CHECK(s31_dot_i8(samples, samples, sizeof(samples), &result) == 0);
        CHECK(result == 256 * value * value);
    }
    return 0;
}

static void *test(void *arg)
{
    CHECK(nsk_runmask(2) == 3);
    CHECK(nsk_cpu() == 1);
    CHECK(nsk_runmask(1) == 2);
    CHECK(nsk_cpu() == 0);
    kprintf("SMP migration OK\n");
    test_smp();
    CHECK(gettid() == __tls()->__tid);
    CHECK(local == 17 && !zero);
    local = zero = 42;
    channel = ChannelCreate(0);
    CHECK(channel > 0);
    int coid = ConnectAttach(0, 0, channel, 0, 0);
    CHECK(coid > 0);
    int tid = ThreadCreate(0, worker, (void *)99, 0);
    CHECK(tid > 0);
    int request = 42, reply = 0;
    CHECK(MsgSend(coid, &request, sizeof(request), &reply, sizeof(reply)) == 7);
    CHECK(reply == 43);
    CHECK(MsgSendPulse(coid, 10, 9, 123) == 0);
    kprintf("IPC OK\n");
    uint64_t start = ClockTime();
    CHECK(nanosleep_ns(5000000) == 0);
    CHECK(ClockTime() - start >= 4000000);
    CHECK(progress == 1);
    progress = 2;
    void *result;
    CHECK(ThreadJoin(tid, &result) == 0 && result == (void *)99);
    CHECK(local == 42 && zero == 42);
    kprintf("preemption and TLS OK\n");
    test_sync();
    kprintf("priority inheritance OK\n");
    test_timers(coid);
    kprintf("timers and IRQ pulses OK\n");
    CHECK(ConnectDetach(coid) == 0);
    CHECK(ChannelDestroy(channel) == 0);
    CHECK(ifs_init() == 0);
    CHECK(services_start() == 0);
    CHECK(debug_start() == 0);
    CHECK(accel_start() == 0);
    CHECK(accel_test() == 0);
    struct _thread_attr attr = { .__stacksize = ram_bytes ? 512 * 1024 : DEFAULT_STACK };
    int client = ThreadCreate(0, accel_client, (void *)1, &attr);
    CHECK(client > 0);
    accel_client(0);
    CHECK(ThreadJoin(client, 0) == 0);
    kprintf("Dual-core accelerator clients OK\n");
    kprintf("Mounted IFS (%u bytes) on %s\n", ifs_size(), KIT_NAME);
    char startup[] = "cat /etc/motd";
    shell_command(startup);
    kprintf("NSK ESP32-S31 PASS\n");
    shell_command("free");
#if defined(NSK_WIFI) && !defined(ESP32SIM_RAW_PSRAM)
    wifi_auto();
#endif
    run_script("/etc/init.sh");
    monitor();
    return 0;
}

void rv_boot(void)
{
    rv_end_flashboot();
    kprintf("NSK " NSK_VERSION " RV32 " BOARD_NAME "\n");
#if defined(NSK_WIFI) && !defined(ESP32SIM_RAW_PSRAM)
    int net = net_present();
#else
    int net = 0;
#endif
#ifndef NSK_TFLM
    if (net)                            /* the radio needs a fast bus */
#endif
        kprintf("CPU %u MHz\n", rv_cpu_320mhz());
    ram_bytes = rv_psram_bytes = rv_psram_init();
    kprintf("PSRAM %u MiB\n", ram_bytes >> 20);
    unsigned reserved = PROGRAM_SIZE + (net ? NET_SIZE : 0);
    /* PSRAM too small for the program areas is no PSRAM: "ram_bytes -= reserved" would wrap, and the heap
     * and the programs would be put past its end. */
    if (ram_bytes <= reserved) {
        if (ram_bytes)
            kprintf("PSRAM smaller than the %u KiB set aside for programs: not used\n", reserved >> 10);
        ram_bytes = rv_psram_bytes = 0;
    } else {
        ram_bytes -= reserved;
    }
    kernel_lock();
    kernel_init();
    if (ram_bytes) {
        kheap_add_psram(PSRAM_BASE + reserved, ram_bytes);
        shared = kmalloc(ram_bytes - 64);
        CHECK((uintptr_t)shared >= PSRAM_BASE);
    }
    timer_init();
    CHECK(rv_start_secondary());
    CHECK(kthread_create(test, 0, 0, 10, SCHED_RR, "monitor") > 0);
    kernel_start();
}
