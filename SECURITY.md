# Security

## Reporting a problem

Please report security problems privately through GitHub's private
vulnerability reporting ("Report a vulnerability" on the repository's
Security tab), not in a public issue. Include the release or commit, the
kernel version for the device-mapper target, and if possible the smallest
set of member images that shows the problem (made from invented data,
never from disks holding real data). You will get an answer as soon as
possible; this is a volunteer project without a fixed response time.
Fixes are released first, then the problem is described in the release
notes.

## Supported releases

| Release | Security fixes |
|---|---|
| 1.0.x | yes, from 1.0.0 (the newest release) |

A security problem is fixed in the newest release series; please use it.

## Threat model

linux-storage-spaces reads disks it cannot trust: the disks of an unknown
machine, a damaged pool, or images crafted to attack the reader. The
device-mapper target does this inside the kernel, so the bar is that no
pool, however malformed, may:

- crash, hang or panic the kernel, or make it loop or allocate without
  bound;
- read or write memory outside its buffers, leak kernel memory to user
  space, or trigger undefined behaviour;
- make the target or the tools return data that is not on the disks as
  Windows laid it out (wrong data is a bug even without a crash);
- make anything write to a member disk.

The same holds for the tools in user space. The pool metadata is parsed
in user space (`sspaces-setup`); the kernel target receives only the
resulting table and checks every value of it again.

Out of scope: an attacker who can already load kernel modules or write to
the member disks while they are mapped (a disk that changes or disappears
underneath a mapping can make reads fail, which must still not crash the
kernel).

How it was tested against this: [docs/TESTING.md](docs/TESTING.md).

## Pools you do not trust

Prefer `sspaces-export` (nbd) for pools of unknown origin: a bug there
stays in a user process. For the device-mapper target, use a disposable
virtual machine where you can.
