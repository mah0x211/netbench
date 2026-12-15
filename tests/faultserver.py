#!/usr/bin/env python3
"""netbench echo server with injectable faults, used to test the checker.

Mode "ok" is a correct server, which echoes every byte it reads; every other
mode breaks one rule, and the conformance checker must reject it.
"""
import argparse
import socket
import sys
import threading

MAGIC = b'NETB'

MODES = ('ok', 'reorder', 'corrupt', 'short', 'interpret', 'noclose')


def serve(conn, mode):
    held = None
    first = True
    with conn:
        conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        while True:
            data = conn.recv(16384)
            if not data:
                if mode == 'noclose':
                    # Wrongly keep the connection open after EOF.
                    threading.Event().wait()
                break
            if first and mode == 'interpret' and data[:4] != MAGIC[:len(data)]:
                # Wrongly close on bytes that are not a valid header.
                break
            first = False
            if mode == 'corrupt':
                data = bytes((data[0] ^ 0xFF,)) + data[1:]
            elif mode == 'short':
                # Drop the last byte of a read of more than one byte.
                data = data[:-1] if len(data) > 1 else data
            elif mode == 'reorder':
                # Swap each pair of reads; visible when they hold different
                # bytes, as pipelined messages do.
                if held is None:
                    held = data
                    continue
                data, held = data + held, None
            conn.sendall(data)
        if held is not None:
            conn.sendall(held)


def serve_quietly(conn, mode):
    try:
        serve(conn, mode)
    except OSError:
        # The checker closes connections early once a case has failed.
        pass


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--host', default='127.0.0.1')
    ap.add_argument('--port', type=int, default=0)
    ap.add_argument('--mode', choices=MODES, default='ok')
    args = ap.parse_args()

    lsock = socket.create_server((args.host, args.port), backlog=128)
    print(lsock.getsockname()[1], flush=True)
    while True:
        conn, _ = lsock.accept()
        threading.Thread(target=serve_quietly, args=(conn, args.mode),
                         daemon=True).start()


if __name__ == '__main__':
    sys.exit(main())
