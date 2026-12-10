/*
 * devtest: checks what a privileged process may and may not do, then takes
 * one message and exits without answering it, holding a name, a channel
 * and an interrupt. The kernel has to clean all of that up; init checks.
 *   arg0 = physical address of the kernel image (must not be mappable),
 *          with a free interrupt number in its low 12 bits
 *   arg1 = connection for progress pulses
 */
#ifdef __USAGE
%C - what a privileged process may and may not do (run by init's tests)

runio %C <kernel image address | free irq> <pulse connection>
#endif
#include <errno.h>
#include <sys/mman.h>
#include <nsk.h>
#include "neutrino.h"

int main(void)
{
    int note = (int)__nsk_arg[1];
    struct sigevent ev;
    char buf[8];
    uint64_t kernel_pa = (uint64_t)__nsk_arg[0] & ~0xfffUL;
    int TEST_IRQ = (int)(__nsk_arg[0] & 0xfff);

    errno = 0;
    void *ram = mmap_device_memory(0, 4096, PROT_READ | PROT_WRITE, 0, kernel_pa);
    if (ram != MAP_FAILED || errno != EINVAL)
        return 1;                               /* unprivileged (EPERM), or RAM got mapped */

    /* DMA memory: contiguous, readable and writable, physical address known */
    uint64_t phys = 0, phys2 = 0;
    volatile uint32_t *dma = nsk_dma_alloc(3 * 4096, &phys);
    volatile uint32_t *dma2 = nsk_dma_alloc(100, &phys2);
    if (dma == MAP_FAILED || dma2 == MAP_FAILED || !phys || (phys & 0xfff) ||
        phys2 != phys + 3 * 4096 || dma[0] != 0 || dma[3071] != 0)
        return 4;
    dma[0] = 0x12345678;
    dma[3071] = 0x9abcdef0;                     /* last word of the third page */
    if (dma[0] != 0x12345678 || dma[3071] != 0x9abcdef0 ||
        MsgSendPulse(note, 10, 0, 0) != 0 ||
        MsgSend(note, (void *)dma, 8, 0, 0) != -EFAULT)        /* not usable as a message */
        return 5;
    errno = 0;
    if (nsk_dma_alloc(0, &phys) != MAP_FAILED || errno != EINVAL)
        return 6;

    int chid = ChannelCreate(0);
    int coid = ConnectAttach(0, 0, chid, 0, 0);
    SIGEV_PULSE_INIT(&ev, coid, 10, 1, 0);
    int ok = nsk_path_attach("/dev/test", chid) == 0 &&
             nsk_path_attach("/dev/test", chid) == -EEXIST &&
             nsk_path_attach("dev/test2", chid) == -EINVAL &&
             nsk_path_attach("/dev/test3", 999) == -ESRCH &&
             InterruptAttachEvent(TEST_IRQ, &ev, 0) == TEST_IRQ &&
             InterruptAttachEvent(TEST_IRQ, &ev, 0) == -EBUSY &&
             InterruptUnmask(TEST_IRQ, TEST_IRQ) == 0 &&
             InterruptUnmask(TEST_IRQ - 1, 0) == -EINVAL;       /* not ours */
    MsgSendPulse(note, 10, ok ? 1 : 3, 0);

    int rcvid = MsgReceive(chid, buf, sizeof(buf), 0);          /* init's message */
    MsgSendPulse(note, 10, rcvid > 0 ? 2 : 3, 0);
    return 0;                                   /* the client is still waiting for a reply */
}
