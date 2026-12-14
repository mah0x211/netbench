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
- `curl` and `tar` to fetch the pinned HdrHistogram_c sources
- On Linux, `taskset` (util-linux) to pin the server and the generator to CPUs

## Usage

```sh
make setup     # fetch pinned dependencies
make build     # build the generator, the targets and their checks
make check     # check the codec, the generator and every target
make list      # list target variants available on this platform

python3 runner/netbench.py run --server-cpu 4 --gen-cpu 2
python3 runner/netbench.py report results/<timestamp>
```

`netbench.py run` measures every combination of target variant, mode, message
size and connection count. Defaults: modes `stream` and `rr`, sizes 64, 1024,
16384 and 65536 bytes, 1, 16 and 256 connections for `rr` (`stream` uses one),
10 s warmup, 30 s measurement and 5 repetitions. See `netbench.py run --help`
for the options. Results go to `results/<timestamp>/runs.ndjson`, with the raw
`nbgen` output of each measurement next to it.

## What is measured

- **stream**: one connection keeps a bounded window of pipelined requests in
  flight. It reports throughput.
- **rr**: every connection keeps exactly one request outstanding. It reports
  requests per second and the latency distribution. This is a closed loop:
  a slow response delays the next request, so latencies describe the server at
  the load it sustains, not at a fixed offered rate.

Targets behave like request/response application servers: they read at most
16 KiB at a time (`--recv-size`), handle one message at a time and write each
response with one write call. [doc/targets.md](doc/targets.md) gives the exact
rules.

Only responses completed inside the measurement window are counted. Every
response header is checked against its request. Payloads are checked byte for
byte during a short preflight on each connection, and throughout the run with
`--validate full`.

Each measurement starts a fresh server, and the order of measurements is
shuffled in every repetition so that drift over time does not favour one
target. The report shows the median and the interquartile range of the valid
repetitions, the server's CPU time during the measurement window (Linux) and
the generator's CPU utilisation.

A measurement is invalid when the generator fails, the server exits or does not
stop on `SIGTERM`, or a server that reports statistics disagrees with the
generator's totals. When the generator itself saturates (90 % CPU or more) it
measures itself rather than the server: such runs are invalid for subject
targets, and are kept but marked "gen-bound" for control targets, where they
show the generator's ceiling.

## Measurement conditions

Results are comparable only when they come from the same machine and the same
session. To compare two versions of an implementation, measure both in one run
instead of comparing against stored numbers.

For results worth publishing, use a dedicated Linux machine or VM: pin the
server and the generator to different physical cores (not SMT siblings), fix
the CPU frequency, keep other workloads off the machine, and record the
conditions. On macOS threads cannot be pinned to cores, so results there are
indicative only. All measurements run over loopback: they compare runtimes and
the kernel's TCP stack, not network capacity.

## Layout

| Path | Contents |
|---|---|
| `doc/` | protocol and target contract |
| `generator/` | `nbgen` load generator |
| `lib/` | protocol codec and readiness layer shared by the C programs |
| `runner/` | measurement runner and report |
| `targets/` | benchmark targets; `c-ref` is the C reference server |
| `tests/` | checks run by `make check` |
| `scripts/` | dependency fetching |
