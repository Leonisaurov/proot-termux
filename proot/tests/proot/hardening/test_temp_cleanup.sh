#!/usr/bin/env bash
# Host-only unit regression of the actual temporary-directory destructor.
set -euo pipefail
: "${TMPDIR:=/tmp}"
export TMPDIR
mkdir -p "$TMPDIR"
test -d "$TMPDIR" && test -w "$TMPDIR"
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
CC=${CC:-cc}
command -v "$CC" >/dev/null
fixture=$(mktemp -d "$TMPDIR/proot-cleanup.XXXXXX")
trap 'rm -rf -- "$fixture"' EXIT
"$CC" ${CPPFLAGS:-} -D_GNU_SOURCE -I"$ROOT/src" \
	"$ROOT/tests/proot/probes/temp_cleanup.c" ${LDFLAGS:-} -ltalloc -o "$fixture/test"
"$fixture/test" "$fixture"
