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
# Usage: tests/lab/itest-kernel.sh BUILD_DIR KERNEL_BUILD [POOL...|unplug|4kn]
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

pools=("$@")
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
