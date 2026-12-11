/*
 * devthames: the C7x DSP cores of TI's J722S (AM67A, the BeagleY-AI) as
 * compute accelerators, after Linux's accel/thames driver.
 *
 * This is the first step of it: bring the cores up and attach to them.
 *   1. Ask TI's system firmware (TI-SCI, through the secure proxy) for
 *      control of a core's processor.
 *   2. Load the core's firmware, an ELF file, into the memory reserved
 *      for it, and tell the system firmware where it starts.
 *   3. Switch the core's device on: it comes out of reset and runs.
 *   4. Write a challenge into the block of memory the core shares with us,
 *      ring its mailbox doorbell, and wait for the firmware to echo the
 *      challenge. Its handshake record then says what it can do.
 *   5. Register /dev/thames; reading it gives the state of the cores.
 * Jobs (buffers, page tables for the DSP, the ring) are the next step.
 *
 * What Linux does in four drivers is in this one program: ti_sci and
 * ti-msgmgr (system firmware), ti_k3_dsp_remoteproc (load and start),
 * omap-mailbox (doorbells) and thames (the handshake). Addresses, device
 * and processor numbers are those of Linux's k3-j722s device tree.
 *
 *   arg0 = which cores, a bit each (0: both)
 *   arg1 = 1: load the firmware anew even if a core already answers
 */
#ifdef __USAGE
%C - Thames: start the C7x DSP cores (BeagleY-AI) and attach to their firmware

runio %C [cores [reload]]
    cores    1: the first core, 2: the second, 0 or 3: both (default)
    reload   1: stop a core that is running and load its firmware anew

The firmware files, j722s-c71_0-fw and j722s-c71_1-fw, are looked for in
/sd/lib/firmware, /sd, /lib/firmware and /proc/boot.
"cat /dev/thames" shows what the cores answered.
#endif
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <nsk.h>
#include "neutrino.h"
#include "iomsg.h"
#include "thames/thames_abi.h"

/* ---- what the board has (Linux: k3-j722s-main.dtsi, k3-am67a-beagley-ai.dts) ---- */

#define SPROXY_DATA     0x4d000000UL    /* secure proxy: a page of registers a thread */
#define SPROXY_RT       0x4a600000UL
#define SCI_THREAD_RX   12              /* the threads of host 12, the main processor's */
#define SCI_THREAD_TX   13              /* operating system */
#define SCI_HOST        12
#define JTAGID          0x43000014UL
#define JTAG_PART_J722S 0xbba0

struct core_desc {
    const char *name, *firmware;
    unsigned    sci_device, sci_processor;
    uint64_t    mailbox;                /* the mailbox cluster the core's queues are in */
    int         irq;                    /* its interrupt for our user, 0 */
    unsigned    tx_fifo, rx_fifo;
    uint64_t    ipc, ipc_size;          /* the block shared with the firmware */
    uint64_t    mem, mem_size;          /* where the firmware is loaded */
    uint64_t    l2sram;
};

static const struct core_desc descs[] = {
    { "7e000000.dsp", "j722s-c71_0-fw", 208, 0x30, 0x29020000, 32 + 108, 2, 3,
      0xa3000000, 0x100000, 0xa3100000, 0xf00000, 0x7e000000 },
    { "7e200000.dsp", "j722s-c71_1-fw", 268, 0x31, 0x29030000, 32 + 109, 4, 5,
      0xa4000000, 0x100000, 0xa4100000, 0xf00000, 0x7e200000 },
};
#define NCORES (sizeof(descs) / sizeof(descs[0]))

enum core_state { CORE_UNUSED, CORE_FAILED, CORE_ATTACHED };

struct core {
    const struct core_desc *d;
    enum core_state state;
    const char *why;                    /* CORE_FAILED: what went wrong */
    int started;                        /* we loaded and started it (else: found running) */
    volatile uint32_t *mbox;
    volatile struct thames_ipc *ipc;
    struct thames_handshake hs;         /* copied once, after the echo */
    int irq_id;
    unsigned doorbells;
};
static struct core cores[NCORES];

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/* ---- TI-SCI: messages to the system firmware (Linux: ti_sci.c, ti-msgmgr.c) ---- */

#define SCI_WORDS               15      /* a secure proxy message: 60 bytes */
#define SCI_VERSION             0x0002
#define SCI_SET_DEVICE_STATE    0x0200
#define SCI_GET_DEVICE_STATE    0x0201
#define SCI_PROC_REQUEST        0xc000
#define SCI_PROC_SET_CONFIG     0xc100
#define SCI_REQ_ACK             (1u << 1)   /* answer when done; in an answer: done, not refused */
#define SCI_DEVICE_EXCLUSIVE    (1u << 10)
#define SCI_STATE_OFF           0
#define SCI_STATE_ON            2

struct sci_hdr { uint16_t type; uint8_t host, seq; uint32_t flags; };

static volatile uint32_t *sp_data, *sp_rt;     /* thread 12's page, then thread 13's */
static uint8_t sci_seq;

#define SP_STATUS(t)    sp_rt[((t) - SCI_THREAD_RX) * 0x400]
#define SP_DATA(t, i)   sp_data[((t) - SCI_THREAD_RX) * 0x400 + 1 + (i)]
#define SP_COUNT        0xffu
#define SP_ERROR        (1u << 31)

/* Send a request and wait for its answer. The words are written and read
 * one register after the other: the last one sends, or frees, the message.
 * Returns 0, or -errno (-EIO: the firmware refused, -ETIMEDOUT: silence). */
static int sci(unsigned type, uint32_t flags, const void *body, unsigned body_len,
               void *answer, unsigned answer_len)
{
    uint32_t w[SCI_WORDS] = { 0 };
    struct sci_hdr h = { (uint16_t)type, SCI_HOST, ++sci_seq, flags | SCI_REQ_ACK };

    if (sizeof(h) + body_len > sizeof(w) || answer_len > sizeof(w))
        return -EINVAL;
    memcpy(w, &h, sizeof(h));
    memcpy((char *)w + sizeof(h), body, body_len);

    if ((SP_STATUS(SCI_THREAD_TX) | SP_STATUS(SCI_THREAD_RX)) & SP_ERROR)
        return -EIO;
    while (SP_STATUS(SCI_THREAD_RX) & SP_COUNT)         /* an answer nobody waited for */
        for (unsigned i = 0; i < SCI_WORDS; i++)
            (void)SP_DATA(SCI_THREAD_RX, i);
    for (uint64_t t0 = now_ms(); !(SP_STATUS(SCI_THREAD_TX) & SP_COUNT); usleep(1000))
        if (now_ms() - t0 > 1000)
            return -ETIMEDOUT;                          /* no room to send */
    for (unsigned i = 0; i < SCI_WORDS; i++)
        SP_DATA(SCI_THREAD_TX, i) = w[i];

    for (uint64_t t0 = now_ms();; usleep(200)) {
        if (SP_STATUS(SCI_THREAD_RX) & SP_COUNT) {
            for (unsigned i = 0; i < SCI_WORDS; i++)
                w[i] = SP_DATA(SCI_THREAD_RX, i);
            memcpy(&h, w, sizeof(h));
            if (h.seq == sci_seq)
                break;                                  /* else: the answer to an older request */
        } else if (now_ms() - t0 > 3000) {
            return -ETIMEDOUT;
        }
    }
    if (answer)
        memcpy(answer, w, answer_len);
    return h.flags & SCI_REQ_ACK ? 0 : -EIO;
}

static int sci_set_device(unsigned id, unsigned state)
{
    struct { uint32_t id, reserved; uint8_t state; } __attribute__((packed)) m = { id, 0, (uint8_t)state };
    return sci(SCI_SET_DEVICE_STATE, state == SCI_STATE_ON ? SCI_DEVICE_EXCLUSIVE : 0, &m, sizeof(m), 0, 0);
}

/* 1: the device is on, 0: off, < 0: no answer. */
static int sci_device_is_on(unsigned id)
{
    struct { struct sci_hdr h; uint32_t loss, resets; uint8_t programmed, current; } __attribute__((packed)) a;
    uint32_t m = id;
    int r = sci(SCI_GET_DEVICE_STATE, 0, &m, sizeof(m), &a, sizeof(a));
    return r ? r : a.current == 1;
}

/* ---- the firmware file (Linux: remoteproc's ELF loader) ---- */

struct elf_header {
    uint8_t  ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};
struct elf_segment {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
};
#define PT_LOAD 1

static int read_at(int fd, uint64_t offset, void *buf, size_t n)
{
    if (lseek(fd, (off_t)offset, SEEK_SET) < 0)
        return -1;
    for (size_t done = 0; done < n;) {
        long r = read(fd, (char *)buf + done, n - done);
        if (r <= 0)
            return -1;
        done += (size_t)r;
    }
    return 0;
}

static int open_firmware(const char *name, char *path, size_t path_size)
{
    static const char *const dirs[] = { "/sd/lib/firmware", "/sd", "/lib/firmware", "/proc/boot" };
    for (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        snprintf(path, path_size, "%s/%s", dirs[i], name);
        int fd = open(path, O_RDONLY);
        if (fd >= 0)
            return fd;
    }
    return -1;
}

/* Copy the file's loadable segments to where they say they belong, which
 * must be the core's own memory. Returns NULL and the entry point, or
 * what is wrong. */
static const char *load_firmware(const struct core_desc *d, uint64_t *entry)
{
    static uint8_t chunk[16384];
    struct elf_header eh;
    char path[64];
    const char *bad = 0;
    uint64_t loaded = 0;

    int fd = open_firmware(d->firmware, path, sizeof(path));
    if (fd < 0)
        return "no firmware file";
    if (read_at(fd, 0, &eh, sizeof(eh)) || memcmp(eh.ident, "\177ELF", 4) ||
        eh.ident[4] != 2 || eh.ident[5] != 1 || eh.phentsize != sizeof(struct elf_segment) ||
        !eh.phnum || eh.phnum > 64)
        bad = "the firmware file is not a 64-bit little-endian ELF file";
    for (unsigned i = 0; !bad && i < eh.phnum; i++) {
        struct elf_segment s;
        if (read_at(fd, eh.phoff + i * sizeof(s), &s, sizeof(s))) {
            bad = "the firmware file is cut short";
        } else if (s.type != PT_LOAD || !s.memsz) {
            continue;
        } else if (s.filesz > s.memsz || s.paddr < d->mem || s.memsz > d->mem_size ||
                   s.paddr - d->mem > d->mem_size - s.memsz) {
            printf("thames: %s: segment %u of %s, 0x%lx bytes at 0x%lx, is outside the core's memory (0x%lx, 0x%lx bytes)\n",
                   d->name, i, path, (unsigned long)s.memsz, (unsigned long)s.paddr,
                   (unsigned long)d->mem, (unsigned long)d->mem_size);
            bad = "a segment of the firmware is outside the core's memory";
        } else {
            uint8_t *to = mmap_device_memory(0, s.memsz, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, s.paddr);
            if (to == MAP_FAILED) {
                bad = "the core's memory cannot be mapped";
                break;
            }
            for (uint64_t done = 0; !bad && done < s.filesz;) {
                size_t n = s.filesz - done < sizeof(chunk) ? (size_t)(s.filesz - done) : sizeof(chunk);
                if (read_at(fd, s.offset + done, chunk, n))
                    bad = "the firmware file is cut short";
                else
                    memcpy(to + done, chunk, n);
                done += n;
            }
            memset(to + s.filesz, 0, s.memsz - s.filesz);
            loaded += s.filesz;
        }
    }
    close(fd);
    if (!bad && !loaded)
        bad = "the firmware file has nothing to load";
    if (!bad && (eh.entry & 0x1fffff))
        bad = "the firmware's entry point is not on a 2 MiB boundary";
    if (!bad) {
        printf("thames: %s: %s loaded, %lu bytes, entry 0x%lx\n", d->name, path,
               (unsigned long)loaded, (unsigned long)eh.entry);
        *entry = eh.entry;
    }
    return bad;
}

/* ---- the mailbox (Linux: omap-mailbox.c) ---- */

#define MBOX_MESSAGE(f)     (0x040 / 4 + (f))
#define MBOX_FIFOSTATUS(f)  (0x080 / 4 + (f))   /* 1: full */
#define MBOX_MSGSTATUS(f)   (0x0c0 / 4 + (f))   /* messages waiting */
#define MBOX_IRQSTATUS      (0x104 / 4)         /* user 0's */
#define MBOX_IRQENABLE_SET  (0x108 / 4)
#define MBOX_NEWMSG(f)      (1u << (2 * (f)))
#define DOORBELL            1u

static void doorbell(struct core *c)
{
    for (int i = 0; i < 1000 && c->mbox[MBOX_FIFOSTATUS(c->d->tx_fifo)]; i++)
        usleep(100);                            /* full: the core has not taken the last ones */
    c->mbox[MBOX_MESSAGE(c->d->tx_fifo)] = DOORBELL;
}

/* The core rang: take its messages, which say only "look at the memory". */
static void doorbell_rx(struct core *c)
{
    while (c->mbox[MBOX_MSGSTATUS(c->d->rx_fifo)]) {
        (void)c->mbox[MBOX_MESSAGE(c->d->rx_fifo)];
        c->doorbells++;
    }
    c->mbox[MBOX_IRQSTATUS] = MBOX_NEWMSG(c->d->rx_fifo);
}

/* ---- the handshake (Linux: thames_core.c) ---- */

/* The shared memory may hold what a firmware before this boot wrote, so a
 * fresh number has to come back. 0 when it did within the time given. */
static int challenge(struct core *c, unsigned wait_ms)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    static uint64_t salt = 0x9e3779b97f4a7c15ULL;
    salt = salt * 6364136223846793005ULL + (uint64_t)ts.tv_nsec + 1442695040888963407ULL;
    uint64_t value = salt | 1;                  /* never 0 */

    c->ipc->ring.challenge = value;
    __asm__ volatile("dsb sy" ::: "memory");    /* the challenge before the doorbell */
    doorbell(c);
    for (uint64_t t0 = now_ms(); c->ipc->handshake.challenge_echo != value; usleep(10000))
        if (now_ms() - t0 > wait_ms)
            return -ETIMEDOUT;
    return 0;
}

static const char *read_handshake(struct core *c)
{
    static char text[96];
    memcpy(&c->hs, (void *)&c->ipc->handshake, sizeof(c->hs));
    const struct thames_handshake *h = &c->hs;

    if (THAMES_ABI_VERSION_MAJOR(h->abi_version) != THAMES_ABI_MAJOR) {
        snprintf(text, sizeof(text), "its firmware's interface is version %u.%u.%u, ours %u.%u.%u",
                 THAMES_ABI_VERSION_MAJOR(h->abi_version), THAMES_ABI_VERSION_MINOR(h->abi_version),
                 THAMES_ABI_VERSION_PATCH(h->abi_version), THAMES_ABI_MAJOR, THAMES_ABI_MINOR, THAMES_ABI_PATCH);
        return text;
    }
    if (h->ipc_address != c->d->ipc) {
        snprintf(text, sizeof(text), "its firmware was linked for shared memory at 0x%lx, not 0x%lx",
                 (unsigned long)h->ipc_address, (unsigned long)c->d->ipc);
        return text;
    }
    if (h->hardware_id != THAMES_HW_J722S_C7524)
        return "its firmware is for other hardware";
    if (!h->dru_channel_count || !h->dru_queue_depth || !h->dru_channel_stride || !h->timestamp_hz ||
        !h->asid_bits || h->asid_bits > 16)
        return "its firmware reports no DMA channels, clock or address space ids";
    if (!h->transfer_table_pool_size || (h->transfer_table_pool_size & (THAMES_ABI_LINE_SIZE - 1)) ||
        offsetof(struct thames_ipc, transfer_table_pool) + h->transfer_table_pool_size > c->d->ipc_size)
        return "its firmware's transfer table pool does not fit the shared memory";
    return 0;
}

static const char *bring_up(struct core *c, int reload)
{
    const struct core_desc *d = c->d;
    uint8_t processor = (uint8_t)d->sci_processor;
    uint64_t entry = 0;
    const char *bad;

    c->mbox = mmap_device_memory(0, 0x200, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, d->mailbox);
    c->ipc = mmap_device_memory(0, d->ipc_size, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, d->ipc);
    if ((void *)c->mbox == MAP_FAILED || (void *)c->ipc == MAP_FAILED)
        return "its mailbox or shared memory cannot be mapped";

    if (sci(SCI_PROC_REQUEST, 0, &processor, 1, 0, 0))
        return "the system firmware does not give us the processor";
    int on = sci_device_is_on(d->sci_device);
    if (on < 0)
        return "the system firmware does not say whether the core is on";

    if (on && !reload && challenge(c, 2000) == 0) {
        printf("thames: %s was running already\n", d->name);
    } else {
        if (on) {
            printf("thames: %s is on%s: stopping it\n", d->name, reload ? "" : " but does not answer");
            if (sci_set_device(d->sci_device, SCI_STATE_OFF))
                return "the system firmware does not stop the core";
        }
        if ((bad = load_firmware(d, &entry)))
            return bad;
        struct { uint8_t processor; uint32_t boot_lo, boot_hi, set, clear; } __attribute__((packed)) cfg =
            { processor, (uint32_t)entry, (uint32_t)(entry >> 32), 0, 0 };
        if (sci(SCI_PROC_SET_CONFIG, 0, &cfg, sizeof(cfg), 0, 0))
            return "the system firmware does not take the boot address";
        if (sci_set_device(d->sci_device, SCI_STATE_ON))
            return "the system firmware does not start the core";
        c->started = 1;
        if (challenge(c, 5000))
            return "started, but its firmware did not answer the challenge within 5 s";
    }
    return read_handshake(c);
}

/* ---- /dev/thames ---- */

static unsigned status_text(char *out, size_t size)
{
    unsigned n = 0;
    for (unsigned i = 0; i < NCORES && n < size; i++) {
        struct core *c = &cores[i];
        const struct thames_handshake *h = &c->hs;
        if (c->state == CORE_UNUSED)
            continue;
        if (c->state == CORE_FAILED) {
            n += (unsigned)snprintf(out + n, size - n, "core %u  %s  not attached: %s\n", i, c->d->name, c->why);
            continue;
        }
        n += (unsigned)snprintf(out + n, size - n,
            "core %u  %s  attached (%s), firmware interface %u.%u.%u, hardware id %u\n"
            "        DMA: %u channels from %u, %u deep, 0x%x apart; address space ids: %u bits\n"
            "        clock %u Hz; transfer table pool 0x%x bytes; doorbells from the core: %u\n",
            i, c->d->name, c->started ? "started here" : "found running",
            THAMES_ABI_VERSION_MAJOR(h->abi_version), THAMES_ABI_VERSION_MINOR(h->abi_version),
            THAMES_ABI_VERSION_PATCH(h->abi_version), h->hardware_id,
            h->dru_channel_count, h->dru_kernel_channel_first, h->dru_queue_depth, h->dru_channel_stride,
            h->asid_bits, h->timestamp_hz, h->transfer_table_pool_size, c->doorbells);
    }
    return n < size ? n : (unsigned)size - 1;
}

#define PULSE_DOORBELL  1
#define NOPEN           8
static struct { int pid, coid; unsigned offset; } opens[NOPEN];

static unsigned *offset_of(const struct _msg_info *info, int make)
{
    int spare = -1;
    for (int i = 0; i < NOPEN; i++) {
        if (opens[i].pid == info->pid && opens[i].coid == info->coid)
            return &opens[i].offset;
        if (!opens[i].pid && spare < 0)
            spare = i;
    }
    if (!make || spare < 0)
        return 0;
    opens[spare].pid = info->pid;
    opens[spare].coid = info->coid;
    opens[spare].offset = 0;
    return &opens[spare].offset;
}

int main(void)
{
    unsigned which = (unsigned)__nsk_arg[0] & 3;
    int reload = (int)(__nsk_arg[1] & 1);
    if (!which)
        which = 3;

    volatile uint32_t *jtag = mmap_device_memory(0, 4, PROT_READ | PROT_NOCACHE, 0, JTAGID & ~0xfffUL);
    sp_data = mmap_device_memory(0, 0x2000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0,
                                 SPROXY_DATA + SCI_THREAD_RX * 0x1000);
    sp_rt = mmap_device_memory(0, 0x2000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0,
                               SPROXY_RT + SCI_THREAD_RX * 0x1000);
    if ((void *)jtag == MAP_FAILED || (void *)sp_data == MAP_FAILED || (void *)sp_rt == MAP_FAILED) {
        printf("thames: cannot map the registers (start it with runio)\n");
        return 1;
    }
    uint32_t id = jtag[(JTAGID & 0xfff) / 4];
    if (((id >> 12) & 0xffff) != JTAG_PART_J722S) {
        printf("thames: this is not a J722S (JTAG id 0x%08x)\n", id);
        return 1;
    }

    struct { struct sci_hdr h; char text[32]; uint16_t revision; uint8_t major, minor; } __attribute__((packed)) v;
    int r = sci(SCI_VERSION, 0, 0, 0, &v, sizeof(v));
    if (r) {
        printf("thames: the system firmware does not answer (%s)\n",
               r == -ETIMEDOUT ? "no reply on the secure proxy" : "error");
        return 1;
    }
    v.text[sizeof(v.text) - 1] = 0;
    printf("thames: system firmware '%s', interface %u.%u\n", v.text, v.major, v.minor);

    int chid = ChannelCreate(0);
    int coid = ConnectAttach(0, 0, chid, 0, 0);
    if (chid < 0 || coid < 0)
        return 2;
    pthread_setname_np(0, "devthames");

    unsigned attached = 0;
    for (unsigned i = 0; i < NCORES; i++) {
        struct core *c = &cores[i];
        c->d = &descs[i];
        if (!(which & (1u << i)))
            continue;
        c->why = bring_up(c, reload);
        c->state = c->why ? CORE_FAILED : CORE_ATTACHED;
        if (c->why) {
            printf("thames: %s: %s\n", c->d->name, c->why);
            continue;
        }
        printf("thames: %s attached: firmware interface %u.%u.%u, %u DMA channels\n", c->d->name,
               THAMES_ABI_VERSION_MAJOR(c->hs.abi_version), THAMES_ABI_VERSION_MINOR(c->hs.abi_version),
               THAMES_ABI_VERSION_PATCH(c->hs.abi_version), c->hs.dru_channel_count);
        attached++;

        struct sigevent ev;
        SIGEV_PULSE_INIT(&ev, coid, 21, PULSE_DOORBELL, (int)i);
        c->irq_id = InterruptAttachEvent(c->d->irq, &ev, 0);
        if (c->irq_id >= 0) {
            doorbell_rx(c);
            c->mbox[MBOX_IRQENABLE_SET] = MBOX_NEWMSG(c->d->rx_fifo);
        } else {
            printf("thames: %s: interrupt %d is taken; its doorbells will not be seen\n", c->d->name, c->d->irq);
        }
    }
    if (!attached) {
        printf("thames: no core attached\n");
        return 3;
    }
    if (nsk_path_attach("/dev/thames", chid) < 0) {
        printf("thames: /dev/thames is taken\n");
        return 4;
    }
    printf("thames: %u core%s, /dev/thames\n", attached, attached == 1 ? "" : "s");
    SchedSet(0, 0, SCHED_FIFO, 21);

    static union {
        uint16_t        type;
        struct _pulse   pulse;
        struct _io_read rd;
        char            raw[sizeof(struct _io_connect) + IO_PATH_MAX];
    } msg;
    static char text[1024];

    for (;;) {
        struct _msg_info info;
        int rcvid = MsgReceive(chid, &msg, sizeof(msg), &info);

        if (rcvid == 0) {
            if (msg.pulse.code == PULSE_DOORBELL && (unsigned)msg.pulse.value.sival_int < NCORES) {
                struct core *c = &cores[msg.pulse.value.sival_int];
                doorbell_rx(c);
                InterruptUnmask(c->d->irq, c->irq_id);
            }
        } else if (rcvid < 0) {
            return 5;
        } else if (msg.type == _IO_CONNECT) {
            MsgReply(rcvid, offset_of(&info, 1) ? 0 : -EBUSY, 0, 0);
        } else if (msg.type == _IO_CLOSE) {
            unsigned *o = offset_of(&info, 0);
            if (o)
                memset((char *)o - offsetof(__typeof__(opens[0]), offset), 0, sizeof(opens[0]));
            MsgReply(rcvid, 0, 0, 0);
        } else if (msg.type == _IO_READ) {
            unsigned *o = offset_of(&info, 0), len = status_text(text, sizeof(text));
            unsigned at = o ? *o : 0, n = at < len ? len - at : 0;
            if (n > msg.rd.nbytes)
                n = msg.rd.nbytes;
            if (o)
                *o = at + n;
            MsgReply(rcvid, n, text + at, n);
        } else {
            MsgError(rcvid, ENOSYS);
        }
    }
}
