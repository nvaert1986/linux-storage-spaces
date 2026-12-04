#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
#
# itest-nbd.sh - sspaces-export end to end (spec 002 T011): for one lab
# pool per layout, the space is served over a Unix socket, copied in full
# with qemu-img convert (rootless) and compared byte for byte with the
# library's direct read; a write over nbd must be refused; NBD_OPT_LIST
# (qemu-nbd --list) must list the space by a name that selects it.
#
# Usage: tests/lab/itest-nbd.sh BUILD_DIR [POOL...]
set -u
b=${1:?usage: itest-nbd.sh BUILD_DIR [POOL...]}
shift
cache=${LAB_CACHE_DIR:-/mnt/vm/linux-storage-spaces/cache}
dir=$cache/spaces
work=${WORK_DIR:-${cache%/cache}/work}
# a short path: Unix socket paths are limited to 107 bytes
sock=$(mktemp -u "${XDG_RUNTIME_DIR:-/tmp}/sspaces-nbd-XXXXXX.sock")
pools=("$@")
# simple, mirror, dual parity + cache, parity + journal, thin with gaps
[ ${#pools[@]} -eq 0 ] && pools=(pool001 pool002 pool005 pool010 pool028)
mkdir -p "$work"
pass=0 fail=0

for n in "${pools[@]}"; do
	p=$dir/$n
	rm -f "$sock" "$work/nbd.img" "$work/direct.img"
	"$b/sspaces-export" --socket "$sock" --once "$p"/disk*.raw \
		2>"$work/export.err" &
	pid=$!
	for _ in 1 2 3 4 5 6 7 8 9 10; do [ -S "$sock" ] && break; sleep 0.5; done
	if ! qemu-img convert -f raw -O raw "nbd+unix:///?socket=$sock" \
		"$work/nbd.img" 2>"$work/qemu.err"; then
		echo "FAIL $n: qemu-img: $(head -2 "$work/qemu.err")"
		kill "$pid" 2>/dev/null
		fail=$((fail + 1))
		continue
	fi
	wait "$pid"
	"$b/readspace" "$work/direct.img" "$p"/disk*.raw 2>/dev/null
	if ! cmp -s "$work/nbd.img" "$work/direct.img"; then
		echo "FAIL $n: the nbd copy differs from the direct read"
		fail=$((fail + 1))
		continue
	fi
	# a write must be refused (the export is read-only)
	"$b/sspaces-export" --socket "$sock" --once "$p"/disk*.raw \
		2>/dev/null &
	pid=$!
	for _ in 1 2 3 4 5 6 7 8 9 10; do [ -S "$sock" ] && break; sleep 0.5; done
	if qemu-io -f raw -c "write 0 512" "nbd+unix:///?socket=$sock" \
		>"$work/qemu.err" 2>&1; then
		echo "FAIL $n: a write was accepted"
		fail=$((fail + 1))
		kill "$pid" 2>/dev/null
		wait "$pid" 2>/dev/null
		continue
	fi
	kill "$pid" 2>/dev/null
	wait "$pid" 2>/dev/null
	# NBD_OPT_LIST: one export, its whole name, and that name selects it
	rm -f "$sock"
	"$b/sspaces-export" --socket "$sock" "$p"/disk*.raw 2>/dev/null &
	pid=$!
	for _ in 1 2 3 4 5 6 7 8 9 10; do [ -S "$sock" ] && break; sleep 0.5; done
	list=$(qemu-nbd --list -k "$sock" 2>&1)
	name=$(sed -n "s/^ export: '\(.*\)'$/\1/p" <<<"$list")
	size=$(stat -c %s "$work/direct.img")
	if ! grep -q "^exports available: 1$" <<<"$list" || [ -z "$name" ]; then
		echo "FAIL $n: NBD_OPT_LIST: $(head -2 <<<"$list")"
		fail=$((fail + 1))
	elif ! qemu-img info --image-opts \
		"driver=nbd,path=$sock,export=$name" 2>&1 |
	     grep -q "($size bytes)"; then
		echo "FAIL $n: the listed name '$name' does not select the space"
		fail=$((fail + 1))
	else
		echo "ok   $n: nbd copy equal to the direct read, write refused, listed as '$name'"
		pass=$((pass + 1))
	fi
	kill "$pid" 2>/dev/null
	wait "$pid" 2>/dev/null
done
rm -f "$sock" "$work/nbd.img" "$work/direct.img"
echo "itest-nbd: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
