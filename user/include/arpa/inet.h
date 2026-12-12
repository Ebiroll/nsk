#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#include <netinet/in.h>

#define INADDR_NONE ((in_addr_t)0xffffffff)
in_addr_t inet_addr(const char *dotted);            /* "10.0.2.2" -> network order */
char     *inet_ntoa(struct in_addr in);             /* into a per-thread buffer */
int       inet_pton(int af, const char *src, void *dst);                    /* AF_INET only */
const char *inet_ntop(int af, const void *src, char *dst, socklen_t size);  /* AF_INET only */
#ifdef __cplusplus
}
#endif
