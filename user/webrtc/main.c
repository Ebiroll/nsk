/*
 * webrtc: a WebRTC peer on NSK, built on libpeer (github.com/sepfy/libpeer).
 *
 *   run /proc/boot/webrtc [0 S]  connect to the public MQTT broker
 *                                broker.emqx.io (over TLS) and wait for a
 *                                viewer: our page, user/webrtc/viewer.html.
 *                                Only viewers whose ed25519 key is in
 *                                /sd/authorized_keys get in (signaling.c).
 *                                They get a test pattern as H.264 video and
 *                                a shell (term.c) on the data channel.
 *                                S, the picture size: 0 640x480 at 15 frames
 *                                a second (the default), 1 320x240 at 15,
 *                                2 1280x720 at 10, 3 no video.
 *   run /proc/boot/webrtc 2 [S]  the same, and pairing for 10 minutes: prints
 *                                a code; the browser that gives it has its key
 *                                added, and a new code is printed for the next.
 *   run /proc/boot/webrtc 1      self test: two peers in this process over
 *                                this board's own address. ICE, DTLS, SCTP
 *                                and a data channel, without the Internet.
 *
 * The device's name (in the MQTT topics nsk/<name>/...) is made up on the
 * first run and kept in /sd/webrtc_id when there is a card, so it stays
 * the same. See user/webrtc/README.md.
 *
 * The data channel's messages, as text: "ping" gets "pong"; the page sends
 * "o" to get a shell and "t<keys>"; the board sends "t<output>", and "x"
 * when the shell has ended.
 */
#ifdef __USAGE
%C - a WebRTC peer: video test pattern and a shell, for our viewer page

%C [0 S]     wait for a viewer (MQTT signaling over TLS)
%C 2 [S]     the same, and pairing for 10 minutes
%C 1         self test
S: 0 640x480 (default), 1 320x240, 2 1280x720, 3 no video
See user/webrtc/README.md.
#endif
#include <errno.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <nsk.h>
#include "neutrino.h"
#include "peer.h"
#include "video.h"
#include "signaling.h"
#include "term.h"

#define ID_FILE     "/sd/webrtc_id"
#define STUN        "stun:stun.l.google.com:19302"
#define STACK       (256 * 1024)        /* a TLS handshake needs more than the default */

static volatile int stop;

static int start_thread(void *(*fn)(void *), void *arg, const char *name)
{
    pthread_attr_t a = { 0 };
    pthread_t t;
    a.__stacksize = STACK;
    if (pthread_create(&t, &a, fn, arg) != 0)
        return -1;
    pthread_setname_np(t, name);
    return t;
}

/* ---- the device, signaled through MQTT ----------------------------------------- */

static PeerConnection *g_pc;
static volatile PeerConnectionState g_state;
static volatile int want_key;               /* the viewer asked for a key frame */

static volatile int term_sid = -1;          /* the stream the page's terminal uses */

static void viewer_gone(void)
{
    if (term_sid >= 0)
        term_hangup();
    term_sid = -1;
}

static void on_state(PeerConnectionState state, void *data)
{
    (void)data;
    printf("webrtc: %s\n", peer_connection_state_to_string(state));
    if (state == PEER_CONNECTION_CONNECTED)
        want_key = 1;
    if (state != PEER_CONNECTION_CONNECTED && g_state == PEER_CONNECTION_CONNECTED)
        viewer_gone();
    g_state = state;
}

static void on_keyframe_request(void *data)
{
    (void)data;
    want_key = 1;
}

static const struct { int w, h, fps, kbps; } sizes[] = {
    { 640, 480, 15, 1000 }, { 320, 240, 15, 400 }, { 1280, 720, 10, 2500 },
};

/* Frames while a viewer is connected, at the frame rate; a line of figures
   every 5 seconds */
static void video_loop(int fps)
{
    uint64_t period = 1000000000ULL / (unsigned)fps, next = ClockTime();
    uint64_t t_report = next, encode_ns = 0, bytes = 0;
    unsigned frames = 0, keys = 0;
    while (!stop) {
        uint64_t now = ClockTime();
        if (g_state != PEER_CONNECTION_CONNECTED) {
            usleep(20000);
            next = t_report = now;
            frames = keys = 0;
            bytes = encode_ns = 0;
            continue;
        }
        if (now < next) {
            usleep((unsigned)((next - now) / 1000));
            continue;
        }
        next += period;
        if (now > next + 4 * period)            /* far behind: drop frames, not time */
            next = now + period;
        int key = want_key, size;
        want_key = 0;
        const uint8_t *frame = video_next(&size, key);
        uint64_t t1 = ClockTime();
        encode_ns += t1 - now;
        if (frame && size > 0 && g_state == PEER_CONNECTION_CONNECTED) {
            sig_lock();
            peer_connection_send_video(g_pc, frame, (size_t)size);
            sig_unlock();
            frames++;
            keys += key;
            bytes += (uint64_t)size;
        }
        if (t1 - t_report >= 5000000000ULL && frames) {
            uint64_t ms = (t1 - t_report) / 1000000;
            printf("webrtc: video %u frames (%u key) in %lu ms: %lu.%lu frames/s, %lu kbit/s, "
                   "encoding %lu ms a frame\n", frames, keys, (unsigned long)ms,
                   (unsigned long)(frames * 1000ULL / ms), (unsigned long)(frames * 10000ULL / ms % 10),
                   (unsigned long)(bytes * 8 / ms), (unsigned long)(encode_ns / frames / 1000000));
            t_report = t1;
            frames = keys = 0;
            bytes = encode_ns = 0;
        }
    }
}

static void on_open(void *data)
{
    (void)data;
    printf("webrtc: data channel open\n");
}

/* The viewer closed the page (its SCTP association ended): end this
   connection at once, so that the next viewer need not wait for the STUN
   keepalive to time out. Called on the connection thread. */
static void on_close(void *data)
{
    (void)data;
    printf("webrtc: data channel closed: the viewer left\n");
    peer_connection_close(g_pc);            /* does not call on_state */
    g_state = PEER_CONNECTION_CLOSED;
    viewer_gone();
}

/* A new viewer ends the connected one's session (signaling.c) */
static void on_takeover(void)
{
    g_state = PEER_CONNECTION_CLOSED;
    viewer_gone();
}

static void on_message(char *msg, size_t len, void *data, uint16_t sid)
{
    (void)data;
    if (len == 4 && !memcmp(msg, "ping", 4)) {
        peer_connection_datachannel_send_sid(g_pc, "pong", 4, sid);
        return;
    }
    if (len == 1 && msg[0] == 'o') {        /* the page opens its terminal */
        term_ended();                       /* a shell that ended before is old news */
        term_sid = sid;
        term_open();
        return;
    }
    if (len >= 1 && msg[0] == 't') {
        term_input(msg + 1, (unsigned)len - 1);
        return;
    }
    printf("webrtc: message on channel %u: %.*s\n", sid, (int)(len > 80 ? 80 : len), msg);
    peer_connection_datachannel_send_sid(g_pc, msg, len, sid);
}

/* The shell's output to the page, in messages of up to 1 KB */
static void term_flush(void)
{
    char buf[1025];
    unsigned n;
    if (term_sid < 0 || g_state != PEER_CONNECTION_CONNECTED)
        return;
    while ((n = term_take(buf + 1, sizeof(buf) - 1)) > 0) {
        buf[0] = 't';
        peer_connection_datachannel_send_sid(g_pc, buf, n + 1, (uint16_t)term_sid);
    }
    if (term_ended())
        peer_connection_datachannel_send_sid(g_pc, "x", 1, (uint16_t)term_sid);
}

/* The device's connection thread: the broker, the peer connection and the
   terminal's output, in turn */
static void *device_task(void *arg)
{
    PeerConnection *pc = arg;
    while (!stop) {
        sig_poll();
        peer_connection_loop(pc);
        term_flush();
        usleep(1000);
    }
    return 0;
}

static void *connection_task(void *arg)
{
    PeerConnection *pc = arg;
    while (!stop) {
        peer_connection_loop(pc);
        usleep(1000);
    }
    return 0;
}

/* The device's name: from ID_FILE, or made up and saved there */
static void device_id(char *id, size_t n)
{
    int fd = open(ID_FILE, O_RDONLY);
    if (fd >= 0) {
        long r = read(fd, id, n - 1);
        close(fd);
        while (r > 0 && (id[r - 1] == '\n' || id[r - 1] == '\r' || id[r - 1] == ' '))
            r--;
        if (r > 0) {
            id[r] = 0;
            return;
        }
    }
    uint8_t rnd[6] = { 0 };
    if ((fd = open("/dev/random", O_RDONLY)) >= 0) {
        read(fd, rnd, sizeof(rnd));
        close(fd);
    } else {
        uint64_t t = ClockTime();
        memcpy(rnd, &t, sizeof(rnd));
    }
    snprintf(id, n, "nsk-%02x%02x%02x%02x%02x%02x", rnd[0], rnd[1], rnd[2], rnd[3], rnd[4], rnd[5]);
    if ((fd = open(ID_FILE, O_WRONLY | O_CREAT | O_TRUNC)) >= 0) {
        write(fd, id, strlen(id));
        write(fd, "\n", 1);
        close(fd);
    }
}

static int device(int size, int pairing)
{
    if (term_start() != 0) {                /* /dev/ttyw0 is taken: by another webrtc */
        printf("webrtc: another webrtc is running (/dev/ttyw0 exists): \"slay webrtc\" first\n");
        return 1;
    }
    char id[40];
    device_id(id, sizeof(id));

    int video = size >= 0 && size < (int)(sizeof(sizes) / sizeof(sizes[0]));
    PeerConfiguration config = {
        .ice_servers = { { .urls = STUN } },
        .datachannel = DATA_CHANNEL_STRING,
        .video_codec = video ? CODEC_H264 : CODEC_NONE,
        .on_request_keyframe = on_keyframe_request,
    };
    if (video && video_init(sizes[size].w, sizes[size].h, sizes[size].fps, sizes[size].kbps) != 0) {
        printf("webrtc: cannot start the video encoder\n");
        return 1;
    }
    if (peer_init() != 0)
        return 1;
    g_pc = peer_connection_create(&config);
    if (!g_pc) {
        printf("webrtc: cannot create the peer connection\n");
        return 1;
    }
    peer_connection_oniceconnectionstatechange(g_pc, on_state);
    peer_connection_ondatachannel(g_pc, on_message, on_open, on_close);

    sig_start(g_pc, id, pairing, on_takeover);
    printf("webrtc: this board is \"%s\": open viewer.html and give it that name\n", id);

    int t1 = start_thread(device_task, g_pc, "webrtc-pc");
    if (t1 < 0) {
        printf("webrtc: cannot start threads\n");
        return 1;
    }
    if (video)
        video_loop(sizes[size].fps);
    pthread_join(t1, 0);
    return 0;
}

/* ---- self test: two peers in this process ---------------------------------------- */

static int passed, failed;
#define CHECK(c) do { if (c) passed++; else { failed++; \
    printf("webrtc: FAILED line %d: %s\n", __LINE__, #c); } } while (0)

struct side {
    const char *name;
    PeerConnection *pc;
    volatile PeerConnectionState state;
    volatile int opened, got;
    char last[64];
};
static struct side A = { "offerer" }, B = { "answerer" };

static void t_state(PeerConnectionState state, void *data)
{
    struct side *s = data;
    s->state = state;
    printf("webrtc: %s %s\n", s->name, peer_connection_state_to_string(state));
}

static void t_open(void *data)
{
    struct side *s = data;
    s->opened = 1;
}

static void t_close(void *data)
{
    (void)data;
}

static void t_message(char *msg, size_t len, void *data, uint16_t sid)
{
    struct side *s = data;
    snprintf(s->last, sizeof(s->last), "%.*s", (int)len, msg);
    s->got++;
    if (s == &A && len == 4 && !memcmp(msg, "ping", 4))
        peer_connection_datachannel_send_sid(A.pc, "pong", 4, sid);
}

static int wait_for(volatile int *flag, int ms)
{
    for (int i = 0; i < ms / 10 && !*flag; i++)
        usleep(10000);
    return *flag;
}

static int connected(void)
{
    return A.state == PEER_CONNECTION_CONNECTED && B.state == PEER_CONNECTION_CONNECTED;
}

/* Datagrams no STUN parser may trip over, sent to the offerer's port from
   outside the session: too big to be STUN, attributes that run past the
   end, a USERNAME longer than its field, a lying header length. */
static void hostile_packets(const char *sdp)
{
    const char *c = strstr(sdp, "a=candidate:");
    char ip[INET_ADDRSTRLEN];
    unsigned port;
    if (!c || sscanf(c, "a=candidate:%*s %*d %*s %*u %15s %u", ip, &port) != 2)
        return;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    inet_pton(AF_INET, ip, &to.sin_addr);
    static uint8_t p[1400];
    for (int kind = 0; kind < 4; kind++) {
        int n = kind == 0 ? (int)sizeof(p) : 64;
        memset(p, 0x41, sizeof(p));
        p[0] = 0x00; p[1] = 0x01;                               /* binding request */
        p[2] = kind == 3 ? 0xff : 0; p[3] = kind == 3 ? 0xff : (uint8_t)(n - 20);
        p[4] = 0x21; p[5] = 0x12; p[6] = 0xa4; p[7] = 0x42;     /* magic cookie */
        p[20] = 0x00; p[21] = kind == 2 ? 0x06 : 0x20;          /* USERNAME, XOR-MAPPED-ADDRESS */
        p[22] = 0xff; p[23] = kind == 1 ? 0xf0 : 0xff;          /* length: past the end */
        sendto(fd, p, (size_t)n, 0, (struct sockaddr *)&to, sizeof(to));
    }
    close(fd);
}

static int selftest(void)
{
    static char offer[8192];               /* libpeer's CONFIG_SDP_BUFFER_SIZE */
    CHECK(peer_init() == 0);
    struct side *sides[2] = { &A, &B };
    for (int i = 0; i < 2; i++) {
        PeerConfiguration config = { .datachannel = DATA_CHANNEL_STRING, .user_data = sides[i] };
        sides[i]->pc = peer_connection_create(&config);
        CHECK(sides[i]->pc != 0);
        if (!sides[i]->pc)
            return 1;
        peer_connection_oniceconnectionstatechange(sides[i]->pc, t_state);
        peer_connection_ondatachannel(sides[i]->pc, t_message, t_open, t_close);
    }

    uint64_t t0 = ClockTime();
    const char *sdp = peer_connection_create_offer(A.pc);
    CHECK(sdp && strstr(sdp, "a=fingerprint:sha-256 ") && strstr(sdp, "a=candidate:"));
    snprintf(offer, sizeof(offer), "%s", sdp);
    hostile_packets(offer);
    printf("webrtc: offer made in %lu ms (a certificate and key)\n",
           (unsigned long)((ClockTime() - t0) / 1000000));
    peer_connection_set_remote_description(B.pc, offer, SDP_TYPE_OFFER);
    sdp = peer_connection_create_answer(B.pc);
    CHECK(sdp && strstr(sdp, "a=setup:active"));
    peer_connection_set_remote_description(A.pc, sdp, SDP_TYPE_ANSWER);

    start_thread(connection_task, A.pc, "webrtc-a");
    start_thread(connection_task, B.pc, "webrtc-b");

    t0 = ClockTime();
    for (int i = 0; i < 1000 && !connected(); i++)
        usleep(10000);
    CHECK(connected());
    printf("webrtc: ICE and DTLS took %lu ms\n", (unsigned long)((ClockTime() - t0) / 1000000));

    CHECK(wait_for(&A.opened, 5000) && wait_for(&B.opened, 5000));
    if (A.opened && B.opened) {
        /* B opens channel "test" on stream 1 (libpeer returns the bytes
           sent), and A answers on the stream a message came on. (libpeer's
           own SCTP, used without usrsctp, acknowledges the open but keeps
           no label: peer_connection_lookup_sid() finds nothing.) */
        CHECK(peer_connection_create_datachannel_sid(B.pc, DATA_CHANNEL_RELIABLE, 0, 0, "test", "", 1) > 0);
        usleep(200000);
        CHECK(peer_connection_datachannel_send_sid(B.pc, "ping", 4, 1) >= 0);
        CHECK(wait_for(&B.got, 3000) && !strcmp(B.last, "pong"));
        /* a message of 1000 bytes, the other way */
        static char big[1000];
        for (unsigned i = 0; i < sizeof(big); i++)
            big[i] = (char)('a' + i % 26);
        int before = B.got;
        CHECK(peer_connection_datachannel_send_sid(A.pc, big, sizeof(big), 1) >= 0);
        for (int i = 0; i < 300 && B.got == before; i++)
            usleep(10000);
        CHECK(B.got == before + 1 && !memcmp(B.last, big, sizeof(B.last) - 1));
    }

    stop = 1;
    usleep(100000);
    printf("webrtc: %d checks passed, %d failed\n", passed, failed);
    return failed;
}

int main(void)
{
    return __nsk_arg[0] == 1 ? selftest() : device((int)__nsk_arg[1], __nsk_arg[0] == 2);
}
