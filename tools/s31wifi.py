#!/usr/bin/env python3
"""Wi-Fi on the ESP32-S31 in esp-emu, against its simulated access point.

s31wifi.py <case> <log> -- <esp-emu and its arguments, without the network's>

Cases: wpa3 wpa2 open (join, look, fetch a file from a web server here),
wrong (a wrong passphrase, an unknown network, then the right ones),
auto (an image built with WIFI_JOIN=1: joined before the first prompt).
"""
import http.server
import re
import subprocess
import sys
import threading

HEAD = b"HTTP/1.0 200 OK\r\n\r\n"
BODY = bytes(range(32, 127)) * 2500


class Handler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        self.wfile.write(HEAD)          # without a date, so that every answer is the same
        self.wfile.write(BODY if self.path == "/file" else b"hello from the host\n")

    def log_message(self, *args):
        pass


def main():
    case, log = sys.argv[1:3]
    emulator = sys.argv[sys.argv.index("--") + 1:]
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    url = f"192.168.4.1:{server.server_port}"       # the gateway is the host's loopback

    auth = {"wpa3": "wpa3-sae", "wpa2": "wpa2-psk", "open": "open", "wrong": "wpa2-wpa3", "auto": "wpa2-wpa3"}[case]
    password = "" if case == "open" else "mypassword"
    join = f"wifi join myssid {password}".strip()
    if case == "wrong":
        commands = ["wifi join myssid notmypassword", "wifi join nosuch mypassword", "wifi join myssid short", join,
                    f"run get {url}/"]
        expect = [r"not joined: wrong passphrase", r"not joined: no such network in range",
                  r"A passphrase has 8 to 63 characters", r"connected, address 192\.168\.4\.2", r"hello from the host"]
    elif case == "auto":                            # nothing typed until it is connected
        commands = ["wifi", f"run get {url}/", "ps", "slay nothing"]
        expect = [r"Wi-Fi: the network of /etc/wifi\.conf", r"joining myssid", r"connected, address 192\.168\.4\.2",
                  r"^nsk> ", r"wpa_state=COMPLETED", r"hello from the host", r" io-net ",
                  r"slay: no program 'nothing' is running"]
    else:
        flags = {"wpa3": r"\[WPA2-SAE-CCMP\]", "wpa2": r"\[WPA2-PSK-CCMP\]", "open": ""}[case]
        key = {"wpa3": "SAE", "wpa2": "WPA2-PSK", "open": "NONE"}[case]
        commands = ["wifi scan", join, "wifi", f"run get {url}/", "free", f"run get {url}/file",
                    "run get localhost:1/", "wifi leave", join, f"run get {url}/file", "free"]
        expect = [rf"2412 MHz .* myssid  {flags}\[ESS\]", r"connected, address 192\.168\.4\.2", rf"key_mgmt={key}\r?$",
                  r"wpa_state=COMPLETED", r"hello from the host", r"get: localhost port 1: ",
                  r"connected, address 192\.168\.4\.2"]
    command = emulator + ["--net", "user,net=192.168.4.0/24", "--wifi-ssid", "myssid", "--wifi-password", password,
                          "--wifi-auth", auth, "--timeout", "100s", "--exit-on", "uptime ",
                          "--inject-on", "nsk> ", "--inject", "\\n".join(commands + ["uptime", ""])]
    text = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT).stdout.decode(errors="replace")
    with open(log, "w") as f:
        f.write(text)

    failed = []
    at = 0
    for pattern in expect:                          # in this order
        m = re.compile(pattern, re.M).search(text, at)
        if m:
            at = m.end()
        else:
            failed.append("missing: " + pattern)
    if case not in ("wrong", "auto"):
        files = re.findall(r"get: (\d+) bytes in \d+ ms, sum (\d+)", text)[1:]
        if files != [(str(len(HEAD + BODY)), str(sum(HEAD + BODY)))] * 2:
            failed.append(f"the file did not arrive whole twice: {files}")
        free = re.findall(r"free SRAM (\d+) bytes, PSRAM (\d+)", text)[-2:]
        if len(free) != 2 or free[0] != free[1]:
            failed.append(f"memory was not given back: {free}")
    if re.search(r"fault|FAIL|stack overflow|^wifi: ", text, re.M):
        failed.append("an error was reported")
    print(f"Wi-Fi {case}: " + ("; ".join(failed) + f"; see {log}" if failed else "OK"))
    return bool(failed)


sys.exit(main())
