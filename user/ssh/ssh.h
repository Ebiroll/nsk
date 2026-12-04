/* sshd's protocol side: see ssh.c. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <pthread.h>

struct sha256 { uint32_t h[8]; uint64_t len; uint8_t buf[64]; };
void sha256_init(struct sha256 *c);
void sha256_update(struct sha256 *c, const void *data, size_t n);
void sha256_final(struct sha256 *c, uint8_t out[32]);
void chacha20_xor(const uint8_t key[32], const uint8_t nonce[8], uint64_t counter,
                  uint8_t *data, size_t n);
void randombytes(unsigned char *out, unsigned long long n);
int  ssh_random_is_weak(void);

#define SSH_IN_MAX      16384       /* the largest packet we take */
#define SSH_DATA_MAX    8192        /* channel data per packet, as we tell the client */

struct ssh {
    int             sock;
    pthread_mutex_t out_lock;       /* one packet at a time goes out */
    uint32_t        seq_in, seq_out;
    int             enc_in, enc_out;
    uint8_t         key_in[64], key_out[64];
    uint8_t         session_id[32];
    uint32_t        remote_chan, remote_maxpkt;
    volatile uint32_t remote_window;
    uint32_t        consumed;       /* received since our last window adjust */
    int             pty;            /* the client asked for a terminal: we echo */
    int             dead;
    char            user[32];
    uint8_t         in[4 + SSH_IN_MAX + 16];
    uint8_t         out[4 + SSH_DATA_MAX + 64 + 16];
};

extern uint8_t ssh_host_pk[32], ssh_host_sk[64];
extern const char *const ssh_key_files[];       /* where authorized keys are looked for; ends in NULL */
extern int ssh_need_key;                        /* 0: anyone may log in */

/* Everything up to a running session: key exchange, login, the channel and
 * the request for a shell. 0, or -1 with the connection to be closed. */
int  ssh_handshake(struct ssh *s, int sock);
/* The next data from the client's keyboard. >0 bytes, 0 nothing for the
 * terminal this time, -1 the session is over. */
long ssh_read(struct ssh *s, uint8_t *buf, size_t max);
void ssh_write(struct ssh *s, const char *data, size_t n);
void ssh_close(struct ssh *s);                  /* the shell has ended */
