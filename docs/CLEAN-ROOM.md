# How linux-storage-spaces was made: the clean-room process

Microsoft does not publish the on-disk format of Storage Spaces.
linux-storage-spaces reads it from a format specification written for this
project in a clean-room process, so that no Microsoft code, and no code of
other projects, could find its way into it. The aim is interoperability:
reading pools that Windows wrote, on Linux. It follows the same process as
its sister project linux-refs.

## Two tracks

The work was split into two tracks, run as separate working sessions, each
with its own workspace and its own rules.

**The reverse-engineering track** studied the format and wrote down facts.
Its sources:

- pools made by Windows in a scripted lab (Server 2016 to 2025, Windows 10
  and 11; every layout; pools with missing, returning and replaced members),
  and the differences between captures before and after a controlled
  change;
- Microsoft's Storage Spaces driver, analysed with its public symbols;
- published sources where they exist.

Its only output into the project is a format specification that is not
published (and the scripts of the pool lab). Every fact there is written
in our own words, as tables and prose, never as code and never as a
paraphrase of decompiled code line by line.

**The implementation track** wrote all the code: the library, the tools
and the device-mapper target. It worked only from the format
specification and the project's own feature specifications. It never read
the reverse-engineering workspace, decompiled code, Microsoft binaries or
the source of other Storage Spaces implementations.

When the implementation track needed a fact that was missing or unclear,
it did not work it out itself: it asked in a questions file kept with the
specification, stopped that part of the work, and the reverse-engineering
track answered by extending the specification. Until then the code refused
the case.

## Every fact carries its evidence

Each fact has a stable identifier (`F-<AREA>-<NNN>`, for example
`F-MAP-013`), the Windows versions it applies to, its evidence (lab pools,
experiments, driver build and function, or a published source) and a
confidence level:

| Level | Meaning |
|---|---|
| **V**, verified | confirmed on pools made by Windows |
| **D**, driver-only | seen in the driver only |
| **H**, hypothesis | from a public source or a single observation |

Code paths that return data rely only on verified facts. The code cites
its facts by identifier (and the feature specifications as "spec NNN",
the questions to the reverse-engineering track as "Q-NNN"), so every rule
in the code can be traced to the specification, and every fact to its
evidence. The specification itself is not published.

## What the repository does not contain

- No Microsoft code, binaries or symbol files, and no decompiled code.
- No disk images made by Windows: the lab pools, their manifests and the
  lab that makes them stay private.
- No real data: every file name and file content in the tests and the lab
  data sets is invented.

## Windows as the reference

Inside each lab VM, a script builds a pool, writes an invented, seeded data
set to a volume on each virtual disk and records Windows' own view: the
pool, its members, the virtual disks with their physical extents
(`truth.json`), and a manifest of every file on the volume. The tools are
tested against both: `sspaces-info` against Windows' view, and every
virtual disk, read through the library, nbd and the kernel target, file by
file against the manifest.
