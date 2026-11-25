#!/usr/bin/python3 -I
# SPDX-License-Identifier: GPL-2.0-only
"""damage.py - change one byte inside a column of a pool's user space (on
copies of its member images) and print the byte range of the space whose
row that byte belongs to (F-MAP-003, F-MAP-005), for itest-check.sh.

Usage: damage.py INFO.json EXTENT_BYTE
  INFO.json   sspaces-info --json of the copies
  EXTENT_BYTE the byte in the first extent (group, column 0, copy 0)
Prints: "START END" of the row in the space.
"""
import json
import sys

UNIT = 256 << 20
DATA_AREA = 512 << 20

info = json.load(open(sys.argv[1]))
b = int(sys.argv[2])
v = [x for x in info['pools'][0]['virtual_disks'] if not x['Internal']][0]
e = v['extents'][0]
il, n = v['Interleave'], v['NumberOfColumns']
m = v['PhysicalDiskRedundancy'] if v['ResiliencySettingName'] == 'Parity' \
    else 0
k = n - m
pos = e['PartitionOffset'] + DATA_AREA + e['DriveUnit'] * UNIT + b
with open(e['Path'], 'r+b') as f:
    f.seek(pos)
    old = f.read(1)
    f.seek(pos)
    f.write(bytes([old[0] ^ 0x5A]))
row = b // il
col = e['Column']
start = e['Group'] * UNIT
if m:
    # the row of data pieces: k pieces of the interleave
    print(start + row * k * il, start + (row + 1) * k * il)
else:
    # simple and mirror: the piece of this column in row `row`
    x = (row * n + col) * il
    print(start + x, start + x + il)
