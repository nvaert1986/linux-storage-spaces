# linux-storage-spaces 1.0.0 release notes

Release date: 2026-11-26. Release gate: passed on commit
ed543f5 (2026-11-25), without exceptions. How it was tested:
[docs/TESTING.md](docs/TESTING.md).

The first release: read Microsoft Storage Spaces pools on Linux,
read-only.

## What is in 1.0.0

- **`sspaces-info`** lists the pools on a set of disks or images: the
  pool, its members (present, missing, stale), its virtual disks with
  their layout, size and health, as Windows reports them; `--json` uses
  the names of Windows' storage cmdlets.
- **`sspaces-export`** serves a virtual disk read-only over nbd (a Unix
  socket by default, TCP on request), no kernel module needed. Any Linux
  file system driver then reads the volume on it.
- **`sspaces-check`** checks a pool's metadata and its redundancy (mirror
  copies, parity rows), read-only, with fsck-style exit codes and JSON
  findings.
- **`dm-sspaces`** and **`sspaces-setup`**: a read-only device-mapper
  target (Linux 6.18 or newer) that maps a virtual disk as
  `/dev/mapper/NAME`. The pool metadata is parsed in user space; the
  kernel receives only the resulting table and checks every value of it
  again. The tools and the target share one read engine.

## What it reads

- Pools of Windows Server 2016, 2019, 2022 and 2025, Windows 10 22H2 and
  Windows 11 24H2.
- Simple, two- and three-way mirror, single and dual parity virtual disks;
  fixed and thin provisioning.
- Parity's newest writes: the write-back cache (Server 2025, Windows 11)
  and the parity journal (Server 2016 to 2022, Windows 10) are applied.
- Degraded pools: missing members are rebuilt from mirror copies or
  parity where the layout allows. A member that was away while the pool
  changed is never read where Windows marked it as not in step.

## Safety

- Nothing is ever written to a member disk; the target has no write path
  (writes fail).
- Every read compares the mirror copies it has and checks parity rows
  against their parity. Data that cannot be read with certainty is an I/O
  error, never a guess.
- **Mirror copies that differ:** that range fails with an I/O error.
  `sspaces-check` names the ranges; `--copy N` (`sspaces-export`,
  `sspaces-setup`) reads one copy on its own, so the file system's own
  checks (for ReFS: linux-refs' `refs-info --check` and its checksums)
  can tell which copy is right. Nothing picks a copy automatically.
- Pool metadata outside the known format is refused with a message.

## Known limits

- Read-only. Writes to simple and mirror spaces are planned for 1.1,
  parity for 1.2.
- Not supported: tiered spaces, Storage Spaces Direct, pools whose
  metadata uses anything outside the known format (refused, not guessed
  at).
- The device-mapper target needs Linux 6.18 or newer; tested on 6.18
  (with and without KASAN) and 7.3. `sspaces-export` works on any kernel
  with nbd.
- Disk images must be attached read-only first for `sspaces-setup`
  (`losetup -r`); `sspaces-export` reads image files directly.

## Building

`make` (the library, the tools and the unit tests), `make install`
(`PREFIX`, `DESTDIR`), `make kmod` (the kernel target; `KDIR=` for another
kernel). No dependencies besides a C compiler and the C library; the
kernel target needs the kernel's build tree.
