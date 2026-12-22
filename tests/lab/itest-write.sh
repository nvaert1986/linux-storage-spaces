#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
#
# itest-write.sh - sspaces-export --read-write on copies of the lab pools
# (spec 005 T019, TR-003 lab half, TR-004 export half). For every pool:
#
# - a space the read-write check grants (sspaces-check's verdict): the
#   copies are served read-write, nbd-write.py writes and reads back a
#   pattern (FUA, flush, ENOSPC recorded on thin spaces), and after the
#   release sspaces-check finds every slot clean and no marked group, and
#   the library's read of the space holds every acknowledged write;
# - a space it refuses: the export exits with 3, nothing on the copies
#   changes (checksums), and the read-only export still serves the space;
# - a granted mirror, then (T048): its per-copy views beside the
#   read-write export (nbd-write.py views), a byte flipped on copy 1
#   seen by each view as its own copy's byte, and repaired by
#   --compare-copies --source-copy 1;
# - a granted mirror, after that (T035): damage-drt.py makes one table
#   slot torn, or its CRC or count invalid, or marks a group; the next
#   read-write export must say it ran the full resync (or the resync of
#   the marks), and sspaces-check must then find the table clean.
#
# Usage: tests/lab/itest-write.sh BUILD_DIR [POOL[:SPACE]...]
# (a pool with several user spaces is run once per space, with --space)
# Exit: 0 all passed, 1 a failure, 77 no python3.
# The copies are sparse and are removed after each pool.
set -u
b=${1:?usage: itest-write.sh BUILD_DIR [POOL...]}
shift
root=$(cd "$(dirname "$0")/../.." && pwd)
cache=${LAB_CACHE_DIR:-/mnt/vm/linux-storage-spaces/cache}
dir=$cache/spaces
work=${WORK_DIR:-${cache%/cache}/work}/itest-write
command -v python3 >/dev/null || exit 77
# a short path: Unix socket paths are limited to 107 bytes
sock=$(mktemp -u "${XDG_RUNTIME_DIR:-/tmp}/sspaces-wr-XXXXXX.sock")
pools=("$@")
if [ ${#pools[@]} -eq 0 ]; then
	for p in "$dir"/pool*; do
		# members may start at any port (a stale disk1, POOL-023)
		compgen -G "$p/disk*.raw" >/dev/null || continue
		mapfile -t names < <("$b/sspaces-info" --json "$p"/disk*.raw \
			2>/dev/null | python3 -I -c '
import json, sys
for p in json.load(sys.stdin)["pools"]:
    for v in p.get("virtual_disks", []):
        if not v["Internal"]:
            print(v["FriendlyName"])')
		if [ ${#names[@]} -gt 1 ]; then
			for s in "${names[@]}"; do
				pools+=("$(basename "$p"):$s")
			done
		else
			pools+=("$(basename "$p")")
		fi
	done
fi
# 1.x refuses to read these by design (as itest-read.sh): a mirror's
# dirty regions after a power cut, and readspace reads one user space only
by_design="not read yet\|(Q-0[0-9][0-9])\|dirty regions; its copies may differ\|[0-9] user spaces"
pass=0 fail=0

# T035: crafted slots on the copies $c of a granted mirror; 0 when passed
drt_cases() {
	local n=$1 mode want pid
	"$b/sspaces-info" --json "${members[@]}" >"$c/info.json" 2>/dev/null
	if ! grep -q '"Kind":[36],"Internal":true' "$c/info.json"; then
		# a simple space has no table; a mirror without one is a
		# failure (the user space under test: a pool's internal
		# metadata space is a mirror too)
		if python3 -I -c '
import json, sys
for v in json.load(open(sys.argv[1]))["pools"][0]["virtual_disks"]:
    if not v["Internal"] and (len(sys.argv) < 3 or v["FriendlyName"] == sys.argv[2]):
        sys.exit(v["ResiliencySettingName"] != "Mirror")
sys.exit(1)' "$c/info.json" "${sp_args[@]:1}"; then
			echo "FAIL $n: a granted mirror without a dirty region table"
			return 1
		fi
		return 0
	fi
	for mode in torn crc count marks; do
		want='full resync'
		[ "$mode" = marks ] && want='marked groups'
		python3 -I "$root/tests/lab/damage-drt.py" "$c/info.json" "$mode" \
			"${sp_args[@]:1}" >/dev/null || { echo "FAIL $n: damage-drt $mode"; return 1; }
		"$b/sspaces-check" --sample 1 "${sp_args[@]}" "${members[@]}" >"$c/check.log" 2>&1
		if ! grep -q 'table copy' "$c/check.log" ||
		   ! grep -q 'full resync\|marked groups' "$c/check.log"; then
			echo "FAIL $n: sspaces-check does not report the $mode slot"
			return 1
		fi
		rm -f "$sock"
		"$b/sspaces-export" --socket "$sock" --once --read-write \
			"${sp_args[@]}" "${members[@]}" 2>"$c/export.err" &
		pid=$!
		if ! serving "$pid"; then
			wait "$pid"
			echo "FAIL $n: $mode: the export ended: $(head -1 "$c/export.err")"
			return 1
		fi
		python3 -I "$root/tests/lab/nbd-write.py" write "$sock" \
			"$c/record.json" >"$c/client.log" 2>&1
		wait "$pid"
		"$b/sspaces-check" --sample 1 "${sp_args[@]}" "${members[@]}" >"$c/check.log" 2>&1
		if ! grep -q "$want" "$c/export.err"; then
			echo "FAIL $n: $mode: no \"$want\" in the export's messages"
			return 1
		elif grep -q 'marked groups\|full resync' "$c/check.log" ||
		     grep 'table copy' "$c/check.log" | grep -qv 'count 0,'; then
			echo "FAIL $n: $mode: the table is not clean after the resync"
			return 1
		fi
	done
	echo "ok   $n: torn, CRC, count and marked slots resynced, table clean"
}

# T048: the per-copy views of a granted mirror, on its copies $c
views_case() {
	local n=$1 copies pid rc
	copies=$(python3 -I -c '
import json, sys
for v in json.load(open(sys.argv[1]))["pools"][0]["virtual_disks"]:
    if not v["Internal"] and (len(sys.argv) < 3 or v["FriendlyName"] == sys.argv[2]):
        print(v["NumberOfDataCopies"]); break' "$c/info.json" "${sp_args[@]:1}")
	if [ -z "$copies" ]; then
		echo "FAIL $n: views: no copy count for the space"
		return 1
	fi
	[ "$copies" -ge 2 ] || return 0	# a simple space has no views
	for step in plain flipped; do
		[ "$step" = flipped ] &&
			python3 -I "$root/tests/lab/damage-drt.py" "$c/info.json" \
				flip "${sp_args[@]:1}" >/dev/null
		rm -f "$sock"
		"$b/sspaces-export" --socket "$sock" --once --read-write \
			--copy-views "${sp_args[@]}" "${members[@]}" \
			2>"$c/export.err" &
		pid=$!
		if ! serving "$pid"; then
			wait "$pid"
			echo "FAIL $n: views: the export ended: $(head -1 "$c/export.err")"
			return 1
		fi
		python3 -I "$root/tests/lab/nbd-write.py" views "$sock" \
			"$copies" "$step" >"$c/views.log" 2>&1
		rc=$?
		wait "$pid"
		if [ "$rc" -ne 0 ]; then
			echo "FAIL $n: $(tail -1 "$c/views.log")"
			return 1
		fi
	done
	# FR-044: the flipped copy 1 is the source of the repair
	rm -f "$sock"
	"$b/sspaces-export" --socket "$sock" --once --read-write \
		--compare-copies --source-copy 1 "${sp_args[@]}" \
		"${members[@]}" 2>"$c/export.err" &
	pid=$!
	if ! serving "$pid"; then
		wait "$pid"
		echo "FAIL $n: --source-copy 1: $(head -1 "$c/export.err")"
		return 1
	fi
	python3 -I "$root/tests/lab/nbd-write.py" write "$sock" \
		"$c/record.json" >"$c/client.log" 2>&1
	wait "$pid"
	"$b/sspaces-check" --sample 1 "${sp_args[@]}" "${members[@]}" \
		>"$c/check.log" 2>&1
	if ! grep -q 'comparison from copy 1' "$c/export.err" ||
	   grep -q 'differ' "$c/check.log"; then
		echo "FAIL $n: --source-copy 1 did not bring the copies in step"
		return 1
	fi
	echo "ok   $n: views read-only, one connection per name, no torn read; the flipped byte per copy; --source-copy 1 repaired it"
}

# wait for the socket or for the export to end; 0 when serving
serving() {
	local pid=$1 _
	for _ in $(seq 40); do
		[ -S "$sock" ] && return 0
		kill -0 "$pid" 2>/dev/null || return 1
		sleep 0.25
	done
	# no socket in time: end the export, so the caller's wait returns
	echo "itest-write: no socket after 10 s, ending the export" >&2
	kill -TERM "$pid" 2>/dev/null
	return 1
}

for n in "${pools[@]}"; do
	p=$dir/${n%%:*}
	c=$work/${n//:/-}
	sp_args=()
	[[ $n == *:* ]] && sp_args=(--space "${n#*:}")
	rm -rf "$c" "$sock"
	mkdir -p "$c"
	# the cache images are read-only (0444): the copies are made
	# writable, the originals are never touched
	for f in "$p"/disk*.raw; do
		cp --sparse=always "$f" "$c/"
		chmod u+w "$c/${f##*/}"
	done
	members=("$c"/disk*.raw)
	# the verdict only (no row of the copies is judged here): a sampled
	# check is enough and keeps the large parity pools quick
	verdict=$("$b/sspaces-check" --sample 1000000 "${sp_args[@]}" "${members[@]}" 2>&1 |
		  grep 'read-write verdict' | head -1)
	sha_before=$(sha256sum "${members[@]}" | awk '{print $1}')
	"$b/sspaces-export" --socket "$sock" --once --read-write \
		"${sp_args[@]}" "${members[@]}" 2>"$c/export.err" &
	pid=$!
	if ! serving "$pid"; then
		wait "$pid"
		rc=$?
		sha_after=$(sha256sum "${members[@]}" | awk '{print $1}')
		if [ "$rc" -ne 3 ]; then
			echo "FAIL $n: read-write export ended with $rc: $(head -1 "$c/export.err")"
			fail=$((fail + 1))
		elif grep -q 'may be written' <<<"$verdict"; then
			echo "FAIL $n: refused although sspaces-check grants it"
			fail=$((fail + 1))
		elif [ "$sha_before" != "$sha_after" ]; then
			echo "FAIL $n: a refused read-write setup changed a member"
			fail=$((fail + 1))
		elif ! "$b/readspace" "$c/direct.img" "${members[@]}" \
			2>"$c/read.err" && ! grep -q "$by_design" "$c/read.err"; then
			echo "FAIL $n: refused read-write, and read-only fails too: $(head -1 "$c/read.err")"
			fail=$((fail + 1))
		elif [ -s "$c/read.err" ]; then
			echo "ok   $n: refused with 3 ($(head -1 "$c/export.err" | cut -c1-100)), members unchanged; read-only refused by design as in 1.x ($(head -1 "$c/read.err" | cut -c1-60))"
			pass=$((pass + 1))
		else
			echo "ok   $n: refused with 3 ($(head -1 "$c/export.err" | cut -c1-100)), members unchanged, read-only works"
			pass=$((pass + 1))
		fi
		rm -rf "$c"
		continue
	fi
	if ! python3 -I "$root/tests/lab/nbd-write.py" write "$sock" \
		"$c/record.json" >"$c/client.log" 2>&1; then
		echo "FAIL $n: $(tail -1 "$c/client.log")"
		fail=$((fail + 1))
		kill "$pid" 2>/dev/null
		wait "$pid" 2>/dev/null
		rm -rf "$c"
		continue
	fi
	wait "$pid"
	rc=$?
	"$b/sspaces-check" --sample 1 "${sp_args[@]}" "${members[@]}" >"$c/check.log" 2>&1
	crc=$?
	# readspace reads a pool with one user space; others are checked by
	# nbd-write.py's read back over the export
	verify=1
	if [ ${#sp_args[@]} -eq 0 ]; then
		"$b/readspace" "$c/direct.img" "${members[@]}" 2>/dev/null
	else
		verify=0
	fi
	if [ "$rc" -ne 0 ]; then
		echo "FAIL $n: the export ended with $rc: $(tail -1 "$c/export.err")"
		fail=$((fail + 1))
	elif grep -q 'marked groups\|full resync\|name no extent group' "$c/check.log" ||
	     grep 'table copy' "$c/check.log" | grep -qv 'count 0,'; then
		echo "FAIL $n: the table is not clean after the release"
		fail=$((fail + 1))
	elif ((crc & 4)) && ! grep -q 'Warning\|missing\|stale' "$c/check.log"; then
		echo "FAIL $n: sspaces-check found an inconsistency ($crc)"
		fail=$((fail + 1))
	elif ((verify)) && ! python3 -I "$root/tests/lab/nbd-write.py" verify \
		"$c/direct.img" "$c/record.json" >"$c/verify.log" 2>&1; then
		echo "FAIL $n: $(tail -1 "$c/verify.log")"
		fail=$((fail + 1))
	else
		echo "ok   $n: $(tail -1 "$c/client.log" | cut -d: -f2-), table clean, $( ((verify)) && echo "the library reads every write" || echo "read back over nbd")"
		pass=$((pass + 1))
		if ! drt_cases "$n" || ! views_case "$n"; then
			pass=$((pass - 1))
			fail=$((fail + 1))
		fi
	fi
	rm -rf "$c"
done
rm -f "$sock"
echo "itest-write: $pass of $((pass + fail)) pools passed"
[ "$fail" -eq 0 ]
