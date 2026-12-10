/*
 * gemstat: the Raspberry Pi 5's Ethernet MAC (Cadence GEM, in RP1) as the
 * hardware counts: frames sent and received, and every kind of error. For
 * finding out where frames are lost. The counters clear when read, so each
 * run shows what happened since the one before.
 *
 * arg0 = the MAC's register base (0: 0x1c00100000, as the firmware maps RP1).
 * arg1 = not 0: also append the lines to /sd/gemstat.log, with this number
 *        as a tag (for when the network is too bad to carry the output).
 * Reads only registers that are safe to read next to the running driver
 * (not the interrupt status, which clears on read).
 */
#ifdef __USAGE
%C - Raspberry Pi 5: the Ethernet MAC's frame and error counters since the last run

runio %C [register base [tag]]      (default 0x1c00100000)
With a tag (not 0) the lines also go to /sd/gemstat.log.
#endif
#include <stdarg.h>
#include <stdio.h>
#include <sys/mman.h>
#include <nsk.h>

static FILE *logf;

static void out(const char *fmt, ...)
{
    char line[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    fputs(line, stdout);
    if (logf)
        fputs(line, logf);
}

int main(void)
{
    uint64_t base = (uint64_t)__nsk_arg[0] ? (uint64_t)__nsk_arg[0] : 0x1c00100000UL;
    volatile uint32_t *r = mmap_device_memory(0, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, base);
    if ((void *)r == MAP_FAILED) {
        printf("gemstat: cannot map %lx\n", (unsigned long)base);
        return 1;
    }
    if (__nsk_arg[1] && (logf = fopen("/sd/gemstat.log", "a")) != 0)
        fprintf(logf, "--- %ld, up %lu ms\n", (long)__nsk_arg[1], (unsigned long)(ClockTime() / 1000000));
    static const struct { unsigned off; const char *name; } c[] = {
        { 0x108, "frames sent" }, { 0x134, "tx underruns" }, { 0x138, "single collisions" },
        { 0x13c, "multiple collisions" }, { 0x140, "excessive collisions" }, { 0x144, "late collisions" },
        { 0x148, "deferred" }, { 0x14c, "carrier sense errors" },
        { 0x158, "frames received" }, { 0x184, "undersize" }, { 0x188, "oversize" }, { 0x18c, "jabbers" },
        { 0x190, "FCS errors" }, { 0x194, "length errors" }, { 0x198, "symbol errors" },
        { 0x19c, "alignment errors" }, { 0x1a0, "no receive buffer" }, { 0x1a4, "receive overruns" },
        { 0x1a8, "IP checksum errors" }, { 0x1ac, "TCP checksum errors" }, { 0x1b0, "UDP checksum errors" },
    };
    out("gemstat: NCR %08x NCFGR %08x NSR %08x TSR %08x RSR %08x IMR %08x\n",
           r[0x00 / 4], r[0x04 / 4], r[0x08 / 4], r[0x14 / 4], r[0x20 / 4], r[0x30 / 4]);
    out("gemstat: receive ring at %08x, transmit ring at %08x\n", r[0x18 / 4], r[0x1c / 4]);
    for (unsigned i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
        uint32_t v = r[c[i].off / 4];
        if (v || c[i].off == 0x108 || c[i].off == 0x158)
            out("gemstat: %-22s %u\n", c[i].name, v);
    }
    if (logf)
        fclose(logf);
    return 0;
}
