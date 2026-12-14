#!/usr/bin/env python3
"""Run netbench measurements and render reports.

  netbench.py list
  netbench.py run [options]      measure targets, write results/<stamp>/
  netbench.py report DIR         print a Markdown summary of a results dir

Each measurement ("cell") starts a fresh server through its run.sh, waits for
readiness, runs nbgen once, then stops the server. Cells are repeated and their
order is shuffled per repetition so that drift does not favour one target.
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
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tests'))
import conformance  # noqa: E402

NBGEN = os.path.join(ROOT, 'build', 'generator', 'nbgen')
SCHEMA = 1
READY_TIMEOUT = 10.0
STOP_TIMEOUT = 5.0
GEN_SATURATION = 0.90
# conformance.wait_ready() exchanges two messages (0 and 1 byte payloads).
READY_MESSAGES = 2
READY_BYTES = 2 * 16 + 1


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


def pinned(cmd, cpu):
    if cpu is None or not pinning_available():
        return cmd
    return ['taskset', '-c', str(cpu)] + cmd


def proc_cpu_seconds(pid):
    """User and system CPU seconds of pid from /proc, or None."""
    stat = read_first('/proc/%d/stat' % pid)
    if stat is None:
        return None
    fields = stat.rsplit(')', 1)[1].split()
    tick = os.sysconf('SC_CLK_TCK')
    return {'user_s': int(fields[11]) / tick, 'sys_s': int(fields[12]) / tick}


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


# ------------------------------------------------------------------- cell

def cpu_delta(before, after):
    if before is None or after is None:
        return None
    return {k: round(after[k] - before[k], 3) for k in before}


def run_cell(cell, args, outdir, index):
    target, variant, role, mode, size, conns, rep = cell
    host = args.host
    port = free_port(host)
    env = dict(os.environ, NETBENCH_HOST=host, NETBENCH_PORT=str(port),
               NETBENCH_STATS='1', NETBENCH_RECV_SIZE=str(args.recv_size))
    run_sh = os.path.join(ROOT, 'targets', target, 'run.sh')
    record = {
        'type': 'cell', 'schema': SCHEMA, 'index': index, 'repeat': rep,
        'target': target, 'variant': variant, 'role': role, 'mode': mode,
        'size': size, 'conns': conns, 'recv_size': args.recv_size,
        'server_cpu': args.server_cpu, 'gen_cpu': args.gen_cpu,
        'valid': False, 'invalid_reasons': [],
    }
    server = subprocess.Popen(pinned([run_sh, variant], args.server_cpu),
                              env=env, cwd=ROOT, stdout=subprocess.DEVNULL,
                              stderr=subprocess.PIPE, text=True)
    gen_path = os.path.join(outdir, 'cell-%04d.ndjson' % index)
    try:
        if not conformance.wait_ready(host, port, READY_TIMEOUT):
            record['invalid_reasons'].append('not_ready')
            return record

        cmd = [NBGEN, '--host', host, '--port', str(port), '--mode', mode,
               '--size', str(size), '--conns', str(conns),
               '--warmup', str(args.warmup), '--duration', str(args.duration),
               '--validate', args.validate,
               '--label', '%s:%s' % (target, variant)]
        samples = {}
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
                    samples[obj['phase']] = proc_cpu_seconds(server.pid)
                elif kind == 'summary':
                    summary = obj
                elif kind == 'error':
                    error = obj
            gen.wait()

        record['generator_exit'] = gen.returncode
        if gen.returncode != 0 or summary is None:
            record['invalid_reasons'].append('generator_failed')
            record['generator_error'] = error
            return record
        record['summary'] = summary

        record['server_cpu_measure'] = cpu_delta(
            samples.get('measure_start'), samples.get('measure_end'))
        record['server_peak_rss_kib'] = proc_peak_rss_kib(server.pid)

        gen_cpu = summary.get('cpu') or {}
        busy = (gen_cpu.get('user_s', 0) + gen_cpu.get('sys_s', 0))
        record['generator_utilization'] = round(
            busy / summary['duration_s'], 3) if summary['duration_s'] else None
        # A saturated generator measures itself, not the server. For a
        # subject that invalidates the run; for a control target the values
        # are kept and marked, because they show the generator's ceiling.
        record['generator_bound'] = \
            (record['generator_utilization'] or 0) >= GEN_SATURATION
        if record['generator_bound'] and role != 'control':
            record['invalid_reasons'].append('generator_saturated')

        if server.poll() is not None:
            record['invalid_reasons'].append('server_exited')
            return record
        server.send_signal(signal.SIGTERM)
        try:
            _, stderr = server.communicate(timeout=STOP_TIMEOUT)
        except subprocess.TimeoutExpired:
            record['invalid_reasons'].append('server_stop_timeout')
            return record
        if server.returncode != 0:
            record['invalid_reasons'].append('server_exit_status')
        stats = parse_stats(stderr)
        record['server_stats'] = stats
        if stats is not None:
            totals = summary.get('totals') or {}
            expect = {
                'messages': totals.get('messages', -1) + READY_MESSAGES,
                'bytes_in': totals.get('bytes_out', -1) + READY_BYTES,
                'bytes_out': totals.get('bytes_in', -1) + READY_BYTES,
            }
            mismatch = {k: (stats.get(k), v) for k, v in expect.items()
                        if stats.get(k) != v}
            if mismatch:
                record['invalid_reasons'].append('stats_mismatch')
                record['stats_mismatch'] = mismatch
        elif role == 'control':
            record['invalid_reasons'].append('stats_missing')
        record['valid'] = not record['invalid_reasons']
        return record
    finally:
        if server.poll() is None:
            server.kill()
            server.wait()


def build_cells(variants, args):
    cells = []
    for target, variant, role in variants:
        for mode in args.modes:
            for size in args.sizes:
                for conns in (args.conns if mode == 'rr' else [1]):
                    cells.append((target, variant, role, mode, size, conns))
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
        runs.write(json.dumps(env) + '\n')
        index = 0
        for rep in range(args.repeat):
            order = list(cells)
            rng.shuffle(order)
            for cell in order:
                index += 1
                print('[%d/%d] rep %d %s:%s %s size=%d conns=%d'
                      % (index, len(cells) * args.repeat, rep + 1, *cell[:2],
                         *cell[3:]), flush=True)
                record = run_cell(cell + (rep,), args, outdir, index)
                runs.write(json.dumps(record) + '\n')
                runs.flush()
                if not record['valid']:
                    print('    invalid: %s' % ','.join(
                        record['invalid_reasons']), flush=True)
    print(outdir)
    return 0


# ----------------------------------------------------------------- report

def quartiles(values):
    values = sorted(values)
    if len(values) == 1:
        return values[0], values[0], values[0]
    q = statistics.quantiles(values, n=4, method='inclusive')
    return q[0], statistics.median(values), q[2]


def fmt(value, digits=1):
    return '-' if value is None else ('%.*f' % (digits, value))


def cmd_report(args):
    path = os.path.join(args.dir, 'runs.ndjson')
    with open(path) as f:
        records = [json.loads(line) for line in f if line.strip()]
    env = next((r for r in records if r.get('type') == 'environment'), {})
    cells = [r for r in records if r.get('type') == 'cell']

    groups = {}
    for r in cells:
        key = (r['target'], r['variant'], r['mode'], r['size'], r['conns'])
        groups.setdefault(key, []).append(r)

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
    print('- repetitions: %s, warmup %ss, duration %ss, seed %s\n'
          % (env.get('args', {}).get('repeat'),
             env.get('args', {}).get('warmup'),
             env.get('args', {}).get('duration'), env.get('seed')))
    print('Median with interquartile range [Q1, Q3] over valid runs. '
          'rr latencies are closed-loop. gen % is the generator\'s CPU '
          'utilisation; "gen-bound" marks control rows where the generator '
          'saturated, so they show its ceiling rather than the server\'s.\n')
    print('| target | mode | size | conns | valid | msgs/s | MiB/s in '
          '| p50 us | p99 us | server CPU s | gen % |')
    print('|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|')
    for key in sorted(groups):
        runs = groups[key]
        ok = [r for r in runs if r['valid']]
        target, variant, mode, size, conns = key

        def col(get, digits=1):
            vals = [v for v in (get(r) for r in ok) if v is not None]
            if not vals:
                return '-'
            q1, med, q3 = quartiles(vals)
            return '%s [%s, %s]' % (fmt(med, digits), fmt(q1, digits),
                                    fmt(q3, digits))

        def lat(r, p):
            lat_ns = r['summary'].get('latency_ns')
            return lat_ns[p] / 1000 if lat_ns else None

        def scpu(r):
            c = r.get('server_cpu_measure')
            return c['user_s'] + c['sys_s'] if c else None

        bound = any(r.get('generator_bound') for r in ok)
        print('| %s:%s%s | %s | %d | %d | %d/%d | %s | %s | %s | %s | %s | %s |'
              % (target, variant, ' (gen-bound)' if bound else '', mode,
                 size, conns, len(ok), len(runs),
                 col(lambda r: r['summary']['msgs_per_s'], 0),
                 col(lambda r: r['summary']['mib_per_s_in']),
                 col(lambda r: lat(r, 'p50')), col(lambda r: lat(r, 'p99')),
                 col(scpu, 2),
                 col(lambda r: 100 * r['generator_utilization'], 0)))
    invalid = [r for r in cells if not r['valid']]
    if invalid:
        print('\nInvalid runs:\n')
        for r in invalid:
            print('- cell %d %s:%s %s size=%d conns=%d: %s'
                  % (r['index'], r['target'], r['variant'], r['mode'],
                     r['size'], r['conns'], ', '.join(r['invalid_reasons'])))
    return 0


# ------------------------------------------------------------------- main

def int_list(text):
    return [int(x) for x in text.split(',') if x]


def positive_int(text):
    value = int(text)
    if value < 1:
        raise argparse.ArgumentTypeError('must be at least 1: %r' % text)
    return value


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(dest='command', required=True)
    sub.add_parser('list', help='list target variants for this platform')

    run = sub.add_parser('run', help='run measurements')
    run.add_argument('--targets', type=lambda s: s.split(','), default=None,
                     help='comma separated targets or target:variant')
    run.add_argument('--modes', type=lambda s: s.split(','),
                     default=['stream', 'rr'])
    run.add_argument('--sizes', type=int_list, default=[64, 1024, 16384,
                                                        65536])
    run.add_argument('--conns', type=int_list, default=[1, 16, 256],
                     help='rr connection counts (stream always uses 1)')
    run.add_argument('--repeat', type=int, default=5)
    run.add_argument('--warmup', type=float, default=10)
    run.add_argument('--duration', type=float, default=30)
    run.add_argument('--recv-size', type=positive_int, default=16384,
                     help='largest read a target may request at once '
                          '(NETBENCH_RECV_SIZE)')
    run.add_argument('--validate', choices=['full', 'header'], default='header')
    run.add_argument('--server-cpu', type=int, default=None)
    run.add_argument('--gen-cpu', type=int, default=None)
    run.add_argument('--host', default='127.0.0.1')
    run.add_argument('--seed', type=int, default=None)
    run.add_argument('--out', default=None)

    rep = sub.add_parser('report', help='summarise a results directory')
    rep.add_argument('dir')

    args = ap.parse_args(argv)
    if args.command == 'list':
        for target, variant, role in list_variants():
            print('%s:%s (%s)' % (target, variant, role))
        return 0
    if args.command == 'run':
        if args.seed is None:
            args.seed = random.randrange(1 << 31)
        return cmd_run(args)
    return cmd_report(args)


if __name__ == '__main__':
    sys.exit(main())
