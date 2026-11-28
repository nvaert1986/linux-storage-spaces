#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
#
# export-server.sh: sspaces-export's server robustness (review S8) on a
# lab pool: the Unix socket is owner-only (0600) whatever the umask, and a
# client that connects and sends nothing does not block the next one (the
# handshake times out after 10 s).
# Usage: tests/lab/export-server.sh [BUILD_DIR] [POOL_DIR]
# Exit: 0 clean, 1 a difference, 77 no python3 or no lab pool.
set -u
root=$(cd "$(dirname "$0")/../.." && pwd)
b=${1:-$root/build}
pool=${2:-/mnt/vm/linux-storage-spaces/cache/spaces/pool001}
command -v python3 >/dev/null || exit 77
ls "$pool"/disk*.raw >/dev/null 2>&1 || exit 77
tmp=$(mktemp -d)
sock=$tmp/s.sock
(umask 000; exec "$b/sspaces-export" --socket "$sock" "$pool"/disk*.raw 2>/dev/null) &
pid=$!
trap 'kill $pid 2>/dev/null; wait $pid 2>/dev/null; rm -rf "$tmp"' EXIT
for _ in $(seq 40); do [[ -S $sock ]] && break; sleep 0.25; done
[[ -S $sock ]] || { echo "export-server: no socket"; exit 1; }
rc=0
mode=$(stat -c %a "$sock")
if (((8#$mode & 8#077) == 0)); then
	echo "export-server: socket $mode (owner only) under umask 000"
else
	echo "export-server: socket mode $mode, want no group or other access"
	rc=1
fi
python3 -I - "$sock" <<'PY' || rc=1
import socket, sys, time
path = sys.argv[1]
silent = socket.socket(socket.AF_UNIX)
silent.connect(path)                      # sends nothing
time.sleep(0.5)
c = socket.socket(socket.AF_UNIX)
c.settimeout(20)
c.connect(path)
t0 = time.time()
try:
    g = c.recv(8)
except socket.timeout:
    print("export-server: the second client was not served within 20 s")
    sys.exit(1)
if g != b"NBDMAGIC":
    print("export-server: unexpected greeting %r" % g)
    sys.exit(1)
print("export-server: second client greeted after %.1f s" % (time.time() - t0))
PY
exit $rc
