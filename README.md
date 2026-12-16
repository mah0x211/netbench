# netbench

netbench compares TCP server implementations under identical conditions. Every
implementation under test ("target") speaks the same small echo protocol, and
one load generator, `nbgen`, measures all of them, so differences in the
results come from the servers rather than from the clients that drive them.

- [doc/protocol.md](doc/protocol.md): the netbench protocol.
- [doc/targets.md](doc/targets.md): how to add a target, and the fairness rules
  every target follows.

## Requirements

- Linux or macOS
- A C11 compiler, GNU make 3.81 or later
- Python 3.10 or later (standard library only)
- `curl` and `tar` to fetch the pinned HdrHistogram_c sources and the targets'
  toolchains (each target fetches its own pinned toolchain, such as Go or
  Node, so no system installation is used)
- Perl 5, which OpenResty's build needs
- On Linux, `taskset` (util-linux) to pin the server and the generator to CPUs

## Usage

```sh
make setup     # fetch pinned dependencies
make build     # build the generator, the targets and their checks
make check     # check the codec, the generator and every target
make list      # list target variants available on this platform

python3 runner/netbench.py run --server-cpu 4 --gen-cpu 2,3
python3 runner/netbench.py report results/<timestamp>
```

`netbench.py run` measures every combination of target variant, mode, message
size, connection count and server worker count (`--workers`). Defaults: mode
`rr`, message sizes 64, 1024, 16384 and 65536 bytes (header included), 1, 16
and 256 connections, one worker, 2 s warmup and one run per measurement, which
ends once its throughput is precise enough (see below); add
`--modes rr,stream` to include `stream`, which uses one connection. The
generator starts at most one thread per connection and divides the connections
among its threads. The requested thread count defaults to one per CPU in
`--gen-cpu`, or one if no list is given. `--gen-threads` overrides that
default. On Linux the generator pins each thread to its own CPU when the CPU
list has at least as many CPUs as threads. With `taskset` available, the runner
requires both CPU lists when using either, keeps the lists disjoint, limits
`--gen-threads` to the number of CPUs in `--gen-cpu`, and allows no more
workers than CPUs in `--server-cpu`. See `netbench.py run --help` for the
options. Results go to `results/<timestamp>/runs.ndjson`, with the raw `nbgen`
output of each measurement next to it.

## What is measured

- **rr**: every connection keeps exactly one request outstanding, as clients
  of most request/response protocols do, and concurrency comes from the number
  of connections. It reports requests per second and the latency
  distribution. This is a closed loop: a slow response delays the next
  request, so latencies describe the server at the load it sustains, not at a
  fixed offered rate. This is the main workload.
- **stream**: one connection keeps a bounded window of pipelined requests in
  flight. It shows what a single connection can carry and is a check on the
  generator's headroom.

Targets are plain echo servers: they read at most 16 KiB at a time
(`--recv-size`) and write back every byte read before reading again, without
interpreting it, so that what differs between them is the runtime and its
network library. The generator finds the message boundaries in the replies.
[doc/targets.md](doc/targets.md) gives the exact rules.

Only responses completed inside the measurement window are counted, so rr
latencies describe the responses that arrived in the window: a slow response
still outstanding at its end is not in them. Latency is the round trip seen by
the client, from the request's write to the read that completes its response. Every
response header is checked against its request. Payloads are checked byte for
byte during a short preflight on each connection, and throughout the run with
`--validate full`.

The main measure of a server is its CPU time per message: the CPU time the
server used in the measurement window divided by the messages completed in
it, split into user and system time. It stays comparable when an
implementation changes how it waits for or submits I/O.

Over loopback the kernel does part of one side's work on the other side's CPU:
when the server sends a response, the generator's TCP receive runs on the
server's CPU, and so does waking a generator thread that sleeps waiting for it.
In the VMs we measured, a wakeup cost several microseconds, more than the
server spent on a message, and how often one happens depends on how idle the
generator is, so wakeups would inflate the cost of slower servers more. The
generator therefore busy-polls during the warmup and the measurement and never
has to be woken; `--no-busy-poll` lets it block instead. The TCP receive work
stays where the kernel puts it: the server pays for receiving its responses and
the generator for receiving its requests, which is the same kernel work for
every target at a given message size and connection count. The cost per message
is thus the server's cost over loopback, not the cost it would have with
clients on other machines. On Linux the runner starts each server inside its
own cgroup v2 and reads `cpu.stat`, which counts every thread and process of
the server with microsecond resolution. When no cgroup can be created or its
`cpu.stat` lacks the cgroup v2 counters (see `--cgroup`), it falls back to
`/proc`, which counts in clock ticks and only the server's main process. macOS
reports no server CPU time.

With more than one worker the report also shows how throughput scales: the
throughput divided by the worker count times the throughput of the same
measurement with one worker. Each worker needs a server CPU of its own, and
over loopback the generator needs roughly as many CPUs again to keep up, or
the generator's limit is measured instead (the runner marks such runs). The
reference server hands connections to its workers in turn and reports how
many bytes each read, so the report shows how unevenly a target spreads its
load. Worker scaling is measured on Linux; macOS gives no CPU pinning or
server CPU time.

Each measurement starts a fresh server and runs once. On the benchmark VM the
host moves between states lasting seconds to minutes that change the throughput
of the reference server by about 3 %, from outside the server process. So
`nbgen` treats the throughput of each 0.5 s interval (`--interval`) as one
sample, and ends the measurement once at least 15 intervals (`--samples`) give
a mean whose 95 % confidence interval (`--confidence`) is narrower than 5 % of
the mean (`--rciw`). It ends at the next interval boundary, so that the
server's CPU time covers exactly the measured window. Intervals rather than
messages are the samples because consecutive messages share the state of the
host and are not independent. Fifteen samples keep the chance of
underestimating the spread by a factor of 1.5 or more, and so of stopping too
early, below 5 %; interval throughput varied by at most 3.9 % on the VM, for
which about 10 samples reach the 5 % width. A run whose interval is still wider
after 31 s (`--max-duration`), enough for intervals that vary by 10 %, ends
anyway and is marked as not converged. A measurement thus takes about 10 s with
its warmup.

A run's confidence interval describes that run only. The states of the host
outlast a run, so runs taken one after another differed by 0.5 to 3 % in the
server's CPU time per message (0.1 to 0.6 µs at 13 to 19 µs per message) and by
0.7 to 2 % in throughput, 4 to 20 times the half-width of their own intervals,
and runs hours apart by up to 3 %. One run of each version, measured one after
the other, thus tells apart differences of about 0.5 µs per message (4 %) or
more, unless the runs of a version fall into separate levels. Smaller
differences are not what this benchmark is for.

The report gives the throughput with half the width of its run's confidence
interval, the server's CPU time per message, and round-trip latencies as the
mean, the median, the share of outliers beyond Tukey's fences, and the mean and
median without the outliers. A state of the host moves the mean latency and the
tail but barely the median or the trimmed values, so those are the ones to
compare targets by; p99 appears only among the diagnostics. The share of
outliers depends on the shape of each target's distribution: where the middle
half of the round trips lies within a microsecond, an ordinary second mode
already falls outside the fences. It compares runs of the same target, where a
higher share marks a state of the host, not one target with another. The
order of measurements is shuffled so that drift over time does not favour one
target. Runs that reached the time limit are marked.

A measurement is invalid when the generator fails, the server exits or does not
stop on `SIGTERM`, a process the server started outlives it, or a server that
reports statistics disagrees with the generator's totals. After each
measurement the runner kills whatever is left of the server, so that nothing
uses CPU during the next one, and stops if it cannot. Without a cgroup it can
find only the processes that stay in the server's process group. The generator
reads the server's CPU counters itself at the window's edges, so that the CPU
time and the messages cover the same interval. A measurement is invalid if a
counter read finishes more than 0.1 % of the window after its scheduled edge,
if any generator thread crosses either edge that late, or, on Linux, if either
CPU sample is missing or cannot be parsed. So is one in which a generator
thread waited for a CPU for more than 2 % of the window, since it fell behind
without looking busy. When a generator thread works for 90 % of the window or
more (with `--no-busy-poll`: uses 90 % of its CPU), the generator measures
itself rather than the server: such runs are invalid for subject targets, and
are kept but marked "gen-bound" for control targets, where they show the
generator's ceiling.

## Measurement conditions

Results are comparable only when they come from the same machine and the same
session, with the same generator CPUs and threads. Over loopback the server's
CPU time also includes work done on behalf of the generator, and how much
depends on how the generator runs, so keep `--gen-cpu` and `--gen-threads`
fixed across a comparison. To compare two versions of an implementation, measure both in one run
instead of comparing against stored numbers.

For results worth publishing, use a dedicated Linux machine or VM: pin the
server and the generator to different physical cores (not SMT siblings), give
the generator one core per thread (busy polling keeps each of them fully
used), fix the CPU frequency, keep other workloads off the machine, and record
the conditions. On macOS threads cannot be pinned to cores, so results there are
indicative only. All measurements run over loopback: they compare runtimes and
the kernel's TCP stack, not network capacity.

## Layout

| Path | Contents |
|---|---|
| `doc/` | protocol and target contract |
| `generator/` | `nbgen` load generator |
| `lib/` | protocol codec and readiness layer shared by the C programs |
| `runner/` | measurement runner and report |
| `targets/` | benchmark targets: `c-ref` (C reference server), `go` (Go standard library), `openresty` (OpenResty stream server), `node` (Node net with cluster) |
| `tests/` | checks run by `make check` |
| `scripts/` | dependency fetching |
