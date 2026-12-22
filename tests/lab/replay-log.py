#!/usr/bin/python3 -I
# SPDX-License-Identifier: GPL-2.0-only
"""replay-log.py - the host half of the kernel replay test (spec 005 T034,
TR-002 kernel path, NFR-001(a)).

  replay-log.py concat OUT MEMBER...
      the members back to back in one sparse image (data extents only)
  replay-log.py replay BUILD LOG WORK BASE0 BASE1
      reads the dm-log-writes LOG of the guest's "replay" case (the members
      of BASE0 and BASE1 back to back, one log in one order), and for every
      cut at a write boundary lays the first k writes on copies of the
      bases; each cut must then take a read-write setup (the resync of its
      marks or the full resync, through sspaces-export --read-write), and
      afterwards every copy equal, every slot clean, and the blocks of the
      script as durable as the marks say: after mark w1 the 1 MiB block
      holds w1 or w3, after w2 the 4 MiB block holds w2, after "released"
      the 1 MiB block holds w3; before them, any version the script wrote.
Exit: 0 every cut passed, 1 a failure.
"""
import os
import socket
import struct
import subprocess
import sys

MAGIC = 0x6a736677736872
FLUSH, FUA, DISCARD, MARK = 1, 2, 4, 8
BLK = 65536
ZERO, A, B, C = bytes(BLK), b'\xa1' * BLK, b'\xb2' * BLK, b'\xc3' * BLK


def copy_sparse(src, dst, out_off=0):
    """copy the data extents of @src into @dst at @out_off"""
    with open(src, 'rb') as f, open(dst, 'r+b') as g:
        fd, end, pos = f.fileno(), os.fstat(f.fileno()).st_size, 0
        while pos < end:
            try:
                pos = os.lseek(fd, pos, os.SEEK_DATA)
            except OSError:
                break
            hole = os.lseek(fd, pos, os.SEEK_HOLE)
            while pos < hole:
                n = min(hole - pos, 1 << 20)
                f.seek(pos)
                g.seek(out_off + pos)
                g.write(f.read(n))
                pos += n


def new_sparse(path, size):
    with open(path, 'wb') as f:
        f.truncate(size)


def read_log(path):
    """[(kind, value)]: ('w', (offset, data, flags)), ('f', None),
    ('m', name)"""
    with open(path, 'rb') as f:
        magic, ver, n, ss = struct.unpack('<QQQI', f.read(28))
        if magic != MAGIC or ver != 1:
            sys.exit('replay-log: not a dm-log-writes log')
        pos, out = ss, []
        for _ in range(n):
            f.seek(pos)
            hdr = f.read(ss)
            sector, nsec, flags, dlen = struct.unpack('<QQQQ', hdr[:32])
            pos += ss
            if flags & MARK:
                out.append(('m', hdr[32:32 + dlen].rstrip(b'\0').decode()))
                continue
            if flags & FLUSH and not nsec:
                out.append(('f', None))
            if nsec and not flags & DISCARD:
                f.seek(pos)
                out.append(('w', (sector * ss, f.read(nsec * ss), flags)))
                pos += nsec * ss
    return out


def settle(build, members, sock):
    """a read-write setup and its clean release: the resync of the cut"""
    if os.path.exists(sock):
        os.unlink(sock)
    p = subprocess.Popen([build + '/sspaces-export', '--socket', sock,
                          '--once', '--read-write'] + members,
                         stderr=subprocess.PIPE)
    for _ in range(200):
        if os.path.exists(sock) or p.poll() is not None:
            break
        __import__('time').sleep(0.05)
    if p.poll() is not None:
        return 'the read-write setup ended %d: %s' % (
            p.returncode, p.stderr.read().decode().strip()[:120])
    s = socket.socket(socket.AF_UNIX)
    s.settimeout(60)

    def rd(n):
        b = b''
        while len(b) < n:
            got = s.recv(n - len(b))
            if not got:
                raise EOFError('the export closed the connection')
            b += got
        return b

    try:
        s.connect(sock)
        rd(18)
        s.sendall(struct.pack('>I', 3))
        s.sendall(struct.pack('>QII', 0x49484156454F5054, 7, 6) +
                  struct.pack('>IH', 0, 0))
        while True:
            _, _, typ, n = struct.unpack('>QIII', rd(20))
            rd(n)
            if typ & 0x80000000:
                raise EOFError('NBD_OPT_GO refused (%#x)' % typ)
            if typ == 1:
                break
    except (OSError, EOFError) as e:
        p.kill()
        p.wait()
        return 'the handshake failed: %s' % e
    s.sendall(struct.pack('>IHHQQI', 0x25609513, 0, 2, 0, 0, 0))
    s.close()
    p.wait(60)
    return None if p.returncode == 0 else 'the release ended %d' % p.returncode


def main():
    if len(sys.argv) >= 3 and sys.argv[1] == 'concat':
        out, members = sys.argv[2], sys.argv[3:]
        size = os.path.getsize(members[0])
        new_sparse(out, size * len(members))
        for i, m in enumerate(members):
            copy_sparse(m, out, i * size)
        return 0
    build, log, work, bases = sys.argv[2], sys.argv[3], sys.argv[4], \
        sys.argv[5:7]
    msize = os.path.getsize(bases[0])
    ents = read_log(log)
    writes, marks = 0, {}
    for kind, val in ents:
        if kind == 'w':
            writes += 1
        elif kind == 'm':
            marks.setdefault(val, writes)
    need = ('setup', 'w1', 'w2', 'w3', 'released')
    if any(m not in marks for m in need):
        print('replay-log: marks missing: %s' % sorted(marks))
        return 1
    # the script's flush and FUA reached the log as such: a flush after
    # w1's data and before its mark; w2's data entries all FUA; a flush in
    # the release
    pos, flushes, w2fua, idx = 0, [], [], {}
    for kind, val in ents:
        if kind == 'w':
            pos += 1
            if marks['w1'] <= pos - 1 < marks['w2']:
                w2fua.append(bool(val[2] & FUA))
        elif kind == 'f':
            flushes.append(pos)
        elif kind == 'm':
            idx.setdefault(val, len(flushes))
    if not any(marks['setup'] < f <= marks['w1'] for f in flushes):
        print('replay-log: no flush logged for w1')
        return 1
    if not w2fua or not all(w2fua):
        print('replay-log: w2 was not logged with FUA (%s)' % w2fua)
        return 1
    if not any(marks['w3'] <= f <= marks['released'] for f in flushes):
        print('replay-log: no flush logged in the release')
        return 1
    wk = [os.path.join(work, 'w%d.raw' % i) for i in range(2)]
    cut = [os.path.join(work, 'c%d.raw' % i) for i in range(2)]
    for i in range(2):
        new_sparse(wk[i], msize)
        copy_sparse(bases[i], wk[i])
    sock = os.path.join(os.environ.get('XDG_RUNTIME_DIR', work), 'rp.sock')
    fails, k, ncuts = 0, 0, 0
    wl = [v for kind, v in ents if kind == 'w']
    for k in range(len(wl) + 1):
        if k:
            off, data, _ = wl[k - 1]
            m = off // msize
            with open(wk[m], 'r+b') as f:
                f.seek(off % msize)
                f.write(data)
        ncuts += 1
        for i in range(2):
            new_sparse(cut[i], msize)
            copy_sparse(wk[i], cut[i])
        why = settle(build, cut, sock)
        if not why:
            r = subprocess.run([build + '/sspaces-check', '--sample',
                                '1'] + cut, capture_output=True, text=True)
            if r.returncode:
                why = 'sspaces-check exited %d after the resync' % \
                    r.returncode
            bad = [ln for ln in r.stdout.splitlines()
                   if 'differ' in ln or 'marked groups' in ln or
                   'full resync' in ln or
                   ('table copy' in ln and 'count 0,' not in ln)]
            if bad and not why:
                why = 'after the resync: ' + bad[0][:100]
        if not why:
            img = os.path.join(work, 'space.img')
            subprocess.run([build + '/readspace', img] + cut, check=False,
                           capture_output=True)
            with open(img, 'rb') as f:
                f.seek(1 << 20)
                b1 = f.read(BLK)
                f.seek(4 << 20)
                b2 = f.read(BLK)
            os.unlink(img)
            ok1 = {C} if k >= marks['released'] else \
                {A, C} if k >= marks['w1'] else {ZERO, A, C}
            ok2 = {B} if k >= marks['w2'] else {ZERO, B}
            if b1 not in ok1 or b2 not in ok2:
                why = 'the durable data is not intact'
        if why:
            fails += 1
            print('replay-log: cut %d of %d: %s' % (k, len(wl), why))
    print('replay-log: %d cuts (%d writes logged; marks %s), %d failed' %
          (ncuts, len(wl), ', '.join('%s after %d' % (m, marks[m])
                                     for m in need), fails))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
