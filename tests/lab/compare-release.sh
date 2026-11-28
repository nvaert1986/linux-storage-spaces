#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
#
# compare-release.sh: the tools of this tree against a previous release on
# every lab pool: sspaces-info --json, sspaces-setup --table and
# sspaces-check --sample N must give the same output and exit code (with
# --data also the SHA-256 of every space as read by readspace), unless
# a difference is intended (then it is shown for review). The release is
# built in a temporary git worktree. Prints only the differences.
#
# Usage: compare-release.sh [--ref TAG] [--sample N] [--pools DIR] [--no-check]
#                           [--data]
# Exit: 0 identical, 1 differences, 2 usage or build failure.
set -u
root=$(cd "$(dirname "$0")/../.." && pwd)
ref=v1.0.0 sample=64 pools=/mnt/vm/linux-storage-spaces/cache/spaces check=1 data=0
while [[ $# -gt 0 ]]; do
	case $1 in
	--ref) ref=${2:-}; shift ;;
	--sample) sample=${2:-}; shift ;;
	--pools) pools=${2:-}; shift ;;
	--no-check) check=0 ;;
	--data) data=1 ;;
	*) sed -n '/^# Usage:/,/^# Exit:/p' "$0" | sed 's/^# \{0,1\}//' >&2; exit 2 ;;
	esac
	shift
done
ls -d "$pools"/pool*/ >/dev/null 2>&1 || { echo "compare-release: no pools in $pools" >&2; exit 2; }
tmp=$(mktemp -d)
cleanup() { git -C "$root" worktree remove --force "$tmp/old" >/dev/null 2>&1; rm -rf "$tmp"; }
trap cleanup EXIT
git -C "$root" worktree add -q --detach "$tmp/old" "$ref" || exit 2
make -s -C "$tmp/old" -j"$(nproc)" tools build/readspace >/dev/null 2>&1 || { echo "compare-release: $ref does not build" >&2; exit 2; }
make -s -C "$root" -j"$(nproc)" tools build/readspace >/dev/null 2>&1 || { echo "compare-release: this tree does not build" >&2; exit 2; }
run() {	# run BUILD POOLDIR OUT
	local b=$1 d=$2 o=$3
	{ "$b/sspaces-info" --json "$d"*.raw; echo "rc=$?"; } >"$o.info" 2>&1
	{ "$b/sspaces-setup" --table "$d"*.raw; echo "rc=$?"; } >"$o.tab" 2>&1
	if ((check)); then
		{ "$b/sspaces-check" --sample "$sample" "$d"*.raw; echo "rc=$?"; } >"$o.check" 2>&1
	fi
	# the space's data: a sparse file on the work volume (not /tmp),
	# hashed and removed (the release's readspace cannot stream)
	if ((data)); then
		local f
		f=$(mktemp -p "$datadir")
		{ "$b/readspace" "$f" "$d"*.raw >/dev/null 2>&1; echo "rc=$?"
		  sha256sum <"$f" | cut -d' ' -f1; } >"$o.data"
		rm -f "$f"
	fi
}
datadir=
if ((data)); then
	datadir=$(mktemp -d -p "${pools%/cache/spaces}/work" 2>/dev/null ||
		  mktemp -d -p /mnt/vm) || exit 2
	trap 'cleanup; rm -rf "$datadir"' EXIT
fi
export -f run
export check sample data datadir
ls -d "$pools"/pool*/ | xargs -P "$((data ? 4 : 8))" -I{} bash -c '
	n=$(basename {}); run "$0/build" {} "$1/$n.old"; run "$2/build" {} "$1/$n.new"' \
	"$tmp/old" "$tmp" "$root"
rc=0 n=0
for f in "$tmp"/*.old.*; do
	n=$((n + 1))
	g=${f/.old./.new.}
	if ! cmp -s "$f" "$g"; then
		rc=1
		echo "== $(basename "${f/.old/}") differs from $ref:"
		diff <(cut -c1-200 "$f") <(cut -c1-200 "$g") | head -6
	fi
done
echo "compare-release: $n outputs compared with $ref: $([[ $rc = 0 ]] && echo identical || echo DIFFERENCES)"
exit $rc
