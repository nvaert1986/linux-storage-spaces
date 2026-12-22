# Lab checks

The checks in this folder compare linux-storage-spaces with pools made by
Windows. The pools themselves (member-disk images captured from Windows
lab machines) are not published; the scripts run on any pool folder laid
out as below.

`$LAB_CACHE_DIR/spaces/poolNNN/` (default
`/mnt/vm/linux-storage-spaces/cache/spaces`):

| File | Contents |
|---|---|
| `disk<N>.raw` | the member disks present when the pool was captured (sparse raw images) |
| `stale-disk<N>.raw` | a member that was away while the pool changed (degraded and replaced scenarios) |
| `truth.json` | Windows' own view: the pool, its members, the virtual disks and their physical extents |
| `manifest.json` | every file of the volume on the virtual disk: path, size, SHA-256 of every stream, attributes, timestamps (the manifest format of linux-refs) |
| `meta.json` | the scenario: `degraded`, `replaced` |

| Script | Make target | What it checks |
|---|---|---|
| `itest.sh` + `check.py` | `make itest` | `sspaces-info --json` against `truth.json` (known, explained differences in `known.json`) |
| `itest-read.sh` | `make itest-read` | every space read in full through the library, every file equal to the manifest (through linux-refs' `refs-cat`) |
| `itest-check.sh` + `damage.py` | `make itest-check` | `sspaces-check` exit codes, and one changed byte reported at exactly its row |
| `itest-nbd.sh` | `make itest-nbd` | `sspaces-export`: `qemu-img` copies equal the direct read, writes refused |
| `itest-write.sh` + `nbd-write.py` | `make itest-write` | `sspaces-export --read-write` on sparse copies: granted spaces written over nbd, table clean after the release, the library reads every acknowledged write; refused spaces exit 3 with the members unchanged |
| `itest-table.sh` | `make itest-table` | the device-mapper table round trip through the shared read engine |
| `itest-kernel.sh` | `make itest-kernel` | `dm-sspaces` in QEMU test VMs (kernels from `tests/kernel/build-kernel.sh`) |
| `readspace.c` | | reads a space through the library (or a table) into a sparse image |

`itest-read.sh` also runs a power cut case (`spc013`, folder from
`SPC013_DIR`, default `$LAB_CACHE_DIR/spc013`): a parity space whose write-back cache had never written a
checkpoint when the power was cut (`cut-disk<N>.raw`) must read, with every
file equal to the manifest and to what the members after Windows' next boot
(`disk<N>.raw`) give. The case is skipped while the images are absent.

Every script refuses to write to the pool images: they are opened
read-only, and the damage tests work on copies.
