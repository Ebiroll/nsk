# The event trace

NSK's kernel can record what it does: which thread runs on which CPU, every message, every interrupt, and every wait for the kernel lock. It is the small equivalent of QNX's instrumented kernel and System Profiler. There are four ways to look at the records:

- `trace run <program>` starts a program and records only it and what works for it, from its first instruction to its end;
- `trace live` on the board draws the last moments in the terminal, again and again;
- `trace trigger` and `trace snap` freeze the moment around a chosen event and draw it;
- `tools/nsktrace.py` on a PC writes a file for [Perfetto](https://ui.perfetto.dev).

## Turning it on

The trace is compiled into every kernel unless it is built with `TRACE=0`, and it costs one test of a flag for each event while it is off. Nothing is recorded until a command starts it:

| To | Type |
|---|---|
| record one program, from its start | `trace run net_run --container /sd/detect.tflite --use_npu` |
| record everything from now on | `trace start` |
| record and watch | `trace live` (starts it if it is off) |
| stop | `trace stop` |
| see whether it runs | `trace status` |
| let a PC fetch the records | `runio /proc/boot/trace serve` (the ROCK 5B's init script does) |

## One program: `trace run`

```
trace run net_run --container /sd/detect.tflite --use_npu
```

starts the program as the shell would, with the kernel recording

- everything the program's threads do, and the programs it starts;
- a server's thread from the moment it takes a message of the program until it replies (without the server's own kernel calls: a driver that polls its hardware makes thousands);
- every device interrupt (number 32 and up), wherever it lands;
- which thread takes a CPU away from one of these.

Nothing else: no other program fills the rings. Recording stops when the program ends. The rings keep the beginning if one of them fills first (`--tail`: the end; `--alone`: no servers).

Then it draws a row for each thread, time from left to right:

![trace run net_run](img/trace-run.png)

Green: the thread runs. Orange: it waits for a CPU. Blue: it waits for a server. Grey: it waits for a message. White marks: a message sent; yellow: an interrupt. The names and each thread's share of a CPU stand in front of the rows; `*` marks the program itself. Above: `net_run` waits (blue) while `devb-sdmmc` reads the model from the card (green), then runs the model, and `devrocket`, the NPU's driver, wakes for each task.

To look closer, ask for a part of it; the records stay until the next start:

```
trace view --from 1430 --ms 30       30 ms, from 1430 ms after the beginning
trace view --cpus                    a row for each CPU instead
trace list 40                        the last 40 records as text
```

On the PC, `tools/nsktrace.py 192.168.1.142 -o netrun.json` fetches the same records for Perfetto.

### Checking it against the program

`net_run` reports what it measured itself; the trace of the same run must agree. One run on the ROCK 5B:

| | `net_run` says | the trace says |
|---|---|---|
| NPU tasks | 48 (core 0: 38, core 1: 7, core 2: 3) | interrupt 142: 38, 143: 7, 144: 3 |
| one inference | 261 ms | `net_run` runs 369 ms in all (loading, preparing and the inference) |
| the whole run | | 1702 ms, of which 1332 ms waiting for servers: reading 4 MiB from the card |

Interrupts 142, 143 and 144 are the NPU's three cores.

## Quick start

On the board (the ROCK 5B's init script starts `trace serve`; elsewhere type `runio /proc/boot/trace serve`):

```
trace live                       a moving picture, 200 ms wide; a key stops it
trace list 20                    the newest 20 records as text
```

On the PC:

```
tools/nsktrace.py 192.168.1.142 --capture 2000 -o trace.json
```

This records for two seconds, fetches the records, prints a summary and writes `trace.json`. Open https://ui.perfetto.dev and drop the file on it. The file is read by the page in your browser; it is not uploaded.

![The net_run trace in Perfetto](img/trace-perfetto.png)

The same, closer (Ctrl and the mouse wheel, or the keys W and S):

![Closer](img/trace-perfetto-zoom.png)

## What is recorded

Each CPU has a ring of 65536 records of 32 bytes (`TRACE_ENTRIES` in [src/trace.c](../src/trace.c): 2 MiB a CPU). The newest records overwrite the oldest. A record holds the timer's counter, the event, the CPU, the thread (pid, tid, priority) and three numbers. The events are in [include/nsktrace.h](../include/nsktrace.h):

| Event | Name in `trace` | When | The numbers |
|---|---|---|---|
| `TRACE_THREAD_READY` | `ready` | a thread becomes ready | the thread that woke it; 0 queued, 1 handed the CPU, 2 preempted |
| `TRACE_THREAD_RUNNING` | `running` | a thread gets the CPU | the thread before it on this CPU, and its pid |
| `TRACE_THREAD_BLOCKED` | `blocked` | a thread stops running | its new state |
| `TRACE_MSG_SEND` | `send` | `MsgSend` | channel, bytes, the server's pid |
| `TRACE_MSG_RECEIVE` | `receive` | the message reaches a server thread | client thread, client pid, channel |
| `TRACE_MSG_REPLY` | `reply` | `MsgReply` | client thread, client pid |
| `TRACE_MSG_PULSE` | `pulse` | a pulse is queued | channel, code, value |
| `TRACE_IRQ_ENTER`, `TRACE_IRQ_EXIT` | `irq`, `irqexit` | an interrupt | its number |
| `TRACE_MUTEX_LOCK` | `mutex` | a thread has to wait for a mutex | the mutex, its owner, the owner's priority |
| `TRACE_PRIORITY_CHANGE` | `prio` | a thread's priority changes (also by inheritance) | old, new |
| `TRACE_KERNEL_LOCK`, `TRACE_KERNEL_UNLOCK` | `klock`, `kunlock` | a CPU enters and leaves the kernel | timer counts it waited for the lock; why (0 interrupt, 1 + n kernel call n, 0xffff fault) |
| `TRACE_USER` | `user` | a program calls `trace_logi(code, d1, d2)` | the code (0-1023), d1, d2 |
| `TRACE_USER_STRING` | `userstr` | a program calls `trace_logs()` or `trace_logf()` | the code, and 8 bytes of the text a record (up to 96 bytes) |

Records are written under the kernel lock, so the rings need no lock of their own. On the ROCK 5B the tracing costs nothing that can be measured: `skeleton` takes 525 ms a picture with it and 526 ms without.

## The `trace` command

```
trace run [--alone] [--tail] [--io] [--wait <s>] <program> [<arguments>]
trace view [--from <ms>] [--ms <n>] [--cpus] [<program>]
trace start [<event> ...]      start recording (all events, or only those named)
trace stop
trace status
trace live [--ms <n>] [--frames <n>] [--cols <n>] [<program>]
trace trigger <event> [<value> | '>=<value>'] [--after <n>]
trace snap [--ms <n>] [--wait <seconds>] [--text]
trace list [<n>]
trace dump <file>
trace serve [<port>]
```

`trace live` and `trace snap` need a terminal with the kitty graphics protocol (kitty, Ghostty, WezTerm). The picture has a row for each CPU, time from left to right:

- the wide band: the thread that ran, a colour for each thread, dark for idle;
- marks above it: interrupts;
- the thin band below it: red while the CPU held the kernel lock, magenta while it waited for it.

Under the picture stand the threads that ran most, with their share of the time and how often they were switched in.

The whole machine is a lot to look at. To see less:

- `trace live net_run` shows a row for each thread of that program and of the servers it sends to, as `trace run` does;
- `trace live --ms 20` shows the last 20 ms instead of 200;
- `trace stop`, then `trace view --from <ms> --ms <n>` looks at any part of what was recorded, as closely as wanted. (The terminal is shared with the shell, which reads it by the line, so there are no keys to zoom with while the picture moves.)

### A snapshot around an event

`trace trigger` tells the kernel to stop recording some records after an event (2000 unless `--after` says otherwise). What stays in the rings is the time before and just after it. `trace snap` waits for that and draws it, the trigger as a white line; `tools/nsktrace.py <board> -o snap.json` without `--capture` fetches the same records for Perfetto, with the trigger marked.

```
trace trigger irq 142          the NPU's interrupt
trace snap --ms 5

trace trigger klock '>=2400'   a CPU waited 100 us or more for the kernel lock (24 MHz counter)
trace trigger prio             any priority change
trace start                    record again
```

With a value, the trigger fires only when the event's first number is that value, or at least that value with `>=`.

## The file for Perfetto

`tools/nsktrace.py` takes the board's address or a file from `trace dump`:

```
tools/nsktrace.py 192.168.1.142 --capture 2000 -o trace.json
tools/nsktrace.py 192.168.1.142 -o snapshot.json        what the rings hold now
tools/nsktrace.py trace.bin -o trace.json                a file written by "trace dump"
```

`--save <file>` keeps the binary records too. The output is in the Chrome Trace Event format and has

- a track for each CPU with the thread that ran, and one below it with the time in the kernel: each kernel call and interrupt, and before it the wait for the kernel lock when another CPU held it;
- a track for each thread with its states: running (and on which CPU), ready, blocked (and on what);
- an arrow for each message: from the `MsgSend` to the server thread that receives it, and from the `MsgReply` back;
- marks for pulses, priority changes, mutex waits, user events and the trigger.

The rings fill at different speeds, so they reach back to different times. The tool uses only the time that all of them cover.

The summary it prints names what stands out:

| Question | Where to look |
|---|---|
| Priority inversion | "Mutex waits", with a "priority inversion?" line where the owner has the lower priority; `prio` marks show the inheritance |
| IPC latency | "Messages": from `MsgSend` to the server having it, mean and longest |
| Needless context switches | context switches a second in the first line, "ran n times" for each thread; short slices on the CPU tracks |
| CPU migration | "Threads that moved between CPUs most", and "moved to another CPU n times" for each thread |
| Interrupt storms | "Interrupts": each number with its count and rate |
| Kernel lock contention | "Kernel lock": how much it was held and the longest waits for it; magenta in the pictures |
| Driver scheduling delay | "Longest waits for a CPU while ready (scheduling delay)"; from an `irq` mark to the driver thread's `running` |

## What the first traces showed (ROCK 5B, `skeleton` running)

- Threads move between the four CPUs a lot: the scheduler has no affinity.
- The reschedule interrupt (SGI 1) comes about 8500 times a second, more often than the timer.
- Waits for the kernel lock stay at 9 µs or less.
- From the NPU's interrupt (142) to `devrocket` running: about 2 µs.

## Building without it

```
make BOARD=rock5b TRACE=0
```

builds into `build/rock5b-notrace`. The `TRACE()` hooks in [src/kernel.c](../src/kernel.c) compile to nothing, the rings are not there, and the kernel call returns `ENOSYS`, which `trace` reports.

## For programs

Marks of your own, at the places you choose, use QNX's calls from `<sys/trace.h>`, so the same code builds on QNX:

```c
#include <sys/trace.h>

trace_logi(2, frame, budget_us);          /* an event code (0-1023) and two values */
trace_logs(1, "decoder start");           /* a code and a text */
trace_logf(3, "queue %d full", q);        /* a code and a formatted text */
```

`trace_nlogf()`, `trace_vnlogf()`, `trace_logb()` and `TraceEvent()` with `_NTO_TRACE_INSERTSUSEREVENT` or `_NTO_TRACE_INSERTUSRSTREVENT` are there as well. Each call is one kernel call; when tracing is off it records nothing and returns at once. On the Pi 4 two calls in a row are 2 µs apart. A text is kept up to 96 bytes, 8 bytes to a record; `trace list` and `tools/nsktrace.py` join the parts again, and Perfetto shows each event as a mark on the thread's track with its code, values or text.

`trace trigger user <code>` stops the trace at an event with that code, of either kind, which catches a rare moment that the program itself recognises:

```
nsk# trace start
nsk# trace trigger user 3 --after 1000
nsk# trace run tracemark          (or anything that calls trace_logi(3, ...))
nsk# trace list
```

[user/hello_tracemark.c](../user/hello_tracemark.c) times reads from a USB disk (or the SD card) and a 1 ms sleep, and [user/tracemark.c](../user/tracemark.c) is a smaller example: `trace run tracemark` and `trace list` show the rounds it times. Differences from QNX: the event class is always `_NTO_TRACE_USER`, and `TraceEvent()` has only the two user insert modes. `nsk_trace_user(code, a, b)` in `nsktrace.h` is the same as `trace_logi()`.

The other operations (`NSK_TRACE_STATUS`, `START`, `STOP`, `READ`, `TRIGGER`) are what [user/trace.c](../user/trace.c) uses; a file from `trace dump` starts with the text `NSKTRACE` and a `struct nsk_trace_status`, then the records of each CPU.

## Limits

- One kernel lock means one trace order: records of different CPUs are ordered by the counter, which all cores share.
- The names of threads that have ended are kept (256 of them) from the start of a recording.
- A record is lost only by being overwritten. At 100 000 events a second on a CPU its ring holds about 0.6 s.
- `trace serve` hands the records to anyone who connects to port 5152.
- Time spent in user mode by interrupt handlers of drivers is ordinary thread time: look at the driver's thread track.
