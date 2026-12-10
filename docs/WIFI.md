# Wi-Fi on the Raspberry Pi 5

The Pi 5's Wi-Fi chip is a CYW43455 (Broadcom/Infineon) on an SDIO
controller of the SoC itself (not of RP1). It is a "FullMAC" chip: its
firmware scans, associates and does the WPA2 handshake; the host loads the
firmware, tells it what to do and exchanges Ethernet frames with it.

| Part | Where | What it does |
|---|---|---|
| Driver | `user/wifi/` (`wl_sdio.c`, `sdhc.c`, `bwfm_chip.c`), API in `wl.h` | Pins and power, firmware load, commands, scan, join, frames |
| Interface and supplicant | `user/net/wifi.c`, part of `io-net` | lwIP interface `wl`, DHCP, known networks, the control interface |
| Control interface | `<wpa_ctrl.h>`, `user/lib/wpa_ctrl.c` | `wpa_ctrl_open()`, `wpa_ctrl_request()`, ... as in QNX SDP 8.0 |
| Shell | `wifi` in `user/sh.c` | Scan, join, status, or any control command |
| Test | `user/wifi/wifi-test.c` | The driver without io-net: firmware load and one scan |

The driver comes from the `wifi-fwload` tool and `devnp-bwfm` of the QNX BSP
for the Pi 5, which follow NetBSD's `bwfm` (ISC licence).

## Firmware

The chip needs three files, which are not part of this repository. They are
in Raspberry Pi OS under `/lib/firmware/brcm/` (for the Pi 5:
`brcmfmac43455-sdio.raspberrypi,5-model-b.*`), and in the QNX BSP's `images/`.
On the SD card they are:

    /sd/firmware/brcmfmac43455-sdio.bin        the firmware
    /sd/firmware/brcmfmac43455-sdio.txt        board data ("nvram")
    /sd/firmware/brcmfmac43455-sdio.clm_blob   regulatory data (optional)

Copy them over the network with

    tools/netupdate.py <board> brcmfmac43455-sdio.bin --name firmware/brcmfmac43455-sdio.bin --no-reboot

(after `mkdir /sd/firmware` on the board), then `wifi on` or a restart.
Without the files `wifi status` says `reason=no firmware in /sd/firmware`.

## Using it

    nsk# wifi scan
    bssid              freq  signal  flags                          ssid
    02:00:00:..:..:..  5240     -46  [WPA2-PSK-CCMP][ESS]           Example
    nsk# wifi join Example "the passphrase"
    wifi: joining Example ...
    bssid=02:00:00:..:..:..
    freq=5240
    ssid=Example
    id=0
    mode=station
    pairwise_cipher=CCMP
    group_cipher=CCMP
    key_mgmt=WPA2-PSK
    wpa_state=COMPLETED
    ip_address=192.168.1.57
    address=b8:27:eb:..:..:..
    nsk# wifi save

| Command | |
|---|---|
| `wifi` or `wifi status` | State, network, address |
| `wifi scan` | Networks in range |
| `wifi join <ssid> [passphrase]` | Join: WPA2 (or WPA) with a passphrase, or an open network. Quotes around a name or passphrase with spaces |
| `wifi leave` | Disconnect and stay so |
| `wifi list`, `wifi forget <id>\|all` | The known networks |
| `wifi save` | Write the known networks to `/sd/wpa_supplicant.conf` |
| `wifi off`, `wifi on` | Radio off; on again |
| `wifi watch [seconds]` | Print the supplicant's unsolicited messages |
| `wifi <COMMAND> ...` | A control-interface command as it is, like `wpa_cli` |

The address comes from DHCP. With Ethernet and Wi-Fi both up, packets for
other networks leave through Ethernet if DHCP gave it a router, else through
Wi-Fi. Once joined, the board's telnet and SSH servers answer on the Wi-Fi
network too: give the board SSH keys (which turns telnet off) before
joining a network that is not yours alone.

## Known networks: /sd/wpa_supplicant.conf

Read when Wi-Fi starts; `SAVE_CONFIG` (`wifi save`) writes it. The form is
wpa_supplicant's:

    country=SE
    network={
        ssid="Example"
        psk="the passphrase"
        priority=1
    }
    network={
        ssid="Open one"
        key_mgmt=NONE
    }

`psk` is a passphrase in quotes or 64 hex digits. If the file does not
exist, `/sd/wifi.conf` with one `ssid=` and one `psk=` line (the QNX BSP's
form) is read as one network. With known networks the board scans and joins
the one in range with the highest priority, then the strongest signal; after
a failure a network rests for 10 s, then 20, 40, 80 and 120 s.

The passphrase is stored in the clear, as wpa_supplicant does it, and
`wifi join` shows it on the console as it is typed.

## The WPA control interface

The interface is that of QNX SDP 8.0 (wpa_supplicant's `wpa_ctrl.h`):

    #include <wpa_ctrl.h>

    struct wpa_ctrl *c = wpa_ctrl_open("/var/run/wpa_supplicant/wlan0");
    char reply[4096];
    size_t len = sizeof(reply) - 1;
    if (c && !wpa_ctrl_request(c, "STATUS", 6, reply, &len, 0)) {
        reply[len] = 0;
        printf("%s", reply);
    }
    wpa_ctrl_close(c);

Unsolicited messages (`<3>CTRL-EVENT-SCAN-RESULTS `, `<3>CTRL-EVENT-CONNECTED
- Connection to ... completed [id=0 id_str=]`, `<3>CTRL-EVENT-DISCONNECTED
bssid=... reason=...`, `<3>CTRL-EVENT-SSID-TEMP-DISABLED id=0 ... reason=WRONG_KEY`)
reach a connection after `wpa_ctrl_attach()`, through `wpa_ctrl_pending()`
and `wpa_ctrl_recv()`.

| Commands | |
|---|---|
| `PING`, `STATUS`, `STATUS-VERBOSE`, `INTERFACES`, `IFNAME`, `LEVEL` | General. `STATUS-VERBOSE` adds the firmware version and frame counters |
| `SCAN`, `SCAN_RESULTS`, `BSS <index\|bssid>`, `SIGNAL_POLL` | Scanning and signal |
| `ADD_NETWORK`, `SET_NETWORK <id> <variable> <value>`, `GET_NETWORK`, `LIST_NETWORKS`, `REMOVE_NETWORK <id\|all>` | The known networks. Variables: `ssid` (quoted), `psk` (quoted passphrase or 64 hex digits), `key_mgmt` (`WPA-PSK` or `NONE`), `priority`, `disabled`. `GET_NETWORK <id> psk` answers `*` |
| `ENABLE_NETWORK`, `DISABLE_NETWORK`, `SELECT_NETWORK <id\|any>` | A new network is disabled until one of these |
| `DISCONNECT`, `RECONNECT`, `REASSOCIATE`, `REATTACH` | Connection |
| `SAVE_CONFIG`, `RECONFIGURE`, `SET country <cc>`, `GET country` | Configuration |
| `ATTACH`, `DETACH` | Unsolicited messages (handled in the library) |
| `TERMINATE` | Radio off. `START` (not in the original) turns it on again |

What differs from QNX:

- There is no separate `wpa_supplicant` process and no EAPOL code on the
  host: the firmware's own supplicant does the 4-way handshake. Hence
  WPA2-PSK, WPA-PSK and open networks only: no WPA3 (SAE), no EAP
  (enterprise) networks, no WPS, no P2P. Those commands answer `FAIL`.
- Commands travel as NSK messages, not over a UNIX socket, so
  `wpa_ctrl_get_fd()` gives a connection that `select()` cannot wait on, and
  `wpa_ctrl_recv()` polls.
- One interface, `wlan0`.

## How the driver works

- **Pins and power** (`wl_pins()`): GPIO 30 to 35 of the BCM2712 to their SD2
  function, pull-ups on all but the clock, then WL_ON (GPIO 28) low and high.
  Where a pin's function is selected differs between the SoC's steppings C1
  (Pi 5 revision 1.0) and D0; the board revision from `/dev/board` tells
  which.
- **SDIO host** (`sdhc.c`): the SDHCI controller at 0x1001100000, at 25 MHz,
  polled, with one DMA buffer.
- **Firmware load** (`wl_start()`): the chip's cores are found through its
  EROM (`bwfm_chip.c`), the firmware and board data are written to its RAM,
  and its processor is started. Then the regulatory blob is sent, events
  chosen, the radio brought up.
- **Polling**: the chip's interrupt is not used. A thread of io-net asks the
  chip every millisecond while connected, every 5 ms otherwise. That costs
  no measurable processor time when idle, and bounds the latency.
- **Frames**: SDPCM header, BCDC header, Ethernet frame. Received frames go
  through a queue to io-net's own thread, the only one that calls lwIP.

`runio wifi-test 1` tries the driver alone and prints a scan; do `wifi off`
first so that io-net lets go of the chip.

## Tested

On a Pi 5 revision 1.1 (D0): firmware load, scans, the control commands,
joining a WPA2 network by command and by itself at boot, DHCP, SSH over
Wi-Fi, 4 MB transfers in both directions (no bus errors, no dropped frames;
the speed was the SD card's, about 400 kB/s in and 800 kB/s out, as over
Ethernet), leave and reconnect, off and on. Not tested: open networks,
WPA 1, a wrong passphrase, a revision 1.0 (C1) board.

## Not there

Bluetooth, access-point mode, WPA3, enterprise networks, power saving, the
SDIO interrupt, IPv6 (io-net has none). The Pi 4's chip is the same family
on a different SDIO controller; it is not wired up here.
