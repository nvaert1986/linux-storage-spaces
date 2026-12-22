#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
#
# itest-kernel.sh - dm-sspaces in test VMs (spec 003 T009, SC-001,
# SC-002): for every lab pool (and with its stale member), the space is
# set up through the kernel target in a QEMU VM with the pool's images
# attached read-only, read in full, and its SHA-256 compared with the
# library's read on the host; the device must not open for writing. The
# console is checked for oopses and KASAN/UBSAN reports.
#
# A member that disappears while mapped (its reads fail): the space still
# reads in full from copies or parity, or a simple space fails with EIO.
#
# spec 005 (T033, T053), "write [POOL...]" (default pool002 and pool003):
# writable sparse copies of a mirror's members are attached, the guest
# sets the space up with --read-write --copy-views, writes (flush, FUA),
# checks the marks, reads every per-copy view beside a concurrent writer,
# tries the view refusals and removes in both orders; the host then checks
# the copies (equal, table clean, the FUA block in place) and removes them.
#
# spec 005 (T034), "replay": a small synthetic two-way mirror
# (tests/lab/synth-pool.c) is written in the guest under dm-log-writes
# (one log for all members: they are slices of one log-writes device),
# and tests/lab/replay-log.py replays the log on the host at every write
# boundary and checks each cut after a read-write setup's resync.
#
# "write POOL:KIND ..." runs one kind: write, fail, simple (view
# refusals), swrite (a simple space written), ro (a read-only setup writes
# nothing), rwrefuse (exit 3, nothing written), dupid (a second instance
# with the same id refused).
#
# Usage: tests/lab/itest-kernel.sh BUILD_DIR KERNEL_BUILD [POOL...|unplug|4kn|write [POOL[:KIND]...]|replay]
#   KERNEL_BUILD  tests/kernel/build-kernel.sh's output folder
# Takes the VM lock shared (QEMU beside QEMU, never beside VirtualBox).
set -u
b=${1:?usage: itest-kernel.sh BUILD_DIR KERNEL_BUILD [POOL...]}
kb=${2:?usage: itest-kernel.sh BUILD_DIR KERNEL_BUILD [POOL...]}
shift 2
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../.." && pwd)
cache=${LAB_CACHE_DIR:-/mnt/vm/linux-storage-spaces/cache}
dir=$cache/spaces
# a folder per kernel: runs on two kernels never overwrite each other
work=${WORK_DIR:-${cache%/cache}/work}/kernel-$(basename "$kb")
lock=/run/user/$(id -u)/linux-refs-vm.lock
mkdir -p "$work"
pass=0 fail=0

# the static guest programs
cc -static -O2 -o "$work/init" "$top/tests/kernel/init.c" || exit 1
cc -static -O2 -std=gnu11 -D_GNU_SOURCE -I"$top/include" -I"$top/lib" \
	-I"$top/dm" -o "$work/sspaces-setup" "$top/tools/sspaces-setup.c" \
	"$top"/lib/*.c "$top/dm/sspaces_core.c" || exit 1
kasan=$(grep -q '^CONFIG_KASAN=y' "$kb/.config" && echo " panic_on_warn=1")
# kernels with KUnit run the module's suites when it loads: they must pass
kunit=$(grep -q '^CONFIG_KUNIT=y' "$kb/.config" && echo 1)

vm() {	# name mode disks...  (mode: -, unplugK or unplugK:eio)
	local name=$1 mode=$2 i=0 want args=() cases
	shift 2
	if ! "$b/readspace" "$work/host.img" "$@" 2>/dev/null; then
		want=refuse
	else
		want=$(sha256sum "$work/host.img" | cut -d' ' -f1)
	fi
	rm -f "$work/host.img"
	case $mode in
	unplug*:eio) want=$mode ;;
	unplug*) want=$mode:$want ;;
	esac
	cases="$name $want"
	for d in "$@"; do
		# review S10: members with 4096-byte logical blocks (all of
		# them, or the first only: a mixed pool); the pool's own GPT
		# is found at 512 either way
		if [[ $name = *-4kn || ($name = *-mixed && $i = 0) ]]; then
			args+=(-drive "file=$d,format=raw,if=none,id=d$i,readonly=on"
			       -device "virtio-blk-pci,drive=d$i,logical_block_size=4096,physical_block_size=4096")
		else
			args+=(-drive "file=$d,format=raw,if=virtio,readonly=on")
		fi
		cases+=" /dev/vd$(printf "\\x$(printf %x $((97 + i)))")"
		i=$((i + 1))
	done
	echo "$cases" >"$work/cases.txt"
	python3 -I "$top/tests/kernel/mkinitramfs.py" "$work/initramfs" \
		init="$work/init" sspaces-setup="$work/sspaces-setup" \
		dm-sspaces.ko="$kb/dm-sspaces/dm-sspaces.ko" \
		cases.txt="$work/cases.txt"
	flock -s "$lock" timeout 1800 taskset -c "${SSPACES_VM_CPUS:-0-7}" \
		qemu-system-x86_64 -m 2048 -smp 4 -nographic -no-reboot \
		$( [ -w /dev/kvm ] && echo -enable-kvm -cpu host ) \
		-kernel "$kb/arch/x86/boot/bzImage" -initrd "$work/initramfs" \
		-append "console=ttyS0 panic=-1 loglevel=7$kasan" \
		"${args[@]}" >"$work/$name.console" 2>&1
	# a kernel report, or a failed KUnit case of the module's suites
	if grep -qE "BUG:|KASAN|UBSAN|Oops|Call Trace|WARNING:|not ok " \
		"$work/$name.console"; then
		echo "FAIL $name: kernel report"
		grep -m5 -E "BUG:|KASAN|UBSAN|Oops|WARNING:|not ok " "$work/$name.console" |
			sed 's/^/     /'
		fail=$((fail + 1))
	elif [ -n "$kunit" ] &&
	     ! grep -qE "dm-sspaces-core: pass:[1-9][0-9]* fail:0 " \
		"$work/$name.console"; then
		echo "FAIL $name: the KUnit suites did not pass"
		fail=$((fail + 1))
	elif grep -q "SSPACES-TEST: ok $name" "$work/$name.console" &&
	     grep -q "SSPACES-TEST: done" "$work/$name.console" &&
	     ! grep -q "SSPACES-TEST: FAIL" "$work/$name.console"; then
		echo "ok   $name ($(grep -o "SSPACES-TEST: ok $name.*" "$work/$name.console" | tr -d "\r" | sed "s/SSPACES-TEST: ok $name *//; s/^$/sha256 equal/; s/^(\(.*\))$/\1/"))"
		pass=$((pass + 1))
	else
		echo "FAIL $name"
		grep "SSPACES-TEST" "$work/$name.console" | sed 's/^/     /' |
			head -5
		fail=$((fail + 1))
	fi
}

# T033: the same writes through sspaces-export on copies B ($1-exp): a
# session with the guest's writes, then one with none (the guest's second
# setup, ended by SIGTERM: its clean release); every member byte for byte
export_same() {
	local c=$1 sock d s pid i
	sock=$(mktemp -u "${XDG_RUNTIME_DIR:-/tmp}/sspaces-cmp-XXXXXX.sock")
	for s in 1 2; do
		"$b/sspaces-export" --socket "$sock" --once --read-write \
			"${sp[@]}" "$c-exp"/disk*.raw 2>/dev/null &
		pid=$!
		for i in $(seq 40); do
			[ -S "$sock" ] && break
			sleep 0.25
		done
		if [ "$s" = 1 ]; then
			python3 -I "$top/tests/lab/nbd-write.py" dmscript "$sock" \
				>/dev/null 2>&1 || { kill "$pid"; return 1; }
		else
			kill -TERM "$pid"
		fi
		wait "$pid" || return 1
		rm -f "$sock"
	done
	for d in "$c"/disk*.raw; do
		cmp -s "$d" "$c-exp/${d##*/}" || return 1
	done
}

# the SHA-256 of the data extents (and their offsets) of sparse images
datasum() {
	python3 -I -c '
import hashlib, os, sys
h = hashlib.sha256()
for p in sys.argv[1:]:
    with open(p, "rb") as f:
        fd, end, pos = f.fileno(), os.fstat(f.fileno()).st_size, 0
        while pos < end:
            try:
                pos = os.lseek(fd, pos, os.SEEK_DATA)
            except OSError:
                break
            hole = os.lseek(fd, pos, os.SEEK_HOLE)
            h.update(str(pos).encode())
            f.seek(pos)
            while pos < hole:
                b = f.read(min(hole - pos, 1 << 20))
                h.update(b)
                pos += len(b)
print(h.hexdigest())' "$@"
}

# spec 005: the write path and the views on writable copies
vm_write() {	# pool[@space] [write|fail|simple|swrite|ro|rwrefuse|dupid]
	local rc n=$1 kind=${2:-write} copies args=() cases i=0 d pool=${1%@*}
	local c sp=() spname=""
	# POOL@SPACE: one user space of several (sp reaches export_same too)
	if [[ $1 == *@* ]]; then
		spname=${1#*@}
		sp=(--space "$spname")
		n=$pool-$spname
	fi
	c=$work/w-$n
	rm -rf "$c"
	mkdir -p "$c"
	for d in "$dir/$pool"/disk*.raw; do
		cp --sparse=always "$d" "$c/"
		chmod u+w "$c/${d##*/}"
	done
	"$b/sspaces-info" --json "$c"/disk*.raw >"$c/info.json"
	copies=$(python3 -I -c '
import json, sys
print([v for v in json.load(open(sys.argv[1]))["pools"][0]["virtual_disks"]
       if not v["Internal"] and
       (len(sys.argv) < 3 or v["FriendlyName"] == sys.argv[2])
       ][0]["NumberOfDataCopies"])' "$c/info.json" ${spname:+"$spname"})
	cases="$kind $n $copies"
	# a simple space: the view refusals only; the other kinds: no count
	case $kind in
	simple | swrite | ro | rwrefuse | dupid) cases="$kind $n" ;;
	esac
	# the guest's sspaces-setup calls on devices get --space too
	[ -n "$spname" ] && cases="$kind --space $spname ${cases#* }"
	# ro and rwrefuse: nothing may change (the data extents' checksum)
	local before=""
	case $kind in
	ro | rwrefuse) before=$(datasum "$c"/disk*.raw) ;;
	esac
	# a byte of copy 1 flipped: the guest reads it per view, then repairs;
	# copies B get the same, for the export's run of the same writes
	if [ "$kind" = write ]; then
		python3 -I "$top/tests/lab/damage-drt.py" "$c/info.json" flip \
			${spname:+"$spname"} >/dev/null
		rm -rf "$c-exp"
		mkdir -p "$c-exp"
		for d in "$c"/disk*.raw; do
			cp --sparse=always "$d" "$c-exp/"
		done
	fi
	for d in "$c"/disk*.raw; do
		args+=(-drive "file=$d,format=raw,if=virtio")
		cases+=" /dev/vd$(printf "\\x$(printf %x $((97 + i)))")"
		i=$((i + 1))
	done
	echo "$cases" >"$work/cases.txt"
	python3 -I "$top/tests/kernel/mkinitramfs.py" "$work/initramfs" \
		init="$work/init" sspaces-setup="$work/sspaces-setup" \
		dm-sspaces.ko="$kb/dm-sspaces/dm-sspaces.ko" \
		cases.txt="$work/cases.txt"
	flock -s "$lock" timeout 1800 taskset -c "${SSPACES_VM_CPUS:-0-7}" \
		qemu-system-x86_64 -m 2048 -smp 4 -nographic -no-reboot \
		$( [ -w /dev/kvm ] && echo -enable-kvm -cpu host ) \
		-kernel "$kb/arch/x86/boot/bzImage" -initrd "$work/initramfs" \
		-append "console=ttyS0 panic=-1 loglevel=7$kasan" \
		"${args[@]}" >"$work/$n-$kind.console" 2>&1
	# lockdep reports start with "WARNING:" or "BUG:" as well
	if grep -qE "BUG:|KASAN:|UBSAN|Oops|Call Trace|WARNING:|not ok " \
		"$work/$n-$kind.console"; then
		echo "FAIL $n $kind: kernel report"
		grep -m8 -E "BUG:|KASAN:|UBSAN|Oops|WARNING:|not ok " \
			"$work/$n-$kind.console" | sed 's/^/     /'
		fail=$((fail + 1))
	elif [ -n "$kunit" ] &&
	     ! grep -qE "dm-sspaces-core: pass:[1-9][0-9]* fail:0 " \
		"$work/$n-$kind.console"; then
		echo "FAIL $n $kind: the KUnit suites did not pass"
		fail=$((fail + 1))
	elif ! grep -q "SSPACES-TEST: ok $n $kind" "$work/$n-$kind.console" ||
	     grep -q "SSPACES-TEST: FAIL" "$work/$n-$kind.console"; then
		echo "FAIL $n $kind"
		grep "SSPACES-TEST" "$work/$n-$kind.console" | sed 's/^/     /' |
			head -8
		fail=$((fail + 1))
	elif [ "$kind" = ro ] || [ "$kind" = rwrefuse ]; then
		if [ "$(datasum "$c"/disk*.raw)" = "$before" ]; then
			echo "ok   $n $kind ($(grep -o "SSPACES-TEST: ok $n $kind.*" "$work/$n-$kind.console" | tr -d '\r' | sed "s/SSPACES-TEST: ok $n $kind *//")); host: members unchanged"
			pass=$((pass + 1))
		else
			echo "FAIL $n $kind: a member changed"
			fail=$((fail + 1))
		fi
	elif [ "$kind" = swrite ] || [ "$kind" = dupid ]; then
		if ! "$b/sspaces-check" --sample 1 "${sp[@]}" "$c"/disk*.raw >"$c/check.log" 2>&1 ||
		   grep -q 'differ\|marked groups\|full resync' "$c/check.log"; then
			echo "FAIL $n $kind: not clean on the host"
			fail=$((fail + 1))
		elif [ "$kind" = swrite ] &&
		     { ! "$b/readspace" "${sp[@]}" "$c/space.img" "$c"/disk*.raw 2>/dev/null ||
		       ! python3 -I -c '
import sys
f = open(sys.argv[1], "rb"); f.seek(1 << 20)
sys.exit(0 if f.read(65536) == bytes([0xB2]) * 65536 else 1)' "$c/space.img"; }; then
			echo "FAIL $n swrite: the FUA block is not in the space"
			fail=$((fail + 1))
		else
			echo "ok   $n $kind ($(grep -o "SSPACES-TEST: ok $n $kind.*" "$work/$n-$kind.console" | tr -d '\r' | sed "s/SSPACES-TEST: ok $n $kind *//")); host: clean"
			pass=$((pass + 1))
		fi
	elif [ "$kind" = simple ]; then
		echo "ok   $n simple ($(grep -o "SSPACES-TEST: ok $n simple.*" "$work/$n-simple.console" | tr -d '\r' | sed "s/SSPACES-TEST: ok $n simple *//"))"
		pass=$((pass + 1))
	elif [ "$kind" = fail ]; then
		# FR-037: the host sees the marks the failure left
		# copies may differ in the suspect group, which the marks cover:
		# exit 4 (errors and warnings), never 8 (not checked)
		"$b/sspaces-check" --sample 1 "${sp[@]}" "$c"/disk*.raw >"$c/check.log" 2>&1
		rc=$?
		if [ "$rc" -le 4 ] && grep -q 'marked groups' "$c/check.log"; then
			echo "ok   $n fail ($(grep -o "SSPACES-TEST: ok $n fail.*" "$work/$n-fail.console" | tr -d '\r' | sed "s/SSPACES-TEST: ok $n fail *//")); host: the marks are kept"
			pass=$((pass + 1))
		else
			echo "FAIL $n fail: no marks on the host after the failure"
			fail=$((fail + 1))
		fi
	elif ! "$b/sspaces-check" --sample 1 "${sp[@]}" "$c"/disk*.raw \
		>"$c/check.log" 2>&1 ||
	     grep -q 'differ\|marked groups\|full resync' "$c/check.log"; then
		echo "FAIL $n write: the copies are not equal and clean on the host"
		grep -v '^info' "$c/check.log" | head -5 | sed 's/^/     /'
		fail=$((fail + 1))
	elif ! export_same "$c"; then
		echo "FAIL $n write: the export's run of the same writes differs from the dm path's"
		fail=$((fail + 1))
	elif ! "$b/readspace" "${sp[@]}" "$c/space.img" "$c"/disk*.raw 2>/dev/null ||
	     ! python3 -I -c '
import sys
f = open(sys.argv[1], "rb"); f.seek(1 << 20)
sys.exit(0 if f.read(65536) == bytes([0xB2]) * 65536 else 1)' "$c/space.img"; then
		echo "FAIL $n write: the FUA block is not in the space on the host"
		fail=$((fail + 1))
	else
		echo "ok   $n write ($(grep -o "SSPACES-TEST: ok $n write.*" "$work/$n-write.console" | tr -d '\r' | sed "s/SSPACES-TEST: ok $n write *//")); host: copies equal, table clean, FUA block in place, the export's run of the same writes byte-identical"
		pass=$((pass + 1))
	fi
	rm -rf "$c" "$c-exp"
}

# spec 005 T034: the kernel replay on a synthetic mirror
vm_replay() {
	local r=$work/replay msec
	rm -rf "$r"
	mkdir -p "$r/work"
	if ! cc -O2 -std=gnu11 -D_GNU_SOURCE -I"$top/include" \
		-I"$top/lib" -I"$top/dm" -I"$top/tests/unit" \
		-o "$r/synth-pool" "$top/tests/lab/synth-pool.c" \
		"$top/tests/unit/build.c" "$top"/lib/*.c \
		"$top/dm/sspaces_core.c" || ! "$r/synth-pool" "$r"; then
		echo "FAIL replay: the synthetic pool could not be made"
		fail=$((fail + 1))
		rm -rf "$r"
		return 1
	fi
	python3 -I "$top/tests/lab/replay-log.py" concat "$r/all.raw" \
		"$r/MEMBER0.raw" "$r/MEMBER1.raw"
	truncate -s 256M "$r/log.raw"
	msec=$(($(stat -c %s "$r/MEMBER0.raw") / 512))
	echo "replay rp $msec /dev/vda /dev/vdb" >"$work/cases.txt"
	python3 -I "$top/tests/kernel/mkinitramfs.py" "$work/initramfs" \
		init="$work/init" sspaces-setup="$work/sspaces-setup" \
		dm-sspaces.ko="$kb/dm-sspaces/dm-sspaces.ko" \
		cases.txt="$work/cases.txt"
	flock -s "$lock" timeout 1800 taskset -c "${SSPACES_VM_CPUS:-0-7}" \
		qemu-system-x86_64 -m 2048 -smp 4 -nographic -no-reboot \
		$( [ -w /dev/kvm ] && echo -enable-kvm -cpu host ) \
		-kernel "$kb/arch/x86/boot/bzImage" -initrd "$work/initramfs" \
		-append "console=ttyS0 panic=-1 loglevel=7$kasan" \
		-drive "file=$r/all.raw,format=raw,if=virtio" \
		-drive "file=$r/log.raw,format=raw,if=virtio" \
		>"$work/replay.console" 2>&1
	if grep -qE "BUG:|KASAN:|UBSAN|Oops|Call Trace|WARNING:|not ok " \
		"$work/replay.console"; then
		echo "FAIL replay: kernel report"
		grep -m8 -E "BUG:|KASAN:|UBSAN|Oops|WARNING:|not ok " \
			"$work/replay.console" | sed 's/^/     /'
		fail=$((fail + 1))
	elif ! grep -q "SSPACES-TEST: ok rp replay" "$work/replay.console"; then
		echo "FAIL replay: the guest script"
		grep "SSPACES-TEST" "$work/replay.console" | sed 's/^/     /' |
			head -6
		fail=$((fail + 1))
	elif python3 -I "$top/tests/lab/replay-log.py" replay "$b" \
		"$r/log.raw" "$r/work" "$r/MEMBER0.raw" "$r/MEMBER1.raw" \
		>"$r/replay.log" 2>&1; then
		echo "ok   replay: $(tail -1 "$r/replay.log" | sed 's/^replay-log: //')"
		pass=$((pass + 1))
	else
		echo "FAIL replay"
		tail -5 "$r/replay.log" | sed 's/^/     /'
		fail=$((fail + 1))
	fi
	rm -rf "$r"
}

pools=("$@")
if [ "${pools[0]:-}" = replay ]; then
	vm_replay
	echo "itest-kernel: $pass passed, $fail failed"
	[ "$fail" -eq 0 ]
	exit
fi
if [ "${pools[0]:-}" = write ]; then
	pools=("${pools[@]:1}")
	[ ${#pools[@]} -eq 0 ] && pools=(pool002 pool003)
	for p in "${pools[@]}"; do
		case $p in
		# POOL[@SPACE][:KIND]
		*:*) vm_write "${p%%:*}" "${p#*:}" ;;
		*) vm_write "$p"
		   vm_write "$p" fail ;;
		esac
	done
	[ $# -le 1 ] && vm_write pool001 simple
	echo "itest-kernel: $pass passed, $fail failed"
	[ "$fail" -eq 0 ]
	exit
fi
unplug=1
[ ${#pools[@]} -eq 0 ] && pools=("$dir"/pool[0-9][0-9][0-9])
[ "${pools[0]:-}" = unplug ] && pools=() && unplug=2
fourk=1
[ "${pools[0]:-}" = 4kn ] && pools=() && fourk=2 && unplug=0
for p in "${pools[@]}"; do
	[ -d "$p" ] || p=$dir/$p
	n=${p##*/}
	disks=("$p"/disk*.raw)
	stale=("$p"/stale-disk*.raw)
	vm "$n" - "${disks[@]}"
	[ -e "${stale[0]}" ] && vm "$n-stale" - "${disks[@]}" "${stale[@]}"
done
# a member that disappears while mapped (spec 003 scenario 3): with a
# full run, or with "unplug" as the only pool argument
if [ $# -eq 0 ] || [ "$unplug" = 2 ]; then
	vm pool001-unplug unplug0:eio "$dir"/pool001/disk*.raw
	vm pool002-unplug unplug0 "$dir"/pool002/disk*.raw
	vm pool004-unplug unplug1 "$dir"/pool004/disk*.raw
	vm pool005-unplug unplug2 "$dir"/pool005/disk*.raw
fi
# review S10: 4Kn members, and a mixed 512 plus 4Kn pool: with a full
# run, or with "4kn" as the only pool argument
if [ $# -eq 0 ] || [ "$fourk" = 2 ]; then
	for p in pool001 pool002 pool004 pool005; do
		vm "$p-4kn" - "$dir/$p"/disk*.raw
	done
	vm pool002-mixed - "$dir"/pool002/disk*.raw
	vm pool004-mixed - "$dir"/pool004/disk*.raw
fi
echo "itest-kernel: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
