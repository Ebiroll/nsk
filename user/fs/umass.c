/*
 * A USB disk (mass storage class, bulk-only transport, SCSI commands) as
 * the file server's block device: the same sd_init/sd_read/sd_write that
 * sdhci.c and dwmmc.c give for an SD card, here over io-usb, the USB
 * server (usbdi.h). With main.c and FatFs this is devb-umass, which serves
 * the drive's first FAT partition as /usb.
 *
 * A command is three bulk transfers: the command block (31 bytes out), the
 * data, and the status (13 bytes in). Data read moves in transfers of up to
 * 64 KiB (IO_USB_BULK_IN_MAX), data written in ones of 4 KiB, each one
 * message to io-usb, which does it by DMA and sleeps until the
 * controller's interrupt: nothing here polls.
 *
 * Written from the USB Mass Storage Class Bulk-Only Transport 1.0
 * specification and the SCSI commands a disk must have (SBC, SPC).
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <nsk.h>
#include "usbdi.h"
#include "sdhci.h"

#define ME              "devb-umass"
#define CBW_SIGNATURE   0x43425355u     /* "USBC" */
#define CSW_SIGNATURE   0x53425355u     /* "USBS" */
#define MAX_SECTORS     2048            /* in one READ(10) or WRITE(10): 1 MiB, as Linux does at super speed */
#define MIN_AHEAD       128             /* the least that is read ahead: 64 KiB */
#define BEHIND_SECTORS  128             /* writes are gathered to 64 KiB: inside a longer command this stick takes
                                           data no faster (8 MB/s), and less is at risk */

struct cbw {                            /* command block wrapper, 31 bytes */
    uint32_t signature, tag, data_len;
    uint8_t  flags, lun, cb_len;
    uint8_t  cb[16];
} __attribute__((packed));

struct csw {                            /* command status wrapper, 13 bytes */
    uint32_t signature, tag, residue;
    uint8_t  status;                    /* 0 good, 1 failed (ask with REQUEST SENSE), 2 phase error */
} __attribute__((packed));

static int usb = -1, dev;
static uint8_t ep_in, ep_out;
static uint32_t next_tag = 1;
static uint64_t sectors;
static struct usb_device_info found;

static unsigned le16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

/* An endpoint that stalled: clear the halt in the device (io-usb has reset
 * its own side already). */
static void clear_halt(uint8_t ep)
{
    usbd_control(usb, dev, 0x02, 1, 0, ep, 0, 0);
}

/* One SCSI command with its data. Returns 0, 1 if the device said the
 * command failed, or a negative error if the transport did. */
static int scsi(const uint8_t *cb, unsigned cb_len, void *data, unsigned len, int in)
{
    struct cbw c;
    struct csw s;
    memset(&c, 0, sizeof(c));
    c.signature = CBW_SIGNATURE;
    c.tag = next_tag++;
    c.data_len = len;
    c.flags = in ? 0x80 : 0;
    c.cb_len = (uint8_t)cb_len;
    memcpy(c.cb, cb, cb_len);
    long r = usbd_bulk(usb, dev, ep_out, &c, sizeof(c), 5000);
    if (r != (long)sizeof(c)) {
        printf(ME ": command %02x: sending it failed (%ld)\n", cb[0], r);
        return r < 0 ? (int)r : -EIO;
    }

    uint8_t *p = data;
    for (unsigned done = 0; done < len; ) {
        const unsigned most = in ? IO_USB_BULK_IN_MAX : IO_USB_BULK_OUT_MAX;
        unsigned chunk = len - done < most ? len - done : most;
        r = usbd_bulk(usb, dev, in ? ep_in : ep_out, p + done, chunk, 10000);
        if (r < 0) {                            /* a stall: the status says why */
            if (r != -EIO - 6)                  /* 6: a stall, the usual way to say "no" */
                printf(ME ": command %02x: data failed after %u of %u bytes (%ld)\n", cb[0], done, len, r);
            clear_halt(in ? ep_in : ep_out);
            break;
        }
        done += (unsigned)r;
        if ((unsigned)r < chunk)
            break;                              /* the device had less */
    }

    r = usbd_bulk(usb, dev, ep_in, &s, sizeof(s), 10000);
    if (r < 0) {                                /* the status may be tried once more after a stall */
        clear_halt(ep_in);
        r = usbd_bulk(usb, dev, ep_in, &s, sizeof(s), 10000);
    }
    if (r != (long)sizeof(s) || s.signature != CSW_SIGNATURE || s.tag != c.tag) {
        printf(ME ": command %02x: no status (%ld)\n", cb[0], r);
        return -EIO;
    }
    return s.status == 0 ? 0 : s.status == 1 ? 1 : -EIO;
}

/* Why the last command failed: sense key << 16 | ASC << 8 | ASCQ. */
static uint32_t request_sense(void)
{
    uint8_t cb[6] = { 0x03, 0, 0, 0, 18, 0 }, sense[18];
    memset(sense, 0, sizeof(sense));
    if (scsi(cb, 6, sense, sizeof(sense), 1) < 0)
        return 0xffffff;
    return (uint32_t)(sense[2] & 15) << 16 | sense[12] << 8 | sense[13];
}

/* The mass storage interface in a configuration descriptor: its two bulk
 * endpoints, their packet sizes and (USB 3) bursts. */
struct found_if { uint8_t config, in, out, uas; unsigned in_mps, out_mps, in_burst, out_burst; };

static int find_interface(const uint8_t *cfg, unsigned total, struct found_if *f)
{
    int inside = 0;
    uint8_t last = 0;
    memset(f, 0, sizeof(*f));
    f->config = cfg[5];
    for (unsigned at = 0; at + 2 <= total && cfg[at]; at += cfg[at])           /* does it offer UAS as well (protocol 0x62)? */
        if (cfg[at + 1] == 4 && cfg[at] >= 9 && cfg[at + 5] == 8 && cfg[at + 7] == 0x62)
            f->uas = 1;
    for (unsigned at = 0; at + 2 <= total && cfg[at]; at += cfg[at]) {
        const uint8_t *d = cfg + at;
        if (d[1] == 4) {                        /* interface: class 8, SCSI, bulk-only */
            if (inside && f->in && f->out)
                break;
            inside = d[0] >= 9 && d[5] == 8 && d[6] == 6 && d[7] == 0x50;
        } else if (d[1] == 5 && inside && d[0] >= 7 && (d[3] & 3) == 2) {       /* a bulk endpoint */
            last = d[2];
            if (d[2] & 0x80)
                f->in = d[2], f->in_mps = le16(d + 4), f->in_burst = 1;
            else
                f->out = d[2], f->out_mps = le16(d + 4), f->out_burst = 1;
        } else if (d[1] == 0x30 && inside && d[0] >= 6 && last) {               /* its SuperSpeed companion */
            if (last & 0x80)
                f->in_burst = d[2] + 1u;
            else
                f->out_burst = d[2] + 1u;
        }
    }
    return f->in && f->out ? 0 : -1;
}

/* Look for a disk on every controller's server and make it ours. */
static int offers_uas;
static int find_disk(int controller, struct found_if *f)
{
    static uint8_t cfg[1024];
    usb = usbd_connect(controller);
    if (usb < 0)
        return -1;
    struct usb_device_info list[16];
    int n = usbd_list(usb, list, 16);
    for (int i = 0; i < n; i++) {
        if (list[i].cls == 9 || list[i].owner_pid)
            continue;                           /* a hub, or another driver's device */
        unsigned total;
        if (usbd_attach(usb, list[i].dev) < 0)
            continue;
        if (usbd_control(usb, list[i].dev, 0x80, 6, 2 << 8, 0, cfg, 9) >= 0 &&
            (total = le16(cfg + 2)) <= sizeof(cfg) &&
            usbd_control(usb, list[i].dev, 0x80, 6, 2 << 8, 0, cfg, (uint16_t)total) >= 0 &&
            !find_interface(cfg, total, f)) {
            offers_uas = f->uas;
            dev = list[i].dev;
            found = list[i];
            return 0;
        }
        usbd_detach(usb, list[i].dev);          /* not a disk */
    }
    usbd_disconnect(usb);
    usb = -1;
    return -1;
}

/* reg_base: which USB server (/dev/io-usb<n>); the clock is not used.
 * Returns 0, -1 without a server or a disk, or a negative step number. */
int sd_init(uint64_t reg_base, uint32_t clock_hz)
{
    struct found_if f;
    (void)clock_hz;
    int first = (int)reg_base, last = (int)reg_base;
    if (reg_base >= USBD_CONTROLLERS)
        first = 0, last = USBD_CONTROLLERS - 1;
    int c = first;
    while (c <= last && find_disk(c, &f))
        c++;
    if (c > last) {
        printf(ME ": no USB disk found (is io-usb running? \"usb\" lists the devices)\n");
        return -1;
    }
    if (usbd_control(usb, dev, 0x00, 9, f.config, 0, 0, 0) < 0)                 /* SET_CONFIGURATION */
        return -2;
    if (usbd_open_pipe(usb, dev, f.in, f.in_mps, f.in_burst) < 0 ||
        usbd_open_pipe(usb, dev, f.out, f.out_mps, f.out_burst) < 0)
        return -3;
    ep_in = f.in, ep_out = f.out;

    uint8_t inq[36], cb[10];
    memset(inq, 0, sizeof(inq));
    memset(cb, 0, sizeof(cb));
    cb[0] = 0x12, cb[4] = sizeof(inq);                                          /* INQUIRY */
    if (scsi(cb, 6, inq, sizeof(inq), 1) < 0)
        return -4;

    /* TEST UNIT READY: a drive just plugged in or reset says "not ready"
     * or "medium may have changed" a few times first. */
    int ready = 0;
    for (int i = 0; i < 50 && !ready; i++) {
        memset(cb, 0, sizeof(cb));
        int r = scsi(cb, 6, 0, 0, 0);
        if (r < 0)
            return -5;
        if (r == 0)
            ready = 1;
        else if ((request_sense() >> 16) == 2)                                  /* not ready: wait */
            usleep(100000);
    }
    if (!ready)
        return -6;

    uint8_t cap[8];
    memset(cb, 0, sizeof(cb));
    cb[0] = 0x25;                                                               /* READ CAPACITY(10) */
    if (scsi(cb, 10, cap, sizeof(cap), 1))
        return -7;
    if (be32(cap + 4) != 512) {
        printf(ME ": blocks of %u bytes: only 512 are handled\n", be32(cap + 4));
        return -8;
    }
    sectors = (uint64_t)be32(cap) + 1;

    char vendor[9], product[17];
    memcpy(vendor, inq + 8, 8), vendor[8] = 0;
    memcpy(product, inq + 16, 16), product[16] = 0;
    printf(ME ": %04x:%04x \"%s\" \"%s\", %lu MB, %s speed, bulk-only%s, on /dev/io-usb%d\n", found.vendor, found.product,
           vendor, product, (unsigned long)(sectors / 2048), found.speed == 4 ? "super" : found.speed == 3 ? "high" : "full",
           offers_uas ? " (it offers UAS too, which is not used)" : " (it offers no UAS)", c);
    return 0;
}

uint64_t sd_sectors(void) { return sectors; }

/* Read-ahead: FatFs reads a file one cluster at a time (16 KiB here), each
 * a command of its own, and a command costs about as much for 64 KiB as
 * for 16. So a short read fetches more from there on, and what follows is
 * served from that: MIN_AHEAD sectors at first, and twice as much each
 * time the next read goes on where a run ended, up to MAX_SECTORS, so
 * that a small file costs a small read and a big one is read in commands
 * of 1 MiB. Two runs of sectors are kept, so that the allocation table
 * and the file's data do not push each other out; the one used longest
 * ago is replaced, and a write into a run throws it away. */
#define RUNS 2
static struct run {
    uint8_t data[MAX_SECTORS * 512];
    uint32_t at;
    unsigned n;
    unsigned long used;
} runs[RUNS];
static unsigned long run_clock;

static int rw(int write, uint32_t sector, uint8_t *buf, unsigned count);

static int read_ahead(uint32_t sector, uint8_t *buf, unsigned count)
{
    struct run *r = 0, *old = &runs[0], *before = 0;

    if (count >= MAX_SECTORS)
        return rw(0, sector, buf, count);
    for (int i = 0; i < RUNS; i++) {
        if (runs[i].n && sector >= runs[i].at && sector + count <= runs[i].at + runs[i].n)
            r = &runs[i];
        if (runs[i].n && sector == runs[i].at + runs[i].n)
            before = &runs[i];                  /* this read goes on where that run ended */
        if (!runs[i].n || (old->n && runs[i].used < old->used))
            old = &runs[i];
    }
    if (!r) {
        unsigned n = before ? before->n * 2 : MIN_AHEAD;
        if (n > MAX_SECTORS)
            n = MAX_SECTORS;
        if (n < count)
            n = count;
        if ((uint64_t)sector + n > sectors)
            n = (unsigned)(sectors - sector);
        r = before ? before : old;              /* what went before has been read: its place is free */
        r->n = 0;
        if (n < count || rw(0, sector, r->data, n))
            return rw(0, sector, buf, count);   /* at the disk's end, or an error: just what was asked for */
        r->at = sector, r->n = n;
    }
    r->used = ++run_clock;
    memcpy(buf, r->data + (size_t)(sector - r->at) * 512, (size_t)count * 512);
    return 0;
}

static int rw(int write, uint32_t sector, uint8_t *buf, unsigned count)
{
    while (count) {
        unsigned n = count < MAX_SECTORS ? count : MAX_SECTORS;
        uint8_t cb[10] = { write ? 0x2a : 0x28, 0, (uint8_t)(sector >> 24), (uint8_t)(sector >> 16),
                           (uint8_t)(sector >> 8), (uint8_t)sector, 0, (uint8_t)(n >> 8), (uint8_t)n, 0 };
        int r = scsi(cb, 10, buf, n * 512, !write);
        if (r == 1) {                           /* e.g. "medium may have changed" after a reset: once more */
            request_sense();
            r = scsi(cb, 10, buf, n * 512, !write);
        }
        if (r)
            return -1;
        sector += n, buf += n * 512, count -= n;
    }
    return 0;
}

/* Write-behind: FatFs also writes a file one cluster at a time, and each
 * command costs the stick about half a millisecond whatever its size. So
 * writes that follow one another are gathered into one command of
 * BEHIND_SECTORS. What is gathered goes to the disk when it is full, when a
 * write starts elsewhere, when a read needs it, and at sd_sync(), which
 * FatFs calls for fsync() and close(). Small writes elsewhere (the
 * allocation table, a directory) go straight to the disk. */
static uint8_t behind[BEHIND_SECTORS * 512];
static uint32_t behind_at;
static unsigned behind_n;

static int behind_flush(void)
{
    unsigned n = behind_n;
    behind_n = 0;
    return n ? rw(1, behind_at, behind, n) : 0;
}

int sd_sync(void)
{
    return behind_flush();
}

int sd_read(uint32_t sector, uint8_t *buf, unsigned count)
{
    if (behind_n && sector < behind_at + behind_n && sector + count > behind_at && behind_flush())
        return -1;
    return read_ahead(sector, buf, count);
}

int sd_write(uint32_t sector, const uint8_t *buf, unsigned count)
{
    for (int i = 0; i < RUNS; i++)
        if (runs[i].n && sector < runs[i].at + runs[i].n && sector + count > runs[i].at)
            runs[i].n = 0;
    if (behind_n && sector == behind_at + behind_n && behind_n + count <= BEHIND_SECTORS) {
        memcpy(behind + (size_t)behind_n * 512, buf, (size_t)count * 512);     /* it goes on */
        behind_n += count;
        return behind_n == BEHIND_SECTORS ? behind_flush() : 0;
    }
    if (behind_n && sector < behind_at + behind_n && sector + count > behind_at && behind_flush())
        return -1;                              /* into what is gathered: that first */
    if (count < 8 || count >= BEHIND_SECTORS)
        return rw(1, sector, (uint8_t *)buf, count);    /* metadata, or a command's worth already */
    if (behind_flush())                         /* a new run starts here */
        return -1;
    memcpy(behind, buf, (size_t)count * 512);
    behind_at = sector, behind_n = count;
    return 0;
}
