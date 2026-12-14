#!/usr/bin/env python3
"""nsktrace.py -- NSK's event trace as a file for Perfetto.

    tools/nsktrace.py 192.168.1.142 --capture 2000 -o trace.json
    tools/nsktrace.py 192.168.1.142 -o snapshot.json        (what the rings hold: a snapshot)
    tools/nsktrace.py trace.bin -o trace.json                (a file written by "trace dump")

The board runs "trace serve" (see "use trace" there). The output is in the
Chrome Trace Event format: open https://ui.perfetto.dev and drop the file
on it. There is

  - a track for each CPU with the thread that ran, and one below it with
    the time in the kernel: every kernel call and interrupt, and before
    it the wait for the kernel lock when another CPU held it;
  - a track for each thread with its states: running (and where), ready
    (waiting for a CPU), blocked (and on what);
  - an arrow for each message: from the MsgSend to the server that
    receives it, and from the MsgReply back to the client.

A summary of what stands out is printed as well: threads that waited
longest for a CPU, messages that took longest to reach their server,
threads that moved between CPUs, interrupts by number, waits for the
kernel lock, and mutex waits where the owner had a lower priority.
"""
import argparse
import collections
import json
import os
import re
import socket
import struct
import sys

EVENTS = ["THREAD_READY", "THREAD_RUNNING", "THREAD_BLOCKED", "MSG_SEND", "MSG_RECEIVE", "MSG_REPLY",
          "IRQ_ENTER", "IRQ_EXIT", "MUTEX_LOCK", "PRIORITY_CHANGE", "KERNEL_LOCK", "KERNEL_UNLOCK",
          "MSG_PULSE", "USER", "USER_STRING"]
(READY, RUNNING, BLOCKED, SEND, RECEIVE, REPLY, IRQ_ENTER, IRQ_EXIT, MUTEX, PRIO, KLOCK, KUNLOCK,
 PULSE, USER, USER_STRING) = range(len(EVENTS))
STRING_LAST = 0x80000000                # TRACE_USER_STRING: a = code | part << 16 | this on the last part
UNSEEN = 255                    # "trace run": nothing (more) is recorded of this thread
STATES = ["DEAD", "RUNNING", "READY", "SEND", "REPLY", "RECEIVE", "NANOSLEEP", "JOIN", "ZOMBIE", "MUTEX",
          "CONDVAR", "SEM", "STOPPED"]
CPU_PID = 1000000                       # the "process" that holds the CPU tracks

Record = collections.namedtuple("Record", "time event cpu prio pid tid a b c")


def fetch(host, port, capture_ms):
    with socket.create_connection((host, port), timeout=10) as s:
        s.settimeout(capture_ms / 1000 + 30 if capture_ms else 30)
        s.sendall(("capture %d\n" % capture_ms if capture_ms else "dump\n").encode())
        data = bytearray()
        while True:
            part = s.recv(1 << 16)
            if not part:
                return bytes(data)
            data += part


def parse(data):
    if data[:8] != b"NSKTRACE":
        sys.exit("nsktrace: not a trace (no \"NSKTRACE\" at the start)")
    version, cpus, freq, record_bytes, nthreads, trigger_time, trigger_event, trigger_cpu, now = \
        struct.unpack_from("<IIQIIQIIQ", data, 8)
    if version != 1 or record_bytes != 32 or not freq:
        sys.exit("nsktrace: a trace of a version this tool does not know")
    at = 8 + struct.calcsize("<IIQIIQIIQ")
    threads = {}
    for _ in range(nthreads):
        tid, pid, name = struct.unpack_from("<II16s", data, at)
        threads[tid] = (pid, name.split(b"\0")[0].decode("latin1"))
        at += 24
    rings, wrapped = [], []
    for _ in range(cpus):
        count, lost = struct.unpack_from("<II", data, at)
        wrapped.append(bool(lost) or count >= 65536)    # older records of this CPU were overwritten
        at += 8
        rings.append([Record(*struct.unpack_from("<QHBBIIIII", data, at + 32 * i)) for i in range(count)])
        at += 32 * count
    return dict(freq=freq, threads=threads, rings=rings, wrapped=wrapped, trigger_time=trigger_time,
                trigger_event=trigger_event, trigger_cpu=trigger_cpu, now=now)


def kernel_call_names():
    """The kernel calls by number, from include/neutrino.h next to this tool."""
    try:
        text = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "include", "neutrino.h")).read()
        body = text[text.index("__KER_"):text.index("__KER_NCALLS")]
        names = re.findall(r"\b__KER_(\w+)", re.sub(r"/\*.*?\*/", "", body, flags=re.S))
        return {i: n for i, n in enumerate(names)}
    except (OSError, ValueError):
        return {}


def convert(trace):
    freq, threads, rings = trace["freq"], trace["threads"], trace["rings"]
    calls = kernel_call_names()
    # A busy CPU's ring is overwritten sooner than a quiet one's, so the rings
    # reach back to different times. Only the time all of them cover is used:
    # before it, half of what happened is missing (a thread made ready on one
    # CPU, the record of it running on another one gone). A ring that lost
    # nothing (a short trace, "trace run") holds all there was.
    start = max((ring[0].time for ring, lost in zip(rings, trace["wrapped"]) if ring and lost), default=0)
    rings = [[r for r in ring if r.time >= start] for ring in rings]
    merged = sorted((r for ring in rings for r in ring), key=lambda r: r.time)
    if not merged:
        sys.exit("nsktrace: the trace holds no records (is tracing started? \"trace start\")")
    t0, t_end = merged[0].time, merged[-1].time

    # Times in whole nanoseconds, so that a slice ends exactly where the next
    # one on its track begins: Perfetto reports slices that overlap, even by one.
    def us(t):
        return round((t - t0) * 1e9 / freq) / 1000

    def name_of(tid, pid=None):
        if tid in threads:
            return threads[tid][1]
        return "thread %d" % tid

    def idle(tid):
        return name_of(tid).startswith("idle")

    out = []
    following = any(r.a == UNSEEN and r.event == BLOCKED or r.c == UNSEEN and r.event == RUNNING for r in merged)
    seen = {}                           # tid -> pid, of every thread in the records
    for r in merged:
        if not (r.event in (RUNNING, KUNLOCK, IRQ_ENTER, IRQ_EXIT) and r.c == UNSEEN):
            seen.setdefault(r.tid, r.pid)
    stats = dict(
        duration=(t_end - t0) / freq, events=len(merged), switches=0, busy=collections.Counter(),
        cpu_time=collections.Counter(), migrations=collections.Counter(), ready_worst={}, ready_total=collections.Counter(),
        ready_count=collections.Counter(), ipc=[], irq=collections.Counter(), irq_worst={}, lock_waits=[],
        lock_held=collections.Counter(), mutex=[], prio_changes=0, runs=collections.Counter())

    # ---- each CPU: who ran, and the time in the kernel ----
    for cpu, ring in enumerate(rings):
        cur, since = None, None
        kernel, irq = None, {}
        for r in ring:
            unseen = r.event == BLOCKED and r.a == UNSEEN
            if r.event == RUNNING or unseen:
                if cur is not None and not idle(cur[0]):
                    out.append(dict(ph="X", pid=CPU_PID, tid=cpu, ts=us(since), dur=us(r.time) - us(since),
                                    name="%s (%d)" % (name_of(cur[0]), cur[0]), cat="sched",
                                    args=dict(pid=cur[1], thread=cur[0], priority=cur[2])))
                    stats["busy"][cpu] += r.time - since
                if cur is not None:
                    stats["cpu_time"][cur[0]] += r.time - since
                if unseen or r.c == UNSEEN:  # "trace run": a thread that is not followed has the CPU now
                    cur = None
                    continue
                cur, since = (r.tid, r.pid, r.prio), r.time
                stats["switches"] += 1
                stats["runs"][r.tid] += 1
            elif cur is None and r.event in (KLOCK, KUNLOCK, IRQ_ENTER, SEND) and r.c != UNSEEN:
                cur, since = (r.tid, r.pid, r.prio), r.time
            if r.event == KLOCK:
                why = "interrupt" if r.b == 0 else "fault or trap" if r.b == 0xffff else \
                      calls.get(r.b - 1, "call %d" % (r.b - 1))
                if r.a:
                    out.append(dict(ph="X", pid=CPU_PID, tid=100 + cpu, ts=us(r.time - r.a), dur=us(r.time) - us(r.time - r.a),
                                    name="wait for the kernel lock", cat="lock", cname="terrible"))
                    stats["lock_waits"].append((r.a / freq, cpu, r.time, why))
                kernel = (r.time, why)
            elif r.event == KUNLOCK and kernel:
                out.append(dict(ph="X", pid=CPU_PID, tid=100 + cpu, ts=us(kernel[0]),
                                dur=us(r.time) - us(kernel[0]), name=kernel[1], cat="kernel"))
                stats["lock_held"][cpu] += r.time - kernel[0]
                kernel = None
            elif r.event == IRQ_ENTER:
                irq[r.a] = r.time
                stats["irq"][r.a] += 1
            elif r.event == IRQ_EXIT and r.a in irq:
                took = r.time - irq.pop(r.a)
                out.append(dict(ph="X", pid=CPU_PID, tid=100 + cpu, ts=us(r.time - took), dur=us(r.time) - us(r.time - took),
                                name="irq %d" % r.a, cat="irq"))
                stats["irq_worst"][r.a] = max(stats["irq_worst"].get(r.a, 0), took / freq)
            elif r.event == PULSE:
                out.append(dict(ph="i", s="t", pid=CPU_PID, tid=100 + cpu, ts=us(r.time), cat="ipc",
                                name="pulse to channel %d, code %d" % (r.a, r.b if r.b < 128 else r.b - (1 << 32))))
        if cur is not None and not idle(cur[0]) and since < t_end:
            out.append(dict(ph="X", pid=CPU_PID, tid=cpu, ts=us(since), dur=us(t_end) - us(since),
                            name="%s (%d)" % (name_of(cur[0]), cur[0]), cat="sched",
                            args=dict(pid=cur[1], thread=cur[0], priority=cur[2])))
            stats["busy"][cpu] += t_end - since

    # ---- each thread: its states; messages as arrows ----
    state = {}                          # tid -> (name, since, colour)
    last_cpu = {}
    flow_id = [0]
    sends = {}                          # client tid -> (flow id, time)
    arrive = collections.defaultdict(list)      # tid -> flow ids that end when it next runs
    texts = {}                          # tid -> (code, time, bytes) of a user text being joined

    def close(tid, t):
        if tid in state and not idle(tid):
            name, since, colour = state[tid]
            if t > since:
                out.append(dict(ph="X", pid=seen.get(tid, 0), tid=tid, ts=us(since), dur=us(t) - us(since), name=name,
                                cat="state", cname=colour))

    def flow(ph, tid, t, ident):
        event = dict(ph=ph, pid=seen.get(tid, 0), tid=tid, ts=us(t), id=ident, name="message", cat="ipc")
        if ph == "f":
            event["bp"] = "e"
        out.append(event)

    for r in merged:
        tid = r.tid
        if r.event == READY:
            if tid in state and state[tid][0] == "Ready":
                continue
            close(tid, r.time)
            state[tid] = ("Ready", r.time, "thread_state_runnable")
        elif r.event == RUNNING and r.c == UNSEEN:
            pass
        elif r.event == BLOCKED and r.a == UNSEEN:      # a server has replied: not followed from here
            close(tid, r.time)
            state.pop(tid, None)
        elif r.event == RUNNING:
            if tid in state and state[tid][0] == "Ready":
                waited = (r.time - state[tid][1]) / freq
                if waited > stats["ready_worst"].get(tid, (0,))[0]:
                    stats["ready_worst"][tid] = (waited, r.time, r.cpu, r.prio)
                stats["ready_total"][tid] += waited
                stats["ready_count"][tid] += 1
            close(tid, r.time)
            state[tid] = ("Running on CPU %d" % r.cpu, r.time, "thread_state_running")
            if tid in last_cpu and last_cpu[tid] != r.cpu:
                stats["migrations"][tid] += 1
            last_cpu[tid] = r.cpu
            for ident in arrive.pop(tid, []):
                flow("f", tid, r.time, ident)
        elif r.event == BLOCKED:
            close(tid, r.time)
            what = STATES[r.a] if r.a < len(STATES) else "?"
            state[tid] = ("Ended" if what in ("DEAD", "ZOMBIE") else "Blocked: " + what, r.time, "thread_state_sleeping")
        elif r.event == SEND:
            flow_id[0] += 1
            sends[tid] = (flow_id[0], r.time, r.c)
            if not idle(tid):
                flow("s", tid, r.time, flow_id[0])
        elif r.event == RECEIVE:
            if following and tid not in state:          # a server takes a message of the program followed
                state[tid] = ("Running", r.time, "thread_state_running")
            if state.get(r.a, ("",))[0] == "Blocked: SEND":   # the kernel makes the client reply-blocked here
                close(r.a, r.time)
                state[r.a] = ("Blocked: REPLY", r.time, "thread_state_sleeping")
            if r.a in sends:
                ident, sent, _server = sends.pop(r.a)
                stats["ipc"].append(((r.time - sent) / freq, r.a, tid, r.time))
                if tid in state and state[tid][0].startswith("Running"):
                    flow("f", tid, r.time, ident)
                else:
                    arrive[tid].append(ident)
        elif r.event == REPLY:
            flow_id[0] += 1
            flow("s", tid, r.time, flow_id[0])
            arrive[r.a].append(flow_id[0])
        elif r.event == MUTEX:
            owner = "%s (%d)" % (name_of(r.b), r.b)
            out.append(dict(ph="i", s="t", pid=r.pid, tid=tid, ts=us(r.time), cat="sync",
                            name="waits for a mutex held by %s" % owner,
                            args=dict(mutex="0x%x" % r.a, owner=r.b, owner_priority=r.c, priority=r.prio)))
            stats["mutex"].append((r.time, tid, r.prio, r.b, r.c))
        elif r.event == PRIO:
            out.append(dict(ph="i", s="t", pid=r.pid, tid=tid, ts=us(r.time), cat="sched",
                            name="priority %d -> %d" % (r.a, r.b)))
            stats["prio_changes"] += 1
        elif r.event == USER:           # trace_logi(code, d1, d2)
            out.append(dict(ph="i", s="t", pid=r.pid, tid=tid, ts=us(r.time), cat="user",
                            name="user %d: %d %d" % (r.a, r.b, r.c), args=dict(code=r.a, d1=r.b, d2=r.c)))
        elif r.event == USER_STRING:    # trace_logs()/trace_logf(): 8 bytes a record, joined here
            code, part = r.a & 0xffff, (r.a >> 16) & 0x7fff
            if part == 0 or texts.get(tid, (None,))[0] != code:
                texts[tid] = (code, r.time, bytearray())
            texts[tid][2].extend(struct.pack("<II", r.b, r.c))
            if r.a & STRING_LAST:
                code, began, raw = texts.pop(tid)
                text = raw.split(b"\0", 1)[0].decode("utf-8", "replace")
                out.append(dict(ph="i", s="t", pid=r.pid, tid=tid, ts=us(began), cat="user",
                                name="user %d: %s" % (code, text), args=dict(code=code, text=text)))
    for tid in list(state):
        close(tid, t_end)
    if trace["trigger_time"]:
        out.append(dict(ph="i", s="g", pid=CPU_PID, tid=trace["trigger_cpu"], ts=us(trace["trigger_time"]), cat="trigger",
                        name="TRIGGER: %s" % EVENTS[(trace["trigger_event"] - 1) % len(EVENTS)]))

    for e in out:
        e["ts"] = round(e["ts"] * 1000) / 1000
        if "dur" in e:
            e["dur"] = max(round(e["dur"] * 1000), 0) / 1000
    # ---- names ----
    out.sort(key=lambda e: (e["ts"], -e.get("dur", 0)))
    meta = [dict(ph="M", pid=CPU_PID, name="process_name", args=dict(name="CPUs")),
            dict(ph="M", pid=CPU_PID, name="process_sort_index", args=dict(sort_index=-1))]
    for cpu in range(len(rings)):
        if rings[cpu]:
            meta.append(dict(ph="M", pid=CPU_PID, tid=cpu, name="thread_name", args=dict(name="CPU %d" % cpu)))
            meta.append(dict(ph="M", pid=CPU_PID, tid=100 + cpu, name="thread_name", args=dict(name="CPU %d: kernel" % cpu)))
            meta.append(dict(ph="M", pid=CPU_PID, tid=cpu, name="thread_sort_index", args=dict(sort_index=2 * cpu)))
            meta.append(dict(ph="M", pid=CPU_PID, tid=100 + cpu, name="thread_sort_index", args=dict(sort_index=2 * cpu + 1)))
    first_thread = {}
    for tid, pid in sorted(seen.items()):
        first_thread.setdefault(pid, tid)
        if not idle(tid):
            meta.append(dict(ph="M", pid=pid, tid=tid, name="thread_name", args=dict(name="%s (%d)" % (name_of(tid), tid))))
    for pid, tid in first_thread.items():
        meta.append(dict(ph="M", pid=pid, name="process_name",
                         args=dict(name="kernel threads" if pid == 0 else "%s (pid %d)" % (name_of(tid), pid))))
    stats["names"] = {tid: "%s (%d)" % (name_of(tid), tid) for tid in seen}
    stats["idle"] = {tid for tid in seen if idle(tid)}
    stats["cpus"] = [c for c in range(len(rings)) if rings[c]]
    stats["freq"] = freq
    stats["t0"] = t0
    return meta + out, stats


def summary(s):
    d = s["duration"] or 1e-9
    name = s["names"]

    def at(t):
        return "at %.3f ms" % ((t - s["t0"]) * 1e3 / s["freq"])

    if d < 1:   # under a second: counts, a rate would mislead
        print("%.3f ms of trace, %d events, %d context switches" % (d * 1e3, s["events"], s["switches"]))
    else:
        print("%.3f s of trace, %d events (%d a second), %d context switches a second" %
              (d, s["events"], s["events"] / d, s["switches"] / d))
    print("CPUs busy: " + ", ".join("cpu%d %.0f %%" % (c, 100 * s["busy"][c] / s["freq"] / d) for c in s["cpus"]))
    busy = [(t, tid) for tid, t in s["cpu_time"].items() if tid not in s["idle"]]
    print("\nThreads by CPU time:")
    for t, tid in sorted(busy, reverse=True)[:8]:
        print("  %-22s %5.1f %% of a CPU, ran %d times, moved to another CPU %d times" %
              (name[tid], 100 * t / s["freq"] / d, s["runs"][tid], s["migrations"][tid]))
    worst = sorted(((w, tid) for tid, w in s["ready_worst"].items() if tid not in s["idle"]), reverse=True)[:6]
    if worst:
        print("\nLongest waits for a CPU while ready (scheduling delay):")
        for (w, t, cpu, prio), tid in worst:
            print("  %-22s %8.0f us (priority %d, got cpu%d %s); mean %.0f us over %d" %
                  (name[tid], w * 1e6, prio, cpu, at(t), 1e6 * s["ready_total"][tid] / s["ready_count"][tid],
                   s["ready_count"][tid]))
    if s["ipc"]:
        lat = sorted(s["ipc"], reverse=True)
        print("\nMessages: %d, from MsgSend to the server having it: mean %.0f us, longest:" %
              (len(lat), 1e6 * sum(x[0] for x in lat) / len(lat)))
        for w, client, server, t in lat[:5]:
            print("  %8.0f us  %s -> %s, %s" % (w * 1e6, name.get(client, client), name.get(server, server), at(t)))
    if s["irq"]:
        print("\nInterrupts:")
        for irq, n in s["irq"].most_common(8):
            print("  irq %-4d %7d (%.0f a second), longest in the kernel %.0f us" %
                  (irq, n, n / d, 1e6 * s["irq_worst"].get(irq, 0)))
    held = sum(s["lock_held"].values()) / s["freq"]
    print("\nKernel lock: held %.1f %% of the time" % (100 * held / d), end="")
    if s["lock_waits"]:
        waits = sorted(s["lock_waits"], reverse=True)
        print("; %d entries waited for it, %.0f us in all, longest:" % (len(waits), 1e6 * sum(w[0] for w in waits)))
        for w, cpu, t, why in waits[:5]:
            print("  %8.0f us  cpu%d, entering for %s, %s" % (w * 1e6, cpu, why, at(t)))
    else:
        print("; nobody waited for it")
    if s["mutex"]:
        print("\nMutex waits: %d" % len(s["mutex"]))
        for t, tid, prio, owner, owner_prio in [m for m in s["mutex"] if m[4] < m[2]][:8]:
            print("  priority inversion? %s (priority %d) waits for %s (priority %d), %s" %
                  (name.get(tid, tid), prio, name.get(owner, owner), owner_prio, at(t)))
    moved = [(n, tid) for tid, n in s["migrations"].items() if n and tid not in s["idle"]]
    if moved:
        print("\nThreads that moved between CPUs most: " +
              ", ".join("%s %d" % (name[tid], n) for n, tid in sorted(moved, reverse=True)[:6]))


def main():
    p = argparse.ArgumentParser(description="NSK's event trace as Chrome Trace Event JSON, for ui.perfetto.dev")
    p.add_argument("source", help="the board's address (it runs \"trace serve\"), or a file from \"trace dump\"")
    p.add_argument("-o", "--output", default="trace.json")
    p.add_argument("--capture", type=int, metavar="MS", help="record for this many ms first (default: take what the rings hold)")
    p.add_argument("--port", type=int, default=5152)
    p.add_argument("--save", metavar="FILE", help="keep the binary records too")
    args = p.parse_args()
    if os.path.exists(args.source):
        data = open(args.source, "rb").read()
    else:
        data = fetch(args.source, args.port, args.capture)
    if args.save:
        open(args.save, "wb").write(data)
    events, stats = convert(parse(data))
    with open(args.output, "w") as f:
        json.dump(dict(traceEvents=events, displayTimeUnit="ms"), f, separators=(",", ":"))
    summary(stats)
    print("\n%s: %d trace events. Open https://ui.perfetto.dev and drop the file on it." % (args.output, len(events)))


if __name__ == "__main__":
    main()
