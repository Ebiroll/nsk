/*
 * dumper: writes a core file when a process faults, as QNX's dumper does.
 * The kernel stops a faulting process that has no debugger and sends this
 * program a pulse; it writes /sd/core/<name>.core and then ends the
 * process, and saves the system log, which holds the kernel's report of
 * the fault, as /sd/log/<name>.log. At start it saves the boot log as
 * /sd/log/boot.log (the previous one becomes boot.old.log).
 * On the PC, after fetching the core file:
 *     gdb-multiarch build/rpi4/user/<name> <name>.core
 * shows where it died, with backtrace, variables and all threads.
 *
 * The file is an ELF core as Linux writes them for aarch64: a PT_NOTE with
 * one NT_PRSTATUS per thread (the faulting thread first), then the
 * process's memory as PT_LOAD segments. Without an SD card nothing is
 * written.
 */
#ifdef __USAGE
%C - writes a core file when a process faults (started by init)

%C
Cores go to /sd/core/<name>.core, the system log to /sd/log/<name>.log.
On the PC: gdb-multiarch build/<board>/user/<name> <name>.core
#endif
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <nsk.h>
#include "nskinfo.h"

#define CORE_DIR        "/sd/core"      /* both are created when first needed */
#define LOG_DIR         "/sd/log"
#define MAX_SEGS        48
#define MAX_THREADS_OUT 16
#define MAX_BYTES       (8u << 20)      /* of memory per core file */

struct elf_hdr {
    uint8_t  ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};
struct elf_phdr {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
};
/* One note: NT_PRSTATUS, name "CORE", Linux's struct elf_prstatus for aarch64. */
struct prstatus_note {
    uint32_t namesz, descsz, type;
    char     name[8];
    struct {
        int32_t  si_signo, si_code, si_errno;
        int16_t  cursig, pad0;
        uint64_t sigpend, sighold;
        int32_t  pid, ppid, pgrp, sid;
        uint64_t times[8];
        uint64_t reg[34];               /* x0-x30, sp, pc, pstate */
        int32_t  fpvalid, pad1;
    } __attribute__((packed)) d;
} __attribute__((packed));                  /* no padding between the name and the data */
_Static_assert(sizeof(struct prstatus_note) == 412, "note layout");
_Static_assert(sizeof(((struct prstatus_note *)0)->d) == 392, "elf_prstatus layout");

static struct { uint64_t start, len; } seg[MAX_SEGS];

/* The system log, as it is now, into a file in LOG_DIR. */
static void save_log(const char *name)
{
    char path[64], buf[256];
    uint64_t pos = 0;
    long n;
    mkdir(LOG_DIR, 0755);
    snprintf(path, sizeof(path), LOG_DIR "/%s.log", name);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd < 0)
        return;
    while ((n = nsk_log_read(&pos, buf, sizeof(buf))) > 0)
        if (write(fd, buf, (size_t)n) != n)
            break;
    close(fd);
}

static int put(int fd, const void *data, size_t n)
{
    return write(fd, data, n) == (long)n ? 0 : -1;
}

static void dump(int pid)
{
    struct nsk_dbg_status st;
    struct nsk_sys_info sys;
    struct nsk_thread_info ti;
    struct nsk_dbg_regs regs;
    static uint8_t buf[1024];
    char path[64];
    int tids[MAX_THREADS_OUT], nt = 0, nseg = 0;
    uint64_t va = 0, total = 0;

    if (nsk_debug(NSK_DBG_STATUS, pid, (long)&st, 0, 0) || !st.stopped)
        return;

    /* the threads, the one that faulted first: gdb shows that one */
    if (st.tid)
        tids[nt++] = st.tid;
    nsk_info(NSK_INFO_SYS, 0, &sys);
    for (int i = 0; i < sys.max_threads && nt < MAX_THREADS_OUT; i++)
        if (!nsk_info(NSK_INFO_THREAD, i, &ti) && ti.pid == pid && ti.tid != st.tid)
            tids[nt++] = ti.tid;

    /* the memory: runs of mapped pages */
    while (!nsk_debug(NSK_DBG_NEXTPAGE, pid, (long)va, (long)&va, 0) && total < MAX_BYTES) {
        if (nseg && seg[nseg - 1].start + seg[nseg - 1].len == va) {
            seg[nseg - 1].len += 4096;
        } else {
            if (nseg == MAX_SEGS)
                break;
            seg[nseg].start = va;
            seg[nseg++].len = 4096;
        }
        total += 4096;
        va += 4096;
    }

    mkdir(CORE_DIR, 0755);
    snprintf(path, sizeof(path), CORE_DIR "/%s.core", st.name);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd < 0) {
        printf("dumper: pid %d (%s) faulted; no core file, cannot create %s\n", pid, st.name, path);
        nsk_kill(pid);
        return;
    }

    struct elf_hdr eh;
    memset(&eh, 0, sizeof(eh));
    memcpy(eh.ident, "\177ELF\2\1\1", 7);           /* 64-bit, little endian */
    eh.type = 4;                                    /* ET_CORE */
    eh.machine = 183;                               /* EM_AARCH64 */
    eh.version = 1;
    eh.phoff = sizeof(eh);
    eh.ehsize = sizeof(eh);
    eh.phentsize = sizeof(struct elf_phdr);
    eh.phnum = (uint16_t)(1 + nseg);
    int bad = put(fd, &eh, sizeof(eh));

    uint64_t off = sizeof(eh) + (uint64_t)(1 + nseg) * sizeof(struct elf_phdr);
    struct elf_phdr ph;
    memset(&ph, 0, sizeof(ph));
    ph.type = 4;                                    /* PT_NOTE */
    ph.offset = off;
    ph.filesz = (uint64_t)nt * sizeof(struct prstatus_note);
    bad |= put(fd, &ph, sizeof(ph));
    off += ph.filesz;
    for (int i = 0; i < nseg; i++) {
        memset(&ph, 0, sizeof(ph));
        ph.type = 1;                                /* PT_LOAD */
        ph.flags = 7;
        ph.offset = off;
        ph.vaddr = seg[i].start;
        ph.filesz = ph.memsz = seg[i].len;
        ph.align = 4096;
        bad |= put(fd, &ph, sizeof(ph));
        off += seg[i].len;
    }
    for (int i = 0; i < nt; i++) {
        struct prstatus_note n;
        memset(&n, 0, sizeof(n));
        n.namesz = 5;
        n.descsz = sizeof(n.d);
        n.type = 1;                                 /* NT_PRSTATUS */
        memcpy(n.name, "CORE", 5);
        n.d.si_signo = n.d.cursig = (int16_t)st.signal;
        n.d.pid = tids[i];                          /* gdb's thread id */
        n.d.ppid = pid;
        if (!nsk_debug(NSK_DBG_GETREGS, pid, tids[i], (long)&regs, 0))
            memcpy(n.d.reg, &regs, sizeof(n.d.reg));
        bad |= put(fd, &n, sizeof(n));
    }
    for (int i = 0; i < nseg && !bad; i++)
        for (uint64_t done = 0; done < seg[i].len && !bad; done += sizeof(buf)) {
            if (nsk_debug(NSK_DBG_READ, pid, (long)(seg[i].start + done), (long)buf, sizeof(buf)))
                memset(buf, 0, sizeof(buf));
            bad = put(fd, buf, sizeof(buf));
        }
    bad |= close(fd) < 0;
    nsk_kill(pid);
    save_log(st.name);                              /* with the kernel's report of this fault */
    if (bad)
        printf("dumper: pid %d (%s) faulted; writing %s failed (error %d)\n", pid, st.name, path, errno);
    else
        printf("dumper: pid %d (%s) faulted (signal %d at %lx); %s, %lu bytes, %d thread%s; "
               "log in " LOG_DIR "/%s.log\n",
               pid, st.name, st.signal, (unsigned long)st.addr, path, (unsigned long)off, nt,
               nt == 1 ? "" : "s", st.name);
}

int main(void)
{
    int chid = ChannelCreate(0);
    int coid = ConnectAttach(0, 0, chid, 0, 0);
    pthread_setname_np(0, "dumper");
    if (chid < 0 || coid < 0 || nsk_debug(NSK_DBG_ATTACH, 0, coid, 0, 0))
        return 1;

    /* Keep this boot's log on the card, and the one before it. */
    for (int i = 0; i < 50; i++) {
        int fd = open("/sd", O_RDONLY);             /* wait for the card server */
        if (fd >= 0) {
            close(fd);
            usleep(300000);                         /* let the last boot messages in */
            mkdir(LOG_DIR, 0755);
            rename(LOG_DIR "/boot.log", LOG_DIR "/boot.old.log");
            save_log("boot");
            break;
        }
        usleep(100000);
    }
    for (;;) {
        struct _pulse pulse;
        if (MsgReceive(chid, &pulse, sizeof(pulse), 0) == 0 && pulse.code == NSK_PULSE_STOPPED)
            dump(pulse.value.sival_int);
    }
}
