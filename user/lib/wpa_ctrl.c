/* wpa_ctrl: commands to the WPA supplicant in io-net. See <wpa_ctrl.h>. */
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <nsk.h>
#include <wpa_ctrl.h>

struct wpa_ctrl {
    int      coid;
    int      attached;
    uint32_t seq;           /* the last unsolicited message seen */
};

static long request(struct wpa_ctrl *c, int op, uint32_t seq, const char *text, size_t len, void *reply, size_t size)
{
    struct { struct _io_wpa h; char text[512]; } m;
    if (len > sizeof(m.text))
        return -1;
    m.h.type = _IO_WPA;
    m.h.op = (uint16_t)op;
    m.h.seq = seq;
    memcpy(m.text, text, len);
    return MsgSend(c->coid, &m, sizeof(m.h) + len, reply, size);
}

/* The newest message's number, so that only later ones are delivered */
static int newest(struct wpa_ctrl *c)
{
    struct wpa_event_head h;
    if (request(c, WPA_OP_EVENT, 0xffffffffu, 0, 0, &h, sizeof(h)) < 0)
        return -1;
    c->seq = h.seq;
    return 0;
}

struct wpa_ctrl *wpa_ctrl_open(const char *ctrl_path)
{
    struct wpa_ctrl *c = calloc(1, sizeof(*c));
    char pong[8];
    if (!c)
        return 0;
    c->coid = nsk_path_open(ctrl_path ? ctrl_path : WPA_CTRL_PATH);
    if (c->coid < 0 || request(c, WPA_OP_REQUEST, 0, "PING", 4, pong, sizeof(pong)) < 4 ||
        memcmp(pong, "PONG", 4)) {              /* not there, or another server took the open */
        if (c->coid >= 0)
            ConnectDetach(c->coid);
        free(c);
        return 0;
    }
    return c;
}

void wpa_ctrl_close(struct wpa_ctrl *c)
{
    if (!c)
        return;
    ConnectDetach(c->coid);
    free(c);
}

int wpa_ctrl_request(struct wpa_ctrl *c, const char *cmd, size_t cmd_len, char *reply, size_t *reply_len,
                     void (*msg_cb)(char *msg, size_t len))
{
    (void)msg_cb;
    if (cmd_len == 6 && !memcmp(cmd, "ATTACH", 6)) {        /* kept here: the supplicant holds no list of listeners */
        long r = wpa_ctrl_attach(c);
        size_t n = *reply_len < 3 ? *reply_len : 3;
        memcpy(reply, r ? "FAIL\n" : "OK\n", n);
        *reply_len = n;
        return 0;
    }
    if (cmd_len == 6 && !memcmp(cmd, "DETACH", 6)) {
        size_t n = *reply_len < 3 ? *reply_len : 3;
        memcpy(reply, c->attached ? "OK\n" : "FAIL\n", n);
        c->attached = 0;
        *reply_len = n;
        return 0;
    }
    long r = request(c, WPA_OP_REQUEST, 0, cmd, cmd_len, reply, *reply_len);
    if (r < 0)
        return -1;
    *reply_len = (size_t)r < *reply_len ? (size_t)r : *reply_len;
    return 0;
}

int wpa_ctrl_attach(struct wpa_ctrl *c)
{
    if (newest(c))
        return -1;
    c->attached = 1;
    return 0;
}

int wpa_ctrl_detach(struct wpa_ctrl *c)
{
    c->attached = 0;
    return 0;
}

static long next_event(struct wpa_ctrl *c, char *reply, size_t size, int take)
{
    struct { struct wpa_event_head h; char text[256]; } e;
    if (!c->attached || request(c, WPA_OP_EVENT, c->seq, 0, 0, &e, sizeof(e)) < 0)
        return -1;
    if (!e.h.len)
        return 0;
    if (take) {
        size_t n = e.h.len < size ? e.h.len : size;
        memcpy(reply, e.text, n);
        c->seq = e.h.seq;
        return (long)n;
    }
    return 1;
}

int wpa_ctrl_pending(struct wpa_ctrl *c)
{
    long r = next_event(c, 0, 0, 0);
    return r < 0 ? -1 : r > 0;
}

int wpa_ctrl_recv(struct wpa_ctrl *c, char *reply, size_t *reply_len)
{
    for (;;) {
        long r = next_event(c, reply, *reply_len, 1);
        if (r < 0)
            return -1;
        if (r > 0) {
            *reply_len = (size_t)r;
            return 0;
        }
        usleep(50000);
    }
}

int wpa_ctrl_get_fd(struct wpa_ctrl *c)
{
    return c->coid;
}
