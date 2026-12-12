/* sem_t, sem_init, sem_wait, sem_post */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#include "sync.h"
#include <time.h>
int sem_timedwait(sem_t *s, const struct timespec *abstime);   /* 0, or ETIMEDOUT */
#ifdef __cplusplus
}
#endif
