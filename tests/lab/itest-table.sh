#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
#
# itest-table.sh - the device-mapper table round trip (spec 003): for
# every lab space, the table text that sspaces-setup gives the kernel is
# parsed by the shared engine's parser (ssc_parse) and the space read
# through the members named in it; the result must equal the library's
# read byte for byte (which itest-read checks against the manifests).
#
# Usage: tests/lab/itest-table.sh BUILD_DIR [POOL...]
set -u
b=${1:?usage: itest-table.sh BUILD_DIR [POOL...]}
shift
cache=${LAB_CACHE_DIR:-/mnt/vm/linux-storage-spaces/cache}
dir=$cache/spaces
work=${WORK_DIR:-${cache%/cache}/work}
mkdir -p "$work"
pass=0 fail=0

run() {	# name disks...
	local name=$1
	shift
	rm -f "$work/lib.img" "$work/table.img"
	if ! "$b/readspace" "$work/lib.img" "$@" 2>/dev/null; then
		echo "skip $name: the library refuses it"
		return
	fi
	if "$b/readspace" --via-table "$work/table.img" "$@" \
		2>"$work/err" && cmp -s "$work/lib.img" "$work/table.img"; then
		echo "ok   $name"
		pass=$((pass + 1))
	else
		echo "FAIL $name: $(head -2 "$work/err")"
		fail=$((fail + 1))
	fi
}

pools=("$@")
[ ${#pools[@]} -eq 0 ] && pools=("$dir"/pool[0-9][0-9][0-9])
for p in "${pools[@]}"; do
	[ -d "$p" ] || p=$dir/$p
	n=${p##*/}
	disks=("$p"/disk*.raw)
	stale=("$p"/stale-disk*.raw)
	run "$n" "${disks[@]}"
	[ -e "${stale[0]}" ] && run "$n + stale member" "${disks[@]}" "${stale[@]}"
done
rm -f "$work/lib.img" "$work/table.img"
echo "itest-table: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
