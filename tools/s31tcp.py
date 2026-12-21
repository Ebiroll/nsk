#!/usr/bin/env python3
"""
s31tcp.py -- test the ESP32-S31 gdb server on a TCP port of the Wi-Fi network.

    s31tcp.py user-dir log -- emulator arguments, without the network's

Needs the Wi-Fi image (WIFI=1). esp-emu forwards two ports of this host to
the emulated machine; UART1 is a third. gdb moves between them as a user
would: the choice of port, what happens without a network, a session over
TCP with an upload and Ctrl-C, another port, and to the serial port and back
with a program stopped.
"""
import signal
import socket
import sys
import time

from s31debug import Process, STEPPED


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def main():
    user, log_name, dash, *emulator = sys.argv[1:]
    assert dash == "--"
    uart, first, second = free_port(), free_port(), free_port()
    log = open(log_name, "wb")
    net = f"user,net=192.168.4.0/24,hostfwd=tcp:127.0.0.1:{first}-:2345,hostfwd=tcp:127.0.0.1:{second}-:4000"
    emu = Process("console", emulator + ["--uart1-tcp", f"127.0.0.1:{uart}", "--net", net, "--wifi-ssid", "myssid",
                                         "--wifi-password", "mypassword", "--wifi-auth", "wpa2-psk"], log)
    gdb = Process("gdb", ["gdb", "-nx", "-q", f"{user}/demo.elf"], log)

    def do(command, pattern, seconds=20):
        gdb.send(command)
        return gdb.expect(pattern, seconds)

    def connect(port, pattern=r"\(gdb\) "):
        gdb.send("disconnect")
        return do(f"target extended-remote 127.0.0.1:{port}", "Remote debugging using.*" + pattern)

    try:
        for line in ("pagination off", "confirm off", "width 0", "style enabled off",
                     "debuginfod enabled off"):
            gdb.send("set " + line)
        emu.expect("nsk> ")
        # Without a network the serial port stays.
        emu.send("debug -t tcp")
        emu.expect("No network process.*stays: UART1")
        emu.send("wifi join myssid mypassword")
        emu.expect(r"connected, address 192\.168\.4\.2", 60)
        emu.send("debug -t tcp")
        emu.expect(r"Debug port: TCP port 2345, address 192\.168\.4\.2, no gdb connected")
        emu.send("debug demo")
        emu.expect(r"demo is stopped. Debug port: TCP 192\.168\.4\.2:2345")

        gdb.send("break square")
        connect(first, "in _start|_start \\(")
        do("continue", r"Breakpoint 1, square \(n=(n@entry=)?1\)")
        do("backtrace", r"#0  square .*#1  0x5\w+ in work .*#2  main ")
        do("info threads", r"demo STOPPED.*thread STOPPED")
        do("monitor transport", "Debug port: TCP port 2345, .* a gdb is connected")
        do("monitor trace status", "trace: off")
        do("finish", "Value returned is .* = 1\n")
        do("stepi", STEPPED)
        gdb.send("delete")
        do("continue", "exited normally")
        emu.expect("sum of squares 385")

        # A file, a start and Ctrl-C over TCP. Then another port: the session stays.
        do(f"remote put {user}/demo sent", "Successfully sent", 60)
        gdb.send("run spin")
        gdb.expect("Starting program")
        time.sleep(0.5)
        emu.send("debug -t serial")                     # not while gdb waits for the program
        emu.expect("gdb is busy with the program")
        gdb.p.send_signal(signal.SIGINT)
        gdb.expect("SIGINT.*main ")
        do("monitor transport tcp:4000", "Debug port: TCP port 4000, .* a gdb is connected")
        do("print turns > 100", "= 1\n")
        gdb.send("set var turns = 7")
        connect(second, r"main \(")                     # the old port is closed, the program still stopped
        do("print turns", "= 7\n")

        # To the serial port from gdb, and back, with the program where it is.
        do("monitor transport serial", "After this answer the debug port is serial")
        emu.send("debug -t")
        emu.expect("Debug port: UART1")
        connect(uart, r"main \(")
        do("print turns", "= 7\n")
        do("monitor transport tcp", "After this answer the debug port is tcp")
        connect(first, r"main \(")
        do("next", STEPPED)
        do("kill", "killed")
        gdb.send("disconnect")
        emu.send("free")
        free = emu.expect(r"free SRAM (\d+) bytes")
        for _ in range(3):                              # a gdb that comes and goes leaves nothing behind
            connect(first)
        gdb.send("disconnect")
        time.sleep(0.5)
        emu.send("free")
        assert emu.expect(r"free SRAM (\d+) bytes").group(1) == free.group(1)
    finally:
        gdb.stop()
        emu.stop()
    print("gdb over TCP: no network, session, upload, Ctrl-C, port change, serial and back OK")


if __name__ == "__main__":
    main()
