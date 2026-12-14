#!/usr/bin/env python3
"""Check nbgen end to end.

  check_generator.py NBGEN TARGET VARIANT

Runs short rr measurements with one and four workers and a stream measurement
against TARGET:VARIANT (a control target that reports statistics) in busy-poll
and blocking modes. Checks the NDJSON and per-worker times and requires server
counters to equal each run's totals. Then checks that nbgen reports errors
against servers that corrupt or reorder replies and rejects bad arguments. A
server that stops replying must make nbgen fail after its progress timeout.
"""
import json
import math
import os
import signal
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
import conformance  # noqa: E402
from check_targets import free_port, parse_stats  # noqa: E402

# conformance.wait_ready() exchanges two messages (0 and 1 byte payloads).
READY_MESSAGES = 2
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


def nonnegative_number(value):
    return type(value) in (int, float) and math.isfinite(value) and value >= 0


def check_records(records, mode, threads, busy_poll, interval_ends):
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
    totals = summary.get('totals') or {}
    for key in ('messages', 'bytes_out', 'bytes_in'):
        if totals.get(key, -1) < summary.get(key, 0):
            raise Failure('totals.%s smaller than the measured count' % key)
        if sum(r[key] for r in intervals) != summary[key]:
            raise Failure('interval %s do not sum to the measured count' % key)
    if mode == 'rr':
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
                     interval_ends=(0.25, 0.5)):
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
        status, records, stderr = run_nbgen(nbgen, port, args)
        if status != 0:
            raise Failure('%s exited %d: %s %s'
                          % (mode, status, records[-1:], stderr))
        totals = check_records(records, mode, threads, busy_poll, interval_ends)
        server.send_signal(signal.SIGTERM)
        _, stderr = server.communicate(timeout=5)
        stats = parse_stats(stderr)
        if stats is None:
            raise Failure('no server statistics')
        expect = {'messages': totals['messages'] + READY_MESSAGES,
                  'bytes_in': totals['bytes_out'] + READY_BYTES,
                  'bytes_out': totals['bytes_in'] + READY_BYTES}
        diff = {k: (stats[k], v) for k, v in expect.items() if stats[k] != v}
        if diff:
            raise Failure('server counters differ from nbgen totals '
                          '(server, nbgen): %s' % diff)
        print('ok   nbgen %s with %d worker(s), busy_poll=%s, '
              'server counters equal totals' % (mode, threads, busy_poll))
    finally:
        if server.poll() is None:
            server.kill()
            server.wait()


def check_against_target(nbgen, target, variant):
    for busy_poll in (True, False):
        for threads in (1, 4):
            check_target_run(nbgen, target, variant, 'rr', threads, busy_poll,
                             ['--size', '1000', '--conns', '16',
                              '--threads', str(threads)])
        check_target_run(nbgen, target, variant, 'stream', 1, busy_poll,
                         ['--size', '16384', '--threads', '4'])

    check_target_run(nbgen, target, variant, 'rr', 1, True,
                     ['--size', '64', '--duration', '0.9', '--interval', '0.3'],
                     interval_ends=(0.3, 0.6, 0.9))


def check_faults(nbgen):
    # Each case: (server fault, nbgen arguments, text the error must contain).
    # A server holding a reply (reorder) never answers a lone rr request, so
    # rr exercises the progress timeout while pipelined stream detects the
    # reordering itself.
    cases = (
        ('corrupt', ['--mode', 'rr', '--size', '64', '--conns', '2',
                     '--threads', '2'], ''),
        ('badlen', ['--mode', 'rr', '--size', '64', '--conns', '2'], ''),
        ('reorder', ['--mode', 'stream', '--size', '64'], ''),
        ('reorder', ['--mode', 'rr', '--size', '64', '--conns', '2',
                     '--threads', '2', '--timeout', '1'], 'no progress'),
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
            print('ok   nbgen fails on %s server (%s)' % (mode, extra[1]))
        finally:
            server.kill()
            server.wait()


def check_usage(nbgen):
    for args in (['--mode', 'bogus', '--port', '1'],
                 ['--mode', 'rr'],
                 ['--mode', 'rr', '--port', '1', '--size', '65537'],
                 ['--mode', 'rr', '--port', '1', '--size', '64',
                  '--threads', '0'],
                 # Two workers would preallocate 1026 interval histograms.
                 ['--mode', 'rr', '--port', '1', '--size', '64',
                  '--threads', '2', '--conns', '2', '--duration', '513',
                  '--interval', '1']):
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
        check_against_target(nbgen, target, variant)
        check_faults(nbgen)
        check_usage(nbgen)
    except Failure as e:
        print('FAIL %s' % e)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
