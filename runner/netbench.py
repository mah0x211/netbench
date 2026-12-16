#!/usr/bin/env python3
"""Run netbench measurements and render reports.

  netbench.py list
  netbench.py run [options]      measure targets, write results/<stamp>/
  netbench.py report DIR         print a Markdown summary of a results dir

Each measurement ("cell") starts a fresh server through its run.sh, waits for
readiness, runs nbgen once, then stops the server. nbgen ends a measurement
once its interval throughputs give a precise enough mean, so one run per cell
is the default. Repeated cells are shuffled per repetition so that drift does
not favour one target.
Python only orchestrates; nothing here is on the timed path.
"""
import argparse
import datetime
import json
import os
import platform
import random
import shutil
import signal
import socket
import statistics
import subprocess
import sys
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tests'))
import conformance  # noqa: E402

NBGEN = os.path.join(ROOT, 'build', 'generator', 'nbgen')
SCHEMA = 4
READY_TIMEOUT = 10.0
STOP_TIMEOUT = 5.0
GEN_SATURATION = 0.90
# A generator thread may wait for a CPU at most this share of the window.
GEN_WAIT_LIMIT = 0.02
# Counter reads and worker crossings may finish at most this share
# of the window after each edge.
BOUNDARY_LAG_LIMIT = 0.001
CGROUP_ROOT = '/sys/fs/cgroup'
# conformance.wait_ready() exchanges two messages (0 and 1 byte payloads).
READY_BYTES = 2 * 16 + 1
# The largest read a target may be asked to make, one largest message.
MAX_RECV_SIZE = 65536


# ---------------------------------------------------------------- targets

def list_variants():
    """Return [(target, variant, role)] for this platform, from the Makefile."""
    out = subprocess.run(['make', '-s', '--no-print-directory', 'list'],
                         cwd=ROOT, capture_output=True, text=True, check=True)
    result = []
    for line in out.stdout.split():
        target, variant, role = line.split(':')
        result.append((target, variant, role))
    return result


def target_notes():
    """Return {target: notes} from the Makefile (<name>_NOTES)."""
    out = subprocess.run(['make', '-s', '--no-print-directory', 'notes'],
                         cwd=ROOT, capture_output=True, text=True, check=True)
    notes = {}
    for line in out.stdout.splitlines():
        target, _, text = line.partition('\t')
        notes[target] = text.strip()
    return notes


# ------------------------------------------------------------ environment

def read_first(path):
    try:
        with open(path) as f:
            return f.read().strip()
    except OSError:
        return None


def cpu_model():
    if sys.platform.startswith('linux'):
        for line in (read_first('/proc/cpuinfo') or '').splitlines():
            if line.startswith('model name'):
                return line.split(':', 1)[1].strip()
        return None
    out = subprocess.run(['sysctl', '-n', 'machdep.cpu.brand_string'],
                         capture_output=True, text=True)
    return out.stdout.strip() or None


def git_revision(path):
    rev = subprocess.run(['git', '-C', path, 'rev-parse', 'HEAD'],
                         capture_output=True, text=True)
    dirty = subprocess.run(['git', '-C', path, 'status', '--porcelain',
                            '--untracked-files=no'],
                           capture_output=True, text=True)
    if rev.returncode != 0:
        return None
    return {'commit': rev.stdout.strip(), 'dirty': bool(dirty.stdout.strip())}


def environment(args):
    uname = platform.uname()
    env = {
        'type': 'environment',
        'schema': SCHEMA,
        'start_time': datetime.datetime.now(datetime.timezone.utc)
        .isoformat(timespec='seconds'),
        'host': {'sysname': uname.system, 'release': uname.release,
                 'version': uname.version, 'machine': uname.machine},
        'cpu_model': cpu_model(),
        'cpu_count': os.cpu_count(),
        'loadavg': list(os.getloadavg()),
        'python': platform.python_version(),
        'netbench': git_revision(ROOT),
        'pinning': pinning_available(),
        'args': vars(args),
    }
    if sys.platform.startswith('linux'):
        env['cpufreq'] = {
            'driver': read_first(
                '/sys/devices/system/cpu/cpu0/cpufreq/scaling_driver'),
            'governor': read_first(
                '/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor'),
        }
    return env


# ---------------------------------------------------------------- process

def pinning_available():
    return sys.platform.startswith('linux') and shutil.which('taskset') \
        is not None


def pinned(cmd, cpus):
    """Run cmd on the given CPU list (a comma-separated string) on Linux."""
    if cpus is None or not pinning_available():
        return cmd
    return ['taskset', '-c', cpus] + cmd


def parse_proc_stat(text):
    """User and system CPU seconds from the text of /proc/<pid>/stat.

    These are counted in clock ticks (usually 10 ms), so over a window of a
    few seconds they are coarse."""
    try:
        fields = text.rsplit(')', 1)[1].split()
        tick = os.sysconf('SC_CLK_TCK')
        user = int(fields[11]) / tick
        system = int(fields[12]) / tick
    except (IndexError, ValueError):
        return None
    return {'user_s': user, 'sys_s': system, 'total_s': user + system}


def parse_cgroup_stat(text):
    """User, system and total CPU seconds from a cgroup v2 cpu.stat.

    usage_usec is the scheduler's runtime, kept in nanoseconds and exported in
    microseconds. The kernel splits it into user and system time in the
    proportion of its tick samples, so the split is approximate while the
    total is exact."""
    try:
        values = dict(line.split() for line in text.splitlines()
                      if line.strip())
        return {'user_s': int(values['user_usec']) / 1e6,
                'sys_s': int(values['system_usec']) / 1e6,
                'total_s': int(values['usage_usec']) / 1e6}
    except (KeyError, ValueError):
        return None


def cgroup_cpu_ok(path):
    stat = read_first(os.path.join(path, 'cpu.stat'))
    return parse_cgroup_stat(stat or '') is not None


def own_cgroup():
    """The cgroup v2 directory of this process, or None."""
    try:
        with open('/proc/self/cgroup') as f:
            for line in f:
                if line.startswith('0::'):
                    path = os.path.join(CGROUP_ROOT,
                                        line[3:].strip().lstrip('/'))
                    if os.path.exists(os.path.join(path, 'cgroup.procs')):
                        return path
    except OSError:
        pass
    return None


def cgroup_parent(choice):
    """Resolve --cgroup into a directory to create server cgroups in.

    'auto' uses this process's own cgroup when it can create a child there,
    and returns None otherwise; 'none' disables cgroups; any other value must
    be a writable cgroup v2 directory."""
    if choice == 'none' or not sys.platform.startswith('linux'):
        return None
    path = own_cgroup() if choice == 'auto' else choice
    if path is None:
        return None
    probe = os.path.join(path, 'netbench-probe-%d' % os.getpid())
    try:
        os.mkdir(probe)
        os.rmdir(probe)
    except OSError as e:
        if choice != 'auto':
            raise SystemExit('cannot create a cgroup in %s: %s' % (path, e))
        return None
    return path


def make_cgroup(parent, index):
    """Create an empty cgroup for one server, or return None."""
    if parent is None:
        return None
    path = os.path.join(parent, 'netbench-%d-%d' % (os.getpid(), index))
    try:
        os.mkdir(path)
    except OSError:
        return None
    return path


def start_server(cmd, env, cgroup):
    """Start the server in a session of its own.

    With a cgroup, the child joins it before it executes the server, so that
    every process the server starts, even before it is ready, is counted and
    can be stopped with it. Returns the process and the cgroup it joined,
    which is None when joining failed."""
    def join():
        fd = os.open(os.path.join(cgroup, 'cgroup.procs'), os.O_WRONLY)
        try:
            os.write(fd, b'0')
        finally:
            os.close(fd)

    def spawn(preexec):
        return subprocess.Popen(cmd, env=env, cwd=ROOT,
                                stdout=subprocess.DEVNULL,
                                stderr=subprocess.PIPE, text=True,
                                start_new_session=True, preexec_fn=preexec)

    if cgroup is not None:
        try:
            return spawn(join), cgroup
        except subprocess.SubprocessError:
            remove_cgroup(cgroup)
        except OSError:
            # The server could not be executed; the child that joined has
            # already exited, so the cgroup is empty.
            remove_cgroup(cgroup)
            raise
    return spawn(None), None


class StderrReader(threading.Thread):
    """Collect the server's stderr while it runs, so that the server never
    blocks on a full pipe and its last lines can be read even when a process
    it started keeps the pipe open."""

    def __init__(self, stream):
        super().__init__(daemon=True)
        self.stream = stream
        self.lines = []

    def run(self):
        try:
            for line in self.stream:
                self.lines.append(line)
        except (OSError, ValueError):
            pass

    def text(self):
        return ''.join(self.lines)


def exit_status(server):
    """The exit status of the server's main process, or None while it runs.

    The process is not reaped, so its pid, which is also the id of its
    session and process group, cannot be reused until kill_server() has
    signalled everything the server started."""
    try:
        info = os.waitid(os.P_PID, server.pid,
                         os.WEXITED | os.WNOHANG | os.WNOWAIT)
    except ChildProcessError:
        return server.returncode if server.returncode is not None else -1
    if info is None:
        return None
    if info.si_code == os.CLD_EXITED:
        return info.si_status
    return -info.si_status


def zombie(pid):
    """Whether pid has exited and waits to be reaped (Linux only)."""
    stat = read_first('/proc/%d/stat' % pid)
    if stat is None:
        return True
    return stat[stat.rfind(')') + 2:].startswith('Z')


def live_members(server, cgroup):
    """The processes of the server that are still running.

    With a cgroup these are its members; without one, the members of the
    server's process group, which a process can leave. Exited processes that
    wait to be reaped, the server's own main process among them, do not
    count."""
    if cgroup is not None:
        return [pid for pid in cgroup_pids(cgroup) if not zombie(pid)]
    try:
        out = subprocess.run(['ps', '-A', '-o', 'pid=,pgid=,stat='],
                             capture_output=True, text=True,
                             check=True).stdout
    except (OSError, subprocess.CalledProcessError):
        return []
    pids = []
    for line in out.splitlines():
        fields = line.split()
        if (len(fields) >= 3 and fields[1] == str(server.pid)
                and not fields[2].startswith('Z')):
            pids.append(int(fields[0]))
    return pids


def cgroup_pids(path):
    try:
        with open(os.path.join(path, 'cgroup.procs')) as f:
            return [int(x) for x in f.read().split()]
    except (OSError, ValueError):
        return []


def write_control(path, value):
    with open(path, 'w') as f:
        f.write(value)


def kill_cgroup(path):
    """Kill every member of a cgroup. Returns False if the cgroup refused."""
    try:
        write_control(os.path.join(path, 'cgroup.kill'), '1')
        return True
    except FileNotFoundError:
        pass
    except OSError:
        return False
    # cgroup.kill needs Linux 5.14. Freeze the cgroup first where possible,
    # so that no member can exit and have its pid reused between reading
    # the members and signalling them.
    freeze = os.path.join(path, 'cgroup.freeze')
    try:
        write_control(freeze, '1')
    except OSError:
        freeze = None
    for pid in cgroup_pids(path):
        try:
            os.kill(pid, signal.SIGKILL)
        except (ProcessLookupError, PermissionError):
            # The caller checks what is left running.
            pass
    if freeze is not None:
        try:
            write_control(freeze, '0')
        except OSError:
            pass
    return True


def remove_cgroup(path, timeout=1.0):
    deadline = time.monotonic() + timeout
    while True:
        try:
            os.rmdir(path)
            return True
        except FileNotFoundError:
            return True
        except OSError:
            # Killed processes take a moment to leave the cgroup.
            if time.monotonic() >= deadline:
                return False
            time.sleep(0.01)


def wait_for(condition, deadline):
    while not condition():
        if time.monotonic() >= deadline:
            return False
        time.sleep(0.01)
    return True


def kill_server(server, cgroup):
    """Kill every process the server started, reap the server and remove
    its cgroup. Returns False when something may still be running."""
    if cgroup is None:
        # The server is not reaped yet, so its pid still names only the
        # group it leads. Whether the signal worked is judged by what is
        # left running: macOS refuses with EPERM to signal a group in which
        # only exited processes remain.
        try:
            os.killpg(server.pid, signal.SIGKILL)
        except (ProcessLookupError, PermissionError):
            pass
        killed = wait_for(lambda: not live_members(server, None),
                          time.monotonic() + 1.0)
        server.wait()
        return killed
    killed = kill_cgroup(cgroup)
    killed = wait_for(lambda: not live_members(server, cgroup),
                      time.monotonic() + 1.0) and killed
    server.wait()
    return remove_cgroup(cgroup) and killed


def proc_peak_rss_kib(pid):
    for line in (read_first('/proc/%d/status' % pid) or '').splitlines():
        if line.startswith('VmHWM:'):
            return int(line.split()[1])
    return None


def free_port(host):
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind((host, 0))
        return s.getsockname()[1]


def parse_stats(stderr):
    for line in reversed(stderr.splitlines()):
        line = line.strip()
        if line.startswith('{'):
            try:
                obj = json.loads(line)
            except ValueError:
                continue
            if obj.get('netbench_stats') == 1:
                return obj
    return None


def worker_stats_error(stats, workers):
    entries = stats['workers']
    if not isinstance(entries, list) or len(entries) != workers:
        return 'expected an array of %d workers' % workers
    for index, entry in enumerate(entries):
        if not isinstance(entry, dict):
            return 'workers[%d] is not an object' % index
        for key in ('enqueued', 'dequeued', 'closed', 'bytes_in'):
            value = entry.get(key)
            if type(value) is not int or value < 0:
                return 'workers[%d].%s must be a non-negative integer' % (
                    index, key)
        if entry['enqueued'] != entry['dequeued']:
            return 'workers[%d] enqueued and dequeued counts differ' % index
        if entry['closed'] > entry['dequeued']:
            return 'workers[%d] closed more than it dequeued' % index
    bytes_in = stats.get('bytes_in')
    if (type(bytes_in) is not int or
            sum(entry['bytes_in'] for entry in entries) != bytes_in):
        return 'worker byte counts do not sum to the total'
    return None


# ------------------------------------------------------------------- cell

def generator_utilization(summary, busy_poll=False):
    """Share of the window used by the busiest generator thread.

    A busy-polling thread uses all of its CPU, so work time shows how close
    it is to its limit. For a blocking thread, CPU time includes work done
    inside the event wait."""
    duration = summary.get('duration_s')
    if not duration:
        return None
    per_thread = summary.get('thread_busy_s') if busy_poll else None
    per_thread = per_thread or summary.get('thread_cpu_s')
    if per_thread:
        busy = max(per_thread)
    else:
        cpu = summary.get('cpu') or {}
        busy = cpu.get('user_s', 0) + cpu.get('sys_s', 0)
    return busy / duration


def cpu_delta(before, after):
    if before is None or after is None:
        return None
    return {k: round(after[k] - before[k], 6) for k in before}


def histogram_quantile(histogram, count, fraction):
    """The smallest recorded value with at least fraction of count at or
    below it. histogram is [[value, count], ...] in ascending value order."""
    seen = 0
    for value, n in histogram:
        seen += n
        if seen >= fraction * count:
            return value
    return histogram[-1][0]


def robust_latency(histogram):
    """Round-trip latency statistics that a passing state of the host barely
    moves: Tukey's fences (1.5 interquartile ranges beyond the quartiles)
    mark outliers, and the mean and median are also given without them.
    Values are in nanoseconds; None without a histogram (stream mode)."""
    if not histogram:
        return None
    count = sum(n for _, n in histogram)
    q1 = histogram_quantile(histogram, count, 0.25)
    q3 = histogram_quantile(histogram, count, 0.75)
    low = q1 - 1.5 * (q3 - q1)
    high = q3 + 1.5 * (q3 - q1)
    kept = [(v, n) for v, n in histogram if low <= v <= high]
    kept_count = sum(n for _, n in kept)
    return {
        'count': count,
        'mean_ns': sum(v * n for v, n in histogram) / count,
        'median_ns': histogram_quantile(histogram, count, 0.5),
        'outlier_share': (count - kept_count) / count,
        'fences_ns': [low, high],
        'trimmed_mean_ns': sum(v * n for v, n in kept) / kept_count,
        'trimmed_median_ns': histogram_quantile(kept, kept_count, 0.5),
    }


def run_cell(cell, args, outdir, index):
    target, variant, role, mode, size, conns, workers, rep = cell
    host = args.host
    port = free_port(host)
    env = dict(os.environ, NETBENCH_HOST=host, NETBENCH_PORT=str(port),
               NETBENCH_STATS='1', NETBENCH_RECV_SIZE=str(args.recv_size),
               NETBENCH_WORKERS=str(workers))
    run_sh = os.path.join(ROOT, 'targets', target, 'run.sh')
    record = {
        'type': 'cell', 'schema': SCHEMA, 'index': index, 'repeat': rep,
        'target': target, 'variant': variant, 'role': role, 'mode': mode,
        'size': size, 'conns': conns, 'workers': workers,
        'recv_size': args.recv_size,
        'server_cpu': args.server_cpu, 'gen_cpu': args.gen_cpu,
        'gen_threads': args.gen_threads, 'gen_threads_effective': None,
        'gen_busy_poll': not args.no_busy_poll,
        'valid': False, 'invalid_reasons': [],
    }
    cgroup = make_cgroup(args.cgroup_parent, index)
    # A cgroup v1 directory can be created and joined, but lacks the cgroup
    # v2 counters that the CPU time is read from.
    if cgroup is not None and not cgroup_cpu_ok(cgroup):
        remove_cgroup(cgroup)
        cgroup = None
    server, cgroup = start_server(pinned([run_sh, variant], args.server_cpu),
                                  env, cgroup)
    stderr = StderrReader(server.stderr)
    stderr.start()
    # nbgen reads the server's CPU counters itself at the window's edges, so
    # that the CPU time and the messages cover the same interval.
    if cgroup is not None:
        record['cpu_source'] = 'cgroup'
        cpu_file = os.path.join(cgroup, 'cpu.stat')
        parse_cpu = parse_cgroup_stat
    elif sys.platform.startswith('linux'):
        record['cpu_source'] = 'proc'
        cpu_file = '/proc/%d/stat' % server.pid
        parse_cpu = parse_proc_stat
    else:
        record['cpu_source'] = None
        cpu_file = None
        parse_cpu = None
    gen_path = os.path.join(outdir, 'cell-%04d.ndjson' % index)
    try:
        if not conformance.wait_ready(host, port, READY_TIMEOUT):
            record['invalid_reasons'].append('not_ready')
            return record

        cmd = [NBGEN, '--host', host, '--port', str(port), '--mode', mode,
               '--size', str(size), '--conns', str(conns),
               '--warmup', str(args.warmup),
               '--duration', str(args.max_duration),
               '--interval', str(args.interval), '--rciw', str(args.rciw),
               '--confidence', str(args.confidence),
               '--samples', str(args.samples),
               '--validate', args.validate, '--threads', str(args.gen_threads),
               '--label', '%s:%s' % (target, variant)]
        if args.no_busy_poll:
            cmd.append('--no-busy-poll')
        if cpu_file is not None:
            cmd += ['--cpu-file', cpu_file]
        samples = {}
        phase_timings = []
        metadata = None
        summary = None
        error = None
        with open(gen_path, 'w') as out:
            gen = subprocess.Popen(pinned(cmd, args.gen_cpu), cwd=ROOT,
                                   stdout=subprocess.PIPE, text=True)
            for line in gen.stdout:
                out.write(line)
                obj = json.loads(line)
                kind = obj.get('type')
                if kind == 'phase':
                    phase_timings.append((obj.get('lag_s'),
                                          obj.get('read_s')))
                    if 'cpu_file' in obj:
                        samples[obj['phase']] = parse_cpu(obj['cpu_file'])
                elif kind == 'metadata':
                    metadata = obj
                elif kind == 'summary':
                    summary = obj
                elif kind == 'error':
                    error = obj
            gen.wait()

        record['generator_exit'] = gen.returncode
        record['gen_threads_effective'] = (metadata or {}).get('threads')
        if gen.returncode != 0 or summary is None:
            record['invalid_reasons'].append('generator_failed')
            record['generator_error'] = error
            return record
        record['summary'] = summary
        record['latency_robust'] = robust_latency(summary.get('histogram'))

        record['server_cpu_measure'] = cpu_delta(
            samples.get('measure_start'), samples.get('measure_end'))
        if (sys.platform.startswith('linux')
                and record['server_cpu_measure'] is None):
            record['invalid_reasons'].append('cpu_missing')
        record['server_peak_rss_kib'] = proc_peak_rss_kib(server.pid)
        record['worker_cpus'] = (metadata or {}).get('worker_cpus')
        record['connection_messages'] = summary.get('connection_messages')

        # Keep each edge's lag and read time together when checking its deadline.
        record['boundary_lag_s'] = max(
            (lag for lag, _ in phase_timings if lag is not None), default=None)
        record['boundary_read_s'] = max(
            (read for _, read in phase_timings if read is not None), default=None)
        generator_lag = max(summary.get('thread_lag_s') or [], default=None)
        record['generator_lag_s'] = generator_lag
        lag_limit = BOUNDARY_LAG_LIMIT * summary['duration_s']
        if any((lag or 0) + (read or 0) > lag_limit
               for lag, read in phase_timings) or (
                generator_lag is not None and generator_lag > lag_limit):
            record['invalid_reasons'].append('boundary_late')

        utilization = generator_utilization(
            summary, (metadata or {}).get('busy_poll') is True)
        record['generator_utilization'] = \
            None if utilization is None else round(utilization, 3)
        # A saturated generator measures itself, not the server. For a
        # subject that invalidates the run; for a control target the values
        # are kept and marked, because they show the generator's ceiling.
        record['generator_bound'] = (utilization or 0) >= GEN_SATURATION
        if record['generator_bound'] and role != 'control':
            record['invalid_reasons'].append('generator_saturated')
        # A generator thread that waits for a CPU falls behind without
        # looking busy, whatever the target.
        waits = summary.get('thread_wait_s')
        record['generator_wait_s'] = max(waits) if waits else None
        if waits and max(waits) > GEN_WAIT_LIMIT * summary['duration_s']:
            record['invalid_reasons'].append('generator_contended')

        if exit_status(server) is not None:
            record['invalid_reasons'].append('server_exited')
            return record
        # The server and every process it started get one deadline.
        deadline = time.monotonic() + STOP_TIMEOUT
        os.kill(server.pid, signal.SIGTERM)
        if not wait_for(lambda: exit_status(server) is not None, deadline):
            record['invalid_reasons'].append('server_stop_timeout')
            return record
        if exit_status(server) != 0:
            record['invalid_reasons'].append('server_exit_status')
        # A worker that outlives the server would use CPU in later runs.
        if not wait_for(lambda: not live_members(server, cgroup), deadline):
            record['invalid_reasons'].append('server_left_processes')
        stderr.join(max(0.0, deadline - time.monotonic()))
        stats = parse_stats(stderr.text())
        record['server_stats'] = stats
        if stats is not None:
            totals = summary.get('totals') or {}
            expect = {
                'bytes_in': totals.get('bytes_out', -1) + READY_BYTES,
                'bytes_out': totals.get('bytes_in', -1) + READY_BYTES,
            }
            mismatch = {k: (stats.get(k), v) for k, v in expect.items()
                        if stats.get(k) != v}
            if mismatch:
                record['invalid_reasons'].append('stats_mismatch')
                record['stats_mismatch'] = mismatch
            if 'workers' in stats:
                record['server_workers'] = stats['workers']
                if worker_stats_error(stats, workers) is not None:
                    record['invalid_reasons'].append('workers_stats_mismatch')
        elif role == 'control':
            record['invalid_reasons'].append('stats_missing')
        record['valid'] = not record['invalid_reasons']
        return record
    finally:
        if not kill_server(server, cgroup):
            record['invalid_reasons'].append('server_not_killed')
            record['valid'] = False


def build_cells(variants, args):
    cells = []
    for target, variant, role in variants:
        for mode in args.modes:
            for size in args.sizes:
                for conns in (args.conns if mode == 'rr' else [1]):
                    cells.extend(
                        (target, variant, role, mode, size, conns, workers)
                        for workers in args.workers)
    return cells


def cmd_run(args):
    variants = list_variants()
    if args.targets:
        wanted = set(args.targets)
        variants = [v for v in variants
                    if v[0] in wanted or '%s:%s' % v[:2] in wanted]
    if not variants:
        print('no target variants selected', file=sys.stderr)
        return 2
    if not os.access(NBGEN, os.X_OK):
        print('nbgen is not built; run make build', file=sys.stderr)
        return 2

    if args.gen_threads is None:
        args.gen_threads = len(args.gen_cpu.split(',')) if args.gen_cpu else 1
    args.cgroup_parent = cgroup_parent(args.cgroup)
    if sys.platform.startswith('linux') and args.cgroup_parent is None:
        print('server CPU time comes from /proc in clock ticks; '
              'see --cgroup for nanosecond accounting', file=sys.stderr)

    stamp = datetime.datetime.now().strftime('%Y%m%d-%H%M%S')
    outdir = args.out or os.path.join(ROOT, 'results', stamp)
    os.makedirs(outdir, exist_ok=True)
    rng = random.Random(args.seed)
    cells = build_cells(variants, args)

    with open(os.path.join(outdir, 'runs.ndjson'), 'w') as runs:
        env = environment(args)
        env['seed'] = args.seed
        notes = target_notes()
        env['notes'] = {t: notes.get(t, '') for t in {v[0] for v in variants}}
        # Pinned dependencies a target fetched (doc/targets.md, fetch.sh).
        env['target_deps'] = {
            t: read_first(os.path.join(ROOT, 'targets', t, 'deps', '.revision'))
            for t in {v[0] for v in variants}}
        runs.write(json.dumps(env) + '\n')
        index = 0
        for rep in range(args.repeat):
            order = list(cells)
            rng.shuffle(order)
            for cell in order:
                index += 1
                print('[%d/%d] rep %d %s:%s %s size=%d conns=%d workers=%d'
                      % (index, len(cells) * args.repeat, rep + 1, *cell[:2],
                         *cell[3:]), flush=True)
                record = run_cell(cell + (rep,), args, outdir, index)
                runs.write(json.dumps(record) + '\n')
                runs.flush()
                # Every later measurement would share the CPU with it.
                if 'server_not_killed' in record['invalid_reasons']:
                    raise SystemExit('netbench: could not kill every process '
                                     'of %s:%s; stopping' % cell[:2])
                if not record['valid']:
                    print('    invalid: %s' % ','.join(
                        record['invalid_reasons']), flush=True)
    print(outdir)
    return 0


# ----------------------------------------------------------------- report

# Two-sided 95 % quantiles of Student's t for 1..30 degrees of freedom.
T975 = (12.706, 4.303, 3.182, 2.776, 2.571, 2.447, 2.365, 2.306, 2.262,
        2.228, 2.201, 2.179, 2.160, 2.145, 2.131, 2.120, 2.110, 2.101,
        2.093, 2.086, 2.080, 2.074, 2.069, 2.064, 2.060, 2.056, 2.052,
        2.048, 2.045, 2.042)


def t975(df):
    if df <= len(T975):
        return T975[df - 1]
    # Cornish-Fisher expansion around the normal quantile.
    z = 1.959964
    return z + (z ** 3 + z) / (4 * df) + \
        (5 * z ** 5 + 16 * z ** 3 + 3 * z) / (96 * df ** 2)


def mean_ci(values):
    """Mean and the half-width of its 95 % t interval relative to the mean,
    in percent (None with fewer than two values or a zero mean)."""
    mean = statistics.fmean(values)
    if len(values) < 2 or mean == 0:
        return mean, None
    half = t975(len(values) - 1) * statistics.stdev(values) / \
        len(values) ** 0.5
    return mean, 100 * half / abs(mean)


def fmt(value, digits=1):
    return '-' if value is None else ('%.*f' % (digits, value))


def server_us_per_message(r):
    cpu = r.get('server_cpu_measure')
    messages = r['summary'].get('messages')
    if not cpu or not messages:
        return None
    return 1e6 * cpu['total_s'] / messages


def server_user_share(r):
    cpu = r.get('server_cpu_measure')
    if not cpu or cpu['user_s'] + cpu['sys_s'] <= 0:
        return None
    return 100 * cpu['user_s'] / (cpu['user_s'] + cpu['sys_s'])


def latency_us(r, p):
    lat_ns = r['summary'].get('latency_ns')
    return lat_ns[p] / 1000 if lat_ns else None


def robust_us(r, key):
    robust = r.get('latency_robust')
    return robust[key] / 1000 if robust else None


def outlier_percent(r):
    robust = r.get('latency_robust')
    return 100 * robust['outlier_share'] if robust else None


def run_rciw_half(r):
    """Half the run's own interval-throughput confidence width, in percent."""
    rciw = (r['summary'].get('stop') or {}).get('rciw')
    return None if rciw is None else 50 * rciw


def not_converged(r):
    return (r['summary'].get('stop') or {}).get('reason') == 'max_duration'


def worker_imbalance(workers):
    counts = [worker['bytes_in'] for worker in workers]
    least = min(counts)
    return max(counts) / least if least else float('inf')


def cmd_report(args):
    path = os.path.join(args.dir, 'runs.ndjson')
    with open(path) as f:
        records = [json.loads(line) for line in f if line.strip()]
    env = next((r for r in records if r.get('type') == 'environment'), {})
    cells = [r for r in records if r.get('type') == 'cell']

    groups = {}
    for r in cells:
        key = (r['target'], r['variant'], r['mode'], r['size'], r['conns'],
               r.get('workers', 1))
        groups.setdefault(key, []).append(r)

    baselines = {}
    for key, runs in groups.items():
        if key[-1] == 1:
            rates = [r['summary']['msgs_per_s'] for r in runs if r['valid']]
            if rates:
                baselines[key[:-1]] = statistics.fmean(rates)

    source_labels = {
        'cgroup': 'cgroup v2 cpu.stat',
        'proc': '/proc in clock ticks (coarse)',
        None: 'not available',
    }
    sources = set()
    for r in cells:
        if not r['valid']:
            continue
        source = r.get('cpu_source')
        # Schema 1 results carry CPU times without recording their source.
        if (source is None and r.get('schema', 1) == 1
                and r.get('server_cpu_measure') is not None):
            sources.add('unknown (schema 1 result)')
        else:
            sources.add(source_labels.get(source, str(source)))
    if len(sources) > 1:
        cpu_source = 'mixed sources: %s' % ', '.join(sorted(sources))
    else:
        cpu_source = next(iter(sources), 'not available')

    host = env.get('host', {})
    print('# netbench results\n')
    revision = env.get('netbench') or {}
    print('- host: %s %s %s, %s (%s CPUs)'
          % (host.get('sysname'), host.get('release'), host.get('machine'),
             env.get('cpu_model') or 'unknown CPU', env.get('cpu_count')))
    print('- netbench: %s%s' % (revision.get('commit') or 'unknown revision',
                                ' (uncommitted changes)'
                                if revision.get('dirty') else ''))
    print('- pinning: %s' % ('taskset' if env.get('pinning') else
                             'none (values are indicative only)'))
    print('- server CPU time: %s' % cpu_source)
    run_args = env.get('args', {})
    if 'max_duration' in run_args:
        window = ('measurement until at least %s intervals of %ss give a '
                  '%g %% confidence interval narrower than %g %% of the mean, '
                  'at most %ss' % (run_args.get('samples'),
                                   run_args.get('interval'),
                                   100 * run_args.get('confidence'),
                                   100 * run_args.get('rciw'),
                                   run_args.get('max_duration')))
        if not run_args.get('rciw'):
            window = 'measurement %ss in intervals of %ss' % (
                run_args.get('max_duration'), run_args.get('interval'))
    else:
        window = 'duration %ss' % run_args.get('duration')
    print('- repetitions: %s, warmup %ss, %s, read size %s, '
          'up to %s generator threads, one per connection at most, '
          '%s, seed %s\n'
          % (run_args.get('repeat'), run_args.get('warmup'), window,
             run_args.get('recv_size'), run_args.get('gen_threads') or 1,
             'blocking' if run_args.get('no_busy_poll', True) else 'busy polling',
             env.get('seed')))
    print('Each value is the mean over the valid runs of a row, each run on a '
          'fresh server. With one run, msgs/s carries half the width of the '
          'run\'s own confidence interval for the mean interval throughput, '
          'as a percentage of the mean; with several runs, msgs/s and server '
          'us/msg carry the half-width of the 95 %% interval across runs. '
          '"!" marks a row with a run that reached the time limit before its '
          'interval was narrow enough, or an interval across runs wider than '
          '\u00b1%g %%. server us/msg is the server\'s CPU time per message '
          'in the measurement window, and user %% its share of user time. rr '
          'latencies are closed-loop round trips. outliers %% is the share '
          'beyond Tukey\'s fences (1.5 interquartile ranges outside the '
          'quartiles), and the trimmed mean and median leave those out: a '
          'passing state of the host moves the mean and the tail, while the '
          'median and the trimmed values barely change. outliers %% depends '
          'on the shape of a target\'s distribution, so it compares runs of '
          'one target, not targets. scaling efficiency '
          'is msgs/s divided by the worker count times msgs/s of the same '
          'row with one worker. imbalance is, for targets that report '
          'per-worker statistics, the most bytes one worker read over the '
          'fewest.\n' % args.ci_target)
    print('| target | mode | size | conns | workers | valid | msgs/s '
          '| server us/msg | user % | mean us | median us | outliers % '
          '| trimmed mean us | trimmed median us '
          '| scaling efficiency | imbalance |')
    print('|---|---|' + '---:|' * 14)
    diagnostics = []
    for key in sorted(groups):
        runs = groups[key]
        ok = [r for r in runs if r['valid']]
        target, variant, mode, size, conns, workers = key
        wide = []

        def col(get, digits=1, check=False, own=None):
            vals = [v for v in (get(r) for r in ok) if v is not None]
            if not vals:
                return '-'
            mean, half = mean_ci(vals)
            # One run has no interval across runs; it may carry its own.
            if len(vals) == 1:
                half = own(ok[0]) if own is not None else None
            elif check and (half is None or half > args.ci_target):
                wide.append(True)
            if half is None:
                return fmt(mean, digits)
            return '%s \u00b1%s%%' % (fmt(mean, digits), fmt(half, 1))

        if any(not_converged(r) for r in ok):
            wide.append(True)
        bound = any(r.get('generator_bound') for r in ok)
        cols = (col(lambda r: r['summary']['msgs_per_s'], 0, check=True,
                    own=run_rciw_half),
                col(server_us_per_message, 3, check=True),
                col(server_user_share, 0),
                col(lambda r: robust_us(r, 'mean_ns')),
                col(lambda r: robust_us(r, 'median_ns')),
                col(outlier_percent, 2),
                col(lambda r: robust_us(r, 'trimmed_mean_ns')),
                col(lambda r: robust_us(r, 'trimmed_median_ns')))
        stops = sorted({(r['summary'].get('stop') or {}).get('reason', '-')
                        for r in ok})
        intervals = [(r['summary'].get('stop') or {}).get('intervals')
                     for r in ok]
        diagnostics.append((target, variant, mode, size, conns, workers,
                            ','.join(stops) or '-',
                            fmt(statistics.fmean(intervals), 0)
                            if ok and None not in intervals else '-',
                            col(lambda r: latency_us(r, 'p99')),
                            col(lambda r: 100 * r['generator_utilization'],
                                0)))
        baseline = baselines.get(key[:-1])
        efficiency = ''
        if ok and workers == 1:
            efficiency = '1.00'
        elif ok and baseline:
            throughput = statistics.fmean(r['summary']['msgs_per_s']
                                          for r in ok)
            efficiency = fmt(throughput / (workers * baseline), 2)
        ratios = [worker_imbalance(r['server_workers']) for r in ok
                  if 'server_workers' in r]
        imbalance = fmt(statistics.fmean(ratios), 2) if ratios else ''
        print('| %s:%s%s%s | %s | %d | %d | %d | %d/%d | %s | %s | %s | %s '
              '| %s | %s | %s | %s | %s | %s |'
              % (target, variant, ' (gen-bound)' if bound else '',
                 ' !' if wide else '', mode, size, conns, workers,
                 len(ok), len(runs), *cols, efficiency, imbalance))
    print('\nDiagnostics. stop is why measurement ended: rciw when the '
          'interval became narrow enough, max_duration when the time limit '
          'came first, fixed without adaptive stopping. p99 follows the state '
          'of the host more than the target and is not for comparison. gen % '
          'uses work time when busy polling and CPU time when blocking, as a '
          'share of the window for the busiest generator thread. '
          '"gen-bound" in the table above marks control rows where the '
          'generator saturated, so they show its ceiling rather than the '
          'server\'s.\n')
    print('| target | mode | size | conns | workers | stop | intervals '
          '| p99 us | gen % |')
    print('|---|---|' + '---:|' * 3 + '---|' + '---:|' * 3)
    for row in diagnostics:
        print('| %s:%s | %s | %d | %d | %d | %s | %s | %s | %s |' % row)
    invalid = [r for r in cells if not r['valid']]
    if invalid:
        print('\nInvalid runs:\n')
        for r in invalid:
            print('- cell %d %s:%s %s size=%d conns=%d workers=%d: %s'
                  % (r['index'], r['target'], r['variant'], r['mode'],
                     r['size'], r['conns'], r.get('workers', 1),
                     ', '.join(r['invalid_reasons'])))
    return 0


# ------------------------------------------------------------------- main

def int_list(text):
    return [int(x) for x in text.split(',') if x]


def positive_int_list(text):
    values = int_list(text)
    if not values or min(values) < 1:
        raise argparse.ArgumentTypeError('expected positive integers: %r'
                                         % text)
    return values


def cpu_list(text):
    """Validate a comma-separated list of CPU numbers and keep it as text."""
    cpus = [x for x in text.split(',') if x]
    if not cpus or not all(x.isascii() and x.isdigit() for x in cpus):
        raise argparse.ArgumentTypeError('not a CPU list: %r' % text)
    cpus = [str(int(cpu)) for cpu in cpus]
    if len(set(cpus)) != len(cpus):
        raise argparse.ArgumentTypeError('duplicate CPUs in %r' % text)
    return ','.join(cpus)


def positive_int(text):
    value = int(text)
    if value < 1:
        raise argparse.ArgumentTypeError('must be at least 1: %r' % text)
    return value


def recv_size(text):
    value = positive_int(text)
    if value > MAX_RECV_SIZE:
        raise argparse.ArgumentTypeError('must be at most %d: %r'
                                         % (MAX_RECV_SIZE, text))
    return value


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(dest='command', required=True)
    sub.add_parser('list', help='list target variants for this platform')

    run = sub.add_parser('run', help='run measurements')
    run.add_argument('--targets', type=lambda s: s.split(','), default=None,
                     help='comma separated targets or target:variant')
    run.add_argument('--modes', type=lambda s: s.split(','),
                     default=['rr'])
    run.add_argument('--sizes', type=int_list, default=[64, 1024, 16384,
                                                        65536],
                     help='message sizes in bytes, header included '
                          '(16 to 65536)')
    run.add_argument('--conns', type=int_list, default=[1, 16, 256],
                     help='rr connection counts (stream always uses 1)')
    run.add_argument('--workers', type=positive_int_list, default=[1],
                     help='comma-separated server worker counts (default: 1)')
    run.add_argument('--repeat', type=positive_int, default=1,
                     help='runs per cell (default 1: a run ends once its own '
                          'interval throughputs are precise enough)')
    run.add_argument('--warmup', type=float, default=2)
    # The README explains how these defaults follow from the variation of
    # interval throughput on the benchmark VM.
    run.add_argument('--interval', type=float, default=0.5,
                     help='seconds per throughput sample (default 0.5)')
    run.add_argument('--samples', type=positive_int, default=15,
                     help='least number of intervals before a run may end '
                          '(default 15)')
    run.add_argument('--rciw', type=float, default=0.05,
                     help='end a run once the confidence interval of its mean '
                          'interval throughput is narrower than this share of '
                          'the mean (default 0.05; 0 measures --max-duration)')
    run.add_argument('--confidence', type=float, choices=[0.95, 0.99],
                     default=0.95,
                     help='confidence level of that interval (default 0.95)')
    run.add_argument('--max-duration', type=float, default=31,
                     help='seconds after which a run ends even if its interval '
                          'is still too wide (default 31)')
    run.add_argument('--recv-size', type=recv_size, default=16384,
                     help='largest read a target may request at once, '
                          '1 to %d (NETBENCH_RECV_SIZE)' % MAX_RECV_SIZE)
    run.add_argument('--validate', choices=['full', 'header'], default='header')
    run.add_argument('--server-cpu', type=cpu_list, default=None,
                     help='comma-separated CPUs for the server (Linux)')
    run.add_argument('--gen-cpu', type=cpu_list, default=None,
                     help='comma-separated CPUs for the generator (Linux)')
    run.add_argument('--no-busy-poll', action='store_true',
                     help='let generator threads block while waiting '
                          '(over loopback the server then pays for waking '
                          'them)')
    run.add_argument('--gen-threads', type=positive_int, default=None,
                     help='maximum generator threads (default: one per '
                          '--gen-cpu CPU, otherwise 1)')
    run.add_argument('--cgroup', default='auto',
                     help='cgroup v2 directory to create server cgroups in '
                          '(Linux): "auto" tries this process\'s own cgroup, '
                          '"none" reads /proc instead')
    run.add_argument('--host', default='127.0.0.1')
    run.add_argument('--seed', type=int, default=None)
    run.add_argument('--out', default=None)

    rep = sub.add_parser('report', help='summarise a results directory')
    rep.add_argument('dir')
    rep.add_argument('--ci-target', type=float, default=2.5,
                     help='mark rows whose throughput or server-cost interval '
                          'is wider than this many percent of the mean')

    args = ap.parse_args(argv)
    if args.command == 'list':
        for target, variant, role in list_variants():
            print('%s:%s (%s)' % (target, variant, role))
        return 0
    if args.command == 'run':
        if not 0 <= args.rciw < 1:
            run.error('--rciw must be at least 0 and below 1')
        if args.interval <= 0 or args.max_duration <= 0:
            run.error('--interval and --max-duration must be positive')
        if args.samples < 2:
            run.error('--samples must be at least 2')
        if args.rciw > 0 and args.samples * args.interval > args.max_duration:
            run.error('--samples intervals do not fit in --max-duration')
        if (args.server_cpu is not None and
                max(args.workers) > len(args.server_cpu.split(','))):
            run.error('--workers exceeds the number of --server-cpu CPUs')
        if pinning_available():
            if (args.server_cpu is None) != (args.gen_cpu is None):
                run.error('--server-cpu and --gen-cpu must be given together')
            if args.gen_cpu is not None:
                gen_cpus = set(args.gen_cpu.split(','))
                if gen_cpus.intersection(args.server_cpu.split(',')):
                    run.error('--server-cpu and --gen-cpu must not share CPUs')
                if (args.gen_threads is not None and
                        args.gen_threads > len(gen_cpus)):
                    run.error('--gen-threads exceeds the number of '
                              '--gen-cpu CPUs')
        if args.seed is None:
            args.seed = random.randrange(1 << 31)
        return cmd_run(args)
    return cmd_report(args)


if __name__ == '__main__':
    sys.exit(main())
