/*
 * Wi-Fi: starts io-net, the network process with Espressif's driver, from
 * its place in flash, and talks to the WPA supplicant in it for the shell.
 * It is a separate ELF file because it is larger than the on-chip memory.
 */
#if defined(NSK_WIFI) && !defined(ESP32SIM_RAW_PSRAM)
#include "kernel.h"
#include "iomsg.h"
#include <wpa_ctrl.h>

struct elf_head {
    uint8_t  ident[16];
    uint16_t type, machine;
    uint32_t version, entry, phoff, shoff, flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};
static unsigned image_size;             /* 0: flash holds no io-net */
static int started;

/* A function of the boot ROM, as used by its loader. Address and length
 * are multiples of 4. */
static int flash_read(unsigned from, void *to, unsigned n)
{
    return ((int (*)(uint32_t, uint32_t *, int32_t))0x2f80016c)(from, to, (int32_t)n);
}

/* At boot, before the heap is set up: should memory be kept for it? */
int net_present(void)
{
    _Alignas(4) struct elf_head e;
    if (flash_read(NET_FLASH, &e, sizeof(e)) || memcmp(e.ident, "\177ELF\1\1", 6) || e.machine != 243)
        return 0;
    /* The section headers are at the end of the file. */
    unsigned size = e.shoff + (unsigned)e.shnum * e.shentsize;
    if (e.shoff > NET_SIZE || size > NET_SIZE)
        return 0;
    image_size = size;
    return 1;
}

static int net_start(void)
{
    if (started) return 0;
    if (!image_size) {
        kprintf("No Wi-Fi driver in flash: write the whole of flash.bin\n");
        return -ENODEV;
    }
    if (!rv_psram_bytes) {
        kprintf("Wi-Fi needs PSRAM\n");
        return -ENODEV;
    }
    unsigned size = (image_size + 3) & ~3u;
    uint64_t flags = irq_save();
    kernel_lock();
    void *image = kmalloc_psram(size);
    kernel_unlock();
    irq_restore(flags);
    if (!image) return -ENOMEM;
    int rc = flash_read(NET_FLASH, image, size) ? -EIO : program_start_net(image, image_size);
    flags = irq_save();
    kernel_lock();
    kfree(image);
    kernel_unlock();
    irq_restore(flags);
    if (rc < 0) return rc;
    started = 1;                        /* for good: the radio may go on writing to its memory */
    return 0;
}

/* ---- the supplicant, by messages as in <wpa_ctrl.h> ---- */

static int wpa_coid;
static char *reply;                     /* WPA_REPLY_MAX bytes: the answer to the last command */

static int wpa(const char *format, const char *a, const char *b)
{
    struct { struct _io_wpa h; char text[200]; } q = { .h = { _IO_WPA, WPA_OP_REQUEST, 0 } };
    int n = ksnprintf(q.text, sizeof(q.text), format, a, b);
    int rc = MsgSend(wpa_coid, &q, sizeof(q.h) + n, reply, WPA_REPLY_MAX - 1);
    reply[rc > 0 ? rc : 0] = 0;
    return rc < 0 ? rc : !strncmp(reply, "FAIL", 4) ? -EINVAL : 0;
}

/* The text after `what` in s, or 0 */
static char *after(char *s, const char *what)
{
    unsigned n = strlen(what);
    for (; *s; ++s)
        if (!strncmp(s, what, n)) return s + n;
    return 0;
}

static uint32_t seen;                   /* number of the last unsolicited message read */

static int event(uint32_t after_number, char *text, unsigned size)
{
    struct { struct wpa_event_head h; char text[160]; } e;
    struct _io_wpa q = { _IO_WPA, WPA_OP_EVENT, after_number };
    int rc = MsgSend(wpa_coid, &q, sizeof(q), &e, sizeof(e));
    if (rc < 0) return rc;
    seen = e.h.seq;
    if (!e.h.len) return 0;
    unsigned n = e.h.len < size - 1 ? e.h.len : size - 1;
    memcpy(text, e.text, n);
    text[n] = 0;
    return 1;
}

/* Waits for one of the messages: its number from 1, and what follows it in
 * text. 0 when the time is up, -EINTR with Ctrl-C. */
static int wait_event(const char *const *names, int seconds, char **text)
{
    static char line[160];
    uint64_t end = ClockTime() + seconds * 1000000000ULL;
    while (ClockTime() < end) {
        int rc = event(seen, line, sizeof(line));
        if (rc < 0) return rc;
        if (rc) {
            for (int i = 0; names[i]; ++i)
                if ((*text = after(line, names[i]))) return i + 1;
            continue;
        }
        if (rv_uart_poll()) {
            kprintf("^C\n");
            return -EINTR;
        }
        delay(20);
    }
    return 0;
}

/* Start what is needed, and wait until the radio runs. */
static int supplicant(void)
{
    int rc = net_start();
    if (rc) return rc;
    if (!reply) {
        uint64_t flags = irq_save();
        kernel_lock();
        reply = kmalloc_psram(WPA_REPLY_MAX);
        kernel_unlock();
        irq_restore(flags);
        if (!reply) return -ENOMEM;
    }
    for (int i = 0; i < 200; ++i) {
        if (wpa_coid <= 0) {
            wpa_coid = nsk_path_open(WPA_CTRL_PATH);
            /* until io-net is there, "/" answers, and not to PING */
            if (wpa_coid > 0 && (wpa("PING", 0, 0) || strncmp(reply, "PONG", 4))) {
                ConnectDetach(wpa_coid);
                wpa_coid = 0;
            }
        }
        if (wpa_coid > 0) {
            if ((rc = wpa("STATUS", 0, 0))) {
                kprintf("The network process has ended. Reset the board to start it again.\n");
                return rc;
            }
            char *why = after(reply, "reason=");
            if (!why) return 0;
            if (strncmp(why, "starting", 8)) {
                kprintf("No Wi-Fi: %s", why);
                return -ENODEV;
            }
        }
        delay(50);
    }
    return -ETIMEDOUT;
}

static int scan(void)
{
    static const char *const done[] = { WPA_EVENT_SCAN_RESULTS, 0 };
    char *line;
    event(~0u, 0, 1);
    wpa("SCAN", 0, 0);
    if (strncmp(reply, "OK", 2) && strncmp(reply, "FAIL-BUSY", 9)) return -EBUSY;
    int rc = wait_event(done, 12, &line);
    if (rc < 0) return rc;
    if ((rc = wpa("SCAN_RESULTS", 0, 0))) return rc;
    if (!(line = after(reply, "\n"))) return -EIO;
    if (!*line) kprintf("no networks found\n");
    while (*line) {                     /* bssid, MHz, dBm, security, name */
        char *end = line, *field[5] = { line };
        for (int n = 1; *end && *end != '\n'; ++end)
            if (*end == '\t' && n < 5) {
                *end = 0;
                field[n++] = end + 1;
            }
        if (*end) *end++ = 0;
        if (field[4]) kprintf("%s  %s MHz  %s dBm  %s  %s\n", field[0], field[1], field[2], field[4], field[3]);
        line = end;
    }
    return 0;
}

/* The next word of the line, which may be in quotes */
static char *word(char **at)
{
    char *s = *at, *w, quote = ' ';
    while (*s == ' ') ++s;
    if (*s == '"') quote = *s++;
    for (w = s; *s && *s != quote; ++s) {}
    if (*s) *s++ = 0;
    *at = s;
    return w;
}

static int join_network(const char *ssid, const char *pass)
{
    static const char *const ends[] = { WPA_EVENT_CONNECTED, WPA_EVENT_TEMP_DISABLED,
                                        WPA_EVENT_ASSOC_REJECT, WPA_EVENT_NETWORK_NOT_FOUND, 0 };
    char *text, id[4] = "0";
    /* One network at a time: the new one takes the place of the old. */
    wpa("DISCONNECT", 0, 0);
    wpa("REMOVE_NETWORK all", 0, 0);
    if (wpa("ADD_NETWORK", 0, 0)) return -ENOSPC;
    id[0] = reply[0];
    if (wpa("SET_NETWORK %s ssid \"%s\"", id, ssid)) return -EINVAL;
    if (wpa(*pass ? "SET_NETWORK %s psk \"%s\"" : "SET_NETWORK %s key_mgmt NONE", id, pass)) {
        kprintf("A passphrase has 8 to 63 characters\n");
        return -EINVAL;
    }
    event(~0u, 0, 1);
    wpa("SELECT_NETWORK %s", id, 0);
    kprintf("joining %s ...\n", ssid);
    int rc = wait_event(ends, 40, &text);
    if (rc != 1) {
        wpa("DISCONNECT", 0, 0);
        if (rc < 0) return rc;
        if (rc == 2 && after(text, "reason=")) text = after(text, "reason=");
        kprintf("not joined: %s\n", rc == 0 ? "no answer" : rc == 4 ? "no such network in range" : text);
        return -EIO;
    }
    for (int i = 0; i < 300; ++i) {     /* the address comes from the network's DHCP server */
        if ((rc = wpa("STATUS", 0, 0))) return rc;
        if ((text = after(reply, "ip_address="))) {
            *after(text, "\n") = 0;
            kprintf("connected, address %s", text);
            return 0;
        }
        if (rv_uart_poll()) break;
        delay(100);
    }
    kprintf("connected, but the network gave no address yet\n");
    return 0;
}

static int join(char *args)
{
    char *ssid = word(&args), *pass = word(&args);
    if (!*ssid) {
        kprintf("wifi join <name> [passphrase]; a name with spaces in quotes\n");
        return 0;
    }
    return join_network(ssid, pass);
}

/* The value of a line of wifi.conf: quotes around it are optional. */
static char *value(char *s)
{
    unsigned n = strlen(s);
    if (n >= 2 && s[0] == '"' && s[n-1] == '"') {
        s[n-1] = 0;
        ++s;
    }
    return s;
}

/* As the system starts: joins the network that /etc/wifi.conf of the image
 * names, with an ssid= line and, unless the network is open, a psk= line,
 * the form of /sd/wifi.conf on the other boards. The build puts the file
 * there with WIFI_JOIN=1. Without it nothing of Wi-Fi is started. */
void wifi_auto(void)
{
    static const char path[] = "/etc/wifi.conf";
    char text[160], *ssid = 0;
    const char *pass = "";
    struct ifs_entry e;
    if (ifs_lookup(path, &e) || !S_ISREG(e.mode) || !e.size || e.size >= sizeof(text))
        return;
    memcpy(text, e.data, e.size);
    text[e.size] = 0;
    for (char *line = text; *line; ) {
        char *end = line;
        while (*end && *end != '\n') ++end;
        char *next = *end ? end + 1 : end;
        while (end > line && (end[-1] == '\r' || end[-1] == ' ')) --end;
        *end = 0;
        while (*line == ' ') ++line;
        if (!strncmp(line, "ssid=", 5)) ssid = value(line + 5);
        else if (!strncmp(line, "psk=", 4)) pass = value(line + 4);
        line = next;
    }
    if (!ssid || !*ssid) {
        kprintf("%s has no ssid= line\n", path);
        return;
    }
    kprintf("Wi-Fi: the network of %s; Ctrl-C leaves it\n", path);
    int rc = supplicant();
    if (!rc) rc = join_network(ssid, pass);
    if (rc < 0) kprintf("error %d\n", rc);
}

int wifi_command(const char *op, char *args)
{
    int rc = supplicant();
    if (rc) return rc;
    if (!*op || !strcmp(op, "status")) {
        rc = wpa("STATUS", 0, 0);
        kprintf("%s", reply);
    } else if (!strcmp(op, "scan")) {
        rc = scan();
    } else if (!strcmp(op, "join")) {
        rc = join(args);
    } else if (!strcmp(op, "leave")) {
        rc = wpa("DISCONNECT", 0, 0);
    } else if (*op >= 'A' && *op <= 'Z') {
        rc = wpa(*args ? "%s %s" : "%s", op, args);
        kprintf("%s", reply);
    } else {
        kprintf("wifi [status]                  state, network and address\n"
                "wifi scan                      the networks in range\n"
                "wifi join <name> [passphrase]  a name with spaces in quotes\n"
                "wifi leave\n"
                "wifi <COMMAND> ...             as wpa_cli, e.g. STATUS-VERBOSE, LEVEL DEBUG\n");
    }
    return rc;
}
#endif
