/* The socket service of io-net: /dev/socket. See sock.c. */
#pragma once
#include "neutrino.h"

void sock_message(int rcvid, const struct _msg_info *info, void *msg);
void sock_gone(int coid);               /* the client closed, or its process ended */
int  sock_count(void);
void sock_poll(void);                   /* answer select() calls that are ready or timed out */
