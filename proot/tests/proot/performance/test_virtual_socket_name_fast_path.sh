#!/usr/bin/env bash
set -euo pipefail

: "${TMPDIR:=/tmp}"
export TMPDIR
mkdir -p "$TMPDIR"
test -d "$TMPDIR" && test -w "$TMPDIR"

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/../../.." && pwd)
PROOT=${PROOT:-$REPO_ROOT/src/proot}
CC=${CC:-cc}

if [[ ! -x "$PROOT" ]]; then
	echo "SKIP: proot binary not found at $PROOT"
	exit 0
fi
if ! command -v "$CC" >/dev/null 2>&1; then
	echo "SKIP: C compiler unavailable"
	exit 0
fi

case_dir=$(mktemp -d "$TMPDIR/proot-vnet-name.XXXXXX")
trap 'rm -rf "$case_dir"' EXIT
helper="$case_dir/virtual_socket_name_helper"
"$CC" -O2 -Wall -Wextra -Werror "$SCRIPT_DIR/virtual_socket_name_helper.c" -o "$helper"

run_case() {
	local no_seccomp=$1
	local suffix=$2
	local port=$((20000 + ($$ + suffix) % 40000))
	local proxy="sockname-${$}-${suffix}"
	local -a env_args=(env -i "PATH=${PATH:-/usr/bin:/bin}" "TMPDIR=$case_dir"
		"PROOT_TMP_DIR=$case_dir" "PROOT_RUNTIME_DIR=$case_dir")
	if [[ "$no_seccomp" == yes ]]; then
		env_args+=(PROOT_NO_SECCOMP=1)
	fi
	"${env_args[@]}" "$PROOT" --proxy "$proxy" -r / -w "$case_dir" \
		--kill-on-exit "$helper" "$port" "${VNET_ITERATIONS:-2000}"
}

run_case no 1
run_case yes 2
echo "=== SUMMARY: virtual socket-name fast path PASS=2 FAIL=0 ==="
