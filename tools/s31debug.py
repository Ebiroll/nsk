#!/usr/bin/env python3
"""
s31debug.py -- test the ESP32-S31 gdb server with a real gdb.

    s31debug.py user-dir log -- emulator arguments

Starts esp-emu with UART1 on a TCP port and drives gdb as a user would.
user-dir holds demo and demo.elf. The console and gdb output go to the log.
The trace commands are tested as far as esp-emu goes: it has the CPU's
triggers but no trace encoder, so a capture is empty.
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


def traces(emu, gdb, do, port, capture):
    """monitor trace: triggers, what may be read when, and a capture saved for esp-riscv-trace."""
    fired = r"1: .*fired\n2: .*fired\n"
    gdb.send("source " + os.path.join(os.path.dirname(os.path.abspath(__file__)), "s31trace.py"))
    gdb.send("set args")
    # A name the server cannot look up: gdb is asked for it when it connects to the program.
    emu.send("trace on-enter square")
    emu.expect("address not known yet")
    emu.send("debug demo")
    emu.expect("demo is stopped")
    gdb.send("break main")
    do(f"target extended-remote 127.0.0.1:{port}", "in _start|_start \\(")
    emu.send("trace triggers")
    emu.expect(r"1: start when square \(0x5\w+\) is entered: hardware trigger 0, armed")
    do("continue", r"Breakpoint \d+, main")
    do("nsk-trace stop-on-exit work", r"2: stop when work \(0x5\w+\) returns: hardware trigger 1, armed")
    do("monitor trace on-at demo.c:20", "nsk-trace on-at demo.c:20")        # it says how
    buffer = do("monitor trace info", r"trace: ready.*cpu0: buffer (0x\w+) to").group(1)
    do(f"x/2xw {buffer}", "Cannot access memory")       # an encoder could be writing there
    gdb.send("break square")
    do("continue", r"Breakpoint \d+, square")
    do("monitor trace status", "trace: paused")         # started by the trigger, paused by the breakpoint
    do(f"x/2xw {buffer}", r":\s+0x0+\s+0x0+")
    do("stepi", STEPPED)
    do("monitor trace status", "trace: paused")
    gdb.send("delete")
    do("continue", "exited normally")
    emu.expect("sum of squares 385")
    do("monitor trace triggers", fired)
    do("monitor trace status", "trace: stopped")
    # The program has ended, so gdb reads no memory: the script asks the server.
    do(f"nsk-trace dump {capture}", "Next: esp-riscv-trace", 30)
    with open(capture, "rb") as f:
        data = f.read()
    assert data[:8] == b"ESPT\x01\x00\x64\x00" and data[8:12] == b"RVTS" and len(data) == 100 + 2 * (8 + 36 + 8 + 16384) + 12

    # The same with breakpoint instructions, which the server answers without telling gdb.
    do("monitor trace clear", "")
    do("monitor trace mode soft", "")
    gdb.send("break main")
    do("run", r"Breakpoint \d+, main")
    do("nsk-trace on-enter square", "breakpoint instruction, armed")
    do("nsk-trace stop-on-exit work", "breakpoint instruction, armed")
    do("nsk-trace on-at demo.c:20", r"3: start at demo.c:20 \(0x5\w+\): breakpoint instruction, armed")
    gdb.send("delete")
    do("continue", "exited normally")
    emu.expect("sum of squares 385")
    do("monitor trace triggers", fired + "3: .*fired\n")
    do("monitor trace status", "trace: stopped")
    # While the program is stopped a capture is paused and can be saved, read as memory.
    do("monitor trace clear", "")
    do("monitor trace mode auto", "")
    gdb.send("break square")
    do("run", r"Breakpoint \d+, square")
    do("monitor trace start nonloop", "starts when the program goes on")
    do("continue", r"Breakpoint \d+, square")
    do(f"nsk-trace dump {capture}", "Next: esp-riscv-trace", 30)
    do("monitor trace status", "trace: paused")
    do("kill", "killed")
    do("monitor trace off", "")
    do("monitor trace status", "trace: off")
    do("monitor transport", "Debug port: UART1")
    do("monitor transport tcp", "No network process.*stays: UART1")        # no Wi-Fi in this build
    do("print 6 * 7", "= 42")
    gdb.send("delete")
    gdb.send("disconnect")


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
        do("run", r"Breakpoint 1, square \(n=(n@entry=)?1\)")      # gdb versions differ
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
        gdb.send("disconnect")
        traces(emu, gdb, do, port, log_name + ".esptrace")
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
    print("trace: triggers by hardware and by breakpoint, symbols from gdb, pause at stops, dump OK (no encoder in esp-emu)")


if __name__ == "__main__":
    main()
