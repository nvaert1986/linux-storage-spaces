# linux-storage-spaces

Read Microsoft Storage Spaces pools on Linux.

Storage Spaces is the volume manager of Windows Server and Windows 10 and
11: it pools several disks and carves virtual disks out of them (simple,
mirror or parity). linux-storage-spaces assembles those virtual disks from
the member disks on Linux, so any Linux file system driver can read what
Windows put on them: ReFS (through linux-refs), NTFS (ntfs3, ntfs-3g) or
anything else. It comes as:

- **`sspaces-info`**: lists the pools on a set of disks or images, their
  members (present, missing, stale), virtual disks, layout and health;
- **`sspaces-export`**: serves a virtual disk read-only over nbd, no
  kernel module needed;
- **`sspaces-check`**: checks a pool's metadata and redundancy, with
  fsck-style exit codes;
- **`dm-sspaces`** + **`sspaces-setup`**: a read-only device-mapper target
  that maps a virtual disk as `/dev/mapper/NAME` (Linux 6.18 or newer).

The tools and the kernel target share one read engine, so they see a pool
the same way.

**Status:** release 1.0.3 ([RELEASE-NOTES.md](RELEASE-NOTES.md)).

## Safe by design

- **It never writes.** Member disks are opened read-only and nothing is
  ever written to them; the device-mapper target has no write path.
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

It never writes (writes to simple and mirror spaces are planned for 1.1,
parity for 1.2). Tiered spaces and Storage Spaces Direct are not
supported. Pools whose metadata uses anything outside the known format are
refused, not guessed at.

## How it was made and tested

The on-disk format is not published by Microsoft. It was worked out in a
clean-room process: one team wrote down facts about the format, a separate
team wrote all the code from those facts alone
([docs/CLEAN-ROOM.md](docs/CLEAN-ROOM.md)).

Every test pool was made by Windows in a lab, and every virtual disk is
compared byte for byte, file by file, with what Windows itself recorded
when it made the pool, through the tools, nbd and the kernel target (on
Linux 6.18 with and without KASAN, 7.3, and 7.4). The details, and how to
repeat them, are in [docs/TESTING.md](docs/TESTING.md).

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
| 1.0 | Read-only: the tools above |
| 1.1 | Writes to simple and mirror spaces |
| 1.2 | Writes to parity spaces |
| later | Tiered spaces; Storage Spaces Direct |

## Legal

linux-storage-spaces is free software under the GNU General Public License
version 2 only ([COPYING](COPYING)). **Use it at your own risk:** it comes
with no warranty of any kind (sections 11 and 12 of the licence), and the
authors are not liable for any damage or loss of data. It never writes to
a disk, but keep your own copy of data that matters.

linux-storage-spaces is an independent project. It is not affiliated with,
endorsed by or supported by Microsoft. Microsoft, Windows, Windows Server
and Storage Spaces are trademarks of the Microsoft group of companies,
used here only to name the technology and the systems it works with.

The repository contains no Microsoft code, no Microsoft binaries or
symbols, no decompiled code and no disk images made by Windows. The test
pools are made in a private lab of Windows machines; neither the pools nor
the lab are published, and all test data is invented.
