#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
#
# itest-table.sh - the device-mapper table round trip (spec 003): for
# every lab space, the table text that sspaces-setup gives the kernel is
# parsed by the shared engine's parser (ssc_parse) and the space read
# through the members named in it; the result must equal the library's
# read byte for byte (which itest-read checks against the manifests).
#
# Spec 005 T022: the same for the version 2 table that sspaces-setup
# --table --read-write prints (the dry view: nothing is written; a space
# the read-write check refuses exits 3 and is reported, not failed), and
# for a mirror its view tables (--copy-views, target sspaces-copy): each
# parsed by ssc_parse_copy, naming the version 2 instance, and read
# through ssc_read_copy equal to the library's read of that copy alone.
# A view line with another instance id must be refused.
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
	run_v2 "$name" "$@"
}

# T022: the version 2 table and the view tables of a space read above
run_v2() {	# name disks...
	local name=$1 rc copies c t=$work/table2.txt
	shift
	"$b/sspaces-setup" --table --read-write "$@" >"$t" 2>"$work/err"
	rc=$?
	if [ "$rc" -eq 3 ]; then
		echo "skip $name v2: read-write refused ($(head -1 "$work/err" | cut -c16-110))"
		return
	elif [ "$rc" -ne 0 ] || ! grep -q '^0 [0-9]* sspaces 2 ' "$t"; then
		echo "FAIL $name v2: sspaces-setup --table --read-write exited $rc: $(head -1 "$work/err")"
		fail=$((fail + 1))
		return
	fi
	rm -f "$work/table.img"
	if "$b/readspace" --table-file "$t" "$work/table.img" "$@" \
		2>"$work/err" && cmp -s "$work/lib.img" "$work/table.img"; then
		echo "ok   $name v2"
		pass=$((pass + 1))
	else
		echo "FAIL $name v2: $(head -2 "$work/err")"
		fail=$((fail + 1))
		return
	fi
	# the copies of a mirror: the version 2 line's eighth field
	copies=$(awk 'NR == 1 { print $8 }' "$t")
	[ "${copies:-1}" -ge 2 ] || return
	if ! "$b/sspaces-setup" --table --read-write --copy-views "$@" \
		>"$t" 2>"$work/err" ||
	   [ "$(grep -c ' sspaces-copy 1 ' "$t")" -ne "$copies" ]; then
		echo "FAIL $name views: no $copies view tables: $(head -1 "$work/err")"
		fail=$((fail + 1))
		return
	fi
	for ((c = 0; c < copies; c++)); do
		rm -f "$work/lib.img" "$work/table.img"
		if "$b/readspace" --copy "$c" "$work/lib.img" "$@" \
			2>"$work/err" &&
		   "$b/readspace" --table-file "$t" --view "$c" \
			"$work/table.img" "$@" 2>>"$work/err" &&
		   cmp -s "$work/lib.img" "$work/table.img"; then
			continue
		fi
		echo "FAIL $name view $c: $(head -2 "$work/err")"
		fail=$((fail + 1))
		return
	done
	# a view line naming another instance is refused
	sed -i 's/ sspaces-copy 1 [0-9a-f]* / sspaces-copy 1 0123456789abcdef0123456789abcdef /' "$t"
	if "$b/readspace" --table-file "$t" --view 0 "$work/table.img" "$@" \
		2>/dev/null; then
		echo "FAIL $name views: a view table of another instance was read"
		fail=$((fail + 1))
		return
	fi
	echo "ok   $name views ($copies copies, each equal to the library's copy, another id refused)"
	pass=$((pass + 1))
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
rm -f "$work/lib.img" "$work/table.img" "$work/table2.txt"
echo "itest-table: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
