#!/usr/bin/env python3
"""netbench protocol echo server with injectable faults, used to test the checker.

Mode "ok" is a correct server; every other mode breaks one rule of the
protocol, and the conformance checker must reject it.
"""
import argparse
import socket
import struct
import sys
import threading

MAGIC = 0x4E455442
HDR = struct.Struct('>IIQ')
MAX_PAYLOAD = 65536

MODES = ('ok', 'reorder', 'badlen', 'corrupt', 'noclose', 'reject_max')


def recv_exact(conn, size):
    buf = bytearray()
    while len(buf) < size:
        data = conn.recv(size - len(buf))
        if not data:
            return None
        buf += data
    return bytes(buf)


def serve(conn, mode):
    held = None
    with conn:
        conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        while True:
            hdr = recv_exact(conn, HDR.size)
            if hdr is None:
                break
            magic, length, req_id = HDR.unpack(hdr)
            if magic != MAGIC or length > MAX_PAYLOAD:
                if mode == 'noclose':
                    # Wrongly keep the connection open and silent.
                    while conn.recv(65536):
                        pass
                break
            if mode == 'reject_max' and length == MAX_PAYLOAD:
                break
            body = recv_exact(conn, length) if length else b''
            if body is None:
                break
            reply = hdr + body
            if mode == 'badlen':
                reply = HDR.pack(magic, length ^ 1, req_id) + body
            elif mode == 'corrupt' and length:
                reply = hdr + bytes((body[0] ^ 0xFF,)) + body[1:]
            elif mode == 'reorder':
                # Swap each pair of replies; visible only when pipelined.
                if held is None:
                    held = reply
                    continue
                reply, held = reply + held, None
            conn.sendall(reply)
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
