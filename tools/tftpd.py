#!/usr/bin/env python3
"""
tftpd.py: a small read-only TFTP server, for loading nsk.bin from U-Boot.

Needs only Python 3 (no scapy, no root on Windows; on Linux port 69 needs
root or --port above 1023). The same server is part of mini_dhcp.py, which
also hands out addresses; this one is for a network that already has DHCP.

    python3 tools/tftpd.py build/rock5b 192.168.1.242

serves the files in build/rock5b on that address of this PC. On the board:

    => setenv autoload no; dhcp; setenv serverip 192.168.1.242
    => tftpboot 0x400000 nsk.bin

The PC's firewall must let UDP port 69 in (see docs/UBOOT-ROCK5B.md).
"""
import argparse, os, socket, struct, sys, threading, time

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


def main():
    ap = argparse.ArgumentParser(description="Read-only TFTP server")
    ap.add_argument("root", help="directory to serve, e.g. build/rock5b")
    ap.add_argument("ip", help="this PC's address on the board's network")
    ap.add_argument("--port", type=int, default=69)
    a = ap.parse_args()
    TFTPServer(a.root, a.ip, a.port).start()
    try:
        while True:
            time.sleep(3600)
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
