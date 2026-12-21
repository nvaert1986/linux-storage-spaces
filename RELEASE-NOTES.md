# linux-storage-spaces 1.0.3 release notes

Release date: 2026-12-21. Release gate: passed on 6239cf9 (checks and
fuzzing), with the two exceptions the owner decided for this release, as
for 1.0.2: the kernel tests run on the 6.18.64 module kernel only (the
fixes are in the user-space library and the checker; the kernel target
and the table it receives are unchanged), and fuzzing runs `fuzz_db`
(the pool parser) and `fuzz_overlay` (the space read path) for the full
time while `fuzz_rec` and `fuzz_table` run as 60-second smoke runs.
Results: every unit test and lab suite, compare-release --data against
1.0.2 identical except the intended pool030 check note, itest-kernel on
the 6.18.64 module; fuzz_db 214 million and fuzz_overlay 225 million
runs with no finding.

runs with no finding. After the gate only the version that the kernel
target reports changed (MODULE_VERSION and the target version, 1.0.0 to
1.0.3, so that modinfo and dmsetup targets name the release): the module
builds without warnings on Linux 6.18.64, 7.3.5 and 7.4.

Changed:
- **Linux 7.4.** The kernel target builds without warnings and passes
  its read tests on Linux 7.4 (released 2026-12-20), unchanged; tested
  on a representative set of the lab pools.
- **The kernel module reports 1.0.3.** `modinfo dm-sspaces` and
  `dmsetup targets` showed 1.0.0 in every release so far; they now name
  the release.

Fixed:
- **Pools with storage tier definitions were refused.** When
  `New-StorageTier` had added pool-wide tier templates (tier records that
  belong to no space), 1.0.2 refused the whole pool with "tier of an
  unknown space". These records are now ignored, as the format facts
  describe them, and the pool's spaces are read. A space that uses
  storage tiers itself (for example mirror-accelerated parity) is still
  refused, now with the message "space with storage tiers": its read path
  is not in the facts yet.
- **sspaces-check reported a mirror's dirty region table as damaged
  after a power cut.** The table's copies legitimately differ when the
  power went off during writes; 1.0.2 compared them like data, reported
  an error and left the mirror unchecked. Each copy of the table is now
  checked on its own (signature, count, checksum): copies that differ
  are a note naming the groups they mark, a slot that fails its checks is
  a warning, and the mirror's data is checked as usual. Reading such a
  mirror is refused as before ("dirty regions; its copies may differ"),
  now with that message instead of a compare error.

# linux-storage-spaces 1.0.2 release notes

Release date: 2026-12-04. Release gate: passed (checks on db44a73, fuzzing
on 7bd2779, which differs only in internal working notes; the later
commits change only these notes and the packaging versions), with two
exceptions the owner decided for this release: the kernel tests run on the 6.18.64
module kernel only (no KASAN and no 7.3.5 kernel: the fixes are in the
user-space parser and tools; the table the kernel target receives keeps
its format, and the dm target is unchanged), and fuzzing runs
`fuzz_overlay` for the full time while `fuzz_db`, `fuzz_rec` and
`fuzz_table` run as 60-second smoke runs. Results: 36,308 unit checks,
every lab suite (with the new power cut case), itest-kernel on the
6.18.64 module, `fuzz_overlay` 244 million runs with no finding.
tests/lab/compare-release.sh --data: all 128 outputs on the lab pools
identical to 1.0.1.

Fixed:
- **A parity space refused after a power cut although Windows reads it.**
  When the power went off before the write-back cache had ever written a
  checkpoint, 1.0.1 called the cache damaged. Windows then starts from an
  empty map and replays the cache's log from its first page; 1.0.2 does
  the same, accepting only the state the format facts describe (pages in
  order from the first slot, every page checksum valid, nothing after the
  last page) and refusing anything else as before. Tested with a power cut
  captured on Windows Server 2025: every file reads as Windows reads it
  after its next boot.

Robustness (from the 1.0.1 code review's remaining low findings):
- The write-back cache's line map uses hash lookups instead of a linear
  scan per entry (a crafted cache could keep the setup tools busy for a
  long time) and sizes each entry by its bitmap.
- A refused pool is left empty on every refusal path; device paths are
  copied instead of borrowed from the caller; the stale-copy lookup is a
  binary search; the CRC table is a constant (safe for threaded users).
- `sspaces-export` removes a socket left behind by a killed export (only
  when nothing listens on it) and lists export names in full.
- `sspaces-setup` makes relative member paths absolute and refuses paths
  with white space or a backslash before building the table, with a clear
  message, instead of a table the kernel rejects.

# linux-storage-spaces 1.0.1 release notes

Release date: 2026-11-28. Release gate: passed on commit 5b4bf17
(checks and fuzzing) during the night of 2026-11-27, with one documented
exception: the kernel tests (itest-kernel on 6.18.64 module, 6.18.64
KASAN and 7.3.5) were run again on b558286, which changes only the test
VM's init (a console line that kernel messages could split under load):
52 of 52 passed on each. A fix release after
independent code reviews of 1.0.0; tool output and the data of every
space on all 31 lab pools equal to 1.0.0.

Fixes:
- Kernel target: the constructor's error message no longer read after
  free (S1); members with 4096-byte sectors work (S10); a table too large
  for one dm table is refused with a message (S11, use sspaces-export);
  buffers charged to the loading process (S7); --remove only removes
  sspaces devices (L13).
- Reading: copies per column checked (S4; a repair caught halfway, three
  copies of two, still reads, F-MAP-011); a parity journal or cache is
  refused (S9); the write-back cache is replayed from the checkpoint's own
  sequence (older log pages could be replayed over a newer checkpoint),
  line offsets and reuse checked (L21), a partial last line accepted
  (L22); store copies and column records checked (L3, L5, L6, L15); a
  member whose database copy cannot be read shows as stale (L4).
- Scale: no quadratic work on large or crafted databases (S12) and thin
  spaces (S2, S3).
- Tools: sspaces-check --space with no match is not "consistent" (S5);
  FAILED names its cause (G1, T5); control characters escaped (S6);
  option values checked (L12); sspaces-export: handshake timeout,
  owner-only socket, NBD error codes (S8, L29, L30, L32, T1).

Tests: tests/lab/compare-release.sh (with --data), export-server.sh,
kernel itests for S1, S10 (4kn) and L13.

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
