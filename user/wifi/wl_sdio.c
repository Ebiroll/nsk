/*
 * wl_sdio: the Raspberry Pi 5's Wi-Fi chip (CYW43455) as the driver of wl.h:
 * pins and reset, firmware load, the firmware's command protocol, scanning,
 * joining (WPA2-PSK by the firmware's own supplicant) and Ethernet frames.
 *
 * From wifi-fwload of the QNX BSP for the Raspberry Pi 5, whose bus
 * functions follow NetBSD's sys/dev/sdmmc/if_bwfm_sdio.c and bwfm.c
 * (Copyright (c) 2010-2016 Broadcom Corporation,
 *  Copyright (c) 2016,2017 Patrick Wildt, ISC licence), on top of sdhc.c.
 * The chip is polled: no SDIO interrupt.
 */
#include <pthread.h>
#include <sys/mman.h>
#include "fwcompat.h"
#include "wl.h"
#include "if_bwfm_sdio.h"
#include "sdhc.h"

int bwfm_debug;

/* After a few bus errors the chip is given up: it would only return garbage */
static int wl_failed;
static void
bus_error(const char *what, uint32_t addr)
{
	static int errors;

	if (wl_failed)
		return;
	printf("wl0: %s %05x failed\n", what, addr);
	if (++errors >= 4) {
		printf("wl0: too many SDIO errors, giving the chip up\n");
		wl_failed = 1;
	}
}

enum bwfm_sdio_clkstate { CLK_NONE, CLK_SDONLY, CLK_PENDING, CLK_AVAIL };

struct bwfm_sdio_softc {
	struct bwfm_softc	 sc_sc;
	uint32_t		 sc_bar0;
	enum bwfm_sdio_clkstate	 sc_clkstate;
	bool			 sc_alp_only;
	bool			 sc_sr_enabled;
	struct bwfm_core	*sc_cc;
	uint32_t		 sc_console_addr;
	uint8_t			 sc_tx_seq;
	uint8_t			 sc_tx_max_seq;
	uint8_t			 sc_rx_seq;
	uint16_t		 sc_reqid;
	uint8_t			 sc_ctl[8192 + 64];	/* last control response */
	size_t			 sc_ctl_len;
	bool			 sc_ctl_valid;
	int			 sc_scanning;		/* a scan is under way */
	int			 sc_scan_new;		/* how many networks it has found */
	uint64_t		 sc_scan_ms;
	int			 sc_scan_count;
	struct wl_bss		 sc_bss[48];		/* the last finished scan's networks */
	struct wl_bss		 sc_newbss[48];		/* those of the scan under way */
	enum wl_state		 sc_state;
	bool			 sc_psk;		/* the join under way has a passphrase */
	uint64_t		 sc_join_ms;		/* when it started */
	uint8_t			 sc_mac[6];
	char			 sc_fwver[96];
	char			 sc_why[80];
	int			 sc_up;			/* what wl_link_change() last heard */
	unsigned		 sc_rx_count, sc_tx_count, sc_tx_drops, sc_rx_errors, sc_gloms;
	char			 sc_rxerr[80];
	uint8_t			 sc_glom[8 * 1024];	/* one frame out of a glom */
	uint8_t			 sc_txbuf[2048];	/* a data frame on its way out */
	uint8_t			 sc_frame[64 * 1024];
	uint8_t			 sc_bounce[64 * 1024];
};

void fw_delay(unsigned us)
{
	if (us >= 1000) {
		(void)usleep(us);
	} else {
		for (uint64_t t = ClockTime(); ClockTime() - t < (uint64_t)us * 1000U; )
			;
	}
}

static void
bwfm_sdio_backplane(struct bwfm_sdio_softc *sc, uint32_t addr)
{
	uint32_t bar0 = addr & ~BWFM_SDIO_SB_OFT_ADDR_MASK;

	if (sc->sc_bar0 == bar0)
		return;
	(void)sdio_write_1(1, BWFM_SDIO_FUNC1_SBADDRLOW, (bar0 >> 8) & 0xff);
	(void)sdio_write_1(1, BWFM_SDIO_FUNC1_SBADDRMID, (bar0 >> 16) & 0xff);
	(void)sdio_write_1(1, BWFM_SDIO_FUNC1_SBADDRHIGH, (bar0 >> 24) & 0xff);
	sc->sc_bar0 = bar0;
}

/* 0x00-0x7ff: function 0; the rest: function 1 */
static uint8_t
bwfm_sdio_read_1(struct bwfm_sdio_softc *sc, uint32_t addr)
{
	uint8_t v = 0;

	if (sdio_read_1(((addr & ~0x7ffU) == 0) ? 0 : 1, addr, &v) != 0)
		bus_error("read_1", addr);
	return v;
}

static void
bwfm_sdio_write_1(struct bwfm_sdio_softc *sc, uint32_t addr, uint8_t data)
{
	if (sdio_write_1(((addr & ~0x7ffU) == 0) ? 0 : 1, addr, data) != 0)
		bus_error("write_1", addr);
}

static uint32_t
bwfm_sdio_read_4(struct bwfm_sdio_softc *sc, uint32_t addr)
{
	uint32_t v = 0;

	bwfm_sdio_backplane(sc, addr);
	addr &= BWFM_SDIO_SB_OFT_ADDR_MASK;
	addr |= BWFM_SDIO_SB_ACCESS_2_4B_FLAG;
	if (sdio_read_ext(1, addr, &v, 4, 1) != 0)
		bus_error("read_4", addr);
	return v;
}

static void
bwfm_sdio_write_4(struct bwfm_sdio_softc *sc, uint32_t addr, uint32_t data)
{
	bwfm_sdio_backplane(sc, addr);
	addr &= BWFM_SDIO_SB_OFT_ADDR_MASK;
	addr |= BWFM_SDIO_SB_ACCESS_2_4B_FLAG;
	if (sdio_write_ext(1, addr, &data, 4, 1) != 0)
		bus_error("write_4", addr);
}

static int
bwfm_sdio_ram_read_write(struct bwfm_sdio_softc *sc, uint32_t reg,
    char *data, size_t left, int write)
{
	uint32_t sbaddr, sdaddr, off;
	size_t size;
	int err;

	err = off = 0;
	while (left > 0) {
		sbaddr = reg + off;
		bwfm_sdio_backplane(sc, sbaddr);

		sdaddr = sbaddr & BWFM_SDIO_SB_OFT_ADDR_MASK;
		size = ulmin(left, (BWFM_SDIO_SB_OFT_ADDR_PAGE - sdaddr));
		sdaddr |= BWFM_SDIO_SB_ACCESS_2_4B_FLAG;

		if (write) {
			memcpy(sc->sc_bounce, data + off, size);
			if (roundup(size, 4) != size)
				memset(sc->sc_bounce + size, 0,
				    roundup(size, 4) - size);
			err = sdio_write_ext(1, sdaddr, sc->sc_bounce,
			    roundup(size, 4), 1);
		} else {
			err = sdio_read_ext(1, sdaddr, sc->sc_bounce,
			    roundup(size, 4), 1);
			memcpy(data + off, sc->sc_bounce, size);
		}
		if (err)
			break;

		off += size;
		left -= size;
	}
	if (err)
		printf("%s: ram %s at %08x failed\n", DEVNAME(sc),
		    write ? "write" : "read", reg + off);
	return err;
}

static uint32_t
bwfm_sdio_dev_read(struct bwfm_sdio_softc *sc, uint32_t reg)
{
	struct bwfm_core *core;

	core = bwfm_chip_get_core(&sc->sc_sc, BWFM_AGENT_CORE_SDIO_DEV);
	return bwfm_sdio_read_4(sc, core->co_base + reg);
}

static void
bwfm_sdio_dev_write(struct bwfm_sdio_softc *sc, uint32_t reg, uint32_t val)
{
	struct bwfm_core *core;

	core = bwfm_chip_get_core(&sc->sc_sc, BWFM_AGENT_CORE_SDIO_DEV);
	bwfm_sdio_write_4(sc, core->co_base + reg, val);
}

static uint32_t
bwfm_sdio_buscore_read(struct bwfm_softc *bwfm, uint32_t reg)
{
	return bwfm_sdio_read_4((void *)bwfm, reg);
}

static void
bwfm_sdio_buscore_write(struct bwfm_softc *bwfm, uint32_t reg, uint32_t val)
{
	bwfm_sdio_write_4((void *)bwfm, reg, val);
}

static int
bwfm_sdio_buscore_prepare(struct bwfm_softc *bwfm)
{
	struct bwfm_sdio_softc *sc = (void *)bwfm;
	uint8_t clkval, clkset, clkmask;
	int i;

	clkset = BWFM_SDIO_FUNC1_CHIPCLKCSR_ALP_AVAIL_REQ |
	    BWFM_SDIO_FUNC1_CHIPCLKCSR_FORCE_HW_CLKREQ_OFF;
	bwfm_sdio_write_1(sc, BWFM_SDIO_FUNC1_CHIPCLKCSR, clkset);

	clkmask = BWFM_SDIO_FUNC1_CHIPCLKCSR_ALP_AVAIL |
	    BWFM_SDIO_FUNC1_CHIPCLKCSR_HT_AVAIL;
	clkval = bwfm_sdio_read_1(sc, BWFM_SDIO_FUNC1_CHIPCLKCSR);

	if ((clkval & ~clkmask) != clkset) {
		printf("%s: wrote 0x%02x read 0x%02x\n", DEVNAME(sc),
		    clkset, clkval);
		return 1;
	}

	for (i = 1000; i > 0; i--) {
		clkval = bwfm_sdio_read_1(sc, BWFM_SDIO_FUNC1_CHIPCLKCSR);
		if (clkval & clkmask)
			break;
	}
	if (i == 0) {
		printf("%s: timeout on ALPAV wait, clkval 0x%02x\n",
		    DEVNAME(sc), clkval);
		return 1;
	}

	clkset = BWFM_SDIO_FUNC1_CHIPCLKCSR_FORCE_HW_CLKREQ_OFF |
	    BWFM_SDIO_FUNC1_CHIPCLKCSR_FORCE_ALP;
	bwfm_sdio_write_1(sc, BWFM_SDIO_FUNC1_CHIPCLKCSR, clkset);
	/*
	 * NetBSD waits 65 us here. On the Pi 5 the first backplane read then
	 * came back with a data CRC error, and the polled host never recovered
	 * from it (every later read returned the block before it).
	 */
	delay(5000);

	bwfm_sdio_write_1(sc, BWFM_SDIO_FUNC1_SDIOPULLUP, 0);

	/*
	 * Seen on the Pi 5: the first backplane read after this can return 0.
	 * Wait until the chip ID register reads the same, non-zero, twice.
	 */
	sc->sc_bar0 = 0xffffffff;
	for (i = 0; i < 50; i++) {
		uint32_t a = bwfm_sdio_read_4(sc, BWFM_CHIP_BASE + BWFM_CHIP_REG_CHIPID);
		uint32_t b = bwfm_sdio_read_4(sc, BWFM_CHIP_BASE + BWFM_CHIP_REG_CHIPID);
		if (a != 0 && a != 0xffffffff && a == b)
			break;
		delay(1000);
	}
	if (i == 50) {
		printf("%s: the backplane does not answer\n", DEVNAME(sc));
		return 1;
	}
	return 0;
}

static void
bwfm_sdio_buscore_activate(struct bwfm_softc *bwfm, uint32_t rstvec)
{
	struct bwfm_sdio_softc *sc = (void *)bwfm;
	struct bwfm_core *core;

	core = bwfm_chip_get_core(&sc->sc_sc, BWFM_AGENT_CORE_SDIO_DEV);
	bwfm_sdio_buscore_write(&sc->sc_sc,
	    core->co_base + BWFM_SDPCMD_INTSTATUS, 0xFFFFFFFF);

	if (rstvec)
		bwfm_sdio_ram_read_write(sc, 0, (char *)&rstvec,
		    sizeof(rstvec), 1);
}

static const struct bwfm_buscore_ops bwfm_sdio_buscore_ops = {
	.bc_read = bwfm_sdio_buscore_read,
	.bc_write = bwfm_sdio_buscore_write,
	.bc_prepare = bwfm_sdio_buscore_prepare,
	.bc_activate = bwfm_sdio_buscore_activate,
};

static void
bwfm_sdio_htclk(struct bwfm_sdio_softc *sc, bool on)
{
	uint32_t clkctl, req;
	int i;

	if (sc->sc_sr_enabled) {
		sc->sc_clkstate = on ? CLK_AVAIL : CLK_SDONLY;
		return;
	}

	if (on) {
		if (sc->sc_alp_only)
			req = BWFM_SDIO_FUNC1_CHIPCLKCSR_ALP_AVAIL_REQ;
		else
			req = BWFM_SDIO_FUNC1_CHIPCLKCSR_HT_AVAIL_REQ;
		bwfm_sdio_write_1(sc, BWFM_SDIO_FUNC1_CHIPCLKCSR, req);

		clkctl = bwfm_sdio_read_1(sc, BWFM_SDIO_FUNC1_CHIPCLKCSR);
		for (i = 0; i < 50; i++) {
			if (BWFM_SDIO_FUNC1_CHIPCLKCSR_CLKAV(clkctl,
			    sc->sc_alp_only))
				break;
			clkctl = bwfm_sdio_read_1(sc,
			    BWFM_SDIO_FUNC1_CHIPCLKCSR);
			(void)usleep(100000);
		}
		if (i >= 50) {
			printf("%s: %s clock avail timeout, CSR %02x\n", DEVNAME(sc),
			    sc->sc_alp_only ? "ALP" : "HT", clkctl);
			return;
		}
		sc->sc_clkstate = CLK_AVAIL;
	} else {
		sc->sc_clkstate = CLK_SDONLY;
		bwfm_sdio_write_1(sc, BWFM_SDIO_FUNC1_CHIPCLKCSR, 0);
	}
}

static void
bwfm_sdio_clkctl(struct bwfm_sdio_softc *sc, enum bwfm_sdio_clkstate newstate)
{
	enum bwfm_sdio_clkstate oldstate = sc->sc_clkstate;

	if (oldstate == newstate)
		return;

	switch (newstate) {
	case CLK_AVAIL:
		if (oldstate == CLK_NONE)
			sc->sc_clkstate = CLK_SDONLY;
		bwfm_sdio_htclk(sc, true);
		break;
	case CLK_SDONLY:
		if (oldstate == CLK_NONE)
			sc->sc_clkstate = newstate;
		else if (oldstate == CLK_AVAIL)
			bwfm_sdio_htclk(sc, false);
		break;
	case CLK_NONE:
		if (oldstate == CLK_AVAIL)
			bwfm_sdio_htclk(sc, false);
		sc->sc_clkstate = newstate;
		break;
	default:
		break;
	}
}

static int
bwfm_nvram_convert(u_char *buf, size_t len, size_t *newlenp)
{
	u_char *src, *dst, *end = buf + len;
	bool skip = false;
	size_t count = 0, pad;
	uint32_t token;

	for (src = buf, dst = buf; src != end; ++src) {
		if (*src == '\n') {
			if (count > 0)
				*dst++ = '\0';
			count = 0;
			skip = false;
			continue;
		}
		if (skip)
			continue;
		if (*src == '#' && count == 0) {
			skip = true;
			continue;
		}
		if (*src == '\r' || *src == ' ')
			continue;
		*dst++ = *src;
		++count;
	}

	count = dst - buf;
	pad = roundup(count + 1, 4) - count;

	if (count + pad + sizeof(token) > len)
		return 1;

	memset(dst, 0, pad);
	count += pad;
	dst += pad;

	token = (count / 4) & 0xffff;
	token |= ~token << 16;
	token = htole32(token);

	memcpy(dst, &token, sizeof(token));
	count += sizeof(token);

	*newlenp = count;
	return 0;
}

static int
bwfm_sdio_load_microcode(struct bwfm_sdio_softc *sc, u_char *ucode, size_t size,
    u_char *nvram, size_t nvlen)
{
	struct bwfm_softc *bwfm = &sc->sc_sc;
	char *verify;
	uint64_t t0 = sdhc_now_ms();
	int err;

	bwfm_sdio_clkctl(sc, CLK_AVAIL);

	if (bwfm_debug) printf("firmware: %zu bytes to 0x%08x\n", size, bwfm->sc_chip.ch_rambase);
	err = bwfm_sdio_ram_read_write(sc, bwfm->sc_chip.ch_rambase,
	    (char *)ucode, size, 1);
	if (err)
		goto out;
	if (bwfm_debug) printf("firmware written in %u ms, verifying\n", (unsigned)(sdhc_now_ms() - t0));

	verify = calloc(1, size);
	err = bwfm_sdio_ram_read_write(sc, bwfm->sc_chip.ch_rambase,
	    verify, size, 0);
	if (err || memcmp(verify, ucode, size)) {
		size_t i;
		for (i = 0; i < size && verify[i] == (char)ucode[i]; i++)
			;
		printf("%s: firmware verification failed at offset %zu of %zu\n", DEVNAME(sc), i, size);
		for (size_t k = (i & ~15UL); k < (i & ~15UL) + 96 && k < size; k += 16) {
			printf("  %06zx wrote", k);
			for (int j = 0; j < 16; j++) printf(" %02x", ucode[k + j]);
			printf("\n         read");
			for (int j = 0; j < 16; j++) printf(" %02x", (uint8_t)verify[k + j]);
			printf("\n");
		}
		free(verify);
		err = 1;
		goto out;
	}
	free(verify);

	if (bwfm_debug) printf("nvram: %zu bytes to 0x%08x\n", nvlen,
	    (unsigned)(bwfm->sc_chip.ch_rambase + bwfm->sc_chip.ch_ramsize - nvlen));
	err = bwfm_sdio_ram_read_write(sc, bwfm->sc_chip.ch_rambase +
	    bwfm->sc_chip.ch_ramsize - nvlen, (char *)nvram, nvlen, 1);
	if (err)
		goto out;

	verify = calloc(1, nvlen);
	err = bwfm_sdio_ram_read_write(sc, bwfm->sc_chip.ch_rambase +
	    bwfm->sc_chip.ch_ramsize - nvlen, verify, nvlen, 0);
	if (err || memcmp(verify, nvram, nvlen)) {
		printf("%s: nvram verification failed\n", DEVNAME(sc));
		free(verify);
		err = 1;
		goto out;
	}
	free(verify);

	if (bwfm_debug) printf("starting the chip's processor, reset vector %08x\n", *(uint32_t *)ucode);
	bwfm_chip_set_active(bwfm, *(uint32_t *)ucode);

out:
	bwfm_sdio_clkctl(sc, CLK_SDONLY);
	return err;
}

/* Print the firmware's console log (it is kept in the chip's RAM) */
static void
bwfm_sdio_console(struct bwfm_sdio_softc *sc)
{
	struct bwfm_softc *bwfm = &sc->sc_sc;
	struct bwfm_sdio_sdpcm sdpcm;
	struct bwfm_sdio_console c;
	uint32_t addr, shaddr;
	char *buf;

	shaddr = bwfm->sc_chip.ch_rambase + bwfm->sc_chip.ch_ramsize - 4;
	if (!bwfm->sc_chip.ch_rambase && sc->sc_sr_enabled)
		shaddr -= bwfm->sc_chip.ch_srsize;
	if (bwfm_sdio_ram_read_write(sc, shaddr, (char *)&addr, sizeof(addr), 0))
		return;
	if (addr == 0 || ((~addr >> 16) & 0xffff) == (addr & 0xffff)) {
		printf("no shared area yet (last RAM word %08x): the firmware has not started\n", addr);
		return;
	}
	if (bwfm_sdio_ram_read_write(sc, addr, (char *)&sdpcm, sizeof(sdpcm), 0))
		return;
	printf("shared area at %08x: flags %08x, console at %08x\n", addr, sdpcm.flags, sdpcm.console_addr);
	if (sdpcm.console_addr == 0)
		return;
	if (bwfm_sdio_ram_read_write(sc, sdpcm.console_addr, (char *)&c, sizeof(c), 0))
		return;
	if (c.log_bufsz == 0 || c.log_bufsz > 65536 || c.log_idx > c.log_bufsz)
		return;
	buf = calloc(1, c.log_bufsz + 1);
	if (bwfm_sdio_ram_read_write(sc, c.log_buf, buf, c.log_bufsz, 0) == 0) {
		printf("---- firmware console ----\n");
		for (uint32_t i = 0; i < c.log_idx; i++)
			if (buf[i] != '\r' && buf[i] != '\0')
				putchar(buf[i]);
		printf("--------------------------\n");
	}
	free(buf);
}

static u_char *
read_file(const char *dir, const char *name, size_t *size, size_t extra)
{
	char path[512];
	struct stat st;
	u_char *p;
	int fd;

	snprintf(path, sizeof(path), "%s/%s", dir, name);
	fd = open(path, O_RDONLY);
	if (fd == -1 || fstat(fd, &st) == -1) {
		printf("wl0: cannot open %s\n", path);
		if (fd != -1)
			close(fd);
		return NULL;
	}
	p = calloc(1, st.st_size + extra);
	for (size_t got = 0; p != NULL && got < (size_t)st.st_size; ) {	/* a read gives one message's worth */
		ssize_t n = read(fd, p + got, (size_t)st.st_size - got);
		if (n <= 0) {
			free(p);
			p = NULL;
		} else {
			got += (size_t)n;
		}
	}
	close(fd);
	if (p == NULL) {
		printf("wl0: cannot read %s\n", path);
		return NULL;
	}
	*size = st.st_size;
	return p;
}

/*
 * The firmware's frame channel (SDIO function 2) and its control protocol,
 * after bwfm_sdio_tx_ctrlframe(), bwfm_sdio_rx_frames() and the BCDC code
 * of NetBSD's driver; polled.
 */
static int
bwfm_sdio_frame_read_write(struct bwfm_sdio_softc *sc, char *data, size_t size,
    int write)
{
	uint32_t addr;

	addr = sc->sc_cc->co_base;
	bwfm_sdio_backplane(sc, addr);
	addr &= BWFM_SDIO_SB_OFT_ADDR_MASK;
	addr |= BWFM_SDIO_SB_ACCESS_2_4B_FLAG;
	if (write)
		return sdio_write_ext(2, addr, data, size, 1);
	return sdio_read_ext(2, addr, data, size, 0);
}

static int
bwfm_sdio_txctl(struct bwfm_sdio_softc *sc, const void *buf, size_t blen)
{
	struct bwfm_sdio_hwhdr *hwhdr = (void *)sc->sc_frame;
	struct bwfm_sdio_swhdr *swhdr = (void *)&hwhdr[1];
	size_t len, roundto, nlen;

	len = sizeof(*hwhdr) + sizeof(*swhdr) + blen;
	roundto = (len > 512 && (len % 512) != 0) ? 512 : 4;
	nlen = roundup(len, roundto);
	if (nlen > sizeof(sc->sc_frame))
		return -1;
	memset(sc->sc_frame, 0, nlen);
	hwhdr->frmlen = htole16(len);
	hwhdr->cksum = htole16(~len);
	swhdr->seqnr = sc->sc_tx_seq;
	swhdr->chanflag = BWFM_SDIO_SWHDR_CHANNEL_CONTROL;
	swhdr->dataoff = sizeof(*hwhdr) + sizeof(*swhdr);
	memcpy(&swhdr[1], buf, blen);
	if (bwfm_sdio_frame_read_write(sc, (char *)sc->sc_frame, nlen, 1) != 0) {
		printf("%s: control frame write failed\n", DEVNAME(sc));
		return -1;
	}
	sc->sc_tx_seq++;
	return 0;
}

void (*wl_rx)(const uint8_t *frame, size_t len);
void (*wl_link_change)(int up);

static void
set_state(struct bwfm_sdio_softc *sc, enum wl_state st)
{
	sc->sc_state = st;		/* wl_poll() tells of the change, when the bus is idle */
}

/* What a network's information elements say of its security */
static uint8_t
bss_security(const uint8_t *ie, size_t len, uint16_t capability)
{
	uint8_t sec = (capability & 0x0010) ? WL_SEC_PRIVACY : 0;

	while (len >= 2 && (size_t)ie[1] + 2 <= len) {
		const uint8_t *akm = NULL;
		size_t n = ie[1], off;

		if (ie[0] == 48 && n >= 8) {				/* RSN */
			sec |= WL_SEC_WPA2;
			off = 2 + 2 + 4;				/* version, group cipher */
			if (off + 2 <= n + 2) {
				off += 2 + 4 * (size_t)(ie[off] | ie[off + 1] << 8);	/* pairwise ciphers */
				if (off + 2 <= n + 2)
					akm = ie + off;
			}
		} else if (ie[0] == 221 && n >= 12 && memcmp(ie + 2, "\x00\x50\xf2\x01", 4) == 0) {
			sec |= WL_SEC_WPA;				/* WPA 1 */
			off = 2 + 4 + 2 + 4;
			if (off + 2 <= n + 2) {
				off += 2 + 4 * (size_t)(ie[off] | ie[off + 1] << 8);
				if (off + 2 <= n + 2)
					akm = ie + off;
			}
		}
		if (akm != NULL) {
			unsigned count = akm[0] | akm[1] << 8;
			for (unsigned i = 0; i < count && (size_t)(akm + 2 + 4 * (i + 1) - ie) <= n + 2; i++) {
				uint8_t type = akm[2 + 4 * i + 3];
				if (type == 2 || type == 6 || type == 8)	/* PSK, PSK-SHA256, SAE */
					sec |= WL_SEC_PSK;
				else if (type == 1 || type == 5)
					sec |= WL_SEC_EAP;
			}
		}
		len -= n + 2;
		ie += n + 2;
	}
	return sec;
}

static void
bwfm_event(struct bwfm_sdio_softc *sc, uint8_t *p, size_t len)
{
	struct bwfm_event *e = (void *)p;
	uint32_t type, status, reason;
	uint16_t flags;

	if (len < sizeof(*e) || ntohs(e->ehdr.ether_type) != BWFM_ETHERTYPE_LINK_CTL)
		return;
	type = ntohl(e->msg.event_type);
	status = ntohl(e->msg.status);
	reason = ntohl(e->msg.reason);
	flags = ntohs(e->msg.flags);
	if (type != BWFM_E_ESCAN_RESULT) {
		if (bwfm_debug)
			printf("wl0: event %u status %u reason %u flags %x\n", type, status, reason, flags);
		switch (type) {
		case BWFM_E_SET_SSID:
			if (sc->sc_state == WL_ASSOCIATING && status != BWFM_E_STATUS_SUCCESS) {
				snprintf(sc->sc_why, sizeof(sc->sc_why), status == 3 ?
				    "network not found" : "association failed (status %u)", status);
				set_state(sc, WL_DISCONNECTED);
			}
			break;
		case BWFM_E_LINK:
			if (flags & 1) {				/* link up */
				if (sc->sc_state == WL_ASSOCIATING)
					set_state(sc, sc->sc_psk ? WL_HANDSHAKE : WL_COMPLETED);
			} else if (sc->sc_state > WL_DISCONNECTED) {
				snprintf(sc->sc_why, sizeof(sc->sc_why), "link lost (reason %u)", reason);
				set_state(sc, WL_DISCONNECTED);
			}
			break;
		case BWFM_E_PSK_SUP:					/* the firmware's supplicant: 6 = keys in place */
			if (status == 6) {
				if (sc->sc_state == WL_HANDSHAKE || sc->sc_state == WL_ASSOCIATING)
					set_state(sc, WL_COMPLETED);
			} else if (reason != 0 && sc->sc_state != WL_COMPLETED && sc->sc_state > WL_DISCONNECTED) {
				snprintf(sc->sc_why, sizeof(sc->sc_why),
				    "WPA2 handshake failed (status %u reason %u): wrong passphrase?", status, reason);
			}
			break;
		case BWFM_E_DEAUTH:
		case BWFM_E_DEAUTH_IND:
		case BWFM_E_DISASSOC:
		case BWFM_E_DISASSOC_IND:
			if (sc->sc_state > WL_DISCONNECTED) {
				if (sc->sc_why[0] == '\0' || sc->sc_state == WL_COMPLETED)
					snprintf(sc->sc_why, sizeof(sc->sc_why), "the access point ended the connection (reason %u)", reason);
				set_state(sc, WL_DISCONNECTED);
			}
			break;
		default:
			break;
		}
		return;
	}
	if (status != BWFM_E_STATUS_PARTIAL) {
		if (sc->sc_scanning) {				/* the scan is over: its list is the one to show */
			memcpy(sc->sc_bss, sc->sc_newbss, sizeof(sc->sc_bss));
			sc->sc_scan_count = sc->sc_scan_new;
			sc->sc_scanning = 0;
		}
		return;
	}
	len -= sizeof(*e);
	struct bwfm_escan_results *res = (void *)&e[1];
	if (len < sizeof(*res))
		return;
	uint8_t *q = (uint8_t *)res->bss_info;
	len -= sizeof(*res);
	for (int i = 0; i < le16toh(res->bss_count); i++) {
		struct bwfm_bss_info bss;
		struct wl_bss *b = NULL;

		if (len < sizeof(bss))
			break;
		memcpy(&bss, q, sizeof(bss));
		for (int k = 0; k < sc->sc_scan_new; k++)		/* seen before in this scan? */
			if (memcmp(sc->sc_newbss[k].bssid, bss.bssid, 6) == 0)
				b = &sc->sc_newbss[k];
		if (b == NULL && sc->sc_scan_new < (int)(sizeof(sc->sc_newbss) / sizeof(sc->sc_newbss[0])))
			b = &sc->sc_newbss[sc->sc_scan_new++];
		if (b != NULL) {
			memset(b, 0, sizeof(*b));
			memcpy(b->bssid, bss.bssid, 6);
			memcpy(b->ssid, bss.ssid, bss.ssid_len > BWFM_MAX_SSID_LEN ? BWFM_MAX_SSID_LEN : bss.ssid_len);
			for (char *c = b->ssid; *c; c++)
				if (*c < 0x20 || *c > 0x7e) *c = '?';
			b->channel = (bss.ctl_ch != 0) ? bss.ctl_ch : (uint8_t)(bss.chanspec & 0xff);
			b->freq = (uint16_t)(b->channel > 14 ? 5000 + 5 * b->channel : b->channel == 14 ? 2484 : 2407 + 5 * b->channel);
			b->rssi = (int16_t)bss.rssi;
			b->security = (uint8_t)(bss.capability & 0x0010 ? WL_SEC_PRIVACY : 0);
			if (bss.ie_offset >= sizeof(bss) && (size_t)bss.ie_offset + bss.ie_length <= len &&
			    (size_t)bss.ie_offset + bss.ie_length <= bss.length)
				b->security = bss_security(q + bss.ie_offset, bss.ie_length, bss.capability);
		}
		if (bss.length < sizeof(bss) || bss.length > len)
			break;
		q += bss.length;
		len -= bss.length;
	}
}

/* What follows the SDPCM header of a data or event frame: the BCDC header,
 * then an Ethernet frame. The firmware's events come as frames too. */
static void
rx_payload(struct bwfm_sdio_softc *sc, uint8_t *p, size_t n)
{
	struct bwfm_proto_bcdc_hdr *bcdc = (void *)p;
	size_t hoff;

	if (n < sizeof(*bcdc))
		return;
	hoff = sizeof(*bcdc) + ((size_t)bcdc->data_offset << 2);
	if (n <= hoff + 14)
		return;
	p += hoff;
	n -= hoff;
	if (p[12] == (BWFM_ETHERTYPE_LINK_CTL >> 8) && p[13] == (BWFM_ETHERTYPE_LINK_CTL & 0xff))
		bwfm_event(sc, p, n);
	else if (wl_rx != NULL && sc->sc_state >= WL_HANDSHAKE) {
		sc->sc_rx_count++;
		wl_rx(p, n);
	}
}

/* A "glom": the firmware packs several frames into one transfer. The table
 * of their lengths came as a frame of its own; the first of them begins
 * with a header for the whole. Returns the length of the frame after it,
 * if the firmware told. */
/* Something wrong in what was received: counted, and the last one kept for wl_counters() */
static void rxerr(struct bwfm_sdio_softc *sc, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void
rxerr(struct bwfm_sdio_softc *sc, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(sc->sc_rxerr, sizeof(sc->sc_rxerr), fmt, ap);
	va_end(ap);
	sc->sc_rx_errors++;
	if (bwfm_debug)
		printf("wl0: %s\n", sc->sc_rxerr);
}

static uint16_t
bwfm_sdio_rx_glom(struct bwfm_sdio_softc *sc, const uint8_t *table, size_t nsub)
{
	const size_t hdrlen = sizeof(struct bwfm_sdio_hwhdr) + sizeof(struct bwfm_sdio_swhdr);
	uint16_t sublen[64], nextlen = 0;

	if (nsub == 0 || nsub > 64)
		return 0;
	memcpy(sublen, table, nsub * 2);		/* the table is in the buffer that is read into next */
	sc->sc_rx_seq = (uint8_t)(sc->sc_rx_seq + nsub);
	sc->sc_gloms++;
	for (size_t i = 0; i < nsub; i++) {
		uint8_t *p = sc->sc_glom;
		size_t slen = le16toh(sublen[i]);
		struct bwfm_sdio_hwhdr hw;
		struct bwfm_sdio_swhdr sw;

		if (roundup(slen, 4) > sizeof(sc->sc_glom) ||
		    bwfm_sdio_frame_read_write(sc, (char *)p, roundup(slen, 4), 0)) {
			rxerr(sc, "glom frame read error, %zu bytes", slen);
			return 0;
		}
		if (i == 0) {					/* skip the header of the whole */
			if (slen < hdrlen)
				continue;
			memcpy(&sw, p + sizeof(hw), sizeof(sw));
			if (sw.dataoff > slen)
				continue;
			p += sw.dataoff;
			slen -= sw.dataoff;
		}
		if (slen < hdrlen)
			continue;
		memcpy(&hw, p, sizeof(hw));
		memcpy(&sw, p + sizeof(hw), sizeof(sw));
		if ((hw.frmlen ^ hw.cksum) != 0xffff || hw.frmlen < hdrlen || hw.frmlen > slen ||
		    sw.dataoff < hdrlen || sw.dataoff > hw.frmlen)
			continue;
		sc->sc_tx_max_seq = sw.maxseqnr;
		nextlen = (uint16_t)sw.nextlen << 4;
		switch (sw.chanflag & BWFM_SDIO_SWHDR_CHANNEL_MASK) {
		case BWFM_SDIO_SWHDR_CHANNEL_EVENT:
		case BWFM_SDIO_SWHDR_CHANNEL_DATA:
			rx_payload(sc, p + sw.dataoff, hw.frmlen - sw.dataoff);
			break;
		default:
			break;
		}
	}
	return nextlen;
}

static void
bwfm_sdio_rx_frames(struct bwfm_sdio_softc *sc)
{
	struct bwfm_sdio_hwhdr *hwhdr = (void *)sc->sc_frame;
	struct bwfm_sdio_swhdr *swhdr = (void *)&hwhdr[1];
	char *data = (char *)&swhdr[1];
	const size_t hdrlen = sizeof(*hwhdr) + sizeof(*swhdr);
	size_t flen, off, len;
	uint16_t nextlen = 0;

	for (;;) {
		len = nextlen ? nextlen : hdrlen;
		nextlen = 0;
		if (len > sizeof(sc->sc_frame))
			break;
		if (bwfm_sdio_frame_read_write(sc, (char *)sc->sc_frame, len, 0)) {
			rxerr(sc, "frame read error, %zu bytes", len);
			break;
		}
		if (hwhdr->frmlen == 0 && hwhdr->cksum == 0)
			break;					/* nothing more */
		if ((hwhdr->frmlen ^ hwhdr->cksum) != 0xffff) {
			rxerr(sc, "frame checksum error (%04x %04x)", hwhdr->frmlen, hwhdr->cksum);
			break;
		}
		if (hwhdr->frmlen < hdrlen || (len > hdrlen && hwhdr->frmlen > len)) {
			rxerr(sc, "frame length error");
			break;
		}
		sc->sc_rx_seq = swhdr->seqnr + 1;
		sc->sc_tx_max_seq = swhdr->maxseqnr;
		flen = hwhdr->frmlen - hdrlen;
		if (flen == 0) {
			nextlen = (uint16_t)swhdr->nextlen << 4;
			continue;
		}
		if (len <= hdrlen) {
			if (roundup(flen, 4) > sizeof(sc->sc_frame) - hdrlen)
				break;
			if (bwfm_sdio_frame_read_write(sc, data, roundup(flen, 4), 0)) {
				rxerr(sc, "frame body read error, %zu bytes", flen);
				break;
			}
		}
		if (swhdr->dataoff < hdrlen || (size_t)(swhdr->dataoff - hdrlen) > flen) {
			rxerr(sc, "bad data offset %u", swhdr->dataoff);
			break;
		}
		off = swhdr->dataoff - hdrlen;
		nextlen = (uint16_t)swhdr->nextlen << 4;

		switch (swhdr->chanflag & BWFM_SDIO_SWHDR_CHANNEL_MASK) {
		case BWFM_SDIO_SWHDR_CHANNEL_CONTROL:
			if (flen - off <= sizeof(sc->sc_ctl)) {
				memcpy(sc->sc_ctl, data + off, flen - off);
				sc->sc_ctl_len = flen - off;
				sc->sc_ctl_valid = true;
			}
			break;
		case BWFM_SDIO_SWHDR_CHANNEL_EVENT:
		case BWFM_SDIO_SWHDR_CHANNEL_DATA:
			rx_payload(sc, (uint8_t *)data + off, flen - off);
			break;
		case BWFM_SDIO_SWHDR_CHANNEL_GLOM:
			nextlen = bwfm_sdio_rx_glom(sc, (uint8_t *)data + off, (flen - off) / 2);
			break;
		default:
			rxerr(sc, "unknown channel %u", swhdr->chanflag & 0xf);
			break;
		}
	}
}

/* One pass over the firmware's interrupt status; returns it */
static uint32_t
bwfm_sdio_poll(struct bwfm_sdio_softc *sc)
{
	uint32_t intstat, hostint;

	intstat = bwfm_sdio_dev_read(sc, BWFM_SDPCMD_INTSTATUS);
	if (intstat)
		bwfm_sdio_dev_write(sc, BWFM_SDPCMD_INTSTATUS, intstat);
	if (intstat & SDPCMD_INTSTATUS_HMB_HOST_INT) {
		hostint = bwfm_sdio_dev_read(sc, SDPCMD_TOHOSTMAILBOXDATA);
		bwfm_sdio_dev_write(sc, SDPCMD_TOSBMAILBOX, SDPCMD_TOSBMAILBOX_INT_ACK);
		if (hostint & SDPCMD_TOHOSTMAILBOXDATA_FWHALT)
			printf("%s: firmware halted\n", DEVNAME(sc));
	}
	if (intstat & SDPCMD_INTSTATUS_HMB_FRAME_IND)
		bwfm_sdio_rx_frames(sc);
	return intstat;
}

/* BCDC command: returns 0, the firmware's status, or -1 */
static int
bwfm_dcmd(struct bwfm_sdio_softc *sc, int cmd, void *buf, size_t len, int set)
{
	static struct bwfm_proto_bcdc_dcmd dcmd;
	struct bwfm_proto_bcdc_dcmd *r = (void *)sc->sc_ctl;
	uint16_t reqid = sc->sc_reqid++;
	uint64_t end;

	if (len > sizeof(dcmd.buf))
		return -1;
	memset(&dcmd.hdr, 0, sizeof(dcmd.hdr));
	dcmd.hdr.cmd = htole32(cmd);
	dcmd.hdr.len = htole32(len);
	dcmd.hdr.flags = htole32((set ? BWFM_BCDC_DCMD_SET : BWFM_BCDC_DCMD_GET) |
	    BWFM_BCDC_DCMD_ID_SET(reqid) | BWFM_BCDC_DCMD_IF_SET(0));
	memcpy(dcmd.buf, buf, len);
	sc->sc_ctl_valid = false;
	if (bwfm_sdio_txctl(sc, &dcmd, sizeof(dcmd.hdr) + len) != 0)
		return -1;

	end = sdhc_now_ms() + 2000;
	for (;;) {
		(void)bwfm_sdio_poll(sc);
		if (sc->sc_ctl_valid) {
			sc->sc_ctl_valid = false;
			if (sc->sc_ctl_len >= sizeof(r->hdr) &&
			    BWFM_BCDC_DCMD_ID_GET(le32toh(r->hdr.flags)) == reqid)
				break;
		}
		if (sdhc_now_ms() > end) {
			printf("%s: no answer to command %d\n", DEVNAME(sc), cmd);
			return -1;
		}
		(void)usleep(1000);
	}
	if (!set) {
		size_t n = sc->sc_ctl_len - sizeof(r->hdr);
		memcpy(buf, r->buf, n < len ? n : len);
	}
	if (le32toh(r->hdr.flags) & BWFM_BCDC_DCMD_ERROR)
		return (int)le32toh(r->hdr.status);
	return 0;
}

static int
bwfm_cmd_set_int(struct bwfm_sdio_softc *sc, int cmd, uint32_t val)
{
	val = htole32(val);
	return bwfm_dcmd(sc, cmd, &val, sizeof(val), 1);
}

static int
bwfm_var_get(struct bwfm_sdio_softc *sc, const char *name, void *data, size_t len)
{
	static char buf[8192];
	size_t n = strlen(name) + 1;
	int err;

	if (n + len > sizeof(buf))
		return -1;
	memset(buf, 0, n + len);
	memcpy(buf, name, n);
	err = bwfm_dcmd(sc, BWFM_C_GET_VAR, buf, (n > len) ? n : len, 0);
	memcpy(data, buf, len);
	return err;
}

static int
bwfm_var_set(struct bwfm_sdio_softc *sc, const char *name, const void *data, size_t len)
{
	static char buf[8192];
	size_t n = strlen(name) + 1;

	if (n + len > sizeof(buf))
		return -1;
	memcpy(buf, name, n);
	memcpy(buf + n, data, len);
	return bwfm_dcmd(sc, BWFM_C_SET_VAR, buf, n + len, 1);
}

static int
bwfm_var_set_int(struct bwfm_sdio_softc *sc, const char *name, uint32_t val)
{
	val = htole32(val);
	return bwfm_var_set(sc, name, &val, sizeof(val));
}


/* ---- the driver of wl.h ------------------------------------------------------- */

static struct bwfm_sdio_softc softc;
static pthread_mutex_t wl_lock;
static int wl_running;

#define LOCK()   pthread_mutex_lock(&wl_lock)
#define UNLOCK() pthread_mutex_unlock(&wl_lock)

/* The SoC's own GPIOs (not RP1's): the SDIO pins of the Wi-Fi chip and its
 * power pin WL_ON. Where a pin's function is selected differs between the
 * two steppings of the BCM2712: C1 (Pi 5 revision 1.0) and D0 (1.1, the
 * 2 GB and 16 GB boards, CM5, Pi 500). */
#define BCM2712_PINMUX	0x107d504100ULL
#define BCM2712_GPIO	0x107d508500ULL
#define WL_ON		28

static int
soc_is_d0(void)
{
	char line[200];
	unsigned rev = 0;
	int fd = open("/dev/board", O_RDONLY), n;
	const char *p;

	if (fd < 0)
		return -1;
	n = (int)read(fd, line, sizeof(line) - 1);
	close(fd);
	if (n <= 0)
		return -1;
	line[n] = '\0';
	if ((p = strstr(line, "revision ")) == NULL)
		return -1;
	rev = (unsigned)strtoul(p + 9, NULL, 16);
	/* new-style code: type in bits 4..11 (0x17 = Pi 5), revision in bits 0..3 */
	return !(((rev >> 4) & 0xff) == 0x17 && (rev & 0xf) == 0);
}

static int
wl_pins(int verbose)
{
	static volatile uint32_t *mux, *gpio;
	static const struct { uint8_t pin, c1_fsel, pull; } pins[] = {
		{ 30, 4, 0 }, { 31, 4, 2 }, { 32, 4, 2 }, { 33, 3, 2 }, { 34, 4, 2 }, { 35, 3, 2 },
	};
	int d0 = soc_is_d0();

	if (d0 < 0) {
		printf("wl0: cannot read the board revision from /dev/board\n");
		return -1;
	}
	if (mux == NULL) {
		mux = mmap_device_memory(NULL, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, BCM2712_PINMUX & ~0xfffULL);
		gpio = mmap_device_memory(NULL, 0x1000, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0, BCM2712_GPIO & ~0xfffULL);
		if (mux == MAP_FAILED || gpio == MAP_FAILED) {
			mux = NULL;
			printf("wl0: cannot map the SoC's pin registers\n");
			return -1;
		}
		mux = (void *)((uintptr_t)mux + (BCM2712_PINMUX & 0xfff));
		gpio = (void *)((uintptr_t)gpio + (BCM2712_GPIO & 0xfff));
	}
	for (unsigned i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
		unsigned idx = d0 ? pins[i].pin - 8U : pins[i].pin;	/* D0 has fewer pins: 30 is its 22nd */
		unsigned fsel = d0 ? 1U : pins[i].c1_fsel;		/* the SD2 function */
		unsigned pad = idx + (d0 ? 65U : 112U);
		uint32_t v;

		v = mux[idx / 8];
		mux[idx / 8] = (v & ~(0xfU << (idx % 8 * 4))) | (fsel << (idx % 8 * 4));
		v = mux[pad / 15];
		mux[pad / 15] = (v & ~(3U << (pad % 15 * 2))) | ((uint32_t)pins[i].pull << (pad % 15 * 2));
	}
	/* WL_ON: an output of the first GPIO bank (data at +4, direction at +8, where 1 is input).
	 * Low, then high: the chip has to come fresh out of reset. */
	{
		unsigned idx = d0 ? WL_ON - 8U : WL_ON;
		uint32_t v = mux[idx / 8];

		gpio[1] &= ~(1U << WL_ON);
		gpio[2] &= ~(1U << WL_ON);
		mux[idx / 8] = v & ~(0xfU << (idx % 8 * 4));		/* function 0: GPIO */
		(void)usleep(300000);
		gpio[1] |= 1U << WL_ON;
		(void)usleep(300000);
	}
	if (verbose)
		printf("wl0: BCM2712 %s, SDIO pins and WL_ON set\n", d0 ? "D0" : "C1");
	return 0;
}

static int
wl_clm(struct bwfm_sdio_softc *sc, const char *dir)
{
	size_t clmsize = 0, off = 0, len;
	u_char *clm = read_file(dir, "brcmfmac43455-sdio.clm_blob", &clmsize, 0);
	struct bwfm_dload_data *d;
	int err = 0;

	if (clm == NULL)
		return -1;					/* not fatal: fewer channels */
	d = malloc(sizeof(*d) + BWFM_DLOAD_MAX_LEN);
	while (d != NULL && off < clmsize) {
		len = (clmsize - off < BWFM_DLOAD_MAX_LEN) ? clmsize - off : BWFM_DLOAD_MAX_LEN;
		d->flag = BWFM_DLOAD_FLAG_HANDLER_VER_1;
		if (off == 0)
			d->flag |= BWFM_DLOAD_FLAG_BEGIN;
		if (off + len == clmsize)
			d->flag |= BWFM_DLOAD_FLAG_END;
		d->type = BWFM_DLOAD_TYPE_CLM;
		d->len = len;
		d->crc = 0;
		memcpy(d->data, clm + off, len);
		if ((err = bwfm_var_set(sc, "clmload", d, sizeof(*d) + len)) != 0) {
			printf("wl0: could not load the regulatory blob (%d)\n", err);
			break;
		}
		off += len;
	}
	free(d);
	free(clm);
	return err;
}

int
wl_start(const char *dir, int verbose)
{
	struct bwfm_sdio_softc *sc = &softc;
	struct bwfm_softc *bwfm = &sc->sc_sc;
	struct bwfm_core *core;
	uint8_t evmask[BWFM_EVENT_MASK_LEN];
	size_t ucsize = 0, nvlen = 0, nvsize = 0;
	u_char *ucode, *nvram;
	uint32_t reg, clk, tmp = 0;
	static int once;
	int err;

	if (!once++)
		pthread_mutex_init(&wl_lock, NULL);
	if (wl_running)
		return 0;
	bwfm_debug = verbose > 1;
	sdhc_verbose = verbose > 2;

	ucode = read_file(dir, "brcmfmac43455-sdio.bin", &ucsize, 0);
	nvram = read_file(dir, "brcmfmac43455-sdio.txt", &nvlen, 16);
	if (ucode == NULL || nvram == NULL)
		goto fail;
	if (bwfm_nvram_convert(nvram, nvlen + 16, &nvsize)) {
		printf("wl0: cannot convert the nvram file\n");
		goto fail;
	}
	if (wl_pins(verbose) != 0 || sdhc_init(25000000) != 0)
		goto fail;

	/* as bwfm_sdio_attach() */
	memset(sc, 0, offsetof(struct bwfm_sdio_softc, sc_glom));
	wl_failed = 0;
	sc->sc_bar0 = 0xffffffff;
	(void)sdio_set_blocklen(1, 64);
	(void)sdio_set_blocklen(2, 512);
	if (sdio_function_enable(1) != 0) {
		printf("wl0: cannot enable SDIO function 1\n");
		goto fail;
	}
	bwfm_sdio_write_1(sc, BWFM_SDIO_FUNC1_CHIPCLKCSR,
	    BWFM_SDIO_FUNC1_CHIPCLKCSR_FORCE_HW_CLKREQ_OFF |
	    BWFM_SDIO_FUNC1_CHIPCLKCSR_ALP_AVAIL_REQ);
	bwfm->sc_buscore_ops = &bwfm_sdio_buscore_ops;
	if (bwfm_chip_attach(bwfm) != 0) {
		printf("wl0: no Wi-Fi chip answers\n");
		goto fail;
	}
	if (verbose)
		printf("wl0: chip %s rev %u, RAM %u bytes\n", bwfm->sc_chip.ch_name,
		    bwfm->sc_chip.ch_chiprev, bwfm->sc_chip.ch_ramsize);
	sc->sc_cc = bwfm_chip_get_core(bwfm, BWFM_AGENT_CORE_CHIPCOMMON);
	core = bwfm_chip_get_core(bwfm, BWFM_AGENT_CORE_SDIO_DEV);
	if (sc->sc_cc == NULL || core == NULL) {
		printf("wl0: cannot find the chipcommon or SDIO core\n");
		goto fail;
	}
	if (core->co_rev >= 12) {
		reg = bwfm_sdio_read_1(sc, BWFM_SDIO_FUNC1_SLEEPCSR);
		if ((reg & BWFM_SDIO_FUNC1_SLEEPCSR_KSO) == 0) {
			reg |= BWFM_SDIO_FUNC1_SLEEPCSR_KSO;
			bwfm_sdio_write_1(sc, BWFM_SDIO_FUNC1_SLEEPCSR, reg);
		}
	}
	bwfm_sdio_write_1(sc, BWFM_SDIO_CCCR_CARDCTRL,
	    bwfm_sdio_read_1(sc, BWFM_SDIO_CCCR_CARDCTRL) |
	    BWFM_SDIO_CCCR_CARDCTRL_WLANRESET);
	core = bwfm_chip_get_pmu(bwfm);
	bwfm_sdio_write_4(sc, core->co_base + BWFM_CHIP_REG_PMUCONTROL,
	    bwfm_sdio_read_4(sc, core->co_base + BWFM_CHIP_REG_PMUCONTROL) |
	    (BWFM_CHIP_REG_PMUCONTROL_RES_RELOAD <<
	     BWFM_CHIP_REG_PMUCONTROL_RES_SHIFT));
	(void)sdio_function_disable(2);
	bwfm_sdio_write_1(sc, BWFM_SDIO_FUNC1_CHIPCLKCSR, 0);
	sc->sc_clkstate = CLK_SDONLY;

	/* as bwfm_sdio_attachhook() */
	sc->sc_alp_only = true;
	if (bwfm_sdio_load_microcode(sc, ucode, ucsize, nvram, nvsize) != 0) {
		printf("wl0: could not load the firmware\n");
		goto fail;
	}
	sc->sc_alp_only = false;
	(void)usleep(50000);
	bwfm_sdio_clkctl(sc, CLK_AVAIL);
	if (sc->sc_clkstate != CLK_AVAIL) {
		printf("wl0: no HT clock: the firmware did not start\n");
		goto fail;
	}
	clk = bwfm_sdio_read_1(sc, BWFM_SDIO_FUNC1_CHIPCLKCSR);
	bwfm_sdio_write_1(sc, BWFM_SDIO_FUNC1_CHIPCLKCSR,
	    clk | BWFM_SDIO_FUNC1_CHIPCLKCSR_FORCE_HT);
	bwfm_sdio_dev_write(sc, SDPCMD_TOSBMAILBOXDATA,
	    SDPCM_PROT_VERSION << SDPCM_PROT_VERSION_SHIFT);
	if (sdio_function_enable(2) != 0) {
		printf("wl0: cannot enable SDIO function 2 (the firmware's data channel)\n");
		goto fail;
	}
	bwfm_sdio_dev_write(sc, SDPCMD_HOSTINTMASK,
	    SDPCMD_INTSTATUS_HMB_SW_MASK | SDPCMD_INTSTATUS_CHIPACTIVE);
	bwfm_sdio_write_1(sc, BWFM_SDIO_WATERMARK, 8);
	(void)usleep(200000);
	free(ucode);
	free(nvram);
	ucode = nvram = NULL;

	/* the firmware runs: talk to it */
	sc->sc_tx_seq = 0xff;
	sc->sc_tx_max_seq = 0xff;
	(void)bwfm_cmd_set_int(sc, BWFM_C_DOWN, 1);
	if (bwfm_dcmd(sc, BWFM_C_GET_VERSION, &tmp, sizeof(tmp), 0) != 0) {
		printf("wl0: the firmware does not answer commands\n");
		if (verbose)
			bwfm_sdio_console(sc);
		goto fail;
	}
	if (bwfm_var_get(sc, "cur_etheraddr", sc->sc_mac, sizeof(sc->sc_mac)) != 0)
		goto fail;
	(void)wl_clm(sc, dir);
	if (bwfm_var_get(sc, "ver", sc->sc_fwver, sizeof(sc->sc_fwver) - 1) == 0) {
		char *nl = strchr(sc->sc_fwver, '\n');
		if (nl != NULL)
			*nl = '\0';
	}
	if ((err = bwfm_var_set_int(sc, "bus:rxglom", 0)) != 0 && verbose)
		printf("wl0: the firmware keeps packing frames (bus:rxglom: %d)\n", err);
	memset(evmask, 0, sizeof(evmask));
	{
		static const uint8_t ev[] = { BWFM_E_SET_SSID, BWFM_E_DEAUTH, BWFM_E_DEAUTH_IND,
		    BWFM_E_DISASSOC, BWFM_E_DISASSOC_IND, BWFM_E_LINK, BWFM_E_PSK_SUP, BWFM_E_ESCAN_RESULT };
		for (unsigned i = 0; i < sizeof(ev); i++)
			evmask[ev[i] / 8] |= (uint8_t)(1U << (ev[i] % 8));
	}
	if ((err = bwfm_var_set(sc, "event_msgs", evmask, sizeof(evmask))) != 0)
		printf("wl0: could not set the event mask (%d)\n", err);
	(void)bwfm_var_set_int(sc, "mpc", 1);
	if ((err = bwfm_cmd_set_int(sc, BWFM_C_UP, 0)) != 0) {
		printf("wl0: could not bring the radio up (%d)\n", err);
		goto fail;
	}
	(void)bwfm_cmd_set_int(sc, BWFM_C_SET_INFRA, 1);
	(void)bwfm_cmd_set_int(sc, BWFM_C_SET_AP, 0);
	(void)bwfm_cmd_set_int(sc, BWFM_C_SET_PASSIVE_SCAN, 0);
	(void)bwfm_cmd_set_int(sc, BWFM_C_SET_PM, 0);		/* no power save: the chip is polled anyway */
	(void)bwfm_var_set_int(sc, "arp_ol", 0);		/* the stack answers ARP itself */
	(void)bwfm_var_set_int(sc, "arpoe", 0);
	(void)bwfm_var_set_int(sc, "ndoe", 0);
	(void)bwfm_var_set_int(sc, "toe", 0);
	(void)bwfm_var_set_int(sc, "allmulti", 1);
	sc->sc_state = WL_DISCONNECTED;
	wl_running = 1;
	return 0;
fail:
	free(ucode);
	free(nvram);
	return -1;
}

void
wl_stop(void)
{
	struct bwfm_sdio_softc *sc = &softc;

	if (!wl_running)
		return;
	LOCK();
	(void)bwfm_cmd_set_int(sc, BWFM_C_DISASSOC, 0);
	(void)bwfm_cmd_set_int(sc, BWFM_C_DOWN, 1);
	sc->sc_state = WL_OFF;
	wl_running = 0;
	sdhc_fini();
	UNLOCK();
}

void
wl_poll(void)
{
	struct bwfm_sdio_softc *sc = &softc;
	int up;

	if (!wl_running)
		return;
	LOCK();
	if (wl_failed) {
		sc->sc_state = WL_OFF;
		wl_running = 0;
	} else {
		(void)bwfm_sdio_poll(sc);
		if (sc->sc_scanning && sdhc_now_ms() - sc->sc_scan_ms > 15000)
			sc->sc_scanning = 0;			/* the firmware never said it was done */
	}
	up = sc->sc_state == WL_COMPLETED;
	if (up == sc->sc_up) {
		UNLOCK();
		return;
	}
	sc->sc_up = up;
	UNLOCK();
	if (wl_link_change != NULL)
		wl_link_change(up);
}

enum wl_state wl_state(void) { return softc.sc_state; }
const uint8_t *wl_mac(void) { return softc.sc_mac; }
const char *wl_firmware(void) { return softc.sc_fwver; }
const char *wl_failure(void) { return softc.sc_why; }
const char *wl_key_mgmt(void) { return "WPA2-PSK"; }
int wl_scanning(void) { return wl_running && softc.sc_scanning; }

void
wl_counters(unsigned *rx, unsigned *tx, unsigned *drops)
{
	*rx = softc.sc_rx_count;
	*tx = softc.sc_tx_count;
	*drops = softc.sc_tx_drops;
}

/* Trouble on the bus: how many received transfers were wrong, the last one's
 * message, and how many packed transfers (gloms) came */
const char *
wl_rx_errors(unsigned *errors, unsigned *gloms)
{
	*errors = softc.sc_rx_errors;
	*gloms = softc.sc_gloms;
	return softc.sc_rxerr;
}

int
wl_scan(void)
{
	struct bwfm_sdio_softc *sc = &softc;
	struct bwfm_escan_params params;
	int err;

	if (!wl_running)
		return -1;
	LOCK();
	memset(&params, 0, sizeof(params));
	memset(params.scan_params.bssid, 0xff, sizeof(params.scan_params.bssid));
	params.scan_params.bss_type = DOT11_BSSTYPE_ANY;
	params.scan_params.scan_type = BWFM_SCANTYPE_DEFAULT;
	params.scan_params.nprobes = htole32(-1);
	params.scan_params.active_time = htole32(-1);
	params.scan_params.passive_time = htole32(-1);
	params.scan_params.home_time = htole32(-1);
	params.version = htole32(BWFM_ESCAN_REQ_VERSION);
	params.action = htole16(WL_ESCAN_ACTION_START);
	params.sync_id = htole16(0x1234);
	sc->sc_scan_new = 0;
	err = bwfm_var_set(sc, "escan", &params, sizeof(params));
	if (err == 0) {
		sc->sc_scanning = 1;
		sc->sc_scan_ms = sdhc_now_ms();
	}
	UNLOCK();
	return err ? -1 : 0;
}

int
wl_scan_results(struct wl_bss *list, int max)
{
	struct bwfm_sdio_softc *sc = &softc;
	int n;

	LOCK();
	n = sc->sc_scan_count < max ? sc->sc_scan_count : max;
	memcpy(list, sc->sc_bss, (size_t)n * sizeof(*list));
	UNLOCK();
	return n;
}

int
wl_join(const char *ssid, const char *psk)
{
	struct bwfm_sdio_softc *sc = &softc;
	struct bwfm_ext_join_params *ext;
	struct bwfm_join_params join;
	struct bwfm_wsec_pmk pmk;
	size_t slen = strlen(ssid), plen = psk ? strlen(psk) : 0;
	uint32_t wpa = BWFM_WPA_AUTH_WPA2_PSK, wsec = BWFM_WSEC_AES;
	int err;

	if (!wl_running || slen == 0 || slen > BWFM_MAX_SSID_LEN || (plen != 0 && (plen < 8 || plen > 64)))
		return -1;
	LOCK();
	for (int i = 0; i < sc->sc_scan_count; i++)		/* an old network with WPA 1 only? */
		if (strcmp(sc->sc_bss[i].ssid, ssid) == 0 && (sc->sc_bss[i].security & (WL_SEC_WPA | WL_SEC_WPA2)) == WL_SEC_WPA) {
			wpa = BWFM_WPA_AUTH_WPA_PSK;
			wsec = BWFM_WSEC_AES | BWFM_WSEC_TKIP;
		}
	if (sc->sc_state > WL_DISCONNECTED)
		(void)bwfm_cmd_set_int(sc, BWFM_C_DISASSOC, 0);
	sc->sc_why[0] = '\0';
	sc->sc_psk = plen != 0;
	(void)bwfm_var_set_int(sc, "wpa_auth", plen ? wpa : BWFM_WPA_AUTH_DISABLED);
	(void)bwfm_var_set_int(sc, "wsec", plen ? wsec : BWFM_WSEC_NONE);
	(void)bwfm_var_set_int(sc, "sup_wpa", plen ? 1 : 0);	/* the firmware does the handshake */
	memset(&pmk, 0, sizeof(pmk));
	if (plen) {
		pmk.key_len = htole16(plen);
		pmk.flags = htole16(BWFM_WSEC_PASSPHRASE);	/* 64 hex digits go the same way */
		memcpy(pmk.key, psk, plen);
	}
	err = bwfm_dcmd(sc, BWFM_C_SET_WSEC_PMK, &pmk, sizeof(pmk), 1);
	memset(&pmk, 0, sizeof(pmk));
	if (err != 0 && plen) {
		snprintf(sc->sc_why, sizeof(sc->sc_why), "the firmware refused the passphrase (%d)", err);
		UNLOCK();
		return -1;
	}
	(void)bwfm_var_set_int(sc, "auth", BWFM_AUTH_OPEN);
	(void)bwfm_var_set_int(sc, "mfp", BWFM_MFP_NONE);

	sc->sc_state = WL_ASSOCIATING;
	sc->sc_join_ms = sdhc_now_ms();
	ext = calloc(1, sizeof(*ext));
	err = -1;
	if (ext != NULL) {
		ext->ssid.len = htole32(slen);
		memcpy(ext->ssid.ssid, ssid, slen);
		memset(ext->assoc.bssid, 0xff, sizeof(ext->assoc.bssid));
		ext->scan.scan_type = 0xff;
		ext->scan.nprobes = htole32(-1);
		ext->scan.active_time = htole32(-1);
		ext->scan.passive_time = htole32(-1);
		ext->scan.home_time = htole32(-1);
		err = bwfm_var_set(sc, "join", ext, sizeof(*ext));
		free(ext);
	}
	if (err != 0) {						/* older firmware: the plain command */
		memset(&join, 0, sizeof(join));
		join.ssid.len = htole32(slen);
		memcpy(join.ssid.ssid, ssid, slen);
		memset(join.assoc.bssid, 0xff, sizeof(join.assoc.bssid));
		err = bwfm_dcmd(sc, BWFM_C_SET_SSID, &join, sizeof(join), 1);
	}
	if (err != 0) {
		snprintf(sc->sc_why, sizeof(sc->sc_why), "the firmware refused the join (%d)", err);
		sc->sc_state = WL_DISCONNECTED;
	}
	UNLOCK();
	return err ? -1 : 0;
}

int
wl_leave(void)
{
	struct bwfm_sdio_softc *sc = &softc;

	if (!wl_running)
		return -1;
	LOCK();
	(void)bwfm_cmd_set_int(sc, BWFM_C_DISASSOC, 0);
	if (sc->sc_state > WL_DISCONNECTED)
		sc->sc_state = WL_DISCONNECTED;
	sc->sc_why[0] = '\0';
	UNLOCK();
	return 0;
}

int
wl_link(uint8_t bssid[6], int *rssi, int *channel)
{
	struct bwfm_sdio_softc *sc = &softc;
	uint32_t v = 0, ch[3] = { 0, 0, 0 };
	int err;

	if (!wl_running || sc->sc_state < WL_HANDSHAKE)
		return -1;
	LOCK();
	err = bwfm_dcmd(sc, BWFM_C_GET_BSSID, bssid, 6, 0);
	if (err == 0 && bwfm_dcmd(sc, BWFM_C_GET_RSSI, &v, sizeof(v), 0) == 0)
		*rssi = (int)(int32_t)le32toh(v);
	else
		*rssi = 0;
	if (err == 0 && bwfm_dcmd(sc, BWFM_C_GET_CHANNEL, ch, sizeof(ch), 0) == 0)
		*channel = (int)le32toh(ch[0]);
	else
		*channel = 0;
	UNLOCK();
	return err ? -1 : 0;
}

/* country: two letters, as "SE"; the regulatory blob knows the channels */
int
wl_country(const char *cc)
{
	struct { char abbrev[4]; int32_t rev; char ccode[4]; } c;
	int err;

	if (!wl_running || strlen(cc) != 2)
		return -1;
	memset(&c, 0, sizeof(c));
	memcpy(c.abbrev, cc, 2);
	memcpy(c.ccode, cc, 2);
	c.rev = (int32_t)htole32(-1);
	LOCK();
	err = bwfm_var_set(&softc, "country", &c, sizeof(c));
	UNLOCK();
	return err ? -1 : 0;
}

int
wl_tx(const void *frame, size_t flen)
{
	struct bwfm_sdio_softc *sc = &softc;
	struct bwfm_sdio_hwhdr *hwhdr = (void *)sc->sc_txbuf;
	struct bwfm_sdio_swhdr *swhdr = (void *)&hwhdr[1];
	struct bwfm_proto_bcdc_hdr *bcdc = (void *)&swhdr[1];
	size_t len = sizeof(*hwhdr) + sizeof(*swhdr) + sizeof(*bcdc) + flen, nlen;
	int err = -1;

	nlen = roundup(len, (len > 512 && (len % 512) != 0) ? 512 : 4);
	if (!wl_running || sc->sc_state < WL_HANDSHAKE || nlen > sizeof(sc->sc_txbuf))
		return -1;
	LOCK();
	/* the firmware says up to which sequence number it has room */
	if ((uint8_t)(sc->sc_tx_max_seq - sc->sc_tx_seq) == 0 || ((uint8_t)(sc->sc_tx_max_seq - sc->sc_tx_seq) & 0x80))
		(void)bwfm_sdio_poll(sc);
	if ((uint8_t)(sc->sc_tx_max_seq - sc->sc_tx_seq) != 0 && !((uint8_t)(sc->sc_tx_max_seq - sc->sc_tx_seq) & 0x80)) {
		memset(sc->sc_txbuf, 0, sizeof(*hwhdr) + sizeof(*swhdr) + sizeof(*bcdc));
		hwhdr->frmlen = htole16(len);
		hwhdr->cksum = htole16(~len);
		swhdr->seqnr = sc->sc_tx_seq;
		swhdr->chanflag = BWFM_SDIO_SWHDR_CHANNEL_DATA;
		swhdr->dataoff = sizeof(*hwhdr) + sizeof(*swhdr);
		bcdc->flags = BWFM_BCDC_FLAG_VER(BWFM_BCDC_FLAG_PROTO_VER);
		memcpy(&bcdc[1], frame, flen);
		memset(sc->sc_txbuf + len, 0, nlen - len);
		if (bwfm_sdio_frame_read_write(sc, (char *)sc->sc_txbuf, nlen, 1) == 0) {
			sc->sc_tx_seq++;
			sc->sc_tx_count++;
			err = 0;
		}
	}
	if (err)
		sc->sc_tx_drops++;
	UNLOCK();
	return err;
}
