/*
 * probe: reads one device register and, if that did not kill it, says so by
 * registering the name /dev/probe for a moment. Reading a device that is
 * not there (the Pi 5's RP1 chip when the firmware has not set PCIe up) is
 * a fault; done in a process of its own, that costs only this process.
 * init uses it to decide whether the network process gets a real driver.
 *
 * arg0 = physical address of the register (privileged).
 */
#ifdef __USAGE
%C - read one device register in a process of its own (used by init)

runio %C <physical address>
If the read does not fault, /dev/probe appears for a moment.
#endif
#include <unistd.h>
#include <sys/mman.h>
#include <nsk.h>
#include "neutrino.h"

int main(void)
{
    uint64_t addr = (uint64_t)__nsk_arg[0];
    volatile uint32_t *page = mmap_device_memory(0, 0x1000, PROT_READ | PROT_NOCACHE, 0, addr & ~0xfffUL);
    if ((void *)page == MAP_FAILED)
        return 1;
    uint32_t value = page[(addr & 0xfff) / 4];                  /* the read that may fault */
    if (value == 0 || value == 0xffffffffu || value == 0xdeaddeadu)
        return 2;                                               /* nothing answers there */
    int chid = ChannelCreate(0);
    if (chid < 0 || nsk_path_attach("/dev/probe", chid) < 0)
        return 3;
    usleep(500000);
    return 0;
}
