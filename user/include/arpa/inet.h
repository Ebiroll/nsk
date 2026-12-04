#pragma once
#include <netinet/in.h>

#define INADDR_NONE ((in_addr_t)0xffffffff)
in_addr_t inet_addr(const char *dotted);            /* "10.0.2.2" -> network order */
char     *inet_ntoa(struct in_addr in);             /* into a per-thread buffer */
