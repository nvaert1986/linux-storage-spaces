#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
#
# release-gate.sh: the release gate (1.0; 2.0 adds the write tests), in
# parts:
#
#   checks   make quality and test; every lab suite (itest, itest-read,
#            itest-check, itest-nbd, itest-write, itest-table); the test
#            kernels built for this commit (6.18.64 module and KASAN,
#            7.3.5 module, one at a time) and on each itest-kernel (the
#            read cases; KASAN with panic_on_warn), itest-kernel-write
#            (2.0: writes, a failing member, views, refusals, a duplicate
#            id) and itest-kernel-replay (2.0: a crash at every write)
#   fuzz     the seven libFuzzer harnesses one after the other, UTIME
#            seconds each, WORKERS workers on the E-cores (UCPUS), at low
#            priority; any crash, leak, timeout or out-of-memory fails it
#   all      checks, then fuzz (a part that passed before on this commit
#            is skipped)
#   status   which parts passed on which commit, and the manual
#            Windows matrix of a 2.x release (docs/TESTING.md), which no
#            script runs
#
# The gate passes when both parts passed on the same commit, the HEAD with
# no uncommitted changes; a change means running them again. Results in
# /mnt/vm/linux-storage-spaces/gate/<commit>/ (one .md report per part).
#
# Options (before the part): --quick (60 s per harness, for a dry run; not
# valid for a release), --utime SEC (default 3600), --workers N (default
# 8), --ucpus LIST (default 12-19), --vmcpus LIST (the test VMs, default
# 0-7), --kernels LIST (the test kernels of checks, comma separated,
# e.g. "6.18.64 module"; default all three), --quick-harness NAME (that
# harness runs 60 s as a smoke run; repeatable), --steps LIST (only the
# steps whose names contain one of the comma separated words, for a trial
# of new steps; not valid for a release). The two before --steps exist for
# release exceptions the owner decided (1.0.2: 6.18.64 module only;
# fuzz_db, fuzz_rec, fuzz_table smoke runs); the reports name them.
# The module is never loaded on the host: the kernel tests run in
# QEMU under the lab's VM lock (shared).
# Exit status: 0 the part passed, 1 it failed, 2 usage.
set -uo pipefail
opts=("$@")
repo=$(cd "$(dirname "$0")/.." && pwd)
cd "$repo" || exit 2
quick=0 utime=3600 workers=8 ucpus=12-19 kernels='' qh=' ' only=''
while [[ ${1:-} == --* ]]; do
	case $1 in
	--quick) quick=1 utime=60 ;;
	--utime) utime=$2; shift ;;
	--workers) workers=$2; shift ;;
	--ucpus) ucpus=$2; shift ;;
	--kernels) kernels=$2; shift ;;
	--quick-harness) qh+="$2 "; shift ;;
	--steps) only=$2; shift ;;
	--vmcpus) export SSPACES_VM_CPUS=$2; shift ;;
	*) echo "release-gate: unknown option $1"; exit 2 ;;
	esac
	shift
done
opts=("${opts[@]:0:${#opts[@]}-$#}")
part=${1:-}
commit=$(git rev-parse --short=12 HEAD)
dirty=$(git status --porcelain --untracked-files=no | wc -l)
findmnt -n /mnt/vm >/dev/null && [[ -e /mnt/vm/.linux-refs-workvol ]] ||
	{ echo "release-gate: /mnt/vm is not mounted"; exit 2; }
G=/mnt/vm/linux-storage-spaces/gate/$commit
K=/mnt/vm/linux-storage-spaces/kernels/build
KERNELS=("6.18.64 module" "6.18.64 kasan" "7.3.5 module")
if [[ -n $kernels ]]; then
	IFS=, read -r -a KERNELS <<<"$kernels"
fi
# 2.0 (spec 005 T042): the table slots, the read-write decision and the
# per-copy view's read path too
FUZZERS=(fuzz_db fuzz_rec fuzz_overlay fuzz_table fuzz_drt fuzz_rwcheck fuzz_view)
mkdir -p "$G"

report='' fail=0
summary() {	# summary LOG: ": " and the result line of a step, if any
	local n line
	n=$(grep -aoE '[0-9]+ checks, 0 failed' "$1" | awk '{s += $1} END {print s + 0}')
	if ((n)); then
		echo ": $n unit checks, 0 failed"
		return
	fi
	line=$(grep -aE 'passed|equal, |runs|[0-9]+ of [0-9]+' "$1" | tail -1)
	[[ -n $line ]] && echo ": $line"
}

step() {	# step NAME COMMAND...: runs, logs, one report line
	local name=$1 log rc w words
	shift
	# --steps: a trial of some steps only
	if [[ -n $only ]]; then
		IFS=, read -r -a words <<<"$only"
		rc=1
		for w in "${words[@]}"; do
			[[ $name == *"$w"* ]] && rc=0
		done
		if ((rc)); then
			echo "- skip $name (--steps)" >>"$report"
			return 0
		fi
	fi
	log=$G/$(echo "$name" | tr ' /' '__').log
	echo "== $name"
	"$@" >"$log" 2>&1
	rc=$?
	if ((rc)); then
		echo "- FAIL $name (exit $rc, $log)" >>"$report"
		echo "   FAIL (exit $rc): $log"
		fail=1
	else
		echo "- ok   $name$(summary "$log")" >>"$report"
	fi
	return $rc
}

begin() {	# begin PART: a fresh report
	report=$G/$1.md
	{
		echo "# Release gate: $1"
		echo
		echo "Commit $commit$( ((dirty)) && echo " (with $dirty uncommitted changes: not valid for a release)"), started $(date '+%F %T')"
		echo "Cores: test VMs on ${SSPACES_VM_CPUS:-0-7}, harnesses on $ucpus ($workers workers)"
		((quick)) && echo "QUICK run: not valid for a release"
		[[ -n $kernels ]] && echo "Owner exception: test kernels limited to: $kernels"
		[[ $qh != " " ]] && echo "Owner exception: smoke runs (60 s) for:$qh"
		[[ -n $only ]] && echo "TRIAL of the steps matching: $only (not valid for a release)"
		echo
	} >"$report"
}

finish() {	# finish PART
	{
		echo
		echo "Ended $(date '+%F %T'): $( ((fail)) && echo FAILED || echo PASSED)"
	} >>"$report"
	((fail || quick || dirty)) || [[ -n $only ]] || touch "$G/$1.passed"
	echo "release-gate: $1 $( ((fail)) && echo FAILED || echo passed) (report $report)"
	exit $fail
}

checks() {
	local k v kb
	begin checks
	step "build" make -s all
	step "quality" make -s quality
	step "unit tests" make -s test
	step "itest" make -s itest
	step "itest-read" make -s itest-read
	step "itest-check" make -s itest-check
	step "itest-nbd" make -s itest-nbd
	# 2.0: the export's read-write mode on copies of the lab pools
	step "itest-write" make -s itest-write
	step "itest-table" make -s itest-table
	for k in "${KERNELS[@]}"; do
		read -r v kb <<<"$k"
		step "kernel $v-$kb" nice -n 19 tests/kernel/build-kernel.sh "$v" "$kb" ||
			continue
		# 2.0: itest-kernel includes the write tests (KUnit, the dm
		# write path against the export, the kernel replay; T033, T034)
		step "itest-kernel $v-$kb" make -s itest-kernel KERNEL_BUILD="$K/$v-$kb"
		# 2.0 (spec 005 T033, T053, T034): the write cases, the replay
		step "itest-kernel-write $v-$kb" make -s itest-kernel-write \
			KERNEL_BUILD="$K/$v-$kb"
		step "itest-kernel-replay $v-$kb" make -s itest-kernel-replay \
			KERNEL_BUILD="$K/$v-$kb"
	done
	finish checks
}

harness() {	# one harness for $2 seconds on the E-cores
	local h=$1 t=$2 d=$G/fuzz/$1 corp=$repo/build/corpus/$1
	mkdir -p "$d" "$corp"
	(cd "$d" && nice -n 19 ionice -c3 taskset -c "$ucpus" \
		"$repo/build/fuzz/$h" -max_total_time="$t" \
		-jobs="$workers" -workers="$workers" -rss_limit_mb=4096 \
		-print_final_stats=1 "$corp" "$repo/fuzz/corpus/$h" >run.log 2>&1)
	if compgen -G "$d/crash-*" >/dev/null || compgen -G "$d/leak-*" >/dev/null ||
		compgen -G "$d/timeout-*" >/dev/null || compgen -G "$d/oom-*" >/dev/null ||
		grep -qsE '^(==[0-9]+==)?ERROR|^SUMMARY' "$d"/fuzz-*.log; then
		echo "$h: a finding, see $d"
		return 1
	fi
	echo "$h: $(cat "$d"/fuzz-*.log 2>/dev/null | grep -o 'number_of_executed_units: [0-9]*' | awk '{s += $2} END {print s + 0}') runs, no findings"
}

fuzz() {
	local h t
	begin fuzz
	step "build harnesses" make -s fuzz FUZZ_TIME=1
	for h in "${FUZZERS[@]}"; do
		t=$utime
		[[ $qh == *" $h "* ]] && t=60
		step "$h ($t s$([[ $t != "$utime" ]] && echo ", smoke run by owner exception"))" harness "$h" "$t"
	done
	finish fuzz
}

status() {
	local p ok=1
	echo "release gate for commit $commit$( ((dirty)) && echo " (uncommitted changes)")"
	for p in checks fuzz; do
		if [[ -f $G/$p.passed ]]; then
			echo "  $p: passed"
		elif [[ -f $G/$p.md ]]; then
			echo "  $p: $(tail -1 "$G/$p.md")"
			ok=0
		else
			echo "  $p: not run"
			ok=0
		fi
	done
	((ok)) && echo "GATE PASSED" || echo "gate not passed yet"
	# a 2.x release: Windows reads what Linux wrote (no script runs it)
	[[ $(sed -n 's/^#define SSPACES_VERSION[[:space:]]*"\([0-9]*\).*/\1/p' \
		include/sspaces.h) -ge 2 ]] &&
		echo "  manual: the Windows matrix (docs/TESTING.md), its result in the release notes"
	((ok))
}

case $part in
checks) checks ;;
fuzz) fuzz ;;
status) status ;;
all)
	for p in checks fuzz; do
		if [[ -f $G/$p.passed ]]; then
			echo "release-gate: $p passed before on this commit"
			continue
		fi
		"$repo/scripts/release-gate.sh" "${opts[@]}" "$p" || exit 1
		# each part runs on HEAD: a commit meanwhile splits the gate
		if [[ $(git rev-parse --short=12 HEAD) != "$commit" ]]; then
			echo "release-gate: HEAD moved from $commit during the gate: run it again"
			exit 1
		fi
	done
	status ;;
*) echo "usage: release-gate.sh [options] checks|fuzz|all|status"; exit 2 ;;
esac
