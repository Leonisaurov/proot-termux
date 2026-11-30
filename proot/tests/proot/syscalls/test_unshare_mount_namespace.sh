#!/usr/bin/env bash
set -euo pipefail

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
TMPDIR=${TMPDIR:-/tmp}
PROOT=${PROOT:-$ROOT/src/proot}
CC=${CC:-cc}
WORK=$(mktemp -d "$TMPDIR/proot-unshare-mount.XXXXXX")
trap 'rm -rf -- "$WORK"' EXIT INT TERM

if [[ ! -x "$PROOT" ]]; then
	printf 'SKIP: proot is unavailable at %s\n' "$PROOT"
	exit 0
fi

mkdir -p "$WORK/parent" "$WORK/source"
printf 'parent\n' > "$WORK/parent/parent.txt"
printf 'child\n' > "$WORK/source/child.txt"
"$CC" -O2 -Wall -Wextra "$ROOT/tests/proot/probes/unshare_mount_namespace.c" \
	-o "$WORK/probe"

"$PROOT" -r / \
	-b "$WORK/parent:/mnt" \
	-b "$WORK/source:/source" \
	"$WORK/probe"

printf 'PASS: unshare(CLONE_NEWNS) isolates emulated bind mounts\n'
