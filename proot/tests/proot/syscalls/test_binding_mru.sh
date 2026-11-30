#!/usr/bin/env bash
set -euo pipefail

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
TMPDIR=${TMPDIR:-/tmp}
PROOT=${PROOT:-$ROOT/src/proot}
WORK=$(mktemp -d "$TMPDIR/proot-binding-mru.XXXXXX")
trap 'rm -rf -- "$WORK"' EXIT INT TERM

mkdir -p "$WORK/outer/nested" "$WORK/nested"
printf 'outer\n' > "$WORK/outer/outer.txt"
printf 'wrong\n' > "$WORK/outer/nested/nested.txt"
printf 'nested\n' > "$WORK/nested/nested.txt"

if [[ ! -x "$PROOT" ]]; then
	printf 'SKIP: proot is unavailable at %s\n' "$PROOT"
	exit 0
fi

"$PROOT" -r / \
	-b "$WORK/outer:/mnt" \
	-b "$WORK/nested:/mnt/nested" \
	/bin/sh -eu -c '
		[ "$(cat /mnt/outer.txt)" = outer ]
		for i in $(seq 1 100); do
			[ "$(cat /mnt/nested/nested.txt)" = nested ]
		done
		[ "$(cat /mnt/nested/../outer.txt)" = outer ]
	'

printf 'PASS: binding MRU preserves nested and parent mapping precedence\n'
