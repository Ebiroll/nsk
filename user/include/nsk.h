/* What the kernel hands a new process: _start(arg0, arg1). Both are free
 * for whoever starts the program; a driver gets its register base and
 * interrupt number this way, the self tests a connection for progress
 * pulses in arg1. */
#pragma once
#include "neutrino.h"        /* the kernel calls: MsgSend, nsk_run, nsk_cpu, ... */

extern long __nsk_arg[2];
extern int  __stdio_fd;         /* the terminal, opened by the start-up code; -1 if absent */
