/* errno is per thread, kept in the thread's TLS block (see neutrino.h). */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#include "neutrino.h"

/* The errors the kernel and the servers return are in neutrino.h. The rest
 * of POSIX's names are here, so that portable code (and C++'s std::errc)
 * finds them; nothing in NSK returns these yet. */
#define E2BIG           7
#define ECHILD          10
#define EACCES          13
#define EXDEV           18
#define EMFILE          24
#define ENOTTY          25
#define ETXTBSY         26
#define EFBIG           27
#define EMLINK          31
#define EDOM            33
#define ENOMSG          35
#define EIDRM           36
#define ENOLCK          46
#define ECANCELED       47
#define ENOTSUP         48
#define EOWNERDEAD      58
#define ENOLINK         67
#define EBADMSG         77
#define ENAMETOOLONG    78
#define EOVERFLOW       79
#define EILSEQ          88
#define ELOOP           90
#define ENOTEMPTY       93
#define ENOTRECOVERABLE 95
#define EALREADY        237
#define EDESTADDRREQ    239
#define EPROTOTYPE      241
#define ENOPROTOOPT     242
#define EPROTONOSUPPORT 243
#define ENETDOWN        250
#define ENETRESET       252
#ifdef __cplusplus
}
#endif
