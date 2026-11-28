#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
#
# itest-check.sh - sspaces-check on the lab pools (spec 004 SC-001):
# every pool exits as its scenario says (0 healthy or repaired, 4 a member
# missing or stale); then sparse copies of a mirror, a single and a dual
# parity pool with one byte changed in a column must report an error
# whose range holds exactly that row.
#
# Usage: tests/lab/itest-check.sh BUILD_DIR
set -u
b=${1:?usage: itest-check.sh BUILD_DIR}
cache=${LAB_CACHE_DIR:-/mnt/vm/linux-storage-spaces/cache}
dir=$cache/spaces
work=${WORK_DIR:-${cache%/cache}/work}/check
here=$(dirname "$0")
mkdir -p "$work"
pass=0 fail=0

expect() {	# name want-exit devices...
	local name=$1 want=$2 got
	shift 2
	"$b/sspaces-check" "$@" >"$work/out" 2>&1
	got=$?
	if [ "$got" = "$want" ]; then
		echo "ok   $name: exit $got ($(tail -1 "$work/out" | sed 's/^sspaces-check: //'))"
		pass=$((pass + 1))
	else
		echo "FAIL $name: exit $got, want $want"
		sed 's/^/     /' "$work/out" | head -8
		fail=$((fail + 1))
	fi
}

for p in "$dir"/pool[0-9][0-9][0-9]; do
	n=${p##*/}
	[ -f "$p/meta.json" ] || continue
	scen=$(python3 -I -c 'import json,sys; print(json.load(open(sys.argv[1])).get("scenario") or "none")' "$p/meta.json")
	stale=("$p"/stale-disk*.raw)
	case $scen in
	degrade | midrepair)	# a member away: degraded (exit 4)
		expect "$n" 4 "$p"/disk*.raw
		expect "$n + stale member" 4 "$p"/disk*.raw "${stale[@]}" ;;
	*)
		expect "$n" 0 "$p"/disk*.raw
		[ -e "${stale[0]}" ] &&
			expect "$n + retired member" 0 "$p"/disk*.raw "${stale[@]}" ;;
	esac
done

# damage: one byte in a column, on sparse copies
for n in pool002 pool004 pool005; do
	rm -rf "$work/$n"
	mkdir -p "$work/$n"
	for d in "$dir/$n"/disk*.raw; do
		cp --sparse=always "$d" "$work/$n/"
		chmod u+w "$work/$n/${d##*/}"
	done
	"$b/sspaces-info" --json "$work/$n"/disk*.raw >"$work/info.json"
	range=$(python3 -I "$here/damage.py" "$work/info.json" $((1048576 + 17)))
	"$b/sspaces-check" --json "$work/$n"/disk*.raw >"$work/out" 2>&1
	got=$?
	if [ "$got" = 4 ] && python3 -I -c '
import json, sys
s, e = map(int, sys.argv[2].split())
hits = [f for f in map(json.loads, open(sys.argv[1])) if f["severity"] == "error"
        and f["offset"] <= s and e <= f["offset"] + f["length"]]
sys.exit(0 if hits else 1)' "$work/out" "$range"; then
		echo "ok   $n damaged: the row $range is reported"
		pass=$((pass + 1))
	else
		echo "FAIL $n damaged: exit $got, want 4 and an error over $range"
		head -5 "$work/out" | sed 's/^/     /'
		fail=$((fail + 1))
	fi
	rm -rf "$work/$n"
done
echo "itest-check: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
