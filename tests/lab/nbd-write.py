#!/usr/bin/python3 -I
# SPDX-License-Identifier: GPL-2.0-only
"""nbd-write.py - the userspace nbd client of itest-write.sh (spec 005
T019): writes a pattern to a read-write sspaces-export and records which
writes were acknowledged, or checks an image read back against that record.

Usage:
  nbd-write.py write SOCKET RECORD.json
      handshake (NBD_OPT_GO), then writes of 1 MiB at the start, across
      the middle, and at the end of the export (the middle one FUA), a
      flush, a read back of each acknowledged write, and the disconnect;
      a write answered with ENOSPC (a thin space's unallocated group) is
      recorded as such, nothing else is accepted
  nbd-write.py verify IMAGE RECORD.json
      every acknowledged write is in IMAGE (the space read back through
      the library)
  nbd-write.py views SOCKET COPIES [flipped]
      the per-copy views beside the read-write export (T048, FR-080 to
      FR-086): NBD_OPT_LIST names copy0.., each view read-only and
      without flush, a second connection to one name refused, view
      write and trim EPERM; a write stream on the read-write export
      while every view reads the same block: each view read is one
      whole version, never torn; with "flipped" (damage-drt.py flip on
      copy 1): the read-write export fails with EIO there, copy 0 and
      copy 1 differ in exactly that byte
  nbd-write.py dmscript SOCKET
      the writes of the kernel test's "write" case, in its order, through
      the export (T033's byte comparison of the two components): 64 KiB
      of 0x5a at 65536 and of 0xa1 at 1 MiB, each with a flush; 0xb2 at
      1 MiB with FUA; 200 writes of 64 KiB at 2 MiB, version k filling
      the block with k, FUA when k is odd, else with a flush
Exit: 0 ok, 1 a difference or a protocol error.
"""
import json
import socket
import struct
import sys
import threading

IHAVEOPT = 0x49484156454F5054
REQ_MAGIC = 0x25609513
OPT_GO, REP_ACK, REP_INFO = 7, 1, 3
CMD_READ, CMD_WRITE, CMD_DISC, CMD_FLUSH = 0, 1, 2, 3
FLAG_FUA = 1
ENOSPC = 28
CHUNK = 1 << 20


def pattern(off, n):
    """invented bytes, a function of the offset in the space"""
    return bytes(((off + i) * 7 + ((off + i) >> 12)) & 0xFF
                 for i in range(n))


class Client:
    def __init__(self, path):
        self.s = socket.socket(socket.AF_UNIX)
        self.s.settimeout(600)
        self.s.connect(path)
        self.cookie = 0

    def rd(self, n):
        b = b''
        while len(b) < n:
            c = self.s.recv(n - len(b))
            if not c:
                raise SystemExit('nbd-write: the server closed the connection')
            b += c
        return b

    def go(self, name):
        """NBD_OPT_GO for @name: (size, flags), or None when refused"""
        self.rd(18)
        self.s.sendall(struct.pack('>I', 3))
        nb = name.encode()
        self.s.sendall(struct.pack('>QII', IHAVEOPT, OPT_GO, 6 + len(nb)) +
                       struct.pack('>I', len(nb)) + nb + struct.pack('>H', 0))
        size = flags = None
        while True:
            _, _, typ, n = struct.unpack('>QIII', self.rd(20))
            d = self.rd(n)
            if typ & 0x80000000:
                return None
            if typ == REP_INFO and struct.unpack('>H', d[:2])[0] == 0:
                size, flags = struct.unpack('>QH', d[2:12])
            elif typ == REP_ACK:
                return size, flags

    def listing(self):
        self.rd(18)
        self.s.sendall(struct.pack('>I', 3))
        self.s.sendall(struct.pack('>QII', IHAVEOPT, 3, 0))
        names = []
        while True:
            _, _, typ, n = struct.unpack('>QIII', self.rd(20))
            d = self.rd(n)
            if typ != 2:
                return names
            names.append(d[4:].decode())

    def handshake(self):
        h = self.rd(18)
        if h[:16] != b'NBDMAGIC' + b'IHAVEOPT':
            raise SystemExit('nbd-write: no fixed newstyle greeting')
        self.s.sendall(struct.pack('>I', 3))      # fixed newstyle, no zeroes
        self.s.sendall(struct.pack('>QII', IHAVEOPT, OPT_GO, 6) +
                       struct.pack('>IH', 0, 0))
        size = flags = None
        while True:
            _, _, typ, n = struct.unpack('>QIII', self.rd(20))
            d = self.rd(n)
            if typ == REP_INFO and struct.unpack('>H', d[:2])[0] == 0:
                size, flags = struct.unpack('>QH', d[2:12])
            elif typ == REP_ACK:
                break
            elif typ & 0x80000000:
                raise SystemExit('nbd-write: NBD_OPT_GO refused (%#x)' % typ)
        if flags & 2:
            raise SystemExit('nbd-write: the export is read-only')
        return size, flags

    def req(self, cmd, off, n, data=b'', cflags=0):
        self.cookie += 1
        self.s.sendall(struct.pack('>IHHQQI', REQ_MAGIC, cflags, cmd,
                                   self.cookie, off, n) + data)
        magic, err, cookie = struct.unpack('>IIQ', self.rd(16))
        if magic != 0x67446698 or cookie != self.cookie:
            raise SystemExit('nbd-write: bad reply')
        return err

    def close(self):
        self.s.sendall(struct.pack('>IHHQQI', REQ_MAGIC, 0, CMD_DISC, 0, 0, 0))
        self.s.close()


def do_write(sock, record):
    c = Client(sock)
    size, flags = c.handshake()
    if not flags & 8:
        raise SystemExit('nbd-write: no FUA flag in a read-write export')
    mid = (size // 2 - CHUNK // 2) // 4096 * 4096
    offs = [0, mid, size - CHUNK]
    done, rc = [], 0
    for i, off in enumerate(offs):
        err = c.req(CMD_WRITE, off, CHUNK, pattern(off, CHUNK),
                    FLAG_FUA if i == 1 else 0)
        if err not in (0, ENOSPC):
            print('nbd-write: write at %d: error %d' % (off, err))
            rc = 1
        done.append({'off': off, 'len': CHUNK, 'acked': err == 0,
                     'enospc': err == ENOSPC})
    if c.req(CMD_FLUSH, 0, 0):
        print('nbd-write: flush failed')
        rc = 1
    for w in done:
        if not w['acked']:
            continue
        if c.req(CMD_READ, w['off'], w['len']):
            print('nbd-write: read back at %d failed' % w['off'])
            rc = 1
            continue
        if c.rd(w['len']) != pattern(w['off'], w['len']):
            print('nbd-write: read back at %d differs' % w['off'])
            rc = 1
    c.close()
    json.dump({'size': size, 'writes': done}, open(record, 'w'))
    print('nbd-write: %d writes acknowledged, %d ENOSPC' %
          (sum(w['acked'] for w in done), sum(w['enospc'] for w in done)))
    return rc


def do_verify(image, record):
    r = json.load(open(record))
    rc = 0
    with open(image, 'rb') as f:
        for w in r['writes']:
            if not w['acked']:
                continue
            f.seek(w['off'])
            if f.read(w['len']) != pattern(w['off'], w['len']):
                print('nbd-write: the space differs at %d' % w['off'])
                rc = 1
    return rc


def do_views(sock, copies, flipped):
    rc = 0

    def bad(msg):
        nonlocal rc
        print('nbd-write: views: ' + msg)
        rc = 1

    names = Client(sock).listing()
    want = ['copy%d' % i for i in range(copies)]
    if names[1:] != want:
        bad('listed %s, want the space and %s' % (names, want))
    main = Client(sock)
    if main.go('') is None:
        return bad('the read-write export refused') or 1
    views = []
    for i in range(copies):
        v = Client(sock)
        r = v.go('copy%d' % i)
        if r is None or not r[1] & 2 or r[1] & 4:
            bad('copy%d not read-only, or with flush' % i)
        views.append(v)
    if Client(sock).go('copy0') is not None:
        bad('a second connection to copy0 was accepted')
    if views[0].req(CMD_WRITE, 0, 512, bytes(512)) != 1 or \
            views[0].req(4, 0, 512) != 1:
        bad('a view accepted a write or a trim')
    if flipped:
        if main.req(CMD_READ, 65536, 4096) != 5:
            bad('the read-write export read the flipped range')
        got = []
        for v in views[:2]:
            if v.req(CMD_READ, 65536, 4096):
                bad('a view could not read the flipped range')
                got.append(b'')
            else:
                got.append(v.rd(4096))
        if len(got) == 2 and (got[0][7] ^ got[1][7] != 0xFF or
                              got[0][:7] != got[1][:7] or
                              got[0][8:] != got[1][8:]):
            bad('copy0 and copy1 do not differ in exactly the flipped byte')
    else:
        # a write stream on the space, the views reading the same block
        off, n = 131072, 65536
        versions = {pattern(off + k * 1000, n) for k in range(20)}
        versions.add(None)
        seen = []

        def reader(v):
            try:
                for _ in range(20):
                    if v.req(CMD_READ, off, n):
                        seen.append(b'error')
                    else:
                        seen.append(v.rd(n))
            except Exception as e:      # a dead reader fails the check
                seen.append(('crash', str(e)))
        lock_free = [threading.Thread(target=reader, args=(v,))
                     for v in views]
        first = None
        if main.req(CMD_READ, off, n) == 0:
            first = main.rd(n)
        versions.add(first)
        for t in lock_free:
            t.start()
        for k in range(20):
            if main.req(CMD_WRITE, off, n, pattern(off + k * 1000, n)):
                bad('a write failed')
        for t in lock_free:
            t.join()
        torn = [b for b in seen if b not in versions]
        if len(seen) != 20 * len(views):
            bad('only %d of %d view reads happened' % (len(seen),
                                                     20 * len(views)))
        if torn:
            bad('%d of %d view reads were not one whole version' %
                (len(torn), len(seen)))
    for v in views:
        v.close()
    main.close()
    if not rc:
        print('nbd-write: views: %d views read-only, one connection per '
              'name, %s' % (copies, 'the flipped byte seen per copy'
                            if flipped else 'no torn read beside writes'))
    return rc


def do_dmscript(sock):
    c = Client(sock)
    c.handshake()
    blk = 65536
    steps = [(65536, b'\x5a' * blk, False), (1 << 20, b'\xa1' * blk, False),
             (1 << 20, b'\xb2' * blk, True)]
    steps += [(2 << 20, bytes([k & 0xFF]) * blk, bool(k & 1))
              for k in range(200)]
    for off, data, fua in steps:
        if c.req(CMD_WRITE, off, blk, data, FLAG_FUA if fua else 0):
            print('nbd-write: dmscript: a write failed')
            return 1
        if not fua and c.req(CMD_FLUSH, 0, 0):
            print('nbd-write: dmscript: a flush failed')
            return 1
    c.close()
    print('nbd-write: dmscript: %d writes' % len(steps))
    return 0


if __name__ == '__main__':
    if len(sys.argv) == 3 and sys.argv[1] == 'dmscript':
        sys.exit(do_dmscript(sys.argv[2]))
    if len(sys.argv) >= 4 and sys.argv[1] == 'views':
        sys.exit(do_views(sys.argv[2], int(sys.argv[3]),
                          len(sys.argv) > 4 and sys.argv[4] == 'flipped'))
    if len(sys.argv) != 4 or sys.argv[1] not in ('write', 'verify'):
        sys.exit(__doc__)
    sys.exit(do_write(sys.argv[2], sys.argv[3]) if sys.argv[1] == 'write'
             else do_verify(sys.argv[2], sys.argv[3]))
