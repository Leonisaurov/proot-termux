#!/usr/bin/env bash
set -euo pipefail

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
TMPDIR=${TMPDIR:-/tmp}
export TMPDIR

find_proot() {
	if [ -n "${PROOT_BIN:-}" ] && [ -x "$PROOT_BIN" ]; then
		printf '%s\n' "$PROOT_BIN"
		return 0
	fi
	if [ -n "${PROOT:-}" ] && [ -x "$PROOT" ]; then
		printf '%s\n' "$PROOT"
		return 0
	fi
	for candidate in "$ROOT/build-host/proot" "$ROOT/src/proot"; do
		if [ -x "$candidate" ]; then
			printf '%s\n' "$candidate"
			return 0
		fi
	done
	return 1
}

PROOT=$(find_proot) || { echo "SKIP: proot no disponible"; exit 0; }
CC=${CC:-cc}
WORK=$(mktemp -d "$TMPDIR/proot-statx-seccomp.XXXXXX")
trap 'chmod -R u+rwx "$WORK" 2>/dev/null || true; rm -rf -- "$WORK"' EXIT INT TERM

"$CC" -O2 -Wall -Wextra -Werror \
	"$ROOT/tests/proot/probes/fake_id0_statx_seccomp.c" \
	-o "$WORK/probe"

check_case() {
	local mode=$1 output status
	: > "$WORK/prior"
	chmod 0644 "$WORK/target" 2>/dev/null || true
	: > "$WORK/target"
	chmod 0644 "$WORK/prior"
	chmod 0440 "$WORK/target"
	status=0
	output=$("$PROOT" -0 -r / "$WORK/probe" "$mode" "$WORK/prior" "$WORK/target") || status=$?
	if [ "$status" -eq 125 ]; then
		echo "SKIP: kernel sin statx o sin filtros seccomp disponibles ($mode)"
		return 0
	fi
	if [ "$status" -ne 0 ]; then
		echo "FAIL: $mode terminó con $status" >&2
		return 1
	fi
	if [ "$mode" != statfs-trap ] && [ "$output" != 440 ]; then
		echo "FAIL: statx informó $output, se esperaba 440 ($mode)" >&2
		return 1
	fi
	if [ "$(stat -c %a "$WORK/target")" != 440 ]; then
		echo "FAIL: $mode cambió de forma persistente los permisos del objetivo" >&2
		return 1
	fi
	echo "PASS: $mode conserva los permisos del objetivo"
}

check_case normal
check_case statx-trap
check_case statfs-trap
