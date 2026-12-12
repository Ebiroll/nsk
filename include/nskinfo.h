/* What `ps` needs: a look at the kernel's threads, names and counters.
 * NSK-specific; QNX offers this through the /proc filesystem and devctl. */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#include "neutrino.h"

struct nsk_thread_info {
    int         tid, pid;           /* pid 0: a kernel thread */
    int         prio, base_prio, policy, state;
    unsigned    stack_kb;
    int         has_fp;
    uint64_t    cpu_ms;
    char        name[16];
    int         cpu;                /* the CPU it runs on, or last ran on */
    unsigned    runmask;            /* the CPUs it may run on, a bit each */
};

struct nsk_name_info {
    char        path[32];
    int         chid;
    int         pid;                /* owner; 0: a kernel thread */
};

struct nsk_sys_info {
    uint64_t    thread_switches, fp_switches;
    uint64_t    heap_free_kb, heap_kb, pages_free;
    int         max_threads, max_names;
    uint64_t    pages_total;        /* the page pool: what processes can get, in 4 KiB pages */
    unsigned    online_cpus;        /* a bit per CPU that runs threads */
};

#define NSK_INFO_THREAD 0           /* index = slot 0 .. max_threads - 1; -ESRCH if empty */
#define NSK_INFO_NAME   1           /* index = slot 0 .. max_names - 1;   -ESRCH if empty */
#define NSK_INFO_SYS    2

static inline int nsk_info(int kind, int index, void *buf)
{ return (int)__kercall(__KER_NSK_INFO, kind, index, (long)buf, 0, 0); }

static inline const char *nsk_state_name(int state)
{
    static const char *const names[] = {
        "DEAD", "RUNNING", "READY", "SEND", "REPLY", "RECEIVE", "NANOSLEEP", "JOIN",
        "ZOMBIE", "MUTEX", "CONDVAR", "SEM", "STOPPED",
    };
    return state >= 0 && state < (int)(sizeof(names) / sizeof(names[0])) ? names[state] : "?";
}
#ifdef __cplusplus
}
#endif
