/*
 * The SSH-2 protocol, server side, as much as an OpenSSH client needs for
 * an interactive shell (RFC 4253, 4252, 4254, 8731, 8709 and OpenSSH's
 * PROTOCOL.chacha20poly1305). One choice of each algorithm:
 *
 *   key exchange   curve25519-sha256 (strict, against the Terrapin attack)
 *   host key       ssh-ed25519
 *   cipher + MAC   chacha20-poly1305@openssh.com
 *   login          publickey with ssh-ed25519 keys, or nobody asked at all
 *                  when there is no file of authorized keys
 *
 * One session channel per connection, with or without a terminal. No
 * re-keying (the connection ends if the client asks, after 1 GB or so), no
 * port forwarding, no exec, no sftp.
 */
#include <fcntl.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include "ssh.h"
#include "tweetnacl.h"

enum {
    MSG_DISCONNECT = 1, MSG_IGNORE, MSG_UNIMPLEMENTED, MSG_DEBUG, MSG_SERVICE_REQUEST,
    MSG_SERVICE_ACCEPT, MSG_KEXINIT = 20, MSG_NEWKEYS, MSG_KEX_ECDH_INIT = 30, MSG_KEX_ECDH_REPLY,
    MSG_USERAUTH_REQUEST = 50, MSG_USERAUTH_FAILURE, MSG_USERAUTH_SUCCESS, MSG_USERAUTH_PK_OK = 60,
    MSG_GLOBAL_REQUEST = 80, MSG_REQUEST_SUCCESS, MSG_REQUEST_FAILURE,
    MSG_CHANNEL_OPEN = 90, MSG_CHANNEL_OPEN_CONFIRMATION, MSG_CHANNEL_OPEN_FAILURE,
    MSG_CHANNEL_WINDOW_ADJUST, MSG_CHANNEL_DATA, MSG_CHANNEL_EXTENDED_DATA, MSG_CHANNEL_EOF,
    MSG_CHANNEL_CLOSE, MSG_CHANNEL_REQUEST, MSG_CHANNEL_SUCCESS, MSG_CHANNEL_FAILURE,
};

#define VERSION         "SSH-2.0-NSK_0.16"
#define LOCAL_WINDOW    0x200000u
static const char KEX_ALGS[] = "curve25519-sha256,curve25519-sha256@libssh.org,"
                               "kex-strict-s-v00@openssh.com";
static const char CIPHER[] = "chacha20-poly1305@openssh.com";
static const char HOSTKEY[] = "ssh-ed25519";

uint8_t ssh_host_pk[32], ssh_host_sk[64];
int ssh_need_key;

/* ---- building and reading the wire format ------------------------------------- */

struct buf { uint8_t *p; size_t len, max; int bad; };

static void put_bytes(struct buf *b, const void *data, size_t n)
{
    if (b->len + n > b->max) {
        b->bad = 1;
        return;
    }
    memcpy(b->p + b->len, data, n);
    b->len += n;
}

static void put_u8(struct buf *b, unsigned v)  { uint8_t c = (uint8_t)v; put_bytes(b, &c, 1); }

static void put_u32(struct buf *b, uint32_t v)
{
    uint8_t c[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
    put_bytes(b, c, 4);
}

static void put_string(struct buf *b, const void *data, size_t n)
{
    put_u32(b, (uint32_t)n);
    put_bytes(b, data, n);
}

static void put_cstring(struct buf *b, const char *s) { put_string(b, s, strlen(s)); }

static uint32_t get_u32(struct buf *b)
{
    if (b->len + 4 > b->max) {
        b->bad = 1;
        return 0;
    }
    const uint8_t *p = b->p + b->len;
    b->len += 4;
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static unsigned get_u8(struct buf *b)
{
    if (b->len + 1 > b->max) {
        b->bad = 1;
        return 0;
    }
    return b->p[b->len++];
}

/* A string: pointer into the packet and its length (0 on a short packet). */
static const uint8_t *get_string(struct buf *b, uint32_t *n)
{
    *n = get_u32(b);
    if (b->bad || b->len + *n > b->max) {
        b->bad = 1;
        *n = 0;
        return b->p;
    }
    const uint8_t *p = b->p + b->len;
    b->len += *n;
    return p;
}

static int string_is(const uint8_t *p, uint32_t n, const char *s)
{
    return n == strlen(s) && !memcmp(p, s, n);
}

/* Is `name` one of the comma-separated names in the list? */
static int list_has(const uint8_t *list, uint32_t n, const char *name)
{
    size_t len = strlen(name);
    for (uint32_t i = 0; i + len <= n; i++)
        if ((i == 0 || list[i - 1] == ',') && !memcmp(list + i, name, len) &&
            (i + len == n || list[i + len] == ','))
            return 1;
    return 0;
}

/* ---- packets -------------------------------------------------------------------- */

static int recv_all(int sock, uint8_t *p, size_t n)
{
    while (n) {
        long r = recv(sock, p, n, 0);
        if (r <= 0)
            return -1;
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

static void nonce_of(uint32_t seq, uint8_t nonce[8])
{
    memset(nonce, 0, 4);
    nonce[4] = (uint8_t)(seq >> 24);
    nonce[5] = (uint8_t)(seq >> 16);
    nonce[6] = (uint8_t)(seq >> 8);
    nonce[7] = (uint8_t)seq;
}

/* The next packet's payload in *payload (inside s->in). Returns its length
 * or -1. */
static long read_packet(struct ssh *s, uint8_t **payload)
{
    uint8_t nonce[8], lenb[4], polykey[32], tag[16];
    uint32_t plen;

    if (s->dead || recv_all(s->sock, s->in, 4))
        return -1;
    nonce_of(s->seq_in, nonce);
    memcpy(lenb, s->in, 4);
    if (s->enc_in)
        chacha20_xor(s->key_in + 32, nonce, 0, lenb, 4);    /* the length has its own key */
    plen = (uint32_t)lenb[0] << 24 | (uint32_t)lenb[1] << 16 | (uint32_t)lenb[2] << 8 | lenb[3];
    if (plen < 5 || plen > SSH_IN_MAX || recv_all(s->sock, s->in + 4, plen + (s->enc_in ? 16 : 0)))
        return -1;
    if (s->enc_in) {
        unsigned diff = 0;
        memset(polykey, 0, sizeof(polykey));
        chacha20_xor(s->key_in, nonce, 0, polykey, sizeof(polykey));
        crypto_onetimeauth_poly1305(tag, s->in, 4 + plen, polykey);
        for (int i = 0; i < 16; i++)
            diff |= tag[i] ^ s->in[4 + plen + i];
        if (diff)
            return -1;                                      /* forged or damaged */
        chacha20_xor(s->key_in, nonce, 1, s->in + 4, plen);
    }
    s->seq_in++;
    unsigned pad = s->in[4];
    if (pad + 1 > plen)
        return -1;
    *payload = s->in + 5;
    return (long)(plen - pad - 1);
}

static int send_packet(struct ssh *s, const void *payload, size_t n)
{
    uint8_t nonce[8], polykey[32];
    int r = -1;

    pthread_mutex_lock(&s->out_lock);
    /* The padded part is a multiple of 8 long: with the length field when
     * that is sent in the clear, without it when it is encrypted apart. */
    size_t counted = 1 + n + (s->enc_out ? 0 : 4);
    size_t pad = 8 - counted % 8;
    if (pad < 4)
        pad += 8;
    size_t plen = 1 + n + pad;
    if (s->dead || 4 + plen + 16 > sizeof(s->out))
        goto out;
    uint8_t *o = s->out;
    o[0] = (uint8_t)(plen >> 24); o[1] = (uint8_t)(plen >> 16); o[2] = (uint8_t)(plen >> 8); o[3] = (uint8_t)plen;
    o[4] = (uint8_t)pad;
    memcpy(o + 5, payload, n);
    randombytes(o + 5 + n, pad);
    size_t total = 4 + plen;
    if (s->enc_out) {
        nonce_of(s->seq_out, nonce);
        chacha20_xor(s->key_out + 32, nonce, 0, o, 4);
        chacha20_xor(s->key_out, nonce, 1, o + 4, plen);
        memset(polykey, 0, sizeof(polykey));
        chacha20_xor(s->key_out, nonce, 0, polykey, sizeof(polykey));
        crypto_onetimeauth_poly1305(o + total, o, total, polykey);
        total += 16;
    }
    s->seq_out++;
    for (size_t done = 0; done < total; ) {
        long w = send(s->sock, o + done, total - done, 0);
        if (w <= 0) {
            s->dead = 1;
            goto out;
        }
        done += (size_t)w;
    }
    r = 0;
out:
    pthread_mutex_unlock(&s->out_lock);
    return r;
}

static int send_buf(struct ssh *s, struct buf *b)
{
    return b->bad ? -1 : send_packet(s, b->p, b->len);
}

/* ---- key exchange --------------------------------------------------------------- */

static void hash_string(struct sha256 *c, const void *data, size_t n)
{
    uint8_t l[4] = { (uint8_t)(n >> 24), (uint8_t)(n >> 16), (uint8_t)(n >> 8), (uint8_t)n };
    sha256_update(c, l, 4);
    sha256_update(c, data, n);
}

/* One 64-byte key: HASH(K, H, letter, session id), then HASH(K, H, that). */
static void derive(const uint8_t *kmp, size_t kmp_len, const uint8_t h[32], char letter,
                   const uint8_t sid[32], uint8_t key[64])
{
    struct sha256 c;
    sha256_init(&c);
    sha256_update(&c, kmp, kmp_len);
    sha256_update(&c, h, 32);
    sha256_update(&c, &letter, 1);
    sha256_update(&c, sid, 32);
    sha256_final(&c, key);
    sha256_init(&c);
    sha256_update(&c, kmp, kmp_len);
    sha256_update(&c, h, 32);
    sha256_update(&c, key, 32);
    sha256_final(&c, key + 32);
}

static int read_line(int sock, char *line, size_t max)
{
    size_t n = 0;
    for (;;) {
        uint8_t ch;
        if (recv_all(sock, &ch, 1))
            return -1;
        if (ch == '\n')
            break;
        if (n + 1 < max)
            line[n++] = (char)ch;
    }
    if (n && line[n - 1] == '\r')
        n--;
    line[n] = 0;
    return (int)n;
}

static int key_exchange(struct ssh *s)
{
    static const char banner[] = VERSION "\r\n";
    char client_version[256];
    uint8_t my_kexinit[256], tmp[512], *p;
    uint8_t secret[32], q_s[32], k[32], h[32], kmp[4 + 33], host_blob[64], sm[64 + 32];
    unsigned long long smlen;
    struct sha256 c;
    struct buf b;
    uint32_t n;
    long len;

    if (send(s->sock, banner, sizeof(banner) - 1, 0) < 0)
        return -1;
    do {                                        /* lines before the version are allowed */
        if (read_line(s->sock, client_version, sizeof(client_version)) < 0)
            return -1;
    } while (strncmp(client_version, "SSH-", 4));
    if (strncmp(client_version, "SSH-2.0-", 8) && strncmp(client_version, "SSH-1.99-", 9))
        return -1;

    /* our KEXINIT */
    b = (struct buf){ my_kexinit, 0, sizeof(my_kexinit), 0 };
    put_u8(&b, MSG_KEXINIT);
    randombytes(tmp, 16);
    put_bytes(&b, tmp, 16);
    put_cstring(&b, KEX_ALGS);
    put_cstring(&b, HOSTKEY);
    put_cstring(&b, CIPHER);                    /* client to server */
    put_cstring(&b, CIPHER);
    put_cstring(&b, "hmac-sha2-256");           /* not used: the cipher authenticates */
    put_cstring(&b, "hmac-sha2-256");
    put_cstring(&b, "none");                    /* compression */
    put_cstring(&b, "none");
    put_cstring(&b, "");                        /* languages */
    put_cstring(&b, "");
    put_u8(&b, 0);                              /* no guessed packet follows */
    put_u32(&b, 0);
    size_t my_len = b.len;
    if (send_buf(s, &b))
        return -1;

    /* the client's: it must offer what we have */
    if ((len = read_packet(s, &p)) < 1 || p[0] != MSG_KEXINIT)
        return -1;
    sha256_init(&c);                            /* the exchange hash starts here */
    hash_string(&c, client_version, strlen(client_version));
    hash_string(&c, VERSION, strlen(VERSION));
    hash_string(&c, p, (size_t)len);
    hash_string(&c, my_kexinit, my_len);
    b = (struct buf){ p, 17, (size_t)len, 0 };
    const uint8_t *kex = get_string(&b, &n);
    int ok = list_has(kex, n, "curve25519-sha256") || list_has(kex, n, "curve25519-sha256@libssh.org");
    int strict = list_has(kex, n, "kex-strict-c-v00@openssh.com");
    const uint8_t *l = get_string(&b, &n);
    ok &= list_has(l, n, HOSTKEY);
    l = get_string(&b, &n);
    ok &= list_has(l, n, CIPHER);
    l = get_string(&b, &n);
    ok &= list_has(l, n, CIPHER);
    if (b.bad || !ok || (strict && s->seq_in != 1))
        return -1;

    /* ECDH: the client's public value, ours, the shared secret */
    if ((len = read_packet(s, &p)) < 1 || p[0] != MSG_KEX_ECDH_INIT)
        return -1;
    b = (struct buf){ p, 1, (size_t)len, 0 };
    const uint8_t *q_c = get_string(&b, &n);
    if (b.bad || n != 32)
        return -1;
    randombytes(secret, 32);
    crypto_scalarmult_curve25519_base(q_s, secret);
    crypto_scalarmult_curve25519(k, secret, q_c);
    unsigned nonzero = 0;
    for (int i = 0; i < 32; i++)
        nonzero |= k[i];
    if (!nonzero)
        return -1;

    /* K as an mpint: the 32 bytes as a big-endian number */
    size_t skip = 0, klen;
    while (skip < 31 && !k[skip])
        skip++;
    b = (struct buf){ kmp, 0, sizeof(kmp), 0 };
    put_u32(&b, (uint32_t)(32 - skip + (k[skip] >> 7)));
    if (k[skip] & 0x80)
        put_u8(&b, 0);
    put_bytes(&b, k + skip, 32 - skip);
    klen = b.len;

    b = (struct buf){ host_blob, 0, sizeof(host_blob), 0 };
    put_cstring(&b, HOSTKEY);
    put_string(&b, ssh_host_pk, 32);
    size_t blob_len = b.len;

    hash_string(&c, host_blob, blob_len);
    hash_string(&c, q_c, 32);
    hash_string(&c, q_s, 32);
    sha256_update(&c, kmp, klen);
    sha256_final(&c, h);
    memcpy(s->session_id, h, 32);

    crypto_sign_ed25519(sm, &smlen, h, 32, ssh_host_sk);    /* signature, then the message */
    b = (struct buf){ tmp, 0, sizeof(tmp), 0 };
    put_u8(&b, MSG_KEX_ECDH_REPLY);
    put_string(&b, host_blob, blob_len);
    put_string(&b, q_s, 32);
    put_u32(&b, 4 + (uint32_t)strlen(HOSTKEY) + 4 + 64);
    put_cstring(&b, HOSTKEY);
    put_string(&b, sm, 64);
    if (send_buf(s, &b))
        return -1;

    uint8_t newkeys = MSG_NEWKEYS;
    if (send_packet(s, &newkeys, 1))
        return -1;
    derive(kmp, klen, h, 'D', s->session_id, s->key_out);
    s->enc_out = 1;
    if (strict)
        s->seq_out = 0;
    if ((len = read_packet(s, &p)) != 1 || p[0] != MSG_NEWKEYS)
        return -1;
    derive(kmp, klen, h, 'C', s->session_id, s->key_in);
    s->enc_in = 1;
    if (strict)
        s->seq_in = 0;
    memset(secret, 0, sizeof(secret));
    memset(k, 0, sizeof(k));
    memset(kmp, 0, sizeof(kmp));
    return 0;
}

/* ---- login ------------------------------------------------------------------------ */

static int b64(int c)
{
    return c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 :
           c >= '0' && c <= '9' ? c - '0' + 52 : c == '+' ? 62 : c == '/' ? 63 : -1;
}

/* Is this key blob on a line of one of the key files? They are read every
 * time, so a new key works at once. Lines may end in CR LF (a file written
 * on Windows). */
static int key_authorized(const uint8_t *blob, uint32_t blob_len)
{
    static char text[8192];
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    int found = 0;
    long total = 0, n;

    pthread_mutex_lock(&lock);
    for (int f = 0; ssh_key_files[f]; f++) {
        int fd = open(ssh_key_files[f], O_RDONLY);
        if (fd < 0)
            continue;
        while (total < (long)sizeof(text) - 2 && (n = read(fd, text + total, sizeof(text) - 2 - (size_t)total)) > 0)
            total += n;
        close(fd);
        text[total++] = '\n';                   /* a last line without its newline */
    }
    text[total] = 0;
    for (char *line = text; line && *line && !found; ) {
        char *next = strchr(line, '\n');
        if (next)
            *next++ = 0;
        char *k = strstr(line, "ssh-ed25519 ");
        if (k) {
            uint8_t dec[64];
            uint32_t len = 0, acc = 0;
            int bits = 0;
            for (k += 12; b64(*k) >= 0 && len < sizeof(dec); k++) {
                acc = acc << 6 | (uint32_t)b64(*k);
                bits += 6;
                if (bits >= 8) {
                    bits -= 8;
                    dec[len++] = (uint8_t)(acc >> bits);
                }
            }
            found = len == blob_len && !memcmp(dec, blob, len);
        }
        line = next;
    }
    pthread_mutex_unlock(&lock);
    return found;
}

static int auth_failure(struct ssh *s)
{
    uint8_t m[32];
    struct buf b = { m, 0, sizeof(m), 0 };
    put_u8(&b, MSG_USERAUTH_FAILURE);
    put_cstring(&b, "publickey");
    put_u8(&b, 0);
    return send_buf(s, &b);
}

/* Returns 1 logged in, 0 not yet, -1 the connection is over. */
static int userauth(struct ssh *s, uint8_t *p, long len)
{
    static const uint8_t success = MSG_USERAUTH_SUCCESS;
    struct buf b = { p, 1, (size_t)len, 0 };
    uint32_t ulen, slen, mlen, alen, klen, siglen;
    const uint8_t *user = get_string(&b, &ulen);
    const uint8_t *service = get_string(&b, &slen);
    const uint8_t *method = get_string(&b, &mlen);
    if (b.bad || !string_is(service, slen, "ssh-connection"))
        return -1;
    size_t ucopy = ulen < sizeof(s->user) - 1 ? ulen : sizeof(s->user) - 1;
    memcpy(s->user, user, ucopy);
    s->user[ucopy] = 0;

    if (!ssh_need_key)                          /* nobody is asked anything */
        return send_packet(s, &success, 1) ? -1 : 1;
    if (!string_is(method, mlen, "publickey"))
        return auth_failure(s);

    int has_sig = (int)get_u8(&b);
    const uint8_t *alg = get_string(&b, &alen);
    const uint8_t *key = get_string(&b, &klen);
    size_t signed_end = b.len;                  /* the signature covers the request up to here */
    struct buf kb = { (uint8_t *)key, 0, klen, 0 };
    uint32_t tlen, pklen;
    const uint8_t *type = get_string(&kb, &tlen);
    const uint8_t *pk = get_string(&kb, &pklen);
    if (b.bad || kb.bad || !string_is(alg, alen, HOSTKEY) || !string_is(type, tlen, HOSTKEY) ||
        pklen != 32 || !key_authorized(key, klen))
        return auth_failure(s);

    if (!has_sig) {                             /* "would this key do?" */
        uint8_t m[128];
        struct buf o = { m, 0, sizeof(m), 0 };
        put_u8(&o, MSG_USERAUTH_PK_OK);
        put_string(&o, alg, alen);
        put_string(&o, key, klen);
        return send_buf(s, &o);
    }
    const uint8_t *sigblob = get_string(&b, &siglen);
    struct buf sb = { (uint8_t *)sigblob, 0, siglen, 0 };
    uint32_t stlen, rawlen;
    const uint8_t *stype = get_string(&sb, &stlen);
    const uint8_t *raw = get_string(&sb, &rawlen);
    static uint8_t sm[64 + 1024], out[64 + 1024];
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    unsigned long long outlen;
    if (b.bad || sb.bad || !string_is(stype, stlen, HOSTKEY) || rawlen != 64 || signed_end > 900)
        return auth_failure(s);
    pthread_mutex_lock(&lock);
    struct buf m = { sm, 0, sizeof(sm), 0 };    /* signature, session id, the request */
    put_bytes(&m, raw, 64);
    put_string(&m, s->session_id, 32);
    put_bytes(&m, p, signed_end);
    int good = !m.bad && crypto_sign_ed25519_open(out, &outlen, sm, m.len, pk) == 0;
    pthread_mutex_unlock(&lock);
    if (!good)
        return auth_failure(s);
    return send_packet(s, &success, 1) ? -1 : 1;
}

/* ---- the connection protocol ---------------------------------------------------- */

static int channel_reply(struct ssh *s, int ok)
{
    uint8_t m[8];
    struct buf b = { m, 0, sizeof(m), 0 };
    put_u8(&b, ok ? MSG_CHANNEL_SUCCESS : MSG_CHANNEL_FAILURE);
    put_u32(&b, s->remote_chan);
    return send_buf(s, &b);
}

/* Messages that can come at any time once logged in. Returns 1 when the
 * client has asked for its shell, 0 otherwise, -1 at the end. */
static int common_message(struct ssh *s, uint8_t *p, long len, int have_channel)
{
    struct buf b = { p, 1, (size_t)len, 0 };
    uint32_t n;
    uint8_t m[64];
    struct buf o = { m, 0, sizeof(m), 0 };

    switch (p[0]) {
    case MSG_IGNORE:
    case MSG_DEBUG:
    case MSG_UNIMPLEMENTED:
        return 0;
    case MSG_GLOBAL_REQUEST: {
        get_string(&b, &n);
        if (get_u8(&b)) {                       /* keep-alives want an answer, any answer */
            uint8_t no = MSG_REQUEST_FAILURE;
            return send_packet(s, &no, 1);
        }
        return 0;
    }
    case MSG_CHANNEL_OPEN: {
        const uint8_t *type = get_string(&b, &n);
        uint32_t sender = get_u32(&b), window = get_u32(&b), maxpkt = get_u32(&b);
        if (b.bad)
            return -1;
        if (have_channel || !string_is(type, n, "session")) {
            put_u8(&o, MSG_CHANNEL_OPEN_FAILURE);
            put_u32(&o, sender);
            put_u32(&o, 1);                     /* administratively prohibited */
            put_cstring(&o, "one session only");
            put_cstring(&o, "");
            return send_buf(s, &o);
        }
        s->remote_chan = sender;
        s->remote_window = window;
        s->remote_maxpkt = maxpkt;
        put_u8(&o, MSG_CHANNEL_OPEN_CONFIRMATION);
        put_u32(&o, sender);
        put_u32(&o, 0);                         /* our number for it */
        put_u32(&o, LOCAL_WINDOW);
        put_u32(&o, SSH_DATA_MAX);
        return send_buf(s, &o) ? -1 : 2;
    }
    case MSG_CHANNEL_WINDOW_ADJUST:
        get_u32(&b);
        s->remote_window += get_u32(&b);
        return 0;
    case MSG_CHANNEL_REQUEST: {
        get_u32(&b);
        const uint8_t *type = get_string(&b, &n);
        int want = (int)get_u8(&b);
        if (b.bad)
            return -1;
        if (string_is(type, n, "pty-req")) {
            s->pty = 1;
            return want ? channel_reply(s, 1) : 0;
        }
        if (string_is(type, n, "shell"))
            return (want && channel_reply(s, 1)) ? -1 : 1;
        if (string_is(type, n, "window-change"))
            return 0;
        return want ? channel_reply(s, 0) : 0;  /* env, exec, subsystem, ...: no */
    }
    }
    return -1;                                  /* disconnect, re-keying, anything unknown */
}

int ssh_handshake(struct ssh *s, int sock)
{
    uint8_t *p, m[32];
    long len;
    int logged_in = 0, have_channel = 0;

    s->sock = sock;
    s->seq_in = s->seq_out = 0;
    s->enc_in = s->enc_out = s->pty = s->dead = 0;
    s->consumed = 0;
    if (key_exchange(s))
        return -1;
    for (;;) {
        if ((len = read_packet(s, &p)) < 1)
            return -1;
        if (!logged_in) {
            if (p[0] == MSG_SERVICE_REQUEST) {
                struct buf b = { p, 1, (size_t)len, 0 }, o = { m, 0, sizeof(m), 0 };
                uint32_t n;
                const uint8_t *name = get_string(&b, &n);
                if (b.bad || !string_is(name, n, "ssh-userauth"))
                    return -1;
                put_u8(&o, MSG_SERVICE_ACCEPT);
                put_cstring(&o, "ssh-userauth");
                if (send_buf(s, &o))
                    return -1;
            } else if (p[0] == MSG_USERAUTH_REQUEST) {
                if ((logged_in = userauth(s, p, len)) < 0)
                    return -1;
            } else if (p[0] != MSG_IGNORE && p[0] != MSG_DEBUG) {
                return -1;
            }
            continue;
        }
        int r = common_message(s, p, len, have_channel);
        if (r < 0)
            return -1;
        if (r == 2)
            have_channel = 1;
        if (r == 1 && have_channel)
            return 0;                           /* the shell can start */
    }
}

long ssh_read(struct ssh *s, uint8_t *buf, size_t max)
{
    uint8_t *p;
    long len = read_packet(s, &p);
    if (len < 1)
        return -1;
    if (p[0] == MSG_CHANNEL_DATA) {
        struct buf b = { p, 1, (size_t)len, 0 };
        uint32_t n;
        get_u32(&b);
        const uint8_t *data = get_string(&b, &n);
        if (b.bad)
            return -1;
        s->consumed += n;
        if (s->consumed > LOCAL_WINDOW / 2) {   /* let the client send more */
            uint8_t m[16];
            struct buf o = { m, 0, sizeof(m), 0 };
            put_u8(&o, MSG_CHANNEL_WINDOW_ADJUST);
            put_u32(&o, s->remote_chan);
            put_u32(&o, s->consumed);
            s->consumed = 0;
            send_buf(s, &o);
        }
        if (n > max)
            n = (uint32_t)max;
        memcpy(buf, data, n);
        return (long)n;
    }
    if (p[0] == MSG_CHANNEL_EOF || p[0] == MSG_CHANNEL_CLOSE || p[0] == MSG_CHANNEL_EXTENDED_DATA)
        return p[0] == MSG_CHANNEL_EXTENDED_DATA ? 0 : -1;
    return common_message(s, p, len, 1) < 0 ? -1 : 0;
}

void ssh_write(struct ssh *s, const char *data, size_t n)
{
    static const size_t CHUNK = 1024;
    while (n && !s->dead) {
        uint8_t m[16 + 1024];
        struct buf b = { m, 0, sizeof(m), 0 };
        size_t take = n < CHUNK ? n : CHUNK;
        if (take > s->remote_maxpkt)
            take = s->remote_maxpkt;
        for (int i = 0; s->remote_window < take; i++) {     /* the reader thread adds to it */
            if (i > 5000 || s->dead)
                return;
            usleep(1000);
        }
        s->remote_window -= (uint32_t)take;
        put_u8(&b, MSG_CHANNEL_DATA);
        put_u32(&b, s->remote_chan);
        put_string(&b, data, take);
        if (send_buf(s, &b))
            return;
        data += take;
        n -= take;
    }
}

void ssh_close(struct ssh *s)
{
    uint8_t m[48];
    struct buf b = { m, 0, sizeof(m), 0 };
    put_u8(&b, MSG_CHANNEL_REQUEST);
    put_u32(&b, s->remote_chan);
    put_cstring(&b, "exit-status");
    put_u8(&b, 0);
    put_u32(&b, 0);
    send_buf(s, &b);
    b.len = 0;
    put_u8(&b, MSG_CHANNEL_EOF);
    put_u32(&b, s->remote_chan);
    send_buf(s, &b);
    b.len = 0;
    put_u8(&b, MSG_CHANNEL_CLOSE);
    put_u32(&b, s->remote_chan);
    send_buf(s, &b);
}
