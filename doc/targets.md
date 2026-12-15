# Benchmark Target Contract

Each benchmark server lives in `targets/<name>/`. A target provides enough
configuration and scripts for the runner to build, start, check, and stop one
server implementation.

## Configuration

`targets/<name>/config.mk` defines these variables, replacing `<name>` with the
target name:

- `<name>_PLATFORMS`: supported platforms, a subset of `linux darwin`.
- `<name>_VARIANTS`: space-separated variant names.
- `<name>_ROLE`: `control` or `subject`.
- `<name>_NOTES`: free text describing deviations from the fairness rules. The
  runner includes this text in results.
- `<name>_BUILD`: build products that `make build` must create (may be
  empty).
- `<name>_DEPS`: files that `make setup` must create, usually the
  `targets/<name>/deps/.revision` stamp written by `fetch.sh` (may be empty).

The top-level Makefile includes every `config.mk`, so build rules for the
products in `<name>_BUILD` are written there as ordinary make rules; they may
delegate to a `build.sh` script. These variables are available to them:

- `NB_PLATFORM`: the current platform, `linux` or `darwin`. Variants that
  exist only on some platforms are selected with it.
- `BUILD_DIR`: the build output directory; put products under
  `$(BUILD_DIR)/targets/<name>/`.
- `NB_COMPILE`: the C compiler command with the project's flags.

Targets whose `<name>_PLATFORMS` does not include the current platform are
neither built nor run.

## Optional dependency scripts

`setup.sh`, when present, accepts exactly one subcommand:

- `check`: verify that required system dependencies are available.
- `install`: install the required system dependencies.

`fetch.sh`, when present, downloads pinned dependency revisions into
`targets/<name>/deps/`. It records the resolved revisions in
`targets/<name>/deps/.revision`, which the runner copies into the results, and
skips fetching when that file already matches the requested revisions. The
target's `config.mk` names the stamp in `<name>_DEPS` and gives the rule that
runs `fetch.sh`, so that `make setup` fetches it. The `deps/` directory is not
tracked by Git.

## Running a target

`run.sh <variant>` starts the selected variant. It must:

- listen on the host and port from `NETBENCH_HOST` and `NETBENCH_PORT`;
- use `exec` to run the server in the foreground, so the script PID becomes the
  server PID used for CPU pinning and `/proc` statistics; and
- exit within five seconds after receiving `SIGTERM`, together with every
  process it started.

The runner starts the server in a session of its own and, on Linux, inside a
cgroup of its own, so the processes it starts are counted with it and are
killed when the measurement ends. Without a cgroup (macOS, or `--cgroup none`)
only the processes that stay in the server's process group are found, and only
the main process's CPU time is counted.

The runner also sets `NETBENCH_RECV_SIZE`, described under request handling.
A target uses 16384 when it is unset.

The runner sets `NETBENCH_WORKERS` to the number of workers the target must
handle connections with, an integer from 1; a target uses 1 when it is unset.
A worker is a thread or process that runs the server's handling of
connections. A thread or process that only accepts connections and passes
them on is not a worker, and neither are a runtime's own threads, such as a
garbage collector's. How connections are spread over the workers is up to the
target and is part of what is measured. A target that cannot run the requested
number of workers exits with status 2 at startup.

The runner declares a target ready only after it connects and completes one
protocol round trip with a zero-byte payload and one with a one-byte payload. If
readiness is not established within ten seconds, the runner aborts that target.

## Request handling

Targets model a request/response application server, which reads into a
bounded buffer and answers each request before taking the next. Every target
must:

- request at most `NETBENCH_RECV_SIZE` bytes in one read call, and read a
  message larger than that with several calls;
- handle one message at a time: when the bytes already read hold another
  complete message, handle it without reading again, and read only when no
  complete message is left; and
- start each response with one write call that passes the header and the
  payload together, from one buffer or with `writev`. Call again only for what
  that call did not write: the rest after a partial write, or the whole
  response after a call that wrote nothing (`EAGAIN`, `EINTR`). Never combine
  responses to several messages in one write, and do not handle the next
  message until the current response has been written.

A call here is a call to the socket API the target uses, such as `write` in C
or `Conn.Write` in Go. A runtime may retry inside such a call; that is still
one call.

The target's own code waits for the next readiness event only after a read
or a write fails with `EAGAIN`, not after a short read or write: data may have
arrived while the earlier bytes were handled. What a runtime does inside one
call of its socket API is part of what is measured.

Every target runs the same echo loop on each connection, so that what differs
between targets is the runtime and its network library, not the application:

```
buffer: the bytes read but not yet handled
loop:
    while the buffer holds a complete message:
        send the message with one call
        move past it
    read once, at most NETBENCH_RECV_SIZE bytes, after the bytes left
    close the connection at end of file or on an error
```

The buffer has room for an unfinished message and one read after it, and the
unfinished message is moved to the front only when the space after it is too
small for the next read. Where strings cannot be changed in place, as in Lua,
the rest and the new bytes are joined instead. Where the runtime reports reads
through callbacks or an event loop, as in C and Node, the same steps run there.

## Fairness rules

Unless declared in `<name>_NOTES`, every target must:

- handle connections with exactly `NETBENCH_WORKERS` workers;
- enable `TCP_NODELAY` on accepted sockets;
- retain the default socket buffer sizes;
- use the runtime's ordinary socket API; and
- read a complete payload before echoing it, without `splice`, `sendfile`, or
  equivalent zero-copy echo shortcuts.

Every deviation from these rules must be stated in `<name>_NOTES`.

## Checking a target

`make check` starts every variant of every target through `run.sh`, waits for
readiness, runs the protocol conformance cases in `tests/conformance.py`,
confirms that the server process replaced `run.sh`, stops it with `SIGTERM`
and checks that it exits with status 0 in time, with one worker and again with
two. For `control` targets it also requires the statistics line described
below, and it checks the per-worker statistics of any target that reports
them.

## Optional statistics

Statistics are optional for non-reference targets. A target that implements
them must, when `NETBENCH_STATS=1`, print exactly one JSON line to standard
error as it exits:

```json
{"netbench_stats":1,"connections":N,"messages":N,"bytes_in":N,"bytes_out":N}
```

A target may add a `workers` key: an array with one object per worker, in
worker order, each with the connections queued for the worker, those it took
from its queue, those it closed while running, and the messages it handled:

```json
"workers":[{"enqueued":N,"dequeued":N,"closed":N,"messages":N}]
```

The array has `NETBENCH_WORKERS` entries, `enqueued` equals `dequeued` in
each, `closed` is at most `dequeued`, and the `messages` sum to the total.
A target whose workers take connections without a queue, for example from a
shared listening socket, counts each connection it accepts as both queued and
taken.

Reference servers implement these statistics, including `workers`. The runner
compares their counts with the generator counts and reports how evenly the
messages were spread over the workers.
