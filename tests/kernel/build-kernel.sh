#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
#
# build-kernel.sh - a minimal test kernel with device-mapper and the
# dm-sspaces module (spec 003 T008). The source is linux-refs'
# signature-checked tarball of the version (read only; nothing of
# linux-refs is changed); this project unpacks its own tree and builds
# bzImage from tinyconfig plus tests/kernel/config/, then dm-sspaces.ko
# against it. Low priority; everything on /mnt/vm.
#
# Usage: tests/kernel/build-kernel.sh VERSION [module|kasan]
# Prints the build directory on success.
set -eu
ver=${1:?usage: build-kernel.sh VERSION [module|kasan]}
variant=${2:-module}
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../.." && pwd)
src=${REFS_KERNEL_SRC:-/mnt/vm/linux-refs-kernels/src}
base=${SSPACES_KERNELS:-/mnt/vm/linux-storage-spaces/kernels}
tree=$base/tree/linux-$ver
out=$base/build/$ver-$variant
jobs=${JOBS:-$(nproc)}

findmnt /mnt/vm >/dev/null && [ -e /mnt/vm/.linux-refs-workvol ] ||
	{ echo "build-kernel: /mnt/vm is not mounted" >&2; exit 1; }
[ -e "$src/linux-$ver.verified" ] ||
	{ echo "build-kernel: no checked tarball for $ver in $src" >&2; exit 1; }
mkdir -p "$base/tree" "$out"
if [ ! -d "$tree" ]; then
	tar -C "$base/tree" -xf "$src/linux-$ver.tar.xz"
fi
frags=("$here/config/base.config" "$here/config/dm.config"
	"$here/config/write.config")
[ "$variant" = kasan ] && frags+=("$here/config/kasan.config")
nice -n 19 ionice -c3 make -s -C "$tree" O="$out" tinyconfig >/dev/null
"$tree/scripts/kconfig/merge_config.sh" -m -O "$out" "$out/.config" \
	"${frags[@]}" >/dev/null
nice -n 19 ionice -c3 make -s -C "$tree" O="$out" olddefconfig >/dev/null
for opt in CONFIG_BLK_DEV_DM CONFIG_MODULES CONFIG_VIRTIO_BLK \
	CONFIG_DM_LOG_WRITES CONFIG_PROVE_LOCKING; do
	grep -q "^$opt=y" "$out/.config" ||
		{ echo "build-kernel: $opt is not set" >&2; exit 1; }
done
# modules too: modpost needs the kernel's Module.symvers
nice -n 19 ionice -c3 make -s -C "$tree" O="$out" -j"$jobs" bzImage modules
# the module, built out of tree in a copy (the source folder stays clean)
rm -rf "$out/dm-sspaces"
mkdir -p "$out/dm-sspaces"
cp "$top"/dm/Kbuild "$top"/dm/*.[ch] "$out/dm-sspaces/"
nice -n 19 ionice -c3 make -s -C "$tree" O="$out" M="$out/dm-sspaces" \
	-j"$jobs" modules
echo "$out"
