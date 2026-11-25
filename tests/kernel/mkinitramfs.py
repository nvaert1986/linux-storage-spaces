#!/usr/bin/python3 -I
# SPDX-License-Identifier: GPL-2.0-only
"""mkinitramfs.py - write a newc cpio archive (an initramfs) of the given
files, each placed at the root, plus the folders proc, sys and dev.

Usage: mkinitramfs.py OUT NAME=FILE...
"""
import os
import sys


def entry(out, name, mode, data=b''):
    ino = entry.ino = getattr(entry, 'ino', 0) + 1
    hdr = '070701' + ''.join('%08x' % v for v in (
        ino, mode, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(name) + 1, 0))
    out.write(hdr.encode() + name.encode() + b'\0')
    out.write(b'\0' * ((4 - (110 + len(name) + 1) % 4) % 4))
    out.write(data)
    out.write(b'\0' * ((4 - len(data) % 4) % 4))


with open(sys.argv[1], 'wb') as out:
    for d in ('proc', 'sys', 'dev'):
        entry(out, d, 0o040755)
    for arg in sys.argv[2:]:
        name, path = arg.split('=', 1)
        data = open(path, 'rb').read()
        mode = 0o100755 if os.access(path, os.X_OK) else 0o100644
        entry(out, name, mode, data)
    entry(out, 'TRAILER!!!', 0)
