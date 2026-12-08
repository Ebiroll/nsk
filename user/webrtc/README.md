# webrtc: video and a shell in a browser

A WebRTC peer for NSK, built on [libpeer](https://github.com/sepfy/libpeer).
It sends a test pattern as H.264 video. Its data channel gives the browser a
shell on the board, and answers `ping` with `pong`. Signaling goes through a
public MQTT broker, so a browser anywhere can reach the board without a
server of our own. Viewers prove who they are with ed25519 keys, as for
`sshd`.

## Build

    make BOARD=rpi5 WEBRTC=1

`WEBRTC=1` runs `tools/fetch-webrtc.sh` once. It fetches each source at a fixed
version into `build/webrtc`, and checks the tarballs against their SHA-256:

| What | Licence | Used for |
|---|---|---|
| libpeer | MIT | ICE, DTLS-SRTP, SCTP, RTP |
| mbedTLS 3.6 LTS | Apache-2.0 | DTLS and TLS |
| libsrtp 2.4 | BSD-3-Clause | SRTP |
| cJSON | MIT | the signaling messages |
| coreMQTT | MIT | MQTT |
| minih264 | CC0 | the H.264 encoder (NEON on arm64) |
| TweetNaCl (`third_party/tweetnacl`, as sshd) | public domain | ed25519 |
| termlib.js 1.66 | free, see below | the page's terminal (not in the program) |

Our changes to these sources are patches in `patches/`, applied by the fetch
script. The rest of the port is in this directory:

- `port.c`: entropy from `/dev/random`, and mbedTLS timers from `ClockTime()`.
- `include/nsk_mbedtls_config.h`: the mbedTLS options.
- `srtp/config.h`: the libsrtp configuration.
- `fp.c`: `strtod` and the `%g` conversion for cJSON.
- `video.c`: the test pattern and encoder.
- `signaling.c`: MQTT signaling with signed messages (replaces libpeer's own).
- `term.c`: the shell's terminal, `/dev/ttyw0`, over the data channel.
- `main.c`: the program itself.
- `viewer.html`: the page.

The program is built with floating point and SIMD registers (cJSON keeps
numbers as doubles; the encoder uses NEON). The C library is still built
without them.

## Use

On the board:

    run /proc/boot/webrtc          640x480 at 15 frames/s
    run /proc/boot/webrtc 0 1      320x240        (0 2: 1280x720 at 10, 0 3: no video)
    run /proc/boot/webrtc 2        pairing: as 0, and prints a 6-digit code
    runio /proc/boot/webrtc        as run, and the page's shell gets I/O privilege
    run /proc/boot/webrtc 1        self test, two peers on this board, no Internet needed

The program prints the board's name (made on the first run and kept in
`/sd/webrtc_id`) and the fingerprint of its key:

    webrtc: host key SHA256:2B+pH7IO3ZYCOSSqHx8uKxZJ3kSNiDG7FrgJ2QBhE5s
    webrtc: this board is "nsk-aad7fdb61d25": open viewer.html and give it that name

On the PC, open `build/webrtc/viewer/index.html`, either from disk or from
any web server. termlib must be beside it, and the build puts it there.
Enter the board's name and press Connect. The page needs Ed25519 in WebCrypto:
Chrome 137, Firefox 129 or Safari 17, or later. You get the video (where the
browser has H.264) and a terminal: click it and type. `exit` ends the shell;
a key then starts a new one.

### Keys

- **The board** uses sshd's host key, `/sd/ssh/host_key`, so the page shows
  the same fingerprint `ssh` does. The page remembers it on the first
  connection, as ssh does. If it ever changes, the page refuses to connect
  until you press Forget.
- **The browser** makes its own key on the first visit and keeps it in
  IndexedDB. The private half cannot be read out. The page shows the public
  half as an `authorized_keys` line.
- **Who may connect:** the keys in `/sd/authorized_keys` (also
  `/sd/authorized_keys.txt` and `/sd/ssh/authorized_keys`), the same files
  sshd reads. To add a browser, either:
  - pair it: run `run /proc/boot/webrtc 2` and type the printed code into the
    page's Pairing code field before Connect. That browser's key is appended
    to `/sd/authorized_keys`, and the board prints a new code for the next
    browser. Each code works once: anyone watching the broker could work a
    code out from the signed hello that used it. Pairing ends after 10
    minutes, or after 10 wrong tries.
  - or copy the page's line into `/sd/authorized_keys` yourself.

The file holds any number of keys, one per line, for sshd and webrtc
alike. Without it and without pairing, nobody can connect.

**Careful with the first pairing:** while there is no `authorized_keys`
file, sshd lets anyone in. Pairing creates the file, and from then on sshd
takes only the keys in it and telnet is closed to other machines. So add
your PC's ssh key (`~/.ssh/id_ed25519.pub`) to the file as well. One way is
`recv 9000 /sd/authorized_keys` on the board and
`nc -N <board> 9000 < keys` on the PC, with all the keys in `keys`. The
program warns about this when it starts and when it creates the file.

### Network

The board needs the Internet: it uses `broker.emqx.io:8883` (MQTT over TLS) for
signaling and `stun.l.google.com` to learn its public address. On the direct
cable from a PC with `tools/mini_dhcp.py`, the PC is the board's router. Let it
forward the board's traffic:

    sudo sysctl -w net.ipv4.ip_forward=1
    sudo iptables -t nat -A POSTROUTING -o <the PC's Internet interface> -j MASQUERADE

Browsers hide their own local address behind an mDNS name
(`xxxx.local`). The board cannot resolve that name; it has no multicast. On
the same network it still works: the browser checks the board's local
address, and the board answers the address the check came from (a
"peer-reflexive" candidate, patch `libpeer-ice-peer-reflexive`). What does
not work is two NATs with no direct path. There is no TURN relay yet.

/dev/random must exist; without it, TLS will not start. The Pi 4 and Pi 5 have
it. The ROCK 5B does not have it yet (its hardware generator needs a driver).

## Signaling

Topics `nsk/<name>/in` (viewer to board) and `nsk/<name>/out` (board to
viewer), JSON messages, base64 keys and signatures:

1. viewer: `hello` with its key, a fresh nonce Nv, and a signature of
   `nsk-webrtc hello\n<name>\n<Nv>\n<code or nothing>`.
2. board: if the key is authorized (or the code is right), `offer` with its
   SDP, a nonce Nd, its host key, and a signature of
   `nsk-webrtc offer\n<name>\n<Nv>\n<Nd>\n<sdp>`. Otherwise `denied`.
3. viewer: `answer` with its SDP and a signature of
   `nsk-webrtc answer\n<name>\n<Nd>\n<sdp>`. The board accepts it only with
   the key of step 1, and only once.

Each SDP carries its side's DTLS certificate fingerprint, and both libpeer
and the browser check it in the handshake. So the media and the data
channel reach only the holder of the key that signed the answer, and the
page talks only to the board whose key signed the offer. The nonces stop
replays. A new viewer that gets in ends the session of the one connected.

The data channel, as text: the page sends `o` (open a shell) and `t<keys>`.
The board sends `t<output>`, and `x` when the shell has ended. `ping` gets
`pong`.

## Security, as it stands

- The broker is public. It sees who talks to which board name, and the
  offers and answers: addresses and fingerprints, but no secrets. The video
  and data are encrypted end to end (DTLS-SRTP).
- Without the right key, nobody can connect, take over the session, or stand
  in the middle.
- The broker's TLS certificate is not checked: there is no clock of the date,
  and no CA list yet. That only matters for the points in the first item.
- The page's shell runs with the rights of the webrtc program. With `runio`
  it has I/O privilege, as telnet and ssh shells do.
- libpeer parsed SDP and STUN with no bounds. A crafted packet or answer
  could overwrite the stack (the self test sends some). Patches
  `libpeer-stun-bounds` and `libpeer-sdp-bounds` fix that.

## termlib.js

The page's terminal is [termlib.js](https://www.masswerk.at/termlib/) by
Norbert Landsteiner (mass:werk). Its licence: free, with a visible link to
masswerk.at/termlib in the page (the page has one). It must be passed on
together with its readme.txt and sample pages, and any changes must be
documented. So it is not in this repository: the fetch script downloads the
zip (checked against its SHA-256), and the build copies it whole to
`build/webrtc/viewer/termlib`. It is used unchanged.

## Tested

In QEMU (`raspi5b`), through the public broker:

- With aiortc 1.17 standing in for the page (the same signed protocol):
  - a key not in `authorized_keys` is refused, and so is a wrong pairing code;
  - the right code pairs, and the key then gets in without one;
  - an answer whose signature does not match is ignored;
  - a second viewer takes over from a connected one;
  - `exit` ends the shell and the page is told;
  - the data channel opens 0.5–1 s after the hello, and ping takes 5–6 ms;
  - video arrives at 15 frames/s.
- `viewer.html` in headless Firefox 147:
  - pairing, the remembered board key, and `ls /sd` and `uptime` in the
    terminal, with a round trip of 6 ms;
  - Firefox has no H.264 there, so no picture;
  - that test turned off Firefox's mDNS hiding of host addresses, because
    QEMU's user network puts the board behind a NAT the PC cannot reach
    directly.

The self test passes 12 checks.
