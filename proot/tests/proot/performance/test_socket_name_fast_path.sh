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

case_dir=$(mktemp -d "$TMPDIR/proot-sockname.XXXXXX")
trap 'rm -rf "$case_dir"' EXIT
helper="$case_dir/socket_name_helper"
"$CC" -O2 -Wall -Wextra -Werror "$SCRIPT_DIR/socket_name_helper.c" -o "$helper"

run_case() {
	local no_seccomp=$1
	local -a env_args=(env -i "PATH=${PATH:-/usr/bin:/bin}" "TMPDIR=$case_dir"
		"PROOT_TMP_DIR=$case_dir" "PROOT_RUNTIME_DIR=$case_dir")
	if [[ "$no_seccomp" == yes ]]; then
		env_args+=(PROOT_NO_SECCOMP=1)
	fi
	"${env_args[@]}" "$PROOT" -r / -w "$case_dir" --kill-on-exit \
		"$helper" "$case_dir/listener.sock" "${SOCKNAME_ITERATIONS:-2000}"
}

run_case no
run_case yes
echo "=== SUMMARY: socket-name fast-path semantics PASS=2 FAIL=0 ==="
