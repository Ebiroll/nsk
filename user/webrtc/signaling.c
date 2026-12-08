/*
 * signaling: how a viewer and this board find each other, through a public
 * MQTT broker, and prove who they are. It replaces libpeer's own signaling,
 * which let anyone who knew the topic connect.
 *
 * Who may connect: the holders of an ed25519 key in the same files sshd
 * reads (/sd/ssh/authorized_keys, /sd/authorized_keys, .txt), in the same
 * "ssh-ed25519 AAAA... comment" lines. The board proves itself with sshd's
 * host key (/sd/ssh/host_key), so the page shows the fingerprint ssh shows.
 *
 * Topics: the viewer publishes to nsk/<id>/in, the board to nsk/<id>/out.
 * Messages (JSON; keys, nonces and signatures in base64):
 *
 *   viewer: {"type":"hello", "key":K, "nonce":Nv, "sig":S}
 *           S = sign(K, "nsk-webrtc hello\n<id>\n<Nv>\n<code>")
 *           <code> is empty, or the pairing code the board printed.
 *   board:  {"type":"offer", "to":Nv, "nonce":Nd, "hostkey":H, "sdp":O, "sig":S}
 *           S = sign(H, "nsk-webrtc offer\n<id>\n<Nv>\n<Nd>\n<O>")
 *   viewer: {"type":"answer", "to":Nd, "sdp":A, "sig":S}
 *           S = sign(K, "nsk-webrtc answer\n<id>\n<Nd>\n<A>")
 *   board:  {"type":"denied", "to":Nv, "reason":...}
 *
 * The SDPs carry the DTLS certificate fingerprints, which libpeer and the
 * browser check in the handshake: so the media and data channel go only to
 * the key holder whose answer was signed, and the page talks only to the
 * board whose offer was. Nonces keep old messages from being replayed.
 *
 * Pairing (run /proc/boot/webrtc 2): the board prints a 6-digit code; the
 * first hello signed with it puts its key in /sd/authorized_keys, and the
 * board prints a new code for the next browser. Each code works once.
 * Pairing ends after 10 minutes, or after ten wrong tries.
 *
 * All of this runs on the connection thread (sig_poll() between
 * peer_connection_loop() calls): the broker connection never blocks it.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <nsk.h>
#include "neutrino.h"
#include <cJSON.h>
#include <core_mqtt.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/sha256.h>
#include "ssl_transport.h"
#include "ports.h"
#include "tweetnacl.h"
#include "signaling.h"

#define BROKER      "broker.emqx.io"
#define PORT        8883
#define HOST_KEY    "/sd/ssh/host_key"
#define AUTH_KEYS   "/sd/authorized_keys"
#define MAX_SDP     8192
#define MAX_SIGNED  (MAX_SDP + 256)

static const char *const key_files[] = {
    "/sd/ssh/authorized_keys", "/sd/authorized_keys", "/sd/authorized_keys.txt", 0
};

static PeerConnection *pc;
static const char *dev_id;
static uint8_t host_pk[32], host_sk[64];
static char host_pk64[48];

static MQTTContext_t mqtt;
static NetworkContext_t net;
static TransportInterface_t transport;
static uint8_t mqtt_buf[16384];
static int connected;
static uint64_t retry_at;
static char topic_in[64], topic_out[64];

/* the viewer we sent an offer to, and the one connected */
static uint8_t pending_key[32];
static char pending_nonce[32];
static int pending;
static pthread_mutex_t pc_lock = PTHREAD_MUTEX_INITIALIZER;

static int pair_code = -1, pair_fails;      /* -1: not pairing */
static uint64_t pair_until;                 /* pairing ends then (ClockTime) */
#define PAIR_MINUTES 10
static void (*on_takeover)(void);

void sig_lock(void)   { pthread_mutex_lock(&pc_lock); }
void sig_unlock(void) { pthread_mutex_unlock(&pc_lock); }

/* ---- random numbers, for TweetNaCl and the nonces ------------------------------- */

void randombytes(unsigned char *out, unsigned long long n)
{
    static mbedtls_entropy_context entropy;
    static mbedtls_ctr_drbg_context drbg;
    static int ready;
    if (!ready) {
        mbedtls_entropy_init(&entropy);
        mbedtls_ctr_drbg_init(&drbg);
        if (mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &entropy,
                                  (const unsigned char *)"nsk-webrtc", 10) != 0) {
            printf("webrtc: no random numbers: cannot go on\n");
            exit(1);
        }
        ready = 1;
    }
    while (n) {
        size_t k = n > 1024 ? 1024 : (size_t)n;
        mbedtls_ctr_drbg_random(&drbg, out, k);
        out += k;
        n -= k;
    }
}

/* ---- base64 --------------------------------------------------------------------- */

static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static void b64_encode(const uint8_t *in, size_t n, char *out, int pad)
{
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16 | (i + 1 < n ? (uint32_t)in[i + 1] << 8 : 0) |
                     (i + 2 < n ? in[i + 2] : 0);
        out[o++] = b64[v >> 18 & 63];
        out[o++] = b64[v >> 12 & 63];
        if (i + 1 < n || pad)
            out[o++] = i + 1 < n ? b64[v >> 6 & 63] : '=';
        if (i + 2 < n || pad)
            out[o++] = i + 2 < n ? b64[v & 63] : '=';
    }
    out[o] = 0;
}

static int b64_val(int c)
{
    const char *p = c ? strchr(b64, c) : 0;
    return p ? (int)(p - b64) : -1;
}

/* Decodes up to max bytes; the count, or -1 on a bad character or too much */
static int b64_decode(const char *in, uint8_t *out, size_t max)
{
    uint32_t acc = 0;
    int bits = 0;
    size_t n = 0;
    for (; *in && *in != '='; in++) {
        int v = b64_val(*in);
        if (v < 0)
            return -1;
        acc = acc << 6 | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (n == max)
                return -1;
            out[n++] = (uint8_t)(acc >> bits);
        }
    }
    return (int)n;
}

/* ---- keys ----------------------------------------------------------------------- */

/* sshd's host key, or a new one saved where sshd will find it */
static int load_host_key(void)
{
    int fd = open(HOST_KEY, O_RDONLY);
    if (fd >= 0) {
        long n = read(fd, host_sk, 64);
        close(fd);
        if (n == 64) {
            memcpy(host_pk, host_sk + 32, 32);
            return 0;
        }
    }
    crypto_sign_keypair(host_pk, host_sk);
    mkdir("/sd/ssh", 0700);
    fd = open(HOST_KEY, O_WRONLY | O_CREAT | O_TRUNC);
    if (fd >= 0) {
        write(fd, host_sk, 64);
        close(fd);
        return 0;
    }
    return 1;                                   /* no card: a key for this run only */
}

/* "SHA256:..." as ssh prints it for the key */
static void fingerprint(const uint8_t pk[32], char out[52])
{
    uint8_t blob[51] = { 0, 0, 0, 11, 's', 's', 'h', '-', 'e', 'd', '2', '5', '5', '1', '9', 0, 0, 0, 32 };
    uint8_t h[32];
    memcpy(blob + 19, pk, 32);
    mbedtls_sha256(blob, sizeof(blob), h, 0);
    memcpy(out, "SHA256:", 7);
    b64_encode(h, 32, out + 7, 0);
}

/* Is the key in one of the authorized_keys files? */
static int key_authorized(const uint8_t pk[32])
{
    static char text[8192];
    for (int f = 0; key_files[f]; f++) {
        int fd = open(key_files[f], O_RDONLY);
        if (fd < 0)
            continue;
        long n = read(fd, text, sizeof(text) - 1);
        close(fd);
        if (n <= 0)
            continue;
        text[n] = 0;
        for (char *line = text; line && *line; ) {
            char *next = strchr(line, '\n');
            if (next)
                *next++ = 0;
            char *k = strstr(line, "ssh-ed25519 ");
            if (k) {
                char word[96];
                uint8_t blob[64];
                sscanf(k + 12, "%95s", word);
                if (b64_decode(word, blob, sizeof(blob)) == 51 && blob[3] == 11 &&
                    !memcmp(blob + 4, "ssh-ed25519", 11) && blob[18] == 32 && !memcmp(blob + 19, pk, 32))
                    return 1;
            }
            line = next;
        }
    }
    return 0;
}

static int any_keys(void)
{
    for (int f = 0; key_files[f]; f++) {
        int fd = open(key_files[f], O_RDONLY);
        if (fd >= 0) {
            close(fd);
            return 1;
        }
    }
    return 0;
}

/* A new code for the next browser. Each code works once: a code that stayed
   valid could be found by anyone watching the broker, from the signature of
   the hello that used it (there are only a million codes to try). */
static void new_code(int first)
{
    uint8_t r[4];
    randombytes(r, sizeof(r));
    pair_code = (int)(((uint32_t)r[0] << 24 | (uint32_t)r[1] << 16 | (uint32_t)r[2] << 8 | r[3]) % 1000000);
    unsigned left = (unsigned)((pair_until - ClockTime()) / 60000000000ULL) + 1;
    printf("webrtc: PAIRING: %s code %06d, for one browser (pairing ends in %u min)\n",
           first ? "enter the" : "the next browser's", pair_code, left);
}

static int add_key(const uint8_t pk[32])
{
    uint8_t blob[51] = { 0, 0, 0, 11, 's', 's', 'h', '-', 'e', 'd', '2', '5', '5', '1', '9', 0, 0, 0, 32 };
    char line[128], text64[80];
    memcpy(blob + 19, pk, 32);
    b64_encode(blob, sizeof(blob), text64, 1);
    int n = snprintf(line, sizeof(line), "ssh-ed25519 %s webrtc-viewer\n", text64);
    int fd = open(AUTH_KEYS, O_WRONLY | O_CREAT | O_APPEND);
    if (fd < 0)
        return -1;
    long w = write(fd, line, (size_t)n);
    close(fd);
    return w == n ? 0 : -1;
}

/* ---- signatures (TweetNaCl signs a message as signature + message) ---------- */

static uint8_t sm[MAX_SIGNED + 64], mo[MAX_SIGNED + 64];

static int verify(const uint8_t pk[32], const char *sig64, const char *text)
{
    size_t n = strlen(text);
    unsigned long long mlen;
    if (n > MAX_SIGNED || b64_decode(sig64, sm, 64) != 64)
        return 0;
    memcpy(sm + 64, text, n);
    return crypto_sign_open(mo, &mlen, sm, n + 64, pk) == 0;
}

static void sign(const char *text, char sig64[96])
{
    size_t n = strlen(text);
    unsigned long long smlen;
    if (n > MAX_SIGNED)
        n = MAX_SIGNED;
    crypto_sign(sm, &smlen, (const uint8_t *)text, n, host_sk);
    b64_encode(sm, 64, sig64, 1);
}

/* ---- the broker ----------------------------------------------------------------- */

/* coreMQTT's read: what TLS has, never waiting for the network */
static int32_t recv_now(NetworkContext_t *n, void *buf, size_t len)
{
    if (!mbedtls_ssl_get_bytes_avail(&n->ssl)) {
        fd_set fds;
        struct timeval tv = { 0, 0 };
        FD_ZERO(&fds);
        FD_SET(n->tcp_socket.fd, &fds);
        if (select(n->tcp_socket.fd + 1, &fds, 0, 0, &tv) <= 0)
            return 0;
    }
    int r = mbedtls_ssl_read(&n->ssl, buf, len);
    if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE || r == MBEDTLS_ERR_SSL_TIMEOUT)
        return 0;
    return r > 0 ? r : -1;                      /* 0: the broker closed */
}

static void publish(cJSON *msg)
{
    char *text = cJSON_PrintUnformatted(msg);
    cJSON_Delete(msg);
    if (!text)
        return;
    MQTTPublishInfo_t info = { 0 };
    info.qos = MQTTQoS0;
    info.pTopicName = topic_out;
    info.topicNameLength = (uint16_t)strlen(topic_out);
    info.pPayload = text;
    info.payloadLength = strlen(text);
    if (connected && MQTT_Publish(&mqtt, &info, 0) != MQTTSuccess)
        connected = 0;
    free(text);
}

static void deny(const char *to, const char *reason)
{
    cJSON *m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "type", "denied");
    cJSON_AddStringToObject(m, "to", to);
    cJSON_AddStringToObject(m, "reason", reason);
    publish(m);
}

static const char *str(cJSON *m, const char *name, size_t max)
{
    cJSON *v = cJSON_GetObjectItemCaseSensitive(m, name);
    return cJSON_IsString(v) && strlen(v->valuestring) <= max ? v->valuestring : 0;
}

static char text[MAX_SIGNED + 512];

static void on_hello(cJSON *m)
{
    const char *key64 = str(m, "key", 64), *nonce = str(m, "nonce", 30), *sig64 = str(m, "sig", 100);
    uint8_t key[32];
    if (!key64 || !nonce || !sig64 || !*nonce || b64_decode(key64, key, 32) != 32)
        return;
    char fp[52];
    fingerprint(key, fp);
    snprintf(text, sizeof(text), "nsk-webrtc hello\n%s\n%s\n", dev_id, nonce);
    int ok = key_authorized(key) && verify(key, sig64, text);
    if (!ok && pair_code >= 0) {
        snprintf(text, sizeof(text), "nsk-webrtc hello\n%s\n%s\n%06d", dev_id, nonce, pair_code);
        if (verify(key, sig64, text)) {
            int first = !any_keys();
            if (key_authorized(key) || add_key(key) == 0) {
                printf("webrtc: paired: %s added to " AUTH_KEYS "\n", fp);
                if (first)
                    printf("webrtc: NOTE: " AUTH_KEYS " is new. From now on sshd takes only the keys in it,\n"
                           "webrtc: and telnet is closed to other machines: add your PC's ~/.ssh/id_ed25519.pub\n");
                new_code(0);
                ok = 1;
            } else {
                printf("webrtc: pairing: cannot write " AUTH_KEYS "\n");
            }
        } else if (++pair_fails >= 10) {
            printf("webrtc: pairing ended: 10 wrong codes\n");
            pair_code = -1;
        }
    }
    if (!ok) {
        printf("webrtc: refused viewer %s\n", fp);
        deny(nonce, pair_code >= 0 ? "unknown key or wrong code" : "this key is not authorized");
        return;
    }

    /* a new session; a viewer already connected is dropped (the latest wins) */
    uint8_t rnd[16];
    char my_nonce[32], sig[96];
    randombytes(rnd, sizeof(rnd));
    b64_encode(rnd, sizeof(rnd), my_nonce, 0);
    sig_lock();
    if (peer_connection_get_state(pc) == PEER_CONNECTION_CONNECTED) {
        printf("webrtc: a new viewer takes over from the one connected\n");
        peer_connection_close(pc);          /* or no new offer is made */
        if (on_takeover)
            on_takeover();
    }
    const char *sdp = peer_connection_create_offer(pc);
    sig_unlock();
    if (!sdp || strlen(sdp) > MAX_SDP)
        return;
    snprintf(text, sizeof(text), "nsk-webrtc offer\n%s\n%s\n%s\n%s", dev_id, nonce, my_nonce, sdp);
    sign(text, sig);
    memcpy(pending_key, key, 32);
    snprintf(pending_nonce, sizeof(pending_nonce), "%s", my_nonce);
    pending = 1;
    printf("webrtc: viewer %s: sending an offer\n", fp);

    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "type", "offer");
    cJSON_AddStringToObject(o, "to", nonce);
    cJSON_AddStringToObject(o, "nonce", my_nonce);
    cJSON_AddStringToObject(o, "hostkey", host_pk64);
    cJSON_AddStringToObject(o, "sdp", sdp);
    cJSON_AddStringToObject(o, "sig", sig);
    publish(o);
}

static void on_answer(cJSON *m)
{
    const char *to = str(m, "to", 30), *sdp = str(m, "sdp", MAX_SDP), *sig64 = str(m, "sig", 100);
    if (!pending || !to || !sdp || !sig64 || strcmp(to, pending_nonce))
        return;
    snprintf(text, sizeof(text), "nsk-webrtc answer\n%s\n%s\n%s", dev_id, to, sdp);
    if (!verify(pending_key, sig64, text)) {
        printf("webrtc: an answer with a bad signature: ignored\n");
        return;
    }
    pending = 0;                                /* the nonce is used up */
    sig_lock();
    peer_connection_set_remote_description(pc, sdp, SDP_TYPE_ANSWER);
    sig_unlock();
    printf("webrtc: the viewer answered: connecting\n");
}

static void on_publish(MQTTContext_t *ctx, MQTTPacketInfo_t *packet, MQTTDeserializedInfo_t *info)
{
    (void)ctx;
    if ((packet->type & 0xf0) != MQTT_PACKET_TYPE_PUBLISH || !info->pPublishInfo)
        return;
    const MQTTPublishInfo_t *p = info->pPublishInfo;
    if (p->payloadLength > MAX_SDP + 1024)
        return;
    cJSON *m = cJSON_ParseWithLength(p->pPayload, p->payloadLength);
    if (!m)
        return;
    const char *type = str(m, "type", 16);
    if (type && !strcmp(type, "hello"))
        on_hello(m);
    else if (type && !strcmp(type, "answer"))
        on_answer(m);
    cJSON_Delete(m);
}

static int broker_connect(void)
{
    MQTTConnectInfo_t ci = { 0 };
    MQTTSubscribeInfo_t sub = { 0 };
    char client[48];
    uint8_t rnd[4];
    bool present;

    if (ssl_transport_connect(&net, BROKER, PORT, NULL) < 0) {
        ssl_transport_disconnect(&net);         /* it leaves its socket and TLS state */
        return -1;
    }
    transport.pNetworkContext = &net;
    transport.recv = recv_now;
    transport.send = ssl_transport_send;
    MQTTFixedBuffer_t fb = { mqtt_buf, sizeof(mqtt_buf) };
    MQTT_Init(&mqtt, &transport, ports_get_epoch_time, on_publish, &fb);
    randombytes(rnd, sizeof(rnd));
    snprintf(client, sizeof(client), "%s-%02x%02x%02x%02x", dev_id, rnd[0], rnd[1], rnd[2], rnd[3]);
    ci.cleanSession = true;
    ci.pClientIdentifier = client;
    ci.clientIdentifierLength = (uint16_t)strlen(client);
    ci.keepAliveSeconds = 60;
    if (MQTT_Connect(&mqtt, &ci, 0, 5000, &present) != MQTTSuccess) {
        ssl_transport_disconnect(&net);
        return -1;
    }
    sub.qos = MQTTQoS0;
    sub.pTopicFilter = topic_in;
    sub.topicFilterLength = (uint16_t)strlen(topic_in);
    if (MQTT_Subscribe(&mqtt, &sub, 1, MQTT_GetPacketId(&mqtt)) != MQTTSuccess) {
        MQTT_Disconnect(&mqtt);
        ssl_transport_disconnect(&net);
        return -1;
    }
    return 0;
}

void sig_poll(void)
{
    uint64_t now = ClockTime();
    if (pair_code >= 0 && now >= pair_until) {
        printf("webrtc: pairing ended (%d minutes)\n", PAIR_MINUTES);
        pair_code = -1;
    }
    if (!connected) {
        if (now < retry_at)
            return;
        if (broker_connect() == 0) {
            connected = 1;
            printf("webrtc: listening on %s at " BROKER "\n", topic_in);
        } else {
            printf("webrtc: cannot reach the broker " BROKER ": trying again in 10 s\n");
            retry_at = now + 10000000000ULL;
        }
        return;
    }
    MQTTStatus_t s = MQTT_ProcessLoop(&mqtt);
    if (s != MQTTSuccess && s != MQTTNeedMoreBytes) {
        printf("webrtc: the broker connection broke (%s): connecting again\n", MQTT_Status_strerror(s));
        ssl_transport_disconnect(&net);
        connected = 0;
        retry_at = now + 2000000000ULL;
    }
}

void sig_start(PeerConnection *p, const char *id, int pairing, void (*takeover)(void))
{
    char fp[52];
    pc = p;
    on_takeover = takeover;
    dev_id = id;
    snprintf(topic_in, sizeof(topic_in), "nsk/%s/in", id);
    snprintf(topic_out, sizeof(topic_out), "nsk/%s/out", id);
    int temporary = load_host_key();
    b64_encode(host_pk, 32, host_pk64, 1);
    fingerprint(host_pk, fp);
    printf("webrtc: host key %s%s\n", fp, temporary ? " (no card: for this run only)" : "");
    if (pairing) {
        if (!any_keys())
            printf("webrtc: WARNING: there is no authorized_keys file, so sshd now lets anyone in.\n"
                   "webrtc: Pairing makes " AUTH_KEYS ": then sshd takes only the keys in it and\n"
                   "webrtc: telnet is closed to other machines. Add your PC's ssh key to it too.\n");
        pair_until = ClockTime() + PAIR_MINUTES * 60000000000ULL;
        new_code(1);
    } else if (!any_keys()) {
        printf("webrtc: there is no authorized_keys file: no viewer can connect.\n"
               "webrtc: pair a browser with \"run /proc/boot/webrtc 2\", or put its key in " AUTH_KEYS "\n");
    }
}
