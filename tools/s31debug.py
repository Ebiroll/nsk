#!/usr/bin/env python3
"""
s31debug.py -- test the ESP32-S31 gdb server with a real gdb.

    s31debug.py user-dir log -- emulator arguments

Starts esp-emu with UART1 on a TCP port and drives gdb as a user would.
user-dir holds demo and demo.elf. The console and gdb output go to the log.
"""
import os
import re
import selectors
import signal
import socket
import subprocess
import sys
import time


STEPPED = r"(?:\n|\) )(?:0x5\w+\t|\d+\t)"


class Process:
    def __init__(self, name, args, log):
        self.name, self.log, self.seen = name, log, 0
        self.text = ""
        self.p = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.STDOUT)
        self.selector = selectors.DefaultSelector()
        self.selector.register(self.p.stdout, selectors.EVENT_READ)

    def send(self, line):
        self.p.stdin.write(line.encode() + b"\n")
        self.p.stdin.flush()

    def expect(self, pattern, seconds=6):
        """Wait for a pattern after the last match. Returns the match."""
        end = time.monotonic() + seconds
        while True:
            m = re.compile(pattern, re.S).search(self.text, self.seen)
            if m:
                self.seen = m.end()
                return m
            left = end - time.monotonic()
            data = b""
            if left > 0 and self.selector.select(left):
                data = os.read(self.p.stdout.fileno(), 65536)
            if not data:
                sys.exit(f"{self.name}: no {pattern!r} after:\n{self.text[self.seen:][-2000:]}")
            self.log.write(data)
            self.log.flush()
            self.text += data.decode(errors="replace").replace("\r", "")

    def stop(self):
        self.p.kill()
        self.p.wait()


def main():
    user, log_name, dash, *emulator = sys.argv[1:]
    assert dash == "--"
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        port = s.getsockname()[1]
    log = open(log_name, "wb")
    emu = Process("console", emulator + ["--uart1-tcp", f"127.0.0.1:{port}"], log)
    gdb = Process("gdb", ["gdb", "-nx", "-q", f"{user}/demo.elf"], log)

    def do(command, pattern, seconds=6):
        gdb.send(command)
        return gdb.expect(pattern, seconds)

    try:
        for line in ("pagination off", "confirm off", "width 0", "style enabled off",
                     "debuginfod enabled off"):
            gdb.send("set " + line)
        emu.expect("nsk> ")
        gdb.send(f"target extended-remote 127.0.0.1:{port}")

        # A file over the debug port, then run it.
        do(f"remote put {user}/demo sent", "Successfully sent")
        gdb.send("break square")
        do("run", r"Breakpoint 1, square \(n=n@entry=1\)")
        do("backtrace", r"#0  square .*#1  0x5\w+ in work .*#2  main ")
        do("info threads", r"sent STOPPED.*thread STOPPED")
        do("finish", "Value returned is .* = 1\n")
        do("stepi", STEPPED)
        gdb.send("delete")
        # Every instruction of a mutex, with its lr.w and sc.w loops.
        do("break pthread_mutex_unlock", "Breakpoint 2 at")
        do("continue", r"Breakpoint 2[.\d]*, ")
        do("stepi 40", STEPPED)
        gdb.send("delete")
        do("continue", "exited normally")
        emu.expect("sum of squares 385")

        # A fault stops where it happens.
        do("run crash", "SIGSEGV.*follow")
        do("print p", r"= \(const int \*\) 0x0")
        do("backtrace", r"#1  .* in main ")
        do("kill", "killed")

        # Ctrl-C, on whichever CPU it runs. Then change a variable.
        do("set remote exec-file demo", "")
        for _ in range(3):
            gdb.send("run spin")
            gdb.expect("Starting program")
            time.sleep(0.4)
            gdb.p.send_signal(signal.SIGINT)
            gdb.expect("SIGINT.*main ")
            turns = int(do("print turns", r"= (\d+)\n").group(1))
            assert turns > 100, turns
        # Software watchpoints: gdb steps and compares.
        gdb.send("set can-use-hw-watchpoints 0")
        do("watch turns", "atchpoint 3: turns")
        do("continue", "Old value = .*New value = ")
        gdb.send("delete")
        do("tbreak 47", "breakpoint 4 at")
        do("set var turns = 5", "")
        do("continue", "Temporary breakpoint 4, ")
        do("print turns < 9", "= 1\n")
        do("detach", "detached")
        emu.send("threads")
        emu.expect(r"demo +10  RR +R[A-Z]+ +64K")
        emu.send("kill")

        # Started on the console, and a console program taken over.
        emu.send("debug demo")
        emu.expect("demo is stopped")
        gdb.send("break main")
        do(f"target extended-remote 127.0.0.1:{port}", "in _start|_start \\(")
        do("continue", "Breakpoint 5, main")
        gdb.send("delete")
        do("continue", "exited normally")
        gdb.send("disconnect")
        emu.send("run demo spin &")
        emu.send("debug")
        emu.expect("demo is stopped")
        do(f"target extended-remote 127.0.0.1:{port}", r"main \(\)")
        do("next", STEPPED)
        do("kill", "killed")
        emu.send("run demo spin")       # Ctrl-C on the console
        time.sleep(0.3)
        emu.p.stdin.write(b"\x03")
        emu.p.stdin.flush()
        emu.expect(r"\^C\ndemo: ended by signal 9")
        emu.send("free")
        free = emu.expect(r"heap (\d+) free")
        emu.send("run demo")
        emu.expect("sum of squares 385")
        emu.send("free")
        assert emu.expect(r"heap (\d+) free").group(1) == free.group(1)
    finally:
        gdb.stop()
        emu.stop()
    print("gdb over UART1: upload, breakpoints, steps, threads, faults, Ctrl-C and reattach OK")


if __name__ == "__main__":
    main()
