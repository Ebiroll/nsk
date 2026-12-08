#!/usr/bin/env python3
"""
mini_dhcp.py — a minimal DHCPv4 server for test/lab use, with an optional
read-only TFTP server for network boot.

Requires: scapy (apt install python3-scapy, or pip install scapy)
Run as root: sudo python3 mini_dhcp.py --iface eth0 --server-ip 192.168.50.1 \
    --pool 192.168.50.100-192.168.50.150 --router 192.168.50.1 --dns 1.1.1.1 \
    --mask 255.255.255.0 --lease 600

TFTP (optional): --tftp-root DIR serves the files under DIR on UDP 69 of
--server-ip (read only; blksize, tsize and timeout options). The DHCP replies
then name this machine as the next server; --bootfile adds a boot file name.

    # NSK on a Pi 5 over a direct cable: addresses and the network boot files
    sudo python3 tools/mini_dhcp.py --iface enx6c6e070c0753 --server-ip 192.168.77.1 \
        --pool 192.168.77.100-110 --router 192.168.77.1 --tftp-root build/rpi5/sdcard --rpi

    # ROCK 5B: its boot.scr uses fixed addresses, so TFTP only
    sudo python3 tools/mini_dhcp.py --iface enx6c6e070c0753 --server-ip 192.168.77.1 \
        --no-dhcp --tftp-root build/rock5b

--rpi adds the vendor option the Raspberry Pi boot loader looks for before it
network boots ("Raspberry Pi Boot", as dnsmasq's pxe-service sends it). The
loader first asks for files under its serial number (e.g. 5a56e559/config.txt);
the TFTP server falls back to the top of --tftp-root when that directory does
not exist.
"""

import argparse
import ipaddress
import os
import socket
import struct
import sys
import threading
import time
from collections import OrderedDict

from scapy.all import (
    BOOTP, DHCP, Ether, IP, UDP, conf, get_if_hwaddr, sendp, sniff
)

def ip_to_int(ip):
    return int(ipaddress.IPv4Address(ip))

def int_to_ip(n):
    return str(ipaddress.IPv4Address(n))

def parse_pool(pool_str):
    # "A.B.C.D-E.F.G.H" or "A.B.C.D-N" (end last octet)
    if "-" not in pool_str:
        raise ValueError("Pool must be START-END (e.g. 192.168.50.100-192.168.50.150)")
    a, b = pool_str.split("-", 1)
    start = ipaddress.IPv4Address(a.strip())
    try:
        end = ipaddress.IPv4Address(b.strip())
    except ipaddress.AddressValueError:
        # Shorthand last octet, like "100-150"
        base = a.strip().rsplit(".", 1)[0]
        end = ipaddress.IPv4Address(f"{base}.{int(b.strip())}")
    if int(end) < int(start):
        raise ValueError("Pool end must be >= start")
    return [int_to_ip(i) for i in range(int(start), int(end) + 1)]


# --- TFTP (RFC 1350, read only; options from RFC 2347/2348/2349) ---

TFTP_RRQ, TFTP_WRQ, TFTP_DATA, TFTP_ACK, TFTP_ERROR, TFTP_OACK = 1, 2, 3, 4, 5, 6
TFTP_ENOTFOUND, TFTP_EACCESS, TFTP_EILLEGAL = 1, 2, 4


class TFTPServer:
    def __init__(self, root, bind_ip, port=69, timeout=1.0, retries=5):
        self.root = os.path.realpath(root)
        self.bind_ip = bind_ip
        self.port = port
        self.timeout = timeout
        self.retries = retries
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind((bind_ip, port))
        print(f"[tftp] serving {self.root} on {bind_ip}:{port} (read only)")

    def start(self):
        threading.Thread(target=self._serve, daemon=True).start()

    def _serve(self):
        while True:
            data, peer = self.sock.recvfrom(1500)
            threading.Thread(target=self._request, args=(data, peer), daemon=True).start()

    def _resolve(self, name):
        """The file for a requested name, inside the root, or None.
        A name with a leading directory that does not exist (the Pi's serial
        number prefix) falls back to the same name without that directory."""
        name = name.replace("\\", "/").lstrip("/")
        candidates = [name]
        if "/" in name:
            candidates.append(name.split("/", 1)[1])
        for c in candidates:
            path = os.path.realpath(os.path.join(self.root, c))
            if path != self.root and not path.startswith(self.root + os.sep):
                continue                        # outside the root: refused
            if os.path.isfile(path):
                return path
        return None

    @staticmethod
    def _error(sock, peer, code, msg):
        sock.sendto(struct.pack("!HH", TFTP_ERROR, code) + msg.encode() + b"\0", peer)

    def _request(self, data, peer):
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        sock.bind((self.bind_ip, 0))            # a transfer gets its own port (TID)
        try:
            self._transfer(sock, data, peer)
        except Exception as e:                  # keep the server up whatever a client sends
            print(f"[tftp] {peer[0]}: {e}")
        finally:
            sock.close()

    def _transfer(self, sock, data, peer):
        if len(data) < 4:
            return
        op = struct.unpack("!H", data[:2])[0]
        if op == TFTP_WRQ:
            self._error(sock, peer, TFTP_EACCESS, "read only server")
            return
        if op != TFTP_RRQ:
            self._error(sock, peer, TFTP_EILLEGAL, "expected a read request")
            return
        fields = data[2:].split(b"\0")
        if len(fields) < 2:
            self._error(sock, peer, TFTP_EILLEGAL, "malformed request")
            return
        name = fields[0].decode(errors="replace")
        mode = fields[1].decode(errors="replace").lower()
        opts = {}
        for i in range(2, len(fields) - 1, 2):
            if fields[i]:
                opts[fields[i].decode(errors="replace").lower()] = fields[i + 1].decode(errors="replace")

        path = self._resolve(name)
        if path is None:
            print(f"[tftp] {peer[0]}: {name} not found")
            self._error(sock, peer, TFTP_ENOTFOUND, "file not found")
            return
        if mode not in ("octet", "netascii"):
            self._error(sock, peer, TFTP_EILLEGAL, f"mode {mode} not supported")
            return

        with open(path, "rb") as f:
            content = f.read()
        blksize, timeout, oack = 512, self.timeout, {}
        if "blksize" in opts:
            try:
                blksize = max(8, min(int(opts["blksize"]), 65464))
                oack["blksize"] = str(blksize)
            except ValueError:
                pass
        if "timeout" in opts:
            try:
                timeout = float(max(1, min(int(opts["timeout"]), 255)))
                oack["timeout"] = str(int(timeout))
            except ValueError:
                pass
        if "tsize" in opts:
            oack["tsize"] = str(len(content))
        if oack:                                # the client must acknowledge the options (block 0)
            pkt = struct.pack("!H", TFTP_OACK) + b"".join(
                k.encode() + b"\0" + v.encode() + b"\0" for k, v in oack.items())
            if not self._send_wait(sock, peer, pkt, 0, timeout):
                if "tsize" in opts and opts["tsize"] == "0" and len(oack) == 1:
                    return                      # a size query only: the client may just stop
                print(f"[tftp] {peer[0]}: {name}: options not acknowledged")
                return

        start = time.time()
        nblocks = len(content) // blksize + 1   # the last block is short, possibly empty
        for n in range(1, nblocks + 1):
            chunk = content[(n - 1) * blksize:n * blksize]
            pkt = struct.pack("!HH", TFTP_DATA, n & 0xffff) + chunk
            if not self._send_wait(sock, peer, pkt, n & 0xffff, timeout):
                print(f"[tftp] {peer[0]}: {name}: gave up at block {n} of {nblocks}")
                return
        secs = time.time() - start
        print(f"[tftp] {peer[0]}: sent {name} ({len(content)} bytes, blksize {blksize}, "
              f"{secs:.2f} s{f', {len(content) / secs / 1e6:.1f} MB/s' if secs > 0 else ''})")

    def _send_wait(self, sock, peer, pkt, block, timeout):
        """Sends pkt until block is acknowledged. False when the client stays silent or fails."""
        for _ in range(self.retries):
            sock.sendto(pkt, peer)
            deadline = time.time() + timeout
            while (left := deadline - time.time()) > 0:
                sock.settimeout(left)
                try:
                    data, addr = sock.recvfrom(1500)
                except socket.timeout:
                    break                       # resend
                if addr != peer:
                    self._error(sock, addr, 5, "unknown transfer ID")
                    continue
                if len(data) >= 4:
                    op, num = struct.unpack("!HH", data[:4])
                    if op == TFTP_ACK and num == block:
                        return True
                    if op == TFTP_ERROR:
                        return False
                # a duplicate ACK of an earlier block: keep waiting without resending
                # (resending on it would double every later block: "sorcerer's apprentice")
        return False


# --- DHCP ---

# Option 43 as dnsmasq sends it for pxe-service=0,"Raspberry Pi Boot": PXE
# discovery control 3, menu prompt "PXE", one menu item "Raspberry Pi Boot".
RPI_VENDOR_OPTS = bytes.fromhex("0601030a04005058450914000011") + b"Raspberry Pi Boot" + b"\xff"


class MiniDHCP:
    def __init__(self, iface, server_ip, pool, mask, router, dns, lease,
                 tftp=False, bootfile=None, rpi=False):
        self.iface = iface
        self.server_ip = server_ip
        self.server_mac = get_if_hwaddr(iface)
        self.pool = pool[:]
        self.mask = mask
        self.router = router
        self.dns = dns
        self.lease = int(lease)
        self.leases = OrderedDict()
        self.tftp = tftp
        self.bootfile = bootfile
        self.rpi = rpi

        conf.iface = iface

        print(f"[mini-dhcp] iface={iface} server_ip={server_ip} mac={self.server_mac}")
        print(f"[mini-dhcp] pool={pool[0]} .. {pool[-1]} mask={mask} router={router} dns={dns} lease={self.lease}s")
        if tftp:
            print(f"[mini-dhcp] next server {server_ip}" + (f", boot file {bootfile}" if bootfile else "")
                  + (", Raspberry Pi boot option" if rpi else ""))

    def _cleanup_expired(self):
        now = time.time()
        expired = [mac for mac, d in self.leases.items() if d["exp"] <= now]
        for mac in expired:
            ip = self.leases[mac]["ip"]
            print(f"[lease] expired {mac} -> {ip}")
            del self.leases[mac]

    def _is_in_pool(self, ip):
        return ip in self.pool

    def _alloc_ip(self, mac, requested=None):
        self._cleanup_expired()

        if mac in self.leases:
            ip = self.leases[mac]["ip"]
            self.leases[mac]["exp"] = time.time() + self.lease
            return ip

        if requested:
            if self._is_in_pool(requested):
                in_use = {d["ip"] for m, d in self.leases.items() if m != mac}
                if requested not in in_use:
                    ip = requested
                    self.leases[mac] = {"ip": ip, "exp": time.time() + self.lease}
                    print(f"[lease] new {mac} -> {ip} (requested)")
                    return ip
                else:
                    print(f"[WARN] Requested IP {requested} already in use")
            else:
                print(f"[WARN] Requested IP {requested} not in pool")

        in_use = {d["ip"] for d in self.leases.values()}
        free = [ip for ip in self.pool if ip not in in_use]
        if not free:
            return None
        ip = free[0]

        self.leases[mac] = {"ip": ip, "exp": time.time() + self.lease}
        print(f"[lease] new {mac} -> {ip}")
        return ip

    def _confirm_ip(self, mac, ip):
        """Binds exactly this address to the client. False if it cannot have it."""
        self._cleanup_expired()

        if not self._is_in_pool(ip):
            print(f"[WARN] {mac} asked for {ip}, which is not in the pool")
            return False
        lease = self.leases.get(mac)
        if lease and lease["ip"] != ip:
            print(f"[WARN] {mac} asked for {ip} but holds {lease['ip']}")
            return False
        if any(d["ip"] == ip for m, d in self.leases.items() if m != mac):
            print(f"[WARN] {mac} asked for {ip}, which is in use")
            return False

        if not lease:
            # No record of it, e.g. a renewal after this server restarted.
            print(f"[lease] new {mac} -> {ip} (confirmed)")
        self.leases[mac] = {"ip": ip, "exp": time.time() + self.lease}
        return True

    def _dhcp_options_common(self):
        opts = [
            ("server_id", self.server_ip),
            ("lease_time", self.lease),
            ("subnet_mask", self.mask),
            ("router", self.router),
            ("name_server", self.dns),
        ]
        if self.tftp:
            opts.append(("tftp_server_name", self.server_ip))
            if self.bootfile:
                opts.append(("boot-file-name", self.bootfile))
            if self.rpi:
                opts.append(("vendor_class_id", "PXEClient"))
                opts.append(("vendor_specific", RPI_VENDOR_OPTS))
        return opts + ["end"]

    def _bootp(self, req, yiaddr):
        """The BOOTP part of a reply: siaddr is this server; file only with TFTP and --bootfile."""
        extra = {"siaddr": self.server_ip}
        if self.tftp and self.bootfile:
            extra["file"] = self.bootfile.encode()
        return BOOTP(op=2, yiaddr=yiaddr, chaddr=req[BOOTP].chaddr, xid=req[BOOTP].xid,
                     flags=req[BOOTP].flags, **extra)

    def _send_offer(self, req, yiaddr):
        client_mac = self._mac_of(req)
        # Check broadcast flag (bit 15 of flags field)
        broadcast = (req[BOOTP].flags & 0x8000) != 0

        if broadcast:
            eth_dst = "ff:ff:ff:ff:ff:ff"
            ip_dst = "255.255.255.255"
        else:
            # Layer 2 unicast to client MAC, but Layer 3 broadcast
            # This is the most compatible approach for OFFER when client has no IP yet
            eth_dst = client_mac
            ip_dst = "255.255.255.255"

        pkt = (
            Ether(src=self.server_mac, dst=eth_dst)
            / IP(src=self.server_ip, dst=ip_dst)
            / UDP(sport=67, dport=68)
            / self._bootp(req, yiaddr)
            / DHCP(options=[("message-type", "offer")] + self._dhcp_options_common())
        )
        sendp(pkt, verbose=0, iface=self.iface)
        mode = "broadcast" if broadcast else "unicast-L2"
        print(f"[OFFER] {yiaddr} -> {client_mac} ({mode}) xid=0x{req[BOOTP].xid:08x}")

    def _send_ack(self, req, yiaddr):
        client_mac = self._mac_of(req)
        # Check broadcast flag (bit 15 of flags field)
        broadcast = (req[BOOTP].flags & 0x8000) != 0

        if broadcast:
            eth_dst = "ff:ff:ff:ff:ff:ff"
            ip_dst = "255.255.255.255"
        else:
            # For ACK, client may have configured the IP, so we can try unicast at L3 too
            eth_dst = client_mac
            ip_dst = yiaddr

        pkt = (
            Ether(src=self.server_mac, dst=eth_dst)
            / IP(src=self.server_ip, dst=ip_dst)
            / UDP(sport=67, dport=68)
            / self._bootp(req, yiaddr)
            / DHCP(options=[("message-type", "ack")] + self._dhcp_options_common())
        )
        sendp(pkt, verbose=0, iface=self.iface)
        mode = "broadcast" if broadcast else "unicast"
        print(f"[ACK]   {yiaddr} -> {client_mac} ({mode}) xid=0x{req[BOOTP].xid:08x}")

    def _send_nak(self, req):
        client_mac = self._mac_of(req)
        # The client must not use the address it asked for, so a NAK is always broadcast.
        pkt = (
            Ether(src=self.server_mac, dst="ff:ff:ff:ff:ff:ff")
            / IP(src=self.server_ip, dst="255.255.255.255")
            / UDP(sport=67, dport=68)
            / BOOTP(op=2, chaddr=req[BOOTP].chaddr, xid=req[BOOTP].xid, flags=req[BOOTP].flags)
            / DHCP(options=[("message-type", "nak"), ("server_id", self.server_ip), "end"])
        )
        sendp(pkt, verbose=0, iface=self.iface)
        print(f"[NAK]   -> {client_mac} xid=0x{req[BOOTP].xid:08x}")

    def _mac_of(self, req):
        # chaddr is 16 bytes; first six are MAC
        mac_bytes = req[BOOTP].chaddr[:6]
        return ":".join(f"{b:02x}" for b in mac_bytes)

    def _get_dhcp_opt(self, req, name):
        for opt in req[DHCP].options:
            if isinstance(opt, tuple) and opt[0] == name:
                return opt[1]
        return None

    def handle(self, pkt):
        if not (pkt.haslayer(BOOTP) and pkt.haslayer(DHCP)):
            return

        dhcp_type = self._get_dhcp_opt(pkt, "message-type")
        if dhcp_type is None:
            return

        mac = self._mac_of(pkt)

        if mac.lower() == self.server_mac.lower():
            return

        requested_ip = self._get_dhcp_opt(pkt, "requested_addr")
        if isinstance(requested_ip, bytes):
            requested_ip = ".".join(str(b) for b in requested_ip)

        if dhcp_type == 1:  # DHCPDISCOVER
            ip = self._alloc_ip(mac, requested=requested_ip)
            if ip:
                self._send_offer(pkt, ip)
            else:
                print("[WARN] No free IPs to offer")

        elif dhcp_type == 3:  # DHCPREQUEST
            server_id = self._get_dhcp_opt(pkt, "server_id")
            if server_id is not None and server_id != self.server_ip:
                # The client chose another server: stay silent and free what we offered.
                if mac in self.leases:
                    ip = self.leases.pop(mac)["ip"]
                    print(f"[lease] {mac} chose server {server_id}, freed {ip}")
                return

            # Selecting and init-reboot name the address in the option, a renewal in ciaddr.
            ip = requested_ip
            if not ip and pkt[BOOTP].ciaddr != "0.0.0.0":
                ip = pkt[BOOTP].ciaddr
            if not ip:
                print(f"[WARN] DHCPREQUEST from {mac} names no address")
                return

            if self._confirm_ip(mac, ip):
                self._send_ack(pkt, ip)
            else:
                self._send_nak(pkt)

        elif dhcp_type == 7:  # DHCPRELEASE
            if mac in self.leases:
                ip = self.leases[mac]["ip"]
                del self.leases[mac]
                print(f"[lease] released {mac} -> {ip}")

    def send_initial_offer(self, target_mac, target_ip):
        """
        Send an unsolicited OFFER to a known MAC/IP.
        Useful for point-to-point links where client skips DISCOVER.
        """
        xid = int(time.time()) & 0xFFFFFFFF
        fake_req = BOOTP(chaddr=bytes.fromhex(target_mac.replace(':','')) + b'\x00'*10, xid=xid, flags=0)
        pkt = (
            Ether(src=self.server_mac, dst="ff:ff:ff:ff:ff:ff")
            / IP(src=self.server_ip, dst="255.255.255.255")
            / UDP(sport=67, dport=68)
            / BOOTP(op=2, yiaddr=target_ip, siaddr=self.server_ip,
                    chaddr=fake_req.chaddr, xid=fake_req.xid, flags=0)
            / DHCP(options=[("message-type", "offer")] + self._dhcp_options_common())
        )
        sendp(pkt, verbose=0, iface=self.iface)
        print(f"[IMMEDIATE OFFER] {target_ip} -> {target_mac} xid=0x{xid:08x}")



def main():
    ap = argparse.ArgumentParser(description="Minimal DHCPv4 server (lab only)")
    ap.add_argument("--iface", default="eth0", help="Network interface to listen on")
    ap.add_argument("--server-ip", required=True, help="Server IP (typically the gateway IP)")
    ap.add_argument("--pool", help="Pool range START-END (e.g. 192.168.50.100-192.168.50.150); required unless --no-dhcp")
    ap.add_argument("--mask", default="255.255.255.0", help="Subnet mask")
    ap.add_argument("--router", help="Default gateway (router) to advertise; default --server-ip")
    ap.add_argument("--dns", default="1.1.1.1", help="DNS server to advertise")
    ap.add_argument("--lease", type=int, default=600, help="Lease time seconds")
    ap.add_argument("--immediate-offer", nargs=2, metavar=("MAC", "IP"),
                    help="Send immediate OFFER to MAC IP (e.g. aa:bb:cc:dd:ee:ff 10.42.0.1)")
    ap.add_argument("--tftp-root", metavar="DIR", help="Also serve DIR over TFTP (read only) on --server-ip")
    ap.add_argument("--tftp-port", type=int, default=69, help="TFTP port (default 69)")
    ap.add_argument("--bootfile", help="Boot file name to put in the DHCP replies (with --tftp-root)")
    ap.add_argument("--rpi", action="store_true",
                    help="Add the vendor option the Raspberry Pi boot loader needs to network boot")
    ap.add_argument("--no-dhcp", action="store_true", help="TFTP only: do not answer DHCP")

    args = ap.parse_args()
    sys.stdout.reconfigure(line_buffering=True)     # log lines appear at once, also through tee
    if args.no_dhcp and not args.tftp_root:
        ap.error("--no-dhcp needs --tftp-root: there would be nothing to do")
    if not args.no_dhcp and not args.pool:
        ap.error("--pool is required (or --no-dhcp)")
    if (args.bootfile or args.rpi) and not args.tftp_root:
        ap.error("--bootfile and --rpi need --tftp-root")
    if args.tftp_root and not os.path.isdir(args.tftp_root):
        ap.error(f"--tftp-root {args.tftp_root}: not a directory")

    if args.tftp_root:
        TFTPServer(args.tftp_root, args.server_ip, args.tftp_port).start()

    if args.no_dhcp:
        print("[mini-dhcp] DHCP off; TFTP only. Ctrl+C to stop.")
        try:
            while True:
                time.sleep(3600)
        except KeyboardInterrupt:
            return

    pool = parse_pool(args.pool)

    server = MiniDHCP(
        iface=args.iface,
        server_ip=args.server_ip,
        pool=pool,
        mask=args.mask,
        router=args.router or args.server_ip,
        dns=args.dns,
        lease=args.lease,
        tftp=bool(args.tftp_root),
        bootfile=args.bootfile,
        rpi=args.rpi,
    )

    if args.immediate_offer:
        mac, ip = args.immediate_offer
        server.send_initial_offer(mac, ip)


    print("[mini-dhcp] Listening for DHCP on UDP 67/68 … Ctrl+C to stop.")
    sniff(
        iface=args.iface,
        store=False,
        prn=server.handle,
        filter="udp and (port 67 or port 68)",
    )

if __name__ == "__main__":
    main()
