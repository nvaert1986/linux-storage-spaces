#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
#
# itest-read.sh - every lab space read in full through libsspaces (spec
# 002) into a sparse image, and the file system on it checked against the
# pool's manifest with linux-refs' refs-cat (every file byte-identical).
# Degraded pools are read without their missing member, and again with
# their stale member given: its old data must never be returned (equal,
# or EIO because a row or copy no longer matches: "stale data detected").
#
# Also the power cut case spc013 (Q-015, F-MAP-008): a parity space whose
# write-back cache had never written a checkpoint when the power was cut
# (cut-disk*.raw; 1.0.1 refused it as a damaged cache) must read, every file
# equal to the manifest and to what Windows' images after its next boot
# (disk*.raw) give. Skipped while the images are absent.
#
# Usage: tests/lab/itest-read.sh BUILD_DIR [POOL...] [spc013]
#   LAB_CACHE_DIR  the lab cache (default /mnt/vm/linux-storage-spaces/cache)
#   SPC013_DIR     the power cut case's images (default $LAB_CACHE_DIR/spc013)
#   WORK_DIR       where the space images go (default .../work)
#   REFS_DIR       the linux-refs checkout (default ~/Projects/linux-refs)
set -u
b=${1:?usage: itest-read.sh BUILD_DIR [POOL...]}
shift
cache=${LAB_CACHE_DIR:-/mnt/vm/linux-storage-spaces/cache}
dir=$cache/spaces
work=${WORK_DIR:-${cache%/cache}/work}
refs=${REFS_DIR:-$HOME/Projects/linux-refs}
cat=$refs/userspace/build/refs-cat
check=$refs/tests/lab/compression-check.py
mkdir -p "$work"
pass=0 fail=0 refused=0 detected=0

run() {	# name stale(0/1) disks...
	local name=$1 stale=$2 img=$work/space.img
	shift 2
	rm -f "$img"
	if ! "$b/readspace" "$img" "$@" 2>"$work/err"; then
		# with a stale member given, old data must be caught, not read
		if [ "$stale" = 1 ] &&
		   grep -q "does not match its parity\|copies differ" "$work/err"; then
			echo "ok   $name: stale data detected ($(grep -o 'group unit.*' "$work/err" | head -1))"
			detected=$((detected + 1))
		# refused by design: a mirror's dirty regions after a power cut
		# (POOL-030; read per copy with --copy N), and readspace reads
		# a pool with one user space only (POOL-032 has two)
		elif grep -q "not read yet\|(Q-0[0-9][0-9])\|dirty regions; its copies may differ\|[0-9] user spaces" "$work/err"; then
			echo "skip $name: $(head -1 "$work/err")"
			refused=$((refused + 1))
		else
			echo "FAIL $name: $(head -2 "$work/err")"
			fail=$((fail + 1))
		fi
		return
	fi
	if out=$(python3 -I "$check" --refused 0 "$cat" "$p/manifest.json" \
		"$img" 2>&1); then
		echo "ok   $name: ${out#compression-check: }"
		pass=$((pass + 1))
	else
		echo "FAIL $name: $out"
		fail=$((fail + 1))
	fi
	rm -f "$img"
}

# the file data of every manifest file on image $2, one "HASH  PATH" line each
file_hashes() {	# manifest image
	local paths
	mapfile -t paths < <(python3 -I -c '
import json, sys
for e in json.load(open(sys.argv[1], encoding="utf-8-sig"))["entries"]:
    if e["type"] == "file":
        print(e["path"])' "$1")
	"$cat" --sha256 "$2" "${paths[@]}"
}

# Q-015: the cut images read, equal to the manifest and to the after-boot ones
powercut() {
	local d=${SPC013_DIR:-$cache/spc013}
	local cut=$work/spc013-cut.img after=$work/spc013-after.img out
	local name="spc013 power cut, no checkpoint (Q-015)"

	if [ ! -e "$d/cut-disk1.raw" ] || [ ! -f "$d/manifest.json" ]; then
		echo "skip $name: no images in $d (SPC013_DIR)"
		return
	fi
	rm -f "$cut" "$after"
	if ! "$b/readspace" "$cut" "$d"/cut-disk[0-9].raw 2>"$work/err"; then
		echo "FAIL $name: $(head -2 "$work/err")"
		fail=$((fail + 1))
		return
	fi
	if ! out=$(python3 -I "$check" --refused 0 "$cat" "$d/manifest.json" \
		"$cut" 2>&1); then
		echo "FAIL $name: $out"
		fail=$((fail + 1))
		rm -f "$cut"
		return
	fi
	echo "ok   $name: read; ${out#compression-check: }"
	pass=$((pass + 1))
	if [ ! -e "$d/disk1.raw" ]; then
		echo "skip $name: after-boot images (disk*.raw) absent, comparison pending"
		rm -f "$cut"
		return
	fi
	name="spc013 cut equal to after boot"
	if ! "$b/readspace" "$after" "$d"/disk[0-9].raw 2>"$work/err"; then
		echo "FAIL $name: after-boot images: $(head -2 "$work/err")"
		fail=$((fail + 1))
	elif ! file_hashes "$d/manifest.json" "$cut" >"$work/cut.sha" ||
	     ! file_hashes "$d/manifest.json" "$after" >"$work/after.sha"; then
		echo "FAIL $name: refs-cat failed"
		fail=$((fail + 1))
	elif ! cmp -s "$work/cut.sha" "$work/after.sha"; then
		echo "FAIL $name: $(diff "$work/cut.sha" "$work/after.sha" | grep -c '^<') files differ"
		fail=$((fail + 1))
	else
		echo "ok   $name: $(wc -l <"$work/cut.sha") files equal"
		pass=$((pass + 1))
	fi
	rm -f "$cut" "$after" "$work/cut.sha" "$work/after.sha"
}

pools=()
cutcase=0
for a in "$@"; do
	if [ "$a" = spc013 ]; then
		cutcase=1
	else
		pools+=("$a")
	fi
done
if [ $# -eq 0 ]; then
	pools=("$dir"/pool[0-9][0-9][0-9])
	cutcase=1
fi
for p in "${pools[@]}"; do
	[ -d "$p" ] || p=$dir/$p
	n=${p##*/}
	[ -f "$p/manifest.json" ] || continue
	disks=("$p"/disk*.raw)
	stale=("$p"/stale-disk*.raw)
	run "$n" 0 "${disks[@]}"
	[ -e "${stale[0]}" ] &&
		run "$n + stale member" 1 "${disks[@]}" "${stale[@]}"
done
[ "$cutcase" = 1 ] && powercut
echo "itest-read: $pass equal, $detected stale data detected, $fail failed, $refused refused (open questions)"
[ "$fail" -eq 0 ]
