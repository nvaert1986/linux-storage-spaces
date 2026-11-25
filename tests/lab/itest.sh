#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
#
# itest.sh - every lab pool of spec 000 against Windows' own view
# (spec 001 SC-001): sspaces-info --json compared with truth.json by
# check.py. Scenario pools: the degraded state without the missing
# member, and with the stale member added; a replaced member's stale
# disk is listed as retired.
#
# Usage: tests/lab/itest.sh BUILD_DIR   (LAB_CACHE_DIR: the lab cache)
set -u
b=${1:?usage: itest.sh BUILD_DIR}
dir=${LAB_CACHE_DIR:-/mnt/vm/linux-storage-spaces/cache}/spaces
here=$(dirname "$0")
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
pass=0 fail=0

run() {	# name truth stale-count disks...
	local name=$1 truth=$2 stale=$3
	shift 3
	if ! "$b/sspaces-info" --json "$@" >"$tmp/out.json" 2>"$tmp/err"; then
		echo "FAIL $name: sspaces-info: $(head -3 "$tmp/err")"
		fail=$((fail + 1))
		return
	fi
	if python3 -I "$here/check.py" "$truth" "$tmp/out.json" \
		--stale "$stale" --known "$here/known.json" \
		--pool "${name%% *}" >"$tmp/diff"; then
		echo "ok   $name"
		grep "^known" "$tmp/diff" | sed 's/^/     /'
		pass=$((pass + 1))
	else
		echo "FAIL $name"
		sed 's/^/     /' "$tmp/diff"
		fail=$((fail + 1))
	fi
}

for p in "$dir"/pool[0-9][0-9][0-9]; do
	n=${p##*/}
	[ -f "$p/truth.json" ] || continue
	disks=("$p"/disk*.raw)
	stale=("$p"/stale-disk*.raw)
	# the pool's scenario (meta.json): degrade = a member still missing
	scen=$(python3 -I -c 'import json,sys; print(json.load(open(sys.argv[1])).get("scenario") or "none")' "$p/meta.json" 2>/dev/null)
	if [ "$scen" = degrade ]; then
		run "$n degraded" "$p/truth-degraded.json" 0 "${disks[@]}"
		run "$n degraded + stale member" "$p/truth-degraded.json" 1 \
			"${disks[@]}" "${stale[@]}"
	else
		run "$n" "$p/truth.json" 0 "${disks[@]}"
		[ -e "${stale[0]}" ] &&
			run "$n + retired member" "$p/truth.json" 1 \
				"${disks[@]}" "${stale[@]}"
	fi
done
echo "itest: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
