#!/usr/bin/env python3
"""
s31trace.py -- instruction traces from NSK's debug server on the ESP32-S31.

In gdb, connected to the server (target extended-remote ...):

    source tools/s31trace.py
    nsk-trace on-enter work             start capturing when work() is entered
    nsk-trace stop-on-exit work         stop when it returns
    nsk-trace on-at demo.c:42           or stop-at: when this line is reached
    nsk-trace dump run1.esptrace        save the capture
    nsk-trace <anything else>           the same as: monitor trace <anything else>

gdb finds the addresses of functions and lines in the program's debug
information; the server only ever sees addresses. "dump" saves a paused
capture as it is (the program is stopped in gdb, and goes on capturing
when it continues) and stops one that still runs.

Without Python in gdb, save the three areas that "monitor trace info" names
with gdb's "dump binary memory", then:

    s31trace.py pack snap.bin cpu0.bin cpu1.bin run1.esptrace

Then Espressif's decoder (pip install esp-riscv-trace) reads the file:

    esp-riscv-trace stats  --elf program.elf run1.esptrace
    esp-riscv-trace decode --elf program.elf --core 0 run1.esptrace

A .esptrace file (version 1, as OpenOCD's "esp riscv_trace" writes it) is
not the memory of the trace buffer alone. It is

    "ESPT", u16 version 1, u16 header size 100
    the snapshot descriptor "RVTS"      32 bytes, as in the target's memory
    the encoder's parameters            28 bytes, the same
    the SHA-256 of the program's file   32 bytes, zero: NSK does not have it
    records: u8 type, u8 hart, u16 0, u32 length, then
        1  a hart's descriptor          36 bytes: buffer address, size, where the
                                        next byte would have gone, flags
        2  that hart's whole buffer, as it is in memory: not rotated
        3  the end: u32, 1 if the encoder had not written everything

The buffer itself holds the encoder's packets back to back: one byte whose
low five bits are the length of what follows, two bytes of a running index,
then 1 to 10 bytes of E-Trace payload. Where the newest one ends is not in
the buffer: that is why the descriptors go with it.
"""
import re
import struct
import sys

DESC = struct.Struct("<IIIIIHHBBBBBBBB")     # magic, seq, cores, sha, params, chip, revision, 8 bytes
CORE = struct.Struct("<IIIIII12B")
RECORD = struct.Struct("<BBHI")
MAGIC = 0x53545652


class Bad(Exception):
    pass


def container(read):
    """read(address, size) gives target memory. Returns the file's bytes and a line per hart."""
    desc = read(None, DESC.size)
    magic, seq, cores_at, _, params_at, _, _, major, _, desc_size, core_size, count, _, _, params_size = DESC.unpack(desc)
    if magic != MAGIC:
        raise Bad("no snapshot there: is a capture paused or stopped?")
    if seq & 1 or major != 1 or desc_size != DESC.size or core_size != CORE.size or params_size != 28 or not 1 <= count <= 8:
        raise Bad("the snapshot is not one this script knows, or was being written")
    out = [b"ESPT", struct.pack("<HH", 1, 8 + DESC.size + 28 + 32), desc, read(params_at, 28), bytes(32)]
    lines, unwritten = [], 0
    cores = read(cores_at, CORE.size * count)
    for i in range(count):
        core = cores[i * CORE.size:(i + 1) * CORE.size]
        address, capacity, head, *_ = CORE.unpack(core)
        hart, full, fifo_empty, overflow = core[24], core[33], core[32], core[34]
        data = read(address, capacity)
        if len(data) != capacity:
            raise Bad(f"hart {hart}: the buffer is {capacity} bytes, got {len(data)}")
        out += [RECORD.pack(1, hart, 0, CORE.size), core, RECORD.pack(2, hart, 0, capacity), data]
        unwritten |= not fifo_empty
        used = capacity if full and core[26] == 2 else head
        lines.append(f"hart {hart}: {used} of {capacity} bytes" + (", wrapped" if full and core[26] == 2 else "")
                     + (", packets lost" if overflow else ""))
    out += [RECORD.pack(3, 0, 0, 4), struct.pack("<I", int(unwritten))]
    return b"".join(out), lines


def pack(snapshot, buffers, name):
    """The three files of "dump binary memory": the snapshot block, then each hart's buffer."""
    snap = open(snapshot, "rb").read()
    cores_at = DESC.unpack_from(snap)[2]
    files = [open(b, "rb").read() for b in buffers]

    def read(address, size):
        if address is None:
            return snap[:size]
        # The block is one piece: descriptor, harts, parameters. Addresses are the target's.
        base = cores_at - DESC.size
        if base <= address < base + len(snap):
            return snap[address - base:address - base + size]
        for i, data in enumerate(files):
            if address == CORE.unpack_from(snap, DESC.size + i * CORE.size)[0]:
                return data[:size]
        raise Bad(f"nothing saved for address 0x{address:x}")

    data, lines = container(read)
    open(name, "wb").write(data)
    return lines


try:
    import gdb
except ImportError:
    gdb = None

if gdb:
    TRIGGERS = ("on-enter", "on-exit", "stop-on-enter", "stop-on-exit", "on-at", "stop-at")

    def monitor(command):
        return gdb.execute("monitor trace " + command, to_string=True)

    def entry(name):
        """A function's first instruction: not where "break" would stop, after the prologue."""
        if re.fullmatch(r"0[xX][0-9a-fA-F]+", name):
            return int(name, 16)
        return int(gdb.parse_and_eval(f"&{name}").cast(gdb.lookup_type("unsigned long")))

    def line(spec):
        if re.fullmatch(r"0[xX][0-9a-fA-F]+", spec):
            return int(spec, 16)
        places = gdb.decode_line(spec)[1]
        if not places:
            raise gdb.GdbError(f"gdb finds no code for {spec}")
        return places[0].pc

    def target_reader(snapshot_at):
        inferior = gdb.selected_inferior()

        def read(address, size):
            address = snapshot_at if address is None else address
            try:
                return bytes(inferior.read_memory(address, size))
            except gdb.error:
                # No program for gdb to read memory from (it has ended): ask the server for hex text.
                data = b""
                while len(data) < size:
                    n = min(480, size - len(data))
                    text = monitor(f"read 0x{address + len(data):x} {n}")
                    got = re.fullmatch(r"\s*([0-9a-f]+)\s*", text)
                    if not got or len(got.group(1)) != 2 * n:
                        raise gdb.GdbError("the server will not give that memory: " + text.strip())
                    data += bytes.fromhex(got.group(1))
                return data
        return read

    class NskTrace(gdb.Command):
        """Instruction traces on NSK's ESP32-S31 debug server: see tools/s31trace.py."""

        def __init__(self):
            super().__init__("nsk-trace", gdb.COMMAND_DATA)

        def invoke(self, arg, from_tty):
            words = gdb.string_to_argv(arg)
            if len(words) == 2 and words[0] in TRIGGERS:
                pc = line(words[1]) if words[0].endswith("at") else entry(words[1])
                gdb.write(monitor(f"{words[0]} 0x{pc:x} {words[1]}"))
            elif len(words) == 2 and words[0] == "dump":
                self.dump(words[1])
            else:
                gdb.write(monitor(arg))

        def dump(self, name):
            text = monitor("info")
            if re.search(r"^trace: (capturing|ready)", text, re.M):
                gdb.write(monitor("stop"))
                text = monitor("info")
            where = re.search(r"^snapshot (0x[0-9a-f]+), \d+ bytes", text, re.M)
            if not where or not re.search(r"^trace: (paused|stopped)", text, re.M):
                raise gdb.GdbError("nothing captured: " + text.strip())
            try:
                data, lines = container(target_reader(int(where.group(1), 16)))
            except Bad as e:
                raise gdb.GdbError(str(e))
            with open(name, "wb") as f:
                f.write(data)
            gdb.write("\n".join(lines + [f"{name}: {len(data)} bytes. Next: esp-riscv-trace stats --elf <program>.elf {name}", ""]))

    NskTrace()
elif __name__ == "__main__":
    if len(sys.argv) < 5 or sys.argv[1] != "pack":
        sys.exit(__doc__)
    try:
        print("\n".join(pack(sys.argv[2], sys.argv[3:-1], sys.argv[-1])))
    except (Bad, OSError, struct.error) as e:
        sys.exit(f"s31trace.py: {e}")
