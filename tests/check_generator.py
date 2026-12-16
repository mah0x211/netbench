#!/usr/bin/env python3
"""Check nbgen end to end.

  check_generator.py NBGEN TARGET VARIANT

Runs short rr measurements with one and four workers and a stream measurement
against TARGET:VARIANT (a control target that reports statistics) in busy-poll
and blocking modes. Checks the NDJSON, phase samples, worker metrics and
connection counts, and requires server counters to equal each run's totals.
Then checks errors for missing and non-regular CPU files, servers that corrupt
or reorder replies, and bad arguments. A server that stops replying must make
nbgen fail after its progress timeout.
"""
import json
import math
import os
import signal
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
import conformance  # noqa: E402
from check_targets import free_port, parse_stats  # noqa: E402

# conformance.wait_ready() exchanges two messages (0 and 1 byte payloads).
READY_BYTES = 2 * 16 + 1
SHORT = ['--warmup', '0.2', '--duration', '0.5', '--interval', '0.25']


class Failure(Exception):
    pass


def run_nbgen(nbgen, port, extra):
    cmd = [nbgen, '--port', str(port)] + SHORT + extra
    proc = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
    records = []
    for line in proc.stdout.splitlines():
        try:
            records.append(json.loads(line))
        except ValueError:
            raise Failure('output line is not JSON: %r' % line)
    return proc.returncode, records, proc.stderr


# Two-sided 95% Student-t quantiles for 1 to 30 degrees of freedom, from the
# standard table, to check nbgen's confidence interval independently.
T95 = (12.706, 4.303, 3.182, 2.776, 2.571, 2.447, 2.365, 2.306, 2.262, 2.228,
       2.201, 2.179, 2.160, 2.145, 2.131, 2.120, 2.110, 2.101, 2.093, 2.086,
       2.080, 2.074, 2.069, 2.064, 2.060, 2.056, 2.052, 2.048, 2.045, 2.042)


def check_stop(summary, intervals, interval_ends, reason):
    """The stop record must describe the reported intervals' throughput."""
    stop = summary.get('stop') or {}
    if stop.get('reason') != reason:
        raise Failure('expected stop reason %s: %s' % (reason, stop))
    if stop.get('intervals') != len(intervals):
        raise Failure('stop intervals differ from interval records: %s' % stop)
    starts = (0.0,) + interval_ends[:-1]
    rates = [r['messages'] / (end - start)
             for r, start, end in zip(intervals, starts, interval_ends)]
    mean = sum(rates) / len(rates)
    if not math.isclose(stop.get('mean_msgs_per_s', -1), mean, rel_tol=1e-6):
        raise Failure('stop mean differs from the interval mean %g: %s'
                      % (mean, stop))
    n = len(rates)
    if n < 2 or n > len(T95) + 1:
        return
    sd = math.sqrt(sum((x - mean) ** 2 for x in rates) / (n - 1))
    rciw = 2 * T95[n - 2] * sd / math.sqrt(n) / mean
    if stop.get('confidence') != 0.95 or not math.isclose(
            stop.get('rciw', -1), rciw, rel_tol=1e-3, abs_tol=1e-9):
        raise Failure('stop rciw differs from %g: %s' % (rciw, stop))


def nonnegative_number(value):
    return type(value) in (int, float) and math.isfinite(value) and value >= 0


def check_records(records, mode, threads, busy_poll, cpu_contents, interval_ends,
                  reason='fixed'):
    limit = records[0].get('args', {}).get('duration')
    kinds = [r.get('type') for r in records]
    if not kinds or kinds[0] != 'metadata' or kinds[-1] != 'summary':
        raise Failure('expected metadata first and summary last: %s' % kinds)
    if records[0].get('threads') != threads:
        raise Failure('expected %d effective threads' % threads)
    if records[0].get('busy_poll') is not busy_poll:
        raise Failure('expected metadata busy_poll=%s' % busy_poll)
    cpus = records[0].get('worker_cpus')
    if 'worker_cpus' not in records[0] or (cpus is not None and (
            not isinstance(cpus, list) or len(cpus) != threads or not all(
                type(cpu) is int and cpu >= 0 for cpu in cpus) or
            len(set(cpus)) != threads)):
        raise Failure('invalid worker CPU assignments: %s' % cpus)
    phases = [r['phase'] for r in records[1:3] if r.get('type') == 'phase']
    if phases != ['measure_start', 'measure_end']:
        raise Failure('unexpected phase records: %s' % phases)
    for record in records[1:3]:
        if not nonnegative_number(record.get('lag_s')):
            raise Failure('invalid phase lag: %s' % record)
        if cpu_contents is None:
            if 'cpu_file' in record or 'read_s' in record:
                raise Failure('unexpected CPU file sample: %s' % record)
        elif record.get('cpu_file') != cpu_contents or not nonnegative_number(
                record.get('read_s')):
            raise Failure('invalid CPU file sample: %s' % record)
    if callable(interval_ends):
        # An adaptive stop decides the number of intervals while running.
        interval_ends = interval_ends((records[-1].get('stop') or {}).get(
            'intervals', 0))
        if not interval_ends or interval_ends[-1] >= limit:
            raise Failure('adaptive run did not end before the %s s limit'
                          % limit)
    duration_ns = records[2]['t_ns'] - records[1]['t_ns']
    if duration_ns != round(interval_ends[-1] * 1e9):
        raise Failure('phase timestamps do not match the measurement duration')
    intervals = records[3:-1]
    if (kinds[3:-1] != ['interval'] * len(interval_ends) or
            tuple(r['t'] for r in intervals) != interval_ends):
        raise Failure('expected intervals ending at %s after measure_end'
                      % (interval_ends,))
    summary = records[-1]
    if summary.get('messages', 0) <= 0:
        raise Failure('no messages counted: %s' % summary)
    if not math.isclose(summary.get('duration_s', -1), interval_ends[-1]):
        raise Failure('summary duration differs from the last interval end')
    check_stop(summary, intervals, interval_ends, reason)
    cpu = summary.get('thread_cpu_s')
    if not isinstance(cpu, list) or len(cpu) != threads or not all(
            nonnegative_number(s) for s in cpu) or not any(cpu):
        raise Failure('invalid per-thread CPU time: %s' % cpu)
    busy = summary.get('thread_busy_s')
    duration_s = duration_ns / 1e9
    if not isinstance(busy, list) or len(busy) != threads or not all(
            type(s) in (int, float) and 0 <= s <= duration_s
            for s in busy) or not any(busy):
        raise Failure('invalid per-thread busy time: %s' % busy)
    wait = summary.get('thread_wait_s')
    if 'thread_wait_s' not in summary or (wait is not None and (
            not isinstance(wait, list) or len(wait) != threads or not all(
                nonnegative_number(s) for s in wait))):
        raise Failure('invalid per-thread wait time: %s' % wait)
    lag = summary.get('thread_lag_s')
    if not isinstance(lag, list) or len(lag) != threads or not all(
            nonnegative_number(s) for s in lag):
        raise Failure('invalid per-thread edge lag: %s' % lag)
    if lag[0] != max(r['lag_s'] for r in records[1:3]):
        raise Failure('worker 0 edge lag differs from the maximum phase lag')
    connection_messages = summary.get('connection_messages')
    if not isinstance(connection_messages, dict):
        raise Failure('missing connection message counts')
    minimum = connection_messages.get('min')
    maximum = connection_messages.get('max')
    if type(minimum) is not int or type(maximum) is not int or not (
            0 <= minimum <= maximum):
        raise Failure('invalid connection message counts: %s'
                      % connection_messages)
    totals = summary.get('totals') or {}
    for key in ('messages', 'bytes_out', 'bytes_in'):
        if totals.get(key, -1) < summary.get(key, 0):
            raise Failure('totals.%s smaller than the measured count' % key)
        if sum(r[key] for r in intervals) != summary[key]:
            raise Failure('interval %s do not sum to the measured count' % key)
    if mode == 'rr':
        connections = records[0]['args']['conns']
        if not (minimum * connections <= summary['messages'] <=
                maximum * connections):
            raise Failure('rr summary messages outside connection count bounds')
        latency = summary.get('latency_ns') or {}
        if latency.get('count') != summary['messages']:
            raise Failure('rr summary latency count differs from messages')
        if any(not r.get('latency_ns') for r in intervals):
            raise Failure('rr interval without latency')
        histogram = summary.get('histogram')
        if not isinstance(histogram, list) or \
                sum(count for _, count in histogram) != summary['messages']:
            raise Failure('rr summary histogram count differs from messages')
        interval_max = max(r['latency_ns']['max'] for r in intervals)
        if latency.get('max') != interval_max:
            raise Failure('rr summary and interval latency maxima differ')
    if mode == 'stream' and summary.get('latency_ns') is not None:
        raise Failure('stream summary with latency')
    return totals


def check_target_run(nbgen, target, variant, mode, threads, busy_poll, extra,
                     cpu_sample=None, interval_ends=(0.25, 0.5), reason='fixed'):
    port = free_port('127.0.0.1')
    env = dict(os.environ, NETBENCH_HOST='127.0.0.1',
               NETBENCH_PORT=str(port), NETBENCH_STATS='1')
    run = os.path.join(ROOT, 'targets', target, 'run.sh')
    server = subprocess.Popen([run, variant], env=env, cwd=ROOT,
                              stdout=subprocess.DEVNULL,
                              stderr=subprocess.PIPE, text=True)
    try:
        if not conformance.wait_ready('127.0.0.1', port, 10):
            raise Failure('%s:%s not ready' % (target, variant))
        args = ['--mode', mode] + extra
        if not busy_poll:
            args.append('--no-busy-poll')
        cpu_contents = None
        if cpu_sample is not None:
            cpu_file, cpu_contents = cpu_sample
            args += ['--cpu-file', cpu_file]
        status, records, stderr = run_nbgen(nbgen, port, args)
        if status != 0:
            raise Failure('%s exited %d: %s %s'
                          % (mode, status, records[-1:], stderr))
        totals = check_records(records, mode, threads, busy_poll, cpu_contents,
                               interval_ends, reason)
        server.send_signal(signal.SIGTERM)
        _, stderr = server.communicate(timeout=5)
        stats = parse_stats(stderr)
        if stats is None:
            raise Failure('no server statistics')
        expect = {'bytes_in': totals['bytes_out'] + READY_BYTES,
                  'bytes_out': totals['bytes_in'] + READY_BYTES}
        diff = {k: (stats[k], v) for k, v in expect.items() if stats[k] != v}
        if diff:
            raise Failure('server counters differ from nbgen totals '
                          '(server, nbgen): %s' % diff)
        print('ok   nbgen %s with %d worker(s), busy_poll=%s, stop=%s, '
              'server counters equal totals'
              % (mode, threads, busy_poll, reason))
    finally:
        if server.poll() is None:
            server.kill()
            server.wait()


def check_against_target(nbgen, target, variant, cpu_sample):
    for busy_poll in (True, False):
        for threads in (1, 4):
            check_target_run(nbgen, target, variant, 'rr', threads, busy_poll,
                             ['--size', '1000', '--conns', '16',
                              '--threads', str(threads)],
                             cpu_sample if threads == 4 else None)
        check_target_run(nbgen, target, variant, 'stream', 1, busy_poll,
                         ['--size', '16384', '--threads', '4'])

    check_target_run(nbgen, target, variant, 'rr', 1, True,
                     ['--size', '64', '--duration', '0.9', '--interval', '0.3'],
                     interval_ends=(0.3, 0.6, 0.9))

    # Intervals of a steady loopback run differ by far less than 50%, so the
    # stop comes after the minimum of 3 samples plus at most a few more, and
    # long before the 3 s limit. Rounding keeps the ends equal to the
    # decimal multiples nbgen prints.
    def tenths(count):
        return tuple(round(0.1 * (i + 1), 9) for i in range(count))

    for busy_poll in (True, False):
        check_target_run(nbgen, target, variant, 'rr', 2, busy_poll,
                         ['--size', '1000', '--conns', '4', '--threads', '2',
                          '--duration', '3', '--interval', '0.1',
                          '--rciw', '0.5', '--samples', '3'],
                         interval_ends=tenths, reason='rciw')
    # No real run reaches a width of 1e-9, so the limit ends it.
    check_target_run(nbgen, target, variant, 'rr', 1, True,
                     ['--size', '64', '--duration', '0.6', '--interval', '0.1',
                      '--rciw', '0.000000001', '--samples', '2'],
                     interval_ends=tenths(6), reason='max_duration')


def check_faults(nbgen, temp):
    missing_cpu_file = os.path.join(temp, 'missing.stat')
    # Each case: (server fault, nbgen arguments, text the error must contain).
    # A server holding a reply (reorder) never answers a lone rr request, so
    # rr exercises the progress timeout while pipelined stream detects the
    # reordering itself.
    cases = (
        ('corrupt', ['--mode', 'rr', '--size', '64', '--conns', '2',
                     '--threads', '2'], ''),
        ('short', ['--mode', 'stream', '--size', '64'], ''),
        ('reorder', ['--mode', 'stream', '--size', '64'], ''),
        ('reorder', ['--mode', 'rr', '--size', '64', '--conns', '2',
                     '--threads', '2', '--timeout', '1'], 'no progress'),
        ('ok', ['--mode', 'rr', '--size', '64', '--cpu-file', missing_cpu_file],
         'opening --cpu-file ' + missing_cpu_file),
        ('ok', ['--mode', 'rr', '--size', '64', '--cpu-file', temp],
         'must be a regular file'),
    )
    for mode, extra, expect in cases:
        server = subprocess.Popen(
            [sys.executable, os.path.join(HERE, 'faultserver.py'),
             '--mode', mode], stdout=subprocess.PIPE, text=True)
        try:
            port = int(server.stdout.readline())
            status, records, _ = run_nbgen(nbgen, port, extra)
            last = records[-1] if records else {}
            if status != 1 or last.get('type') != 'error' or \
                    sum(r.get('type') == 'error' for r in records) != 1 or \
                    expect not in last.get('message', ''):
                raise Failure('%s server with %s: expected exit 1 with an '
                              'error record, got %d %s'
                              % (mode, extra, status, last))
            if mode == 'ok':
                print('ok   nbgen rejects --cpu-file %s' % extra[-1])
            else:
                print('ok   nbgen fails on %s server (%s)' % (mode, extra[1]))
        finally:
            server.kill()
            server.wait()


def check_usage(nbgen):
    for args in (['--mode', 'bogus', '--port', '1'],
                 ['--mode', 'rr'],
                 ['--mode', 'rr', '--port', '1', '--size', '65537'],
                 # A message is never shorter than its header.
                 ['--mode', 'rr', '--port', '1', '--size', '15'],
                 ['--mode', 'rr', '--port', '1', '--size', '64',
                  '--threads', '0'],
                 # Two workers would preallocate 1026 interval histograms.
                 ['--mode', 'rr', '--port', '1', '--size', '64',
                  '--threads', '2', '--conns', '2', '--duration', '513',
                  '--interval', '1'],
                 ['--mode', 'rr', '--port', '1', '--size', '64', '--rciw', '1'],
                 ['--mode', 'rr', '--port', '1', '--size', '64', '--rciw', '-0.1'],
                 # Only the levels with a quantile table are accepted.
                 ['--mode', 'rr', '--port', '1', '--size', '64',
                  '--confidence', '0.9'],
                 # One sample has no variance.
                 ['--mode', 'rr', '--port', '1', '--size', '64', '--samples', '1'],
                 # More samples than the limit holds could never stop early.
                 ['--mode', 'rr', '--port', '1', '--size', '64', '--rciw', '0.05',
                  '--duration', '1', '--interval', '0.5', '--samples', '3']):
        proc = subprocess.run([nbgen] + args, capture_output=True, text=True)
        if proc.returncode != 2:
            raise Failure('arguments %s: expected exit 2, got %d'
                          % (args, proc.returncode))
    print('ok   nbgen rejects bad arguments')


def main(argv):
    if len(argv) != 3:
        print(__doc__, file=sys.stderr)
        return 2
    nbgen, target, variant = argv
    try:
        with tempfile.TemporaryDirectory() as temp:
            cpu_file = os.path.join(temp, 'cpu.stat')
            contents = 'usage_usec 123\nuser_usec 45\nsystem_usec 78\n"\\\t\x00\n'
            with open(cpu_file, 'w', encoding='utf-8') as file:
                file.write(contents)
            check_against_target(nbgen, target, variant, (cpu_file, contents))
            check_faults(nbgen, temp)
        check_usage(nbgen)
    except Failure as e:
        print('FAIL %s' % e)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
