# Testing linux-storage-spaces

Every test uses invented data, or lab pools made by Windows in a private
lab (see [CLEAN-ROOM.md](CLEAN-ROOM.md)). The pools' member images are
never in git or published; the lab checks read them from
`$LAB_CACHE_DIR/spaces/poolNNN/` (default
`/mnt/vm/linux-storage-spaces/cache`), each pool with Windows' own view
(`truth.json`), the files of the volume on the space (`manifest.json`) and
`meta.json` (scenario: degraded, replaced); the layout is described in
[tests/lab/README.md](../tests/lab/README.md). The lab covers 28 pools
(36 cases with the returning stale members): Server 2016, 2019, 2022 and
2025, Windows 10 22H2 and Windows 11 24H2; simple, two- and three-way
mirror, single and dual parity, fixed and thin; degraded, replaced and
returning members.

## Suites

| Command | What it checks | Needs |
|---|---|---|
| `make test` | unit tests on synthetic pools: scan, record tables, pool model, every read path (simple, mirror with its dirty region table, single and dual parity, cache, journal, stores and column records), the checker, GF(16) | nothing |
| `make fuzz` | libFuzzer harnesses: `fuzz_db` (member images, the whole scan), `fuzz_rec` (record tables), `fuzz_overlay` (cache and journal parsers), `fuzz_table` (the table parser the kernel runs, version 1 and 2 tables), `fuzz_drt` (the dirty region table's slots), `fuzz_rwcheck` (the read-write check), `fuzz_view` (a per-copy view's read: the suspect groups, then one copy's bytes, checked against a model of the members); `FUZZ_TIME` seconds each | clang |
| `make quality` | checkpatch `--strict` (the kernel code without the userspace exceptions) | a kernel tree's checkpatch.pl |
| `make itest` | `sspaces-info --json` against Windows' `truth.json` for every lab case (known differences listed in `tests/lab/known.json`) | lab |
| `make itest-read` | every lab space read in full through the library into a sparse image; every file of its manifest byte-identical through linux-refs' `refs-cat` | lab, linux-refs userspace tools (`REFS_DIR`) |
| `make itest-check` | `sspaces-check` exit codes per scenario, and one changed byte in a mirror, a single and a dual parity pool reported at exactly its row | lab |
| `make itest-nbd` | `sspaces-export` end to end: `qemu-img` copies of five spaces equal the direct read; `qemu-io` writes refused | lab, qemu |
| `make itest-table` | the device-mapper table round trip: the table text parsed by the shared engine and read through it equals the library's read; from 2.0 also the read-write (version 2) table and each per-copy view table, equal to the library's read of that copy | lab |
| `make itest-write` | 2.0: `sspaces-export --read-write` on sparse copies of every lab pool: a granted space written and read back (FUA, flush, ENOSPC on thin spaces), every copy equal and the dirty region table clean after the release; a refused space exits 3 with every member unchanged; on mirrors, crafted torn, invalid and marked table slots brought in step, and the per-copy views beside the writer, a flipped byte repaired with `--source-copy` | lab |
| `make itest-kernel` | `dm-sspaces` in QEMU VMs (`KERNEL_BUILD=`, a folder made by `tests/kernel/build-kernel.sh`): every lab case set up with `sspaces-setup` and hashed through `/dev/mapper`, equal to the library's read; a write must fail; a member that disappears while mapped; the module's KUnit suites; no kernel report | lab, qemu, KVM, test kernels |
| `make itest-kernel-write` | 2.0: `sspaces-setup --read-write` in the VMs: writes with flush and FUA, the table's marks, the per-copy views read while a writer runs, a failing member (EIO, marks kept), refusals by the target, removal in every order, simple, read-only and refused setups, a duplicate instance; on the host afterwards every copy equal, the table clean, and the same writes through `sspaces-export` byte-identical | lab, qemu, KVM, test kernels |
| `make itest-kernel-replay` | 2.0: a synthetic two-way mirror written in a VM under `dm-log-writes`; the log replayed on the host at every write, each cut set up read-write (its resync) and checked: copies equal, table clean, every acknowledged write present | qemu, KVM, test kernels |

## Test kernels

`tests/kernel/build-kernel.sh VERSION [module|kasan]` builds a minimal
kernel (tinyconfig plus `tests/kernel/config/`) with device-mapper and
the module, from the signature-checked tarballs that linux-refs keeps in
`/mnt/vm/linux-refs-kernels/src`, into
`/mnt/vm/linux-storage-spaces/kernels/build/VERSION-VARIANT`. Builds run
one at a time, at low priority. The module is never loaded on the host.

The VMs take the lab's VM lock shared (`/run/user/<uid>/linux-refs-vm.lock`:
QEMU beside QEMU, never beside VirtualBox).

## Results (2026-11-25)

| Suite | Result |
|---|---|
| `make test` | all pass (35,000+ checks) |
| `make itest` | 36 of 36 (one known item: POOL-028's truth.json was taken before the space went offline) |
| `make itest-read` | 36 of 36 byte-identical |
| `make itest-check` | 39 of 39 |
| `make itest-nbd` | 5 of 5 |
| `make itest-table` | 36 of 36 |
| `make itest-kernel` | 40 of 40 on 6.18.64, 6.18.64 KASAN and 7.3.5 |
| fuzzing | all four harnesses clean, 25 minutes x 8 workers each: `fuzz_db` 86 million runs, `fuzz_rec` 1.26 billion, `fuzz_overlay` 101 million, `fuzz_table` 3.6 million (it reads through the engine, so each run is slow); no crash, leak, timeout or out-of-memory |

## The 1.0.0 release gate (2026-11-25)

`scripts/release-gate.sh` on commit ed543f5, both parts passed, without
exceptions (later commits change packaging and documentation only):

- **checks:** the build and its 35,529 unit checks; `make quality`
  (checkpatch `--strict`); itest 36 of 36 equal to Windows' view;
  itest-read 36 of 36 byte-identical; itest-check 39 of 39; itest-nbd 5 of
  5; itest-table 36 of 36; the test kernels built for the commit and
  itest-kernel 40 of 40 on each of 6.18.64 (module), 6.18.64 under KASAN
  (`panic_on_warn`) and 7.3.5 (module): every lab case through
  `/dev/mapper`, writes refused, a member disappearing while mapped, the
  KUnit suite, no kernel report.
- **fuzz:** each harness one hour with 8 workers: `fuzz_db` 292 million
  runs, `fuzz_rec` 3.74 billion, `fuzz_overlay` 265 million, `fuzz_table`
  17.6 million (its parity rows are megabytes; the GF(16) and XOR byte
  loops are built without coverage instrumentation,
  `fuzz/coverage-ignore.txt`, and stay checked by AddressSanitizer); no
  crash, leak, timeout or out-of-memory.
- **Packages:** the Arch packages (tools and DKMS) built from the release
  tree, `check()` (the unit tests) passed, installed, and the DKMS module
  built for linux-lts 6.18.65 and linux 7.3.6; the Gentoo ebuilds built
  and installed as a normal user.

