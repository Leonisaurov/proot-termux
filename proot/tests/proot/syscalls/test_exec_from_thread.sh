#!/usr/bin/env bash
set -euo pipefail

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
TMPDIR=${TMPDIR:-/tmp}
PROOT=${PROOT:-$ROOT/src/proot}
CC=${CC:-cc}
WORK=$(mktemp -d "$TMPDIR/proot-exec-thread.XXXXXX")
trap 'rm -rf -- "$WORK"' EXIT INT TERM

if [[ ! -x "$PROOT" ]]; then
	printf 'SKIP: proot is unavailable at %s\n' "$PROOT"
	exit 0
fi

"$CC" -O2 -Wall -Wextra -Werror -pthread \
	"$ROOT/tests/proot/probes/exec_from_thread.c" -o "$WORK/exec_from_thread"

for iteration in $(seq 1 25); do
	if ! timeout 10 "$PROOT" -r / "$WORK/exec_from_thread"; then
		printf 'FAIL: non-leader execve did not complete (iteration %d)\n' "$iteration" >&2
		exit 1
	fi
done

printf 'PASS: non-leader thread execve transfers the tracee PID (25 runs)\n'
