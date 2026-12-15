#!/usr/bin/env python3
"""netbench protocol conformance checker for netbench targets.

The checker is written independently of the C codec so that a generator and a
server sharing the same misunderstanding of the protocol cannot both pass.
Exit status is 0 when every case passes and 1 otherwise.
"""
import argparse
import socket
import struct
import sys
import threading
import time

MAGIC = 0x4E455442
HDR = struct.Struct('>IIQ')
MAX_PAYLOAD = 65520
GOLDEN = 0x9E3779B97F4A7C15
MASK64 = (1 << 64) - 1


class Failure(Exception):
    pass


def header(length, req_id, magic=MAGIC):
    return HDR.pack(magic, length, req_id)


def payload(req_id, length, offset=0):
    base = ((req_id * GOLDEN) & MASK64) >> 56
    return bytes((base + offset + i) & 0xFF for i in range(length))


def message(length, req_id):
    return header(length, req_id) + payload(req_id, length)


def connect(host, port, timeout):
    sock = socket.create_connection((host, port), timeout=timeout)
    sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    return sock


def recv_exact(sock, size):
    chunks = []
    remain = size
    while remain:
        data = sock.recv(min(remain, 1 << 20))
        if not data:
            raise Failure('connection closed after %d of %d bytes'
                          % (size - remain, size))
        chunks.append(data)
        remain -= len(data)
    return b''.join(chunks)


def expect_echo(sock, expected, what):
    got = recv_exact(sock, len(expected))
    if got != expected:
        index = next(i for i in range(len(got)) if got[i] != expected[i])
        raise Failure('%s: first mismatch at byte %d (got 0x%02x, want 0x%02x)'
                      % (what, index, got[index], expected[index]))


def expect_closed(sock, what):
    try:
        data = sock.recv(1)
    except ConnectionResetError:
        return
    except socket.timeout:
        raise Failure('%s: connection still open' % what)
    if data:
        raise Failure('%s: server sent more than it read' % what)


def case_ready(ctx):
    with connect(*ctx) as sock:
        for length, req_id in ((0, 0), (1, 1)):
            msg = message(length, req_id)
            sock.sendall(msg)
            expect_echo(sock, msg, 'len=%d' % length)


def case_fragmented(ctx):
    msg = message(300, 7)
    with connect(*ctx) as sock:
        for i, byte in enumerate(msg):
            sock.sendall(bytes((byte,)))
            if i % 8 == 0:
                time.sleep(0.0005)
        expect_echo(sock, msg, 'byte-by-byte message')


def case_boundary_sizes(ctx):
    with connect(*ctx) as sock:
        for length, req_id in ((0, 10), (MAX_PAYLOAD, 11), (16, 12)):
            msg = message(length, req_id)
            sock.sendall(msg)
            expect_echo(sock, msg, 'len=%d' % length)


def case_pipelined(ctx):
    sizes = [0, 1, 15, 16, 17, 255, 1000, 4096, MAX_PAYLOAD - 1, MAX_PAYLOAD,
             3, 0]
    stream = b''.join(message(n, 100 + i) for i, n in enumerate(sizes))
    with connect(*ctx) as sock:
        sock.sendall(stream)
        expect_echo(sock, stream, 'pipelined messages')


def case_backpressure(ctx):
    """Send far more than socket buffers hold while reading concurrently."""
    stream = b''.join(message(MAX_PAYLOAD, 1000 + i) for i in range(64))
    errors = []
    with connect(*ctx) as sock:
        def writer():
            try:
                sock.sendall(stream)
            except OSError as e:
                errors.append(e)
        thread = threading.Thread(target=writer)
        thread.start()
        try:
            expect_echo(sock, stream, 'pipelined 4 MiB')
        finally:
            thread.join()
    if errors:
        raise Failure('send failed: %s' % errors[0])


def case_concurrent(ctx):
    socks = [connect(*ctx) for _ in range(8)]
    try:
        msgs = [message(97 * (i + 1), 2000 + i) for i in range(len(socks))]
        # Interleave halves so the server must keep per-connection state.
        for sock, msg in zip(socks, msgs):
            sock.sendall(msg[:len(msg) // 2])
        for sock, msg in zip(socks, msgs):
            sock.sendall(msg[len(msg) // 2:])
        for i, (sock, msg) in enumerate(zip(socks, msgs)):
            expect_echo(sock, msg, 'connection %d' % i)
    finally:
        for sock in socks:
            sock.close()


def case_uninterpreted(ctx):
    """The server echoes bytes that are not a valid message."""
    for what, data in (('bad magic', header(4, 1, magic=0x4E455441) + b'abcd'),
                       ('payload_length %d' % (MAX_PAYLOAD + 1),
                        header(MAX_PAYLOAD + 1, 1))):
        with connect(*ctx) as sock:
            sock.sendall(data)
            expect_echo(sock, data, what)


def case_end_of_file(ctx):
    """The server echoes what it read before EOF, then closes."""
    partial = message(32, 1)[:HDR.size + 8]
    with connect(*ctx) as sock:
        # The final bytes and EOF can arrive in the same readiness event.
        sock.sendall(partial)
        sock.shutdown(socket.SHUT_WR)
        expect_echo(sock, partial, 'truncated message')
        expect_closed(sock, 'after EOF')


def case_still_serving(ctx):
    case_ready(ctx)


CASES = [
    ('ready', case_ready),
    ('fragmented', case_fragmented),
    ('boundary_sizes', case_boundary_sizes),
    ('pipelined', case_pipelined),
    ('backpressure', case_backpressure),
    ('concurrent', case_concurrent),
    ('uninterpreted', case_uninterpreted),
    ('end_of_file', case_end_of_file),
    ('still_serving', case_still_serving),
]


def wait_ready(host, port, timeout):
    """Return True once one protocol round trip succeeds, False after timeout."""
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            case_ready((host, port, 1.0))
            return True
        except (OSError, Failure):
            time.sleep(0.05)
    return False


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('--host', default='127.0.0.1')
    ap.add_argument('--port', type=int, required=True)
    ap.add_argument('--timeout', type=float, default=10.0,
                    help='per-operation socket timeout in seconds')
    ap.add_argument('--ready-only', action='store_true',
                    help='wait until the target answers, then exit')
    args = ap.parse_args(argv)

    if args.ready_only:
        if wait_ready(args.host, args.port, args.timeout):
            return 0
        print('not ready after %.1fs' % args.timeout, file=sys.stderr)
        return 1

    ctx = (args.host, args.port, args.timeout)
    failed = 0
    for name, case in CASES:
        try:
            case(ctx)
            print('ok   %s' % name)
        except (Failure, OSError) as e:
            failed += 1
            print('FAIL %s: %s' % (name, e))
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
