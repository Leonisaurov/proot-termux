#!/usr/bin/env bash
set -euo pipefail

TMPDIR=${TMPDIR:-/tmp}
export TMPDIR
mkdir -p "$TMPDIR"
test -d "$TMPDIR" && test -w "$TMPDIR"

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/../../.." && pwd)
PROOT=${PROOT:-$REPO_ROOT/src/proot}
CC=${CC:-cc}

if [[ "$(uname -m)" != x86_64 ]]; then
	echo "SKIP: this regression targets the native x86_64 build"
	exit 0
fi
if [[ ! -x "$PROOT" ]]; then
	echo "SKIP: proot is unavailable at $PROOT"
	exit 0
fi

FIX=$(mktemp -d "$TMPDIR/proot-fake-netlink.XXXXXX")
trap 'rm -rf -- "$FIX"' EXIT INT TERM
"$CC" -O2 -Wall -Wextra "$SCRIPT_DIR/../probes/fake_netlink.c" -o "$FIX/fake_netlink"
"$CC" -O2 -Wall -Wextra "$SCRIPT_DIR/../probes/block_netlink_exec.c" -o "$FIX/block_netlink_exec"

env TMPDIR="$FIX" PROOT_TMP_DIR="$FIX" \
	"$FIX/block_netlink_exec" "$PROOT" -r / -w "$FIX" --kill-on-exit \
	"$FIX/fake_netlink"

echo "PASS: fake Netlink dumps expose only loopback and survive dup/close"
