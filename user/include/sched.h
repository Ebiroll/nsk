#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#include "neutrino.h"               /* SCHED_FIFO, SCHED_RR, struct sched_param */
int sched_yield(void);
#ifdef __cplusplus
}
#endif
