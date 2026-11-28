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
# Usage: tests/lab/itest-read.sh BUILD_DIR [POOL...]
#   LAB_CACHE_DIR  the lab cache (default /mnt/vm/linux-storage-spaces/cache)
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

pools=("$@")
[ ${#pools[@]} -eq 0 ] && pools=("$dir"/pool[0-9][0-9][0-9])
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
echo "itest-read: $pass equal, $detected stale data detected, $fail failed, $refused refused (open questions)"
[ "$fail" -eq 0 ]
