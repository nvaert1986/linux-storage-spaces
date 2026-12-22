# linux-storage-spaces

Read Microsoft Storage Spaces pools on Linux, and (from 2.0) write to
their simple and mirror spaces.

Storage Spaces is the volume manager of Windows Server and Windows 10 and
11: it pools several disks and carves virtual disks out of them (simple,
mirror or parity). linux-storage-spaces assembles those virtual disks from
the member disks on Linux, so any Linux file system driver can read what
Windows put on them: ReFS (through linux-refs), NTFS (ntfs3, ntfs-3g) or
anything else. It comes as:

- **`sspaces-info`**: lists the pools on a set of disks or images, their
  members (present, missing, stale), virtual disks, layout and health;
- **`sspaces-export`**: serves a virtual disk over nbd, no kernel module
  needed: read-only by default, writable with `--read-write` (2.0);
- **`sspaces-check`**: checks a pool's metadata and redundancy, with
  fsck-style exit codes;
- **`dm-sspaces`** + **`sspaces-setup`**: a device-mapper target that maps
  a virtual disk as `/dev/mapper/NAME` (Linux 6.18 or newer): read-only
  by default, writable with `--read-write` (2.0).

The tools and the kernel target share one read engine, so they see a pool
the same way.

**Status:** 2.0.0-beta1 (pre-release: writes to simple and mirror
spaces, [RELEASE-NOTES.md](RELEASE-NOTES.md)); the latest read-only
release stays 1.0.3.

## Safe by design

- **It writes only when asked.** Without `--read-write` member disks are
  opened read-only and nothing is ever written to them. With it, a space
  is written only when every condition of the read-write check holds
  (pool version, layout, every member present and current, the mirror's
  dirty region table); anything else is refused with a message naming
  the condition (exit status 3), and the space can still be read.
- **Writes are crash safe.** A mirror's dirty region table marks a group
  before its first write and is cleared only when every copy is durable,
  in the form Windows itself reads and acts on; a later read-write setup
  brings marked copies in step from copy 0. Windows (or any other host)
  must not use the pool at the same time: that cannot be detected.
- **It never guesses.** Every read compares the mirror copies it has and
  checks parity rows against their parity. Data that cannot be read with
  certainty is an I/O error, never a guess. Pool metadata outside what is
  known of the format is refused with a message.
- **It expects broken disks.** Damaged or deliberately malformed pools give
  errors, not crashes: every parser is fuzzed, and the kernel target is
  tested under KASAN.

## Quick start

```sh
make                                   # library, tools, unit tests

build/sspaces-info /dev/sdb /dev/sdc /dev/sdd

# through nbd (no kernel module)
build/sspaces-export --socket /run/space.sock /dev/sdb /dev/sdc /dev/sdd &
nbd-client -unix /run/space.sock /dev/nbd0 -readonly
mount -o ro /dev/nbd0p2 /mnt          # its data partition; or refs-ls /dev/nbd0

# through device-mapper (as root, the module built with make kmod)
insmod dm/dm-sspaces.ko
build/sspaces-setup /dev/sdb /dev/sdc /dev/sdd   # /dev/mapper/<space>
```

Disk images work too: attach them read-only first (`losetup -r` for
`sspaces-setup`; `sspaces-export` reads image files directly). Each tool
has a manual page in [man/](man/).

## Writing (2.0)

Simple spaces and two- or three-way mirrors of one column can be written,
through nbd or device-mapper, only with `--read-write`. Windows, or any
other host, must not use the pool at the same time: that cannot be
detected. Keep a copy of data that matters; 2.0 is in beta.

```sh
build/sspaces-check /dev/sdb /dev/sdc /dev/sdd      # "read-write verdict" per virtual disk

build/sspaces-export --read-write --socket /run/space.sock /dev/sdb /dev/sdc /dev/sdd &
nbd-client -unix /run/space.sock /dev/nbd0

build/sspaces-setup --read-write /dev/sdb /dev/sdc /dev/sdd   # as root
build/sspaces-setup --remove <space>                         # a clean release
```

- **Checked before anything is written.** The pool version, the layout,
  every member present and current, the committed database and the
  mirror's dirty region table must all be as the facts describe. Anything
  else is refused with a message naming the condition and exit status 3;
  the space still reads. The members are opened exclusively.
- **Mirrors stay in step.** Every write reaches every copy before it is
  answered; FUA and flush reach every member. Before its first write to
  an extent group, the dirty region table marks that group on every
  copy, the way Windows does; a clean release (nbd disconnect, SIGTERM,
  `--remove`, dm suspend) clears it.
- **After a crash or power cut** during writes, set the pool up
  read-write on Linux once (export or setup, then release it) before
  Windows uses it: the setup copies copy 0 over the other copies of every
  marked group first. `sspaces-check` shows what is marked.
- **Choosing the good copy.** `--compare-copies` compares every group and
  repairs differences from copy 0; with `--source-copy N` from copy N
  instead. To find out which copy is right, look at each copy first:
  `--copy-views` adds read-only per-copy views beside the writable
  device (`/dev/mapper/<name>-c0`, `-c1`, `-c2`, or the nbd exports
  `copy0`, `copy1`, `copy2`), which a file system's own checks can read.
- **Thin spaces** are written inside the parts Windows has already
  allocated; a write beyond them fails with "no space left on device"
  (ENOSPC). Growing a thin space is planned for 2.1.
- No discard and no write zeroes. Parity, tiered and multi-column mirror
  spaces are read but not written.

## What it reads

| | |
|---|---|
| Windows | Server 2016, 2019, 2022, 2025; Windows 10 22H2, Windows 11 24H2 |
| Layouts | simple, two- and three-way mirror, single and dual parity; fixed and thin provisioning |
| Parity's newest writes | taken from the write-back cache (Server 2025, Windows 11) or the parity journal (Server 2016 to 2022, Windows 10) |
| Degraded pools | missing members are rebuilt from mirror copies or parity where the layout allows |
| Members that were away | their stale data is never read: what Windows marked as not in step is rebuilt, and every read checks the redundancy it has |
| Mirror copies that differ | an I/O error for that range; `sspaces-check` names the ranges, and `--copy N` reads one copy on its own so the file system's own checks can tell which copy is right |

## What it does not do (yet)

It writes simple and mirror spaces only (from 2.0; parity is planned for
2.1, and thin spaces are written only inside the space Windows already
allocated). Mirrors of more than one column or with more than 1021
extent groups are read but not written. Tiered spaces and Storage Spaces
Direct are not supported (reading them may come in a future 1.2.x,
unlikely). Pools whose metadata uses anything outside the known format
are refused, not guessed at.

## How it was made and tested

The on-disk format is not published by Microsoft. It was worked out in a
clean-room process: one team wrote down facts about the format, a separate
team wrote all the code from those facts alone
([docs/CLEAN-ROOM.md](docs/CLEAN-ROOM.md)).

Every test pool was made by Windows in a lab, and every virtual disk is
compared byte for byte, file by file, with what Windows itself recorded
when it made the pool, through the tools, nbd and the kernel target (on
Linux 6.18 with and without KASAN, and 7.3). Writes (2.0) are tested on
copies of the lab pools through nbd and the kernel target, with crashes
replayed write by write (dm-log-writes) and the Linux machine killed
during writes; afterwards Windows itself must read the written pools as
healthy, with every file intact. The details, and how to repeat them,
are in [docs/TESTING.md](docs/TESTING.md).

linux-storage-spaces was written with the assistance of Claude AI (Anthropic).

## Documentation

| Document | For |
|---|---|
| [man/](man/) | The tools and their options |
| [RELEASE-NOTES.md](RELEASE-NOTES.md) | What is in this release, known limits |
| [docs/TESTING.md](docs/TESTING.md) | How it was tested, and how to repeat it |
| [docs/CLEAN-ROOM.md](docs/CLEAN-ROOM.md) | How it was made |
| [SECURITY.md](SECURITY.md) | Reporting a security problem |

## Building and testing

```sh
make            # library, tools, unit tests
make kmod       # dm-sspaces.ko (KDIR=... for another kernel)
make fuzz       # libFuzzer harnesses (clang)
make quality    # checkpatch --strict
```

## Roadmap

| Release | Contents |
|---|---|
| 1.x | Read-only: the tools above (1.x stays the reading line) |
| 2.0 | Writes to simple and mirror spaces (2.0.0-beta1, pre-release; linux-refs 2.0.0-beta6 and later write ReFS on them) |
| 2.1 | Writes to parity spaces, the write-back cache, thin growth |
| 1.2.x (unlikely) | Reading tiered spaces and Storage Spaces Direct |
| 2.2 (unlikely) | Writing tiered spaces |

## Legal

linux-storage-spaces is free software under the GNU General Public License
version 2 only ([COPYING](COPYING)). **Use it at your own risk:** it comes
with no warranty of any kind (sections 11 and 12 of the licence), and the
authors are not liable for any damage or loss of data. Without
`--read-write` it never writes to a disk; with it, it writes to the
member disks you gave it. Keep your own copy of data that matters.

linux-storage-spaces is an independent project. It is not affiliated with,
endorsed by or supported by Microsoft. Microsoft, Windows, Windows Server
and Storage Spaces are trademarks of the Microsoft group of companies,
used here only to name the technology and the systems it works with.

The repository contains no Microsoft code, no Microsoft binaries or
symbols, no decompiled code and no disk images made by Windows. The test
pools are made in a private lab of Windows machines; neither the pools nor
the lab are published, and all test data is invented.
