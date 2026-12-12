#pragma once
#ifdef __cplusplus
extern "C" {
#endif
/* NSK has no signals: the names, for code that includes this header and
   does not depend on them. */
typedef int sig_atomic_t;
#define SIGINT  2
#define SIGPIPE 13
#define SIGTERM 15
#ifdef __cplusplus
}
#endif
