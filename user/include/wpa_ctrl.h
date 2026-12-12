/* wpa_ctrl: the control interface of the WPA supplicant, as in QNX SDP 8.0
 * (and wpa_supplicant's wpa_ctrl.h): text commands such as "SCAN",
 * "ADD_NETWORK", "SET_NETWORK 0 ssid \"name\"", "STATUS", answered with
 * text. Here the supplicant is part of io-net (user/net/wifi.c: the chip's
 * firmware does the WPA2 handshake), and the commands travel as NSK
 * messages to the name /var/run/wpa_supplicant/wlan0. user/lib/wpa_ctrl.c. */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#include <stddef.h>
#include <stdint.h>

#define WPA_CTRL_PATH       "/var/run/wpa_supplicant/wlan0"

/* Unsolicited messages, seen by a connection that has done wpa_ctrl_attach() */
#define WPA_CTRL_REQ                    "CTRL-REQ-"
#define WPA_CTRL_RSP                    "CTRL-RSP-"
#define WPA_EVENT_CONNECTED             "CTRL-EVENT-CONNECTED "
#define WPA_EVENT_DISCONNECTED          "CTRL-EVENT-DISCONNECTED "
#define WPA_EVENT_ASSOC_REJECT          "CTRL-EVENT-ASSOC-REJECT "
#define WPA_EVENT_TERMINATING           "CTRL-EVENT-TERMINATING "
#define WPA_EVENT_SCAN_STARTED          "CTRL-EVENT-SCAN-STARTED "
#define WPA_EVENT_SCAN_RESULTS          "CTRL-EVENT-SCAN-RESULTS "
#define WPA_EVENT_SCAN_FAILED           "CTRL-EVENT-SCAN-FAILED "
#define WPA_EVENT_NETWORK_NOT_FOUND     "CTRL-EVENT-NETWORK-NOT-FOUND "
#define WPA_EVENT_TEMP_DISABLED         "CTRL-EVENT-SSID-TEMP-DISABLED "

struct wpa_ctrl;

/* ctrl_path: WPA_CTRL_PATH, or 0 for it. 0 if no supplicant answers. */
struct wpa_ctrl *wpa_ctrl_open(const char *ctrl_path);
void wpa_ctrl_close(struct wpa_ctrl *ctrl);

/* Sends a command and waits for the answer: 0, -1 on error, -2 on timeout.
 * *reply_len: the buffer's size going in, the answer's length coming out
 * (not 0-terminated, as in the original). msg_cb is not used: unsolicited
 * messages come only through wpa_ctrl_recv(). */
int wpa_ctrl_request(struct wpa_ctrl *ctrl, const char *cmd, size_t cmd_len,
                     char *reply, size_t *reply_len, void (*msg_cb)(char *msg, size_t len));

/* Unsolicited messages ("<3>CTRL-EVENT-SCAN-RESULTS " ...): from attach on */
int wpa_ctrl_attach(struct wpa_ctrl *ctrl);
int wpa_ctrl_detach(struct wpa_ctrl *ctrl);
int wpa_ctrl_pending(struct wpa_ctrl *ctrl);                            /* 1: one waits, 0: none, -1: error */
int wpa_ctrl_recv(struct wpa_ctrl *ctrl, char *reply, size_t *reply_len);   /* waits for one */
int wpa_ctrl_get_fd(struct wpa_ctrl *ctrl);                             /* the connection: not for select() */

/* ---- how it travels: the library's and the supplicant's business ---- */
#define _IO_WPA             0x1a0
#define WPA_OP_REQUEST      1       /* text follows; the reply is text */
#define WPA_OP_EVENT        2       /* reply: struct wpa_event_head and the message after number `seq`, if there is one */
struct _io_wpa {
    uint16_t    type;       /* _IO_WPA */
    uint16_t    op;
    uint32_t    seq;
};
struct wpa_event_head {
    uint32_t    seq;        /* of this message; or, with no message, of the newest there is */
    uint32_t    len;        /* 0: no message */
};
#define WPA_REPLY_MAX       4096
#ifdef __cplusplus
}
#endif
