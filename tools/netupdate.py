#!/usr/bin/env python3
"""Put a new NSK image on a running board's SD card over the network.

    tools/netupdate.py 192.168.1.135                    # the board's image, then reboot
    tools/netupdate.py 192.168.77.100 --board rpi5      # say which board instead of asking it
    tools/netupdate.py 192.168.1.135 --no-reboot
    tools/netupdate.py 192.168.1.135 some.file --name some.fil --no-reboot
    tools/netupdate.py 192.168.1.135 --tryboot          # a trial boot: see below

Which board it is (Pi 4 or Pi 5) comes from the board itself (cat /dev/board),
or from --board. That picks the image, build/rpi4/kernel8.img or
build/rpi5/kernel_2712.img, and its name on the card, nsk-rpi4.img or
nsk-rpi5.img (the names in sdcard/*/config.txt).

It talks to the board's remote shell and uses its recv, sum, mv and reboot
commands: over telnet (port 23), or through your ssh client when the board
has SSH keys and telnet is therefore off (your key must be one of them). The file is stored under a temporary name,
read back from the card and compared (size and CRC-32) before it replaces
the old one, which is kept as <name>.old.

--tryboot is the fail-safe way: the image goes to /sd/nsk-try.img (not the file
config.txt names), /sd/tryboot.txt is made from config.txt with its kernel= line
pointing there (if there is none yet), and the board restarts with "reboot
tryboot". The firmware then uses tryboot.txt for that one start only; if the new
kernel hangs or crashes, power-cycle and the old config.txt and kernel are back.
To keep a good new kernel, run netupdate again without --tryboot.
(Checked on a Pi 4; the Pi 5's firmware takes the same flag, untried there.)
"""
import argparse, os, re, select, socket, subprocess, sys, time, zlib


class Shell:
    """The board's shell: over telnet, or through the ssh client if telnet is refused."""

    def __init__(self, host, port, ssh_port, force_ssh=False, ssh_options=()):
        self.buf = b""
        self.proc = self.s = None
        if not force_ssh:
            try:
                self.s = socket.create_connection((host, port), timeout=10)
                first = self.s.recv(4096)
                if b"telnet is off" in first:
                    self.s.close()
                    self.s = None
                else:
                    self.buf = first
            except OSError:
                self.s = None
        if self.s is None:                          # a board with SSH keys: your key must be one of them
            print("netupdate: using ssh")
            self.proc = subprocess.Popen(
                ["ssh", "-T", "-o", "BatchMode=yes", "-p", str(ssh_port)] +
                [x for o in ssh_options for x in ("-o", o)] + ["nsk@" + host],
                stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        self.until(b"nsk# ")

    def _read(self, timeout):
        if self.s is not None:
            self.s.settimeout(timeout)
            try:
                return self.s.recv(4096)
            except socket.timeout:
                return b""
        ready, _, _ = select.select([self.proc.stdout], [], [], timeout)
        return os.read(self.proc.stdout.fileno(), 4096) if ready else b""

    def until(self, what, timeout=30):
        """Read up to and including `what`; return the text before it."""
        end = time.time() + timeout
        while what not in self.buf:
            data = self._read(max(0.1, end - time.time())) if time.time() < end else b""
            if not data:
                raise SystemExit("netupdate: no answer from the board's shell; got: %r" % self.buf[-200:])
            self.buf += data
        text, self.buf = self.buf.split(what, 1)
        return text.decode("latin-1")

    def send(self, line):
        if self.s is not None:
            self.s.sendall(line.encode() + b"\n")
        else:
            self.proc.stdin.write(line.encode() + b"\n")
            self.proc.stdin.flush()

    def run(self, line, timeout=30):
        self.send(line)
        return self.until(b"nsk# ", timeout)


def make_tryboot_txt(sh, a):
    """Make /sd/tryboot.txt from config.txt, naming the new image, unless there is one."""
    if re.search(r"\btryboot\.txt\b", sh.run("ls /sd")):
        print("netupdate: /sd/tryboot.txt is there already, left as it is (check its kernel= line)")
        return
    cfg = sh.run("cat /sd/config.txt").replace("\r", "")
    lines = [l for l in cfg.split("\n")[1:] if not l.startswith("cat ")]   # the echoed command
    if not any(l.startswith("kernel=") for l in lines):
        raise SystemExit("netupdate: cannot read kernel= from /sd/config.txt:%s" % cfg)
    text = "\n".join("kernel=" + a.name if l.startswith("kernel=") else l for l in lines).strip() + "\n"
    sh.send("recv %d /sd/tryboot.txt" % a.data_port)
    sh.until(b"listening")
    with socket.create_connection((a.host, a.connect_port or a.data_port), timeout=10) as d:
        d.sendall(text.encode())
    sh.until(b"nsk# ", 30)
    print("netupdate: /sd/tryboot.txt made from config.txt, kernel=%s" % a.name)


BOARDS = {"rpi4": "build/rpi4/kernel8.img", "rpi5": "build/rpi5/kernel_2712.img",
          "rock5b": "build/rock5b/nsk.bin"}
NAMES = {"rock5b": "nsk.bin"}                       # what U-Boot loads; the Pis: nsk-<board>.img


def which_board(sh):
    """rpi4 or rpi5, from what /dev/board says, or rock5b from the kernel's
    first lines in the log; None if it cannot tell."""
    out = sh.run("cat /dev/board", 30)
    if "raspberrypi5" in out:
        return "rpi5"
    if "radxa-rock5b" in out:                       # its board server, rkboard
        return "rock5b"
    if "revision" in out:                           # the Pi 4 board server's status line
        return "rpi4"
    if "radxa-rock5b" in sh.run("dmesg", 60):       # "board   : radxa-rock5b"
        return "rock5b"
    return None


def check_config(sh, name):
    """Warn when config.txt does not boot the file we are about to replace."""
    cfg = sh.run("cat /sd/config.txt").replace("\r", "")
    kernels = re.findall(r"^kernel=(\S+)", cfg, re.M)
    if kernels and name not in kernels:
        print("netupdate: NOTE: /sd/config.txt boots %s, not %s" % (", ".join(kernels), name))


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("host", help="the board's address")
    ap.add_argument("image", nargs="?", help="default: the board's kernel image in build/<board>/")
    ap.add_argument("--board", choices=sorted(BOARDS), help="rpi4, rpi5 or rock5b; default: ask the board")
    ap.add_argument("--name", help="file name on the card (in /sd); default nsk-<board>.img, nsk-try.img with --tryboot")
    ap.add_argument("--shell-port", type=int, default=23)
    ap.add_argument("--ssh", action="store_true", help="use ssh even if telnet answers")
    ap.add_argument("--ssh-port", type=int, default=22)
    ap.add_argument("--ssh-option", action="append", default=[], metavar="OPT",
                    help="passed to ssh as -o OPT (repeatable)")
    ap.add_argument("--data-port", type=int, default=2300, help="port the board listens on for the file")
    ap.add_argument("--connect-port", type=int, help="port to connect to for the file, if forwarded")
    ap.add_argument("--no-reboot", action="store_true")
    ap.add_argument("--tryboot", action="store_true", help="boot the new image once, through tryboot.txt")
    a = ap.parse_intermixed_args()

    sh = Shell(a.host, a.shell_port, a.ssh_port, a.ssh, a.ssh_option)
    # --board: not asked (on a Pi 5 image from before 0.16, /dev/board may
    # read as /dev/random and never end)
    board = a.board or which_board(sh)
    if board is None and (a.image is None or a.name is None):
        raise SystemExit("netupdate: cannot tell which board this is: give --board rpi4, rpi5 or rock5b")
    print("netupdate: board %s" % (board or "(not known: using the image and name given)"))
    if a.image is None:
        a.image = BOARDS[board]
    if a.name is None:
        a.name = "nsk-try.img" if a.tryboot else NAMES.get(board, "nsk-%s.img" % board)

    data = open(a.image, "rb").read()
    want = "%d bytes, crc32 %08x" % (len(data), zlib.crc32(data))
    stem = a.name.rsplit(".", 1)[0] if "." in a.name.rsplit("/", 1)[-1] else a.name
    new, old, final = "/sd/%s.new" % stem, "/sd/%s.old" % stem, "/sd/" + a.name
    print("netupdate: %s, %s" % (a.image, want))
    if "not found" in sh.run("ls /sd"):
        print("netupdate: no /sd yet, starting the SD card server")
        print(sh.run("start sd", 60).strip())
        time.sleep(3)
        if "not found" in sh.run("ls /sd"):
            raise SystemExit("netupdate: the board has no /sd (no card, or the SD card server failed)")
    # the Pi 4's board server does the reboot; the ROCK 5B resets through its firmware
    if board == "rpi4" and "no /dev/board" in sh.run("led green on") and not a.no_reboot:
        print(sh.run("start board", 30).strip())    # reboot goes through it (Pi 4)
    if a.name.endswith(".img") and not a.tryboot:
        check_config(sh, a.name)

    if "/" in a.name:
        sh.run("mkdir /sd/" + a.name.rsplit("/", 1)[0])    # fails if it is there: fine
    sh.send("recv %d %s" % (a.data_port, new))
    sh.until(b"listening")
    t0 = time.time()
    with socket.create_connection((a.host, a.connect_port or a.data_port), timeout=10) as d:
        d.settimeout(180)       # for all of sendall(): the card takes some 400 kB/s
        d.sendall(data)
    out = sh.until(b"nsk# ", 120)
    if want not in out:
        raise SystemExit("netupdate: the board received something else:%s" % out)
    print("netupdate: sent in %.1f s" % (time.time() - t0))

    out = sh.run("sum " + new, 120)                 # read back from the card
    if want not in out:
        raise SystemExit("netupdate: what is on the card differs:%s" % out)
    print("netupdate: read back from the card and compared")

    sh.run("mv %s %s" % (final, old))               # fails the first time: nothing to keep
    out = sh.run("mv %s %s" % (new, final))
    if "failed" in out:
        raise SystemExit("netupdate: could not rename:%s" % out)
    listing = sh.run("ls " + final.rsplit("/", 1)[0])
    if not re.search(r"\b%d\s+%s\b" % (len(data), re.escape(a.name.rsplit("/", 1)[-1])), listing):
        raise SystemExit("netupdate: %s is not in place:%s" % (a.name, listing))
    print("netupdate: %s replaced; the previous one is %s" % (final, old))

    if a.tryboot:
        make_tryboot_txt(sh, a)
    if a.no_reboot:
        return
    if a.tryboot:
        sh.send("reboot tryboot")                   # the shell syncs first
        print("netupdate: board is rebooting into %s, once (power-cycle to get config.txt back)" % a.name)
        return
    sh.send("reboot")                               # the shell syncs first
    print("netupdate: board is rebooting")


if __name__ == "__main__":
    sys.exit(main())
