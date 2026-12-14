#!/usr/bin/env python3
"""Check nbgen end to end.

  check_generator.py NBGEN TARGET VARIANT

Runs short rr and stream measurements against TARGET:VARIANT (a control target
that reports statistics), checks the shape of the NDJSON output, and requires
the server's counters to equal the generator's totals. Then checks that nbgen
fails with an error record against servers that corrupt or reorder replies,
and that it rejects bad arguments. A server that stops replying must make nbgen
fail after its progress timeout instead of waiting forever.
"""
import json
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


def check_records(records, mode):
    kinds = [r.get('type') for r in records]
    if not kinds or kinds[0] != 'metadata' or kinds[-1] != 'summary':
        raise Failure('expected metadata first and summary last: %s' % kinds)
    try:
        start = kinds.index('phase')
    except ValueError:
        raise Failure('no phase records')
    phases = [r['phase'] for r in records if r.get('type') == 'phase']
    if phases != ['measure_start', 'measure_end']:
        raise Failure('unexpected phase records: %s' % phases)
    if 'interval' not in kinds[start:]:
        raise Failure('no interval records')
    summary = records[-1]
    if summary.get('messages', 0) <= 0:
        raise Failure('no messages counted: %s' % summary)
    totals = summary.get('totals') or {}
    for key in ('messages', 'bytes_out', 'bytes_in'):
        if totals.get(key, -1) < summary.get(key, 0):
            raise Failure('totals.%s smaller than the measured count' % key)
    if mode == 'rr' and not summary.get('latency_ns'):
        raise Failure('rr summary without latency')
    if mode == 'stream' and summary.get('latency_ns') is not None:
        raise Failure('stream summary with latency')
    return totals


def check_against_target(nbgen, target, variant):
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
        sent = {'messages': READY_MESSAGES, 'bytes_out': READY_BYTES,
                'bytes_in': READY_BYTES}
        runs = (('rr', ['--mode', 'rr', '--size', '1000', '--conns', '4']),
                ('stream', ['--mode', 'stream', '--size', '16384']))
        for mode, extra in runs:
            status, records, stderr = run_nbgen(nbgen, port, extra)
            if status != 0:
                raise Failure('%s exited %d: %s %s'
                              % (mode, status, records[-1:], stderr))
            totals = check_records(records, mode)
            for key in sent:
                sent[key] += totals[key]
            print('ok   nbgen %s' % mode)
        server.send_signal(signal.SIGTERM)
        _, stderr = server.communicate(timeout=5)
        stats = parse_stats(stderr)
        if stats is None:
            raise Failure('no server statistics')
        expect = {'messages': sent['messages'], 'bytes_in': sent['bytes_out'],
                  'bytes_out': sent['bytes_in']}
        diff = {k: (stats[k], v) for k, v in expect.items() if stats[k] != v}
        if diff:
            raise Failure('server counters differ from nbgen totals '
                          '(server, nbgen): %s' % diff)
        print('ok   server counters equal nbgen totals')
    finally:
        if server.poll() is None:
            server.kill()
            server.wait()


def check_faults(nbgen):
    # Each case: (server fault, nbgen arguments, text the error must contain).
    # A server holding a reply (reorder) never answers a lone rr request, so
    # rr exercises the progress timeout while pipelined stream detects the
    # reordering itself.
    cases = (
        ('corrupt', ['--mode', 'rr', '--size', '64', '--conns', '2'], ''),
        ('badlen', ['--mode', 'rr', '--size', '64', '--conns', '2'], ''),
        ('reorder', ['--mode', 'stream', '--size', '64'], ''),
        ('reorder', ['--mode', 'rr', '--size', '64', '--timeout', '1'],
         'no progress'),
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
                 ['--mode', 'rr', '--port', '1', '--size', '65537']):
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
