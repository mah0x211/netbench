#!/usr/bin/env python3
"""Check every built target variant against the target contract.

Arguments are <target>:<variant>:<role> triples, as produced by the Makefile.
For each variant the check starts targets/<target>/run.sh <variant>, waits for
readiness, runs the protocol conformance cases, confirms that run.sh replaced
itself with the server (exec), stops it with SIGTERM and validates the exit
status and, for control targets, the statistics line.
"""
import json
import os
import signal
import socket
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)
import conformance  # noqa: E402

READY_TIMEOUT = 10.0
STOP_TIMEOUT = 5.0
SHELLS = {'sh', 'bash', 'dash', 'zsh', 'ash', 'ksh'}
# The default read size, and one smaller than many messages and not a multiple
# of the header size, so that messages span several reads.
RECV_SIZES = (16384, 1000)
STATS_KEYS = ('connections', 'messages', 'bytes_in', 'bytes_out')


class Failure(Exception):
    pass


def free_port(host):
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind((host, 0))
        return s.getsockname()[1]


def process_name(pid):
    out = subprocess.run(['ps', '-o', 'comm=', '-p', str(pid)],
                         capture_output=True, text=True).stdout.strip()
    return os.path.basename(out)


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


def check_stats(stats):
    if stats is None:
        raise Failure('no statistics line on stderr')
    for key in STATS_KEYS:
        value = stats.get(key)
        if not isinstance(value, int) or value < 0:
            raise Failure('statistics field %r is not a non-negative integer'
                          % key)
    if stats['messages'] == 0 or stats['connections'] == 0:
        raise Failure('statistics report no traffic: %s' % stats)
    if stats['bytes_out'] > stats['bytes_in']:
        raise Failure('statistics report more bytes out than in: %s' % stats)


def check_variant(target, variant, role, recv_size):
    host = '127.0.0.1'
    port = free_port(host)
    env = dict(os.environ, NETBENCH_HOST=host, NETBENCH_PORT=str(port),
               NETBENCH_STATS='1', NETBENCH_RECV_SIZE=str(recv_size))
    run = os.path.join(ROOT, 'targets', target, 'run.sh')
    proc = subprocess.Popen([run, variant], env=env, cwd=ROOT,
                            stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
                            text=True)
    try:
        if not conformance.wait_ready(host, port, READY_TIMEOUT):
            raise Failure('not ready within %.0fs' % READY_TIMEOUT)
        name = process_name(proc.pid)
        if name in SHELLS:
            raise Failure('run.sh did not exec the server (pid runs %s)'
                          % name)
        if conformance.main(['--host', host, '--port', str(port)]) != 0:
            raise Failure('conformance cases failed')
        proc.send_signal(signal.SIGTERM)
        try:
            _, stderr = proc.communicate(timeout=STOP_TIMEOUT)
        except subprocess.TimeoutExpired:
            raise Failure('did not exit within %.0fs of SIGTERM'
                          % STOP_TIMEOUT)
        if proc.returncode != 0:
            raise Failure('exit status %d after SIGTERM\n%s'
                          % (proc.returncode, stderr))
        if role == 'control':
            check_stats(parse_stats(stderr))
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()


def main(argv):
    failed = 0
    for spec in argv:
        try:
            target, variant, role = spec.split(':')
        except ValueError:
            print('bad target specification: %r' % spec, file=sys.stderr)
            return 2
        for recv_size in RECV_SIZES:
            name = '%s:%s recv=%d' % (target, variant, recv_size)
            print('== %s' % name)
            try:
                check_variant(target, variant, role, recv_size)
                print('ok   %s' % name)
            except Failure as e:
                failed += 1
                print('FAIL %s: %s' % (name, e))
    if not argv:
        print('no targets to check', file=sys.stderr)
        return 1
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
