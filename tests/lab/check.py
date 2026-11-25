#!/usr/bin/python3 -I
# SPDX-License-Identifier: GPL-2.0-only
"""check.py - compare sspaces-info --json with Windows' own view of a lab
pool (truth.json from the storage cmdlets; spec 001 SC-001).

Usage: check.py TRUTH.json INFO.json [--stale N] [--known FILE --pool NAME]
  --stale N  N members given are stale (an older database copy) or retired
  --known    known.json: differences explained elsewhere, listed as known

Prints one line per difference; exit 0 when equal, 1 otherwise.
"""
import json
import sys


def guid_le(s):
    """Windows prints a virtual disk's UniqueId as the GUID's bytes with the
    first three fields little-endian; ours is the RFC 4122 text form."""
    h = s.strip('{}').replace('-', '')
    b = bytes.fromhex(h)
    le = b[3::-1] + b[5:3:-1] + b[7:5:-1] + b[8:]
    return le.hex().upper()


def main():
    args = sys.argv[1:]
    def opt(name, default):
        if name in args:
            i = args.index(name)
            v = args[i + 1]
            del args[i:i + 2]
            return v
        return default
    stale = int(opt('--stale', 0))
    known_file = opt('--known', None)
    pool = opt('--pool', '')
    known = json.load(open(known_file)).get(pool, {}) if known_file else {}
    truth = json.load(open(args[0]))
    info = json.load(open(args[1]))
    bad = []

    def eq(what, want, got):
        if want == got:
            return
        for k, why in known.items():
            if k.lower() in what.lower():
                print(f'known {what}: Windows {want!r}, sspaces-info {got!r} ({why})')
                return
        bad.append(f'{what}: Windows {want!r}, sspaces-info {got!r}')

    if len(info['pools']) != 1:
        print(f'{len(info["pools"])} pools instead of 1')
        return 1
    p, tp = info['pools'][0], truth['pool']
    eq('pool name', tp['FriendlyName'], p['FriendlyName'])
    eq('pool GUID', tp['UniqueId'].lower(), p['UniqueId'])
    # Windows prints "Version N" on Server 2025, a name on older pools
    if tp['Version'].startswith('Version '):
        eq('pool version', int(tp['Version'].split()[-1]), p['Version'])
    eq('pool logical sector', tp['LogicalSectorSize'], p['LogicalSectorSize'])
    eq('pool physical sector', tp['PhysicalSectorSize'],
       p['PhysicalSectorSize'])
    eq('pool size', tp['Size'], p['Size'])
    # a lost disk keeps Windows' last known allocation, which the
    # database no longer shows (degraded pools): compared only when
    # every member is there
    lost = any(t['OperationalStatus'] != 'OK' for t in truth['members'])
    if not lost:
        eq('pool allocated', tp['AllocatedSize'], p['AllocatedSize'])
    eq('pool health', tp['HealthStatus'], p['HealthStatus'])

    # members: by serial number where the drive record has one (drive
    # version 5 has none: then by count and sizes only)
    tm = truth['members']
    eq('member count', len(tm), len(p['members']))
    by_serial = {m['SerialNumber']: m for m in p['members']}
    for t in tm:
        m = by_serial.get(t['SerialNumber'])
        if m is None:
            if any(x['SerialNumber'] for x in p['members']):
                bad.append(f'member {t["SerialNumber"]} not listed')
            continue
        w = f'member {t["SerialNumber"]}'
        eq(w + ' size', t['Size'], m['Size'])
        eq(w + ' model', t['FriendlyName'], m['FriendlyName'])
        want_h = t['HealthStatus']
        want_o = t['OperationalStatus']
        if stale and m['OperationalStatus'] == 'Stale':
            want_h, want_o = 'Warning', 'Stale'
        eq(w + ' health', want_h, m['HealthStatus'])
        eq(w + ' status', want_o, m['OperationalStatus'])
        # Windows counts the disk outside the data area as allocated
        if t['OperationalStatus'] == 'OK':
            eq(w + ' allocated', t['AllocatedSize'],
               m['ExtentBytes'] + m['Size'] - m['DataAreaSize'])
    eq('member sizes', sorted(t['Size'] for t in tm),
       sorted(m['Size'] for m in p['members']))
    eq('retired devices', stale if not any(
        m['OperationalStatus'] == 'Stale' for m in p['members']) else 0,
       len(p['retired_devices']))

    # the user's virtual disk
    vds = [v for v in p['virtual_disks'] if not v['Internal']]
    eq('virtual disk count', 1, len(vds))
    if vds:
        v, tv = vds[0], truth['virtual_disk']
        eq('vd name', tv['FriendlyName'], v['FriendlyName'])
        eq('vd UniqueId', tv['UniqueId'], guid_le(v['UniqueId']))
        for k in ('Size', 'AllocatedSize', 'ResiliencySettingName',
                  'NumberOfDataCopies', 'PhysicalDiskRedundancy',
                  'NumberOfColumns', 'Interleave', 'ProvisioningType',
                  'HealthStatus'):
            eq('vd ' + k, tv[k], v[k])
    for b in bad:
        print(b)
    return 1 if bad else 0


sys.exit(main())
