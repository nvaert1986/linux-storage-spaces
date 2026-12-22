# linux-storage-spaces 2.0.0-beta1 release notes (pre-release)

Release date: 2026-12-22. Release gate: passed on eb6f931 (checks: every
lab suite with itest-write and itest-table, and on each of the four test
kernels (Linux 6.18.64, 6.18.64 with KASAN, 7.3.5 and 7.4) itest-kernel,
itest-kernel-write and itest-kernel-replay; fuzz: the seven harnesses,
an hour each, no findings).

A pre-release (beta): keep a copy of data that matters. The read-only
1.x line (1.0.3) stays the recommended version for reading pools; this
pre-release adds writing. linux-refs 2.0.0-beta6 and later write ReFS
volumes on such spaces; linux-refs does not need linux-storage-spaces
otherwise.

New: writes to simple and mirror spaces (spec 005):
- **`sspaces-export --read-write`** serves a simple space, or a two- or
  three-way mirror of one column, writable over nbd: every write reaches
  every copy before it is answered, FUA and flush reach every member, no
  trim. **`sspaces-setup --read-write`** creates the same as a writable
  `dm-sspaces` device (table version 2; target `sspaces` version 2.0.0, module 2.0.0-beta1).
- **Explicit and checked.** Read-write is used only with `--read-write`,
  and only when every condition holds: one of the pool versions the facts
  cover (Server 2016 to 2025, Windows 10 22H2, Windows 11 24H2), every
  member holding the space present and current, the database copies
  committed and equal, no tiers, cache or journal, exactly one extent per
  column and copy, the logical sector size 512 or 4096. A refusal names
  the condition and exits with 3; the space still reads.
- **Crash safety.** A mirror's dirty region table marks every group before
  its first write (both slots on every copy, durable) and is cleared only
  after a flush made the copies durable. A read-write setup copies copy 0
  over the other copies of every marked group, or of every group when a
  slot is torn, before it accepts writes. A clean release (nbd
  disconnect, exit, SIGTERM, dm suspend or removal) leaves count 0 in
  every slot.
- **Choosing the source copy.** `--compare-copies` compares and repairs
  every group on request, from copy 0 or, with `--source-copy N`, from
  copy N.
- **Per-copy views.** `--copy-views` adds read-only views of each copy
  beside the writable space: devices `NAME-c0` to `NAME-c2` (target
  `sspaces-copy` 1.0.0) or the nbd exports `copy0` to `copy2`. A view
  reads its own copy without comparing, never during a write in flight,
  and never repairs; `sspaces-setup --remove NAME` removes the views with
  the space.
- **Thin spaces** are written inside the slabs Windows allocated; a
  write beyond them fails with ENOSPC and writes nothing.
- **Members opened exclusively** (a second writer gets EBUSY). Windows or
  any other host must not use the pool at the same time; this cannot be
  detected. After a crash of a Linux writer, set the pool up read-write
  on Linux once before Windows uses it.
- **`sspaces-check`** gives every virtual disk a read-write verdict, and
  reports the dirty region table slot by slot (below).

Checked by Windows: pools written on Linux (ReFS through the linux-refs
driver on the writable `dm-sspaces` device), then attached to the
Windows that made them; each time the pool, space and members Healthy,
no storage job, every file equal to the Linux manifest, and the members
consistent with the table at count 0:
- pool002, two-way mirror, Server 2025; also after the guest's ReFS
  Data Integrity Scan (0 bytes repaired);
- pool003, three-way mirror, Server 2025 (Data Integrity Scan: 0 bytes
  repaired);
- pool019, two-way mirror, Server 2022 (Data Integrity Scan: 0 bytes
  repaired);
- pool001, simple fixed, Server 2025;
- pool028, thin simple, Server 2025: written inside the allocated slabs;
  a write past them failed with ENOSPC, and Windows still read the pool
  Healthy;
- the marks cycle on pool002: the Linux machine killed during writes
  left two marked groups; `sspaces-export --read-write` brought them in
  step from copy 0 and released the table clean; Windows Healthy, every
  fsynced file intact;
- `--source-copy` on pool002: copy 0 of a page damaged on purpose,
  `--compare-copies --source-copy 1` repaired it from copy 1; Windows
  Healthy, its scrub repaired 0 bytes.

Tested on Linux (the release gate): copies of every lab pool written
through `sspaces-export` (granted spaces) or refused with exit 3 and left
unchanged (the others); crafted torn, invalid and marked table slots
brought in step; the per-copy views; the kernel target under KASAN and
lockdep (writes, a failing member, views, refusals, a duplicate
instance id); a crash replayed write by write with dm-log-writes at
every point; libFuzzer on the table slot parser, the read-write check
and the per-copy view's read.

Known limits of the beta:
- Several combinations are verified with Windows only on some versions
  (the second unchanged table entry and the repeated single group of a
  one-group space: Server 2019; three-way and thin writes on some
  versions); they are checked on every version before 2.0.0 (TR-008).
  The Windows checks so far are of Server 2025 and 2022 pools.
- Crash tests so far kill the Linux machine during writes; kills during
  the marking, the resync and the clearing, and Windows opening the
  pool directly after a crash, are tested before 2.0.0.
- The space metadata store is checked on Server 2025 pools only, where
  its format is known.
- No discard and no write zeroes; no growth of thin spaces (2.1); no
  writes to parity, tiered or multi-column mirror spaces.

Changed for reading:
- **Pools with storage tier definitions are read.** The pool-wide
  templates that `New-StorageTier` adds (tier records whose parent is 0)
  are ignored as the format facts describe (F-DB-008), instead of refusing
  the whole pool with "tier of an unknown space". A space that uses
  storage tiers itself (mirror-accelerated parity) is still refused, now
  with the message "space with storage tiers": its read path is not in
  the facts yet.
- **sspaces-check reports a mirror's dirty region table slot by slot.**
  For every copy of the table space, slot A and slot B: valid or why not,
  sequence, count, the marked groups and which slot Windows would take.
  Marks and torn slots are a warning with what to do; an entry that names
  no group is an error. The table space is no longer row-checked through
  the compared reader, so table copies that differ are reported per copy
  and not as damage, and a mirror with marks now has its data rows
  checked as well. Every virtual disk also gets a read-write verdict
  (information).
  A slot on a missing member is reported as not read (read-write is
  refused until the member is back), not as torn.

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
