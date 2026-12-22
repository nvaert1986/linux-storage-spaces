#!/usr/bin/python3 -I
# SPDX-License-Identifier: GPL-2.0-only
"""damage-drt.py - craft one bad or marked dirty region table slot of a
mirror on copies of its member images (spec 005 T035, FR-016, FR-040,
FR-040a), for itest-write.sh. The slots are at the start of each copy of
the table space's extent and 8 KiB before its end (F-MAP-015 (4)); every
field is little-endian (F-MAP-004).

Usage: damage-drt.py INFO.json MODE [SPACE]
  INFO.json   sspaces-info --json of the copies
  MODE        torn   slot B of the last copy loses its signature
              crc    a byte of slot A's CRC on copy 0 changes
              count  slot A of the last copy says 1022 entries
              marks  slot A of copy 0 becomes a valid slot (sequence 0)
                     marking the mirror's first group twice
              flip   one data byte of copy 1 changes: space byte
                     65536 + 7 of the first group (T048, the views)
  SPACE       the mirror's name when the pool has several user spaces
Prints what was changed; exit 1 when the pool has no mirror with a table.
"""
import json
import struct
import sys
import zlib

UNIT = 256 << 20
DATA_AREA = 512 << 20
SLOT = 8192

info = json.load(open(sys.argv[1]))
mode = sys.argv[2]
want = sys.argv[3] if len(sys.argv) > 3 else None
vds = info['pools'][0]['virtual_disks']
user = [v for v in vds if not v['Internal'] and
        v['ResiliencySettingName'] == 'Mirror' and
        (want is None or v['FriendlyName'] == want)]
if not user:
    sys.exit('damage-drt: no mirror')
m = user[0]
tables = [v for v in vds if v['Internal'] and v['Kind'] in (3, 6) and
          v['Parent'] == m['UniqueId']]
if len(tables) != 1:
    sys.exit('damage-drt: not one table space')
t = tables[0]
copies = sorted(t['extents'], key=lambda e: e['Copy'])


def place(e, slot):
    return (e['PartitionOffset'] + DATA_AREA + e['DriveUnit'] * UNIT +
            (t['Size'] - SLOT if slot else 0))


def patch(e, slot, at, data):
    with open(e['Path'], 'r+b') as f:
        f.seek(place(e, slot) + at)
        f.write(data)


if mode == 'torn':
    patch(copies[-1], 1, 0, bytes(8))
elif mode == 'crc':
    with open(copies[0]['Path'], 'r+b') as f:
        f.seek(place(copies[0], 0) + 0x14)
        b = f.read(1)
        f.seek(place(copies[0], 0) + 0x14)
        f.write(bytes([b[0] ^ 0x5A]))
elif mode == 'count':
    patch(copies[-1], 0, 0x10, struct.pack('<I', 1022))
elif mode == 'flip':
    e = [x for x in m['extents'] if x['Copy'] == 1 and x['Column'] == 0][0]
    pos = e['PartitionOffset'] + DATA_AREA + e['DriveUnit'] * UNIT + \
        65536 + 7
    with open(e['Path'], 'r+b') as f:
        f.seek(pos)
        b = f.read(1)
        f.seek(pos)
        f.write(bytes([b[0] ^ 0xFF]))
elif mode == 'marks':
    g = m['extents'][0]['Group']
    hdr = b'SPACEDRT' + struct.pack('<QII', 0, 2, 0) + struct.pack('<QQ', g, g)
    crc = zlib.crc32(hdr) & 0xFFFFFFFF
    hdr = hdr[:0x14] + struct.pack('<I', crc) + hdr[0x18:]
    patch(copies[0], 0, 0, hdr)
else:
    sys.exit(__doc__)
print('damage-drt: %s on the table of %s' % (mode, m['FriendlyName']))
