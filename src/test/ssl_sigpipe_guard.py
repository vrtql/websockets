#!/usr/bin/env python3
# PERMANENT regression gate: the SSL-SIGPIPE seam.
#
# Every SSL call that can write to the socket (SSL_read, SSL_write, SSL_connect,
# SSL_shutdown) MUST go through its ssl_*_nosigpipe guard in socket.c, so that a
# broken pipe cannot raise SIGPIPE in the EMBEDDING program. This gate asserts
# that the only raw calls in socket.c + async.c are the four inside those
# guards. It strips comments and string/char literals first, so an "SSL_read()"
# in a comment does not count.
#
# Run by CTest (test name: ssl_sigpipe_guard) and standalone:
#   python3 ssl_sigpipe_guard.py [src dir]   (defaults to this file's ..)

import os
import re
import sys

CALLS = ('SSL_read', 'SSL_write', 'SSL_connect', 'SSL_shutdown')

NOT_CODE = re.compile(r"""//[^\n]*|/\*.*?\*/"""
                      r"""|"(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*'""", re.S)


def counts(path):
    code = NOT_CODE.sub(' ', open(path, encoding='utf-8').read())
    return {c: len(re.findall(r'\b' + c + r'\s*\(', code)) for c in CALLS}


base = os.path.dirname(os.path.abspath(__file__))
srcdir = sys.argv[1] if len(sys.argv) > 1 else os.path.join(base, '..')

ok = True

for name, expected in (('socket.c', 1), ('async.c', 0)):
    for call, n in counts(os.path.join(srcdir, name)).items():
        if n != expected:
            print("FAIL %s: %d raw %s calls (expected %d)"
                  % (name, n, call, expected))
            ok = False

if ok:
    print("OK ssl_sigpipe_guard: raw SSL ops only in the shared guards")
    sys.exit(0)

print("REGRESSION: a raw SSL call bypasses the shared SIGPIPE guard "
      "-- route it through its ssl_*_nosigpipe function")
sys.exit(1)
