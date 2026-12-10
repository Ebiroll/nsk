/*
 * io-spi: the SPI resource manager, after QNX SDP 8.0's. It is compiled
 * into each SPI driver (spi-rp1 = this file + rp1.c): one program.
 *
 * It reads spi.conf (/etc/system/config/spi/spi.conf; /sd/spi.conf instead
 * if there is one, in place of QNX's "-c config_file"), makes a bus for
 * each [bus] and a device for each [dev], and calls the driver's spi_init()
 * for each bus, which in turn calls spi_create_devs() for the paths,
 * /dev/io-spi/<bus name>/<device name>. Applications open() a device and
 * read(), write() or devctl() it (<hw/io-spi.h>); io-spi turns each into a
 * call of the driver's xfer(). One thread per bus, so a transfer on a bus
 * is never interleaved with another, and chip select is active for exactly
 * one call.
 *
 *   runio spi-<chip> [base [busno]]
 * A base given here replaces base= of that bus in the file: init knows
 * where the controller is on the machine at hand.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <pthread.h>
#include <nsk.h>
#include "iomsg.h"
#include <hw/io-spi.h>

static spi_bus_t *buses;
static spi_ctrl_t ctrl;                 /* [globals] verbose: 0 says errors and warnings, each step one level more */
static const char *conf_path;

int spi_slogf(int severity, const char *fmt, ...)
{
    char line[200];
    va_list ap;
    if (severity > _SLOG_WARNING && severity - _SLOG_WARNING > ctrl.global.verbosity)
        return 0;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    return printf("io-spi: %s\n", line);
}

static spi_bus_t *bus_of(unsigned busno)
{
    for (spi_bus_t *b = buses; b; b = b->next)
        if (b->busno == busno)
            return b;
    return 0;
}

static int plain(const char *name, int underscore)             /* alphanumeric, and '_' in parameter names */
{
    if (!*name)
        return 0;
    for (; *name; name++)
        if (!((*name >= '0' && *name <= '9') || (*name >= 'a' && *name <= 'z') || (*name >= 'A' && *name <= 'Z') ||
              (underscore && *name == '_')))
            return 0;
    return 1;
}

/* the mandatory parameters, as bits of `seen` */
enum { B_BUSNO = 1, B_NAME = 2, B_BASE = 4, B_IRQ = 8, B_CLOCK = 16, B_ALL = 31,
       D_PARENT = 1, D_DEVNO = 2, D_NAME = 4, D_RATE = 8, D_ALL = 15 };

/* A section is complete: check the rules, and put it on its list. */
static int section_end(spi_bus_t *bus, spi_dev_t *dev, unsigned seen)
{
    if (bus) {
        if ((seen & B_ALL) != B_ALL) {
            spi_slogf(_SLOG_ERROR, "%s: a [bus] without all of busno, name, base, irq, input_clock: left out", conf_path);
            return -1;
        }
        for (spi_bus_t *b = buses; b; b = b->next)
            if (b->busno == bus->busno || !strcmp(b->name, bus->name)) {
                spi_slogf(_SLOG_ERROR, "%s: bus number %u or name %s twice: the second is left out", conf_path,
                          bus->busno, bus->name);
                return -1;
            }
        spi_bus_t **end = &buses;
        while (*end)
            end = &(*end)->next;
        *end = bus;
    }
    if (dev) {
        if ((seen & D_ALL) != D_ALL) {
            spi_slogf(_SLOG_ERROR, "%s: a [dev] without all of parent_busno, devno, name, clock_rate: left out", conf_path);
            return -1;
        }
        spi_bus_t *parent = bus_of((unsigned)dev->parent_busno);
        if (!parent) {
            spi_slogf(_SLOG_ERROR, "%s: device %s: no [bus] with busno %d before it: left out", conf_path,
                      dev->devinfo.name, dev->parent_busno);
            return -1;
        }
        spi_dev_t **end = &parent->devlist;
        for (; *end; end = &(*end)->next)
            if ((*end)->devinfo.devno == dev->devinfo.devno || !strcmp((*end)->devinfo.name, dev->devinfo.name)) {
                spi_slogf(_SLOG_ERROR, "%s: bus %s: device number %d or name %s twice: the second is left out",
                          conf_path, parent->name, dev->devinfo.devno, dev->devinfo.name);
                return -1;
            }
        dev->parent_bus = parent;
        *end = dev;
    }
    return 0;
}

/* spi.conf: sections [globals], [bus] and [dev] of parameter=value lines; # starts a comment */
static void parse(char *text)
{
    spi_bus_t *bus = 0;
    spi_dev_t *dev = 0;
    int globals = 0;
    unsigned seen = 0;
    char *save, *line;
    for (line = strtok_r(text, "\n", &save); ; line = strtok_r(0, "\n", &save)) {
        char *hash = line ? strchr(line, '#') : 0;
        if (hash)
            *hash = 0;
        if (line) {                                             /* white space is ignored */
            char *to = line;
            for (char *from = line; *from; from++)
                if (*from != ' ' && *from != '\t' && *from != '\r')
                    *to++ = *from;
            *to = 0;
            if (!*line)
                continue;
        }
        if (!line || line[0] == '[') {                          /* the section before this one is complete */
            if ((bus || dev) && section_end(bus, dev, seen) < 0) {
                free(bus);
                free(dev);
            }
            bus = 0;
            dev = 0;
            globals = 0;
            seen = 0;
            if (!line)
                break;
            if (!strcmp(line, "[bus]"))
                bus = calloc(1, sizeof(*bus));
            else if (!strcmp(line, "[dev]")) {
                if ((dev = calloc(1, sizeof(*dev))))
                    dev->devinfo.cfg = (spi_cfg_t){ 8 | SPI_MODE_BODER_MSB, 0 };    /* the defaults: MSB, 8 bits, cpha cpol 0 */
            } else if (!strcmp(line, "[globals]"))
                globals = 1;
            else
                spi_slogf(_SLOG_ERROR, "%s: unknown section %s", conf_path, line);
            continue;
        }
        char *value = strchr(line, '=');
        if (!value || (!bus && !dev && !globals)) {
            spi_slogf(_SLOG_ERROR, "%s: not understood: %s", conf_path, line);
            continue;
        }
        *value++ = 0;
        unsigned long num = strtoul(value, 0, 0);
        spi_cfg_t *cfg = dev ? &dev->devinfo.cfg : 0;
        if (!plain(line, 1)) spi_slogf(_SLOG_ERROR, "%s: not a parameter name: %s", conf_path, line);
        else if (globals && !strcmp(line, "verbose")) ctrl.global.verbosity = (int)num;
        else if (bus && !strcmp(line, "busno")) bus->busno = (uint32_t)num, seen |= B_BUSNO;
        else if (bus && !strcmp(line, "name") && plain(value, 0)) snprintf(bus->name, sizeof(bus->name), "%s", value), seen |= B_NAME;
        else if (bus && !strcmp(line, "base")) bus->pbase = num, seen |= B_BASE;
        else if (bus && !strcmp(line, "irq")) bus->irq = (int)num, seen |= B_IRQ;
        else if (bus && !strcmp(line, "input_clock")) bus->input_clk = num, seen |= B_CLOCK;
        else if (bus && !strcmp(line, "bs")) bus->bs = strdup(value);
        else if (bus && !strcmp(line, "dma_init_opts")) bus->dma_init_opts = strdup(value);
        else if (bus && !strcmp(line, "dma_attach_opts")) bus->dma_attach_opts = strdup(value);
        else if (bus && !strcmp(line, "dma_thld")) bus->dma_thld = (uint32_t)num;
        else if (dev && !strcmp(line, "parent_busno")) dev->parent_busno = (int)num, seen |= D_PARENT;
        else if (dev && !strcmp(line, "devno")) dev->devinfo.devno = (int)num, seen |= D_DEVNO;
        else if (dev && !strcmp(line, "name") && plain(value, 0)) snprintf(dev->devinfo.name, sizeof(dev->devinfo.name), "%s", value), seen |= D_NAME;
        else if (dev && !strcmp(line, "clock_rate")) cfg->clock_rate = (uint32_t)num, seen |= D_RATE;
        else if (dev && !strcmp(line, "cpha") && num <= 1) cfg->mode = (cfg->mode & ~SPI_MODE_CPHA_1) | (num ? SPI_MODE_CPHA_1 : 0);
        else if (dev && !strcmp(line, "cpol") && num <= 1) cfg->mode = (cfg->mode & ~SPI_MODE_CPOL_1) | (num ? SPI_MODE_CPOL_1 : 0);
        else if (dev && !strcmp(line, "bit_order") && (!strcasecmp(value, "msb") || !strcasecmp(value, "lsb")))
            cfg->mode = (cfg->mode & ~SPI_MODE_BODER_MSB) | (!strcasecmp(value, "msb") ? SPI_MODE_BODER_MSB : 0);
        else if (dev && !strcmp(line, "word_width") && (num == 8 || num == 16 || num == 32))
            cfg->mode = (cfg->mode & ~SPI_MODE_WORD_WIDTH_MASK) | (uint32_t)num;
        else if (dev && !strcmp(line, "idle_insert") && num <= 1)
            cfg->mode = (cfg->mode & ~SPI_MODE_IDLE_INSERT) | (num ? SPI_MODE_IDLE_INSERT : 0);
        else
            spi_slogf(_SLOG_ERROR, "%s: %s section: unknown parameter or bad value: %s=%s", conf_path,
                      bus ? "bus" : dev ? "dev" : "globals", line, value);
    }
}

/* QNX's driver takes "-c config_file"; an NSK program has no command line,
 * so a file on the card stands in for the option. */
static char *config_text(void)
{
    static const char *const places[] = { "/sd/spi.conf", "/etc/system/config/spi/spi.conf" };
    for (unsigned i = 0; i < 2; i++) {
        int fd = open(places[i], O_RDONLY);
        if (fd < 0)
            continue;
        char *text = malloc(8192);
        long got = 0, n;
        while (text && got < 8191 && (n = read(fd, text + got, (size_t)(8191 - got))) > 0)
            got += n;
        close(fd);
        if (text && got > 0) {
            text[got] = 0;
            conf_path = places[i];
            return text;
        }
        free(text);
    }
    return 0;
}

int spi_create_devs(spi_dev_t *devlist)
{
    int made = 0;
    for (spi_dev_t *d = devlist; d; d = d->next) {
        char path[48];
        snprintf(path, sizeof(path), "/dev/io-spi/%s/%s", d->parent_bus->name, d->devinfo.name);
        if (strlen(path) > 31 || (d->resmgr_id = nsk_path_attach(path, d->parent_bus->chid)) < 0) {
            d->resmgr_id = -1;
            spi_slogf(_SLOG_ERROR, "cannot register %s (too long a name, or the driver is running already)", path);
        } else {
            spi_slogf(_SLOG_INFO, "%s: devno %d, %u Hz", path, d->devinfo.devno, d->devinfo.cfg.clock_rate);
            made++;
        }
    }
    return made ? EOK : ENODEV;
}

#define NOCB 32
struct ocb { int coid; spi_dev_t *dev; };

static void *serve(void *arg)
{
    spi_bus_t *bus = arg;
    spi_funcs_t *f = bus->funcs;
    static __thread struct ocb ocbs[NOCB];
    struct {
        union {
            uint16_t type;
            struct _io_devctl dc;
            struct _io_read rd;
            struct _io_write wr;
            struct _io_connect connect;
        } h;
        uint8_t data[SPI_XCHNG_MAX + 96];
    } *msg = malloc(sizeof(*msg));
    _Static_assert(sizeof(msg->h) == 16, "every header is 16 bytes: the data follows at the same place");
    if (!msg)
        return 0;

    for (;;) {
        struct _msg_info info;
        int rcvid = MsgReceive(bus->chid, msg, sizeof(*msg), &info);
        if (rcvid == 0) {
            struct _pulse *p = (void *)msg;
            if (p->code == _PULSE_CODE_DISCONNECT)
                for (int i = 0; i < NOCB; i++)
                    if (ocbs[i].coid == p->value.sival_int)
                        ocbs[i].coid = 0;
            continue;
        }
        if (rcvid < 0)
            continue;
        unsigned got = info.msglen > (int)sizeof(msg->h) ? (unsigned)info.msglen - sizeof(msg->h) : 0;
        struct ocb *o = 0, *spare = 0;
        for (int i = 0; i < NOCB; i++) {
            if (ocbs[i].coid == info.coid)
                o = &ocbs[i];
            else if (!ocbs[i].coid && !spare)
                spare = &ocbs[i];
        }
        if (msg->h.type == _IO_CONNECT) {                       /* open(): which of the bus's devices */
            char want[40];
            spi_dev_t *d;
            ((char *)msg)[sizeof(*msg) - 1] = 0;
            for (d = bus->devlist; d; d = d->next) {
                snprintf(want, sizeof(want), "/dev/io-spi/%s/%s", bus->name, d->devinfo.name);
                if (d->resmgr_id >= 0 && !strcmp(want, (char *)msg + sizeof(msg->h.connect)))
                    break;
            }
            if (!d || (!o && !spare)) {
                MsgError(rcvid, d ? ENFILE : ENOENT);
            } else {
                o = o ? o : spare;
                o->coid = info.coid;
                o->dev = d;
                MsgReply(rcvid, 0, 0, 0);
            }
            continue;
        }
        if (!o) {
            MsgError(rcvid, EBADF);
            continue;
        }
        spi_dev_t *dev = o->dev;
        int e;
        switch (msg->h.type) {
        case _IO_CLOSE:
            o->coid = 0;
            MsgReply(rcvid, 0, 0, 0);
            break;
        case _IO_WRITE: {
            uint32_t n = msg->h.wr.nbytes;
            e = n > SPI_XCHNG_MAX || got < n ? EINVAL : n ? f->xfer(bus->drvhdl, dev, msg->data, n, 0) : EOK;
            if (e)
                MsgError(rcvid, e);
            else
                MsgReply(rcvid, n, 0, 0);
            break;
        }
        case _IO_READ: {                                        /* zeros go out while the bytes come in */
            uint32_t n = msg->h.rd.nbytes > SPI_XCHNG_MAX ? SPI_XCHNG_MAX : msg->h.rd.nbytes;
            e = n ? f->xfer(bus->drvhdl, dev, msg->data, 0, n) : EOK;
            if (e)
                MsgError(rcvid, e);
            else
                MsgReply(rcvid, n, msg->data, n);
            break;
        }
        case _IO_DEVCTL: {
            unsigned out = 0;
            e = EOK;
            switch (msg->h.dc.dcmd) {
            case DCMD_SPI_SET_CONFIG:
                e = got < sizeof(spi_cfg_t) ? EINVAL : f->setcfg(bus->drvhdl, dev, (spi_cfg_t *)(void *)msg->data);
                break;
            case DCMD_SPI_GET_DEVINFO:
                if (msg->h.dc.nbytes < sizeof(spi_devinfo_t)) {
                    e = EINVAL;
                } else {
                    *(spi_devinfo_t *)(void *)msg->data = dev->devinfo;
                    if (f->devinfo)
                        f->devinfo(bus->drvhdl, dev, (spi_devinfo_t *)(void *)msg->data);
                    out = sizeof(spi_devinfo_t);
                }
                break;
            case DCMD_SPI_GET_DRVINFO:
                if (msg->h.dc.nbytes < sizeof(spi_drvinfo_t) || !f->drvinfo) {
                    e = EINVAL;
                } else {
                    memset(msg->data, 0, sizeof(spi_drvinfo_t));
                    f->drvinfo(bus->drvhdl, (spi_drvinfo_t *)(void *)msg->data);
                    out = sizeof(spi_drvinfo_t);
                }
                break;
            case DCMD_SPI_DATA_XCHNG: {
                spi_xchng_t *x = (void *)msg->data;
                if (got < sizeof(*x) || x->nbytes > SPI_XCHNG_MAX || got < sizeof(*x) + x->nbytes ||
                    msg->h.dc.nbytes < sizeof(*x) + x->nbytes)
                    e = EINVAL;
                else if (!(e = x->nbytes ? f->xfer(bus->drvhdl, dev, (uint8_t *)(x + 1), x->nbytes, x->nbytes) : EOK))
                    out = (unsigned)sizeof(*x) + x->nbytes;
                break;
            }
            default:
                e = ENOSYS;                                     /* QNX: ENOTTY */
            }
            if (e) {
                MsgError(rcvid, e);
            } else {
                struct _io_devctl_reply *r = (void *)&msg->h;
                *r = (struct _io_devctl_reply){ 0, 0, out, 0 };
                MsgReply(rcvid, 0, msg, sizeof(*r) + out);
            }
            break;
        }
        default:
            MsgError(rcvid, ENOSYS);
        }
    }
}

int main(void)
{
    char *text = config_text();
    if (!text) {
        printf("io-spi: no /etc/system/config/spi/spi.conf (and no /sd/spi.conf)\n");
        return 1;
    }
    parse(text);
    if (!buses) {
        spi_slogf(_SLOG_ERROR, "%s: no usable [bus] section", conf_path);
        return 1;
    }
    if (__nsk_arg[0]) {                                         /* where the controller really is */
        spi_bus_t *b = bus_of((unsigned)__nsk_arg[1]);
        if (b)
            b->pbase = (uint64_t)__nsk_arg[0];
    }
    spi_bus_t *mine = 0;
    int started = 0;
    for (spi_bus_t *bus = buses; bus; bus = bus->next) {
        if (!bus->devlist) {
            spi_slogf(_SLOG_ERROR, "%s: bus %s has no [dev]: left out", conf_path, bus->name);
            continue;
        }
        bus->spi_ctrl = &ctrl;
        bus->funcs = calloc(1, sizeof(*bus->funcs));
        if (!bus->funcs || (bus->chid = ChannelCreate(0)) < 0)
            continue;
        int e = spi_init(bus);                                  /* the driver: its functions, the devices' paths */
        if (e != EOK || !bus->funcs->xfer || !bus->funcs->setcfg) {
            spi_slogf(_SLOG_INFO, "bus %s: the driver does not start it (error %d)", bus->name, e);
            continue;
        }
        started++;
        pthread_t t;
        if (mine)                                               /* one thread per bus; the first has this one */
            pthread_create(&t, 0, serve, bus);
        else
            mine = bus;
    }
    if (mine)
        serve(mine);
    (void)started;
    return 1;
}
