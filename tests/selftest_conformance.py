#!/usr/bin/env python3
"""Check that the conformance checker accepts a correct server and rejects
each faulty one."""
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
CHECKER = os.path.join(HERE, 'conformance.py')
SERVER = os.path.join(HERE, 'faultserver.py')

# mode -> whether the checker must accept it
EXPECT = {
    'ok': True,
    'reorder': False,
    'badlen': False,
    'corrupt': False,
    'noclose': False,
    'reject_max': False,
}


def run(mode):
    server = subprocess.Popen([sys.executable, SERVER, '--mode', mode],
                              stdout=subprocess.PIPE, text=True)
    try:
        port = server.stdout.readline().strip()
        result = subprocess.run(
            [sys.executable, CHECKER, '--port', port, '--timeout', '2'],
            capture_output=True, text=True)
        return result.returncode == 0, result.stdout
    finally:
        server.kill()
        server.wait()


def main():
    failed = 0
    for mode, accept in EXPECT.items():
        passed, output = run(mode)
        if passed == accept:
            print('ok   %s (%s)' % (mode, 'accepted' if passed else 'rejected'))
        else:
            failed += 1
            print('FAIL %s: expected %s\n%s'
                  % (mode, 'accept' if accept else 'reject', output))
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
